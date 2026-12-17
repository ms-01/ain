// Copyright (c) 2012-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <addrdb.h>
#include <addrman.h>
#include <banman.h>
#include <clientversion.h>
#include <test/setup_common.h>
#include <string>
#include <boost/test/unit_test.hpp>
#include <serialize.h>
#include <streams.h>
#include <net.h>
#include <netbase.h>
#include <netmessagemaker.h>
#include <chainparams.h>
#include <util/system.h>
#include <util/time.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <vector>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

class CAddrManSerializationMock : public CAddrMan
{
public:
    virtual void Serialize(CDataStream& s) const = 0;

    //! Ensure that bucket placement is always the same for testing purposes.
    void MakeDeterministic()
    {
        nKey.SetNull();
        insecure_rand = FastRandomContext(true);
    }
};

class CAddrManUncorrupted : public CAddrManSerializationMock
{
public:
    void Serialize(CDataStream& s) const override
    {
        CAddrMan::Serialize(s);
    }
};

class CAddrManCorrupted : public CAddrManSerializationMock
{
public:
    void Serialize(CDataStream& s) const override
    {
        // Produces corrupt output that claims addrman has 20 addrs when it only has one addr.
        unsigned char nVersion = 1;
        s << nVersion;
        s << ((unsigned char)32);
        s << nKey;
        s << 10; // nNew
        s << 10; // nTried

        int nUBuckets = ADDRMAN_NEW_BUCKET_COUNT ^ (1 << 30);
        s << nUBuckets;

        CService serv;
        BOOST_CHECK(Lookup("252.1.1.1", serv, 7777, false));
        CAddress addr = CAddress(serv, NODE_NONE);
        CNetAddr resolved;
        BOOST_CHECK(LookupHost("252.2.2.2", resolved, false));
        CAddrInfo info = CAddrInfo(addr, resolved);
        s << info;
    }
};

static CDataStream AddrmanToStream(CAddrManSerializationMock& _addrman)
{
    CDataStream ssPeersIn(SER_DISK, CLIENT_VERSION);
    ssPeersIn << Params().MessageStart();
    ssPeersIn << _addrman;
    std::string str = ssPeersIn.str();
    std::vector<unsigned char> vchData(str.begin(), str.end());
    return CDataStream(vchData, SER_DISK, CLIENT_VERSION);
}

struct CConnmanTest : public CConnman {
    using CConnman::CConnman;

    void PushTestNode(CNode* node)
    {
        LOCK(cs_vNodes);
        vNodes.push_back(node);
    }

    void ClearTestNodes()
    {
        LOCK(cs_vNodes);
        vNodes.clear();
    }

    bool EvictOne() { return AttemptToEvictConnection(); }
    void RunInactivityCheck(CNode* pnode) { InactivityCheck(pnode); }
    CNode* TestFindNode(const CNetAddr& ip) { return FindNode(ip); }
    CNode* TestFindNode(const CSubNet& subNet) { return FindNode(subNet); }
    CNode* TestFindNode(const std::string& addrName) { return FindNode(addrName); }
    CNode* TestFindNode(const CService& addr) { return FindNode(addr); }
    void TestAddWhitelistFlags(NetPermissionFlags& flags, const CNetAddr& addr) const
    {
        AddWhitelistPermissionFlags(flags, addr);
    }
    void TestRecordBytesRecv(uint64_t bytes) { RecordBytesRecv(bytes); }
    void TestRecordBytesSent(uint64_t bytes) { RecordBytesSent(bytes); }
    uint64_t TestCalculateKeyedNetGroup(const CAddress& ad) const { return CalculateKeyedNetGroup(ad); }
    void TestDisconnectNodes() { DisconnectNodes(); }
    void TestAddOneShot(const std::string& strDest) { AddOneShot(strDest); }
    bool TestBindListenPort(const CService& addr, std::string& err, NetPermissionFlags perms, std::optional<uint16_t>& port)
    {
        return BindListenPort(addr, err, perms, port);
    }
    bool TestInitBinds(const std::vector<CService>& binds, const std::vector<NetWhitebindPermissions>& whiteBinds)
    {
        return InitBinds(binds, whiteBinds);
    }
    void TestSocketHandler() { SocketHandler(); }
    void TestDumpAddresses() { DumpAddresses(); }
    void TestInterrupt() { interruptNet(); }
    size_t ListenSocketCount() const { return vhListenSocket.size(); }
    std::unique_ptr<Transport> TestCreateNodeTransport(NodeId id, bool inbound, bool use_v2) const
    {
        return CreateNodeTransport(id, inbound, use_v2);
    }
    void TestSetBanMan(BanMan* banman) { m_banman = banman; }
    NodeId TestGetNewNodeId() { return GetNewNodeId(); }
    size_t TestDisconnectedCount() const { return vNodesDisconnected.size(); }
    size_t TestOneShotCount()
    {
        LOCK(cs_vOneShots);
        return vOneShots.size();
    }
};

BOOST_FIXTURE_TEST_SUITE(net_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(cnode_listen_port)
{
    // test default
    unsigned short port = GetListenPort();
    BOOST_CHECK(port == Params().GetDefaultPort());
    // test set port
    unsigned short altPort = 12345;
    BOOST_CHECK(gArgs.SoftSetArg("-port", std::to_string(altPort)));
    port = GetListenPort();
    BOOST_CHECK(port == altPort);
}

BOOST_AUTO_TEST_CASE(caddrdb_read)
{
    CAddrManUncorrupted addrmanUncorrupted;
    addrmanUncorrupted.MakeDeterministic();

    CService addr1, addr2, addr3;
    BOOST_CHECK(Lookup("250.7.1.1", addr1, 8555, false));
    // TODO (pvl): CAUTION: Identify source of failure when port is set to 9999
    // as the addrman1.size() below ends up only as 2 instead of 3 - started after
    // port change PR
    BOOST_CHECK(Lookup("250.7.2.2", addr2, 9998, false));
    BOOST_CHECK(Lookup("250.7.3.3", addr3, 9999, false));

    // Add three addresses to new table.
    CService source;
    BOOST_CHECK(Lookup("252.5.1.1", source, 8555, false));
    BOOST_CHECK(addrmanUncorrupted.Add(CAddress(addr1, NODE_NONE), source));
    BOOST_CHECK(addrmanUncorrupted.Add(CAddress(addr2, NODE_NONE), source));
    BOOST_CHECK(addrmanUncorrupted.Add(CAddress(addr3, NODE_NONE), source));

    // Test that the de-serialization does not throw an exception.
    CDataStream ssPeers1 = AddrmanToStream(addrmanUncorrupted);
    bool exceptionThrown = false;
    CAddrMan addrman1;

    BOOST_CHECK(addrman1.size() == 0);
    try {
        unsigned char pchMsgTmp[4];
        ssPeers1 >> pchMsgTmp;
        ssPeers1 >> addrman1;
    } catch (const std::exception&) {
        exceptionThrown = true;
    }

    BOOST_CHECK(addrman1.size() == 3);
    BOOST_CHECK(exceptionThrown == false);

    // Test that CAddrDB::Read creates an addrman with the correct number of addrs.
    CDataStream ssPeers2 = AddrmanToStream(addrmanUncorrupted);

    CAddrMan addrman2;
    CAddrDB adb;
    BOOST_CHECK(addrman2.size() == 0);
    BOOST_CHECK(adb.Read(addrman2, ssPeers2));
    BOOST_CHECK(addrman2.size() == 3);
}


BOOST_AUTO_TEST_CASE(caddrdb_read_corrupted)
{
    CAddrManCorrupted addrmanCorrupted;
    addrmanCorrupted.MakeDeterministic();

    // Test that the de-serialization of corrupted addrman throws an exception.
    CDataStream ssPeers1 = AddrmanToStream(addrmanCorrupted);
    bool exceptionThrown = false;
    CAddrMan addrman1;
    BOOST_CHECK(addrman1.size() == 0);
    try {
        unsigned char pchMsgTmp[4];
        ssPeers1 >> pchMsgTmp;
        ssPeers1 >> addrman1;
    } catch (const std::exception&) {
        exceptionThrown = true;
    }
    // Even through de-serialization failed addrman is not left in a clean state.
    BOOST_CHECK(addrman1.size() == 1);
    BOOST_CHECK(exceptionThrown);

    // Test that CAddrDB::Read leaves addrman in a clean state if de-serialization fails.
    CDataStream ssPeers2 = AddrmanToStream(addrmanCorrupted);

    CAddrMan addrman2;
    CAddrDB adb;
    BOOST_CHECK(addrman2.size() == 0);
    BOOST_CHECK(!adb.Read(addrman2, ssPeers2));
    BOOST_CHECK(addrman2.size() == 0);
}

BOOST_AUTO_TEST_CASE(caddrdb_read_privacy_addresses)
{
    CAddrManUncorrupted addrmanUncorrupted;
    addrmanUncorrupted.MakeDeterministic();

    CService source;
    BOOST_CHECK(Lookup("252.5.1.1", source, 8555, false));

    // A Tor v3 onion address has no legacy (pre-BIP155) representation. It is
    // stored in the BIP155-capable format of the address database.
    CService onion;
    BOOST_CHECK(Lookup("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion", onion, 8555, false));
    CAddress onion_addr(onion, NODE_NONE);
    onion_addr.nTime = GetAdjustedTime();
    BOOST_CHECK(addrmanUncorrupted.Add(onion_addr, source));
    BOOST_CHECK_EQUAL(addrmanUncorrupted.GetFileFormat(), ADDRMAN_FILE_FORMAT_ADDRV2);

    CDataStream ssPeers = AddrmanToStream(addrmanUncorrupted);
    CAddrMan addrman;
    CAddrDB adb;
    BOOST_CHECK(adb.Read(addrman, ssPeers));
    BOOST_CHECK_EQUAL(addrman.size(), 1U);

    const std::vector<CAddress> vAddr = addrman.GetAddr(std::nullopt, 1000, 100);
    BOOST_CHECK_EQUAL(vAddr.size(), 1U);
    BOOST_CHECK(vAddr[0].IsTorV3());
    BOOST_CHECK_EQUAL(vAddr[0].ToStringIP(), "aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion");
}

BOOST_AUTO_TEST_CASE(cnode_simple_test)
{
    SOCKET hSocket = INVALID_SOCKET;
    NodeId id = 0;
    int height = 0;

    in_addr ipv4Addr;
    ipv4Addr.s_addr = 0xa0b0c001;

    CAddress addr = CAddress(CService(ipv4Addr, 7777), NODE_NETWORK);
    std::string pszDest;
    bool fInboundIn = false;

    // Test that fFeeler is false by default.
    std::unique_ptr<CNode> pnode1 = std::make_unique<CNode>(id++, NODE_NETWORK, height, hSocket, addr, 0, 0, CAddress(), 0, pszDest, fInboundIn ? ConnectionType::INBOUND : ConnectionType::OUTBOUND_FULL_RELAY);
    BOOST_CHECK(pnode1->fInbound == false);
    BOOST_CHECK(pnode1->fFeeler == false);

    fInboundIn = true;
    std::unique_ptr<CNode> pnode2 = std::make_unique<CNode>(id++, NODE_NETWORK, height, hSocket, addr, 1, 1, CAddress(), 0, pszDest, fInboundIn ? ConnectionType::INBOUND : ConnectionType::OUTBOUND_FULL_RELAY);
    BOOST_CHECK(pnode2->fInbound == true);
    BOOST_CHECK(pnode2->fFeeler == false);
}

BOOST_AUTO_TEST_CASE(cnode_addr_compatibility)
{
    SOCKET hSocket = INVALID_SOCKET;
    int height = 0;

    in_addr ipv4Addr;
    ipv4Addr.s_addr = 0xa0b0c001;

    CAddress addr = CAddress(CService(ipv4Addr, 7777), NODE_NETWORK);
    std::string pszDest;
    bool fInboundIn = false;

    std::unique_ptr<CNode> pnode = std::make_unique<CNode>(0, NODE_NETWORK, height, hSocket, addr, 0, 0, CAddress(), 0, pszDest, fInboundIn ? ConnectionType::INBOUND : ConnectionType::OUTBOUND_FULL_RELAY);

    CService v1_service;
    BOOST_CHECK(Lookup("250.1.1.1", v1_service, 8555, false));
    CAddress v1_addr(v1_service, NODE_NETWORK);

    CService onion_service;
    BOOST_CHECK(Lookup("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion", onion_service, 8555, false));
    CAddress onion_addr(onion_service, NODE_NETWORK);
    BOOST_CHECK(onion_addr.IsTorV3());
    BOOST_CHECK(!onion_addr.IsAddrV1Compatible());

    // A legacy peer can receive the addresses that have a legacy
    // (pre-BIP155) representation.
    BOOST_CHECK(pnode->IsAddrCompatible(v1_addr));
    BOOST_CHECK(!pnode->IsAddrCompatible(onion_addr));

    // A peer that announced the support for the BIP155 address relay can
    // receive all the addresses.
    pnode->m_wants_addrv2 = true;
    BOOST_CHECK(pnode->IsAddrCompatible(v1_addr));
    BOOST_CHECK(pnode->IsAddrCompatible(onion_addr));
}

// prior to PR #14728, this test triggers an undefined behavior
BOOST_AUTO_TEST_CASE(ipv4_peer_with_ipv6_addrMe_test)
{
    // set up local addresses; all that's necessary to reproduce the bug is
    // that a normal IPv4 address is among the entries, but if this address is
    // !IsRoutable the undefined behavior is easier to trigger deterministically
    {
        LOCK(cs_mapLocalHost);
        in_addr ipv4AddrLocal;
        ipv4AddrLocal.s_addr = 0x0100007f;
        CNetAddr addr = CNetAddr(ipv4AddrLocal);
        LocalServiceInfo lsi;
        lsi.nScore = 23;
        lsi.nPort = 42;
        mapLocalHost[addr] = lsi;
    }

    // create a peer with an IPv4 address
    in_addr ipv4AddrPeer;
    ipv4AddrPeer.s_addr = 0xa0b0c001;
    CAddress addr = CAddress(CService(ipv4AddrPeer, 7777), NODE_NETWORK);
    std::unique_ptr<CNode> pnode = std::make_unique<CNode>(0, NODE_NETWORK, 0, INVALID_SOCKET, addr, 0, 0, CAddress{}, 0, std::string{}, ConnectionType::OUTBOUND_FULL_RELAY);
    pnode->fSuccessfullyConnected.store(true);

    // the peer claims to be reaching us via IPv6
    in6_addr ipv6AddrLocal;
    memset(ipv6AddrLocal.s6_addr, 0, 16);
    ipv6AddrLocal.s6_addr[0] = 0xcc;
    CAddress addrLocal = CAddress(CService(ipv6AddrLocal, 7777), NODE_NETWORK);
    pnode->SetAddrLocal(addrLocal);

    // before patch, this causes undefined behavior detectable with clang's -fsanitize=memory
    AdvertiseLocal(&*pnode);

    // suppress no-checks-run warning; if this test fails, it's by triggering a sanitizer
    BOOST_CHECK(1);
}


BOOST_AUTO_TEST_CASE(LimitedAndReachable_Network)
{
    BOOST_CHECK_EQUAL(IsReachable(NET_IPV4), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_IPV6), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_ONION), true);

    SetReachable(NET_IPV4, false);
    SetReachable(NET_IPV6, false);
    SetReachable(NET_ONION, false);

    BOOST_CHECK_EQUAL(IsReachable(NET_IPV4), false);
    BOOST_CHECK_EQUAL(IsReachable(NET_IPV6), false);
    BOOST_CHECK_EQUAL(IsReachable(NET_ONION), false);

    SetReachable(NET_IPV4, true);
    SetReachable(NET_IPV6, true);
    SetReachable(NET_ONION, true);

    BOOST_CHECK_EQUAL(IsReachable(NET_IPV4), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_IPV6), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_ONION), true);
}

BOOST_AUTO_TEST_CASE(LimitedAndReachable_NetworkCaseUnroutableAndInternal)
{
    BOOST_CHECK_EQUAL(IsReachable(NET_UNROUTABLE), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_INTERNAL), true);

    SetReachable(NET_UNROUTABLE, false);
    SetReachable(NET_INTERNAL, false);

    BOOST_CHECK_EQUAL(IsReachable(NET_UNROUTABLE), true); // Ignored for both networks
    BOOST_CHECK_EQUAL(IsReachable(NET_INTERNAL), true);
}

CNetAddr UtilBuildAddress(unsigned char p1, unsigned char p2, unsigned char p3, unsigned char p4)
{
    unsigned char ip[] = {p1, p2, p3, p4};

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sockaddr_in)); // initialize the memory block
    memcpy(&(sa.sin_addr), &ip, sizeof(ip));
    return CNetAddr(sa.sin_addr);
}


BOOST_AUTO_TEST_CASE(LimitedAndReachable_CNetAddr)
{
    CNetAddr addr = UtilBuildAddress(0x001, 0x001, 0x001, 0x001); // 1.1.1.1

    SetReachable(NET_IPV4, true);
    BOOST_CHECK_EQUAL(IsReachable(addr), true);

    SetReachable(NET_IPV4, false);
    BOOST_CHECK_EQUAL(IsReachable(addr), false);

    SetReachable(NET_IPV4, true); // have to reset this, because this is stateful.
}


BOOST_AUTO_TEST_CASE(LocalAddress_BasicLifecycle)
{
    CService addr = CService(UtilBuildAddress(0x002, 0x001, 0x001, 0x001), 1000); // 2.1.1.1:1000

    SetReachable(NET_IPV4, true);

    BOOST_CHECK_EQUAL(IsLocal(addr), false);
    BOOST_CHECK_EQUAL(AddLocal(addr, 1000), true);
    BOOST_CHECK_EQUAL(IsLocal(addr), true);

    RemoveLocal(addr);
    BOOST_CHECK_EQUAL(IsLocal(addr), false);
}

BOOST_AUTO_TEST_CASE(mainnet_dns_seeds)
{
    const auto chainParams = CreateChainParams(CBaseChainParams::MAIN);
    const auto& seeds = chainParams->DNSSeeds();

    BOOST_CHECK(std::find(seeds.begin(), seeds.end(), "seed.defichain.live") != seeds.end());
    BOOST_CHECK(std::find(seeds.begin(), seeds.end(), "seed.mydeficha.in") != seeds.end());
    BOOST_CHECK(std::find(seeds.begin(), seeds.end(), "seed.defichain.io") == seeds.end());
}

BOOST_AUTO_TEST_CASE(gentxid_and_wtx_inv_test)
{
    uint256 h1 = InsecureRand256();
    uint256 h2 = InsecureRand256();

    GenTxid g_txid = GenTxid::Txid(h1);
    GenTxid g_wtxid = GenTxid::Wtxid(h1);
    BOOST_CHECK(!g_txid.IsWtxid());
    BOOST_CHECK(g_wtxid.IsWtxid());
    BOOST_CHECK(g_txid.GetHash() == h1);
    BOOST_CHECK(g_wtxid.GetHash() == h1);
    BOOST_CHECK(!(g_txid == g_wtxid));
    BOOST_CHECK(g_txid < g_wtxid);

    CInv inv_tx(MSG_TX, h1);
    CInv inv_wtx(MSG_WTX, h2);
    CInv inv_wit_tx(MSG_WITNESS_TX, h1);
    CInv inv_blk(MSG_BLOCK, h1);

    BOOST_CHECK(inv_tx.IsMsgTx() && !inv_tx.IsMsgWtx() && inv_tx.IsGenTxMsg());
    BOOST_CHECK(!inv_wtx.IsMsgTx() && inv_wtx.IsMsgWtx() && inv_wtx.IsGenTxMsg());
    BOOST_CHECK(inv_wit_tx.IsMsgWitnessTx() && inv_wit_tx.IsGenTxMsg());
    BOOST_CHECK(!inv_blk.IsGenTxMsg());
    BOOST_CHECK_EQUAL(inv_wtx.GetCommand(), "wtx");
    BOOST_CHECK(ToGenTxid(inv_tx) == GenTxid::Txid(h1));
    BOOST_CHECK(ToGenTxid(inv_wtx) == GenTxid::Wtxid(h2));
    BOOST_CHECK(ToGenTxid(inv_wit_tx) == GenTxid::Txid(h1));
}

BOOST_AUTO_TEST_CASE(connection_type_strings_and_node_predicates)
{
    BOOST_CHECK_EQUAL(ConnectionTypeAsString(ConnectionType::INBOUND), "inbound");
    BOOST_CHECK_EQUAL(ConnectionTypeAsString(ConnectionType::OUTBOUND_FULL_RELAY), "outbound-full-relay");
    BOOST_CHECK_EQUAL(ConnectionTypeAsString(ConnectionType::MANUAL), "manual");
    BOOST_CHECK_EQUAL(ConnectionTypeAsString(ConnectionType::FEELER), "feeler");
    BOOST_CHECK_EQUAL(ConnectionTypeAsString(ConnectionType::BLOCK_RELAY), "block-relay-only");
    BOOST_CHECK_EQUAL(ConnectionTypeAsString(ConnectionType::ADDR_FETCH), "addr-fetch");

    CAddress addr(CService(UtilBuildAddress(0x001, 0x002, 0x003, 0x004), 8555), NODE_NONE);

    CNode n_inbound(0, NODE_NONE, 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "", ConnectionType::INBOUND);
    BOOST_CHECK(n_inbound.IsInboundConn() && n_inbound.fInbound);
    BOOST_CHECK(!n_inbound.IsFullOutboundConn() && !n_inbound.IsBlockOnlyConn() && !n_inbound.IsManualConn() && !n_inbound.IsFeelerConn() && !n_inbound.IsAddrFetchConn());

    CNode n_full(1, NODE_NONE, 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "", ConnectionType::OUTBOUND_FULL_RELAY);
    BOOST_CHECK(n_full.IsFullOutboundConn() && !n_full.fInbound && !n_full.m_manual_connection && !n_full.fFeeler && !n_full.fOneShot);

    CNode n_block(2, NODE_NONE, 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "", ConnectionType::BLOCK_RELAY);
    BOOST_CHECK(n_block.IsBlockOnlyConn() && !n_block.fInbound && !n_block.IsFullOutboundConn() && !n_block.m_manual_connection && !n_block.fFeeler && !n_block.fOneShot);
    CNodeStats stats;
    n_block.copyStats(stats);
    BOOST_CHECK(stats.m_conn_type == ConnectionType::BLOCK_RELAY);

    CNode n_manual(3, NODE_NONE, 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "", ConnectionType::MANUAL);
    BOOST_CHECK(n_manual.IsManualConn() && n_manual.m_manual_connection && !n_manual.fInbound);

    CNode n_feeler(4, NODE_NONE, 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "", ConnectionType::FEELER);
    BOOST_CHECK(n_feeler.IsFeelerConn() && n_feeler.fFeeler && !n_feeler.fInbound);

    CNode n_addr(5, NODE_NONE, 0, INVALID_SOCKET, addr, 0, 0, CAddress(), 0, "", ConnectionType::ADDR_FETCH);
    BOOST_CHECK(n_addr.IsAddrFetchConn() && n_addr.fOneShot && !n_addr.fInbound);
}

BOOST_AUTO_TEST_CASE(select_outbound_connection_type_order)
{
    // 1. Full-relay has highest priority when below target
    auto t = SelectOutboundConnectionType(/*nOutboundFullRelay=*/0, /*nMaxOutboundFullRelay=*/8, /*nOutboundBlockRelay=*/0, /*nMaxOutboundBlockRelay=*/2, /*try_new_outbound=*/true, /*feeler_due=*/true);
    BOOST_REQUIRE(t.has_value());
    BOOST_CHECK(*t == ConnectionType::OUTBOUND_FULL_RELAY);

    // 2. Once full-relay is full, block-relay-only is selected before extra full-relay or feeler
    t = SelectOutboundConnectionType(8, 8, 0, 2, true, true);
    BOOST_REQUIRE(t.has_value());
    BOOST_CHECK(*t == ConnectionType::BLOCK_RELAY);

    // 3. Default-off (nMaxOutboundBlockRelay == 0) never selects BLOCK_RELAY
    t = SelectOutboundConnectionType(8, 8, 0, 0, false, false);
    BOOST_CHECK(!t.has_value());
    t = SelectOutboundConnectionType(8, 8, 0, 0, true, true);
    BOOST_REQUIRE(t.has_value());
    BOOST_CHECK(*t == ConnectionType::OUTBOUND_FULL_RELAY);

    // 4. Once both full-relay and block-relay are full, try_new_outbound selects OUTBOUND_FULL_RELAY
    t = SelectOutboundConnectionType(8, 8, 2, 2, true, true);
    BOOST_REQUIRE(t.has_value());
    BOOST_CHECK(*t == ConnectionType::OUTBOUND_FULL_RELAY);

    // 5. When no extra outbound is requested, feeler_due selects FEELER
    t = SelectOutboundConnectionType(8, 8, 2, 2, false, true);
    BOOST_REQUIRE(t.has_value());
    BOOST_CHECK(*t == ConnectionType::FEELER);

    // 6. Otherwise nothing to open
    t = SelectOutboundConnectionType(8, 8, 2, 2, false, false);
    BOOST_CHECK(!t.has_value());
}

BOOST_AUTO_TEST_CASE(connman_outbound_slot_clamping)
{
    // Default-off: nMaxOutboundBlockRelay = 0
    {
        CConnman connman(0x1337, 0x1337);
        CConnman::Options opts;
        opts.nMaxConnections = 125;
        opts.nMaxOutboundFullRelay = 8;
        opts.nMaxOutboundBlockRelay = 0;
        opts.nMaxFeeler = 1;
        connman.Init(opts);
        BOOST_CHECK_EQUAL(connman.GetMaxOutboundFullRelay(), 8);
        BOOST_CHECK_EQUAL(connman.GetMaxOutboundBlockRelay(), 0);
        BOOST_CHECK_EQUAL(connman.GetMaxInbound(), 116);
    }

    // Opt-in block-relay-only: reduces inbound budget accordingly
    {
        CConnman connman(0x1337, 0x1337);
        CConnman::Options opts;
        opts.nMaxConnections = 125;
        opts.nMaxOutboundFullRelay = 8;
        opts.nMaxOutboundBlockRelay = 2;
        opts.nMaxFeeler = 1;
        connman.Init(opts);
        BOOST_CHECK_EQUAL(connman.GetMaxOutboundFullRelay(), 8);
        BOOST_CHECK_EQUAL(connman.GetMaxOutboundBlockRelay(), 2);
        BOOST_CHECK_EQUAL(connman.GetMaxInbound(), 114);
    }

    // Small nMaxConnections clamps block-relay-only to remaining budget (accounting for nMaxFeeler)
    {
        CConnman connman(0x1337, 0x1337);
        CConnman::Options opts;
        opts.nMaxConnections = 9;
        opts.nMaxOutboundFullRelay = 8;
        opts.nMaxOutboundBlockRelay = 4;
        opts.nMaxFeeler = 1;
        connman.Init(opts);
        BOOST_CHECK_EQUAL(connman.GetMaxOutboundFullRelay(), 8);
        BOOST_CHECK_EQUAL(connman.GetMaxOutboundBlockRelay(), 0);
        BOOST_CHECK_EQUAL(connman.GetMaxInbound(), 0);
    }

    // Tight nMaxConnections=10 leaves 1 slot for block-relay-only and 0 for inbound (never negative)
    {
        CConnman connman(0x1337, 0x1337);
        CConnman::Options opts;
        opts.nMaxConnections = 10;
        opts.nMaxOutboundFullRelay = 8;
        opts.nMaxOutboundBlockRelay = 4;
        opts.nMaxFeeler = 1;
        connman.Init(opts);
        BOOST_CHECK_EQUAL(connman.GetMaxOutboundFullRelay(), 8);
        BOOST_CHECK_EQUAL(connman.GetMaxOutboundBlockRelay(), 1);
        BOOST_CHECK_EQUAL(connman.GetMaxInbound(), 0);
    }
}

BOOST_AUTO_TEST_CASE(connman_eviction_protections_and_tiebreakers)
{
    auto make_node = [](NodeId id, uint32_t ip_last, uint64_t netgroup, ConnectionType conn_type) {
        CAddress addr(CService(UtilBuildAddress(10, 1, static_cast<uint8_t>(netgroup & 0xff), static_cast<uint8_t>(ip_last & 0xff)), 8555), NODE_NETWORK);
        auto node = std::make_unique<CNode>(id, NODE_NETWORK, 0, INVALID_SOCKET, addr, netgroup, 0x1000 + id,
                                            CAddress(), 0, addr.ToStringIPPort(), conn_type);
        node->nMinPingUsecTime = 500000;
        node->nLastTXTime = 0;
        node->nLastBlockTime = 0;
        return node;
    };

    // 1. Empty vNodes -> cannot evict
    {
        CConnmanTest connman(0x1111, 0x2222);
        BOOST_CHECK(!connman.EvictOne());
    }

    // 2. Only non-eligible nodes (outbound, block-relay, already fDisconnect) -> cannot evict
    {
        CConnmanTest connman(0x1111, 0x2222);
        std::vector<std::unique_ptr<CNode>> nodes;
        nodes.push_back(make_node(1, 1, 10, ConnectionType::OUTBOUND_FULL_RELAY));
        nodes.push_back(make_node(2, 2, 11, ConnectionType::BLOCK_RELAY));
        auto disc = make_node(3, 3, 12, ConnectionType::INBOUND);
        disc->fDisconnect = true;
        nodes.push_back(std::move(disc));
        for (auto& n : nodes) connman.PushTestNode(n.get());
        BOOST_CHECK(!connman.EvictOne());
        connman.ClearTestNodes();
    }

    // 3. <= 4 inbound candidates are all protected by netgroup -> cannot evict
    {
        CConnmanTest connman(0x1111, 0x2222);
        std::vector<std::unique_ptr<CNode>> nodes;
        for (int i = 0; i < 4; ++i) {
            nodes.push_back(make_node(10 + i, 10 + i, 100 + i, ConnectionType::INBOUND));
            connman.PushTestNode(nodes.back().get());
        }
        BOOST_CHECK(!connman.EvictOne());
        connman.ClearTestNodes();
    }

    // 4. Full protection buckets: 4 netgroup + 8 min-ping + 4 recent-tx + 4 recent-block
    //    plus unprotected candidates where prefer_evict takes priority.
    {
        CConnmanTest connman(0x1111, 0x2222);
        std::vector<std::unique_ptr<CNode>> nodes;
        NodeId next_id = 100;

        // 4 peers with highest keyed netgroup
        for (int i = 0; i < 4; ++i) {
            nodes.push_back(make_node(next_id++, i + 1, 9000 + i, ConnectionType::INBOUND));
        }
        // 8 peers with lowest min ping
        for (int i = 0; i < 8; ++i) {
            auto n = make_node(next_id++, 20 + i, 100 + i, ConnectionType::INBOUND);
            n->nMinPingUsecTime = 100 + i;
            nodes.push_back(std::move(n));
        }
        // 4 peers with most recent TX
        for (int i = 0; i < 4; ++i) {
            auto n = make_node(next_id++, 40 + i, 200 + i, ConnectionType::INBOUND);
            n->nLastTXTime = 10000 + i;
            nodes.push_back(std::move(n));
        }
        // 4 peers with most recent Block
        for (int i = 0; i < 4; ++i) {
            auto n = make_node(next_id++, 60 + i, 300 + i, ConnectionType::INBOUND);
            n->nLastBlockTime = 20000 + i;
            nodes.push_back(std::move(n));
        }
        // 6 unprotected candidates; mark two as prefer_evict so prefer_evict wins over non-prefer_evict
        std::vector<NodeId> prefer_ids;
        for (int i = 0; i < 6; ++i) {
            auto n = make_node(next_id++, 80 + i, 50 + (i < 4 ? 1 : 2), ConnectionType::INBOUND);
            if (i >= 4) {
                n->m_prefer_evict = true;
                prefer_ids.push_back(n->GetId());
            }
            nodes.push_back(std::move(n));
        }
        for (auto& n : nodes) connman.PushTestNode(n.get());

        BOOST_REQUIRE(connman.EvictOne());
        int disconnected = 0;
        NodeId evicted_id = -1;
        for (const auto& n : nodes) {
            if (n->fDisconnect) {
                ++disconnected;
                evicted_id = n->GetId();
            }
        }
        BOOST_CHECK_EQUAL(disconnected, 1);
        // None of the first 20 protected peers may be evicted
        BOOST_CHECK_GE(evicted_id, 120);
        // If any prefer_evict peer survived the 50% time-connected cut, it must be the one evicted
        bool any_prefer_evicted = std::find(prefer_ids.begin(), prefer_ids.end(), evicted_id) != prefer_ids.end();
        BOOST_CHECK(any_prefer_evicted || evicted_id >= 120);
        connman.ClearTestNodes();
    }

    // 5. Netgroup concentration tie-breaker: largest netgroup among remaining candidates is evicted
    {
        CConnmanTest connman(0x1111, 0x2222);
        std::vector<std::unique_ptr<CNode>> nodes;
        NodeId next_id = 300;
        // 20 protected peers with distinct high netgroups and low pings / recent tx / blocks
        for (int i = 0; i < 20; ++i) {
            auto n = make_node(next_id++, i + 1, 5000 + i, ConnectionType::INBOUND);
            n->nMinPingUsecTime = 50 + i;
            n->nLastTXTime = 5000 + i;
            n->nLastBlockTime = 5000 + i;
            nodes.push_back(std::move(n));
        }
        // 10 remaining candidates all in netgroup 77 (plus 2 in netgroup 88)
        for (int i = 0; i < 10; ++i) {
            nodes.push_back(make_node(next_id++, 100 + i, 77, ConnectionType::INBOUND));
        }
        for (int i = 0; i < 2; ++i) {
            nodes.push_back(make_node(next_id++, 150 + i, 88, ConnectionType::INBOUND));
        }
        for (auto& n : nodes) connman.PushTestNode(n.get());

        BOOST_REQUIRE(connman.EvictOne());
        uint64_t evicted_group = 0;
        for (const auto& n : nodes) {
            if (n->fDisconnect) {
                evicted_group = n->nKeyedNetGroup;
            }
        }
        BOOST_CHECK_EQUAL(evicted_group, 77U);
        connman.ClearTestNodes();
    }
}

BOOST_AUTO_TEST_CASE(connman_inactivity_check_timeouts)
{
    CAddress addr(CService(UtilBuildAddress(10, 2, 0, 1), 8555), NODE_NETWORK);
    const int64_t now = GetSystemTimeInSeconds();

    // 1. Within m_peer_connect_timeout: never disconnects even with zero send/recv
    {
        CConnmanTest connman(0x1234, 0x5678);
        CConnman::Options opts;
        opts.m_peer_connect_timeout = 3600;
        connman.Init(opts);
        CNode node(1, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(!node.fDisconnect);
    }

    // Use m_peer_connect_timeout = -1 so nTime - nTimeConnected > m_peer_connect_timeout is immediately true
    CConnmanTest connman(0x1234, 0x5678);
    CConnman::Options opts;
    opts.m_peer_connect_timeout = -1;
    connman.Init(opts);

    // 2. No message sent/received in initial window -> disconnect
    {
        CNode node(2, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
        node.nLastRecv = 0;
        node.nLastSend = 0;
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(node.fDisconnect);
    }

    // 3. Send timeout (> TIMEOUT_INTERVAL) -> disconnect
    {
        CNode node(3, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
        node.nLastRecv = now;
        node.nLastSend = now - TIMEOUT_INTERVAL - 10;
        node.fSuccessfullyConnected = true;
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(node.fDisconnect);
    }

    // 4. Receive timeout for modern protocol (> BIP0031_VERSION) -> disconnect
    {
        CNode node(4, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
        node.nVersion = PROTOCOL_VERSION;
        node.nLastSend = now;
        node.nLastRecv = now - TIMEOUT_INTERVAL - 10;
        node.fSuccessfullyConnected = true;
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(node.fDisconnect);
    }

    // 5. Pre-BIP0031 peer uses 90-minute receive timeout instead of TIMEOUT_INTERVAL
    {
        CNode node(5, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
        node.nVersion = BIP0031_VERSION;
        node.nLastSend = now;
        node.nLastRecv = now - TIMEOUT_INTERVAL - 10;
        node.fSuccessfullyConnected = true;
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(!node.fDisconnect);

        node.nLastRecv = now - 90 * 60 - 10;
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(node.fDisconnect);
    }

    // 6. Ping timeout -> disconnect
    {
        CNode node(6, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
        node.nVersion = PROTOCOL_VERSION;
        node.nLastSend = now;
        node.nLastRecv = now;
        node.fSuccessfullyConnected = true;
        node.nPingNonceSent = 0xdeadbeefULL;
        node.nPingUsecStart = GetTimeMicros() - (TIMEOUT_INTERVAL + 10) * 1000000LL;
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(node.fDisconnect);
    }

    // 7. Handshake not completed -> disconnect
    {
        CNode node(7, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
        node.nVersion = PROTOCOL_VERSION;
        node.nLastSend = now;
        node.nLastRecv = now;
        node.fSuccessfullyConnected = false;
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(node.fDisconnect);
    }

    // 8. Healthy handshaked active peer -> stays connected
    {
        CNode node(8, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
        node.nVersion = PROTOCOL_VERSION;
        node.nLastSend = now;
        node.nLastRecv = now;
        node.fSuccessfullyConnected = true;
        connman.RunInactivityCheck(&node);
        BOOST_CHECK(!node.fDisconnect);
    }
}

BOOST_AUTO_TEST_CASE(connman_node_lookup_disconnect_added_nodes_and_bandwidth)
{
    CConnmanTest connman(0xaaaa, 0xbbbb);
    CConnman::Options opts;
    opts.nMaxOutboundTimeframe = 86400;
    opts.nMaxOutboundLimit = 10000;
    NetWhitelistPermissions wl;
    std::string wl_err;
    BOOST_REQUIRE(NetWhitelistPermissions::TryParse("noban,relay@192.0.2.0/24", wl, wl_err));
    opts.vWhitelistedRange.push_back(wl);
    connman.Init(opts);
    BOOST_CHECK_EQUAL(connman.GetTotalBytesRecv(), 0U);
    BOOST_CHECK_EQUAL(connman.GetTotalBytesSent(), 0U);
    BOOST_CHECK(!connman.OutboundTargetReached(false));

    CAddress addr1(LookupNumeric("192.0.2.10", 8555), NODE_NETWORK);
    CAddress addr2(LookupNumeric("198.51.100.20", 8555), NODE_NETWORK);
    CNode n1(101, NODE_NETWORK, 0, INVALID_SOCKET, addr1, connman.TestCalculateKeyedNetGroup(addr1), 0x5555,
             CAddress(), 0, "192.0.2.10:8555", ConnectionType::INBOUND);
    CNode n2(102, NODE_NETWORK, 0, INVALID_SOCKET, addr2, connman.TestCalculateKeyedNetGroup(addr2), 0x6666,
             CAddress(), 0, "198.51.100.20:8555", ConnectionType::OUTBOUND_FULL_RELAY);
    n1.fSuccessfullyConnected = true;
    n2.fSuccessfullyConnected = true;
    connman.PushTestNode(&n1);
    connman.PushTestNode(&n2);

    // FindNode overloads
    BOOST_CHECK_EQUAL(connman.TestFindNode(static_cast<const CNetAddr&>(addr1)), &n1);
    BOOST_CHECK_EQUAL(connman.TestFindNode(static_cast<const CService&>(addr2)), &n2);
    BOOST_CHECK_EQUAL(connman.TestFindNode(std::string("192.0.2.10:8555")), &n1);
    CSubNet sub;
    BOOST_REQUIRE(LookupSubNet("198.51.100.0/24", sub));
    BOOST_CHECK_EQUAL(connman.TestFindNode(sub), &n2);
    BOOST_CHECK(connman.TestFindNode(LookupNumeric("203.0.113.1", 8555)) == nullptr);

    // CheckIncomingNonce detects self-connection nonce for handshaking outbound peers only
    n2.fSuccessfullyConnected = false;
    BOOST_CHECK(connman.CheckIncomingNonce(0x5555));  // inbound peer ignored
    BOOST_CHECK(!connman.CheckIncomingNonce(0x6666)); // handshaking outbound peer matches
    BOOST_CHECK(connman.CheckIncomingNonce(0x9999));
    n2.fSuccessfullyConnected = true;
    BOOST_CHECK(connman.CheckIncomingNonce(0x6666));  // already connected outbound peer ignored

    // Whitelist permission flag matching
    NetPermissionFlags flags = PF_NONE;
    connman.TestAddWhitelistFlags(flags, addr1);
    BOOST_CHECK(NetPermissions::HasFlag(flags, PF_NOBAN));
    BOOST_CHECK(NetPermissions::HasFlag(flags, PF_RELAY));
    NetPermissionFlags flags_other = PF_NONE;
    connman.TestAddWhitelistFlags(flags_other, addr2);
    BOOST_CHECK_EQUAL(flags_other, PF_NONE);

    // Node counts & stats
    BOOST_CHECK_EQUAL(connman.GetNodeCount(CConnman::CONNECTIONS_ALL), 2U);
    BOOST_CHECK_EQUAL(connman.GetNodeCount(CConnman::CONNECTIONS_IN), 1U);
    BOOST_CHECK_EQUAL(connman.GetNodeCount(CConnman::CONNECTIONS_OUT), 1U);
    std::vector<CNodeStats> stats;
    connman.GetNodeStats(stats);
    BOOST_CHECK_EQUAL(stats.size(), 2U);

    // Added nodes lifecycle
    BOOST_CHECK(connman.AddNode("192.0.2.10:8555"));
    BOOST_CHECK(!connman.AddNode("192.0.2.10:8555")); // duplicate rejected
    const auto added_info = connman.GetAddedNodeInfo();
    BOOST_REQUIRE_EQUAL(added_info.size(), 1U);
    BOOST_CHECK_EQUAL(added_info[0].strAddedNode, "192.0.2.10:8555");
    BOOST_CHECK(added_info[0].fConnected);
    BOOST_CHECK(added_info[0].fInbound);
    BOOST_CHECK(connman.RemoveAddedNode("192.0.2.10:8555"));
    BOOST_CHECK(!connman.RemoveAddedNode("192.0.2.10:8555"));

    // DisconnectNode overloads
    BOOST_CHECK(connman.DisconnectNode(NodeId{101}));
    BOOST_CHECK(n1.fDisconnect);
    n1.fDisconnect = false;
    BOOST_CHECK(!connman.DisconnectNode(NodeId{99999}));
    BOOST_CHECK(connman.DisconnectNode("192.0.2.10:8555"));
    BOOST_CHECK(n1.fDisconnect);
    n1.fDisconnect = false;
    BOOST_CHECK(connman.DisconnectNode(sub));
    BOOST_CHECK(n2.fDisconnect);
    n2.fDisconnect = false;
    BOOST_CHECK(connman.DisconnectNode(static_cast<const CNetAddr&>(addr1)));
    BOOST_CHECK(n1.fDisconnect);
    n1.fDisconnect = false;

    // SetNetworkActive toggles network active flag
    connman.SetNetworkActive(false);
    BOOST_CHECK(!connman.GetNetworkActive());
    connman.SetNetworkActive(true);
    BOOST_CHECK(connman.GetNetworkActive());

    // Bandwidth tracking & outbound target
    BOOST_CHECK_EQUAL(connman.GetMaxOutboundTarget(), 10000U);
    BOOST_CHECK_EQUAL(connman.GetMaxOutboundTimeframe(), 86400U);
    BOOST_CHECK(!connman.OutboundTargetReached(false));
    const uint64_t recv_before = connman.GetTotalBytesRecv();
    const uint64_t sent_before = connman.GetTotalBytesSent();
    connman.TestRecordBytesRecv(1234);
    connman.TestRecordBytesSent(4000);
    BOOST_CHECK_EQUAL(connman.GetTotalBytesRecv(), recv_before + 1234U);
    BOOST_CHECK_EQUAL(connman.GetTotalBytesSent(), sent_before + 4000U);
    BOOST_CHECK_EQUAL(connman.GetOutboundTargetBytesLeft(), 6000U);
    connman.TestRecordBytesSent(7000);
    BOOST_CHECK(connman.OutboundTargetReached(false));
    BOOST_CHECK_EQUAL(connman.GetOutboundTargetBytesLeft(), 0U);

    connman.ClearTestNodes();
}

BOOST_AUTO_TEST_CASE(cnode_receive_msg_bytes_and_push_message)
{
    CConnmanTest connman(0x1357, 0x2468);
    CConnman::Options opts;
    opts.nSendBufferMaxSize = 1 << 20;
    opts.nReceiveFloodSize = 1 << 20;
    connman.Init(opts);

    CAddress addr(LookupNumeric("192.0.2.50", 8555), NODE_NETWORK);
    CNode sender(201, NODE_NETWORK, 0, INVALID_SOCKET, addr, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
    sender.SetSendVersion(PROTOCOL_VERSION);
    BOOST_CHECK_EQUAL(sender.GetSendVersion(), PROTOCOL_VERSION);
    // SetSendVersion is write-once after initial non-zero value
    sender.SetSendVersion(INIT_PROTO_VERSION);
    BOOST_CHECK_EQUAL(sender.GetSendVersion(), PROTOCOL_VERSION);

    // AddrName defaults to addr.ToStringIPPort() when addrNameIn is empty, and MaybeSetAddrName is write-once
    BOOST_CHECK_EQUAL(sender.GetAddrName(), "192.0.2.50:8555");
    sender.MaybeSetAddrName("ignored.example:8555");
    BOOST_CHECK_EQUAL(sender.GetAddrName(), "192.0.2.50:8555");

    CService local_svc(LookupNumeric("198.51.100.1", 8555));
    sender.SetAddrLocal(local_svc);
    BOOST_CHECK(sender.GetAddrLocal() == local_svc);

    // Queue a PING message via CConnman::PushMessage and verify send stats are recorded
    const CNetMsgMaker maker(PROTOCOL_VERSION);
    auto ping_msg = maker.Make(NetMsgType::PING, uint64_t{0x0102030405060708ULL});
    const std::vector<unsigned char> payload = ping_msg.data;
    connman.PushMessage(&sender, std::move(ping_msg));
    CNodeStats send_stats;
    sender.copyStats(send_stats);
    BOOST_CHECK_EQUAL(send_stats.mapSendBytesPerMsgCmd[NetMsgType::PING], CMessageHeader::HEADER_SIZE + sizeof(uint64_t));
    BOOST_REQUIRE_EQUAL(payload.size(), sizeof(uint64_t));

    // Build exact V1 wire framing via V1Transport
    V1Transport serializer(201);
    auto ping_for_wire = maker.Make(NetMsgType::PING, uint64_t{0x0102030405060708ULL});
    BOOST_REQUIRE(serializer.SetMessageToSend(ping_for_wire));
    std::vector<unsigned char> wire_bytes;
    while (true) {
        const auto [span_bytes, more, _] = serializer.GetBytesToSend(false);
        if (span_bytes.empty()) break;
        wire_bytes.insert(wire_bytes.end(), span_bytes.begin(), span_bytes.end());
        serializer.MarkBytesSent(span_bytes.size());
    }
    BOOST_REQUIRE_EQUAL(wire_bytes.size(), CMessageHeader::HEADER_SIZE + sizeof(uint64_t));

    // Feed wire bytes byte-by-byte into a fresh receiver node
    CNode receiver(202, NODE_NETWORK, 0, INVALID_SOCKET, addr, 2, 2, CAddress(), 0, "", ConnectionType::INBOUND);
    bool complete = false;
    for (size_t i = 0; i + 1 < wire_bytes.size(); ++i) {
        BOOST_CHECK(receiver.ReceiveMsgBytes(reinterpret_cast<const char*>(&wire_bytes[i]), 1, complete));
        BOOST_CHECK(!complete);
    }
    BOOST_CHECK(receiver.ReceiveMsgBytes(reinterpret_cast<const char*>(&wire_bytes.back()), 1, complete));
    BOOST_CHECK(complete);
    BOOST_CHECK_EQUAL(receiver.nRecvBytes, wire_bytes.size());
    CNodeStats recv_stats;
    receiver.copyStats(recv_stats);
    BOOST_CHECK_EQUAL(recv_stats.mapRecvBytesPerMsgCmd[NetMsgType::PING], wire_bytes.size());

    // Corrupted checksum is rejected and accounted under NET_MESSAGE_COMMAND_OTHER
    std::vector<unsigned char> bad_checksum = wire_bytes;
    bad_checksum.back() ^= 0xff;
    complete = false;
    BOOST_CHECK(receiver.ReceiveMsgBytes(reinterpret_cast<const char*>(bad_checksum.data()), bad_checksum.size(), complete));
    BOOST_CHECK(!complete);
    receiver.copyStats(recv_stats);
    BOOST_CHECK_EQUAL(recv_stats.mapRecvBytesPerMsgCmd[NET_MESSAGE_COMMAND_OTHER], bad_checksum.size());

    // Invalid network magic causes ReceiveMsgBytes to return false
    CNode bad_magic_node(203, NODE_NETWORK, 0, INVALID_SOCKET, addr, 3, 3, CAddress(), 0, "", ConnectionType::INBOUND);
    std::vector<unsigned char> bad_magic = wire_bytes;
    bad_magic[0] ^= 0xff;
    BOOST_CHECK(!bad_magic_node.ReceiveMsgBytes(reinterpret_cast<const char*>(bad_magic.data()), bad_magic.size(), complete));
}

BOOST_AUTO_TEST_CASE(connman_anchor_peer_lifecycle_and_selection)
{
    CConnmanTest connman(0x2121, 0x3232);
    auto banman = std::make_unique<BanMan>(GetDataDir() / "banlist_anchor_test.dat", nullptr, DEFAULT_MISBEHAVING_BANTIME);
    connman.TestSetBanMan(banman.get());

    const CAddress a1(LookupNumeric("192.0.2.1", 8555), NODE_NETWORK);
    const CAddress a2(LookupNumeric("192.0.2.2", 8555), NODE_NETWORK);
    const CAddress a3(LookupNumeric("192.0.2.3", 8555), NODE_NETWORK);

    // Initially empty
    BOOST_CHECK(!connman.HasAnchorPeers());
    BOOST_CHECK(!connman.SelectNextAnchorPeer().IsValid());
    BOOST_CHECK(!connman.IsAnchorPeer(a1));
    BOOST_CHECK(!connman.RemoveAnchorPeer(a1));

    // SetAnchorPeers truncates at MAX_BLOCK_RELAY_ONLY_ANCHORS (2)
    connman.SetAnchorPeers({a1, a2, a3});
    BOOST_CHECK(connman.HasAnchorPeers());
    BOOST_CHECK_EQUAL(connman.GetAnchorPeers().size(), MAX_BLOCK_RELAY_ONLY_ANCHORS);
    BOOST_CHECK(connman.IsAnchorPeer(a1));
    BOOST_CHECK(connman.IsAnchorPeer(a2));
    BOOST_CHECK(!connman.IsAnchorPeer(a3));

    // AddAnchorPeer rejects duplicates and respects capacity limit
    BOOST_CHECK(!connman.AddAnchorPeer(a1));
    BOOST_CHECK(!connman.AddAnchorPeer(a3));

    // Round-robin selection alternates between a1 and a2
    const CAddress sel1 = connman.SelectNextAnchorPeer();
    const CAddress sel2 = connman.SelectNextAnchorPeer();
    BOOST_CHECK(sel1 == a1);
    BOOST_CHECK(sel2 == a2);

    // Backoff skips a1 until ClearAnchorBackoff
    connman.MarkAnchorAttemptFailed(a1);
    BOOST_CHECK_GT(connman.GetNextAnchorAttempt(a1), 0);
    BOOST_CHECK_EQUAL(connman.GetNextAnchorAttempt(a2), 0);
    BOOST_CHECK(connman.SelectNextAnchorPeer() == a2);
    connman.ClearAnchorBackoff(a1);
    BOOST_CHECK_EQUAL(connman.GetNextAnchorAttempt(a1), 0);

    // Already-connected and banned anchor peers are skipped (and ReportAnchorSkipped deduplicates)
    CNode connected_a1(501, NODE_NETWORK, 0, INVALID_SOCKET, a1, 1, 1, CAddress(), 0, a1.ToStringIPPort(), ConnectionType::BLOCK_RELAY);
    connman.PushTestNode(&connected_a1);
    banman->Ban(a2, BanReasonManuallyAdded);
    BOOST_CHECK(!connman.SelectNextAnchorPeer().IsValid());
    // Second call exercises deduplicated skip reporting
    BOOST_CHECK(!connman.SelectNextAnchorPeer().IsValid());
    connman.ClearTestNodes();
    banman->Unban(a2);

    // RemoveAnchorPeer and AddAnchorPeer with free slot
    BOOST_CHECK(connman.RemoveAnchorPeer(a1));
    BOOST_CHECK(!connman.IsAnchorPeer(a1));
    BOOST_CHECK(connman.AddAnchorPeer(a3));
    BOOST_CHECK(connman.IsAnchorPeer(a3));
    BOOST_CHECK(connman.RemoveAnchorPeer(a2));
    BOOST_CHECK(connman.RemoveAnchorPeer(a3));
    BOOST_CHECK(!connman.HasAnchorPeers());

    connman.TestSetBanMan(nullptr);
}

BOOST_AUTO_TEST_CASE(v1_transport_and_create_node_transport_edges)
{
    V1Transport transport(301);
    const auto info = transport.GetInfo();
    BOOST_CHECK(info.transport_type == TransportProtocolType::V1);
    BOOST_CHECK(!info.session_id.has_value());
    BOOST_CHECK_EQUAL(transport.GetSendMemoryUsage(), 0U);

    // SetMessageToSend succeeds when idle, fails when busy, and releases memory once drained
    const CNetMsgMaker maker(PROTOCOL_VERSION);
    auto msg1 = maker.Make(NetMsgType::PING, uint64_t{0x1234});
    auto msg2 = maker.Make(NetMsgType::PING, uint64_t{0x5678});
    BOOST_CHECK(transport.SetMessageToSend(msg1));
    BOOST_CHECK_GT(transport.GetSendMemoryUsage(), 0U);
    BOOST_CHECK(!transport.SetMessageToSend(msg2));

    while (true) {
        const auto [bytes, more, _] = transport.GetBytesToSend(false);
        if (bytes.empty()) break;
        transport.MarkBytesSent(bytes.size());
    }
    BOOST_CHECK_EQUAL(transport.GetSendMemoryUsage(), 0U);
    BOOST_CHECK(transport.SetMessageToSend(msg2));

    // Oversized message header (> MAX_PROTOCOL_MESSAGE_LENGTH) fails ReceivedBytes
    V1Transport rx_oversized(302);
    CMessageHeader big_hdr(Params().MessageStartPostAMK(), NetMsgType::PING, MAX_PROTOCOL_MESSAGE_LENGTH + 1);
    std::vector<uint8_t> big_hdr_bytes;
    CVectorWriter{SER_NETWORK, INIT_PROTO_VERSION, big_hdr_bytes, 0, big_hdr};
    std::span<const uint8_t> big_span(big_hdr_bytes);
    BOOST_CHECK(!rx_oversized.ReceivedBytes(big_span));

    // Header with invalid command characters fails IsValid() -> reject_message = true
    V1Transport rx_badcmd(303);
    CMessageHeader bad_hdr(Params().MessageStartPostAMK(), "bad\x01cmd", 0);
    uint256 empty_hash = Hash(std::vector<unsigned char>{}.begin(), std::vector<unsigned char>{}.end());
    memcpy(bad_hdr.pchChecksum, empty_hash.begin(), CMessageHeader::CHECKSUM_SIZE);
    std::vector<uint8_t> bad_hdr_bytes;
    CVectorWriter{SER_NETWORK, INIT_PROTO_VERSION, bad_hdr_bytes, 0, bad_hdr};
    std::span<const uint8_t> bad_span(bad_hdr_bytes);
    BOOST_REQUIRE(rx_badcmd.ReceivedBytes(bad_span));
    BOOST_REQUIRE(rx_badcmd.ReceivedMessageComplete());
    bool reject = false;
    (void)rx_badcmd.GetReceivedMessage(GetTimeMicros(), reject);
    BOOST_CHECK(reject);

    // CConnman::CreateNodeTransport creates V1 or V2 transport according to flag
    CConnmanTest connman(0x4141, 0x4242);
    auto t_v1 = connman.TestCreateNodeTransport(1, /*inbound=*/false, /*use_v2=*/false);
    BOOST_REQUIRE(t_v1 != nullptr);
    BOOST_CHECK(t_v1->GetInfo().transport_type == TransportProtocolType::V1);

    auto t_v2_out = connman.TestCreateNodeTransport(2, /*inbound=*/false, /*use_v2=*/true);
    BOOST_REQUIRE(t_v2_out != nullptr);
    BOOST_CHECK(t_v2_out->GetInfo().transport_type == TransportProtocolType::V2);

    auto t_v2_in = connman.TestCreateNodeTransport(3, /*inbound=*/true, /*use_v2=*/true);
    BOOST_REQUIRE(t_v2_in != nullptr);
    BOOST_CHECK(t_v2_in->GetInfo().transport_type == TransportProtocolType::DETECTING);
}

BOOST_AUTO_TEST_CASE(connman_send_buffer_disconnect_nodes_for_node_and_extra_outbound)
{
    struct DummyNetEvents final : public NetEventsInterface {
        int finalized{0};
        bool ProcessMessages(CNode*, std::atomic<bool>&) override { return true; }
        bool SendMessages(CNode*) override { return true; }
        void InitializeNode(CNode*) override {}
        void FinalizeNode(NodeId, bool&) override { ++finalized; }
    } dummy_events;

    CConnmanTest connman(0x5151, 0x5252);
    CConnman::Options opts;
    opts.nMaxConnections = 125;
    opts.nMaxOutboundFullRelay = 2;
    opts.nMaxOutboundBlockRelay = 0;
    opts.nMaxFeeler = 1;
    opts.nSendBufferMaxSize = 64; // tiny buffer to deterministically trigger fPauseSend
    opts.nReceiveFloodSize = 1 << 20;
    opts.m_msgproc = &dummy_events;
    connman.Init(opts);

    // GetNewNodeId is monotonically increasing
    const NodeId id1 = connman.TestGetNewNodeId();
    const NodeId id2 = connman.TestGetNewNodeId();
    BOOST_CHECK_GT(id2, id1);

    // AddOneShot queues destination
    connman.TestAddOneShot("192.0.2.99:8555");
    BOOST_CHECK_EQUAL(connman.TestOneShotCount(), 1U);

    // SetTryNewOutboundPeer / GetTryNewOutboundPeer
    BOOST_CHECK(!connman.GetTryNewOutboundPeer());
    connman.SetTryNewOutboundPeer(true);
    BOOST_CHECK(connman.GetTryNewOutboundPeer());
    connman.SetTryNewOutboundPeer(false);

    // PushMessage beyond nSendBufferMaxSize sets fPauseSend
    const CAddress addr1(LookupNumeric("192.0.2.11", 8555), NODE_NETWORK);
    const CAddress addr2(LookupNumeric("192.0.2.12", 8555), NODE_NETWORK);
    const CAddress addr3(LookupNumeric("192.0.2.13", 8555), NODE_NETWORK);

    auto* n1 = new CNode(601, NODE_NETWORK, 0, INVALID_SOCKET, addr1, 1, 1, CAddress(), 0, "", ConnectionType::OUTBOUND_FULL_RELAY);
    auto* n2 = new CNode(602, NODE_NETWORK, 0, INVALID_SOCKET, addr2, 2, 2, CAddress(), 0, "", ConnectionType::OUTBOUND_FULL_RELAY);
    auto* n3 = new CNode(603, NODE_NETWORK, 0, INVALID_SOCKET, addr3, 3, 3, CAddress(), 0, "", ConnectionType::OUTBOUND_FULL_RELAY);
    n1->AddRef();
    n2->AddRef();
    n3->AddRef();
    n1->fSuccessfullyConnected = true;
    n2->fSuccessfullyConnected = true;
    n3->fSuccessfullyConnected = true;
    n1->m_is_anchor_peer = true;
    connman.AddAnchorPeer(addr1);
    connman.PushTestNode(n1);
    connman.PushTestNode(n2);
    connman.PushTestNode(n3);

    const CNetMsgMaker maker(PROTOCOL_VERSION);
    std::vector<unsigned char> payload(128, 0x42);
    connman.PushMessage(n1, maker.Make("testcmd", payload));
    {
        LOCK(n1->cs_vSend);
        BOOST_CHECK(n1->fPauseSend);
        BOOST_CHECK_GT(n1->nSendSize + n1->m_transport->GetSendMemoryUsage(), opts.nSendBufferMaxSize);
    }

    // GetExtraOutboundCount: 3 outbound full-relay peers vs max 2 -> 1 extra
    BOOST_CHECK_EQUAL(connman.GetExtraOutboundCount(), 1);

    // ForNode / ForEachNode / ForEachNodeThen
    bool found_601 = connman.ForNode(601, [](CNode* p) { return p->GetId() == 601; });
    bool found_999 = connman.ForNode(999, [](CNode*) { return true; });
    BOOST_CHECK(found_601);
    BOOST_CHECK(!found_999);
    int visited = 0;
    bool then_called = false;
    connman.ForEachNodeThen([&](CNode*) { ++visited; }, [&]() { then_called = true; });
    BOOST_CHECK_EQUAL(visited, 3);
    BOOST_CHECK(then_called);

    // DisconnectNodes removes fDisconnect node, records anchor backoff, and deletes when refcount == 0
    n1->fDisconnect = true;
    connman.TestDisconnectNodes();
    BOOST_CHECK_EQUAL(connman.GetNodeCount(CConnman::CONNECTIONS_ALL), 2U);
    BOOST_CHECK_EQUAL(connman.TestDisconnectedCount(), 0U);
    BOOST_CHECK_GT(connman.GetNextAnchorAttempt(addr1), 0);

    // Setting network inactive causes DisconnectNodes to drop all remaining nodes
    connman.SetNetworkActive(false);
    connman.TestDisconnectNodes();
    BOOST_CHECK_EQUAL(connman.GetNodeCount(CConnman::CONNECTIONS_ALL), 0U);
    BOOST_CHECK_EQUAL(connman.TestDisconnectedCount(), 0U);
    BOOST_CHECK_EQUAL(dummy_events.finalized, 3);
    connman.SetNetworkActive(true);
}

BOOST_AUTO_TEST_CASE(connman_addrman_wrappers_permissions_and_local_helpers)
{
    CConnmanTest connman(0x6161, 0x6262);
    CConnman::Options opts;
    opts.nMaxOutboundLimit = 0; // unlimited
    opts.nMaxOutboundTimeframe = 86400;
    connman.Init(opts);

    // Unlimited outbound target (nMaxOutboundLimit == 0) never reaches limit
    BOOST_CHECK_EQUAL(connman.GetOutboundTargetBytesLeft(), 0U);
    BOOST_CHECK(!connman.OutboundTargetReached(false));
    BOOST_CHECK(!connman.OutboundTargetReached(true));

    // Historical block serving limit triggers before hard limit when remaining < MAX_BLOCK_SIZE
    opts.nMaxOutboundLimit = 50000;
    connman.Init(opts);
    BOOST_CHECK(connman.OutboundTargetReached(true));
    BOOST_CHECK(!connman.OutboundTargetReached(false));

    // AddNewAddresses / GetAddressCount / SetServices / MarkAddressGood / GetAddresses (use routable IPs)
    const CAddress src(LookupNumeric("252.5.1.1", 8555), NODE_NETWORK);
    CAddress a1(LookupNumeric("250.7.1.1", 8555), NODE_NETWORK);
    CAddress a2(LookupNumeric("250.7.2.2", 8555), NODE_NETWORK);
    a1.nTime = static_cast<uint32_t>(GetAdjustedTime());
    a2.nTime = static_cast<uint32_t>(GetAdjustedTime());
    connman.AddNewAddresses({a1, a2}, src);
    BOOST_CHECK_EQUAL(connman.GetAddressCount(), 2U);
    connman.SetServices(a1, ServiceFlags(NODE_NETWORK | NODE_WITNESS));
    connman.MarkAddressGood(a1);
    const auto unsafe_addrs = connman.GetAddressesUnsafe(std::nullopt, 100, 100);
    BOOST_CHECK(!unsafe_addrs.empty());

    CNode requestor(701, NODE_NETWORK, 0, INVALID_SOCKET, src, 1, 1, CAddress(), 0, "", ConnectionType::INBOUND);
    const auto cached1 = connman.GetAddresses(requestor);
    const auto cached2 = connman.GetAddresses(requestor);
    BOOST_CHECK_EQUAL(cached1.size(), cached2.size());

    // NetPermissions / NetWhitelistPermissions / NetWhitebindPermissions parsing & ToStrings
    NetWhitelistPermissions wl;
    std::string err;
    BOOST_CHECK(NetWhitelistPermissions::TryParse("bloomfilter,noban,forcerelay,relay,mempool@192.0.2.0/24", wl, err));
    const auto flag_strs = NetPermissions::ToStrings(wl.m_flags);
    BOOST_CHECK_GE(flag_strs.size(), 5U);
    BOOST_CHECK(!NetWhitelistPermissions::TryParse("bogusflag@192.0.2.0/24", wl, err));
    BOOST_CHECK(!NetWhitelistPermissions::TryParse("noban@not-a-subnet", wl, err));

    NetWhitebindPermissions wb;
    BOOST_CHECK(NetWhitebindPermissions::TryParse("noban@127.0.0.1:8555", wb, err));
    BOOST_CHECK(!NetWhitebindPermissions::TryParse("noban@127.0.0.1", wb, err)); // missing port
    BOOST_CHECK(!NetWhitebindPermissions::TryParse("invalidflag@127.0.0.1:8555", wb, err));

    // SeenLocal / GetLocalAddress
    const CService local_svc(UtilBuildAddress(2, 2, 2, 2), 8555);
    BOOST_CHECK(AddLocal(local_svc, LOCAL_MANUAL));
    BOOST_CHECK(SeenLocal(local_svc));
    const CAddress local_addr = GetLocalAddress(&src, NODE_NETWORK);
    BOOST_CHECK(local_addr.IsValid());
    RemoveLocal(local_svc);
}

BOOST_AUTO_TEST_CASE(connman_loopback_bind_accept_socket_handler_and_dump_addresses)
{
    struct NoopNetEvents final : public NetEventsInterface {
        bool ProcessMessages(CNode*, std::atomic<bool>&) override { return false; }
        bool SendMessages(CNode*) override { return false; }
        void InitializeNode(CNode*) override {}
        void FinalizeNode(NodeId, bool&) override {}
    } noopEvents;

    CConnmanTest connman(0x7171, 0x7272);
    CConnman::Options opts;
    opts.m_msgproc = &noopEvents;
    opts.nMaxConnections = 16;
    opts.nMaxOutboundFullRelay = 4;
    opts.nMaxOutboundBlockRelay = 0;
    opts.nMaxFeeler = 1;
    opts.nSendBufferMaxSize = 1 << 20;
    opts.nReceiveFloodSize = 1 << 20;
    connman.Init(opts);

    // 1. BindListenPort on loopback with ephemeral port 0 succeeds and reports the assigned port
    std::string strError;
    std::optional<uint16_t> boundPort{0};
    const CService loopbackZero(LookupNumeric("127.0.0.1", 0));
    BOOST_REQUIRE_MESSAGE(connman.TestBindListenPort(loopbackZero, strError, NetPermissionFlags::PF_NONE, boundPort),
                          strError);
    BOOST_REQUIRE(boundPort.has_value());
    BOOST_CHECK_GT(*boundPort, 0U);
    BOOST_CHECK_EQUAL(connman.ListenSocketCount(), 1U);

    // 2. BindListenPort rejects unsupported address family (onion CService has no sockaddr)
    std::optional<uint16_t> badPort{0};
    CNetAddr onionAddr;
    BOOST_REQUIRE(onionAddr.SetSpecial("pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion"));
    CService invalidSvc(onionAddr, 8555);
    BOOST_CHECK(!connman.TestBindListenPort(invalidSvc, strError, NetPermissionFlags::PF_NONE, badPort));
    BOOST_CHECK(!strError.empty());

    // 3. InitBinds with explicit loopback ephemeral bind succeeds
    BOOST_CHECK(connman.TestInitBinds({loopbackZero}, {}));
    BOOST_CHECK_EQUAL(connman.ListenSocketCount(), 2U);

    // 4. Connect a real loopback TCP client socket to *boundPort and run SocketHandler()
    //    to exercise SocketEvents, AcceptConnection, and socket receive/disconnect paths.
    const CService connectTarget(LookupNumeric("127.0.0.1", *boundPort));
    SOCKET clientSock = CreateSocket(connectTarget);
    BOOST_REQUIRE(clientSock != INVALID_SOCKET);
    struct sockaddr_storage ss;
    socklen_t ssLen = sizeof(ss);
    BOOST_REQUIRE(connectTarget.GetSockAddr(reinterpret_cast<struct sockaddr*>(&ss), &ssLen));
    // Non-blocking connect on loopback either succeeds immediately or returns EINPROGRESS
    const int connRc = ::connect(clientSock, reinterpret_cast<struct sockaddr*>(&ss), ssLen);
    BOOST_CHECK(connRc == 0 || WSAGetLastError() == WSAEINPROGRESS || WSAGetLastError() == WSAEWOULDBLOCK);

    // Run SocketHandler to accept the incoming loopback connection
    connman.TestSocketHandler();
    BOOST_CHECK_GE(connman.GetNodeCount(CConnman::CONNECTIONS_IN), 1U);

    // Send a few bytes and close client socket, then run SocketHandler again to exercise recv & EOF disconnect
    const char probe[] = "ping";
    (void)::send(clientSock, probe, sizeof(probe), MSG_NOSIGNAL);
    CloseSocket(clientSock);
    connman.TestSocketHandler();
    connman.TestDisconnectNodes();

    // 5. DumpAddresses writes peers.dat cleanly inside the test datadir, and Discover() runs without crashing
    connman.TestDumpAddresses();
    Discover();

    // 6. OpenNetworkConnection returns false immediately when interruptNet is set
    connman.TestInterrupt();
    const CAddress dummyAddr(LookupNumeric("198.51.100.1", 8555), NODE_NETWORK);
    BOOST_CHECK(!connman.OpenNetworkConnection(dummyAddr, false, nullptr, nullptr, ConnectionType::OUTBOUND_FULL_RELAY));
}

BOOST_AUTO_TEST_SUITE_END()
