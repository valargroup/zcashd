// Copyright (c) 2026 The Zcash developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php .

#include <gtest/gtest.h>

#include "chainparams.h"
#include "consensus/upgrades.h"
#include "fs.h"
#include "main.h"
#include "primitives/block.h"
#include "script/standard.h"
#include "streams.h"
#include "txmempool.h"
#include "util/test.h"
#include "version.h"
#include "wallet/db.h"
#include "wallet/pq_wallet.h"
#include "wallet/wallet.h"

#include <rust/bridge.h>

#include <deque>
#include <memory>
#include <vector>

// Lane im-wallet-3: the wallet tracks PQ coins (ZIP 273) and watches the keys of the ZIP
// 333 window. A v7 transaction keeps its PQ outputs out of `vout`, so PQ output j of a
// transaction with n legacy outputs is the coin (txid, n + j) (nu8-61). The PQ input scripts
// here are unsigned OP_TRUE, which nothing verifies before lane scripts-1 (ci-5).

using namespace libzcash;

namespace {

typedef std::pair<UnifiedAddress, diversifier_index_t> AddressAndIndex;

constexpr uint32_t SEQUENCE_FINAL = 0xffffffff;
constexpr CAmount FEE = 10000;

std::array<uint8_t, 32> RawBytes(const uint256& hash)
{
    std::array<uint8_t, 32> out;
    std::copy(hash.begin(), hash.end(), out.begin());
    return out;
}

std::vector<uint8_t> OpTrueScriptSig()
{
    CScript redeem = CScript() << OP_TRUE;
    CScript sig = CScript() << ToByteVector(redeem);
    return std::vector<uint8_t>(sig.begin(), sig.end());
}

CTransaction Parse(const rust::Vec<uint8_t>& bytes)
{
    CDataStream ss(
        reinterpret_cast<const char*>(bytes.data()),
        reinterpret_cast<const char*>(bytes.data() + bytes.size()),
        SER_NETWORK, PROTOCOL_VERSION);
    CTransaction tx;
    ss >> tx;
    return tx;
}

/**
 * A v7 transaction that spends `pqInputs` and a fresh P2SH(OP_TRUE) legacy coin, and pays
 * `legacyOutputs` and then `pqOutputs`, with a fee of FEE. The legacy coin makes every
 * transaction distinct.
 */
CTransaction BuildV7(
    const std::vector<std::pair<COutPoint, CAmount>>& pqInputs,
    const std::vector<std::pair<CAmount, uint256>>& pqOutputs,
    const std::vector<std::pair<CAmount, CScript>>& legacyOutputs = {})
{
    static uint32_t nextFunding = 1;
    CAmount in = 0, out = 0;
    for (const auto& [prevout, value] : pqInputs) in += value;
    for (const auto& [value, commitment] : pqOutputs) out += value;
    for (const auto& [value, script] : legacyOutputs) out += value;
    CAmount funding = std::max<CAmount>(1, out + FEE - in);

    auto builder = v7_test::new_builder();
    builder->set_header(NetworkUpgradeInfo[Consensus::UPGRADE_NU8].nBranchId, 0);
    auto sig = OpTrueScriptSig();
    uint256 fundingHash = ArithToUint256(arith_uint256(nextFunding++) << 128);
    builder->add_legacy_input(RawBytes(fundingHash), 0, {sig.data(), sig.size()}, SEQUENCE_FINAL, funding);
    for (const auto& [prevout, value] : pqInputs) {
        builder->add_pq_input(RawBytes(prevout.hash), prevout.n, {sig.data(), sig.size()}, SEQUENCE_FINAL, value);
    }
    for (const auto& [value, script] : legacyOutputs) {
        std::vector<uint8_t> bytes(script.begin(), script.end());
        builder->add_legacy_output(value, {bytes.data(), bytes.size()});
    }
    for (const auto& [value, commitment] : pqOutputs) {
        builder->add_pq_output(value, RawBytes(commitment));
    }
    builder->set_fee(in + funding - out);
    auto tx = Parse(builder->build());
    EXPECT_TRUE(tx.IsV7());
    return tx;
}

/** A v7 coinbase transaction for the block at `height` paying optional legacy outputs and one PQ output. */
CTransaction BuildV7Coinbase(
    int height,
    CAmount value,
    const uint256& commitment,
    const std::vector<std::pair<CAmount, CScript>>& legacyOutputs = {})
{
    CAmount total = value;
    for (const auto& [legacyValue, script] : legacyOutputs) {
        total += legacyValue;
    }
    auto builder = v7_test::new_builder();
    builder->set_header(NetworkUpgradeInfo[Consensus::UPGRADE_NU8].nBranchId, 0);
    builder->set_coinbase(height, total, {}, {}, 0, {});
    for (const auto& [legacyValue, script] : legacyOutputs) {
        std::vector<uint8_t> bytes(script.begin(), script.end());
        builder->add_legacy_output(legacyValue, {bytes.data(), bytes.size()});
    }
    builder->add_pq_output(value, RawBytes(commitment));
    auto tx = Parse(builder->build());
    EXPECT_TRUE(tx.IsCoinBase());
    return tx;
}

uint256 Commitment(uint32_t foreignIndex)
{
    auto bytes = v7_test::pq_commitment(foreignIndex);
    uint256 out;
    std::copy(bytes.begin(), bytes.end(), out.begin());
    return out;
}

/** A wallet backed by a file in a mock database, so that AddToWallet can write. */
class ScopedFileWallet
{
public:
    std::unique_ptr<CWallet> wallet;

    explicit ScopedFileWallet(const std::string& file = "wallet_pq_receive.dat")
    {
        bitdb.Flush(true);
        bitdb.Reset();
        bitdb.MakeMock();
        wallet = std::make_unique<CWallet>(Params(), file);
        bool firstRun;
        wallet->LoadWallet(firstRun);
        LOCK(wallet->cs_wallet);
        wallet->GenerateNewSeed();
    }
    ~ScopedFileWallet()
    {
        wallet.reset();
        bitdb.Flush(true);
        bitdb.Reset();
    }
    ScopedFileWallet(const ScopedFileWallet&) = delete;
    ScopedFileWallet& operator=(const ScopedFileWallet&) = delete;
};

/**
 * A chain of synthetic blocks that becomes `chainActive` for the scope of the object, so
 * that wallet transactions have depths. Block hashes are distinct across forks.
 */
class FakeChain
{
    std::deque<CBlock> blocks;
    std::deque<uint256> hashes;
    std::deque<CBlockIndex> indices;
    CBlockIndex* previousTip;

public:
    FakeChain() : previousTip(chainActive.Tip())
    {
        chainActive.SetTip(nullptr);
        Mine({});
    }
    ~FakeChain()
    {
        chainActive.SetTip(previousTip);
        for (const auto& hash : hashes) {
            mapBlockIndex.erase(hash);
        }
    }
    FakeChain(const FakeChain&) = delete;
    FakeChain& operator=(const FakeChain&) = delete;

    /** Appends a block that holds `txs` to the tip, and makes it the tip. */
    const CBlock& Mine(const std::vector<CTransaction>& txs)
    {
        CBlockIndex* parent = chainActive.Tip();
        CBlock block;
        block.hashPrevBlock = parent ? parent->GetBlockHash() : uint256();
        block.hashMerkleRoot = ArithToUint256(arith_uint256(0x5051));
        block.nNonce = ArithToUint256(arith_uint256(blocks.size()));
        block.nTime = parent ? parent->nTime + 75 : 1700000000;
        block.vtx = txs;
        blocks.push_back(block);
        hashes.push_back(block.GetHash());
        indices.emplace_back(block);
        CBlockIndex& index = indices.back();
        index.phashBlock = &hashes.back();
        index.pprev = parent;
        index.nHeight = parent ? parent->nHeight + 1 : 0;
        mapBlockIndex.insert(std::make_pair(hashes.back(), &index));
        chainActive.SetTip(&index);
        return blocks.back();
    }

    void Extend(int count)
    {
        for (int i = 0; i < count; i++) Mine({});
    }

    /** Disconnects the blocks above `height`, as a reorg does before it connects a fork. */
    void Rewind(int height)
    {
        chainActive.SetTip(chainActive[height]);
    }
};

/** Syncs `tx` as the wallet's validation interface does, in `block` or unmined. */
bool Sync(CWallet& wallet, const CTransaction& tx, const CBlock* block = nullptr)
{
    int height = block ? mapBlockIndex.at(block->GetHash())->nHeight : chainActive.Height() + 1;
    auto decrypted = wallet.TryDecryptShieldedOutputs(tx);
    bool added = wallet.AddToWalletIfInvolvingMe(Params().GetConsensus(), tx, block, height, decrypted, true);
    wallet.MarkDirty();
    return added;
}

void AddToMempool(const CTransaction& tx)
{
    mempool.addUnchecked(tx.GetHash(), CTxMemPoolEntry(
        tx, FEE, 0, chainActive.Height(), true, false, 0,
        NetworkUpgradeInfo[Consensus::UPGRADE_NU8].nBranchId));
}

void RemoveFromMempool(const CTransaction& tx)
{
    std::list<CTransaction> removed;
    mempool.remove(tx, removed, true);
}

/** The account's PQ coins that FindSpendableInputs selects. */
std::vector<PqCoin> PqCoins(
    const CWallet& wallet,
    AccountId account,
    TransparentCoinbasePolicy policy = TransparentCoinbasePolicy::Allow,
    uint32_t minDepth = 0)
{
    auto selector = wallet.ZTXOSelectorForAccount(account, true, policy, {ReceiverType::PQ});
    EXPECT_TRUE(selector.has_value());
    return wallet.FindSpendableInputs(selector.value(), minDepth, std::nullopt).pqCoins;
}

AddressAndIndex IssuePq(CWallet& wallet, AccountId account, std::set<ReceiverType> receivers = {ReceiverType::PQ})
{
    auto result = wallet.GenerateUnifiedAddress(account, receivers);
    auto ua = std::get_if<AddressAndIndex>(&result);
    EXPECT_NE(ua, nullptr);
    return *ua;
}

uint256 CommitmentAt(const CWallet& wallet, AccountId account, uint32_t index)
{
    PqKeyOrigin origin(wallet.GetMnemonicHDChain().value().GetSeedFingerprint(), account, index);
    return wallet.mapPqKeys.at(origin).commitment;
}

/** Regtest with every upgrade through NU8 active, for the scope of the object. */
class RegtestNU8 {
public:
    RegtestNU8() { (void) RegtestActivateNU8(false); }
    ~RegtestNU8() { RegtestDeactivateNU8(); }
};

} // namespace

// case-201 (nu8-229, nu8-363): the wallet detects a PQ output that pays one of its keys,
// at outpoint (txid, n + j), first unconfirmed and then mined, and shows it only to the
// account that owns the key and only under "pq".
TEST(WalletPq, DetectsPqOutput)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    // Account A showed Orchard 0 first, so its PQ address holds only the PQ receiver;
    // account B is new, so its PQ address also holds Orchard 0 (ZIP 333 "Unified Addresses").
    auto accountA = wallet.GenerateNewUnifiedSpendingKey().second;
    (void) wallet.GenerateUnifiedAddress(accountA, {ReceiverType::Orchard});
    auto uaA = IssuePq(wallet, accountA, {ReceiverType::PQ, ReceiverType::Orchard});
    EXPECT_FALSE(uaA.first.GetOrchardReceiver().has_value());
    auto accountB = wallet.GenerateNewUnifiedSpendingKey().second;
    auto uaB = IssuePq(wallet, accountB, {ReceiverType::PQ, ReceiverType::Orchard});
    EXPECT_TRUE(uaB.first.GetOrchardReceiver().has_value());
    uint256 commitmentA = uaA.first.GetPqReceiver().value().commitment;
    uint256 commitmentB = uaB.first.GetPqReceiver().value().commitment;
    EXPECT_EQ(commitmentA, CommitmentAt(wallet, accountA, 0));

    // One legacy output to a foreign script, then PQ outputs to B, a foreign key and A.
    CScript foreign = CScript() << OP_TRUE;
    auto tx = BuildV7({}, {{30000, commitmentB}, {40000, Commitment(0)}, {50000, commitmentA}}, {{20000, foreign}});
    ASSERT_EQ(tx.vout.size(), 1);
    EXPECT_TRUE(wallet.IsMine(tx));
    EXPECT_EQ(wallet.GetCredit(tx, ISMINE_SPENDABLE), 80000);
    EXPECT_EQ(wallet.GetCredit(tx, ISMINE_WATCH_ONLY), 0);
    EXPECT_FALSE(wallet.IsFromMe(tx));

    // Unconfirmed, in the mempool.
    AddToMempool(tx);
    ASSERT_TRUE(Sync(wallet, tx));
    const uint256 txid = tx.GetHash();
    EXPECT_EQ(wallet.mapPqCoins.size(), 2);
    EXPECT_EQ(wallet.mapPqCoins.count(COutPoint(txid, 1)), 1);
    EXPECT_EQ(wallet.mapPqCoins.count(COutPoint(txid, 3)), 1);
    EXPECT_EQ(wallet.mapPqCoins.count(COutPoint(txid, 2)), 0);

    auto coinsA = PqCoins(wallet, accountA);
    ASSERT_EQ(coinsA.size(), 1);
    EXPECT_EQ(coinsA[0].outpoint, COutPoint(txid, 3));
    EXPECT_EQ(coinsA[0].value, 50000);
    EXPECT_EQ(coinsA[0].scheme, PQ_SCHEME_BONSAI);
    EXPECT_EQ(coinsA[0].commitment, commitmentA);
    EXPECT_EQ(coinsA[0].origin.account, accountA);
    EXPECT_EQ(coinsA[0].origin.index, 0);
    EXPECT_EQ(coinsA[0].depth, 0);
    EXPECT_FALSE(coinsA[0].isCoinbase);
    auto coinsB = PqCoins(wallet, accountB);
    ASSERT_EQ(coinsB.size(), 1);
    EXPECT_EQ(coinsB[0].outpoint, COutPoint(txid, 1));
    EXPECT_EQ(coinsB[0].value, 30000);
    EXPECT_EQ(PqCoins(wallet, accountA, TransparentCoinbasePolicy::Allow, 1).size(), 0);
    // The total leaves PQ coins out until the builder can spend them (im-wallet-4).
    auto selectorA = wallet.ZTXOSelectorForAccount(accountA, true, TransparentCoinbasePolicy::Allow, {ReceiverType::PQ});
    auto inputsA = wallet.FindSpendableInputs(selectorA.value(), 0, std::nullopt);
    EXPECT_EQ(inputsA.GetPqTotal(), 50000);
    EXPECT_EQ(inputsA.Total(), 0);

    // Mined.
    RemoveFromMempool(tx);
    const auto& block = chain.Mine({tx});
    ASSERT_TRUE(Sync(wallet, tx, &block));
    coinsA = PqCoins(wallet, accountA, TransparentCoinbasePolicy::Allow, 1);
    ASSERT_EQ(coinsA.size(), 1);
    EXPECT_EQ(coinsA[0].depth, 1);

    // Selectors that do not name the PQ receiver type select no PQ coin.
    auto all = wallet.ZTXOSelectorForAccount(accountA, true, TransparentCoinbasePolicy::Allow, {});
    EXPECT_TRUE(wallet.FindSpendableInputs(all.value(), 0, std::nullopt).pqCoins.empty());

    // The legacy views leave PQ coins out (wd-8).
    EXPECT_EQ(wallet.GetLegacyBalance(ISMINE_SPENDABLE, 0), 0);
    EXPECT_EQ(wallet.mapWallet.at(txid).GetAvailableCredit(std::nullopt, false, ISMINE_SPENDABLE), 0);
    std::vector<COutput> legacyCoins;
    wallet.AvailableCoins(legacyCoins, std::nullopt, false, nullptr, true, true);
    EXPECT_TRUE(legacyCoins.empty());
}

// case-207 (nu8-61, nu8-362): a v7 transaction pays the wallet through a legacy output and
// pays foreign commitments through PQ outputs. The wallet credits and selects only the
// legacy coin (txid, i), and never a foreign PQ output.
TEST(WalletPq, IgnoresForeignCommitment)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto account = wallet.GenerateNewUnifiedSpendingKey().second;
    (void) IssuePq(wallet, account);
    CKey key = AddTestCKeyToKeyStore(wallet);
    CScript mine = GetScriptForDestination(key.GetPubKey().GetID());

    auto tx = BuildV7({}, {{40000, Commitment(0)}, {50000, Commitment(1)}}, {{20000, mine}});
    const auto& block = chain.Mine({tx});
    ASSERT_TRUE(Sync(wallet, tx, &block));

    EXPECT_EQ(wallet.GetCredit(tx, ISMINE_SPENDABLE), 20000);
    EXPECT_EQ(wallet.GetPqCredit(tx), 0);
    EXPECT_TRUE(wallet.mapPqCoins.empty());
    EXPECT_TRUE(PqCoins(wallet, account).empty());
    for (const auto& out : tx.GetPqOutputs()) {
        EXPECT_FALSE(wallet.GetPqOutputOrigin(out).has_value());
    }
    EXPECT_FALSE(wallet.GetPqCoin(COutPoint(tx.GetHash(), 1)).has_value());
    EXPECT_FALSE(wallet.GetPqCoin(COutPoint(tx.GetHash(), 2)).has_value());

    std::vector<COutput> legacyCoins;
    wallet.AvailableCoins(legacyCoins, std::nullopt, false, nullptr, true, true);
    ASSERT_EQ(legacyCoins.size(), 1);
    EXPECT_EQ(legacyCoins[0].i, 0);
    EXPECT_EQ(wallet.GetLegacyBalance(ISMINE_SPENDABLE, 0), 20000);

    // A script of the PQ shape that is not output format 0 matches no key.
    auto commitment = CommitmentAt(wallet, account, 0);
    CScript wrongFormat;
    wrongFormat.push_back(1);
    wrongFormat.push_back(PQ_SCHEME_BONSAI);
    wrongFormat.insert(wrongFormat.end(), commitment.begin(), commitment.end());
    EXPECT_FALSE(wallet.GetPqOutputOrigin(CTxOut(1000, wrongFormat)).has_value());
    CScript rightFormat = wrongFormat;
    rightFormat[0] = PQ_OUTPUT_FORMAT_0;
    EXPECT_TRUE(wallet.GetPqOutputOrigin(CTxOut(1000, rightFormat)).has_value());
    rightFormat[1] = 2;
    EXPECT_FALSE(wallet.GetPqOutputOrigin(CTxOut(1000, rightFormat)).has_value());
}

// case-206 (nu8-364): another holder of the seed spends the wallet's PQ coin. The wallet
// sees the spend as its own debit, marks the coin spent, and stops selecting it. Wallet
// locks cover PQ outpoints too.
TEST(WalletPq, MarksPqSpend)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto account = wallet.GenerateNewUnifiedSpendingKey().second;
    uint256 commitment = IssuePq(wallet, account).first.GetPqReceiver().value().commitment;
    auto payment = BuildV7({}, {{70000, commitment}});
    const auto& paid = chain.Mine({payment});
    ASSERT_TRUE(Sync(wallet, payment, &paid));
    const COutPoint coin(payment.GetHash(), payment.vout.size());
    ASSERT_EQ(PqCoins(wallet, account).size(), 1);

    // A locked PQ coin is not selected.
    COutPoint locked = coin;
    wallet.LockCoin(locked);
    EXPECT_TRUE(PqCoins(wallet, account).empty());
    wallet.UnlockCoin(locked);
    EXPECT_EQ(PqCoins(wallet, account).size(), 1);

    // The spend pays a foreign key; it is from the wallet only through its PQ input.
    auto spend = BuildV7({{coin, 70000}}, {{60000, Commitment(2)}});
    EXPECT_FALSE(wallet.IsMine(spend));
    EXPECT_TRUE(wallet.IsFromMe(spend));
    EXPECT_EQ(wallet.GetDebit(spend, ISMINE_SPENDABLE), 70000);
    EXPECT_EQ(wallet.GetPqDebit(spend), 70000);
    EXPECT_EQ(wallet.GetDebit(spend, ISMINE_WATCH_ONLY), 0);

    const auto& spentIn = chain.Mine({spend});
    ASSERT_TRUE(Sync(wallet, spend, &spentIn));
    EXPECT_TRUE(wallet.IsSpent(coin.hash, coin.n, std::nullopt));
    EXPECT_TRUE(PqCoins(wallet, account).empty());
    const auto& wtx = wallet.mapWallet.at(spend.GetHash());
    EXPECT_EQ(wtx.GetDebit(ISMINE_SPENDABLE), 70000);
    EXPECT_TRUE(wtx.IsFromMe(ISMINE_ALL));
    // Spending PQ coins leaves the legacy balance unchanged (wd-8).
    EXPECT_EQ(wallet.GetLegacyBalance(ISMINE_SPENDABLE, 0), 0);
}

// case-202 (nu8-50, nu8-365): a v7 coinbase pays the wallet through a PQ output. The coin
// is immature for 99 confirmations and spendable from 100, when the next block may spend it
// (wallet-libraries `COINBASE_MATURITY_BLOCKS`). Selectors that disallow coinbase coins
// never select it, and the legacy immature balance leaves it out (wd-8).
TEST(WalletPq, CoinbaseMaturity)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto account = wallet.GenerateNewUnifiedSpendingKey().second;
    uint256 commitment = IssuePq(wallet, account).first.GetPqReceiver().value().commitment;
    auto coinbase = BuildV7Coinbase(chainActive.Height() + 1, 312500000, commitment);
    const auto& block = chain.Mine({coinbase});
    ASSERT_TRUE(Sync(wallet, coinbase, &block));
    const COutPoint coin(coinbase.GetHash(), coinbase.vout.size());
    EXPECT_EQ(wallet.mapPqCoins.count(coin), 1);

    chain.Extend(98);
    EXPECT_EQ(wallet.mapWallet.at(coinbase.GetHash()).GetDepthInMainChain(std::nullopt), 99);
    EXPECT_TRUE(PqCoins(wallet, account, TransparentCoinbasePolicy::Allow).empty());
    EXPECT_TRUE(PqCoins(wallet, account, TransparentCoinbasePolicy::Require).empty());
    EXPECT_EQ(wallet.mapWallet.at(coinbase.GetHash()).GetImmatureCredit(std::nullopt, false), 0);

    chain.Extend(1);
    auto coins = PqCoins(wallet, account, TransparentCoinbasePolicy::Allow);
    ASSERT_EQ(coins.size(), 1);
    EXPECT_EQ(coins[0].outpoint, coin);
    EXPECT_TRUE(coins[0].isCoinbase);
    EXPECT_EQ(coins[0].depth, 100);
    EXPECT_EQ(PqCoins(wallet, account, TransparentCoinbasePolicy::Require).size(), 1);
    EXPECT_TRUE(PqCoins(wallet, account, TransparentCoinbasePolicy::Disallow).empty());
    EXPECT_EQ(wallet.GetLegacyBalance(ISMINE_SPENDABLE, 0), 0);
}

// case-203 (nu8-229, nu8-383; wd-5): the wallet watches the next key once a payment to
// the last one has 100 confirmations, and credits a payment there, but it issues the next
// key only at 1,000 confirmations.
TEST(WalletPq, WatchesNextIndexAtDepth100)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto account = wallet.GenerateNewUnifiedSpendingKey().second;
    auto first = IssuePq(wallet, account);
    auto seedFp = wallet.GetMnemonicHDChain().value().GetSeedFingerprint();
    PqKeyOrigin next(seedFp, account, 1);

    // The key at index 1, as a second wallet with the same seed derives it.
    auto derived = PqDeriveKey(Params().NetworkIDString(), wallet.GetMnemonicSeed().value(), next, PqKeyMode::Regular);
    ASSERT_TRUE(std::holds_alternative<PqDerivedKey>(derived));
    auto nextRecord = PqCommitKey(std::get<PqDerivedKey>(derived));
    ASSERT_TRUE(std::holds_alternative<PqKeyRecord>(nextRecord));
    uint256 nextCommitment = std::get<PqKeyRecord>(nextRecord).commitment;
    auto paysNext = BuildV7({}, {{25000, nextCommitment}});
    EXPECT_FALSE(wallet.IsMine(paysNext));

    auto payment = BuildV7({}, {{70000, first.first.GetPqReceiver().value().commitment}});
    const auto& paid = chain.Mine({payment});
    ASSERT_TRUE(Sync(wallet, payment, &paid));

    auto expectNoNewAddress = [&]() {
        auto result = wallet.GenerateUnifiedAddress(account, {ReceiverType::PQ});
        ASSERT_TRUE(std::holds_alternative<WalletUAGenerationError>(result));
        EXPECT_EQ(std::get<WalletUAGenerationError>(result), WalletUAGenerationError::PqNoNewReceiver);
        auto again = wallet.GenerateUnifiedAddress(account, {ReceiverType::PQ}, diversifier_index_t(0));
        ASSERT_TRUE(std::holds_alternative<AddressAndIndex>(again));
        EXPECT_EQ(std::get<AddressAndIndex>(again).first, first.first);
    };

    // Depth 99: index 1 is neither watched nor issued.
    chain.Extend(98);
    wallet.UpdatePqWatchWindow();
    EXPECT_EQ(wallet.GetPqPaymentDepths(account).at(0), 99);
    EXPECT_EQ(wallet.mapPqKeys.count(next), 0);
    EXPECT_FALSE(wallet.IsMine(paysNext));
    expectNoNewAddress();

    // Depth 100: the wallet watches index 1 and credits a payment there.
    chain.Extend(1);
    wallet.UpdatePqWatchWindow();
    ASSERT_EQ(wallet.mapPqKeys.count(next), 1);
    EXPECT_EQ(wallet.mapPqKeys.at(next).commitment, nextCommitment);
    EXPECT_FALSE(wallet.mapPqKeys.at(next).issued);
    EXPECT_EQ(wallet.mapPqKeys.at(next).mode, PqKeyMode::Regular);
    EXPECT_TRUE(wallet.IsMine(paysNext));
    expectNoNewAddress();
    const auto& paidNext = chain.Mine({paysNext});
    ASSERT_TRUE(Sync(wallet, paysNext, &paidNext));
    auto coins = PqCoins(wallet, account);
    ASSERT_EQ(coins.size(), 2);
    EXPECT_EQ(wallet.GetPqPaymentDepths(account).at(1), 1);

    // The window moved by one key only: index 2 waits for the payment to index 1 to settle.
    wallet.UpdatePqWatchWindow();
    EXPECT_EQ(wallet.mapPqKeys.count(PqKeyOrigin(seedFp, account, 2)), 0);

    // Depth 999 of the first payment: still no new address. Depth 1,000: index 1 is issued.
    chain.Extend(1000 - 100 - 2);
    EXPECT_EQ(wallet.GetPqPaymentDepths(account).at(0), 999);
    expectNoNewAddress();
    chain.Extend(1);
    auto second = IssuePq(wallet, account);
    EXPECT_EQ(second.second, diversifier_index_t(1));
    EXPECT_EQ(second.first.GetPqReceiver().value().commitment, nextCommitment);
}

// ZIP 333 "Window" while the wallet is locked: deriving needs the mnemonic seed, so the
// wallet queues the new key and derives it at the next unlock.
TEST(WalletPq, LockedWalletDerivesAtUnlock)
{
    RegtestNU8 regtest;
    // EncryptWallet rewrites the wallet file outside the mock database, in the working
    // directory; remove it afterwards.
    const std::string file = "wallet_pq_locked.dat";
    struct RemoveFile {
        std::string name;
        ~RemoveFile() { fs::remove(name); fs::remove(name + ".rewrite"); }
    } removeFile{file};
    ScopedFileWallet fileWallet(file);
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto account = wallet.GenerateNewUnifiedSpendingKey().second;
    auto first = IssuePq(wallet, account);
    auto seedFp = wallet.GetMnemonicHDChain().value().GetSeedFingerprint();
    auto payment = BuildV7({}, {{70000, first.first.GetPqReceiver().value().commitment}});
    const auto& paid = chain.Mine({payment});
    ASSERT_TRUE(Sync(wallet, payment, &paid));
    chain.Extend(99);

    SecureString passphrase;
    passphrase.reserve(100);
    passphrase = "pq-watch";
    ASSERT_TRUE(wallet.EncryptWallet(passphrase));
    ASSERT_TRUE(wallet.IsLocked());

    wallet.UpdatePqWatchWindow();
    PqKeyOrigin next(seedFp, account, 1);
    EXPECT_EQ(wallet.mapPqKeys.count(next), 0);
    // The queue holds the window end and the height of the payment that moved the window.
    auto pending = wallet.mapPqPendingWatch.at(std::make_pair(seedFp, account));
    EXPECT_EQ(pending.first, 2);
    EXPECT_EQ(pending.second, 1);
    EXPECT_FALSE(wallet.nPqRescanHeight.has_value());

    ASSERT_TRUE(wallet.Unlock(passphrase));
    EXPECT_EQ(wallet.mapPqKeys.count(next), 1);
    EXPECT_TRUE(wallet.mapPqPendingWatch.empty());
    // walletpassphrase rescans from there for the payments the locked wallet missed.
    EXPECT_EQ(wallet.nPqRescanHeight, 1);
}

// A wallet transaction spends a PQ coin of a key that the wallet watches only later: when
// the window reaches the key, the funding transaction's credit and the spender's cached
// debit both count the PQ coin.
TEST(WalletPq, NewKeyRefreshesCachedDebit)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto account = wallet.GenerateNewUnifiedSpendingKey().second;
    auto first = IssuePq(wallet, account);
    auto seedFp = wallet.GetMnemonicHDChain().value().GetSeedFingerprint();
    CKey key = AddTestCKeyToKeyStore(wallet);
    CScript mine = GetScriptForDestination(key.GetPubKey().GetID());

    // The funding transaction pays a legacy coin and a PQ coin to index 1, which the
    // wallet does not watch yet. The spend of the PQ coin pays change to a legacy key, so
    // the wallet holds it, but its debit does not count the PQ coin yet.
    auto derived = PqDeriveKey(Params().NetworkIDString(), wallet.GetMnemonicSeed().value(),
        PqKeyOrigin(seedFp, account, 1), PqKeyMode::Regular);
    uint256 nextCommitment = std::get<PqKeyRecord>(PqCommitKey(std::get<PqDerivedKey>(derived))).commitment;
    auto funding = BuildV7({}, {{25000, nextCommitment}}, {{40000, mine}});
    const auto& funded = chain.Mine({funding});
    ASSERT_TRUE(Sync(wallet, funding, &funded));
    auto spend = BuildV7({{COutPoint(funding.GetHash(), 1), 25000}}, {}, {{10000, mine}});
    const auto& spent = chain.Mine({spend});
    ASSERT_TRUE(Sync(wallet, spend, &spent));
    EXPECT_EQ(wallet.mapWallet.at(spend.GetHash()).GetDebit(ISMINE_SPENDABLE), 0);
    const auto& wtxFunding = wallet.mapWallet.at(funding.GetHash());
    EXPECT_EQ(wtxFunding.GetCredit(std::nullopt, ISMINE_SPENDABLE), 40000);

    // A settled payment to index 0 moves the window to index 1.
    auto payment = BuildV7({}, {{70000, first.first.GetPqReceiver().value().commitment}});
    const auto& paid = chain.Mine({payment});
    ASSERT_TRUE(Sync(wallet, payment, &paid));
    chain.Extend(99);
    wallet.UpdatePqWatchWindow();
    ASSERT_EQ(wallet.mapPqKeys.count(PqKeyOrigin(seedFp, account, 1)), 1);

    EXPECT_EQ(wallet.mapPqCoins.count(COutPoint(funding.GetHash(), 1)), 1);
    EXPECT_EQ(wtxFunding.GetCredit(std::nullopt, ISMINE_SPENDABLE), 65000);
    EXPECT_EQ(wallet.mapWallet.at(spend.GetHash()).GetDebit(ISMINE_SPENDABLE), 25000);
    EXPECT_TRUE(wallet.IsSpent(funding.GetHash(), 1, std::nullopt));
}

// case-208 (nu8-252, nu8-364, nu8-366): the wallet's own PQ spend expires unmined, and
// separately a conflicting spend by another holder of the seed is mined and then dropped.
// Each time the coin returns as spendable, and it is never counted twice.
TEST(WalletPq, ConflictReturnsCoin)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto account = wallet.GenerateNewUnifiedSpendingKey().second;
    uint256 commitment = IssuePq(wallet, account).first.GetPqReceiver().value().commitment;
    auto payment = BuildV7({}, {{70000, commitment}});
    const auto& paid = chain.Mine({payment});
    ASSERT_TRUE(Sync(wallet, payment, &paid));
    const COutPoint coin(payment.GetHash(), payment.vout.size());
    const int paidHeight = chainActive.Height();

    // The wallet's own spend, unmined in the mempool, spends the coin.
    auto own = BuildV7({{coin, 70000}}, {{60000, Commitment(3)}});
    AddToMempool(own);
    ASSERT_TRUE(Sync(wallet, own));
    EXPECT_TRUE(wallet.IsSpent(coin.hash, coin.n, std::nullopt));
    EXPECT_TRUE(PqCoins(wallet, account).empty());

    // It expires: it leaves the mempool unmined, and the coin returns.
    RemoveFromMempool(own);
    EXPECT_EQ(wallet.mapWallet.at(own.GetHash()).GetDepthInMainChain(std::nullopt), -1);
    EXPECT_FALSE(wallet.IsSpent(coin.hash, coin.n, std::nullopt));
    EXPECT_EQ(PqCoins(wallet, account).size(), 1);

    // A conflicting spend by another holder of the seed is mined.
    auto other = BuildV7({{coin, 70000}}, {{65000, Commitment(4)}});
    const auto& conflicted = chain.Mine({other});
    ASSERT_TRUE(Sync(wallet, other, &conflicted));
    EXPECT_TRUE(wallet.IsSpent(coin.hash, coin.n, std::nullopt));
    EXPECT_TRUE(PqCoins(wallet, account).empty());
    auto conflicts = wallet.mapWallet.at(own.GetHash()).GetConflicts();
    EXPECT_EQ(conflicts, std::set<uint256>({other.GetHash()}));

    // The block with the conflicting spend leaves the chain: the coin returns once.
    chain.Rewind(paidHeight);
    ASSERT_TRUE(Sync(wallet, other));
    auto coins = PqCoins(wallet, account);
    ASSERT_EQ(coins.size(), 1);
    EXPECT_EQ(coins[0].outpoint, coin);
    EXPECT_EQ(coins[0].value, 70000);
}

// Mixed legacy+PQ v7 coinbase: GetImmatureCredit counts only the legacy coinbase output
// and leaves the PQ output out (wd-8).
TEST(WalletPq, MixedCoinbaseImmatureCredit)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto account = wallet.GenerateNewUnifiedSpendingKey().second;
    uint256 commitment = IssuePq(wallet, account).first.GetPqReceiver().value().commitment;
    CKey legacyKey = AddTestCKeyToKeyStore(wallet);
    CScript legacyScript = GetScriptForDestination(legacyKey.GetPubKey().GetID());

    const CAmount legacyVal = 100000;
    const CAmount pqVal = 312400000;
    auto coinbase = BuildV7Coinbase(
        chainActive.Height() + 1, pqVal, commitment, {{legacyVal, legacyScript}});
    const auto& block = chain.Mine({coinbase});
    ASSERT_TRUE(Sync(wallet, coinbase, &block));

    const auto& wtx = wallet.mapWallet.at(coinbase.GetHash());
    EXPECT_EQ(wallet.GetCredit(coinbase, ISMINE_SPENDABLE), legacyVal + pqVal);
    EXPECT_EQ(wallet.GetPqCredit(coinbase), pqVal);
    EXPECT_EQ(wtx.GetImmatureCredit(std::nullopt, false), legacyVal);
    EXPECT_EQ(wtx.GetImmatureCredit(std::nullopt, true), legacyVal);
    EXPECT_EQ(wallet.GetLegacyBalance(ISMINE_SPENDABLE, 0), 0);

    // At depth 100, PQ coinbase is mature for FindSpendableInputs while legacy stays immature.
    chain.Extend(99);
    EXPECT_EQ(wtx.GetDepthInMainChain(std::nullopt), 100);
    EXPECT_EQ(PqCoins(wallet, account, TransparentCoinbasePolicy::Allow).size(), 1);
    EXPECT_EQ(wtx.GetImmatureCredit(std::nullopt, false), legacyVal);
    EXPECT_EQ(wallet.GetLegacyBalance(ISMINE_SPENDABLE, 0), 0);

    // At depth 101, legacy coinbase matures and still excludes the PQ coin.
    chain.Extend(1);
    EXPECT_EQ(wtx.GetImmatureCredit(std::nullopt, false), 0);
    EXPECT_EQ(wallet.GetLegacyBalance(ISMINE_SPENDABLE, 0), legacyVal);
}

// ZTXOSelectorForAddress + FindSpendableInputs privacy policies for PQ-only and
// PQ+Orchard Unified Addresses: ShieldedOnly excludes PQ, ShieldedWithSingleTransparentAddress
// and std::nullopt select only that UA's PQ receiver (never another PQ address in the same
// account), and AnyAddresses selects all PQ addresses of the account.
TEST(WalletPq, SelectorPoliciesForPqUnifiedAddresses)
{
    RegtestNU8 regtest;
    ScopedFileWallet fileWallet;
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    // Account 0: issue Orchard index 0 first so its PQ UAs are PQ-only ({PQ}).
    auto accountOnly = wallet.GenerateNewUnifiedSpendingKey().second;
    (void) wallet.GenerateUnifiedAddress(accountOnly, {ReceiverType::Orchard});
    auto uaOnly0 = IssuePq(wallet, accountOnly, {ReceiverType::PQ, ReceiverType::Orchard}).first;
    ASSERT_FALSE(uaOnly0.GetOrchardReceiver().has_value());
    ASSERT_TRUE(uaOnly0.GetPqReceiver().has_value());

    // Account 1: fresh account so its PQ UAs are PQ+Orchard ({PQ, Orchard}).
    auto accountPaired = wallet.GenerateNewUnifiedSpendingKey().second;
    auto uaPaired0 = IssuePq(wallet, accountPaired, {ReceiverType::PQ, ReceiverType::Orchard}).first;
    ASSERT_TRUE(uaPaired0.GetOrchardReceiver().has_value());
    ASSERT_TRUE(uaPaired0.GetPqReceiver().has_value());

    // Pay index 0 of both accounts and reach issue settlement depth (1,000) so index 1 can be issued.
    auto pay0 = BuildV7({}, {
        {50000, uaOnly0.GetPqReceiver().value().commitment},
        {60000, uaPaired0.GetPqReceiver().value().commitment},
    });
    const auto& block0 = chain.Mine({pay0});
    ASSERT_TRUE(Sync(wallet, pay0, &block0));
    chain.Extend(PQ_ISSUE_SETTLEMENT_DEPTH - 1);

    // Issue index 1 in both accounts (for accountOnly, also show Orchard 1 first so uaOnly1 is PQ-only).
    (void) wallet.GenerateUnifiedAddress(accountOnly, {ReceiverType::Orchard}, diversifier_index_t(1));
    auto uaOnly1 = IssuePq(wallet, accountOnly, {ReceiverType::PQ, ReceiverType::Orchard}).first;
    ASSERT_FALSE(uaOnly1.GetOrchardReceiver().has_value());
    ASSERT_TRUE(uaOnly1.GetPqReceiver().has_value());

    auto uaPaired1 = IssuePq(wallet, accountPaired, {ReceiverType::PQ, ReceiverType::Orchard}).first;
    ASSERT_TRUE(uaPaired1.GetOrchardReceiver().has_value());
    ASSERT_TRUE(uaPaired1.GetPqReceiver().has_value());

    // Pay index 1 of both accounts.
    auto pay1 = BuildV7({}, {
        {30000, uaOnly1.GetPqReceiver().value().commitment},
        {40000, uaPaired1.GetPqReceiver().value().commitment},
    });
    const auto& block1 = chain.Mine({pay1});
    ASSERT_TRUE(Sync(wallet, pay1, &block1));

    const COutPoint coinOnly0(pay0.GetHash(), pay0.vout.size() + 0);
    const COutPoint coinPaired0(pay0.GetHash(), pay0.vout.size() + 1);
    const COutPoint coinOnly1(pay1.GetHash(), pay1.vout.size() + 0);
    const COutPoint coinPaired1(pay1.GetHash(), pay1.vout.size() + 1);

    // 1. ShieldedOnly: PQ-only UA returns std::nullopt; PQ+Orchard selects Orchard only (no PQ coins).
    EXPECT_FALSE(wallet.ZTXOSelectorForAddress(
        uaOnly0, true, TransparentCoinbasePolicy::Allow,
        UnifiedAccountSpendingPolicy::ShieldedOnly).has_value());

    auto pairedShielded = wallet.ZTXOSelectorForAddress(
        uaPaired0, true, TransparentCoinbasePolicy::Allow,
        UnifiedAccountSpendingPolicy::ShieldedOnly);
    ASSERT_TRUE(pairedShielded.has_value());
    ASSERT_TRUE(std::holds_alternative<AccountZTXOPattern>(pairedShielded->GetPattern()));
    EXPECT_EQ(std::get<AccountZTXOPattern>(pairedShielded->GetPattern()).GetReceiverTypes(),
              std::set<ReceiverType>({ReceiverType::Orchard}));
    EXPECT_FALSE(pairedShielded->SelectsPq());
    EXPECT_TRUE(pairedShielded->SelectsOrchard());
    EXPECT_TRUE(wallet.FindSpendableInputs(pairedShielded.value(), 0, std::nullopt).pqCoins.empty());

    // 2. ShieldedWithSingleTransparentAddress and std::nullopt: keep UA directly and select
    //    ONLY the coin paying that UA's PQ receiver (never another PQ address of the account).
    for (auto policy : std::vector<std::optional<UnifiedAccountSpendingPolicy>>{
             UnifiedAccountSpendingPolicy::ShieldedWithSingleTransparentAddress,
             std::nullopt}) {
        auto selOnly0 = wallet.ZTXOSelectorForAddress(uaOnly0, true, TransparentCoinbasePolicy::Allow, policy);
        ASSERT_TRUE(selOnly0.has_value());
        ASSERT_TRUE(std::holds_alternative<UnifiedAddress>(selOnly0->GetPattern()));
        EXPECT_TRUE(selOnly0->SelectsPq());
        EXPECT_FALSE(selOnly0->SelectsOrchard());
        auto inputsOnly0 = wallet.FindSpendableInputs(selOnly0.value(), 0, std::nullopt);
        ASSERT_EQ(inputsOnly0.pqCoins.size(), 1);
        EXPECT_EQ(inputsOnly0.pqCoins[0].outpoint, coinOnly0);
        EXPECT_EQ(inputsOnly0.GetPqTotal(), 50000);

        auto selOnly1 = wallet.ZTXOSelectorForAddress(uaOnly1, true, TransparentCoinbasePolicy::Allow, policy);
        ASSERT_TRUE(selOnly1.has_value());
        auto inputsOnly1 = wallet.FindSpendableInputs(selOnly1.value(), 0, std::nullopt);
        ASSERT_EQ(inputsOnly1.pqCoins.size(), 1);
        EXPECT_EQ(inputsOnly1.pqCoins[0].outpoint, coinOnly1);
        EXPECT_EQ(inputsOnly1.GetPqTotal(), 30000);

        auto selPaired0 = wallet.ZTXOSelectorForAddress(uaPaired0, true, TransparentCoinbasePolicy::Allow, policy);
        ASSERT_TRUE(selPaired0.has_value());
        ASSERT_TRUE(std::holds_alternative<UnifiedAddress>(selPaired0->GetPattern()));
        EXPECT_TRUE(selPaired0->SelectsPq());
        EXPECT_TRUE(selPaired0->SelectsOrchard());
        auto inputsPaired0 = wallet.FindSpendableInputs(selPaired0.value(), 0, std::nullopt);
        ASSERT_EQ(inputsPaired0.pqCoins.size(), 1);
        EXPECT_EQ(inputsPaired0.pqCoins[0].outpoint, coinPaired0);
        EXPECT_EQ(inputsPaired0.GetPqTotal(), 60000);

        auto selPaired1 = wallet.ZTXOSelectorForAddress(uaPaired1, true, TransparentCoinbasePolicy::Allow, policy);
        ASSERT_TRUE(selPaired1.has_value());
        auto inputsPaired1 = wallet.FindSpendableInputs(selPaired1.value(), 0, std::nullopt);
        ASSERT_EQ(inputsPaired1.pqCoins.size(), 1);
        EXPECT_EQ(inputsPaired1.pqCoins[0].outpoint, coinPaired1);
        EXPECT_EQ(inputsPaired1.GetPqTotal(), 40000);
    }

    // TransparentCoinbasePolicy::Require is allowed for a PQ UA selector since SelectsPq() is true.
    auto reqCoinbase = wallet.ZTXOSelectorForAddress(
        uaOnly0, true, TransparentCoinbasePolicy::Require,
        UnifiedAccountSpendingPolicy::ShieldedWithSingleTransparentAddress);
    ASSERT_TRUE(reqCoinbase.has_value());
    EXPECT_TRUE(reqCoinbase->SelectsPq());
    EXPECT_TRUE(wallet.FindSpendableInputs(reqCoinbase.value(), 0, std::nullopt).pqCoins.empty());

    // 3. AnyAddresses: AccountZTXOPattern selects BOTH PQ addresses of the account.
    auto selOnlyAny = wallet.ZTXOSelectorForAddress(
        uaOnly0, true, TransparentCoinbasePolicy::Allow,
        UnifiedAccountSpendingPolicy::AnyAddresses);
    ASSERT_TRUE(selOnlyAny.has_value());
    ASSERT_TRUE(std::holds_alternative<AccountZTXOPattern>(selOnlyAny->GetPattern()));
    EXPECT_TRUE(selOnlyAny->SelectsPq());
    EXPECT_FALSE(selOnlyAny->SelectsOrchard());
    auto inputsOnlyAny = wallet.FindSpendableInputs(selOnlyAny.value(), 0, std::nullopt);
    EXPECT_EQ(inputsOnlyAny.pqCoins.size(), 2);
    EXPECT_EQ(inputsOnlyAny.GetPqTotal(), 80000);

    auto selPairedAny = wallet.ZTXOSelectorForAddress(
        uaPaired0, true, TransparentCoinbasePolicy::Allow,
        UnifiedAccountSpendingPolicy::AnyAddresses);
    ASSERT_TRUE(selPairedAny.has_value());
    ASSERT_TRUE(std::holds_alternative<AccountZTXOPattern>(selPairedAny->GetPattern()));
    EXPECT_TRUE(selPairedAny->SelectsPq());
    EXPECT_TRUE(selPairedAny->SelectsOrchard());
    auto inputsPairedAny = wallet.FindSpendableInputs(selPairedAny.value(), 0, std::nullopt);
    EXPECT_EQ(inputsPairedAny.pqCoins.size(), 2);
    EXPECT_EQ(inputsPairedAny.GetPqTotal(), 100000);
}

// Watch-window edge cases:
// - maxDepth == 0 (missing index 0) sets rescanHeight = 0 instead of chainActive.Height() + 1;
// - queued rescanHeight is lowered even when windowEnd is unchanged;
// - DerivePqWatchKeys returns false on derivation error (does not set nPqRescanHeight);
// - RescanForPqWatchKeys handles an empty chain and pruned blocks without asserting or throwing.
TEST(WalletPq, WatchWindowEdgeCases)
{
    RegtestNU8 regtest;
    const std::string file = "wallet_pq_edge_cases.dat";
    struct RemoveFile {
        std::string name;
        ~RemoveFile() { fs::remove(name); fs::remove(name + ".rewrite"); }
    } removeFile{file};
    ScopedFileWallet fileWallet(file);
    CWallet& wallet = *fileWallet.wallet;
    LOCK2(cs_main, wallet.cs_wallet);
    FakeChain chain;

    auto seedFp = wallet.GetMnemonicHDChain().value().GetSeedFingerprint();
    // Account 0: simulate a missing index 0 (e.g. salvaged pqaccount without pqkey 0).
    auto accountMissing0 = wallet.GenerateNewUnifiedSpendingKey().second;
    wallet.mapPqAccounts[std::make_pair(seedFp, accountMissing0)] = PqAccount(PqKeyMode::Regular);

    // Account 1: normal account with index 0 issued.
    auto account1 = wallet.GenerateNewUnifiedSpendingKey().second;
    auto ua1 = IssuePq(wallet, account1);
    uint256 c0 = ua1.first.GetPqReceiver().value().commitment;

    // Mine an earlier payment block (which we will sync later) and a later payment block,
    // then advance until the later payment reaches depth 100.
    chain.Extend(9);
    auto earlierPay = BuildV7({}, {{15000, c0}});
    const auto& earlierBlock = chain.Mine({earlierPay});
    const int earlierHeight = chainActive.Height();
    chain.Extend(38);
    auto laterPay = BuildV7({}, {{70000, c0}});
    const auto& laterBlock = chain.Mine({laterPay});
    const int laterHeight = chainActive.Height();
    ASSERT_TRUE(Sync(wallet, laterPay, &laterBlock));
    chain.Extend(99); // laterPay has depth 100

    SecureString passphrase;
    passphrase.reserve(100);
    passphrase = "pq-edge";
    ASSERT_TRUE(wallet.EncryptWallet(passphrase));
    ASSERT_TRUE(wallet.IsLocked());

    // 1. maxDepth == 0 produces rescanHeight == 0 (not chainActive.Height() + 1).
    //    Account 1 queues (windowEnd = 2, rescanHeight = laterHeight).
    wallet.UpdatePqWatchWindow();
    auto pending0 = wallet.mapPqPendingWatch.at(std::make_pair(seedFp, accountMissing0));
    EXPECT_EQ(pending0.first, 1);
    EXPECT_EQ(pending0.second, 0);
    auto pending1 = wallet.mapPqPendingWatch.at(std::make_pair(seedFp, account1));
    EXPECT_EQ(pending1.first, 2);
    EXPECT_EQ(pending1.second, laterHeight);

    // 2. Discovering a deeper payment for the same windowEnd = 2 lowers pending rescanHeight.
    ASSERT_TRUE(Sync(wallet, earlierPay, &earlierBlock));
    wallet.UpdatePqWatchWindow();
    pending1 = wallet.mapPqPendingWatch.at(std::make_pair(seedFp, account1));
    EXPECT_EQ(pending1.first, 2);
    EXPECT_EQ(pending1.second, earlierHeight);

    // 3. If derivation fails (Mainnet is refused by PqDeriveKey), DerivePqWatchKeys returns
    //    false, keeps mapPqPendingWatch intact, and Unlock does not set nPqRescanHeight.
    {
        struct RestoreRegtest {
            ~RestoreRegtest() { SelectParams(CBaseChainParams::REGTEST); }
        } restoreRegtest;
        SelectParams(CBaseChainParams::MAIN);
        ASSERT_TRUE(wallet.Unlock(passphrase));
    }
    EXPECT_FALSE(wallet.nPqRescanHeight.has_value());
    EXPECT_EQ(wallet.mapPqKeys.count(PqKeyOrigin(seedFp, accountMissing0, 0)), 0);
    EXPECT_EQ(wallet.mapPqKeys.count(PqKeyOrigin(seedFp, account1, 1)), 0);
    EXPECT_EQ(wallet.mapPqPendingWatch.size(), 2);

    // 4. Re-lock and unlock on regtest: now derivation succeeds and sets nPqRescanHeight = 0.
    ASSERT_TRUE(wallet.Lock());
    ASSERT_TRUE(wallet.Unlock(passphrase));
    EXPECT_EQ(wallet.mapPqKeys.count(PqKeyOrigin(seedFp, accountMissing0, 0)), 1);
    EXPECT_EQ(wallet.mapPqKeys.count(PqKeyOrigin(seedFp, account1, 1)), 1);
    EXPECT_TRUE(wallet.mapPqPendingWatch.empty());
    ASSERT_TRUE(wallet.nPqRescanHeight.has_value());
    EXPECT_EQ(wallet.nPqRescanHeight.value(), 0);

    // 5. RescanForPqWatchKeys on an empty chain must return without asserting and keep nPqRescanHeight.
    CBlockIndex* savedTip = chainActive.Tip();
    chainActive.SetTip(nullptr);
    wallet.RescanForPqWatchKeys();
    EXPECT_EQ(wallet.nPqRescanHeight, 0);
    chainActive.SetTip(savedTip);

    // 6. RescanForPqWatchKeys when blocks lack BLOCK_HAVE_DATA (pruned) must warn and return
    //    without throwing, preserving nPqRescanHeight.
    EXPECT_NO_THROW(wallet.RescanForPqWatchKeys());
    EXPECT_EQ(wallet.nPqRescanHeight, 0);
}
