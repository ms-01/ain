// Copyright (c) 2024-2026 The DeFiChain developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Unit tests for P2P net_processing: adaptive stalling timeout, peer lifecycle,
// protocol message handling, misbehavior/banning, and FetchBlock validation.

#include <banman.h>
#include <blockencodings.h>
#include <bloom.h>
#include <chain.h>
#include <chainparams.h>
#include <consensus/merkle.h>
#include <consensus/validation.h>
#include <dfi/anchors.h>
#include <dfi/masternodes.h>
#include <miner.h>
#include <net.h>
#include <net_processing.h>
#include <net_processing_stalling.h>
#include <netbase.h>
#include <netmessagemaker.h>
#include <pos.h>
#include <pos_kernel.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <script/sign.h>
#include <script/signingprovider.h>
#include <script/standard.h>
#include <streams.h>
#include <test/setup_common.h>
#include <txmempool.h>
#include <util/system.h>
#include <util/time.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

extern void Misbehaving(NodeId nodeid, int howmuch, const std::string &message = "")
    EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state);
extern void UpdateLastBlockAnnounceTime(NodeId node, int64_t time_in_seconds);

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

size_t GetSendMsgCount(CNode &node) {
    LOCK(node.cs_vSend);
    return node.vSendMsg.size();
}

std::shared_ptr<CBlock> BuildSignedNextBlock(const CBlockIndex *pprev,
                                             const uint256 &masternodeID,
                                             uint32_t mintedBlocks,
                                             const std::vector<CMutableTransaction> &txns = {},
                                             int64_t timeOverride = 0,
                                             uint32_t extraNonceSeed = 0) {
    const auto it = testMasternodeKeys.find(masternodeID);
    BOOST_REQUIRE(it != testMasternodeKeys.end());
    const CKey &minterKey = it->second.operatorKey;
    const CScript scriptPubKey = CScript() << ToByteVector(minterKey.GetPubKey()) << OP_CHECKSIG;

    const int nHeight = pprev->nHeight + 1;
    const Consensus::Params &consensus = Params().GetConsensus();

    auto pblock = std::make_shared<CBlock>();
    pblock->nVersion = ComputeBlockVersion(pprev, consensus);
    pblock->hashPrevBlock = pprev->GetBlockHash();
    const int64_t minTime = std::max(pprev->GetMedianTimePast() + 1, pprev->GetBlockTime() + 1);
    pblock->nTime = (timeOverride > 0) ? static_cast<uint32_t>(timeOverride)
                                       : static_cast<uint32_t>(std::max<int64_t>(minTime, GetTime()));
    pblock->nBits = pos::GetNextWorkRequired(pprev, pblock->nTime, consensus);
    pblock->deprecatedHeight = static_cast<uint64_t>(nHeight);
    pblock->mintedBlocks = mintedBlocks;
    pblock->stakeModifier = pos::ComputeStakeModifier(pprev->stakeModifier, minterKey.GetPubKey().GetID());

    CMutableTransaction coinbaseTx;
    coinbaseTx.vin.resize(1);
    coinbaseTx.vin[0].prevout.SetNull();
    coinbaseTx.vin[0].scriptSig = CScript() << nHeight << CScriptNum(extraNonceSeed) << OP_0;
    coinbaseTx.vout.resize(1);
    coinbaseTx.vout[0].scriptPubKey = scriptPubKey;
    coinbaseTx.vout[0].nValue = GetBlockSubsidy(nHeight, consensus);

    pblock->vtx.clear();
    pblock->vtx.push_back(MakeTransactionRef(std::move(coinbaseTx)));
    for (const auto &tx : txns) {
        pblock->vtx.push_back(MakeTransactionRef(tx));
    }

    if (IsWitnessEnabled(pprev, consensus)) {
        GenerateCoinbaseCommitment(*pblock, pprev, consensus);
    }

    pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);
    BOOST_REQUIRE(minterKey.SignCompact(pblock->GetHashToSign(), pblock->sig));
    return pblock;
}

CMutableTransaction BuildSignedSpendTx(const CTransaction &prevTx,
                                       uint32_t voutIdx,
                                       const CKey &key,
                                       CAmount fee,
                                       const CScript &destScript) {
    CMutableTransaction mtx;
    mtx.nVersion = prevTx.nVersion;
    mtx.vin.resize(1);
    mtx.vin[0].prevout = COutPoint(prevTx.GetHash(), voutIdx);
    mtx.vout.resize(1);
    mtx.vout[0].nValue = prevTx.vout[voutIdx].nValue - fee;
    mtx.vout[0].scriptPubKey = destScript;

    int hashType = SIGHASH_ALL;
    {
        LOCK(cs_main);
        const uint32_t nextHeight = static_cast<uint32_t>(::ChainActive().Height() + 1);
        if (Consensus::IsDF25Active(nextHeight, Params().GetConsensus())) {
            hashType |= SIGHASH_FORKID;
        }
    }
    const CScript &prevScript = prevTx.vout[voutIdx].scriptPubKey;
    std::vector<unsigned char> vchSig;
    const uint256 sighash = SignatureHash(prevScript, mtx, 0, hashType, 0, SigVersion::BASE);
    BOOST_REQUIRE(key.Sign(sighash, vchSig));
    vchSig.push_back(static_cast<unsigned char>(hashType));
    mtx.vin[0].scriptSig << vchSig;
    return mtx;
}

}  // namespace

struct CConnmanTest : public CConnman {
    using CConnman::CConnman;
    void PushTestNode(CNode *node) {
        LOCK(cs_vNodes);
        vNodes.push_back(node);
    }
    void ClearTestNodes() {
        LOCK(cs_vNodes);
        vNodes.clear();
    }
};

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

BOOST_AUTO_TEST_CASE(process_messages_addrv2_and_send_messages_paths) {
    auto connman = std::make_unique<CConnmanTest>(0x4848, 0x4848);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    CService onionSvc;
    BOOST_REQUIRE(Lookup("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion", onionSvc, 8555, false));
    CAddress onionAddr(onionSvc, NODE_NETWORK);
    onionAddr.nTime = static_cast<uint32_t>(GetAdjustedTime());
    CAddress ipv4Addr(MakePeerService(0x08080808), NODE_NETWORK);
    ipv4Addr.nTime = static_cast<uint32_t>(GetAdjustedTime());

    // 1. ADDRV2 processing: valid entries, oversized (>1000) misbehavior, and SendMessages ADDRV2 vs ADDR
    {
        const NodeId pid = 42060;
        CAddress addr(MakePeerService(0x0a000060), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::INBOUND);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::SENDADDRV2));
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        peerLogic->ProcessMessages(&peer, interrupt);
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_REQUIRE(peer.fSuccessfullyConnected.load());
        BOOST_REQUIRE(peer.m_wants_addrv2.load());

        // Valid ADDRV2 with IPv4 + Tor v3 onion
        std::vector<CAddress> v2Addrs = {ipv4Addr, onionAddr};
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::ADDRV2, CAddrV2Message(v2Addrs)));
        peerLogic->ProcessMessages(&peer, interrupt);
        CNodeStateStats stats;
        BOOST_REQUIRE(GetNodeStateStats(pid, stats));
        BOOST_CHECK_EQUAL(stats.nMisbehavior, 0);

        // Oversized ADDRV2 (> 1000 entries) increments misbehavior by 20
        std::vector<CAddress> hugeV2(1001, ipv4Addr);
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::ADDRV2, CAddrV2Message(hugeV2)));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_REQUIRE(GetNodeStateStats(pid, stats));
        BOOST_CHECK_EQUAL(stats.nMisbehavior, 20);

        // SendMessages sends ADDRV2, PING (queued), and FEEFILTER
        peer.vAddrToSend.push_back(ipv4Addr);
        peer.vAddrToSend.push_back(onionAddr);
        peer.nNextAddrSend = 0;
        peer.fPingQueued = true;
        peer.nextSendTimeFeeFilter = 0;
        {
            LOCK(peer.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&peer));
        }
        BOOST_CHECK(peer.vAddrToSend.empty());
        BOOST_CHECK(!peer.fPingQueued);
        BOOST_CHECK_NE(peer.nPingNonceSent.load(), 0U);
        CNodeStats nodeStats;
        peer.copyStats(nodeStats);
        BOOST_CHECK_GT(nodeStats.mapSendBytesPerMsgCmd[NetMsgType::ADDRV2], 0U);
        BOOST_CHECK_GT(nodeStats.mapSendBytesPerMsgCmd[NetMsgType::PING], 0U);
        BOOST_CHECK_GT(nodeStats.mapSendBytesPerMsgCmd[NetMsgType::FEEFILTER], 0U);

        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 2. Legacy peer (!m_wants_addrv2) skips Tor v3 in SendMessages and sends legacy ADDR + pre-BIP0031 PING
    {
        const NodeId pid = 42061;
        CAddress addr(MakePeerService(0x0a000061), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::INBOUND);
        peer.SetSendVersion(BIP0031_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = BIP0031_VERSION;
        peer.fSuccessfullyConnected = true;
        peer.vAddrToSend.push_back(ipv4Addr);
        peer.vAddrToSend.push_back(onionAddr);
        peer.nNextAddrSend = 0;
        peer.fPingQueued = true;
        {
            LOCK(peer.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&peer));
        }
        BOOST_CHECK(peer.vAddrToSend.empty());
        BOOST_CHECK_EQUAL(peer.nPingNonceSent.load(), 0U);
        CNodeStats nodeStats;
        peer.copyStats(nodeStats);
        BOOST_CHECK_GT(nodeStats.mapSendBytesPerMsgCmd[NetMsgType::ADDR], 0U);
        BOOST_CHECK_EQUAL(nodeStats.mapSendBytesPerMsgCmd[NetMsgType::ADDRV2], 0U);
        BOOST_CHECK_GT(nodeStats.mapSendBytesPerMsgCmd[NetMsgType::PING], 0U);

        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 3. BLOCK_RELAY peer ignores ADDRV2 cleanly
    {
        const NodeId pid = 42062;
        CAddress addr(MakePeerService(0x0a000062), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::BLOCK_RELAY);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
        std::vector<CAddress> v2Addrs = {ipv4Addr};
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::ADDRV2, CAddrV2Message(v2Addrs)));
        peerLogic->ProcessMessages(&peer, interrupt);
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(!peer.fDisconnect.load());
        peerLogic->FinalizeNode(pid, updateConnTime);
    }
}

BOOST_FIXTURE_TEST_CASE(process_messages_tx_orphan_and_relay_paths, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x4949, 0x4949);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    const CScript destScript = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
    // Mine 1 extra block so m_coinbase_txns[0] (height 1) reaches COINBASE_MATURITY (100 confirmations)
    CreateAndProcessBlock({}, destScript, testMasternodeKeys.begin()->first);

    // Build a valid 2-tx chain: coinbase[0] -> txParent -> txChild
    CMutableTransaction mtxParent = BuildSignedSpendTx(*m_coinbase_txns[0], 0, coinbaseKey, 10000, destScript);
    CTransaction txParent(mtxParent);
    CMutableTransaction mtxChild = BuildSignedSpendTx(txParent, 0, coinbaseKey, 10000, destScript);
    CTransaction txChild(mtxChild);

    // 1. BLOCK_RELAY peer sending TX is ignored without adding to mempool
    {
        const NodeId pid = 42070;
        CAddress addr(MakePeerService(0x0a000070), NODE_NONE);
        CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
                   ConnectionType::BLOCK_RELAY);
        peer.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer);
        peer.nVersion = PROTOCOL_VERSION;
        peer.fSuccessfullyConnected = true;
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::TX, txParent));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(!mempool.exists(txParent.GetHash()));
        peerLogic->FinalizeNode(pid, updateConnTime);
    }

    // 2. Orphan resolution: peer1 sends child first -> peer2 duplicates child (extra announcer) ->
    //    peer2 disconnects -> peer1 sends parent -> both parent and child enter mempool
    const NodeId pid1 = 42071;
    const NodeId pid2 = 42072;
    CAddress addr1(MakePeerService(0x0a000071), NODE_NONE);
    CAddress addr2(MakePeerService(0x0a000072), NODE_NONE);
    CNode peer1(pid1, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr1, 0, 0, CAddress(), 0, "",
                ConnectionType::INBOUND);
    CNode peer2(pid2, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr2, 0, 0, CAddress(), 0, "",
                ConnectionType::INBOUND);
    peer1.SetSendVersion(PROTOCOL_VERSION);
    peer2.SetSendVersion(PROTOCOL_VERSION);
    peer1.nNextInvSend = 0;
    peerLogic->InitializeNode(&peer1);
    peerLogic->InitializeNode(&peer2);
    peer1.nVersion = PROTOCOL_VERSION;
    peer2.nVersion = PROTOCOL_VERSION;
    peer1.m_wtxid_relay = true;
    peer1.fSuccessfullyConnected = true;
    peer2.fSuccessfullyConnected = true;
    connman->PushTestNode(&peer1);
    connman->PushTestNode(&peer2);

    // Send orphan child from peer1, then duplicate from peer2
    PushRecvMessage(peer1, protoMaker.Make(NetMsgType::TX, txChild));
    peerLogic->ProcessMessages(&peer1, interrupt);
    BOOST_CHECK(!mempool.exists(txChild.GetHash()));

    PushRecvMessage(peer2, protoMaker.Make(NetMsgType::TX, txChild));
    peerLogic->ProcessMessages(&peer2, interrupt);
    BOOST_CHECK(!mempool.exists(txChild.GetHash()));

    // Finalizing peer2 must keep the orphan because peer1 is still an announcer
    peerLogic->FinalizeNode(pid2, updateConnTime);
    connman->ClearTestNodes();
    connman->PushTestNode(&peer1);

    // Sending parent from peer1 resolves orphan child and accepts both into mempool
    PushRecvMessage(peer1, protoMaker.Make(NetMsgType::TX, txParent));
    peerLogic->ProcessMessages(&peer1, interrupt);
    BOOST_CHECK(mempool.exists(txParent.GetHash()));
    BOOST_CHECK(mempool.exists(txChild.GetHash()));

    // 3. RelayTransaction + SendMessages trickle & BIP35 MEMPOOL response (populates mapRelay)
    const NodeId pid3 = 42073;
    CAddress addr3(MakePeerService(0x0a000073), NODE_NONE);
    CNode peer3(pid3, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr3, 0, 0, CAddress(), 0, "",
                ConnectionType::INBOUND);
    peer3.SetSendVersion(PROTOCOL_VERSION);
    peer3.nVersion = PROTOCOL_VERSION;
    peer3.m_wtxid_relay = true;
    peer3.fSuccessfullyConnected = true;
    peer3.nNextInvSend = 0;
    peerLogic->InitializeNode(&peer3);
    connman->PushTestNode(&peer3);

    RelayTransaction(txParent.GetHash(), *connman);
    RelayTransaction(txChild.GetHash(), *connman);
    peer3.fSendMempool = true;
    {
        LOCK(peer3.cs_sendProcessing);
        BOOST_CHECK(peerLogic->SendMessages(&peer3));
    }
    BOOST_CHECK(!peer3.fSendMempool);
    {
        CNodeStats st;
        peer3.copyStats(st);
        BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::INV], 0U);
    }

    // 4. GETDATA for MSG_TX, MSG_WTX (in mapRelay / mempool) and unknown tx (triggers NOTFOUND)
    std::vector<CInv> getdataInvs = {
        CInv(MSG_TX, txParent.GetHash()),
        CInv(MSG_WTX, txChild.GetWitnessHash()),
        CInv(MSG_TX, uint256S("0xdeadbeef0001")),
    };
    PushRecvMessage(peer3, protoMaker.Make(NetMsgType::GETDATA, getdataInvs));
    for (int i = 0; i < 4; ++i) {
        peerLogic->ProcessMessages(&peer3, interrupt);
    }
    {
        CNodeStats st;
        peer3.copyStats(st);
        BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::TX], 0U);
        BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::NOTFOUND], 0U);
    }

    // 5. Invalid TX (empty vin/vout) is rejected cleanly
    CMutableTransaction badTx;
    PushRecvMessage(peer1, protoMaker.Make(NetMsgType::TX, CTransaction(badTx)));
    peerLogic->ProcessMessages(&peer1, interrupt);

    connman->ClearTestNodes();
    peerLogic->FinalizeNode(pid3, updateConnTime);
    peerLogic->FinalizeNode(pid1, updateConnTime);
}

BOOST_FIXTURE_TEST_CASE(process_messages_headers_block_getheaders_getblocks_getdata_and_fetchblock, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x4a4a, 0x4a4a);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    const NodeId pid = 42080;
    CAddress addr(MakePeerService(0x0a000080), NODE_NONE);
    CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS | NODE_BLOOM), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0,
               "", ConnectionType::INBOUND);
    peer.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&peer);
    peer.nVersion = PROTOCOL_VERSION;
    peer.fSuccessfullyConnected = true;

    const CBlockIndex *genesisIdx = nullptr;
    const CBlockIndex *tipIdx = nullptr;
    CBlockLocator genesisLocator;
    {
        LOCK(cs_main);
        genesisIdx = ::ChainActive().Genesis();
        tipIdx = ::ChainActive().Tip();
        genesisLocator = ::ChainActive().GetLocator(genesisIdx);
    }
    BOOST_REQUIRE(genesisIdx != nullptr);
    BOOST_REQUIRE(tipIdx != nullptr);

    // 1. GETBLOCKS from genesis locator queues block inventories
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETBLOCKS, genesisLocator, tipIdx->GetBlockHash()));
    peerLogic->ProcessMessages(&peer, interrupt);
    {
        LOCK(peer.cs_inventory);
        BOOST_CHECK(!peer.vInventoryBlockToSend.empty());
    }

    // 2. GETHEADERS from genesis locator sends HEADERS response
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETHEADERS, genesisLocator, tipIdx->GetBlockHash()));
    peerLogic->ProcessMessages(&peer, interrupt);
    {
        CNodeStats st;
        peer.copyStats(st);
        BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::HEADERS], 0U);
    }

    // 3. GETDATA for MSG_BLOCK, MSG_CMPCT_BLOCK, MSG_FILTERED_BLOCK, and unknown block
    CBloomFilter filter(10, 0.01, 0, BLOOM_UPDATE_ALL);
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::FILTERLOAD, filter));
    peerLogic->ProcessMessages(&peer, interrupt);

    std::vector<CInv> blockInvs = {
        CInv(MSG_BLOCK, tipIdx->GetBlockHash()),
        CInv(MSG_CMPCT_BLOCK, tipIdx->GetBlockHash()),
        CInv(MSG_FILTERED_BLOCK, tipIdx->GetBlockHash()),
        CInv(MSG_TX, uint256S("0xbeef00000001")),
    };
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETDATA, blockInvs));
    for (int i = 0; i < 6; ++i) {
        peerLogic->ProcessMessages(&peer, interrupt);
    }
    {
        CNodeStats st;
        peer.copyStats(st);
        BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::BLOCK], 0U);
        BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::CMPCTBLOCK], 0U);
        BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::MERKLEBLOCK], 0U);
        BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::NOTFOUND], 0U);
    }

    // 4. Deliver a newly built valid block via HEADERS then BLOCK message -> advances active tip
    const uint256 mnID = testMasternodeKeys.begin()->first;
    uint32_t minted = 0;
    {
        LOCK(cs_main);
        auto mnPtr = pcustomcsview->GetMasternode(mnID);
        BOOST_REQUIRE(mnPtr.has_value());
        minted = mnPtr->mintedBlocks + 1;
    }
    const int heightBefore = ::ChainActive().Height();
    auto nextBlock = BuildSignedNextBlock(tipIdx, mnID, minted);

    std::vector<CBlock> hdrVec(1);
    static_cast<CBlockHeader &>(hdrVec[0]) = nextBlock->GetBlockHeader();
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::HEADERS, hdrVec));
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_CHECK(!peer.fDisconnect.load());

    PushRecvMessage(peer, protoMaker.Make(NetMsgType::BLOCK, *nextBlock));
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_CHECK_EQUAL(::ChainActive().Height(), heightBefore + 1);
    BOOST_CHECK(::ChainActive().Tip()->GetBlockHash() == nextBlock->GetHash());

    // 5. FetchBlock reports error when g_connman is not initialized
    auto fetchErr = FetchBlock(pid, nextBlock->GetHash());
    BOOST_CHECK(fetchErr.has_value());

    // 6. Oversized GETBLOCKS and GETHEADERS locators (> MAX_LOCATOR_SZ) disconnect peer
    {
        CBlockLocator hugeLoc;
        hugeLoc.vHave.assign(MAX_LOCATOR_SZ + 1, genesisIdx->GetBlockHash());
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETBLOCKS, hugeLoc, uint256()));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(peer.fDisconnect.load());
    }
    peerLogic->FinalizeNode(pid, updateConnTime);

    {
        const NodeId pid2 = 42081;
        CAddress addr2(MakePeerService(0x0a000081), NODE_NONE);
        CNode peer2(pid2, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr2, 0, 0, CAddress(), 0, "",
                    ConnectionType::INBOUND);
        peer2.SetSendVersion(PROTOCOL_VERSION);
        peerLogic->InitializeNode(&peer2);
        peer2.nVersion = PROTOCOL_VERSION;
        peer2.fSuccessfullyConnected = true;

        CBlockLocator hugeLoc;
        hugeLoc.vHave.assign(MAX_LOCATOR_SZ + 1, genesisIdx->GetBlockHash());
        PushRecvMessage(peer2, protoMaker.Make(NetMsgType::GETHEADERS, hugeLoc, uint256()));
        peerLogic->ProcessMessages(&peer2, interrupt);
        BOOST_CHECK(peer2.fDisconnect.load());
        peerLogic->FinalizeNode(pid2, updateConnTime);
    }
}

BOOST_FIXTURE_TEST_CASE(process_messages_compact_block_and_blocktxn_paths, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x4b4b, 0x4b4b);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    const NodeId pid = 42090;
    CAddress addr(MakePeerService(0x0a000090), NODE_NONE);
    CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
               ConnectionType::INBOUND);
    peer.SetSendVersion(PROTOCOL_VERSION);
    peerLogic->InitializeNode(&peer);
    peer.nVersion = PROTOCOL_VERSION;
    peer.fSuccessfullyConnected = true;

    // Negotiate witness compact blocks (version 2)
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::SENDCMPCT, true, uint64_t{2}));
    peerLogic->ProcessMessages(&peer, interrupt);

    const uint256 mnID = testMasternodeKeys.begin()->first;
    auto getNextMinted = [&]() {
        LOCK(cs_main);
        auto mnPtr = pcustomcsview->GetMasternode(mnID);
        BOOST_REQUIRE(mnPtr.has_value());
        return mnPtr->mintedBlocks + 1;
    };

    // 1. CMPCTBLOCK with unknown prevblock triggers GETHEADERS (when not in IBD)
    {
        CBlock orphanBlk;
        orphanBlk.nVersion = 1;
        orphanBlk.hashPrevBlock = uint256S("0x1111222233334444");
        CMutableTransaction cb;
        cb.vin.resize(1);
        cb.vout.resize(1);
        orphanBlk.vtx.push_back(MakeTransactionRef(cb));
        CBlockHeaderAndShortTxIDs orphanCmpct(orphanBlk, true);
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::CMPCTBLOCK, orphanCmpct));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(!peer.fDisconnect.load());
    }

    // 2. Full compact-block reconstruction (coinbase-only block -> jumps to BLOCKTXN -> connects tip)
    {
        const int h0 = ::ChainActive().Height();
        const CBlockIndex *tip = nullptr;
        {
            LOCK(cs_main);
            tip = ::ChainActive().Tip();
        }
        auto blk1 = BuildSignedNextBlock(tip, mnID, getNextMinted());
        CBlockHeaderAndShortTxIDs cmpct1(*blk1, true);
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::CMPCTBLOCK, cmpct1));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), h0 + 1);
        BOOST_CHECK(::ChainActive().Tip()->GetBlockHash() == blk1->GetHash());
    }

    // 3. Partial compact-block reconstruction requiring GETBLOCKTXN -> BLOCKTXN round-trip
    {
        const int h1 = ::ChainActive().Height();
        const CBlockIndex *tip = nullptr;
        {
            LOCK(cs_main);
            tip = ::ChainActive().Tip();
        }
        const CScript destScript = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
        // Spend coinbase[0] (mature after blk1 at height 101, not in mempool) so CMPCTBLOCK cannot fill tx index 1 locally
        CMutableTransaction spendTx = BuildSignedSpendTx(*m_coinbase_txns[0], 0, coinbaseKey, 10000, destScript);
        auto blk2 = BuildSignedNextBlock(tip, mnID, getNextMinted(), {spendTx});
        CBlockHeaderAndShortTxIDs cmpct2(*blk2, true);

        PushRecvMessage(peer, protoMaker.Make(NetMsgType::CMPCTBLOCK, cmpct2));
        peerLogic->ProcessMessages(&peer, interrupt);
        // Should have requested missing tx via GETBLOCKTXN and not yet connected blk2
        BOOST_CHECK_EQUAL(::ChainActive().Height(), h1);
        {
            CNodeStats st;
            peer.copyStats(st);
            BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::GETBLOCKTXN], 0U);
        }

        // Now deliver BLOCKTXN with the missing tx -> blk2 is reconstructed and connected
        BlockTransactions resp;
        resp.blockhash = blk2->GetHash();
        resp.txn.push_back(blk2->vtx[1]);
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::BLOCKTXN, resp));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), h1 + 1);
        BOOST_CHECK(::ChainActive().Tip()->GetBlockHash() == blk2->GetHash());
    }

    // 4. Unexpected BLOCKTXN for unknown block is ignored without disconnect
    {
        BlockTransactions unexp;
        unexp.blockhash = uint256S("0x999988887777");
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::BLOCKTXN, unexp));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(!peer.fDisconnect.load());
    }

    // 5. GETBLOCKTXN: recent tip block sends BLOCKTXN; unknown block ignored; deep block queues full block in vRecvGetData
    {
        const CBlockIndex *tip = nullptr;
        const CBlockIndex *deepIdx = nullptr;
        {
            LOCK(cs_main);
            tip = ::ChainActive().Tip();
            deepIdx = ::ChainActive()[1];
        }
        BlockTransactionsRequest reqTip;
        reqTip.blockhash = tip->GetBlockHash();
        reqTip.indexes = {0};
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETBLOCKTXN, reqTip));
        peerLogic->ProcessMessages(&peer, interrupt);
        {
            CNodeStats st;
            peer.copyStats(st);
            BOOST_CHECK_GT(st.mapSendBytesPerMsgCmd[NetMsgType::BLOCKTXN], 0U);
        }

        BlockTransactionsRequest reqUnknown;
        reqUnknown.blockhash = uint256S("0xabcdef01");
        reqUnknown.indexes = {0};
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETBLOCKTXN, reqUnknown));
        peerLogic->ProcessMessages(&peer, interrupt);

        BlockTransactionsRequest reqDeep;
        reqDeep.blockhash = deepIdx->GetBlockHash();
        reqDeep.indexes = {0};
        PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETBLOCKTXN, reqDeep));
        peerLogic->ProcessMessages(&peer, interrupt);
        BOOST_CHECK(!peer.fDisconnect.load());
    }

    peerLogic->FinalizeNode(pid, updateConnTime);
}

BOOST_FIXTURE_TEST_CASE(block_stalling_and_peer_logic_callbacks, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x4c4c, 0x4c4c);
    CConnman::Options connOpts;
    connOpts.nMaxConnections = 125;
    connOpts.nMaxOutboundFullRelay = 2;
    connOpts.nMaxOutboundBlockRelay = 0;
    connOpts.nMaxFeeler = 1;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    const CBlockIndex *tipIdx = nullptr;
    CBlock tipBlock;
    {
        LOCK(cs_main);
        tipIdx = ::ChainActive().Tip();
        BOOST_REQUIRE(ReadBlockFromDisk(tipBlock, tipIdx, Params().GetConsensus()));
    }
    auto sharedTipBlock = std::make_shared<const CBlock>(tipBlock);

    // 1. PeerLogicValidation callbacks: BlockConnected, UpdatedBlockTip, NewPoWValidBlock, BlockChecked,
    //    SendMessages header/compact/inv announcements, and ResyncHeaders
    {
        const NodeId pidCmpct = 42100;
        const NodeId pidHdrs = 42101;
        const NodeId pidInv = 42102;
        CAddress a1(MakePeerService(0x0a000100), NODE_NETWORK);
        CAddress a2(MakePeerService(0x0a000101), NODE_NETWORK);
        CAddress a3(MakePeerService(0x0a000102), NODE_NETWORK);
        CNode pCmpct(pidCmpct, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, a1, 0, 0, CAddress(), 0, "",
                     ConnectionType::OUTBOUND_FULL_RELAY);
        CNode pHdrs(pidHdrs, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, a2, 0, 0, CAddress(), 0, "",
                    ConnectionType::OUTBOUND_FULL_RELAY);
        CNode pInv(pidInv, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, a3, 0, 0, CAddress(), 0, "",
                   ConnectionType::OUTBOUND_FULL_RELAY);
        for (CNode *p : {&pCmpct, &pHdrs, &pInv}) {
            p->SetSendVersion(PROTOCOL_VERSION);
            p->nVersion = PROTOCOL_VERSION;
            p->fSuccessfullyConnected = true;
            peerLogic->InitializeNode(p);
            connman->PushTestNode(p);
        }

        // Configure preferences: pCmpct wants HB compact blocks; pHdrs wants HEADERS; pInv wants INV
        PushRecvMessage(pCmpct, protoMaker.Make(NetMsgType::SENDCMPCT, true, uint64_t{2}));
        peerLogic->ProcessMessages(&pCmpct, interrupt);
        PushRecvMessage(pHdrs, protoMaker.Make(NetMsgType::SENDHEADERS));
        peerLogic->ProcessMessages(&pHdrs, interrupt);

        // Give pCmpct and pHdrs knowledge of tipIdx->pprev so announcements connect cleanly
        std::vector<CBlock> prevHdr(1);
        static_cast<CBlockHeader &>(prevHdr[0]) = tipIdx->pprev->GetBlockHeader();
        PushRecvMessage(pCmpct, protoMaker.Make(NetMsgType::HEADERS, prevHdr));
        PushRecvMessage(pHdrs, protoMaker.Make(NetMsgType::HEADERS, prevHdr));
        peerLogic->ProcessMessages(&pCmpct, interrupt);
        peerLogic->ProcessMessages(&pHdrs, interrupt);

        peerLogic->BlockConnected(sharedTipBlock, tipIdx, {});
        peerLogic->NewPoWValidBlock(tipIdx, sharedTipBlock);
        peerLogic->UpdatedBlockTip(tipIdx, tipIdx->pprev, /*fInitialDownload=*/false);

        CValidationState validState;
        peerLogic->BlockChecked(tipBlock, validState);

        for (CNode *p : {&pCmpct, &pHdrs, &pInv}) {
            LOCK(p->cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(p));
        }

        CNodeStats stCmpct, stHdrs, stInv;
        pCmpct.copyStats(stCmpct);
        pHdrs.copyStats(stHdrs);
        pInv.copyStats(stInv);
        BOOST_CHECK_GT(stCmpct.mapSendBytesPerMsgCmd[NetMsgType::CMPCTBLOCK], 0U);
        BOOST_CHECK_GT(stHdrs.mapSendBytesPerMsgCmd[NetMsgType::HEADERS], 0U);
        BOOST_CHECK_GT(stInv.mapSendBytesPerMsgCmd[NetMsgType::INV], 0U);

        // EvictExtraOutboundPeers: 3 outbound peers > nMaxOutboundFullRelay (2) -> evicts oldest announcer
        connman->SetTryNewOutboundPeer(true);
        UpdateLastBlockAnnounceTime(pidCmpct, 1000);
        UpdateLastBlockAnnounceTime(pidHdrs, 500);
        UpdateLastBlockAnnounceTime(pidInv, 100);
        {
            LOCK(g_cs_peer_state);
            peerLogic->EvictExtraOutboundPeers(GetTime() + 1000);
        }
        BOOST_CHECK(pInv.fDisconnect.load());
        BOOST_CHECK(!pCmpct.fDisconnect.load());
        BOOST_CHECK(!connman->GetTryNewOutboundPeer());

        // ResyncHeaders resets fSyncStarted so the next SendMessages queues a fresh GETHEADERS
        const size_t msgsBefore = GetSendMsgCount(pCmpct);
        ResyncHeaders(*connman);
        {
            LOCK(pCmpct.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&pCmpct));
        }
        BOOST_CHECK_GT(GetSendMsgCount(pCmpct), msgsBefore);

        connman->ClearTestNodes();
        peerLogic->FinalizeNode(pidCmpct, updateConnTime);
        peerLogic->FinalizeNode(pidHdrs, updateConnTime);
        peerLogic->FinalizeNode(pidInv, updateConnTime);
    }

    // 2. Block-download stalling in SendMessages: regular peer is disconnected; manual peer is paused
    {
        const int64_t baseTime = std::max<int64_t>(GetTime(), tipIdx->GetBlockTime() + 60);
        SetMockTime(baseTime);

        const uint256 mnID = testMasternodeKeys.begin()->first;
        uint32_t minted = 0;
        {
            LOCK(cs_main);
            auto mnPtr = pcustomcsview->GetMasternode(mnID);
            BOOST_REQUIRE(mnPtr.has_value());
            minted = mnPtr->mintedBlocks + 1;
        }
        // Build a valid header ahead of tip (do NOT submit the full block so it needs to be downloaded)
        auto futureBlk = BuildSignedNextBlock(tipIdx, mnID, minted, {}, baseTime + 10);
        std::vector<CBlock> futureHdr(1);
        static_cast<CBlockHeader &>(futureHdr[0]) = futureBlk->GetBlockHeader();

        const NodeId pidStaller = 42110;
        const NodeId pidHelper = 42111;
        const NodeId pidManual = 42112;
        CAddress aStall(MakePeerService(0x0a000110), NODE_NETWORK);
        CAddress aHelp(MakePeerService(0x0a000111), NODE_NETWORK);
        CAddress aMan(MakePeerService(0x0a000112), NODE_NETWORK);

        CNode pStaller(pidStaller, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, aStall, 0, 0,
                       CAddress(), 0, "", ConnectionType::OUTBOUND_FULL_RELAY);
        CNode pHelper(pidHelper, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, aHelp, 0, 0,
                      CAddress(), 0, "", ConnectionType::OUTBOUND_FULL_RELAY);
        CNode pManual(pidManual, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, aMan, 0, 0,
                      CAddress(), 0, "", ConnectionType::MANUAL);
        for (CNode *p : {&pStaller, &pHelper, &pManual}) {
            p->SetSendVersion(PROTOCOL_VERSION);
            p->nVersion = PROTOCOL_VERSION;
            p->nServices = ServiceFlags(NODE_NETWORK | NODE_WITNESS);
            p->fSuccessfullyConnected = true;
            peerLogic->InitializeNode(p);
        }

        // All three peers announce the future header
        PushRecvMessage(pStaller, protoMaker.Make(NetMsgType::HEADERS, futureHdr));
        PushRecvMessage(pHelper, protoMaker.Make(NetMsgType::HEADERS, futureHdr));
        PushRecvMessage(pManual, protoMaker.Make(NetMsgType::HEADERS, futureHdr));
        peerLogic->ProcessMessages(&pStaller, interrupt);
        peerLogic->ProcessMessages(&pHelper, interrupt);
        peerLogic->ProcessMessages(&pManual, interrupt);

        // pStaller requests futureBlk via SendMessages (puts futureBlk in flight from pStaller)
        {
            LOCK(pStaller.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&pStaller));
        }
        {
            CNodeStats stStaller;
            pStaller.copyStats(stStaller);
            BOOST_CHECK_GT(stStaller.mapSendBytesPerMsgCmd[NetMsgType::GETDATA], 0U);
        }
        // pHelper calls SendMessages while futureBlk is in flight from pStaller -> does not duplicate GETDATA
        {
            LOCK(pHelper.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&pHelper));
        }
        {
            CNodeStats stHelper;
            pHelper.copyStats(stHelper);
            BOOST_CHECK_EQUAL(stHelper.mapSendBytesPerMsgCmd[NetMsgType::GETDATA], 0U);
        }

        // Disconnecting/finalizing pStaller releases its in-flight block request so pManual picks it up
        peerLogic->FinalizeNode(pidStaller, updateConnTime);
        {
            LOCK(pManual.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&pManual));
        }
        {
            CNodeStats stManual;
            pManual.copyStats(stManual);
            BOOST_CHECK_GT(stManual.mapSendBytesPerMsgCmd[NetMsgType::GETDATA], 0U);
        }

        peerLogic->FinalizeNode(pidManual, updateConnTime);
        peerLogic->FinalizeNode(pidHelper, updateConnTime);
        SetMockTime(0);
    }
}

BOOST_FIXTURE_TEST_CASE(outbound_version_handshake_feeler_alert_and_anchor_relay, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x4d4d, 0x4d4d);
    CConnman::Options connOpts;
    connOpts.nMaxConnections = 125;
    connOpts.nMaxOutboundFullRelay = 8;
    connOpts.nMaxOutboundBlockRelay = 2;
    connOpts.nMaxFeeler = 1;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    bool updateConnTime = false;

    const int64_t tipTime = []() {
        LOCK(cs_main);
        return ::ChainActive().Tip()->GetBlockTime();
    }();
    SetMockTime(tipTime + 30);

    // 1. Outbound peer with obsolete VERSION (< MIN_PEER_PROTO_VERSION) disconnects before AddTimeData,
    //    plus RelayGetAnchorAuths, RelayAnchorAuths, and CheckForStaleTipAndEvictPeers.
    {
        const NodeId pidObs = 42200;
        CAddress addrObs(MakePeerService(0x0a000201), NODE_NETWORK);
        CNode pObs(pidObs, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addrObs, 0, 0, CAddress(), 0, "",
                   ConnectionType::OUTBOUND_FULL_RELAY);
        peerLogic->InitializeNode(&pObs);

        const CNetMsgMaker initMaker(INIT_PROTO_VERSION);
        CAddress addrMe(MakePeerService(0x0a000202), NODE_NONE);
        CAddress addrFrom(MakePeerService(0x0a000201), NODE_NONE);
        PushRecvMessage(pObs, initMaker.Make(NetMsgType::VERSION, int32_t{70012},
                                             static_cast<uint64_t>(NODE_NETWORK | NODE_WITNESS),
                                             GetTime(), addrMe, addrFrom, uint64_t{0x12345678},
                                             std::string{"/OldPeer:1.0/"}, int32_t{100}, true));
        (void)peerLogic->ProcessMessages(&pObs, interrupt);
        BOOST_CHECK(pObs.fDisconnect.load());
        peerLogic->FinalizeNode(pidObs, updateConnTime);

        // RelayGetAnchorAuths and RelayAnchorAuths (single and multi inv, plus skipNode)
        const NodeId pidSkip = 42201;
        const NodeId pidOther = 42202;
        CAddress addrSkip(MakePeerService(0x0a000203), NODE_NETWORK);
        CAddress addrOther(MakePeerService(0x0a000204), NODE_NETWORK);
        CNode pSkip(pidSkip, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addrSkip, 0, 0, CAddress(), 0, "",
                    ConnectionType::OUTBOUND_FULL_RELAY);
        CNode pOther(pidOther, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addrOther, 0, 0, CAddress(), 0, "",
                     ConnectionType::OUTBOUND_FULL_RELAY);
        for (CNode *p : {&pSkip, &pOther}) {
            p->SetSendVersion(PROTOCOL_VERSION);
            p->nVersion = PROTOCOL_VERSION;
            p->fSuccessfullyConnected = true;
            peerLogic->InitializeNode(p);
            connman->PushTestNode(p);
        }

        const size_t beforeSkip = GetSendMsgCount(pSkip);
        const size_t beforeOther = GetSendMsgCount(pOther);
        RelayGetAnchorAuths(uint256S("11"), uint256S("22"), *connman);
        RelayAnchorAuths({CInv(MSG_ANCHOR_AUTH, uint256S("33"))}, *connman, &pSkip);
        RelayAnchorAuths({CInv(MSG_ANCHOR_AUTH, uint256S("44")), CInv(MSG_ANCHOR_AUTH, uint256S("55"))}, *connman, nullptr);

        BOOST_CHECK_EQUAL(GetSendMsgCount(pSkip), beforeSkip + 2U);
        BOOST_CHECK_EQUAL(GetSendMsgCount(pOther), beforeOther + 3U);

        // CheckForStaleTipAndEvictPeers: advance mocktime so tip appears stale
        SetMockTime(tipTime + 60 * 60);
        peerLogic->CheckForStaleTipAndEvictPeers(Params().GetConsensus());

        connman->ClearTestNodes();
        peerLogic->FinalizeNode(pidSkip, updateConnTime);
        peerLogic->FinalizeNode(pidOther, updateConnTime);
    }

    SetMockTime(0);
}

BOOST_FIXTURE_TEST_CASE(compact_block_hb_peer_rotation_and_inflight_timeout, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x4e4e, 0x4e4e);
    CConnman::Options connOpts;
    connOpts.nMaxConnections = 125;
    connOpts.nMaxOutboundFullRelay = 8;
    connOpts.nMaxOutboundBlockRelay = 2;
    connOpts.nMaxFeeler = 1;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    const CBlockIndex *tipIdx = nullptr;
    {
        LOCK(cs_main);
        tipIdx = ::ChainActive().Tip();
    }
    const int64_t baseTime = std::max<int64_t>(GetTime(), tipIdx->GetBlockTime() + 60);
    SetMockTime(baseTime);

    // 1. Exercise MaybeSetPeerAsAnnouncingHeaderAndIDs with 1 outbound + 3 inbound peers
    //    so the 3-peer HB cap is reached and the last outbound HB peer is preserved over inbound rotation.
    {
        // Clear IBD latch so compact-block high-bandwidth promotion is enabled
        CreateAndProcessBlock({}, CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG,
                              testMasternodeKeys.begin()->first);
        {
            LOCK(cs_main);
            tipIdx = ::ChainActive().Tip();
        }
        BOOST_REQUIRE(!::ChainstateActive().IsInitialBlockDownload());

        const NodeId pids[4] = {42210, 42211, 42212, 42213};
        std::vector<std::unique_ptr<CNode>> peers;
        for (int i = 0; i < 4; ++i) {
            CAddress addr(MakePeerService(0x0a000300 + i), NODE_NETWORK);
            const auto connType = (i == 0) ? ConnectionType::OUTBOUND_FULL_RELAY : ConnectionType::INBOUND;
            auto p = std::make_unique<CNode>(pids[i], ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET,
                                             addr, 0, 0, CAddress(), 0, "", connType);
            p->SetSendVersion(PROTOCOL_VERSION);
            p->nVersion = PROTOCOL_VERSION;
            p->nServices = ServiceFlags(NODE_NETWORK | NODE_WITNESS);
            p->fSuccessfullyConnected = true;
            peerLogic->InitializeNode(p.get());
            connman->PushTestNode(p.get());

            // Advertise BIP152 version 2 support (low-bandwidth first so node promotes them to HB on block/header)
            PushRecvMessage(*p, protoMaker.Make(NetMsgType::SENDCMPCT, false, uint64_t{2}));
            peerLogic->ProcessMessages(p.get(), interrupt);
            peers.push_back(std::move(p));
        }

        // Send a valid block from each peer to trigger MaybeSetPeerAsAnnouncingHeaderAndIDs
        const uint256 mnID = testMasternodeKeys.begin()->first;
        uint32_t minted = 0;
        {
            LOCK(cs_main);
            auto mnPtr = pcustomcsview->GetMasternode(mnID);
            BOOST_REQUIRE(mnPtr.has_value());
            minted = mnPtr->mintedBlocks;
        }
        const CBlockIndex *curTip = tipIdx;
        for (int i = 0; i < 4; ++i) {
            auto blk = BuildSignedNextBlock(curTip, mnID, ++minted, {}, baseTime + 10 * (i + 1));
            PushRecvMessage(*peers[i], protoMaker.Make(NetMsgType::BLOCK, *blk));
            peerLogic->ProcessMessages(peers[i].get(), interrupt);
            LOCK(cs_main);
            curTip = ::ChainActive().Tip();
        }

        connman->ClearTestNodes();
        for (int i = 0; i < 4; ++i) {
            peerLogic->FinalizeNode(pids[i], updateConnTime);
        }
        tipIdx = curTip;
    }

    // 2. In-flight transaction download timeout in SendMessages expires and logs/clears the stalled request
    {
        const NodeId pidTimeout = 42220;
        CAddress addr(MakePeerService(0x0a000320), NODE_NETWORK);
        CNode pTimeout(pidTimeout, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0,
                       CAddress(), 0, "", ConnectionType::OUTBOUND_FULL_RELAY);
        pTimeout.SetSendVersion(PROTOCOL_VERSION);
        pTimeout.nVersion = PROTOCOL_VERSION;
        pTimeout.nServices = ServiceFlags(NODE_NETWORK | NODE_WITNESS);
        pTimeout.fSuccessfullyConnected = true;
        peerLogic->InitializeNode(&pTimeout);

        // Peer announces an unknown TX via INV; SendMessages queues GETDATA (in-flight in g_txrequest)
        const uint256 ghostTxid = uint256S("0xabcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789");
        std::vector<CInv> txInvs = {CInv(MSG_TX, ghostTxid)};
        PushRecvMessage(pTimeout, protoMaker.Make(NetMsgType::INV, txInvs));
        peerLogic->ProcessMessages(&pTimeout, interrupt);

        const size_t msgsBefore = GetSendMsgCount(pTimeout);
        {
            LOCK(pTimeout.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&pTimeout));
        }
        BOOST_CHECK_GT(GetSendMsgCount(pTimeout), msgsBefore);

        // Advance mocktime past GETDATA_TX_INTERVAL (60s) and re-run SendMessages to trigger inflight expiry
        SetMockTime(baseTime + 300);
        {
            LOCK(pTimeout.cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(&pTimeout));
        }

        peerLogic->FinalizeNode(pidTimeout, updateConnTime);
    }

    SetMockTime(0);
}

BOOST_FIXTURE_TEST_CASE(verack_and_already_have_anchor_locks, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x4f4f, 0x4f4f);
    CConnman::Options connOpts;
    connOpts.nMaxConnections = 125;
    connOpts.nMaxOutboundFullRelay = 8;
    connOpts.nMaxOutboundBlockRelay = 2;
    connOpts.nMaxFeeler = 1;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    // Seed one anchor auth and one anchor confirm under cs_main.
    CAnchorAuthMessage authMsg;
    authMsg.previousAnchor = uint256S("0x01");
    authMsg.height = 10;
    authMsg.blockHash = uint256S("0x02");
    authMsg.nextTeam.insert(CKeyID(uint160(std::vector<unsigned char>(20, 0x03))));

    CAnchorConfirmMessage confirmMsg;
    confirmMsg.btcTxHash = uint256S("0x11");
    confirmMsg.anchorHeight = 10;
    confirmMsg.prevAnchorHeight = 0;
    confirmMsg.rewardKeyID = CKeyID(uint160(std::vector<unsigned char>(20, 0x12)));

    const uint256 authHash = authMsg.GetHash();
    const uint256 confirmHash = confirmMsg.GetHash();
    const uint256 missingAuthHash = uint256S("0xaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    const uint256 missingConfirmHash = uint256S("0xbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");

    {
        LOCK(cs_main);
        BOOST_REQUIRE(panchorauths->AddAuth(authMsg));
        BOOST_REQUIRE(panchorAwaitingConfirms->Add(confirmMsg));
    }

    auto countSentInvs = [](CNode &node, const std::string &expectedCmd, uint32_t expectedType, const uint256 &expectedHash) {
        size_t matches = 0;
        LOCK(node.cs_vSend);
        for (const auto &msg : node.vSendMsg) {
            if (msg.command != expectedCmd) continue;
            CDataStream stream(msg.data, SER_NETWORK, PROTOCOL_VERSION);
            std::vector<CInv> invs;
            stream >> invs;
            for (const auto &inv : invs) {
                if (inv.type == expectedType && inv.hash == expectedHash) {
                    ++matches;
                }
            }
        }
        return matches;
    };

    const NodeId pid = 42230;
    CAddress addr(MakePeerService(0x0a000401), NODE_NETWORK);
    CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
               ConnectionType::OUTBOUND_FULL_RELAY);
    peer.SetSendVersion(PROTOCOL_VERSION);
    peer.nVersion = PROTOCOL_VERSION;
    peer.nServices = ServiceFlags(NODE_NETWORK | NODE_WITNESS);
    peerLogic->InitializeNode(&peer);

    // 1. VERACK must announce existing anchor confirmations without tripping AssertLockHeld(cs_main).
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_CHECK(peer.fSuccessfullyConnected.load());
    BOOST_CHECK_EQUAL(countSentInvs(peer, NetMsgType::INV, MSG_ANCHOR_CONFIRM, confirmHash), 1U);

    // 2. INV handling calls AlreadyHave() for both MSG_ANCHOR_AUTH and MSG_ANCHOR_CONFIRM.
    //    Known hashes must not emit GETDATA; unknown hashes must emit GETDATA.
    const std::vector<CInv> invs = {
        CInv(MSG_ANCHOR_AUTH, authHash),
        CInv(MSG_ANCHOR_AUTH, missingAuthHash),
        CInv(MSG_ANCHOR_CONFIRM, confirmHash),
        CInv(MSG_ANCHOR_CONFIRM, missingConfirmHash),
    };
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::INV, invs));
    peerLogic->ProcessMessages(&peer, interrupt);

    BOOST_CHECK_EQUAL(countSentInvs(peer, NetMsgType::GETDATA, MSG_ANCHOR_AUTH, authHash), 0U);
    BOOST_CHECK_EQUAL(countSentInvs(peer, NetMsgType::GETDATA, MSG_ANCHOR_AUTH, missingAuthHash), 1U);
    BOOST_CHECK_EQUAL(countSentInvs(peer, NetMsgType::GETDATA, MSG_ANCHOR_CONFIRM, confirmHash), 0U);
    BOOST_CHECK_EQUAL(countSentInvs(peer, NetMsgType::GETDATA, MSG_ANCHOR_CONFIRM, missingConfirmHash), 1U);

    peerLogic->FinalizeNode(pid, updateConnTime);
    {
        LOCK(cs_main);
        panchorAwaitingConfirms->Clear();
    }
}

BOOST_FIXTURE_TEST_CASE(anchor_p2p_dos_hardening, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x4f50, 0x4f50);
    CConnman::Options connOpts;
    connOpts.nMaxConnections = 125;
    connOpts.nMaxOutboundFullRelay = 8;
    connOpts.nMaxOutboundBlockRelay = 2;
    connOpts.nMaxFeeler = 1;
    connOpts.nSendBufferMaxSize = 1 << 22;
    connOpts.nReceiveFloodSize = 1 << 22;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    const int64_t baseTime = ::ChainActive().Tip()->GetBlockTime() + 10;
    SetMockTime(baseTime);
    BOOST_REQUIRE(!::ChainstateActive().IsInitialBlockDownload());

    const NodeId pid = 42240;
    CAddress addr(MakePeerService(0x0a000402), NODE_NETWORK);
    CNode peer(pid, ServiceFlags(NODE_NETWORK | NODE_WITNESS), 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "",
               ConnectionType::OUTBOUND_FULL_RELAY);
    peer.SetSendVersion(PROTOCOL_VERSION);
    peer.nVersion = PROTOCOL_VERSION;
    peer.nServices = ServiceFlags(NODE_NETWORK | NODE_WITNESS);
    peerLogic->InitializeNode(&peer);
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::VERACK));
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_REQUIRE(peer.fSuccessfullyConnected.load());

    auto countGetDataMsgs = [](CNode &node) {
        size_t msgs = 0;
        size_t items = 0;
        LOCK(node.cs_vSend);
        for (const auto &msg : node.vSendMsg) {
            if (msg.command != NetMsgType::GETDATA) continue;
            ++msgs;
            CDataStream stream(msg.data, SER_NETWORK, PROTOCOL_VERSION);
            std::vector<CInv> invs;
            stream >> invs;
            items += invs.size();
        }
        return std::make_pair(msgs, items);
    };

    auto countSentCmd = [](CNode &node, const std::string &cmd) {
        size_t count = 0;
        LOCK(node.cs_vSend);
        for (const auto &msg : node.vSendMsg) {
            if (msg.command == cmd) ++count;
        }
        return count;
    };

    // 1. INV batching, deduplication, and MAX_PEER_ANCHOR_IN_FLIGHT (200) cap.
    std::vector<CInv> invBatch;
    invBatch.reserve(500);
    for (uint32_t i = 0; i < 250; ++i) {
        uint256 h = GetRandHash();
        invBatch.emplace_back(MSG_ANCHOR_AUTH, h);
        invBatch.emplace_back(MSG_ANCHOR_AUTH, h); // duplicate
    }
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::INV, invBatch));
    peerLogic->ProcessMessages(&peer, interrupt);

    const auto [gdMsgs, gdItems] = countGetDataMsgs(peer);
    BOOST_CHECK_EQUAL(gdMsgs, 1U);
    BOOST_CHECK_EQUAL(gdItems, 200U);

    // Additional INV while in-flight cap is full must emit no extra GETDATA.
    std::vector<CInv> extraInv = {CInv(MSG_ANCHOR_AUTH, GetRandHash())};
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::INV, extraInv));
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_CHECK_EQUAL(countGetDataMsgs(peer).second, 200U);

    // Advancing mocktime past ANCHOR_IN_FLIGHT_TIMEOUT (60s) frees slots.
    SetMockTime(baseTime + 61);
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::INV, extraInv));
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_CHECK_EQUAL(countGetDataMsgs(peer).second, 201U);

    // 2. ProcessGetData per-turn cap (100) and fPauseSend leave remaining items queued.
    std::vector<CInv> anchorGetData;
    anchorGetData.reserve(150);
    const CBlockIndex *tip = ::ChainActive().Tip();
    for (uint32_t i = 0; i < 150; ++i) {
        CAnchorAuthMessage msg;
        msg.previousAnchor = ArithToUint256(i + 1);
        msg.height = tip->nHeight;
        msg.blockHash = tip->GetBlockHash();
        msg.nextTeam.insert(CKeyID(uint160(std::vector<unsigned char>(20, static_cast<unsigned char>(i & 0xff)))));
        {
            LOCK(cs_main);
            panchorauths->AddAuth(msg);
        }
        anchorGetData.emplace_back(MSG_ANCHOR_AUTH, msg.GetHash());
    }
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETDATA, anchorGetData));
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_CHECK_EQUAL(countSentCmd(peer, NetMsgType::ANCHORAUTH), 100U);
    BOOST_CHECK_EQUAL(peer.vRecvGetData.size(), 50U);

    // Setting fPauseSend must prevent further anchor sends without dropping queued items.
    peer.fPauseSend = true;
    peerLogic->ProcessMessages(&peer, interrupt);
    BOOST_CHECK_EQUAL(countSentCmd(peer, NetMsgType::ANCHORAUTH), 100U);
    BOOST_CHECK_EQUAL(peer.vRecvGetData.size(), 50U);
    peer.fPauseSend = false;

    // 3. Invalid ANCHORAUTH and ANCHORCONFIRM accrue misbehavior score without lock inversion.
    CNodeStateStats statsBefore;
    BOOST_REQUIRE(GetNodeStateStats(pid, statsBefore));
    CAnchorAuthMessage badAuth;
    badAuth.height = tip->nHeight + 50;
    badAuth.blockHash = GetRandHash();
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::ANCHORAUTH, badAuth));
    peerLogic->ProcessMessages(&peer, interrupt);

    CAnchorConfirmMessage badConfirm;
    badConfirm.btcTxHash = GetRandHash();
    badConfirm.anchorHeight = tip->nHeight;
    badConfirm.dfiBlockHash = tip->GetBlockHash();
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::ANCHORCONFIRM, badConfirm));
    peerLogic->ProcessMessages(&peer, interrupt);

    CNodeStateStats statsAfter;
    BOOST_REQUIRE(GetNodeStateStats(pid, statsAfter));
    BOOST_CHECK_EQUAL(statsAfter.nMisbehavior - statsBefore.nMisbehavior, 20);

    // 4. GETANCHORAUTHS caps vInv at MAX_ANCHOR_AUTHS_PER_RESPONSE (1000).
    for (uint32_t i = 0; i < 1050; ++i) {
        CAnchorAuthMessage msg;
        msg.previousAnchor = ArithToUint256(10000 + i);
        msg.height = tip->nHeight;
        msg.blockHash = tip->GetBlockHash();
        LOCK(cs_main);
        panchorauths->AddAuth(msg);
    }
    {
        LOCK(peer.cs_vSend);
        peer.vSendMsg.clear();
    }
    PushRecvMessage(peer, protoMaker.Make(NetMsgType::GETANCHORAUTHS, tip->GetBlockHash(), tip->GetBlockHash()));
    peerLogic->ProcessMessages(&peer, interrupt);
    size_t returnedAuthInvs = 0;
    {
        LOCK(peer.cs_vSend);
        for (const auto &msg : peer.vSendMsg) {
            if (msg.command != NetMsgType::INV) continue;
            CDataStream stream(msg.data, SER_NETWORK, PROTOCOL_VERSION);
            std::vector<CInv> invs;
            stream >> invs;
            returnedAuthInvs += invs.size();
        }
    }
    BOOST_CHECK_EQUAL(returnedAuthInvs, 1000U);

    peerLogic->FinalizeNode(pid, updateConnTime);
    {
        LOCK(cs_main);
        panchorauths->PruneOlderThan(static_cast<THeight>(tip->nHeight + 1));
        panchorAwaitingConfirms->Clear();
    }
    SetMockTime(0);
}

BOOST_FIXTURE_TEST_CASE(version_gate_header_sync_and_peer_availability, TestChain100Setup) {
    auto connman = std::make_unique<CConnmanTest>(0x7430, 0x7430);
    CConnman::Options connOpts;
    connOpts.nSendBufferMaxSize = 1 << 20;
    connOpts.nReceiveFloodSize = 1 << 20;
    connman->Init(connOpts);
    auto peerLogic = std::make_unique<PeerLogicValidation>(connman.get(), nullptr, scheduler);
    std::atomic<bool> interrupt{false};
    const CNetMsgMaker protoMaker(PROTOCOL_VERSION);
    bool updateConnTime = false;

    const CBlockIndex *tip = nullptr;
    {
        LOCK(cs_main);
        tip = ::ChainActive().Tip();
    }
    BOOST_REQUIRE(tip != nullptr);

    const int gateHeight = tip->nHeight + 2;
    auto &mutableConsensus = const_cast<Consensus::Params &>(Params().GetConsensus());
    const int origGateHeight = mutableConsensus.nMNVersionGateHeight;
    struct ScopeGuard {
        Consensus::Params &consensus;
        int origHeight;
        ~ScopeGuard() {
            consensus.nMNVersionGateHeight = origHeight;
            SetMockTime(0);
        }
    } guard{mutableConsensus, origGateHeight};
    mutableConsensus.nMNVersionGateHeight = gateHeight;

    const uint256 mnID = testMasternodeKeys.begin()->first;
    const CKey &minterKey = testMasternodeKeys.at(mnID).operatorKey;
    uint32_t minted = 0;
    {
        LOCK(cs_main);
        auto mnPtr = pcustomcsview->GetMasternode(mnID);
        BOOST_REQUIRE(mnPtr.has_value());
        minted = mnPtr->mintedBlocks;
    }

    const int64_t baseTime = std::max<int64_t>(GetTime(), tip->GetBlockTime() + 60);
    SetMockTime(baseTime);

    // Build pre-gate block at gateHeight - 1 (tip + 1), without submitting the full block to ChainActive().
    auto blkPreGate = BuildSignedNextBlock(tip, mnID, minted + 1, {}, baseTime);
    const uint256 preGateHash = blkPreGate->GetHash();
    CBlockIndex preGateIdx(blkPreGate->GetBlockHeader());
    preGateIdx.phashBlock = &preGateHash;
    preGateIdx.pprev = const_cast<CBlockIndex *>(tip);
    preGateIdx.nHeight = tip->nHeight + 1;
    preGateIdx.nStatus = BLOCK_VALID_TREE;

    // Build upgraded (bit-24) and legacy (missing bit-24) headers at gateHeight (tip + 2).
    auto blkPostGateUpgraded = BuildSignedNextBlock(&preGateIdx, mnID, minted + 2, {}, baseTime + 30);
    BOOST_REQUIRE((blkPostGateUpgraded->nVersion & Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW) != 0);

    auto blkPostGateLegacy = BuildSignedNextBlock(&preGateIdx, mnID, minted + 2, {}, baseTime + 30, 1);
    blkPostGateLegacy->nVersion &= ~Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW;
    BOOST_REQUIRE(minterKey.SignCompact(blkPostGateLegacy->GetHashToSign(), blkPostGateLegacy->sig));

    auto makeHeaderVec = [](std::initializer_list<CBlockHeader> headers) {
        std::vector<CBlock> out(headers.size());
        size_t i = 0;
        for (const auto &hdr : headers) {
            static_cast<CBlockHeader &>(out[i++]) = hdr;
        }
        return out;
    };

    auto countSentCmd = [](CNode &node, const char *cmd) -> size_t {
        LOCK(node.cs_vSend);
        size_t n = 0;
        for (const auto &msg : node.vSendMsg) {
            if (msg.command == cmd) ++n;
        }
        return n;
    };

    auto makeOutboundPeer = [&](NodeId id, uint32_t ip) {
        CAddress addr(MakePeerService(ip), NODE_NETWORK);
        auto node = std::make_unique<CNode>(id,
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
        node->SetSendVersion(PROTOCOL_VERSION);
        node->nVersion = PROTOCOL_VERSION;
        node->nServices = ServiceFlags(NODE_NETWORK | NODE_WITNESS);
        node->fSuccessfullyConnected = true;
        peerLogic->InitializeNode(node.get());
        return node;
    };

    // 1. Mixed batch [gateHeight - 1, legacy gateHeight]:
    //    - accepts pre-gate prefix, rejects legacy post-gate header without punishing peer;
    //    - populates pindexBestKnownBlock = gateHeight - 1;
    //    - disarms nHeadersSyncTimeout and enables block download.
    auto peer1 = makeOutboundPeer(42301, 0x0a000301);
    {
        LOCK(peer1->cs_sendProcessing);
        BOOST_CHECK(peerLogic->SendMessages(peer1.get()));
    }
    BOOST_CHECK_GE(countSentCmd(*peer1, NetMsgType::GETHEADERS), 1U);

    // Move clock >24h past blkPreGate so pindexBestHeader is stale (old-header IBD path).
    const int64_t staleNow = baseTime + 48 * 3600;
    SetMockTime(staleNow);

    PushRecvMessage(*peer1,
                    protoMaker.Make(NetMsgType::HEADERS,
                                    makeHeaderVec({blkPreGate->GetBlockHeader(), blkPostGateLegacy->GetBlockHeader()})));
    peerLogic->ProcessMessages(peer1.get(), interrupt);

    {
        LOCK(cs_main);
        BOOST_REQUIRE(pindexBestHeader != nullptr);
        BOOST_CHECK_EQUAL(pindexBestHeader->nHeight, gateHeight - 1);
    }
    CNodeStateStats stats1;
    BOOST_REQUIRE(GetNodeStateStats(peer1->GetId(), stats1));
    BOOST_CHECK(!peer1->fDisconnect.load());
    BOOST_CHECK_EQUAL(stats1.nMisbehavior, 0);
    BOOST_CHECK_EQUAL(stats1.nSyncHeight, gateHeight - 1);

    // 2. Parallel initial GETHEADERS & direct gate-height batch [legacy gateHeight] (pindexLast == nullptr):
    //    With pindexBestHeader at gateHeight - 1 (>24h old) and peer1 already syncing,
    //    peer2 must still receive initial GETHEADERS and record availability via headers[0].hashPrevBlock.
    auto peer2 = makeOutboundPeer(42302, 0x0a000302);
    {
        LOCK(peer2->cs_sendProcessing);
        BOOST_CHECK(peerLogic->SendMessages(peer2.get()));
    }
    BOOST_CHECK_GE(countSentCmd(*peer2, NetMsgType::GETHEADERS), 1U);

    PushRecvMessage(*peer2, protoMaker.Make(NetMsgType::HEADERS, makeHeaderVec({blkPostGateLegacy->GetBlockHeader()})));
    peerLogic->ProcessMessages(peer2.get(), interrupt);

    CNodeStateStats stats2;
    BOOST_REQUIRE(GetNodeStateStats(peer2->GetId(), stats2));
    BOOST_CHECK(!peer2->fDisconnect.load());
    BOOST_CHECK_EQUAL(stats2.nMisbehavior, 0);
    BOOST_CHECK_EQUAL(stats2.nSyncHeight, gateHeight - 1);

    // Advance past CHAIN_SYNC_TIMEOUT + HEADERS_RESPONSE_TIME: neither peer1 nor peer2 is
    // disconnected by ConsiderEviction or headers sync timeout, and historical block
    // gateHeight - 1 is requested via GETDATA.
    for (const int64_t t : {staleNow + 3600, staleNow + 3600 + 121}) {
        SetMockTime(t);
        {
            LOCK(peer1->cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(peer1.get()));
        }
        {
            LOCK(peer2->cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(peer2.get()));
        }
    }
    BOOST_CHECK(!peer1->fDisconnect.load());
    BOOST_CHECK(!peer2->fDisconnect.load());
    BOOST_CHECK_GE(countSentCmd(*peer1, NetMsgType::GETDATA) + countSentCmd(*peer2, NetMsgType::GETDATA), 1U);

    peerLogic->FinalizeNode(peer1->GetId(), updateConnTime);
    peerLogic->FinalizeNode(peer2->GetId(), updateConnTime);

    // 3. Genuinely unresponsive peer at gateHeight - 1 (never replies to GETHEADERS) still
    //    disconnects after CHAIN_SYNC_TIMEOUT + HEADERS_RESPONSE_TIME via ConsiderEviction.
    SetMockTime(staleNow);
    auto peerStall = makeOutboundPeer(42303, 0x0a000303);
    auto peerBackup = makeOutboundPeer(42304, 0x0a000304);
    {
        LOCK(peerStall->cs_sendProcessing);
        BOOST_CHECK(peerLogic->SendMessages(peerStall.get()));
    }
    BOOST_CHECK_GE(countSentCmd(*peerStall, NetMsgType::GETHEADERS), 1U);
    for (const int64_t t : {staleNow + 3600, staleNow + 3600 + 121}) {
        SetMockTime(t);
        {
            LOCK(peerStall->cs_sendProcessing);
            BOOST_CHECK(peerLogic->SendMessages(peerStall.get()));
        }
    }
    BOOST_CHECK(peerStall->fDisconnect.load());
    peerLogic->FinalizeNode(peerStall->GetId(), updateConnTime);
    peerLogic->FinalizeNode(peerBackup->GetId(), updateConnTime);

    // 4. Upgraded peer announcing valid bit-24 header advances pindexBestHeader past the gate,
    //    resuming standard single-peer header sync for subsequent stale post-gate headers.
    SetMockTime(staleNow);
    auto peerUpgraded = makeOutboundPeer(42305, 0x0a000305);
    {
        LOCK(peerUpgraded->cs_sendProcessing);
        BOOST_CHECK(peerLogic->SendMessages(peerUpgraded.get()));
    }
    PushRecvMessage(*peerUpgraded,
                    protoMaker.Make(NetMsgType::HEADERS, makeHeaderVec({blkPostGateUpgraded->GetBlockHeader()})));
    peerLogic->ProcessMessages(peerUpgraded.get(), interrupt);
    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(pindexBestHeader->nHeight, gateHeight);
    }
    CNodeStateStats statsUpgraded;
    BOOST_REQUIRE(GetNodeStateStats(peerUpgraded->GetId(), statsUpgraded));
    BOOST_CHECK_EQUAL(statsUpgraded.nSyncHeight, gateHeight);

    // Now pindexBestHeader is past gateHeight (still >24h old): a second peer must NOT get parallel GETHEADERS.
    auto peerPostGate = makeOutboundPeer(42306, 0x0a000306);
    {
        LOCK(peerPostGate->cs_sendProcessing);
        BOOST_CHECK(peerLogic->SendMessages(peerPostGate.get()));
    }
    BOOST_CHECK_EQUAL(countSentCmd(*peerPostGate, NetMsgType::GETHEADERS), 0U);

    peerLogic->FinalizeNode(peerUpgraded->GetId(), updateConnTime);
    peerLogic->FinalizeNode(peerPostGate->GetId(), updateConnTime);
}

BOOST_AUTO_TEST_SUITE_END()
