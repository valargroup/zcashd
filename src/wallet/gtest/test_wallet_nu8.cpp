// Copyright (c) 2026 The Zcash developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php .

#include <gtest/gtest.h>

#include "chainparams.h"
#include "clientversion.h"
#include "consensus/merkle.h"
#include "consensus/upgrades.h"
#include "consensus/validation.h"
#include "gtest/utils.h"
#include "main.h"
#include "primitives/block.h"
#include "primitives/transaction.h"
#include "script/standard.h"
#include "streams.h"
#include "transaction_builder.h"
#include "util/test.h"
#include "version.h"
#include "wallet/db.h"
#include "wallet/wallet.h"
#include "wallet/wallet_tx_builder.h"
#include "zip317.h"

#include <rust/bridge.h>

#include <array>
#include <ios>
#include <memory>
#include <vector>

// Lane im-wallet-1: the wallet reads v7 transactions (ZIP 248) and applies the ZIP 219
// wallet rules from NU8. A v7 transaction's `vout` holds only its legacy outputs, so a
// legacy output is (txid, i) with i < n, and the PQ output j has index n + j (nu8-61).

using namespace libzcash;

namespace {

constexpr uint32_t NU8_BRANCH_ID = 0x42e13092;
constexpr uint32_t NU7_BRANCH_ID = 0x77190ad9;

using Bytes = std::vector<uint8_t>;

rust::Slice<const uint8_t> Slice(const Bytes& bytes)
{
    return {bytes.data(), bytes.size()};
}

Bytes ToBytes(const CScript& script)
{
    return Bytes(script.begin(), script.end());
}

Bytes ToBytes(const rust::Vec<uint8_t>& vec)
{
    return Bytes(vec.begin(), vec.end());
}

std::array<uint8_t, 32> Filled(uint8_t byte)
{
    std::array<uint8_t, 32> out;
    out.fill(byte);
    return out;
}

CTransaction ParseTx(const Bytes& bytes)
{
    CDataStream ss(
        reinterpret_cast<const char*>(bytes.data()),
        reinterpret_cast<const char*>(bytes.data() + bytes.size()),
        SER_NETWORK, PROTOCOL_VERSION);
    CTransaction tx;
    ss >> tx;
    return tx;
}

Bytes Serialize(const CTransaction& tx)
{
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << tx;
    return Bytes(ss.begin(), ss.end());
}

/** The little-endian encoding of `value`, as v7 encodes value pool deltas. */
Bytes LittleEndian(int64_t value)
{
    Bytes out(8);
    for (size_t i = 0; i < 8; i++) {
        out[i] = (static_cast<uint64_t>(value) >> (8 * i)) & 0xff;
    }
    return out;
}

/** A scriptSig that spends a P2SH(OP_TRUE) coin. */
Bytes OpTrueScriptSig()
{
    CScript redeem = CScript() << OP_TRUE;
    return ToBytes(CScript() << ToByteVector(redeem));
}

/**
 * A wallet backed by a file in a mock database environment, so that AddToWallet can
 * write transactions to wallet.dat.
 */
class ScopedFileWallet
{
public:
    std::unique_ptr<CWallet> wallet;

    ScopedFileWallet()
    {
        bitdb.Flush(true);
        bitdb.Reset();
        bitdb.MakeMock();
        wallet = std::make_unique<CWallet>(Params(), "wallet_nu8.dat");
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

/** Makes `block` the chain tip for the scope of the object. */
class ScopedFakeTip
{
    uint256 hash;
    CBlockIndex index;
    CBlockIndex* previous;

public:
    explicit ScopedFakeTip(const CBlock& block) :
        hash(block.GetHash()), index(block), previous(chainActive.Tip())
    {
        mapBlockIndex.insert(std::make_pair(hash, &index));
        chainActive.SetTip(&index);
    }
    ~ScopedFakeTip()
    {
        chainActive.SetTip(previous);
        mapBlockIndex.erase(hash);
    }
    ScopedFakeTip(const ScopedFakeTip&) = delete;
    ScopedFakeTip& operator=(const ScopedFakeTip&) = delete;
};

/** The fee of the transaction that V7PayingLegacyAndPq builds. */
constexpr int64_t V7_FEE = 200000 - 40000 - 2 * 50000;

/**
 * A v7 transaction that spends a P2SH(OP_TRUE) coin of 200,000 zatoshis into one legacy
 * output of 40,000 to `legacyScript` (index 0), two PQ outputs of 50,000 each (indices 1
 * and 2), and a fee of V7_FEE.
 */
rust::Box<v7_test::V7TestBuilder> V7PayingLegacyAndPq(const CScript& legacyScript)
{
    auto builder = v7_test::new_builder();
    builder->set_header(NU8_BRANCH_ID, 100);
    auto scriptSig = OpTrueScriptSig();
    builder->add_legacy_input(Filled(0x11), 0, Slice(scriptSig), 0xffffffff, 200000);
    auto script = ToBytes(legacyScript);
    builder->add_legacy_output(40000, Slice(script));
    builder->add_pq_output(50000, v7_test::pq_commitment(0));
    builder->add_pq_output(50000, v7_test::pq_commitment(1));
    builder->set_fee(V7_FEE);
    return builder;
}

} // namespace

// case-157: a v7 transaction pays the wallet through a legacy output, and the wallet
// credits it like the output of any other version.
TEST(WalletV7, CreditsLegacyOutputOfV7)
{
    const auto& consensus = RegtestActivateNU8(false);
    {
        ScopedFileWallet fileWallet;
        CWallet& wallet = *fileWallet.wallet;
        LOCK2(cs_main, wallet.cs_wallet);
        CKey key = AddTestCKeyToKeyStore(wallet);
        auto script = GetScriptForDestination(key.GetPubKey().GetID());

        auto tx = ParseTx(ToBytes(V7PayingLegacyAndPq(script)->build()));
        ASSERT_TRUE(tx.IsV7());
        ASSERT_EQ(tx.vout.size(), 1);
        EXPECT_EQ(tx.GetV7().GetShape().pq_outputs.size(), 2);

        EXPECT_EQ(wallet.IsMine(tx.vout[0]), ISMINE_SPENDABLE);
        EXPECT_EQ(wallet.GetCredit(tx, ISMINE_SPENDABLE), 40000);
        auto decrypted = wallet.TryDecryptShieldedOutputs(tx);
        ASSERT_TRUE(wallet.AddToWalletIfInvolvingMe(consensus, tx, nullptr, 1, decrypted, false));
        ASSERT_EQ(wallet.mapWallet.count(tx.GetHash()), 1);

        // The wallet stores the transaction in wallet.dat through Common's v7 encoding.
        const CWalletTx& wtx = wallet.mapWallet.at(tx.GetHash());
        CDataStream ss(SER_DISK, CLIENT_VERSION);
        ss << wtx;
        CWalletTx restored;
        ss >> restored;
        EXPECT_TRUE(restored.IsV7());
        EXPECT_EQ(restored.GetHash(), tx.GetHash());
        EXPECT_EQ(restored.vout.size(), 1);

        // Mined, the legacy output is the only coin the wallet can spend.
        CBlock block;
        block.vtx.push_back(tx);
        block.hashMerkleRoot = BlockMerkleRoot(block);
        ScopedFakeTip tip(block);
        wallet.mapWallet.at(tx.GetHash()).SetMerkleBranch(block);
        std::vector<COutput> coins;
        wallet.AvailableCoins(coins, std::nullopt, true);
        ASSERT_EQ(coins.size(), 1);
        EXPECT_EQ(coins[0].tx->GetHash(), tx.GetHash());
        EXPECT_EQ(coins[0].i, 0);
        EXPECT_EQ(coins[0].Value(), 40000);
    }
    RegtestDeactivateNU8();
}

// case-158 and nu8-61: with n = 1 legacy output and two PQ outputs, (txid, 1) and
// (txid, 2) name PQ outputs. The wallet treats only (txid, 0) as its coin, so a legacy
// input that names (txid, 1) or (txid, 2) is not from the wallet.
TEST(WalletV7, NeverCreditsPqIndexAsLegacy)
{
    const auto& consensus = RegtestActivateNU8(false);
    {
        ScopedFileWallet fileWallet;
        CWallet& wallet = *fileWallet.wallet;
        LOCK2(cs_main, wallet.cs_wallet);
        CKey key = AddTestCKeyToKeyStore(wallet);
        auto script = GetScriptForDestination(key.GetPubKey().GetID());
        auto tx = ParseTx(ToBytes(V7PayingLegacyAndPq(script)->build()));

        auto decrypted = wallet.TryDecryptShieldedOutputs(tx);
        ASSERT_TRUE(wallet.AddToWalletIfInvolvingMe(consensus, tx, nullptr, 1, decrypted, false));

        const auto txid = tx.GetHash();
        EXPECT_EQ(wallet.IsMine(CTxIn(COutPoint(txid, 0))), ISMINE_SPENDABLE);
        EXPECT_EQ(wallet.GetDebit(CTxIn(COutPoint(txid, 0)), ISMINE_SPENDABLE), 40000);
        for (uint32_t n : {1, 2, 3}) {
            EXPECT_EQ(wallet.IsMine(CTxIn(COutPoint(txid, n))), ISMINE_NO) << n;
            EXPECT_EQ(wallet.GetDebit(CTxIn(COutPoint(txid, n)), ISMINE_SPENDABLE), 0) << n;
        }

        // A v5 transaction that spends (txid, 1) is not from the wallet; one that spends
        // (txid, 0) is.
        CMutableTransaction spendPq = CreateNewContextualCMutableTransaction(consensus, 2, false);
        spendPq.vin.push_back(CTxIn(COutPoint(txid, 1)));
        spendPq.vout.push_back(CTxOut(10000, script));
        EXPECT_FALSE(wallet.IsFromMe(CTransaction(spendPq)));
        CMutableTransaction spendLegacy = spendPq;
        spendLegacy.vin[0] = CTxIn(COutPoint(txid, 0));
        EXPECT_TRUE(wallet.IsFromMe(CTransaction(spendLegacy)));
    }
    RegtestDeactivateNU8();
}

// case-157 and nu8-99: Common refuses an unknown bundle type or variant when it parses a
// v7 transaction, so the wallet never receives one.
TEST(WalletV7, UnknownBundleTypeNeverReachesWallet)
{
    RegtestActivateNU8(false);
    {
        auto valid = ToBytes(V7PayingLegacyAndPq(CScript() << OP_TRUE)->build());
        EXPECT_NO_THROW(ParseTx(valid));

        // The fee delta is bundle type 5, variant 0, with value -fee.
        Bytes fee{0x05, 0x00};
        auto value = LittleEndian(-V7_FEE);
        fee.insert(fee.end(), value.begin(), value.end());
        for (const auto& [type, variant] : {std::pair<uint8_t, uint8_t>{0x07, 0x00}, {0x05, 0x01}}) {
            Bytes edited{type, variant};
            edited.insert(edited.end(), value.begin(), value.end());
            auto mutated = ToBytes(v7_test::mutate(Slice(valid), Slice(fee), Slice(edited)));
            EXPECT_THROW(ParseTx(mutated), std::ios_base::failure)
                << "bundle type " << int(type) << " variant " << int(variant);
        }
    }
    RegtestDeactivateNU8();
}

// case-157: the wallet decrypts the Sapling and Ironwood outputs of a v7 transaction.
// The bundles come from a v6 transaction that the wallet's builder made at NU8, so their
// notes are real; only their signatures fail in the v7 transaction, which the wallet
// never checks. The transaction goes through the batch scanner, as a block's does.
TEST(WalletV7, ScansIronwoodAndSaplingInV7)
{
    LoadProofParameters();
    RegtestActivateNU8(false);
    {
        ScopedFileWallet fileWallet;
        CWallet& wallet = *fileWallet.wallet;
        CBasicKeyStore keystore;
        CKey key = AddTestCKeyToKeyStore(keystore);
        auto fundingScript = GetScriptForDestination(key.GetPubKey().GetID());

        CTransaction source;
        {
            LOCK2(cs_main, wallet.cs_wallet);
            auto [ufvk, account] = wallet.GenerateNewUnifiedSpendingKey();
            auto saplingAddress =
                ufvk.GetSaplingKey().value().FindAddress(diversifier_index_t{0}).first;
            auto orchardAddress = ufvk.GetOrchardKey().value()
                .ToIncomingViewingKey()
                .Address(diversifier_index_t{0});

            auto builder = TransactionBuilder(
                Params(), 1, uint256(), SaplingMerkleTree::empty_root(), &keystore,
                nullptr, nullptr, orchard::OrchardValuePool::Ironwood);
            builder.AddTransparentInput(COutPoint(uint256S("1234"), 0), fundingScript, 100000);
            builder.AddSaplingOutput(uint256(), saplingAddress, 20000, std::nullopt);
            ASSERT_TRUE(builder.AddOrchardOutput(std::nullopt, orchardAddress, 30000, std::nullopt));
            builder.AddTransparentOutput(key.GetPubKey().GetID(), 40000);
            builder.SetFee(10000);
            source = builder.Build().GetTxOrThrow();
        }
        ASSERT_EQ(source.nVersion, V6_TX_VERSION);

        auto v7 = v7_test::new_builder();
        v7->set_header(NU8_BRANCH_ID, 100);
        auto scriptSig = OpTrueScriptSig();
        v7->add_legacy_input(Filled(0x22), 0, Slice(scriptSig), 0xffffffff, 100000);
        auto change = ToBytes(CScript() << OP_TRUE);
        v7->add_legacy_output(40000, Slice(change));
        auto sourceBytes = Serialize(source);
        v7->copy_shielded_bundles(Slice(sourceBytes));
        v7->set_fee(10000);
        auto tx = ParseTx(ToBytes(v7->build()));
        ASSERT_TRUE(tx.IsV7());
        EXPECT_EQ(tx.GetSaplingBundle().GetValueBalance(), -20000);
        EXPECT_EQ(tx.GetIronwoodBundle().GetValueBalance(), -30000);

        // The batch scanner parses the v7 bytes in Rust to trial-decrypt Sapling outputs.
        auto* scanner = wallet.GetBatchScanner();
        auto bytes = Serialize(tx);
        scanner->AddTransaction(tx, std::vector<unsigned char>(bytes.begin(), bytes.end()), uint256(), 1);
        scanner->Flush();
        scanner->SyncTransaction(tx, nullptr, 1);

        LOCK2(cs_main, wallet.cs_wallet);
        ASSERT_EQ(wallet.mapWallet.count(tx.GetHash()), 1);
        const CWalletTx& wtx = wallet.mapWallet.at(tx.GetHash());
        ASSERT_EQ(wtx.mapSaplingNoteData.size(), 1);
        auto saplingNote = wtx.DecryptSaplingNote(Params(), wtx.mapSaplingNoteData.begin()->first);
        ASSERT_TRUE(saplingNote.has_value());
        EXPECT_EQ(saplingNote->first.value(), 20000);
        EXPECT_EQ(wtx.ironwoodTxMeta.GetMyActionIVKs().size(), 1);
        EXPECT_TRUE(wtx.orchardTxMeta.GetMyActionIVKs().empty());
    }
    RegtestDeactivateNU8();
}

// case-152, nu8-252 and nu8-301: from NU8 the wallet's builder makes a transparent send
// as v5 with the NU8 branch ID, the 120-block default expiry, and the NU7 ZIP 317 fee of
// 1,000 zatoshis per logical action.
TEST(WalletNu8, TransparentSendKeepsV5AndDefaultExpiry)
{
    const auto& consensus = RegtestActivateNU8(false);
    {
        CBasicKeyStore keystore;
        CKey key = AddTestCKeyToKeyStore(keystore);
        auto script = GetScriptForDestination(key.GetPubKey().GetID());

        auto builder = TransactionBuilder(Params(), 10, std::nullopt, SaplingMerkleTree::empty_root(), &keystore);
        builder.AddTransparentInput(COutPoint(uint256S("1234"), 0), script, 50000);
        builder.AddTransparentOutput(key.GetPubKey().GetID(), 48000);
        builder.SetFee(2000);
        auto tx = builder.Build().GetTxOrThrow();

        EXPECT_EQ(tx.nVersion, ZIP225_TX_VERSION);
        EXPECT_EQ(tx.GetConsensusBranchId(), NU8_BRANCH_ID);
        EXPECT_EQ(DEFAULT_POST_NU7_TX_EXPIRY_DELTA, 120);
        EXPECT_EQ(tx.nExpiryHeight, 10 + 120);
        EXPECT_EQ(MARGINAL_FEE, 1000);
        EXPECT_EQ(tx.GetConventionalFee(), 2 * MARGINAL_FEE);

        CValidationState state;
        EXPECT_TRUE(ContextualCheckTransaction(tx, state, Params(), 10, true));
        EXPECT_EQ(state.GetRejectReason(), "");
    }
    RegtestDeactivateNU8();
}

// case-160: a transaction built for the block before NU8 expires at that block, so it
// never enters an NU8 block under the NU7 branch ID. From NU8 the full delta applies.
TEST(WalletNu8, ExpiryStopsBeforeNu8)
{
    const int nu8 = 20;
    const auto& consensus = RegtestActivateNU8(false, nu8);
    {
        auto before = CreateNewContextualCMutableTransaction(consensus, nu8 - 1, false);
        EXPECT_EQ(before.nConsensusBranchId, NU7_BRANCH_ID);
        EXPECT_EQ(before.nExpiryHeight, nu8 - 1);

        auto at = CreateNewContextualCMutableTransaction(consensus, nu8, false);
        EXPECT_EQ(at.nConsensusBranchId, NU8_BRANCH_ID);
        EXPECT_EQ(at.nExpiryHeight, nu8 + 120);
    }
    RegtestDeactivateNU8();
}

// case-155 and nu8-302: from NU8 the builder proves Ironwood and makes v6 with the NU8
// branch ID, which NU8 accepts.
TEST(WalletNu8, IronwoodSendIsV6)
{
    LoadProofParameters();
    const auto& consensus = RegtestActivateNU8(false);
    {
        CBasicKeyStore keystore;
        CKey key = AddTestCKeyToKeyStore(keystore);
        auto script = GetScriptForDestination(key.GetPubKey().GetID());
        auto seed = MnemonicSeed::Random(Params().BIP44CoinType());
        auto recipient = OrchardSpendingKey::ForAccount(seed, Params().BIP44CoinType(), 0)
            .ToFullViewingKey()
            .ToIncomingViewingKey()
            .Address(diversifier_index_t{0});

        auto builder = TransactionBuilder(
            Params(), 10, uint256(), SaplingMerkleTree::empty_root(), &keystore,
            nullptr, nullptr, orchard::OrchardValuePool::Ironwood);
        builder.AddTransparentInput(COutPoint(uint256S("1234"), 0), script, 50000);
        ASSERT_TRUE(builder.AddOrchardOutput(std::nullopt, recipient, 47000, std::nullopt));
        builder.SetFee(3000);
        auto tx = builder.Build().GetTxOrThrow();

        EXPECT_EQ(tx.nVersion, V6_TX_VERSION);
        EXPECT_EQ(tx.nVersionGroupId, V6_VERSION_GROUP_ID);
        EXPECT_EQ(tx.GetConsensusBranchId(), NU8_BRANCH_ID);
        EXPECT_EQ(tx.GetIronwoodBundle().GetValueBalance(), -47000);

        CValidationState state;
        EXPECT_TRUE(ContextualCheckTransaction(tx, state, Params(), 10, true));
        EXPECT_EQ(state.GetRejectReason(), "");
    }
    RegtestDeactivateNU8();
}

// case-154 and nu8-125: from NU8 the wallet's new Unified Addresses have no Sapling
// receiver by default.
TEST(WalletZip219, DefaultReceiverTypesDropSaplingAtNu8)
{
    const int nu8 = 10;
    RegtestActivateNU8(false, nu8);
    std::set<ReceiverType> before{ReceiverType::P2PKH, ReceiverType::Sapling, ReceiverType::Orchard};
    std::set<ReceiverType> after{ReceiverType::P2PKH, ReceiverType::Orchard};
    EXPECT_EQ(CWallet::DefaultReceiverTypes(nu8 - 1), before);
    EXPECT_EQ(CWallet::DefaultReceiverTypes(nu8), after);
    EXPECT_EQ(CWallet::DefaultReceiverTypes(nu8 + 1), after);
    RegtestDeactivateNU8();
}

// case-153 and case-156, nu8-124: from NU8 the wallet refuses a transaction with a Sapling
// output, change included, and any input from outside the Sapling pool, even when the
// Sapling pool balance stays nonnegative. Sapling-only sends and sends out of Sapling
// still build, and before NU8 every one of these sends builds.
TEST(WalletZip219, RefusesSaplingOutputWithNonSaplingInput)
{
    for (bool nu8Active : {true, false}) {
        // The fake tip is block 0, so the next block is 1.
        RegtestActivateNU8(false, nu8Active ? 1 : 2);
        LoadGlobalWallet();
        {
            LOCK2(cs_main, pwalletMain->cs_wallet);
            if (!pwalletMain->HaveMnemonicSeed()) {
                pwalletMain->GenerateNewSeed();
            }

            auto [ufvk, account] = pwalletMain->GenerateNewUnifiedSpendingKey();
            auto selector = pwalletMain->ZTXOSelectorForAccount(
                    account, true, TransparentCoinbasePolicy::Allow).value();
            auto saplingSource = ufvk.GetSaplingKey().value().FindAddress(diversifier_index_t{0}).first;
            auto taddr = pwalletMain->GenerateNewKey(true).GetID();

            // Two transparent coins: a regular one and a coinbase one.
            CMutableTransaction mtx = CreateNewContextualCMutableTransaction(Params().GetConsensus(), 1, false);
            mtx.vout.push_back(CTxOut(COIN, GetScriptForDestination(taddr)));
            CWalletTx wtx(pwalletMain, mtx);
            CMutableTransaction coinbase;
            coinbase.vin.push_back(CTxIn(COutPoint(), CScript() << OP_1));
            coinbase.vout.push_back(CTxOut(COIN, GetScriptForDestination(taddr)));
            CWalletTx coinbaseWtx(pwalletMain, coinbase);
            ASSERT_TRUE(coinbaseWtx.IsCoinBase());
            pwalletMain->LoadWalletTx(wtx);
            pwalletMain->LoadWalletTx(coinbaseWtx);

            CBlock block;
            block.vtx.push_back(coinbaseWtx);
            block.vtx.push_back(wtx);
            block.hashMerkleRoot = BlockMerkleRoot(block);
            ScopedFakeTip tip(block);
            ASSERT_EQ(chainActive.Height(), 0);

            auto saplingNote = [&](CAmount value = COIN) {
                SaplingNoteEntry entry{
                    SaplingOutPoint{},
                    saplingSource,
                    SaplingNote(saplingSource, value, Zip212Enabled::AfterZip212),
                    {},
                    100};
                return entry;
            };
            SpendableInputs saplingOnly;
            saplingOnly.saplingNoteEntries.push_back(saplingNote());
            SpendableInputs saplingAndTransparent = saplingOnly;
            saplingAndTransparent.utxos.emplace_back(&wtx, 0, std::nullopt, 100, true);
            SpendableInputs transparentOnly;
            transparentOnly.utxos.emplace_back(&wtx, 0, std::nullopt, 100, true);
            SpendableInputs coinbaseOnly;
            coinbaseOnly.utxos.emplace_back(&coinbaseWtx, 0, std::nullopt, 100, true, true);

            auto [otherUfvk, otherAccount] = pwalletMain->GenerateNewUnifiedSpendingKey();
            auto saplingRecipient = otherUfvk.GetSaplingKey().value().FindAddress(diversifier_index_t{0}).first;
            auto transparentRecipient = pwalletMain->GenerateNewKey(true).GetID();

            WalletTxBuilder builder(Params(), minRelayTxFee);
            auto prepare = [&](const SpendableInputs& inputs, const Recipients& recipients) {
                return builder.PrepareTransaction(
                        *pwalletMain,
                        selector,
                        inputs,
                        recipients,
                        chainActive,
                        TransactionStrategy(PrivacyPolicy::AllowFullyTransparent),
                        std::nullopt,
                        1);
            };
            auto describe = [&](const auto& result) -> std::string {
                if (result.has_value()) return "ok";
                return std::to_string(result.error().index());
            };
            auto refused = [&](const auto& result) {
                return !result.has_value()
                    && std::holds_alternative<Zip219SaplingOutputError>(result.error());
            };
            std::vector<Payment> toSapling{Payment(saplingRecipient, COIN / 2, std::nullopt)};
            std::vector<Payment> allToSapling{Payment(saplingRecipient, COIN, std::nullopt)};
            std::vector<Payment> toTransparent{Payment(transparentRecipient, COIN / 2, std::nullopt)};

            // (a) Sapling to Sapling, with Sapling change.
            auto a = prepare(saplingOnly, toSapling);
            EXPECT_TRUE(a.has_value()) << nu8Active;
            // (b) Sapling to P2PKH.
            EXPECT_TRUE(prepare(saplingOnly, toTransparent).has_value()) << nu8Active;
            // (c) P2PKH to Sapling.
            auto c = prepare(transparentOnly, toSapling);
            EXPECT_EQ(refused(c), nu8Active) << describe(c);
            // (d) Sapling to Sapling, with a transparent input for the fee. The Sapling
            // pool balance stays nonnegative.
            auto d = prepare(saplingAndTransparent, allToSapling);
            EXPECT_EQ(refused(d), nu8Active) << describe(d);
            if (!nu8Active) {
                ASSERT_TRUE(d.has_value());
                EXPECT_FALSE(d->GetSpendable().utxos.empty());
            }
            // case-156: shielding coinbase coins to Sapling.
            auto shield = prepare(coinbaseOnly, NetAmountRecipient(saplingRecipient, std::nullopt));
            EXPECT_EQ(refused(shield), nu8Active);
            // An account's transparent send gets Sapling change before NU8 and transparent
            // change from NU8.
            auto t = prepare(transparentOnly, toTransparent);
            ASSERT_TRUE(t.has_value()) << nu8Active << describe(t);
            EXPECT_EQ(t->GetPayments().GetResolvedPayments().size(), 2);
            EXPECT_EQ(t->GetPayments().HasSaplingRecipient(), !nu8Active);

            // The Sapling note covers the payment and the fee without inputs, so the first
            // fee iteration picks Sapling change. The fee for the Sapling spend then needs
            // the transparent coin, and from NU8 the change moves out of Sapling.
            SpendableInputs saplingShortAndTransparent;
            saplingShortAndTransparent.saplingNoteEntries.push_back(
                    saplingNote(COIN / 2 + 2 * MARGINAL_FEE + 600));
            saplingShortAndTransparent.utxos.emplace_back(&wtx, 0, std::nullopt, 100, true);
            auto iterated = prepare(saplingShortAndTransparent, toTransparent);
            ASSERT_TRUE(iterated.has_value()) << nu8Active << describe(iterated);
            EXPECT_FALSE(iterated->GetSpendable().utxos.empty());
            EXPECT_EQ(iterated->GetPayments().HasSaplingRecipient(), !nu8Active);

            // From NU8, a Unified Address with transparent and Sapling receivers resolves to
            // its transparent receiver when the inputs are transparent.
            auto uaRecipient = std::get<std::pair<UnifiedAddress, diversifier_index_t>>(
                    ZcashdUnifiedFullViewingKey::FromUnifiedFullViewingKey(Params(), otherUfvk)
                        .FindAddress(diversifier_index_t{0},
                            {ReceiverType::P2PKH, ReceiverType::Sapling, ReceiverType::Orchard})).first;
            std::vector<Payment> toUa{Payment(uaRecipient, COIN / 2, std::nullopt)};
            auto ua = prepare(transparentOnly, toUa);
            ASSERT_TRUE(ua.has_value()) << nu8Active << describe(ua);
            EXPECT_EQ(ua->GetPayments().HasSaplingRecipient(), !nu8Active);
            // From Sapling inputs it still pays the Sapling receiver.
            auto uaFromSapling = prepare(saplingOnly, toUa);
            ASSERT_TRUE(uaFromSapling.has_value()) << nu8Active << describe(uaFromSapling);
            EXPECT_TRUE(uaFromSapling->GetPayments().HasSaplingRecipient());
            // A legacy transparent send keeps transparent change, at NU8 too.
            auto legacy = builder.PrepareTransaction(
                    *pwalletMain,
                    CWallet::LegacyTransparentZTXOSelector(true, TransparentCoinbasePolicy::Disallow),
                    transparentOnly,
                    toTransparent,
                    chainActive,
                    TransactionStrategy(PrivacyPolicy::AllowFullyTransparent),
                    std::nullopt,
                    1);
            ASSERT_TRUE(legacy.has_value()) << nu8Active << describe(legacy);
            // The payment and its transparent change.
            EXPECT_EQ(legacy->GetPayments().GetResolvedPayments().size(), 2);
            EXPECT_FALSE(legacy->GetPayments().HasSaplingRecipient());
        }
        UnloadGlobalWallet();
        RegtestDeactivateNU8();
    }
}
