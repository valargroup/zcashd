// Copyright (c) 2026 The Zcash developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php .

#include "arith_uint256.h"
#include "chainparams.h"
#include "consensus/upgrades.h"
#include "crypto/equihash.h"
#include "hash.h"
#include "main.h"
#include "miner.h"
#include "net.h"
#include "pow.h"
#include "script/script.h"
#include "serialize.h"
#include "streams.h"
#include "util/time.h"
#include "version.h"

#include "test/test_bitcoin.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <boost/test/unit_test.hpp>

// The sidecar link: zcashd-compat's single -connect peer is a Zakura node. zcashd-compat
// never disconnects or bans that peer (D-11), it ignores bytes after a `tx` or `block`
// message body as Zakura does, and it fetches a block again after a "time-too-new" reject.

struct COrphanTx {
    CTransaction tx;
    NodeId fromPeer;
};
extern std::map<uint256, COrphanTx> mapOrphanTransactions;
extern void EraseOrphansFor(NodeId peer);

namespace {

/** The -connect argument that names the Zakura node. */
const std::string SIDECAR = "zakura.test:18344";

CAddress TestAddress(uint32_t i)
{
    struct in_addr s;
    s.s_addr = i;
    return CAddress(CService(CNetAddr(s), Params().GetDefaultPort()));
}

/** A regtest node whose -connect names the Zakura node, outside initial block download. */
struct LinkSetup : public TestingSetup {
    bool previousIBD;

    LinkSetup() : TestingSetup(CBaseChainParams::REGTEST)
    {
        mapMultiArgs["-connect"] = {SIDECAR};
        CNode::ClearBanned();
        previousIBD = TestSetIBD(false);
    }

    ~LinkSetup()
    {
        TestSetIBD(previousIBD);
        CNode::ClearBanned();
        mapMultiArgs.erase("-connect");
    }
};

/**
 * An outbound peer at `ip`, dialled as `dest`. It is the sidecar peer when `dest` is
 * SIDECAR. With `nVersion` 0 it has not sent `version` yet; otherwise it is past the
 * version handshake with that protocol version.
 */
std::unique_ptr<CNode> MakePeer(uint32_t ip, const std::string& dest, int nVersion = PROTOCOL_VERSION)
{
    auto peer = std::make_unique<CNode>(INVALID_SOCKET, TestAddress(ip), dest, false);
    MarkSidecarPeer(*peer, dest);
    peer->nVersion = nVersion;
    const int streamVersion = nVersion == 0 ? INIT_PROTO_VERSION : std::min(nVersion, PROTOCOL_VERSION);
    {
        LOCK(peer->cs_vSend);
        peer->ssSend.SetVersion(streamVersion);
    }
    {
        LOCK(peer->cs_vRecvMsg);
        peer->SetRecvVersion(streamVersion);
    }
    {
        LOCK(peer->cs_filter);
        peer->fRelayTxes = true;
    }
    return peer;
}

/** Queues a P2P message from `node`, as if it had arrived from the network. */
void ReceiveRawMessage(CNode& node, const char* command, const CDataStream& payload)
{
    CDataStream msg(SER_NETWORK, PROTOCOL_VERSION);
    CMessageHeader hdr(Params().MessageStart(), command, payload.size());
    uint256 hash = Hash(payload.begin(), payload.end());
    memcpy(hdr.pchChecksum, hash.begin(), CMessageHeader::CHECKSUM_SIZE);
    msg << hdr;
    msg.insert(msg.end(), payload.begin(), payload.end());
    LOCK(node.cs_vRecvMsg);
    BOOST_REQUIRE(node.ReceiveMsgBytes((const char*)&msg[0], msg.size()));
}

/** A `reject` message queued to send. */
struct Reject {
    std::string message;
    unsigned char code;
    std::string reason;
};

/** The `reject` messages queued to send to `node`, in send order. */
std::vector<Reject> Rejects(CNode& node)
{
    std::vector<Reject> rejects;
    LOCK(node.cs_vSend);
    for (const CSerializeData& msg : node.vSendMsg) {
        CDataStream ss(msg, SER_NETWORK, PROTOCOL_VERSION);
        CMessageHeader hdr(Params().MessageStart());
        ss >> hdr;
        if (hdr.GetCommand() != "reject") {
            continue;
        }
        Reject reject;
        ss >> LIMITED_STRING(reject.message, CMessageHeader::COMMAND_SIZE) >> reject.code >>
            LIMITED_STRING(reject.reason, MAX_REJECT_MESSAGE_LENGTH);
        rejects.push_back(reject);
    }
    return rejects;
}

int Misbehavior(const CNode& node)
{
    CNodeStateStats stats;
    BOOST_REQUIRE(GetNodeStateStats(node.GetId(), stats));
    return stats.nMisbehavior;
}

/** Processes the queued messages from `node`, then runs SendMessages for it. */
void Process(CNode& node)
{
    ProcessMessages(Params(), &node);
    SendMessages(Params().GetConsensus(), &node);
}

/** A transaction that spends a coin nobody has, so the mempool keeps it as an orphan. */
CTransaction OrphanTransaction()
{
    CMutableTransaction mtx;
    mtx.vin.resize(1);
    mtx.vin[0].prevout = COutPoint(GetRandHash(), 0);
    mtx.vin[0].scriptSig = CScript() << OP_1;
    mtx.vout.resize(1);
    mtx.vout[0].nValue = 1000;
    mtx.vout[0].scriptPubKey = CScript() << OP_1;
    return CTransaction(mtx);
}

/** A transaction that CheckTransaction rejects with a 100-point DoS verdict. */
CTransaction DuplicateInputTransaction(CAmount value)
{
    CMutableTransaction mtx;
    const COutPoint prevout(GetRandHash(), 0);
    mtx.vin.resize(2);
    for (CTxIn& txin : mtx.vin) {
        txin.prevout = prevout;
        txin.scriptSig = CScript() << OP_1;
    }
    mtx.vout.resize(1);
    mtx.vout[0].nValue = value;
    mtx.vout[0].scriptPubKey = CScript() << OP_1;
    return CTransaction(mtx);
}

/** Sends a `version` message with protocol version `nVersion` from `peer`. */
void SendVersion(CNode& peer, int nVersion)
{
    // A `version` message is serialized before the versions are known.
    CDataStream payload(SER_NETWORK, INIT_PROTO_VERSION);
    payload << nVersion << uint64_t(NODE_NETWORK) << GetTime() << CAddress(CService()) << CAddress(CService())
            << uint64_t(0x1234567890abcdef) << std::string("/Zakura:test/") << int(0) << true;
    ReceiveRawMessage(peer, "version", payload);
    Process(peer);
}

/** Sends a `ping` message from `peer`. */
void SendPing(CNode& peer)
{
    CDataStream payload(SER_NETWORK, PROTOCOL_VERSION);
    payload << uint64_t(1);
    ReceiveRawMessage(peer, "ping", payload);
    Process(peer);
}

/** Whether a `reject` with REJECT_OBSOLETE is queued to send to `node`. */
bool RejectedObsolete(CNode& node)
{
    const auto rejects = Rejects(node);
    return std::any_of(rejects.begin(), rejects.end(), [](const Reject& r) { return r.code == REJECT_OBSOLETE; });
}

/** Sets the activation height of `idx` on Regtest until it goes out of scope. */
struct ActivationGuard {
    Consensus::UpgradeIndex idx;
    int previous;

    ActivationGuard(Consensus::UpgradeIndex idxIn, int height) :
        idx(idxIn), previous(Params().GetConsensus().vUpgrades[idxIn].nActivationHeight)
    {
        UpdateNetworkUpgradeParameters(idx, height);
    }

    ~ActivationGuard() { UpdateNetworkUpgradeParameters(idx, previous); }

    void Set(int height) { UpdateNetworkUpgradeParameters(idx, height); }
};

#ifdef ENABLE_MINING
/** Solves the Equihash proof of work for `block`. */
void Solve(CBlock& block)
{
    const auto& consensus = Params().GetConsensus();
    eh_HashState eh_state = EhInitialiseState(consensus.nEquihashN, consensus.nEquihashK);
    CEquihashInput I{block};
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << I;
    eh_state.Update((unsigned char*)&ss[0], ss.size());
    bool found = false;
    do {
        block.nNonce = ArithToUint256(UintToArith256(block.nNonce) + 1);
        eh_HashState curr_state(eh_state);
        curr_state.Update(block.nNonce.begin(), block.nNonce.size());
        std::function<bool(std::vector<unsigned char>)> validBlock =
            [&block, &consensus](std::vector<unsigned char> soln) {
                block.nSolution = soln;
                return CheckProofOfWork(block.GetHash(), block.nBits, consensus);
            };
        found = EhBasicSolveUncancellable(consensus.nEquihashN, consensus.nEquihashK, curr_state, validBlock);
    } while (!found);
}

/** The next block after the tip, with time `nTime` if given, solved but not processed. */
CBlock NextBlock(std::optional<uint32_t> nTime = std::nullopt)
{
    boost::shared_ptr<CReserveScript> script(new CReserveScript());
    script->reserveScript = CScript() << OP_TRUE;
    std::unique_ptr<CBlockTemplate> tmpl(BlockAssembler(Params()).CreateNewBlock(script));
    unsigned int extraNonce = 0;
    IncrementExtraNonce(tmpl.get(), chainActive.Tip(), extraNonce, Params().GetConsensus());
    if (nTime.has_value()) {
        tmpl->block.nTime = nTime.value();
    }
    Solve(tmpl->block);
    return tmpl->block;
}

/** Sends `block` from `peer` in a `block` message, followed by `extra` zero bytes. */
void SendBlock(CNode& peer, const CBlock& block, size_t extra = 0)
{
    CDataStream payload(SER_NETWORK, PROTOCOL_VERSION);
    payload << block;
    payload.insert(payload.end(), extra, 0);
    ReceiveRawMessage(peer, "block", payload);
    Process(peer);
}

/** Fixes the clock at the current time until it goes out of scope. */
struct MockTimeGuard {
    MockTimeGuard()
    {
        int64_t nStartTime = GetTime();
        FixedClock::SetGlobal();
        FixedClock::Instance()->Set(std::chrono::seconds(nStartTime));
    }

    ~MockTimeGuard() { SystemClock::SetGlobal(); }

    void Set(int64_t nTime) { FixedClock::Instance()->Set(std::chrono::seconds(nTime)); }
};
#endif // ENABLE_MINING

} // namespace

BOOST_FIXTURE_TEST_SUITE(nu8_link_tests, LinkSetup)

BOOST_AUTO_TEST_CASE(sidecar_stays_connected_across_nu8)
{
    // case-137: the NU8 protocol version floor never disconnects the sidecar peer, neither
    // at the handshake nor when the tip reaches the NU8 activation height H. Another peer
    // below the floor is still disconnected. The floor reads the epoch at the tip height,
    // so moving H to the tip height (0) stands in for the tip reaching H.
    const auto upgrade = Consensus::UPGRADE_NU8;
    const int floor = Params().GetConsensus().vUpgrades[upgrade].nProtocolVersion;
    BOOST_REQUIRE_EQUAL(floor, 170200);
    // A zcashd-compat or Zakura release from before NU8.
    const int oldVersion = 170190;
    ActivationGuard nu7(Consensus::UPGRADE_NU7, Consensus::NetworkUpgrade::ALWAYS_ACTIVE);
    ActivationGuard activation(upgrade, 1);
    BOOST_REQUIRE_EQUAL(chainActive.Height(), 0);
    BOOST_REQUIRE_EQUAL(CurrentEpoch(0, Params().GetConsensus()), Consensus::UPGRADE_NU7);

    // Below H, both peers connect with the old version.
    auto sidecar = MakePeer(0xa0b0c001, SIDECAR, 0);
    auto other = MakePeer(0xa0b0c002, "other.test:18344", 0);
    SendVersion(*sidecar, oldVersion);
    SendVersion(*other, oldVersion);
    BOOST_CHECK_EQUAL(sidecar->nVersion, oldVersion);
    BOOST_CHECK_EQUAL(other->nVersion, oldVersion);
    BOOST_CHECK(!sidecar->fDisconnect && !other->fDisconnect);

    // At H, the connected sidecar stays; the other peer is disconnected.
    activation.Set(Consensus::NetworkUpgrade::ALWAYS_ACTIVE);
    BOOST_REQUIRE_EQUAL(CurrentEpoch(chainActive.Height(), Params().GetConsensus()), upgrade);
    SendPing(*sidecar);
    SendPing(*other);
    BOOST_CHECK(!sidecar->fDisconnect);
    BOOST_CHECK(!RejectedObsolete(*sidecar));
    BOOST_CHECK(other->fDisconnect);
    BOOST_CHECK(RejectedObsolete(*other));

    // At H, a new sidecar connection with the old version stays; another peer does not.
    auto newSidecar = MakePeer(0xa0b0c003, SIDECAR, 0);
    auto newOther = MakePeer(0xa0b0c004, "other.test:18344", 0);
    SendVersion(*newSidecar, oldVersion);
    SendVersion(*newOther, oldVersion);
    BOOST_CHECK_EQUAL(newSidecar->nVersion, oldVersion);
    BOOST_CHECK(!newSidecar->fDisconnect);
    BOOST_CHECK(!RejectedObsolete(*newSidecar));
    BOOST_CHECK(newOther->fDisconnect);
    BOOST_CHECK(RejectedObsolete(*newOther));

    // A peer at the floor connects.
    auto current = MakePeer(0xa0b0c005, "other.test:18344", 0);
    SendVersion(*current, floor);
    BOOST_CHECK_EQUAL(current->nVersion, floor);
    BOOST_CHECK(!current->fDisconnect);

    for (CNode* peer : {sidecar.get(), newSidecar.get()}) {
        BOOST_CHECK_EQUAL(Misbehavior(*peer), 0);
        BOOST_CHECK(!CNode::IsBanned(peer->addr));
    }
}

BOOST_AUTO_TEST_CASE(advertises_no_zakura_only_service_bits)
{
    // case-139: zcashd-compat never advertises Zakura's bit 24 (NODE_P2P_V2), 25
    // (NODE_PRUNED) or 26 (NODE_BLOCK_PUSH). Zakura pushes full blocks without `inv` to a
    // peer with bit 26 and offers the v2 upgrade to a peer with bit 24.
    const uint64_t zakuraOnly = (uint64_t(1) << 24) | (uint64_t(1) << 25) | (uint64_t(1) << 26);
    BOOST_CHECK_EQUAL(nLocalServices & zakuraOnly, 0u);
    BOOST_CHECK(nLocalServices & NODE_NETWORK);
}

BOOST_AUTO_TEST_CASE(rejections_never_punish_the_sidecar)
{
    // case-143: zcashd-compat rejects a transaction that the sidecar relays, logs the
    // verdict, and keeps the sidecar connected and unbanned. Another peer is still
    // disconnected and banned for the same verdict.
    auto sidecar = MakePeer(0xa0b0c001, SIDECAR);
    auto other = MakePeer(0xa0b0c002, "other.test:18344");
    BOOST_REQUIRE(sidecar->fSidecarPeer && sidecar->fWhitelisted);
    BOOST_REQUIRE(!other->fSidecarPeer && !other->fWhitelisted);

    for (auto [peer, value] : {std::make_pair(sidecar.get(), CAmount(1000)), std::make_pair(other.get(), CAmount(2000))}) {
        CDataStream payload(SER_NETWORK, PROTOCOL_VERSION);
        payload << DuplicateInputTransaction(value);
        ReceiveRawMessage(*peer, "tx", payload);
        Process(*peer);
        const auto rejects = Rejects(*peer);
        BOOST_REQUIRE_EQUAL(rejects.size(), 1u);
        BOOST_CHECK_EQUAL(rejects[0].message, "tx");
        BOOST_CHECK_EQUAL(rejects[0].reason, "bad-txns-inputs-duplicate");
        BOOST_CHECK_EQUAL(Misbehavior(*peer), 100);
    }

    BOOST_CHECK(!sidecar->fDisconnect);
    BOOST_CHECK(!CNode::IsBanned(sidecar->addr));
    BOOST_CHECK(other->fDisconnect);
    BOOST_CHECK(CNode::IsBanned(other->addr));
}

BOOST_AUTO_TEST_CASE(trailing_bytes_after_tx_and_block)
{
    // case-142: zcashd-compat ignores bytes after a `tx` or `block` message body, as Zakura
    // does, and the IDs exclude them. Header length and checksum cover the extra bytes.
    auto sidecar = MakePeer(0xa0b0c001, SIDECAR);
    for (size_t extra : {size_t(1), size_t(32)}) {
        const CTransaction tx = OrphanTransaction();
        CDataStream payload(SER_NETWORK, PROTOCOL_VERSION);
        payload << tx;
        payload.insert(payload.end(), extra, 0);
        ReceiveRawMessage(*sidecar, "tx", payload);
        Process(*sidecar);
        BOOST_CHECK(mapOrphanTransactions.count(tx.GetHash()) == 1);
    }
#ifdef ENABLE_MINING
    // The same for a `block` message: the block connects.
    for (size_t extra : {size_t(1), size_t(32)}) {
        const CBlock block = NextBlock();
        SendBlock(*sidecar, block, extra);
        BOOST_CHECK(chainActive.Tip()->GetBlockHash() == block.GetHash());
    }
#endif
    BOOST_CHECK(Rejects(*sidecar).empty());
    BOOST_CHECK_EQUAL(Misbehavior(*sidecar), 0);
    BOOST_CHECK(!sidecar->fDisconnect);
    EraseOrphansFor(sidecar->GetId());
}

#ifdef ENABLE_MINING
BOOST_AUTO_TEST_CASE(time_too_new_block_is_fetched_again)
{
    // case-174: a block whose time is too far ahead of the local clock is rejected but not
    // stored as invalid, so it connects when the sidecar sends it again after the clock
    // catches up. Zakura's limits: local time + 2 hours (zakura-chain/src/block/header.rs)
    // and median-time-past + 90 minutes (zakura-state/src/service/read/difficulty.rs).
    MockTimeGuard clock;
    auto sidecar = MakePeer(0xa0b0c001, SIDECAR);
    SendBlock(*sidecar, NextBlock());
    BOOST_REQUIRE_EQUAL(chainActive.Height(), 1);

    // Height 2 is the first height with the median-time-past rule on Regtest.
    const int64_t limitMTP = chainActive.Tip()->GetMedianTimePast() + MAX_FUTURE_BLOCK_TIME_MTP;
    const CBlock aheadOfMTP = NextBlock(limitMTP + 1);
    const CBlock atMTP = NextBlock(limitMTP);

    // The sidecar host's clock lags: atMTP is 1 second past local time + 2 hours.
    clock.Set(limitMTP - MAX_FUTURE_BLOCK_TIME_LOCAL - 1);
    SendBlock(*sidecar, atMTP);
    BOOST_CHECK_EQUAL(chainActive.Height(), 1);
    {
        LOCK(cs_main);
        BOOST_CHECK(mapBlockIndex.count(atMTP.GetHash()) == 0);
    }
    auto rejects = Rejects(*sidecar);
    BOOST_REQUIRE_EQUAL(rejects.size(), 1u);
    BOOST_CHECK_EQUAL(rejects[0].reason, "time-too-new");

    // A block past median-time-past + 90 minutes stays rejected after the clock catches up.
    clock.Set(limitMTP - MAX_FUTURE_BLOCK_TIME_LOCAL);
    SendBlock(*sidecar, aheadOfMTP);
    BOOST_CHECK_EQUAL(chainActive.Height(), 1);
    rejects = Rejects(*sidecar);
    BOOST_REQUIRE_EQUAL(rejects.size(), 2u);
    BOOST_CHECK_EQUAL(rejects[1].reason, "time-too-far-ahead-of-mtp");

    // At the local limit the same block connects.
    SendBlock(*sidecar, atMTP);
    BOOST_CHECK(chainActive.Tip()->GetBlockHash() == atMTP.GetHash());
    BOOST_CHECK_EQUAL(Rejects(*sidecar).size(), 2u);
    BOOST_CHECK_EQUAL(Misbehavior(*sidecar), 0);
    BOOST_CHECK(!sidecar->fDisconnect);
}
#endif // ENABLE_MINING

BOOST_AUTO_TEST_SUITE_END()
