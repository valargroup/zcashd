#include <gtest/gtest.h>

#include "policy/policy.h"
#include "primitives/transaction.h"
#include "script/script.h"
#include "serialize.h"
#include "test/nu8_pq_spend.h"
#include "txmempool.h"
#include "zip317.h"

#include <rust/bridge.h>

#include <string>
#include <tuple>
#include <utility>
#include <vector>

// Lane mempool-1: the mempool policy that Zakura applies to v7 transactions (ZIP 273
// "Relay policy" and "Fees"; decisions D-13 and D-14). The Boost suite
// `nu8_mempool_tests` checks admission on a chain; these tests check the counts that it
// relies on.

using namespace nu8_pq;

namespace {

/** A PQ input script of exactly `size` bytes: one push of `size - 3` bytes (PUSHDATA2). */
CScript ScriptOfSize(size_t size)
{
    EXPECT_GE(size, 259u);
    EXPECT_LE(size, 65535u + 3);
    const CScript script = CScript() << Bytes(size - 3, 0x5a);
    EXPECT_EQ(script.size(), size);
    return script;
}

/** The bytes that ZIP 317 counts for a PQ input whose script is `size` bytes long. */
size_t PqInputBytes(size_t size)
{
    return PQ_INPUT_FIXED_SIZE + GetSizeOfCompactSize(size) + size;
}

/** A v7 transaction with one PQ input whose script is `size` bytes and `pqOutputs` PQ outputs. */
CTransaction PqTransaction(size_t size, size_t pqOutputs)
{
    Spend spend;
    const CScript body = CScript() << OP_TRUE;
    spend.pq.push_back({TestPrevout(0), PqCoin(1000 * CAmount(pqOutputs), body), CScript()});
    for (size_t j = 0; j < pqOutputs; j++) {
        spend.outputs.push_back(PqOutput(1000, CommitmentTo(body)));
    }
    spend.Build();
    spend.SetPqScriptSig(0, ScriptOfSize(size));
    return spend.tx;
}

} // namespace

// The constants that the wallet (im-wallet-4) reads.
TEST(NU8Mempool, ExportedPolicyConstants)
{
    EXPECT_EQ(MEMPOOL_MARGINAL_FEE, 400);
    EXPECT_EQ(MEMPOOL_MINIMUM_FEE, 800);
    EXPECT_EQ(MARGINAL_FEE, 1000);
    EXPECT_EQ(MAX_MEMPOOL_TX_SIZE, 320000u);
    EXPECT_EQ(MAX_STANDARD_PQ_SCRIPTSIG_SIZE, 166912u);
    EXPECT_EQ(MAX_MEMPOOL_PACKAGE_TRANSACTIONS, 3u);
    EXPECT_EQ(CTxOut::GetPqDustThreshold(), 57);
    EXPECT_EQ(PQ_INPUT_FIXED_SIZE, 42u);
    EXPECT_EQ(PQ_OUTPUT_SIZE, 42u);
}

// case-94 (nu8-180, nu8-335): ZIP 317 counts a PQ input of script length L as 36 + 4 + 2 +
// CompactSizeLen(L) + L bytes and a PQ output as 42 bytes, with no signature discount
// (Zakura `zip317::conventional_actions`). A transaction paying exactly 400 per
// conventional action has no unpaid action; one zatoshi less leaves one.
TEST(NU8Mempool, Zip317CountsPqEntries)
{
    const std::vector<CTxIn> noInputs;
    const std::vector<CTxOut> noOutputs;
    auto count = [&](const std::vector<size_t>& sizes, size_t pqOutputs) {
        return CalculateLogicalActionCount(noInputs, noOutputs, 0, 0, 0, 0, sizes, pqOutputs);
    };

    // Input scripts whose counted bytes land on 52 * 150 - 1, 52 * 150 and 52 * 150 + 1.
    for (const auto& [size, actions] : std::vector<std::pair<size_t, size_t>>{
             {7754, 52}, {7755, 52}, {7756, 53}}) {
        EXPECT_EQ(PqInputBytes(size), 7800 + size - 7755) << size;
        EXPECT_EQ(count({size}, 0), actions) << size;
    }
    // The CompactSize length of the script counts: 252 bytes take 1 byte, 253 take 3.
    EXPECT_EQ(PqInputBytes(252), 42u + 1 + 252);
    EXPECT_EQ(PqInputBytes(253), 42u + 3 + 253);
    EXPECT_EQ(count({107}, 0), 1u);
    EXPECT_EQ(count({108}, 0), 2u);
    // A single-key spend: a 7,812-byte signature and a 42-byte body take 7,858 bytes.
    EXPECT_EQ(count({7858}, 0), 53u);
    EXPECT_EQ(count({7858, 7858}, 0), 106u);
    // PQ outputs count 42 bytes each against 34-byte steps.
    for (const auto& [outputs, actions] : std::vector<std::pair<size_t, size_t>>{
             {1, 2}, {2, 3}, {3, 4}, {4, 5}, {5, 7}}) {
        EXPECT_EQ(count({}, outputs), actions) << outputs;
    }
    // Legacy and PQ outputs share tx_out_total_size: 34 + 42 bytes is 3 actions, not 1 + 2.
    const std::vector<CTxOut> p2pkh{CTxOut(1000, CScript() << OP_DUP << OP_HASH160 << Bytes(20, 1) << OP_EQUALVERIFY << OP_CHECKSIG)};
    EXPECT_EQ(CalculateLogicalActionCount(noInputs, p2pkh, 0, 0, 0, 0, {}, 1), 3u);
    // Without PQ entries, the count is ZIP 317's.
    EXPECT_EQ(CalculateLogicalActionCount(noInputs, p2pkh, 0, 0, 0, 0), 1u);

    // A v7 transaction counts the scripts and outputs that it carries.
    for (const auto& [size, outputs, actions] : std::vector<std::tuple<size_t, size_t, size_t>>{
             {7754, 1, 52}, {7756, 1, 53}, {7858, 1, 53}, {300, 5, 7}}) {
        const CTransaction tx = PqTransaction(size, outputs);
        ASSERT_EQ(tx.GetV7().GetShape().pq_inputs.size(), 1u);
        EXPECT_EQ(tx.GetV7().GetShape().pq_inputs[0].script_size, size);
        EXPECT_EQ(tx.GetLogicalActionCount(), actions) << size << " " << outputs;
        EXPECT_EQ(tx.GetMempoolConventionalFee(), 400 * CAmount(actions));
        EXPECT_EQ(tx.GetConventionalFee(), 1000 * CAmount(actions));
        EXPECT_EQ(CalculateMempoolUnpaidActionCount(actions, 400 * actions), 0u);
        EXPECT_EQ(CalculateMempoolUnpaidActionCount(actions, 400 * actions - 1), 1u);
    }
    // Below the two grace actions the mempool still asks for 800.
    EXPECT_EQ(CalculateMempoolConventionalFee(1), 800);
    EXPECT_EQ(CalculateMempoolUnpaidActionCount(1, 799), 1u);
    EXPECT_EQ(CalculateMempoolUnpaidActionCount(1, 800), 0u);
}

// case-93 (nu8-185, nu8-333): a PQ output below 57 zatoshis is dust; the legacy P2PKH
// threshold stays 54.
TEST(NU8Mempool, PqDustThreshold)
{
    const CScript body = CScript() << OP_TRUE;
    EXPECT_TRUE(PqCoin(56, body).IsPqDust());
    EXPECT_FALSE(PqCoin(57, body).IsPqDust());
    const CScript p2pkh = CScript() << OP_DUP << OP_HASH160 << Bytes(20, 1) << OP_EQUALVERIFY << OP_CHECKSIG;
    EXPECT_TRUE(CTxOut(53, p2pkh).IsDust());
    EXPECT_FALSE(CTxOut(54, p2pkh).IsDust());
}
