#include "test/nu8_chain_setup.h"
#include "test/nu8_pq_spend.h"

#include "coins.h"
#include "primitives/block.h"
#include "script/standard.h"
#include "streams.h"
#include "txdb.h"
#include "txmempool.h"

#include <rust/bridge.h>

// Lane coins-1: PQ coins on a regtest chain mined across the NU8 height H. Blocks spend
// PQ coins in chains, twice, and across reorgs, and DisconnectBlock restores each coin with
// its kind (decision D-10, representation A). Legacy inputs spend P2SH(OP_TRUE) coins. PQ
// coins commit to the body OP_1, which a PQ input spends by revealing it with no signature
// (decision sc-3), so these tests stay about coins.

#ifdef ENABLE_MINING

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

std::array<uint8_t, 32> HashBytes(const uint256& hash)
{
    std::array<uint8_t, 32> out;
    std::copy(hash.begin(), hash.end(), out.begin());
    return out;
}

/** A coin that a test transaction spends, with its value. */
struct Spent {
    COutPoint prevout;
    CAmount value;
};

/** The PQ body that any PQ input spends by revealing it. */
const CScript& OpOneBody()
{
    static const CScript script = CScript() << OP_1;
    return script;
}

/**
 * A v7 transaction with the NU8 branch ID and no fee. Legacy outputs pay P2SH(OP_TRUE);
 * PQ outputs commit to OpOneBody().
 */
CMutableTransaction V7(
    const std::vector<Spent>& legacyInputs,
    const std::vector<Spent>& pqInputs,
    const std::vector<CAmount>& legacyOutputs,
    const std::vector<CAmount>& pqOutputs)
{
    const auto legacySig = ToBytes(CScript() << ToByteVector(OpTrue()));
    const auto pqSig = ToBytes(nu8_pq::InputScript({}, OpOneBody()));
    const auto pqCommitment = nu8_pq::CommitmentTo(OpOneBody());
    const auto p2sh = ToBytes(P2shOpTrue());

    auto builder = v7_test::new_builder();
    builder->set_header(NetworkUpgradeInfo[Consensus::UPGRADE_NU8].nBranchId, 0);
    for (const auto& in : legacyInputs) {
        builder->add_legacy_input(
            HashBytes(in.prevout.hash), in.prevout.n, {legacySig.data(), legacySig.size()}, SEQUENCE_FINAL, in.value);
    }
    for (const auto& in : pqInputs) {
        builder->add_pq_input(
            HashBytes(in.prevout.hash), in.prevout.n, {pqSig.data(), pqSig.size()}, SEQUENCE_FINAL, in.value);
    }
    for (CAmount value : legacyOutputs) {
        builder->add_legacy_output(value, {p2sh.data(), p2sh.size()});
    }
    for (CAmount value : pqOutputs) {
        builder->add_pq_output(value, pqCommitment);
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

uint256 Txid(const CMutableTransaction& mtx)
{
    return CTransaction(mtx).GetHash();
}

enum class Kind { None, Legacy, Pq };

std::ostream& operator<<(std::ostream& os, Kind kind)
{
    return os << (kind == Kind::None ? "none" : kind == Kind::Legacy ? "legacy" : "pq");
}

/** The kind of the unspent coin at `outpoint` in pcoinsTip, and its value through `value`. */
Kind TipCoin(const COutPoint& outpoint, CAmount* value = nullptr)
{
    LOCK(cs_main);
    CCoins coins;
    if (!pcoinsTip->GetCoins(outpoint.hash, coins) || !coins.IsAvailable(outpoint.n)) {
        return Kind::None;
    }
    if (value) *value = coins.vout[outpoint.n].nValue;
    return coins.IsPqCoin(outpoint.n) ? Kind::Pq : Kind::Legacy;
}

/** Fixture that funds four P2SH(OP_TRUE) coins at height 101 and mines to H. */
struct Nu8CoinsSetup : public Nu8ChainSetup {
    uint256 funding;
    CAmount fundValue = 0;

    /**
     * Mines `txs` in the next block after a coinbase from the block template, and returns
     * the reject reason, or nullopt if the block became the tip.
     */
    std::optional<std::string> MineWith(const std::vector<CMutableTransaction>& txs)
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
        // ActivateBestChain drops the reason that ConnectBlock gives, so read it here first.
        std::string connectReason;
        {
            LOCK(cs_main);
            CValidationState check;
            if (!TestNewBlockAtTipValidity(check, Params(), block, false)) {
                connectReason = check.GetRejectReason();
            }
        }
        CValidationState state;
        ProcessNewBlock(state, Params(), NULL, &block, true, NULL);
        if (chainActive.Tip()->GetBlockHash() != block.GetHash()) {
            return state.GetRejectReason().empty() ? connectReason : state.GetRejectReason();
        }
        BOOST_REQUIRE_MESSAGE(connectReason.empty(), "connected a block that failed its check: " + connectReason);
        coinbaseTxns.push_back(block.vtx[0]);
        return std::nullopt;
    }

    void MineRequired(const std::vector<CMutableTransaction>& txs)
    {
        const auto reject = MineWith(txs);
        BOOST_REQUIRE_MESSAGE(!reject.has_value(), "block rejected: " + reject.value_or(""));
    }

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
        MineRequired({mtx});
        funding = Txid(mtx);
        MineTo(nu8Height);
    }

    Spent FundCoin(uint32_t n) const
    {
        return {COutPoint(funding, n), fundValue};
    }

    /** Disconnects the tip and empties the mempool of the transactions it returns there. */
    void InvalidateTip()
    {
        {
            LOCK(cs_main);
            CValidationState state;
            BOOST_REQUIRE(InvalidateBlock(state, Params(), chainActive.Tip()));
        }
        mempool.clear();
    }

    /** Writes the coins cache to the database and reads it again, as a restart does. */
    void Restart()
    {
        FlushStateToDisk();
        LOCK(cs_main);
        delete pcoinsTip;
        pcoinsTip = new CCoinsViewCache(pcoinsdbview);
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(nu8_coins_tests, Nu8CoinsSetup)

// case-125 (nu8-61, nu8-153): in one block, A pays a PQ coin, B spends it to a PQ coin,
// and C spends B's. The intermediate coins never reach the coin set. With C before B, C
// spends a coin that does not exist yet.
BOOST_AUTO_TEST_CASE(pq_spend_chain_in_one_block)
{
    Fund();
    const CAmount v = fundValue;
    const auto a = V7({FundCoin(0)}, {}, {v - 1000}, {1000});
    const auto b = V7({}, {{COutPoint(Txid(a), 1), 1000}}, {}, {1000});
    const auto c = V7({}, {{COutPoint(Txid(b), 0), 1000}}, {}, {1000});

    const auto a2 = V7({FundCoin(1)}, {}, {v - 1000}, {1000});
    const auto b2 = V7({}, {{COutPoint(Txid(a2), 1), 1000}}, {}, {1000});
    const auto c2 = V7({}, {{COutPoint(Txid(b2), 0), 1000}}, {}, {1000});
    BOOST_CHECK_EQUAL(MineWith({a2, c2, b2}).value_or("connected"), "bad-txns-inputs-missingorspent");
    BOOST_CHECK_EQUAL(TipCoin(FundCoin(1).prevout), Kind::Legacy);

    MineRequired({a, b, c});
    BOOST_CHECK_EQUAL(TipCoin(COutPoint(Txid(a), 0)), Kind::Legacy);
    BOOST_CHECK_EQUAL(TipCoin(COutPoint(Txid(a), 1)), Kind::None);
    BOOST_CHECK_EQUAL(TipCoin(COutPoint(Txid(b), 0)), Kind::None);
    BOOST_CHECK_EQUAL(TipCoin(COutPoint(Txid(c), 0)), Kind::Pq);
    {
        LOCK(cs_main);
        BOOST_CHECK(!pcoinsTip->HaveCoins(Txid(b)));
    }
}

// case-126 (nu8-153, nu8-324): two transactions in one block that spend one PQ coin make
// the block invalid; in two blocks the second spend finds no coin. A legacy input that
// names the PQ coin fails on its kind, and one transaction may not name a coin twice.
BOOST_AUTO_TEST_CASE(two_spends_of_one_pq_coin)
{
    Fund();
    const CAmount v = fundValue;
    const auto a = V7({FundCoin(0)}, {}, {v - 2000}, {1000, 1000});
    MineRequired({a});
    const COutPoint pq(Txid(a), 1);

    const auto spend1 = V7({}, {{pq, 1000}}, {1000}, {});
    const auto spend2 = V7({}, {{pq, 1000}}, {}, {1000});
    const auto legacySpend = V7({{pq, 1000}}, {}, {1000}, {});
    const auto twice = V7({}, {{pq, 1000}, {pq, 1000}}, {2000}, {});
    const auto bothKinds = V7({{pq, 1000}}, {{pq, 1000}}, {2000}, {});

    BOOST_CHECK_EQUAL(MineWith({spend1, spend2}).value_or("connected"), "bad-txns-inputs-missingorspent");
    BOOST_CHECK_EQUAL(MineWith({legacySpend, spend1}).value_or("connected"), "bad-txns-legacy-input-spends-pq-coin");
    // Lane rules-1 reports the repeat through Common's DuplicatePrevout, with its own reason.
    for (const auto& tx : {twice, bothKinds}) {
        const std::string reason = MineWith({tx}).value_or("connected");
        BOOST_CHECK_MESSAGE(reason == "bad-txns-inputs-duplicate" || reason == "bad-tx-v7-inputs-duplicate", reason);
    }
    BOOST_CHECK_EQUAL(TipCoin(pq), Kind::Pq);

    MineRequired({spend1});
    BOOST_CHECK_EQUAL(TipCoin(pq), Kind::None);
    BOOST_CHECK_EQUAL(TipCoin(COutPoint(Txid(a), 2)), Kind::Pq);
    BOOST_CHECK_EQUAL(MineWith({spend2}).value_or("connected"), "bad-txns-inputs-missingorspent");
}

// case-134 (nu8-153, nu8-324, nu8-338): a block spends a zero-value PQ coin and its sibling,
// emptying the transaction. Disconnecting the block restores both PQ coins from the undo
// data, and the zero-value coin is spent again after.
BOOST_AUTO_TEST_CASE(undo_restores_a_zero_value_pq_coin)
{
    Fund();
    const CAmount v = fundValue;
    const auto a = V7({FundCoin(0)}, {}, {}, {v, 0});
    MineRequired({a});
    const COutPoint zero(Txid(a), 1);
    const COutPoint full(Txid(a), 0);
    BOOST_CHECK_EQUAL(TipCoin(zero), Kind::Pq);

    const auto spendBoth = V7({}, {{full, v}, {zero, 0}}, {v}, {});
    MineRequired({spendBoth});
    {
        LOCK(cs_main);
        BOOST_CHECK(!pcoinsTip->HaveCoins(Txid(a)));
    }

    InvalidateTip();
    CAmount value = -1;
    BOOST_CHECK_EQUAL(TipCoin(zero, &value), Kind::Pq);
    BOOST_CHECK_EQUAL(value, 0);
    BOOST_CHECK_EQUAL(TipCoin(full, &value), Kind::Pq);
    BOOST_CHECK_EQUAL(value, v);

    BOOST_CHECK_EQUAL(MineWith({V7({{zero, 0}}, {}, {0}, {})}).value_or("connected"),
                      "bad-txns-legacy-input-spends-pq-coin");
    MineRequired({V7({}, {{zero, 0}}, {}, {0})});
    BOOST_CHECK_EQUAL(TipCoin(zero), Kind::None);
    BOOST_CHECK_EQUAL(TipCoin(full), Kind::Pq);
}

// case-173 (nu8-61, nu8-153, nu8-324): T pays two legacy and two PQ outputs. Block B
// spends (i) all four with a PQ input last, (ii) all four with a legacy input last, or
// (iii) only the legacy outputs. Disconnecting B restores every coin with its kind, a
// sibling B' spends legacy coin 0 and PQ coin n + 1, and after a restart the rest is spent.
BOOST_AUTO_TEST_CASE(undo_restores_mixed_outputs_with_their_kinds)
{
    Fund();
    const CAmount v = fundValue;
    const CAmount pqValue = 1000;
    const CAmount legacyValue = (v - 2 * pqValue) / 2;
    const CAmount change = v - 2 * pqValue - 2 * legacyValue;

    std::vector<uint256> ts;
    for (uint32_t row = 0; row < 3; row++) {
        BOOST_TEST_MESSAGE("row " << row);
        const auto t = V7({FundCoin(row)}, {}, {legacyValue, legacyValue + change}, {pqValue, pqValue});
        const uint256 tid = Txid(t);
        ts.push_back(tid);
        MineRequired({t});
        const Spent l0{COutPoint(tid, 0), legacyValue};
        const Spent l1{COutPoint(tid, 1), legacyValue + change};
        const Spent p0{COutPoint(tid, 2), pqValue};
        const Spent p1{COutPoint(tid, 3), pqValue};

        std::vector<CMutableTransaction> b;
        if (row == 0) {
            b = {V7({l0, l1}, {p0, p1}, {v}, {})};
        } else if (row == 1) {
            b = {V7({}, {p0, p1}, {2 * pqValue}, {}), V7({l0, l1}, {}, {v - 2 * pqValue}, {})};
        } else {
            b = {V7({l0, l1}, {}, {v - 2 * pqValue}, {})};
        }
        MineRequired(b);
        BOOST_CHECK_EQUAL(TipCoin(l0.prevout), Kind::None);
        BOOST_CHECK_EQUAL(TipCoin(p0.prevout), row == 2 ? Kind::Pq : Kind::None);

        InvalidateTip();
        for (const Spent& legacy : {l0, l1}) {
            CAmount value = -1;
            BOOST_CHECK_EQUAL(TipCoin(legacy.prevout, &value), Kind::Legacy);
            BOOST_CHECK_EQUAL(value, legacy.value);
        }
        for (const Spent& pq : {p0, p1}) {
            CAmount value = -1;
            BOOST_CHECK_EQUAL(TipCoin(pq.prevout, &value), Kind::Pq);
            BOOST_CHECK_EQUAL(value, pq.value);
        }

        BOOST_CHECK_EQUAL(MineWith({V7({p0}, {}, {pqValue}, {})}).value_or("connected"),
                          "bad-txns-legacy-input-spends-pq-coin");
        BOOST_CHECK_EQUAL(MineWith({V7({}, {l1}, {l1.value}, {})}).value_or("connected"),
                          "bad-txns-pq-input-spends-legacy-coin");
        MineRequired({V7({l0}, {p1}, {legacyValue + pqValue}, {})});
        BOOST_CHECK_EQUAL(TipCoin(l0.prevout), Kind::None);
        BOOST_CHECK_EQUAL(TipCoin(p1.prevout), Kind::None);
    }

    Restart();
    std::vector<CMutableTransaction> rest;
    for (const uint256& tid : ts) {
        BOOST_CHECK_EQUAL(TipCoin(COutPoint(tid, 1)), Kind::Legacy);
        BOOST_CHECK_EQUAL(TipCoin(COutPoint(tid, 2)), Kind::Pq);
        rest.push_back(V7({{COutPoint(tid, 1), legacyValue + change}}, {{COutPoint(tid, 2), pqValue}}, {legacyValue + change + pqValue}, {}));
    }
    BOOST_CHECK_EQUAL(MineWith({V7({}, {{COutPoint(ts[0], 1), legacyValue + change}}, {legacyValue + change}, {})}).value_or("connected"),
                      "bad-txns-pq-input-spends-legacy-coin");
    MineRequired(rest);
    LOCK(cs_main);
    for (const uint256& tid : ts) {
        BOOST_CHECK(!pcoinsTip->HaveCoins(tid));
    }
}

BOOST_AUTO_TEST_SUITE_END()

#endif // ENABLE_MINING
