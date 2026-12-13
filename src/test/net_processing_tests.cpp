// Copyright (c) 2024-2026 The DeFiChain developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Unit tests for P2P net_processing: adaptive stalling timeout, peer lifecycle,
// protocol message handling, misbehavior/banning, and FetchBlock validation.

#include <banman.h>
#include <chainparams.h>
#include <net.h>
#include <net_processing.h>
#include <net_processing_stalling.h>
#include <netmessagemaker.h>
#include <streams.h>
#include <test/setup_common.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <memory>

extern void Misbehaving(NodeId nodeid, int howmuch, const std::string &message = "")
    EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state);

namespace {

CService MakePeerService(uint32_t ipv4) {
    struct in_addr s;
    s.s_addr = ipv4;
    return CService(CNetAddr(s), Params().GetDefaultPort());
}

void PushRecvMessage(CNode &node, CSerializedNetMsg &&serialized) {
    CDataStream stream(serialized.data, SER_NETWORK, PROTOCOL_VERSION);
    CNetMessage msg(std::move(stream));
    msg.m_type = serialized.command;
    msg.m_message_size = static_cast<uint32_t>(serialized.data.size());
    msg.m_raw_message_size = static_cast<uint32_t>(serialized.data.size() + CMessageHeader::HEADER_SIZE);
    msg.m_time = GetTimeMicros();
    LOCK(node.cs_vProcessMsg);
    node.nProcessQueueSize += msg.m_raw_message_size;
    node.vProcessMsg.push_back(std::move(msg));
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(net_processing_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(stalling_timeout_constants) {
    BOOST_CHECK_EQUAL(BLOCK_STALLING_TIMEOUT_DEFAULT.count(), 2);
    BOOST_CHECK_EQUAL(BLOCK_STALLING_TIMEOUT_MAX.count(), 64);
    BOOST_CHECK_EQUAL(MANUAL_PEER_BLOCK_DOWNLOAD_COOLDOWN.count(), 2);
    BOOST_CHECK_EQUAL(
        std::chrono::duration_cast<std::chrono::seconds>(MANUAL_PEER_BLOCK_DOWNLOAD_COOLDOWN).count(), 120);
}

BOOST_AUTO_TEST_CASE(stalling_timeout_is_doubled_on_stall) {
    auto timeout = BLOCK_STALLING_TIMEOUT_DEFAULT;

    timeout = NextStallingTimeoutAfterStall(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 4);

    timeout = NextStallingTimeoutAfterStall(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 8);

    timeout = NextStallingTimeoutAfterStall(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 16);

    timeout = NextStallingTimeoutAfterStall(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 32);

    timeout = NextStallingTimeoutAfterStall(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 64);
}

BOOST_AUTO_TEST_CASE(stalling_timeout_is_capped_at_maximum) {
    auto timeout = BLOCK_STALLING_TIMEOUT_MAX;

    timeout = NextStallingTimeoutAfterStall(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), BLOCK_STALLING_TIMEOUT_MAX.count());

    // The maximum is never exceeded, no matter how often a peer stalls.
    for (int i = 0; i < 10; ++i) {
        timeout = NextStallingTimeoutAfterStall(timeout);
        BOOST_CHECK_EQUAL(timeout.count(), BLOCK_STALLING_TIMEOUT_MAX.count());
    }
}

BOOST_AUTO_TEST_CASE(stalling_timeout_decays_after_connected_block) {
    auto timeout = std::chrono::seconds{64};

    timeout = NextStallingTimeoutAfterBlock(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 54);

    timeout = NextStallingTimeoutAfterBlock(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 45);

    timeout = NextStallingTimeoutAfterBlock(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 38);
}

BOOST_AUTO_TEST_CASE(stalling_timeout_recovers_to_default) {
    auto timeout = std::chrono::seconds{4};

    timeout = NextStallingTimeoutAfterBlock(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 3);

    timeout = NextStallingTimeoutAfterBlock(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), 2);

    // The default value is never undercut.
    timeout = NextStallingTimeoutAfterBlock(timeout);
    BOOST_CHECK_EQUAL(timeout.count(), BLOCK_STALLING_TIMEOUT_DEFAULT.count());

    for (int i = 0; i < 10; ++i) {
        timeout = NextStallingTimeoutAfterBlock(timeout);
        BOOST_CHECK_EQUAL(timeout.count(), BLOCK_STALLING_TIMEOUT_DEFAULT.count());
    }
}

BOOST_AUTO_TEST_CASE(peer_lifecycle_misbehaving_and_fetch_block_guards) {
    auto connman = std::make_unique<CConnman>(0x1337, 0x1337);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);

    const NodeId peerId = 42001;
    CAddress addr(MakePeerService(0x0a000001), NODE_NONE);
    CNode peer(peerId,
               ServiceFlags(NODE_NETWORK | NODE_WITNESS),
               0,
               INVALID_SOCKET,
               addr,
               0,
               0,
               CAddress(),
               0,
               "",
               ConnectionType::OUTBOUND_FULL_RELAY);
    peer.SetSendVersion(PROTOCOL_VERSION);

    // Before InitializeNode: GetNodeStateStats returns false & FetchBlock rejects unknown peer
    CNodeStateStats stats;
    BOOST_CHECK(!GetNodeStateStats(peerId, stats));
    auto fetchErrUnknown = FetchBlock(peerId, uint256S("0x1234"));
    BOOST_CHECK(fetchErrUnknown.has_value());

    // After InitializeNode: stats exist with 0 misbehavior
    peerLogic->InitializeNode(&peer);
    BOOST_REQUIRE(GetNodeStateStats(peerId, stats));
    BOOST_CHECK_EQUAL(stats.nMisbehavior, 0);

    // Misbehaving accumulates score and marks disconnect at threshold (>= 100)
    {
        LOCK(g_cs_peer_state);
        Misbehaving(peerId, 25, "test-minor-violation");
    }
    BOOST_REQUIRE(GetNodeStateStats(peerId, stats));
    BOOST_CHECK_EQUAL(stats.nMisbehavior, 25);

    {
        LOCK(g_cs_peer_state);
        Misbehaving(peerId, 80, "test-ban-threshold");
    }
    BOOST_REQUIRE(GetNodeStateStats(peerId, stats));
    BOOST_CHECK_EQUAL(stats.nMisbehavior, 105);

    // FetchBlock rejects unknown block hash even for known peer
    auto fetchErrHash = FetchBlock(peerId, uint256S("0xdeadbeef"));
    BOOST_CHECK(fetchErrHash.has_value());

    // FinalizeNode removes peer state cleanly
    bool updateConnTime = false;
    peerLogic->FinalizeNode(peerId, updateConnTime);
    BOOST_CHECK(!GetNodeStateStats(peerId, stats));
}

BOOST_AUTO_TEST_CASE(process_messages_handles_handshake_ping_and_malformed_messages) {
    auto connman = std::make_unique<CConnman>(0x4242, 0x4242);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);

    const NodeId peerId = 42002;
    CAddress addr(MakePeerService(0x0a000002), NODE_NONE);
    CNode peer(peerId,
               ServiceFlags(NODE_NETWORK | NODE_WITNESS),
               0,
               INVALID_SOCKET,
               addr,
               0,
               0,
               CAddress(),
               0,
               "",
               ConnectionType::INBOUND);
    peer.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&peer);

    std::atomic<bool> interrupt{false};
    const CNetMsgMaker initMaker(INIT_PROTO_VERSION);
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);

    // 1. Pre-VERSION non-VERSION message increments misbehavior
    {
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::PING, uint64_t{0x11223344}));
        peerLogic->ProcessMessages(&peer, interrupt);
        CNodeStateStats stats;
        BOOST_REQUIRE(GetNodeStateStats(peerId, stats));
        BOOST_CHECK(stats.nMisbehavior > 0);
    }

    bool updateConnTime = false;
    peerLogic->FinalizeNode(peerId, updateConnTime);

    // 2. Peer with obsolete protocol VERSION (< MIN_PEER_PROTO_VERSION) is disconnected before AddTimeData
    {
        const NodeId obsoleteId = 42004;
        CAddress addrObs(MakePeerService(0x0a000004), NODE_NONE);
        CNode peerObs(obsoleteId,
                      ServiceFlags(NODE_NETWORK | NODE_WITNESS),
                      0,
                      INVALID_SOCKET,
                      addrObs,
                      0,
                      0,
                      CAddress(),
                      0,
                      "",
                      ConnectionType::INBOUND);
        peerObs.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peerObs);

        PushRecvMessage(peerObs,
                        initMaker.Make(NetMsgType::VERSION,
                                       int32_t{10000},
                                       static_cast<uint64_t>(NODE_NETWORK),
                                       GetTime(),
                                       CAddress(addrObs, NODE_NONE),
                                       CAddress(),
                                       uint64_t{0x5555},
                                       std::string("/old/"),
                                       int32_t{0},
                                       true));
        peerLogic->ProcessMessages(&peerObs, interrupt);
        BOOST_CHECK(peerObs.fDisconnect.load());
        peerLogic->FinalizeNode(obsoleteId, updateConnTime);
    }

    // 3. Handshaked peer: VERACK -> SENDHEADERS -> FEEFILTER -> PING -> duplicate VERSION
    //    (set nVersion directly to avoid polluting global timedata median filter used by timedata_tests)
    const NodeId peerId2 = 42003;
    CAddress addr2(MakePeerService(0x0a000003), NODE_NONE);
    CNode peer2(peerId2,
                ServiceFlags(NODE_NETWORK | NODE_WITNESS),
                0,
                INVALID_SOCKET,
                addr2,
                0,
                0,
                CAddress(),
                0,
                "",
                ConnectionType::INBOUND);
    peer2.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&peer2);
    peer2.nVersion = PROTOCOL_VERSION;

    // Send VERACK + SENDHEADERS + FEEFILTER + PING
    {
        PushRecvMessage(peer2, protoMaker.Make(NetMsgType::VERACK));
        PushRecvMessage(peer2, protoMaker.Make(NetMsgType::SENDHEADERS));
        PushRecvMessage(peer2, protoMaker.Make(NetMsgType::FEEFILTER, CAmount{2000}));
        PushRecvMessage(peer2, protoMaker.Make(NetMsgType::PING, uint64_t{0xabcdef0123456789ULL}));

        // Process all queued messages
        for (int i = 0; i < 4; ++i) {
            peerLogic->ProcessMessages(&peer2, interrupt);
        }
        BOOST_CHECK(!peer2.fDisconnect.load());
        BOOST_CHECK(peer2.fSuccessfullyConnected.load());
        {
            LOCK(peer2.cs_feeFilter);
            BOOST_CHECK_EQUAL(peer2.minFeeFilter, CAmount{2000});
        }
    }

    // Duplicate VERSION after handshake increments misbehavior (returns before AddTimeData)
    {
        PushRecvMessage(peer2,
                        initMaker.Make(NetMsgType::VERSION,
                                       PROTOCOL_VERSION,
                                       static_cast<uint64_t>(NODE_NETWORK),
                                       GetTime(),
                                       CAddress(addr2, NODE_NONE),
                                       CAddress(),
                                       uint64_t{0x1111},
                                       std::string("/dup/"),
                                       int32_t{0},
                                       true));
        peerLogic->ProcessMessages(&peer2, interrupt);
        CNodeStateStats stats;
        BOOST_REQUIRE(GetNodeStateStats(peerId2, stats));
        BOOST_CHECK(stats.nMisbehavior > 0);
    }

    peerLogic->FinalizeNode(peerId2, updateConnTime);
}

BOOST_AUTO_TEST_SUITE_END()
