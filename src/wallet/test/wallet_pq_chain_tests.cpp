// Copyright (c) 2026 The Zcash developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php .

#include "test/nu8_chain_setup.h"

#include "fs.h"
#include "script/standard.h"
#include "streams.h"
#include "txmempool.h"
#include "wallet/db.h"
#include "wallet/pq_wallet.h"
#include "wallet/wallet.h"

#include <rust/bridge.h>

#include <memory>

// Lane im-wallet-3: the wallet follows PQ coins across a rescan and a reorg of a regtest
// chain mined across the NU8 height (ZIP 333 "Window", wd-21; case-204, case-205,
// case-167). Funding transactions spend P2SH(OP_TRUE) legacy coins, and PQ spends are
// signed with the wallet's real PQ key via `wallet_v7::new_builder`.

#ifdef ENABLE_MINING

using namespace libzcash;

namespace {

constexpr uint32_t SEQUENCE_FINAL = 0xffffffff;

const CScript& OpTrue()
{
    static const CScript script = CScript() << OP_TRUE;
    return script;
}

const CScript& P2shOpTrue()
{
    static const CScript script = GetScriptForDestination(CScriptID(OpTrue()));
    return script;
}

std::vector<uint8_t> ToBytes(const CScript& script)
{
    return std::vector<uint8_t>(script.begin(), script.end());
}

std::array<uint8_t, 32> RawBytes(const uint256& hash)
{
    std::array<uint8_t, 32> out;
    std::copy(hash.begin(), hash.end(), out.begin());
    return out;
}

uint256 ForeignCommitment(uint32_t index)
{
    auto bytes = v7_test::pq_commitment(index);
    uint256 out;
    std::copy(bytes.begin(), bytes.end(), out.begin());
    return out;
}

/** A coin that a test transaction spends, with its value. */
struct Spent {
    COutPoint prevout;
    CAmount value;
};

/**
 * A v7 funding transaction with no fee that spends `legacyInput` (a P2SH(OP_TRUE) coin),
 * pays `pqOutputs`, and returns the rest to P2SH(OP_TRUE) as legacy output 0.
 */
CMutableTransaction V7(
    const Spent& legacyInput,
    const std::vector<std::pair<CAmount, uint256>>& pqOutputs)
{
    const auto legacySig = ToBytes(CScript() << ToByteVector(OpTrue()));
    const auto p2sh = ToBytes(P2shOpTrue());

    auto builder = v7_test::new_builder();
    builder->set_header(NetworkUpgradeInfo[Consensus::UPGRADE_NU8].nBranchId, 0);
    CAmount change = legacyInput.value;
    builder->add_legacy_input(
        RawBytes(legacyInput.prevout.hash), legacyInput.prevout.n,
        {legacySig.data(), legacySig.size()}, SEQUENCE_FINAL, legacyInput.value);
    for (const auto& [value, commitment] : pqOutputs) {
        change -= value;
    }
    BOOST_REQUIRE(change >= 0);
    if (change > 0) {
        builder->add_legacy_output(change, {p2sh.data(), p2sh.size()});
    }
    for (const auto& [value, commitment] : pqOutputs) {
        builder->add_pq_output(value, RawBytes(commitment));
    }

    const auto bytes = builder->build();
    CDataStream ss(
        reinterpret_cast<const char*>(bytes.data()),
        reinterpret_cast<const char*>(bytes.data() + bytes.size()),
        SER_NETWORK, PROTOCOL_VERSION);
    CMutableTransaction mtx;
    ss >> mtx;
    BOOST_REQUIRE(mtx.v7Data.has_value());
    return mtx;
}

/**
 * A v7 transaction with fee 0 that spends `pqInput` (committed to `commitment`) using
 * `wallet`'s real ZIP 333 key (`account`, `index`, Regular mode) and pays `toCommitment`.
 */
CMutableTransaction SignedPqSpend(
    const CWallet& wallet,
    const Spent& pqInput,
    uint32_t account,
    uint32_t index,
    const uint256& commitment,
    const uint256& toCommitment)
{
    std::optional<MnemonicSeed> seed;
    {
        LOCK(wallet.cs_wallet);
        seed = wallet.GetMnemonicSeed();
    }
    BOOST_REQUIRE(seed.has_value());
    const auto rawSeed = seed->RawSeed();
    const uint32_t nextHeight = static_cast<uint32_t>(chainActive.Height() + 1);
    const uint32_t expiryHeight =
        CreateNewContextualCMutableTransaction(Params().GetConsensus(), nextHeight, false).nExpiryHeight;
    auto builder = wallet_v7::new_builder(
        *Params().RustNetwork(),
        nextHeight,
        expiryHeight,
        rust::Slice<const uint8_t>(),
        rust::Slice<const uint8_t>());
    builder->add_pq_input(
        Params().NetworkIDString(),
        rust::Slice<const uint8_t>(rawSeed.data(), rawSeed.size()),
        account,
        index,
        static_cast<uint8_t>(PqKeyMode::Regular),
        pqInput.prevout.hash.GetRawBytes(),
        pqInput.prevout.n,
        pqInput.value,
        PQ_SCHEME_BONSAI,
        commitment.GetRawBytes());
    builder->add_pq_output(
        PQ_SCHEME_BONSAI,
        toCommitment.GetRawBytes(),
        pqInput.value);
    const auto bytes = wallet_v7::build(std::move(builder), 0, rust::Slice<const uint8_t>());
    CDataStream ss(
        reinterpret_cast<const char*>(bytes.data()),
        reinterpret_cast<const char*>(bytes.data() + bytes.size()),
        SER_NETWORK, PROTOCOL_VERSION);
    CMutableTransaction mtx;
    ss >> mtx;
    BOOST_REQUIRE(mtx.v7Data.has_value());
    return mtx;
}

/** A regtest chain across NU8 with funding coins, and wallets in a mock database. */
struct WalletPqChainSetup : public Nu8ChainSetup {
    uint256 funding;
    CAmount fundValue = 0;
    std::vector<std::unique_ptr<CWallet>> wallets;

    WalletPqChainSetup() { bitdb.MakeMock(); }
    ~WalletPqChainSetup()
    {
        wallets.clear();
        bitdb.Flush(true);
        bitdb.Reset();
    }

    /** A new wallet with the mnemonic seed `seed`, or a random one, and one unified account. */
    CWallet& NewWallet(const std::optional<MnemonicSeed>& seed = std::nullopt)
    {
        wallets.push_back(std::make_unique<CWallet>(
            Params(), "wallet_pq_chain_" + std::to_string(wallets.size()) + ".dat"));
        CWallet& wallet = *wallets.back();
        bool firstRun;
        wallet.LoadWallet(firstRun);
        LOCK(wallet.cs_wallet);
        if (seed.has_value()) {
            BOOST_REQUIRE(wallet.SetMnemonicSeed(seed.value()));
            wallet.SetMnemonicHDChain(CHDChain(seed.value().Fingerprint(), GetTime()), false);
        } else {
            wallet.GenerateNewSeed();
        }
        BOOST_REQUIRE_EQUAL(wallet.GenerateNewUnifiedSpendingKey().second, 0);
        // Scan every block, as a restore from a backup older than the chain does.
        wallet.nTimeFirstKey = 1;
        return wallet;
    }

    /** Mines `txs` in the next block and requires it to become the tip. */
    void Mine(const std::vector<CMutableTransaction>& txs)
    {
        auto tmpl = Template();
        tmpl->block.vtx.resize(1);
        for (const auto& tx : txs) {
            tmpl->block.vtx.push_back(tx);
        }
        unsigned int extraNonce = 0;
        IncrementExtraNonce(tmpl.get(), chainActive.Tip(), extraNonce, Params().GetConsensus());
        CBlock block = tmpl->block;
        Solve(block);
        CValidationState state;
        ProcessNewBlock(state, Params(), NULL, &block, true, NULL);
        BOOST_REQUIRE_MESSAGE(
            chainActive.Tip()->GetBlockHash() == block.GetHash(),
            "block rejected: " + state.GetRejectReason());
        coinbaseTxns.push_back(block.vtx[0]);
    }

    /** Splits the coinbase of height 1 into four P2SH(OP_TRUE) coins, and mines to NU8. */
    void Fund()
    {
        MineTo(100);
        const auto& consensus = Params().GetConsensus();
        const CTransaction& prev = coinbaseTxns.at(0);
        const uint32_t branch = CurrentEpochBranchId(chainActive.Height() + 1, consensus);
        CMutableTransaction mtx;
        mtx.fOverwintered = true;
        mtx.nVersion = ZIP225_TX_VERSION;
        mtx.nVersionGroupId = ZIP225_VERSION_GROUP_ID;
        mtx.nConsensusBranchId = branch;
        mtx.vin.emplace_back(COutPoint(prev.GetHash(), 0));
        fundValue = prev.vout[0].nValue / 4;
        for (int i = 0; i < 4; i++) {
            mtx.vout.emplace_back(i == 3 ? prev.vout[0].nValue - 3 * fundValue : fundValue, P2shOpTrue());
        }
        const PrecomputedTransactionData txdata(mtx, {prev.vout[0]});
        BOOST_REQUIRE(SignSignature(
            keystore, prev.vout[0].scriptPubKey, mtx, txdata, 0, prev.vout[0].nValue, SIGHASH_ALL, branch));
        Mine({mtx});
        funding = CTransaction(mtx).GetHash();
        MineTo(nu8Height);
    }

    Spent FundCoin(uint32_t n) const
    {
        return {COutPoint(funding, n), fundValue};
    }

    /** The account's PQ coins that FindSpendableInputs selects. */
    static std::vector<PqCoin> PqCoins(const CWallet& wallet, AccountId account = 0)
    {
        LOCK2(cs_main, wallet.cs_wallet);
        auto selector = wallet.ZTXOSelectorForAccount(
            account, true, TransparentCoinbasePolicy::Allow, {ReceiverType::PQ});
        BOOST_REQUIRE(selector.has_value());
        return wallet.FindSpendableInputs(selector.value(), 0, std::nullopt).pqCoins;
    }

    /** Issues the account's PQ address at `index` and returns its commitment. */
    static uint256 IssuePq(CWallet& wallet, uint32_t index, AccountId account = 0)
    {
        LOCK2(cs_main, wallet.cs_wallet);
        auto result = wallet.GenerateUnifiedAddress(account, {ReceiverType::PQ}, diversifier_index_t(index));
        auto ua = std::get_if<std::pair<UnifiedAddress, diversifier_index_t>>(&result);
        BOOST_REQUIRE(ua != nullptr);
        return ua->first.GetPqReceiver().value().commitment;
    }

    /** The commitment of the account's key at `index`, as any holder of the seed derives it. */
    static uint256 DeriveCommitment(const CWallet& wallet, uint32_t index, AccountId account = 0)
    {
        PqKeyOrigin origin(wallet.GetMnemonicHDChain().value().GetSeedFingerprint(), account, index);
        auto derived = PqDeriveKey(
            Params().NetworkIDString(), wallet.GetMnemonicSeed().value(), origin, PqKeyMode::Regular);
        BOOST_REQUIRE(std::holds_alternative<PqDerivedKey>(derived));
        auto record = PqCommitKey(std::get<PqDerivedKey>(derived));
        BOOST_REQUIRE(std::holds_alternative<PqKeyRecord>(record));
        return std::get<PqKeyRecord>(record).commitment;
    }

    /** Scans the blocks from `height` to the tip into `wallet`. */
    static void Scan(CWallet& wallet, int height)
    {
        CBlockIndex* start;
        {
            LOCK(cs_main);
            start = chainActive[height];
        }
        BOOST_REQUIRE(wallet.ScanForWalletTransactions(start, true, false).has_value());
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(wallet_pq_chain_tests, WalletPqChainSetup)

// case-204 (nu8-229, nu8-366, nu8-383; wd-21): a wallet restored from a backup taken
// before PQ use re-derives index 0 and rescans. The rescan extends the watch window when
// it passes the settled payment to index 0, so it also finds the later payment to index 1,
// and the spend of the first coin.
BOOST_AUTO_TEST_CASE(rescan_extends_window)
{
    Fund();
    CWallet& original = NewWallet();
    const uint256 c0 = IssuePq(original, 0);
    // A second holder of the seed, which watches at the ZIP's depth of 100, pays index 1.
    const uint256 c1 = DeriveCommitment(original, 1);

    const auto pay0 = V7(FundCoin(0), {{70000, c0}});
    Mine({pay0});
    const int paidHeight = chainActive.Height();
    MineTo(paidHeight + 99);
    const auto pay1 = V7(FundCoin(1), {{30000, c1}});
    Mine({pay1});
    const COutPoint coin0(CTransaction(pay0).GetHash(), 1);
    const COutPoint coin1(CTransaction(pay1).GetHash(), 1);
    const auto spend0 = SignedPqSpend(original, {coin0, 70000}, 0, 0, c0, ForeignCommitment(5));
    Mine({spend0});
    Mine({});

    CWallet& restored = NewWallet(original.GetMnemonicSeed());
    BOOST_CHECK(IssuePq(restored, 0) == c0);
    BOOST_CHECK(PqCoins(restored).empty());
    Scan(restored, 1);

    LOCK2(cs_main, restored.cs_wallet);
    const auto seedFp = restored.GetMnemonicHDChain().value().GetSeedFingerprint();
    BOOST_CHECK_EQUAL(restored.mapPqCoins.size(), 2);
    BOOST_CHECK(restored.mapPqKeys.at(PqKeyOrigin(seedFp, 0, 1)).commitment == c1);
    BOOST_CHECK(restored.mapPqKeys.at(PqKeyOrigin(seedFp, 0, 1)).mode == PqKeyMode::Regular);
    BOOST_CHECK(restored.GetPqAccount(0).value().mode == PqKeyMode::Regular);
    BOOST_CHECK(restored.IsSpent(coin0.hash, coin0.n, std::nullopt));
    BOOST_CHECK(restored.mapWallet.count(CTransaction(spend0).GetHash()) == 1);
    const auto coins = PqCoins(restored);
    BOOST_REQUIRE_EQUAL(coins.size(), 1);
    BOOST_CHECK(coins[0].outpoint == coin1);
    BOOST_CHECK_EQUAL(coins[0].value, 30000);
    // The payment to index 1 has not settled, so index 2 is not watched yet.
    BOOST_CHECK_EQUAL(restored.mapPqKeys.count(PqKeyOrigin(seedFp, 0, 2)), 0);
}

// case-205 and case-167 (nu8-366): a reorg drops a block that holds a PQ payment to the
// wallet and the wallet's PQ spend of an older coin. The payment leaves the wallet's coins,
// the spent coin returns, and the spend no longer counts. A restore that rescans after the
// reorg agrees.
BOOST_AUTO_TEST_CASE(reorg_restores_coin)
{
    Fund();
    CWallet& wallet = NewWallet();
    const uint256 c0 = IssuePq(wallet, 0);

    const auto pay = V7(FundCoin(0), {{70000, c0}});
    Mine({pay});
    const COutPoint kept(CTransaction(pay).GetHash(), 1);
    Scan(wallet, chainActive.Height());
    BOOST_REQUIRE_EQUAL(PqCoins(wallet).size(), 1);

    const auto payAgain = V7(FundCoin(1), {{30000, c0}});
    const auto spend = SignedPqSpend(wallet, {kept, 70000}, 0, 0, c0, ForeignCommitment(6));
    Mine({payAgain, spend});
    const COutPoint dropped(CTransaction(payAgain).GetHash(), 1);
    Scan(wallet, chainActive.Height());
    {
        LOCK2(cs_main, wallet.cs_wallet);
        BOOST_CHECK(wallet.IsSpent(kept.hash, kept.n, std::nullopt));
        BOOST_CHECK_EQUAL(wallet.mapWallet.at(CTransaction(spend).GetHash()).GetDebit(ISMINE_SPENDABLE), 70000);
    }
    auto coins = PqCoins(wallet);
    BOOST_REQUIRE_EQUAL(coins.size(), 1);
    BOOST_CHECK(coins[0].outpoint == dropped);

    // Zakura's best chain drops the block, and the mempool does not keep its transactions.
    {
        LOCK(cs_main);
        CValidationState state;
        BOOST_REQUIRE(InvalidateBlock(state, Params(), chainActive.Tip()));
    }
    mempool.clear();
    Mine({});
    Mine({});

    {
        LOCK2(cs_main, wallet.cs_wallet);
        BOOST_CHECK(!wallet.IsSpent(kept.hash, kept.n, std::nullopt));
        BOOST_CHECK_EQUAL(wallet.mapWallet.at(CTransaction(spend).GetHash()).GetDepthInMainChain(std::nullopt), -1);
        BOOST_CHECK_EQUAL(wallet.mapWallet.at(CTransaction(payAgain).GetHash()).GetDepthInMainChain(std::nullopt), -1);
        BOOST_CHECK_EQUAL(wallet.GetPqPaymentDepths(0).at(0), 3);
    }
    coins = PqCoins(wallet);
    BOOST_REQUIRE_EQUAL(coins.size(), 1);
    BOOST_CHECK(coins[0].outpoint == kept);
    BOOST_CHECK_EQUAL(coins[0].value, 70000);

    // case-167: a wallet restored now rescans Zakura's best chain and finds the same coin.
    CWallet& restored = NewWallet(wallet.GetMnemonicSeed());
    BOOST_CHECK(IssuePq(restored, 0) == c0);
    Scan(restored, 1);
    coins = PqCoins(restored);
    BOOST_REQUIRE_EQUAL(coins.size(), 1);
    BOOST_CHECK(coins[0].outpoint == kept);
    BOOST_CHECK_EQUAL(restored.mapPqCoins.size(), 1);
}

// ZIP 333 "Window" (wd-5): a locked wallet cannot derive the key that the window reaches,
// so it drops a payment to that key. At unlock it derives the key and rescans from the
// payment that moved the window, as walletpassphrase does, and finds the dropped payment.
BOOST_AUTO_TEST_CASE(unlock_rescans_for_new_keys)
{
    Fund();
    CWallet& wallet = NewWallet();
    // EncryptWallet rewrites the wallet file outside the mock database, in the working
    // directory; remove it afterwards.
    struct RemoveFile {
        std::string name;
        ~RemoveFile() { fs::remove(name); fs::remove(name + ".rewrite"); }
    } removeFile{wallet.strWalletFile};
    const uint256 c0 = IssuePq(wallet, 0);
    const uint256 c1 = DeriveCommitment(wallet, 1);

    SecureString passphrase;
    passphrase.reserve(100);
    passphrase = "pq-watch";
    BOOST_REQUIRE(wallet.EncryptWallet(passphrase));
    BOOST_REQUIRE(wallet.IsLocked());

    const auto pay0 = V7(FundCoin(0), {{70000, c0}});
    Mine({pay0});
    const int paidHeight = chainActive.Height();
    Scan(wallet, paidHeight);
    MineTo(paidHeight + 99);
    const auto pay1 = V7(FundCoin(1), {{30000, c1}});
    Mine({pay1});
    const COutPoint coin1(CTransaction(pay1).GetHash(), 1);
    {
        LOCK2(cs_main, wallet.cs_wallet);
        wallet.UpdatePqWatchWindow();
        BOOST_CHECK(!wallet.IsMine(CTransaction(pay1)));
    }
    BOOST_CHECK_EQUAL(PqCoins(wallet).size(), 1);

    LOCK2(cs_main, wallet.cs_wallet);
    BOOST_REQUIRE(wallet.Unlock(passphrase));
    BOOST_CHECK(wallet.nPqRescanHeight == paidHeight);
    wallet.RescanForPqWatchKeys();
    BOOST_CHECK(!wallet.nPqRescanHeight.has_value());
    BOOST_CHECK(wallet.mapPqCoins.count(coin1) == 1);
    BOOST_CHECK_EQUAL(PqCoins(wallet).size(), 2);
}

BOOST_AUTO_TEST_SUITE_END()

#endif // ENABLE_MINING
