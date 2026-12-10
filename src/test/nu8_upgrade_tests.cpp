#include "test/nu8_chain_setup.h"

#include "fs.h"
#include "txdb.h"

// Lane testnet-1: a node that upgrades to an NU8 binary after NU8 activates. An older
// binary has no NU8 height, so it rejects the NU8 activation block H. After the upgrade,
// a restart runs RewindBlockIndex, which forgets the rejected block, and the node connects
// H when its peer sends it again, without `reconsiderblock` (case-180; N5). A reindex
// does the same, and also revalidates every block it replays (case-178).

#ifdef ENABLE_MINING

namespace {

constexpr int H = Nu8ChainSetup::DEFAULT_NU8_HEIGHT;

struct Nu8UpgradeSetup : public Nu8ChainSetup {
    /** The parameters of a binary without NU8: NU8 is not scheduled. */
    void OldBinary()
    {
        UpdateNetworkUpgradeParameters(Consensus::UPGRADE_NU8, Consensus::NetworkUpgrade::NO_ACTIVATION_HEIGHT);
    }

    /** The parameters of the NU8 binary: NU8 activates at H. */
    void NewBinary()
    {
        UpdateNetworkUpgradeParameters(Consensus::UPGRADE_NU8, nu8Height);
    }

    /**
     * Restarts as init.cpp does without -reindex: reload the block index from disk, then
     * RewindBlockIndex (src/init.cpp, "Rewinding blocks if needed").
     */
    void Restart()
    {
        FlushStateToDisk();
        UnloadBlockIndex();
        BOOST_REQUIRE(LoadBlockIndex());
        BOOST_REQUIRE(InitBlockIndex(Params()));
        bool clearWitnessCaches = true;
        BOOST_REQUIRE(RewindBlockIndex(Params(), clearWitnessCaches));
        BOOST_CHECK(!clearWitnessCaches);
    }

    /**
     * Restarts as init.cpp does with -reindex: wipe the block index and the coins
     * database, replay every block file through LoadExternalBlockFile, and connect the
     * best chain (ThreadImport in src/init.cpp). Every replayed block is validated again.
     */
    void Reindex()
    {
        FlushStateToDisk();
        UnloadBlockIndex();
        delete pcoinsTip;
        delete pcoinsdbview;
        delete pblocktree;
        pblocktree = new CBlockTreeDB(1 << 20, true, true);
        pcoinsdbview = new CCoinsViewDB(1 << 23, true, true);
        pcoinsTip = new CCoinsViewCache(pcoinsdbview);

        fReindex = true;
        pblocktree->WriteReindexing(true);
        BOOST_REQUIRE(InitBlockIndex(Params()));
        int files = 0;
        for (int nFile = 0;; nFile++) {
            CDiskBlockPos pos(nFile, 0);
            if (!fs::exists(GetBlockPosFilename(pos, "blk"))) break;
            FILE* file = OpenBlockFile(pos, true);
            BOOST_REQUIRE(file != nullptr);
            BOOST_REQUIRE(LoadExternalBlockFile(Params(), file, &pos));
            files++;
        }
        BOOST_REQUIRE(files > 0);
        pblocktree->WriteReindexing(false);
        fReindex = false;
        BOOST_REQUIRE(InitBlockIndex(Params()));
        // ThreadImport then connects the best chain, which runs ConnectBlock on every
        // replayed block.
        CValidationState state;
        BOOST_REQUIRE(ActivateBestChain(state, Params()));
    }

    /** Whether the block index holds `hash`. */
    static bool Known(const uint256& hash)
    {
        LOCK(cs_main);
        return mapBlockIndex.count(hash) > 0;
    }

    /**
     * case-180: the old binary follows the chain to H - 1 and rejects block H, a v7 or a
     * v5 coinbase at the NU8 height. The node then restarts on the NU8 binary, with or
     * without -reindex, and connects H when it arrives again, and then H + 1.
     */
    void RejectThenReconnect(bool v7Coinbase, bool reindex)
    {
        OldBinary();
        MineTo(H - 1);
        const uint256 oldTip = chainActive.Tip()->GetBlockHash();

        // Zakura mines H under NU8.
        NewBinary();
        const CBlock block = v7Coinbase ? NextBlockWith(NextV7Coinbase(), {}) : NextBlock();
        BOOST_REQUIRE(RejectAtTip(block) == std::nullopt);

        // The old binary rejects H, marks it failed, and keeps its tip. AcceptBlockHeader
        // has already added H to the block index, and it stays there until the restart.
        OldBinary();
        BOOST_CHECK_EQUAL(
            RejectAtTip(block).value_or("accepted"),
            v7Coinbase ? "bad-tx-v7-before-nu8" : "bad-tx-consensus-branch-id-mismatch");
        CValidationState state;
        ProcessNewBlock(state, Params(), NULL, &block, true, NULL);
        BOOST_REQUIRE(chainActive.Tip()->GetBlockHash() == oldTip);
        BOOST_REQUIRE(Known(block.GetHash()));
        BOOST_CHECK(mapBlockIndex.at(block.GetHash())->nStatus & BLOCK_FAILED_VALID);
        BOOST_CHECK(!(mapBlockIndex.at(block.GetHash())->nStatus & BLOCK_HAVE_DATA));
        // Sent again, the old binary still refuses it.
        ProcessNewBlock(state, Params(), NULL, &block, true, NULL);
        BOOST_REQUIRE(chainActive.Tip()->GetBlockHash() == oldTip);

        // The NU8 binary starts. Either path forgets H, so the node accepts it again.
        NewBinary();
        if (reindex) {
            Reindex();
        } else {
            Restart();
        }
        BOOST_CHECK(chainActive.Tip()->GetBlockHash() == oldTip);
        BOOST_CHECK_EQUAL(chainActive.Height(), H - 1);
        BOOST_CHECK(!Known(block.GetHash()));

        // The peer sends H again, and it connects without reconsiderblock.
        BOOST_REQUIRE(Process(block) == std::nullopt);
        BOOST_CHECK_EQUAL(chainActive.Height(), H);
        BOOST_REQUIRE(chainActive.Tip()->nCachedBranchId.has_value());
        BOOST_CHECK_EQUAL(chainActive.Tip()->nCachedBranchId.value(), NetworkUpgradeInfo[Consensus::UPGRADE_NU8].nBranchId);
        BOOST_CHECK(chainActive.Tip()->nStatus & BLOCK_ACTIVATES_UPGRADE);
        MineBlock();
        BOOST_CHECK_EQUAL(chainActive.Height(), H + 1);

        // A later restart keeps the NU8 blocks.
        const uint256 tip = chainActive.Tip()->GetBlockHash();
        Restart();
        BOOST_CHECK(chainActive.Tip()->GetBlockHash() == tip);
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(nu8_upgrade_tests, Nu8UpgradeSetup)

// case-180 (a), restart: block H has a v7 coinbase.
BOOST_AUTO_TEST_CASE(old_binary_rejection_is_forgotten)
{
    RejectThenReconnect(true, false);
}

// case-180 (b), restart: block H has a v5 coinbase (case-113).
BOOST_AUTO_TEST_CASE(old_binary_rejection_of_a_v5_coinbase_is_forgotten)
{
    RejectThenReconnect(false, false);
}

// case-180 (c): restart with -reindex, for both coinbase versions.
BOOST_AUTO_TEST_CASE(old_binary_rejection_is_forgotten_on_reindex)
{
    RejectThenReconnect(true, true);
}

BOOST_AUTO_TEST_CASE(old_binary_rejection_of_a_v5_coinbase_is_forgotten_on_reindex)
{
    RejectThenReconnect(false, true);
}

BOOST_AUTO_TEST_SUITE_END()

#endif // ENABLE_MINING
