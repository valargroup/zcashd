#include "test/nu8_chain_setup.h"

#include "coins.h"
#include "primitives/block.h"
#include "rust/history.h"

#include <rust/bridge.h>

// NU8 on a regtest chain mined across the NU8 height: the block commitments (case-129),
// and the bridge panic guard in ConnectBlock and AcceptToMemoryPool (case-181, D-16).

#ifdef ENABLE_MINING

namespace {

constexpr CAmount FEE = 10001;

uint32_t BranchId(Consensus::UpgradeIndex idx)
{
    return NetworkUpgradeInfo[idx].nBranchId;
}

/** Arms a panic at a Rust entry point for the lifetime of the object. */
class ArmedPanic
{
public:
    explicit ArmedPanic(const char* entry) { ffi_guard::test_only_arm_panic(entry); }
    ~ArmedPanic() { ffi_guard::test_only_disarm_panic(); }
};

/** Submits `mtx` to the mempool, and returns the result with its state. */
bool Submit(const CMutableTransaction& mtx, CValidationState& state)
{
    LOCK(cs_main);
    return AcceptToMemoryPool(Params(), mempool, state, CTransaction(mtx), false, nullptr);
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(nu8_chain_tests, Nu8ChainSetup)

// case-129, nu8-249: the NU8 activation block commits to the NU7 history tree, and the
// next block commits to a new NU8 tree that holds the activation block, as Zakura does
// (zakura-chain/src/block/commitment.rs:142, history_tree.rs). Both use the NU5
// construction over the history root and the auth data root.
BOOST_AUTO_TEST_CASE(block_commitments_cover_the_nu8_history_root)
{
    const uint32_t nu7 = BranchId(Consensus::UPGRADE_NU7);
    const uint32_t nu8 = BranchId(Consensus::UPGRADE_NU8);
    MineTo(nu8Height - 1);

    const uint256 nu7Root = pcoinsTip->GetHistoryRoot(nu7);
    const auto nu7Length = pcoinsTip->GetHistoryLength(nu7);
    BOOST_CHECK_EQUAL(pcoinsTip->GetHistoryLength(nu8), 0);

    CBlock activation = MineBlock();
    BOOST_CHECK_EQUAL(CurrentEpochBranchId(nu8Height, Params().GetConsensus()), nu8);
    BOOST_CHECK(activation.hashBlockCommitments ==
                DeriveBlockCommitmentsHash(nu7Root, activation.BuildAuthDataMerkleTree()));
    BOOST_CHECK_EQUAL(pcoinsTip->GetHistoryLength(nu7), nu7Length);
    BOOST_CHECK_EQUAL(pcoinsTip->GetHistoryLength(nu8), 1);

    // A one-node tree's root is the hash of its node, in the V3 format.
    const uint256 nu8Root = pcoinsTip->GetHistoryRoot(nu8);
    BOOST_CHECK(nu8Root == uint256::FromRawBytes(mmr::hash_node(nu8, pcoinsTip->GetHistoryAt(nu8, 0))));

    // The next block carries a v5 transaction under the NU8 branch.
    CValidationState state;
    BOOST_REQUIRE(Submit(FeeTransaction(1, FEE), state));
    CBlock next = MineBlock();
    BOOST_CHECK_EQUAL(next.vtx.size(), size_t(2));
    BOOST_CHECK_EQUAL(next.vtx[1].GetConsensusBranchId().value(), nu8);
    BOOST_CHECK(next.hashBlockCommitments ==
                DeriveBlockCommitmentsHash(nu8Root, next.BuildAuthDataMerkleTree()));
    // Two leaves and their parent.
    BOOST_CHECK_EQUAL(pcoinsTip->GetHistoryLength(nu8), 3);
}

// case-181: a Rust panic in ConnectBlock is a local error. ConnectTip marks nothing
// invalid, so the block connects once the panic is gone.
BOOST_AUTO_TEST_CASE(bridge_panic_keeps_the_block_retryable)
{
    MineTo(nu8Height);
    CBlock block = NextBlock();
    {
        // The NU8 history tree holds one node, so the next push calls mmr::append.
        ArmedPanic armed("mmr::append");
        CValidationState state;
        ProcessNewBlock(state, Params(), NULL, &block, true, NULL);
        BOOST_CHECK(!state.IsInvalid());
    }
    BOOST_CHECK_EQUAL(chainActive.Height(), nu8Height);
    {
        LOCK(cs_main);
        const auto it = mapBlockIndex.find(block.GetHash());
        BOOST_REQUIRE(it != mapBlockIndex.end());
        BOOST_CHECK_EQUAL(it->second->nStatus & BLOCK_FAILED_MASK, 0U);
    }

    CValidationState state;
    BOOST_CHECK(ActivateBestChain(state, Params()));
    BOOST_CHECK(chainActive.Tip()->GetBlockHash() == block.GetHash());
}

// case-181: a Rust panic in AcceptToMemoryPool is a local error with no DoS score, and
// the same transaction is accepted once the panic is gone.
BOOST_AUTO_TEST_CASE(bridge_panic_adds_no_mempool_dos_score)
{
    MineTo(nu8Height);
    const CMutableTransaction mtx = FeeTransaction(1, FEE);
    {
        ArmedPanic armed("sapling::BatchValidator::validate");
        CValidationState state;
        BOOST_CHECK(!Submit(mtx, state));
        BOOST_CHECK(state.IsError());
        int dos = 0;
        BOOST_CHECK(!state.IsInvalid(dos));
        BOOST_CHECK_EQUAL(dos, 0);
    }
    BOOST_CHECK(!mempool.exists(mtx.GetHash()));

    CValidationState state;
    BOOST_CHECK(Submit(mtx, state));
    BOOST_CHECK(mempool.exists(mtx.GetHash()));
}

BOOST_AUTO_TEST_SUITE_END()

#endif // ENABLE_MINING
