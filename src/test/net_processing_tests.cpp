// Copyright (c) 2024-2026 The DeFiChain developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Unit tests for P2P net_processing: adaptive stalling timeout, peer lifecycle,
// protocol message handling, misbehavior/banning, and FetchBlock validation.

#include <banman.h>
#include <bloom.h>
#include <chainparams.h>
#include <net.h>
#include <net_processing.h>
#include <net_processing_stalling.h>
#include <netmessagemaker.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <streams.h>
#include <test/setup_common.h>
#include <util/system.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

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

BOOST_AUTO_TEST_CASE(process_messages_handshake_features_wtxidrelay_sendaddrv2_sendcmpct) {
    auto connman = std::make_unique<CConnman>(0x4343, 0x4343);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);

    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    // 1. Pre-VERACK WTXIDRELAY and SENDADDRV2 negotiate features cleanly; post-VERACK triggers disconnect
    {
        const NodeId pid = 42010;
        CAddress addr(MakePeerService(0x0a000010), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;

        PushRecvMessage(peer, protoMaker.Make(NetMsgType::WTXIDRELAY));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::SENDADDRV2));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        for (int i = 0; i < 3; ++i) {
            peerLogic->ProcessMessages(&peer, interrupt);
        }
        BOOST_CHECK(!peer.fDisconnect.load());
        BOOST_CHECK(peer.fSuccessfullyConnected.load());
        BOOST_CHECK(peer.m_wants_addrv2.load());

        // Post-VERACK WTXIDRELAY must disconnect the peer
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::WTXIDRELAY));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(peer.fDisconnect.load());
        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 2. Post-VERACK SENDADDRV2 sets m_wants_addrv2 without disconnecting (per BIP155)
    {
        const NodeId pid = 42011;
        CAddress addr(MakePeerService(0x0a000011), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;

        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_REQUIRE(peer.fSuccessfullyConnected.load());

        PushRecvMessage(peer, protoMaker.Make(NetMsgType::SENDADDRV2));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::SENDADDRV2));
        peerLogic->ProcessMessages(&peer, interrupt);
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(!peer.fDisconnect.load());
        BOOST_CHECK(peer.m_wants_addrv2.load());
        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 3. SENDCMPCT versions (1, 2, unsupported 99)
    {
        const NodeId pid = 42012;
        CAddress addr(MakePeerService(0x0a000012), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;

        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::SENDCMPCT, false, uint64_t{1}));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::SENDCMPCT, true, uint64_t{2}));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::SENDCMPCT, true, uint64_t{99}));
        for (int i = 0; i < 4; ++i) {
            peerLogic->ProcessMessages(&peer, interrupt);
        }
        BOOST_CHECK(!peer.fDisconnect.load());
        CNodeStateStats stats;
        BOOST_REQUIRE(GetNodeStateStats(pid, stats));
        BOOST_CHECK_EQUAL(stats.nMisbehavior, 0);
        peerLogic->FinalizeNode(pid, updateConnTime);
    }
}

BOOST_AUTO_TEST_CASE(process_messages_dos_limits_inv_getdata_headers_addr_and_malformed) {
    auto connman = std::make_unique<CConnman>(0x4444, 0x4444);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);

    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    const NodeId pid = 42020;
    CAddress addr(MakePeerService(0x0a000020), NODE_NONE);
    CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
               ConnectionType::INBOUND);
    peer.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&peer);
    peer.nVersion = PROTOCOL_VERSION;
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_REQUIRE(peer.fSuccessfullyConnected.load());

    CNodeStateStats stats;

    // 1. Oversized ADDR (> 1000 entries) increments misbehavior by 20
    {
        std::vector<CAddress> addrs(1001, CAddress(MakePeerService(0x0a010001), NODE_NETWORK));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::ADDR, addrs));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_REQUIRE(GetNodeStateStats(pid, stats));
        BOOST_CHECK_EQUAL(stats.nMisbehavior, 20);
    }

    // 2. Oversized INV (> MAX_INV_SZ = 50000) increments misbehavior by 20
    {
        std::vector<CInv> invs(MAX_INV_SZ + 1, CInv(MSG_TX, uint256S("0x01")));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::INV, invs));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_REQUIRE(GetNodeStateStats(pid, stats));
        BOOST_CHECK_EQUAL(stats.nMisbehavior, 40);
    }

    // 3. Oversized GETDATA (> MAX_INV_SZ) increments misbehavior by 20
    {
        std::vector<CInv> gd(MAX_INV_SZ + 1, CInv(MSG_TX, uint256S("0x02")));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETDATA, gd));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_REQUIRE(GetNodeStateStats(pid, stats));
        BOOST_CHECK_EQUAL(stats.nMisbehavior, 60);
    }

    // 4. Oversized HEADERS (> 2000) increments misbehavior by 20
    {
        std::vector<CBlockHeader> hdrs(2001);
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::HEADERS, hdrs));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_REQUIRE(GetNodeStateStats(pid, stats));
        BOOST_CHECK_EQUAL(stats.nMisbehavior, 80);
    }

    // 5. Non-continuous HEADERS (first connects to genesis, second prevhash != first hash) increments misbehavior by 20
    //    HEADERS wire format serializes each CBlockHeader followed by a 0x00 tx count (i.e. CBlock with empty vtx).
    {
        std::vector<CBlock> non_cont(2);
        non_cont[0].nVersion = 1;
        non_cont[0].hashPrevBlock = Params().GenesisBlock().GetHash();
        non_cont[1].nVersion = 1;
        non_cont[1].hashPrevBlock = uint256S("0xdeadbeef");
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::HEADERS, non_cont));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_REQUIRE(GetNodeStateStats(pid, stats));
        BOOST_CHECK_EQUAL(stats.nMisbehavior, 100);
    }

    peerLogic->FinalizeNode(pid, updateConnTime);

    // 6. Valid ADDR, INV, GETDATA, empty HEADERS, GETHEADERS, GETBLOCKS, NOTFOUND, and malformed/unknown messages
    const NodeId pid2 = 42021;
    CAddress addr2(MakePeerService(0x0a000021), NODE_NONE);
    CNode peer2(pid2, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr2, 0, 0, CAddress(), 0, "",
                ConnectionType::INBOUND);
    peer2.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&peer2);
    peer2.nVersion = PROTOCOL_VERSION;
    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::VERACK));
    peerLogic->ProcessMessages(&peer2, interrupt);

    std::vector<CAddress> small_addrs = {CAddress(MakePeerService(0x08080808), NODE_NETWORK)};
    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::ADDR, small_addrs));

    std::vector<CInv> small_inv = {
        CInv(MSG_TX, uint256S("0x1111")),
        CInv(MSG_WTX, uint256S("0x2222")),
        CInv(MSG_BLOCK, uint256S("0x3333")),
    };
    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::INV, small_inv));
    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::GETDATA, small_inv));
    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::HEADERS, std::vector<CBlockHeader>{}));
    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::GETHEADERS, CBlockLocator(), uint256()));
    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::GETBLOCKS, CBlockLocator(), uint256()));
    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::NOTFOUND, small_inv));

    // Malformed/truncated messages and unknown command must not crash or leak queue size
    CSerializedNetMsg trunc_feefilter;
    trunc_feefilter.command = NetMsgType::FEEFILTER;
    trunc_feefilter.data = {0x01, 0x02}; // expects 8-byte int64_t
    PushRecvMessage(peer2, std::move(trunc_feefilter));

    CSerializedNetMsg trunc_tx;
    trunc_tx.command = NetMsgType::TX;
    trunc_tx.data = {0x01};
    PushRecvMessage(peer2, std::move(trunc_tx));

    CSerializedNetMsg unknown_cmd;
    unknown_cmd.command = "boguscmd";
    unknown_cmd.data = {0xde, 0xad, 0xbe, 0xef};
    PushRecvMessage(peer2, std::move(unknown_cmd));

    for (int i = 0; i < 10; ++i) {
        peerLogic->ProcessMessages(&peer2, interrupt);
    }
    BOOST_CHECK(!peer2.fDisconnect.load());
    {
        LOCK(peer2.cs_vProcessMsg);
        BOOST_CHECK(peer2.vProcessMsg.empty());
        BOOST_CHECK_EQUAL(peer2.nProcessQueueSize, 0U);
    }
    peerLogic->FinalizeNode(pid2, updateConnTime);
}

BOOST_AUTO_TEST_CASE(process_messages_pong_mempool_getaddr_bloom_and_block_relay) {
    auto connman = std::make_unique<CConnman>(0x4545, 0x4545);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);

    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    // 1. PONG matching nonce, mismatched nonce, unsolicited PONG, and GETADDR rate-limiting
    {
        const NodeId pid = 42030;
        CAddress addr(MakePeerService(0x0a000030), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        peerLogic->ProcessMessages(&peer, interrupt);

        // Matching PONG clears nPingNonceSent
        peer.nPingNonceSent = 0xfeedfaceULL;
        peer.nPingUsecStart = GetTimeMicros() - 5000;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::PONG, uint64_t{0xfeedfaceULL}));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK_EQUAL(peer.nPingNonceSent.load(), 0U);
        BOOST_CHECK(peer.nPingUsecTime.load() >= 0);

        // Unsolicited PONG and mismatched PONG are tolerated without disconnect
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::PONG, uint64_t{0x12345678ULL}));
        peer.nPingNonceSent = 0xaaaaaaaaULL;
        peer.nPingUsecStart = GetTimeMicros();
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::PONG, uint64_t{0xbbbbbbbbULL}));
        peerLogic->ProcessMessages(&peer, interrupt);
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK_EQUAL(peer.nPingNonceSent.load(), 0xaaaaaaaaULL);
        BOOST_CHECK(!peer.fDisconnect.load());

        // GETADDR on inbound peer sets fSentAddr on first call and rate-limits repeat calls
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETADDR));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETADDR));
        peerLogic->ProcessMessages(&peer, interrupt);
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(peer.fSentAddr);
        BOOST_CHECK(!peer.fDisconnect.load());

        // MEMPOOL without PF_MEMPOOL / NODE_BLOOM disconnects peer
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::MEMPOOL));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(peer.fDisconnect.load());

        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 2. MEMPOOL with NODE_BLOOM service flag succeeds and sets fSendMempool
    {
        const NodeId pid = 42031;
        CAddress addr(MakePeerService(0x0a000031), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS | NODE_BLOOM), 0, INVALID_SOCKET, addr, 0, 0,
                   CAddress(), 0, "", ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::MEMPOOL));
        peerLogic->ProcessMessages(&peer, interrupt);
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(!peer.fDisconnect.load());
        BOOST_CHECK(peer.fSendMempool);
        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 3. FILTERLOAD / FILTERADD / FILTERCLEAR: rejected without NODE_BLOOM; accepted with NODE_BLOOM
    {
        const NodeId pid_nobloom = 42032;
        CAddress addr(MakePeerService(0x0a000032), NODE_NONE);
        CNode peer(pid_nobloom, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0,
                   "", ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        CBloomFilter filter(10, 0.01, 0, BLOOM_UPDATE_ALL);
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::FILTERLOAD, filter));
        peerLogic->ProcessMessages(&peer, interrupt);
        peerLogic->ProcessMessages(&peer, interrupt);
        // For nVersion >= NO_BLOOM_VERSION, FILTERLOAD without NODE_BLOOM adds 100 misbehavior
        CNodeStateStats stats;
        BOOST_REQUIRE(GetNodeStateStats(pid_nobloom, stats));
        BOOST_CHECK_GE(stats.nMisbehavior, 100);

        // For nVersion < NO_BLOOM_VERSION, FILTERLOAD without NODE_BLOOM disconnects immediately
        peer.nVersion = NO_BLOOM_VERSION - 1;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::FILTERLOAD, filter));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(peer.fDisconnect.load());
        peerLogic->FinalizeNode(pid_nobloom, updateConnTime);
    }
    {
        const NodeId pid_bloom = 42033;
        CAddress addr(MakePeerService(0x0a000033), NODE_NONE);
        CNode peer(pid_bloom, ServiceFlags(NODE_NETWORK | NODE_WITNESS | NODE_BLOOM), 0, INVALID_SOCKET, addr, 0, 0,
                   CAddress(), 0, "", ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        CBloomFilter filter(10, 0.01, 0, BLOOM_UPDATE_ALL);
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::FILTERLOAD, filter));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::FILTERADD, std::vector<unsigned char>{0x01, 0x02, 0x03}));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::FILTERCLEAR));
        for (int i = 0; i < 4; ++i) {
            peerLogic->ProcessMessages(&peer, interrupt);
        }
        BOOST_CHECK(!peer.fDisconnect.load());

        // Oversized FILTERADD (> MAX_SCRIPT_ELEMENT_SIZE = 520) triggers 100 misbehavior
        std::vector<unsigned char> huge_elem(521, 0xaa);
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::FILTERADD, huge_elem));
        peerLogic->ProcessMessages(&peer, interrupt);
        CNodeStateStats stats;
        BOOST_REQUIRE(GetNodeStateStats(pid_bloom, stats));
        BOOST_CHECK_GE(stats.nMisbehavior, 100);
        peerLogic->FinalizeNode(pid_bloom, updateConnTime);
    }

    // 4. BLOCK_RELAY peer ignores ADDR/GETADDR cleanly
    {
        const NodeId pid_br = 42034;
        CAddress addr(MakePeerService(0x0a000034), NODE_NONE);
        CNode peer(pid_br, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::BLOCK_RELAY);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        std::vector<CAddress> addrs = {CAddress(MakePeerService(0x08080404), NODE_NETWORK)};
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::ADDR, addrs));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETADDR));
        for (int i = 0; i < 3; ++i) {
            peerLogic->ProcessMessages(&peer, interrupt);
        }
        BOOST_CHECK(!peer.fDisconnect.load());
        BOOST_CHECK(!peer.fSentAddr);
        peerLogic->FinalizeNode(pid_br, updateConnTime);
    }
}

BOOST_AUTO_TEST_CASE(check_if_banned_and_noban_protection) {
    auto connman = std::make_unique<CConnman>(0x4646, 0x4646);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto banman = std::make_unique<BanMan>(GetDataDir() / "banlist_net_proc_test.dat", nullptr, DEFAULT_MISBEHAVING_BANTIME);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), banman.get(), scheduler);

    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    // 1. Regular peer reaching misbehavior >= 100 is banned in BanMan on next ProcessMessages
    {
        const NodeId pid = 42040;
        CAddress addr(MakePeerService(0x0a000040), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        {
            LOCK(g_cs_peer_state);
            Misbehaving(pid, 100, "ban-trigger");
        }
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::PING, uint64_t{1}));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(banman->IsBanned(addr));
        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 2. Manual peer reaching misbehavior >= 100 is NOT disconnected and NOT banned
    {
        const NodeId pid = 42041;
        CAddress addr(MakePeerService(0x0a000041), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::MANUAL);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        {
            LOCK(g_cs_peer_state);
            Misbehaving(pid, 150, "manual-exempt");
        }
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::PING, uint64_t{2}));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(!peer.fDisconnect.load());
        BOOST_CHECK(!banman->IsBanned(addr));
        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 3. Local peer (127.0.0.1) reaching misbehavior >= 100 is disconnected but NOT banned
    {
        const NodeId pid = 42042;
        CAddress addr(MakePeerService(htonl(INADDR_LOOPBACK)), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        {
            LOCK(g_cs_peer_state);
            Misbehaving(pid, 100, "local-disconnect-only");
        }
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::PING, uint64_t{3}));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(peer.fDisconnect.load());
        BOOST_CHECK(!banman->IsBanned(addr));
        peerLogic->FinalizeNode(pid, updateConnTime);
    }
}

BOOST_AUTO_TEST_CASE(consider_eviction_and_send_messages) {
    auto connman = std::make_unique<CConnman>(0x4747, 0x4747);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    bool updateConnTime = false;

    // 1. Outbound full-relay peer behind tip: timeout -> GETHEADERS -> disconnect
    {
        const NodeId pid = 42050;
        CAddress addr(MakePeerService(0x0a000050), NODE_NETWORK);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::OUTBOUND_FULL_RELAY);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peer.nVersion = PROTOCOL_VERSION;
        peer.nServices = ServiceFlags(NODE_NETWORK | NODE_WITNESS);
        peer.fSuccessfullyConnected = true;
        peerLogic->InitializeNode(&peer);

        // SendMessages starts header sync (fSyncStarted = true) and queues initial protocol messages
        {
            LOCK(peer.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&peer));
        }

        const int64_t t0 = GetTime();
        {
            LOCK2(cs_main, g_cs_peer_state);
            // First check arms chain sync timeout (t0 + 20*60) if not already set by SendMessages
            peerLogic->ConsiderEviction(&peer, t0);
            BOOST_CHECK(!peer.fDisconnect.load());

            // Past CHAIN_SYNC_TIMEOUT: sends GETHEADERS and arms HEADERS_RESPONSE_TIME (120s)
            peerLogic->ConsiderEviction(&peer, t0 + 20 * 60 + 2);
            BOOST_CHECK(!peer.fDisconnect.load());

            // Past HEADERS_RESPONSE_TIME with no catching-up header: disconnects peer
            peerLogic->ConsiderEviction(&peer, t0 + 20 * 60 + 2 + 121);
            BOOST_CHECK(peer.fDisconnect.load());
        }

        // SendMessages returns early when fDisconnect is set
        {
            LOCK(peer.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&peer));
        }
        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 2. Manual outbound peer is never evicted by ConsiderEviction
    {
        const NodeId pid = 42051;
        CAddress addr(MakePeerService(0x0a000051), NODE_NETWORK);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::MANUAL);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peer.nVersion = PROTOCOL_VERSION;
        peer.nServices = ServiceFlags(NODE_NETWORK | NODE_WITNESS);
        peer.fSuccessfullyConnected = true;
        peerLogic->InitializeNode(&peer);
        {
            LOCK(peer.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&peer));
        }
        const int64_t t0 = 2000000;
        {
            LOCK2(cs_main, g_cs_peer_state);
            peerLogic->ConsiderEviction(&peer, t0);
            peerLogic->ConsiderEviction(&peer, t0 + 20 * 60 + 1);
            peerLogic->ConsiderEviction(&peer, t0 + 20 * 60 + 1 + 121);
            BOOST_CHECK(!peer.fDisconnect.load());
        }
        peerLogic->FinalizeNode(pid, updateConnTime);
    }
}

BOOST_AUTO_TEST_SUITE_END()
