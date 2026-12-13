// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#ifndef DEFI_NET_H
#define DEFI_NET_H

#include <addr_response_cache.h>
#include <addrdb.h>
#include <addrman.h>
#include <amount.h>
#include <bip324.h>
#include <bloom.h>
#include <compat.h>
#include <crypto/siphash.h>
#include <hash.h>
#include <i2p.h>
#include <limitedmap.h>
#include <netaddress.h>
#include <net_permissions.h>
#include <netgroup.h>
#include <policy/feerate.h>
#include <protocol.h>
#include <random.h>
#include <span.h>
#include <streams.h>
#include <sync.h>
#include <uint256.h>
#include <threadinterrupt.h>

#include <atomic>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <stdint.h>
#include <thread>
#include <tuple>
#include <memory>
#include <condition_variable>

#ifndef WIN32
#include <arpa/inet.h>
#endif


class CScheduler;
class CNode;
class Transport;

enum class TransportProtocolType : uint8_t {
    DETECTING, //!< peer could be v1 or v2
    V1,        //!< plaintext v1 transport
    V2,        //!< BIP324 encrypted v2 transport
};

std::string TransportTypeAsString(TransportProtocolType transport_type);
class BanMan;

/** Default for -whitelistrelay. */
static const bool DEFAULT_WHITELISTRELAY = true;
/** Default for -whitelistforcerelay. */
static const bool DEFAULT_WHITELISTFORCERELAY = false;

/** Time between pings automatically sent out for latency probing and keepalive (in seconds). */
static const int PING_INTERVAL = 2 * 60;
/** Time after which to disconnect, after waiting for a ping response (or inactivity). */
static const int TIMEOUT_INTERVAL = 20 * 60;
/** Run the feeler connection loop once every 2 minutes or 120 seconds. **/
static const int FEELER_INTERVAL = 120;
/** The maximum number of entries in an 'inv' protocol message */
static const unsigned int MAX_INV_SZ = 50000;
/** The maximum number of entries in a locator */
static const unsigned int MAX_LOCATOR_SZ = 101;
/** The maximum number of new addresses to accumulate before announcing. */
static const unsigned int MAX_ADDR_TO_SEND = 1000;
/** Maximum length of incoming protocol messages (no message over 4 MB is currently acceptable). */
static const unsigned int MAX_PROTOCOL_MESSAGE_LENGTH = 16 * 4 * 1000 * 1000;
/** Maximum length of the user agent string in `version` message */
static const unsigned int MAX_SUBVERSION_LENGTH = 256;
/** Maximum number of automatic outgoing nodes */
static const int MAX_OUTBOUND_CONNECTIONS = 8;
/** Default maximum number of automatic block-relay-only outgoing nodes (opt-in, disabled by default) */
static const int DEFAULT_MAX_OUTBOUND_BLOCK_RELAY = 0;
/** Default for -peeranchoring (opt-in, disabled by default on every network) */
static const bool DEFAULT_PEER_ANCHORING = false;
/**
 * Minimum delay (in seconds) before a failed connection attempt to an anchor
 * peer is retried.
 *
 * A failed attempt never removes the anchor peer from the configured set: the
 * anchor stays configured (and is reported by listanchorpeers) and is retried
 * with this backoff.
 */
static const int ANCHOR_RETRY_INTERVAL_SECONDS = 60;
/** Maximum number of addnode outgoing nodes */
static const int MAX_ADDNODE_CONNECTIONS = 8;
/** -listen default */
static const bool DEFAULT_LISTEN = true;
/** Default for -v2transport (opt-in in Stage S1). */
static const bool DEFAULT_V2_TRANSPORT = false;
/** -i2pacceptincoming default */
static const bool DEFAULT_I2P_ACCEPT_INCOMING = false;
/** The default port of an I2P SAM v3 bridge. */
static const int DEFAULT_I2P_SAM_PORT = 7656;
/** The maximum number of peer connections to maintain. */
static const unsigned int DEFAULT_MAX_PEER_CONNECTIONS = 125;
/** The default for -maxuploadtarget. 0 = Unlimited */
static const uint64_t DEFAULT_MAX_UPLOAD_TARGET = 0;
/** The default timeframe for -maxuploadtarget. 1 day. */
static const uint64_t MAX_UPLOAD_TIMEFRAME = 60 * 60 * 24;
/** Default for blocks only*/
static const bool DEFAULT_BLOCKSONLY = false;
/** -peertimeout default */
static const int64_t DEFAULT_PEER_CONNECT_TIMEOUT = 600; // old value 60 (for 1M block)

static const bool DEFAULT_FORCEDNSSEED = false;
static const size_t DEFAULT_MAXRECEIVEBUFFER = 20 * 5 * 1000;
static const size_t DEFAULT_MAXSENDBUFFER    = 16 * 1 * 1000;

typedef int64_t NodeId;

/**
 * Different types of connections to a peer. This enum encapsulates the
 * information we have available at the time of opening or accepting the
 * connection.
 */
enum class ConnectionType {
    /**
     * Inbound connections are those initiated by a peer.
     */
    INBOUND,

    /**
     * Outbound full-relay connections are initiated by us and relay blocks,
     * transactions, and addresses.
     */
    OUTBOUND_FULL_RELAY,

    /**
     * Manual connections are initiated by user configuration (-addnode,
     * -connect, or addnode RPC).
     */
    MANUAL,

    /**
     * Feeler connections are short-lived connections made to check that a node
     * is alive.
     */
    FEELER,

    /**
     * Block-relay-only outbound connections relay blocks and headers, but do
     * not relay transactions or addresses.
     */
    BLOCK_RELAY,

    /**
     * Addr-fetch connections are short-lived connections made to fetch
     * addresses (e.g. -seednode / one-shot).
     */
    ADDR_FETCH,
};

/** Convert ConnectionType enum to a string value */
std::string ConnectionTypeAsString(ConnectionType conn_type);

/**
 * Pure helper selecting the next automatic outbound connection type in
 * CConnman::ThreadOpenConnections().
 *
 * Priority:
 *  1. Full-relay slot available -> OUTBOUND_FULL_RELAY
 *  2. Block-relay-only slot available -> BLOCK_RELAY
 *  3. Extra full-relay peer requested (stale tip) -> OUTBOUND_FULL_RELAY
 *  4. Feeler due -> FEELER
 *  5. Otherwise -> std::nullopt
 */
std::optional<ConnectionType> SelectOutboundConnectionType(
    int nOutboundFullRelay,
    int nMaxOutboundFullRelay,
    int nOutboundBlockRelay,
    int nMaxOutboundBlockRelay,
    bool try_new_outbound,
    bool feeler_due);

struct AddedNodeInfo
{
    std::string strAddedNode;
    CService resolvedAddress;
    bool fConnected;
    bool fInbound;
};

class CNodeStats;
class CClientUIInterface;

struct CSerializedNetMsg
{
    CSerializedNetMsg() = default;
    CSerializedNetMsg(CSerializedNetMsg&&) = default;
    CSerializedNetMsg& operator=(CSerializedNetMsg&&) = default;
    // No copying, only moves.
    CSerializedNetMsg(const CSerializedNetMsg& msg) = delete;
    CSerializedNetMsg& operator=(const CSerializedNetMsg&) = delete;

    std::vector<unsigned char> data;
    std::string command;
};


class NetEventsInterface;
class CConnman
{
public:

    enum NumConnections {
        CONNECTIONS_NONE = 0,
        CONNECTIONS_IN = (1U << 0),
        CONNECTIONS_OUT = (1U << 1),
        CONNECTIONS_ALL = (CONNECTIONS_IN | CONNECTIONS_OUT),
    };

    struct Options
    {
        ServiceFlags nLocalServices = NODE_NONE;
        int nMaxConnections = 0;
        int nMaxOutboundFullRelay = 0;
        int nMaxOutboundBlockRelay = 0;
        int nMaxAddnode = 0;
        int nMaxFeeler = 0;
        int nBestHeight = 0;
        CClientUIInterface* uiInterface = nullptr;
        NetEventsInterface* m_msgproc = nullptr;
        BanMan* m_banman = nullptr;
        unsigned int nSendBufferMaxSize = 0;
        unsigned int nReceiveFloodSize = 0;
        uint64_t nMaxOutboundTimeframe = 0;
        uint64_t nMaxOutboundLimit = 0;
        int64_t m_peer_connect_timeout = DEFAULT_PEER_CONNECT_TIMEOUT;
        std::vector<std::string> vSeedNodes;
        std::vector<NetWhitelistPermissions> vWhitelistedRange;
        std::vector<NetWhitebindPermissions> vWhiteBinds;
        std::vector<CService> vBinds;
        bool m_use_addrman_outgoing = true;
        std::vector<std::string> m_specified_outgoing;
        std::vector<std::string> m_added_nodes;
        //! The I2P SAM v3 bridge (empty if the I2P transport is not used).
        CService m_i2p_sam;
        //! Whether to accept inbound I2P connections through the SAM bridge.
        bool m_i2p_accept_incoming = false;
        //! The file the I2P private key is stored in.
        fs::path m_i2p_private_key_path;
        //! Whether to use BIP324 v2 transport by default (opt-in via -v2transport).
        bool m_use_v2transport = false;
        //! Whether peer anchoring (block-relay anchor peers) is enabled.
        bool m_peer_anchoring = false;
    };

    void Init(const Options& connOptions) {
        nLocalServices = connOptions.nLocalServices;
        nMaxConnections = connOptions.nMaxConnections;
        nMaxOutboundFullRelay = std::min(connOptions.nMaxOutboundFullRelay, connOptions.nMaxConnections);
        nMaxFeeler = connOptions.nMaxFeeler;
        nMaxOutboundBlockRelay = std::min(connOptions.nMaxOutboundBlockRelay, std::max(0, connOptions.nMaxConnections - nMaxOutboundFullRelay - nMaxFeeler));
        m_use_addrman_outgoing = connOptions.m_use_addrman_outgoing;
        nMaxAddnode = connOptions.nMaxAddnode;
        nBestHeight = connOptions.nBestHeight;
        clientInterface = connOptions.uiInterface;
        m_banman = connOptions.m_banman;
        m_msgproc = connOptions.m_msgproc;
        nSendBufferMaxSize = connOptions.nSendBufferMaxSize;
        nReceiveFloodSize = connOptions.nReceiveFloodSize;
        m_peer_connect_timeout = connOptions.m_peer_connect_timeout;
        m_use_v2transport = connOptions.m_use_v2transport;
        m_peer_anchoring = connOptions.m_peer_anchoring;
        {
            LOCK(cs_totalBytesSent);
            nMaxOutboundTimeframe = connOptions.nMaxOutboundTimeframe;
            nMaxOutboundLimit = connOptions.nMaxOutboundLimit;
        }
        vWhitelistedRange = connOptions.vWhitelistedRange;
        {
            LOCK(cs_vAddedNodes);
            vAddedNodes = connOptions.m_added_nodes;
        }
    }

    CConnman(uint64_t seed0, uint64_t seed1, std::shared_ptr<const NetgroupManager> netgroupman = DefaultNetgroupManager());
    ~CConnman();
    bool Start(CScheduler& scheduler, const Options& options);

    // TODO: Remove NO_THREAD_SAFETY_ANALYSIS. Lock cs_vNodes before reading the variable vNodes.
    //
    // When removing NO_THREAD_SAFETY_ANALYSIS be aware of the following lock order requirements:
    // * CheckForStaleTipAndEvictPeers locks cs_main before indirectly calling GetExtraOutboundCount
    //   which locks cs_vNodes.
    // * ProcessMessage locks cs_main and g_cs_orphans before indirectly calling ForEachNode which
    //   locks cs_vNodes.
    //
    // Thus the implicit locking order requirement is: (1) cs_main, (2) g_cs_orphans, (3) cs_vNodes.
    void Stop() NO_THREAD_SAFETY_ANALYSIS;

    void Interrupt();
    bool GetNetworkActive() const { return fNetworkActive; };
    bool GetUseAddrmanOutgoing() const { return m_use_addrman_outgoing; };
    bool UseV2Transport() const { return m_use_v2transport; };
    int GetMaxOutboundFullRelay() const { return nMaxOutboundFullRelay; };
    int GetMaxOutboundBlockRelay() const { return nMaxOutboundBlockRelay; };
    int GetMaxInbound() const { return std::max(0, nMaxConnections - (nMaxOutboundFullRelay + nMaxOutboundBlockRelay + nMaxFeeler)); };
    void SetNetworkActive(bool active);
    /**
     * Open an outbound connection.
     *
     * @param[in] addrConnect The address to connect to.
     * @param[in] fCountFailure Whether a failure should be counted against the address.
     * @param[in] grantOutbound Optional semaphore grant for the outbound slot.
     * @param[in] strDest Optional destination name. When set, the address is
     *                    treated as explicitly requested by the operator (e.g.
     *                    anchor peers) and the "is this a local address" check
     *                    is skipped.
     * @param[in] conn_type The type of the connection.
     * @param[in] use_v2transport Whether to use the BIP324 v2 transport.
     * @param[in] is_anchor_peer Whether the connection targets an operator-configured anchor peer.
     * @return true if the connection was initiated, false otherwise.
     */
    bool OpenNetworkConnection(const CAddress& addrConnect, bool fCountFailure, CSemaphoreGrant *grantOutbound = nullptr, const char *strDest = nullptr, ConnectionType conn_type = ConnectionType::OUTBOUND_FULL_RELAY, std::optional<bool> use_v2transport = std::nullopt, bool is_anchor_peer = false);
    bool AddConnection(const std::string& address, ConnectionType conn_type, bool use_v2transport);
    bool CheckIncomingNonce(uint64_t nonce);

    bool ForNode(NodeId id, std::function<bool(CNode* pnode)> func);

    void PushMessage(CNode* pnode, CSerializedNetMsg&& msg);

    template<typename Callable>
    void ForEachNode(Callable&& func)
    {
        LOCK(cs_vNodes);
        for (auto&& node : vNodes) {
            if (NodeFullyConnected(node))
                func(node);
        }
    };

    template<typename Callable>
    void ForEachNode(Callable&& func) const
    {
        LOCK(cs_vNodes);
        for (auto&& node : vNodes) {
            if (NodeFullyConnected(node))
                func(node);
        }
    };

    template<typename Callable, typename CallableAfter>
    void ForEachNodeThen(Callable&& pre, CallableAfter&& post)
    {
        LOCK(cs_vNodes);
        for (auto&& node : vNodes) {
            if (NodeFullyConnected(node))
                pre(node);
        }
        post();
    };

    template<typename Callable, typename CallableAfter>
    void ForEachNodeThen(Callable&& pre, CallableAfter&& post) const
    {
        LOCK(cs_vNodes);
        for (auto&& node : vNodes) {
            if (NodeFullyConnected(node))
                pre(node);
        }
        post();
    };

    // Addrman functions
    size_t GetAddressCount() const;
    void SetServices(const CService &addr, ServiceFlags nServices);
    void MarkAddressGood(const CAddress& addr);
    void AddNewAddresses(const std::vector<CAddress>& vAddr, const CAddress& addrFrom, int64_t nTimePenalty = 0);
    /**
     * Return a fresh (uncached) sample of the known addresses.
     *
     * This is the "unsafe" variant: it is not served from the "getaddr"
     * response cache and therefore leaks the current state of the address
     * manager to the caller. It is used by the RPC interface, whose output is
     * unchanged by the introduction of the response cache.
     */
    std::vector<CAddress> GetAddressesUnsafe(std::optional<Network> network = std::nullopt, size_t max_addresses = ADDRMAN_GETADDR_MAX, size_t max_pct = ADDRMAN_GETADDR_MAX_PCT);
    /**
     * Return the (cached) response to a "getaddr" request of `requestor`.
     *
     * The response is cached per (requester netclass, local listening socket)
     * to prevent an attacker from scraping the address manager by reconnecting
     * repeatedly.
     */
    std::vector<CAddress> GetAddresses(CNode& requestor);
    //! Return the number of known addresses per network class.
    std::map<enum Network, int64_t> GetAddressCountsByNetwork() const;

    // This allows temporarily exceeding nMaxOutbound, with the goal of finding
    // a peer that is better than all our current peers.
    void SetTryNewOutboundPeer(bool flag);
    bool GetTryNewOutboundPeer();

    // Return the number of outbound peers we have in excess of our target (eg,
    // if we previously called SetTryNewOutboundPeer(true), and have since set
    // to false, we may have extra peers that we wish to disconnect). This may
    // return a value less than (num_outbound_connections - num_outbound_slots)
    // in cases where some outbound connections are not yet fully connected, or
    // not yet fully disconnected.
    int GetExtraOutboundCount();

    bool AddNode(const std::string& node);
    bool RemoveAddedNode(const std::string& node);
    std::vector<AddedNodeInfo> GetAddedNodeInfo();

    size_t GetNodeCount(NumConnections num);
    void GetNodeStats(std::vector<CNodeStats>& vstats);

    /**
     * The netgroup manager that is used for the bucketing of the addresses
     * and for the diversity of the outbound connections.
     */
    const std::shared_ptr<const NetgroupManager>& GetNetgroupManager() const { return m_netgroupman; }
    bool DisconnectNode(const std::string& node);
    bool DisconnectNode(const CSubNet& subnet);
    bool DisconnectNode(const CNetAddr& addr);
    bool DisconnectNode(NodeId id);

    ServiceFlags GetLocalServices() const;

    //!set the max outbound target in bytes
    void SetMaxOutboundTarget(uint64_t limit);
    uint64_t GetMaxOutboundTarget();

    //!set the timeframe for the max outbound target
    void SetMaxOutboundTimeframe(uint64_t timeframe);
    uint64_t GetMaxOutboundTimeframe();

    //! check if the outbound target is reached
    //! if param historicalBlockServingLimit is set true, the function will
    //! response true if the limit for serving historical blocks has been reached
    bool OutboundTargetReached(bool historicalBlockServingLimit);

    //! response the bytes left in the current max outbound cycle
    //! in case of no limit, it will always response 0
    uint64_t GetOutboundTargetBytesLeft();

    //! response the time in second left in the current max outbound cycle
    //! in case of no limit, it will always response 0
    uint64_t GetMaxOutboundTimeLeftInCycle();

    uint64_t GetTotalBytesRecv();
    uint64_t GetTotalBytesSent();

    void SetBestHeight(int height);
    int GetBestHeight() const;

    /** Get a unique deterministic randomizer. */
    CSipHasher GetDeterministicRandomizer(uint64_t id) const;

    unsigned int GetReceiveFloodSize() const;

    //! Whether peer anchoring (block-relay anchor peers) is enabled for this node.
    bool GetPeerAnchoring() const { return m_peer_anchoring; }

    //! Replace the set of operator-configured anchor peers.
    void SetAnchorPeers(const std::vector<CAddress>& anchors);

    //! Return the set of operator-configured anchor peers.
    std::vector<CAddress> GetAnchorPeers() const;

    //! Whether at least one anchor peer is configured.
    bool HasAnchorPeers() const;

    /**
     * Add an anchor peer.
     * @return false if the address is invalid, already configured or the maximum
     *         number of anchor peers (MAX_BLOCK_RELAY_ONLY_ANCHORS) is reached.
     */
    bool AddAnchorPeer(const CAddress& addr);

    /**
     * Remove an anchor peer.
     * @return false if the address was not configured as an anchor peer.
     */
    bool RemoveAnchorPeer(const CAddress& addr);

    //! Whether the given address is a configured anchor peer.
    bool IsAnchorPeer(const CAddress& addr) const;

    /**
     * Record a failed connection attempt to an anchor peer.
     *
     * The anchor peer stays configured and eligible, but the next connection
     * attempt to it is delayed by ANCHOR_RETRY_INTERVAL_SECONDS.
     */
    void MarkAnchorAttemptFailed(const CAddress& addr);

    /**
     * The point in time (unix time) at which the next connection attempt to the
     * given anchor peer is allowed. Zero if no retry backoff is active.
     */
    int64_t GetNextAnchorAttempt(const CAddress& addr) const;

    //! Clear the retry backoff of an anchor peer.
    void ClearAnchorBackoff(const CAddress& addr);

    /**
     * Return the next anchor peer eligible for a block-relay-only connection attempt.
     *
     * The configured anchor peers are visited in a round-robin fashion. Every
     * configured anchor peer is examined at most once per call, therefore the
     * selection always terminates and returns an invalid address when no
     * anchor peer is eligible (e.g. all of them are banned, already connected
     * or inside their retry backoff).
     */
    CAddress SelectNextAnchorPeer();

    void WakeMessageHandler();

    /** Attempts to obfuscate tx time through exponentially distributed emitting.
        Works assuming that a single interval is used.
        Variable intervals will result in privacy decrease.
    */
    int64_t PoissonNextSendInbound(int64_t now, int average_interval_seconds);

private:
    struct ListenSocket {
    public:
        SOCKET socket;
        inline void AddSocketPermissionFlags(NetPermissionFlags& flags) const { NetPermissions::AddFlag(flags, m_permissions); }
        ListenSocket(SOCKET socket_, NetPermissionFlags permissions_) : socket(socket_), m_permissions(permissions_) {}
    private:
        NetPermissionFlags m_permissions;
    };

    bool BindListenPort(const CService& bindAddr, std::string& strError, NetPermissionFlags permissions, std::optional<uint16_t> &actualBoundPort);
    bool Bind(const CService& addr, unsigned int flags, NetPermissionFlags permissions, std::optional<uint16_t> &actualBoundPort);
    bool InitBinds(const std::vector<CService>& binds, const std::vector<NetWhitebindPermissions>& whiteBinds);
    void ThreadOpenAddedConnections();
    void AddOneShot(const std::string& strDest);
    void ProcessOneShot();
    void ThreadOpenConnections(std::vector<std::string> connect);
    //! Log (once per state) why an anchor peer is currently not eligible.
    void ReportAnchorSkipped(const CAddress& addr, const std::string& reason);
    void ThreadMessageHandler();
    void AcceptConnection(const ListenSocket& hListenSocket);
    void DisconnectNodes();
    void NotifyNumConnectionsChanged();
    void InactivityCheck(CNode *pnode);
    bool GenerateSelectSet(std::set<SOCKET> &recv_set, std::set<SOCKET> &send_set, std::set<SOCKET> &error_set);
    void SocketEvents(std::set<SOCKET> &recv_set, std::set<SOCKET> &send_set, std::set<SOCKET> &error_set);
    void SocketHandler();
    void ThreadSocketHandler();
    void ThreadDNSAddressSeed();
    void ThreadI2PAcceptIncoming();
    void AcceptI2PConnection(i2p::Connection& conn);

    uint64_t CalculateKeyedNetGroup(const CAddress& ad) const;

    CNode* FindNode(const CNetAddr& ip);
    CNode* FindNode(const CSubNet& subNet);
    CNode* FindNode(const std::string& addrName);
    CNode* FindNode(const CService& addr);

    bool AttemptToEvictConnection();
    CNode* ConnectNode(CAddress addrConnect, const char *pszDest, bool fCountFailure, ConnectionType conn_type, bool use_v2transport = false);
    void AddWhitelistPermissionFlags(NetPermissionFlags& flags, const CNetAddr &addr) const;

    void DeleteNode(CNode* pnode);

    NodeId GetNewNodeId();

    size_t SocketSendData(CNode *pnode) const;
    void DumpAddresses();

    // Network stats
    void RecordBytesRecv(uint64_t bytes);
    void RecordBytesSent(uint64_t bytes);

    // Whether the node should be passed out in ForEach* callbacks
    static bool NodeFullyConnected(const CNode* pnode);

    // Network usage totals
    CCriticalSection cs_totalBytesRecv;
    CCriticalSection cs_totalBytesSent;
    uint64_t nTotalBytesRecv GUARDED_BY(cs_totalBytesRecv){0};
    uint64_t nTotalBytesSent GUARDED_BY(cs_totalBytesSent){0};

    // outbound limit & stats
    uint64_t nMaxOutboundTotalBytesSentInCycle GUARDED_BY(cs_totalBytesSent){0};
    uint64_t nMaxOutboundCycleStartTime GUARDED_BY(cs_totalBytesSent){0};
    uint64_t nMaxOutboundLimit GUARDED_BY(cs_totalBytesSent);
    uint64_t nMaxOutboundTimeframe GUARDED_BY(cs_totalBytesSent);

    // P2P timeout in seconds
    int64_t m_peer_connect_timeout;

    // Whitelisted ranges. Any node connecting from these is automatically
    // whitelisted (as well as those connecting to whitelisted binds).
    std::vector<NetWhitelistPermissions> vWhitelistedRange;

    unsigned int nSendBufferMaxSize{0};
    unsigned int nReceiveFloodSize{0};

    std::vector<ListenSocket> vhListenSocket;
    std::atomic<bool> fNetworkActive{true};
    bool fAddressesInitialized{false};
    /**
     * The netgroup manager that is used for the bucketing of the addresses
     * and for the diversity of the outbound connections.
     *
     * It has to be declared before the address manager, which uses it.
     */
    std::shared_ptr<const NetgroupManager> m_netgroupman;
    CAddrMan addrman;
    std::deque<std::string> vOneShots GUARDED_BY(cs_vOneShots);
    CCriticalSection cs_vOneShots;
    std::vector<std::string> vAddedNodes GUARDED_BY(cs_vAddedNodes);
    CCriticalSection cs_vAddedNodes;
    std::vector<CNode*> vNodes GUARDED_BY(cs_vNodes);
    std::list<CNode*> vNodesDisconnected;
    mutable CCriticalSection cs_vNodes;
    std::atomic<NodeId> nLastNodeId{0};
    unsigned int nPrevNodeCount{0};

    /** Services this instance offers */
    ServiceFlags nLocalServices;

    std::unique_ptr<CSemaphore> semOutbound;
    std::unique_ptr<CSemaphore> semAddnode;
    int nMaxConnections;
    int nMaxOutboundFullRelay;
    int nMaxOutboundBlockRelay;
    int nMaxAddnode;
    int nMaxFeeler;
    bool m_use_addrman_outgoing;
    bool m_use_v2transport{false};
    bool m_peer_anchoring{false};
    //! Operator-configured anchor peers (block-relay anchors).
    std::vector<CAddress> m_anchors GUARDED_BY(cs_anchors);
    /**
     * Point in time (unix time) at which the next connection attempt to an
     * anchor peer is allowed. Only contains anchors with an active backoff.
     */
    std::map<std::string, int64_t> m_anchor_next_attempt GUARDED_BY(cs_anchors);
    //! Round-robin cursor over m_anchors.
    size_t m_anchor_index{0};
    /**
     * Anchor peers whose current skip reason has already been logged. It is
     * used to report a skipped anchor peer (banned, already connected, ...)
     * once instead of on every selection round.
     */
    std::set<std::string> m_anchor_skip_reported GUARDED_BY(cs_anchors);
    mutable CCriticalSection cs_anchors;
    struct ReconnectionInfo {
        CAddress addr;
        std::string addr_name;
        ConnectionType conn_type;
    };
    std::list<ReconnectionInfo> m_reconnections GUARDED_BY(cs_vNodes);
    std::unique_ptr<Transport> CreateNodeTransport(NodeId id, bool inbound, bool use_v2transport) const;
    std::atomic<int> nBestHeight;
    CClientUIInterface* clientInterface;
    NetEventsInterface* m_msgproc;
    BanMan* m_banman;

    /** SipHasher seeds for deterministic randomness */
    const uint64_t nSeed0, nSeed1;

    /**
     * Cache for the responses to "getaddr" messages.
     *
     * Addr responses stored in different caches per (network, local socket)
     * prevent cross-network node identification. The used memory equals to
     * 1000 CAddress records per distinct network we have/had an inbound peer
     * from, plus one such amount per additional local socket.
     */
    CAddrResponseCache m_addr_response_cache;

    /** flag for waking the message processor. */
    bool fMsgProcWake;

    std::condition_variable condMsgProc;
    Mutex mutexMsgProc;
    std::atomic<bool> flagInterruptMsgProc{false};

    CThreadInterrupt interruptNet;

    std::thread threadDNSAddressSeed;
    std::thread threadSocketHandler;
    std::thread threadOpenAddedConnections;
    std::thread threadOpenConnections;
    std::thread threadMessageHandler;
    std::thread threadI2PAcceptIncoming;

    /**
     * The I2P SAM v3 session (if the I2P transport is used).
     *
     * The session is created lazily (on the first I2P connection attempt) and
     * re-created after a failure. It is guarded by its own mutex.
     */
    std::unique_ptr<i2p::sam::Session> m_i2p_sam_session;

    /** flag for deciding to connect to an extra outbound peer,
     *  in excess of nMaxOutbound
     *  This takes the place of a feeler connection */
    std::atomic_bool m_try_another_outbound_peer;

    std::atomic<int64_t> m_next_send_inv_to_incoming{0};

    friend struct CConnmanTest;
};
extern std::unique_ptr<CConnman> g_connman;
extern std::unique_ptr<BanMan> g_banman;
void Discover();
unsigned short GetListenPort();

struct CombinerAll
{
    typedef bool result_type;

    template<typename I>
    bool operator()(I first, I last) const
    {
        while (first != last) {
            if (!(*first)) return false;
            ++first;
        }
        return true;
    }
};

/**
 * Interface for message handling
 */
class NetEventsInterface
{
public:
    virtual bool ProcessMessages(CNode* pnode, std::atomic<bool>& interrupt) = 0;
    virtual bool SendMessages(CNode* pnode) = 0;
    virtual void InitializeNode(CNode* pnode) = 0;
    virtual void FinalizeNode(NodeId id, bool& update_connection_time) = 0;

protected:
    /**
     * Protected destructor so that instances can only be deleted by derived classes.
     * If that restriction is no longer desired, this should be made public and virtual.
     */
    ~NetEventsInterface() = default;
};

enum
{
    LOCAL_NONE,   // unknown
    LOCAL_IF,     // address a local interface listens on
    LOCAL_BIND,   // address explicit bound to
    LOCAL_MAPPED, // address reported by PCP/NAT-PMP
    LOCAL_MANUAL, // address explicitly specified (-externalip=)

    LOCAL_MAX
};

bool IsPeerAddrLocalGood(CNode *pnode);
void AdvertiseLocal(CNode *pnode);

/**
 * Announce the local privacy network services (the Tor v3 onion services and
 * the I2P destinations that the node knows about) to a peer.
 *
 * The services have no representation in the legacy (pre-BIP155) wire
 * format, so they only reach the peers that announced the support for the
 * BIP155 address relay with a "sendaddrv2" message.
 */
void AdvertiseLocalPrivacy(CNode *pnode);

/**
 * Mark a network as reachable or unreachable (no automatic connects to it)
 * @note Networks are reachable by default
 */
void SetReachable(enum Network net, bool reachable);
/** @returns true if the network is reachable, false otherwise */
bool IsReachable(enum Network net);
/** @returns true if the address is in a reachable network, false otherwise */
bool IsReachable(const CNetAddr& addr);

bool AddLocal(const CService& addr, int nScore = LOCAL_NONE);
bool AddLocal(const CNetAddr& addr, int nScore = LOCAL_NONE);
void RemoveLocal(const CService& addr);
bool SeenLocal(const CService& addr);
bool IsLocal(const CService& addr);
bool GetLocal(CService &addr, const CNetAddr *paddrPeer = nullptr);
CAddress GetLocalAddress(const CNetAddr *paddrPeer, ServiceFlags nLocalServices);


extern bool fDiscover;
extern bool fListen;
extern bool g_relay_txes;

/** Subversion as sent to the P2P network in `version` messages */
extern std::string strSubVersion;


struct LocalServiceInfo {
    int nScore;
    int nPort;
};

extern CCriticalSection cs_mapLocalHost;
extern std::map<CNetAddr, LocalServiceInfo> mapLocalHost GUARDED_BY(cs_mapLocalHost);

extern const std::string NET_MESSAGE_COMMAND_OTHER;
typedef std::map<std::string, uint64_t> mapMsgCmdSize; //command, total bytes

class CNodeStats
{
public:
    NodeId nodeid;
    ServiceFlags nServices;
    bool fRelayTxes;
    int64_t nLastSend;
    int64_t nLastRecv;
    int64_t nTimeConnected;
    int64_t nTimeOffset;
    std::string addrName;
    int nVersion;
    std::string cleanSubVer;
    bool fInbound;
    ConnectionType m_conn_type{ConnectionType::INBOUND};
    // Whether we selected the peer as (compact blocks) high-bandwidth peer
    bool m_bip152_highbandwidth_to{false};
    // Whether the peer selected us as (compact blocks) high-bandwidth peer
    bool m_bip152_highbandwidth_from{false};
    // Whether the peer announced its support for the BIP155 address relay
    // with a "sendaddrv2" message
    bool m_wants_addrv2{false};
    bool m_manual_connection;
    //! Whether the connection was opened towards an operator-configured anchor peer
    bool m_is_anchor_peer{false};
    int nStartingHeight;
    uint64_t nSendBytes;
    mapMsgCmdSize mapSendBytesPerMsgCmd;
    uint64_t nRecvBytes;
    mapMsgCmdSize mapRecvBytesPerMsgCmd;
    NetPermissionFlags m_permissionFlags;
    bool m_legacyWhitelisted;
    double dPingTime;
    double dPingWait;
    double dMinPing;
    CAmount minFeeFilter;
    // Our address, as reported by the peer
    std::string addrLocal;
    // Address of this peer
    CAddress addr;
    // Bind address of our side of the connection
    CAddress addrBind;
    uint64_t nProcessedAddrs;
    uint64_t nRatelimitedAddrs;
    TransportProtocolType m_transport_type{TransportProtocolType::V1};
    std::string m_session_id;
};




class CNetMessage {
public:
    CDataStream m_recv;          //!< received message data
    int64_t m_time{0};           //!< time (in microseconds) of message receipt
    uint32_t m_message_size{0};  //!< size of the payload
    uint32_t m_raw_message_size{0}; //!< used wire size of the message (including header/overhead)
    std::string m_type;          //!< message command/type

    explicit CNetMessage(CDataStream&& recv_in) : m_recv(std::move(recv_in)) {}

    void SetVersion(int nVersionIn)
    {
        m_recv.SetVersion(nVersionIn);
    }
};

/** The Transport converts one connection's sent messages to wire bytes, and received bytes back. */
class Transport {
public:
    virtual ~Transport() = default;

    struct Info
    {
        TransportProtocolType transport_type;
        std::optional<uint256> session_id;
    };

    virtual Info GetInfo() const noexcept = 0;

    virtual bool ReceivedMessageComplete() const = 0;
    virtual bool ReceivedBytes(std::span<const uint8_t>& msg_bytes) = 0;
    virtual CNetMessage GetReceivedMessage(int64_t time, bool& reject_message) = 0;

    virtual bool SetMessageToSend(CSerializedNetMsg& msg) noexcept = 0;

    using BytesToSend = std::tuple<
        std::span<const uint8_t> /*to_send*/,
        bool /*more*/,
        const std::string& /*m_type*/
    >;

    virtual BytesToSend GetBytesToSend(bool have_next_message) const noexcept = 0;
    virtual void MarkBytesSent(size_t bytes_sent) noexcept = 0;
    virtual size_t GetSendMemoryUsage() const noexcept = 0;
    virtual bool ShouldReconnectV1() const noexcept = 0;
};

class V1Transport final : public Transport
{
private:
    const CMessageHeader::MessageStartChars m_magic_bytes;
    const NodeId m_node_id;
    mutable CCriticalSection m_recv_mutex;
    mutable CHash256 hasher GUARDED_BY(m_recv_mutex);
    mutable uint256 data_hash GUARDED_BY(m_recv_mutex);
    bool in_data GUARDED_BY(m_recv_mutex);
    CDataStream hdrbuf GUARDED_BY(m_recv_mutex);
    CMessageHeader hdr GUARDED_BY(m_recv_mutex);
    CDataStream vRecv GUARDED_BY(m_recv_mutex);
    unsigned int nHdrPos GUARDED_BY(m_recv_mutex);
    unsigned int nDataPos GUARDED_BY(m_recv_mutex);

    const uint256& GetMessageHash() const EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);
    int readHeader(std::span<const uint8_t> msg_bytes) EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);
    int readData(std::span<const uint8_t> msg_bytes) EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);

    void Reset() EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex) {
        AssertLockHeld(m_recv_mutex);
        vRecv.clear();
        hdrbuf.clear();
        hdrbuf.resize(CMessageHeader::HEADER_SIZE);
        in_data = false;
        nHdrPos = 0;
        nDataPos = 0;
        data_hash.SetNull();
        hasher.Reset();
    }

    bool CompleteInternal() const noexcept EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex)
    {
        AssertLockHeld(m_recv_mutex);
        if (!in_data) return false;
        return hdr.nMessageSize == nDataPos;
    }

    mutable CCriticalSection m_send_mutex;
    std::vector<uint8_t> m_header_to_send GUARDED_BY(m_send_mutex);
    CSerializedNetMsg m_message_to_send GUARDED_BY(m_send_mutex);
    bool m_sending_header GUARDED_BY(m_send_mutex) {false};
    size_t m_bytes_sent GUARDED_BY(m_send_mutex) {0};

public:
    explicit V1Transport(NodeId node_id) noexcept;

    bool ReceivedMessageComplete() const override
    {
        LOCK(m_recv_mutex);
        return CompleteInternal();
    }

    Info GetInfo() const noexcept override;

    bool ReceivedBytes(std::span<const uint8_t>& msg_bytes) override
    {
        LOCK(m_recv_mutex);
        int ret = in_data ? readData(msg_bytes) : readHeader(msg_bytes);
        if (ret < 0) {
            Reset();
        } else {
            msg_bytes = msg_bytes.subspan(ret);
        }
        return ret >= 0;
    }

    CNetMessage GetReceivedMessage(int64_t time, bool& reject_message) override;
    bool SetMessageToSend(CSerializedNetMsg& msg) noexcept override;
    BytesToSend GetBytesToSend(bool have_next_message) const noexcept override;
    void MarkBytesSent(size_t bytes_sent) noexcept override;
    size_t GetSendMemoryUsage() const noexcept override;
    bool ShouldReconnectV1() const noexcept override { return false; }
};

class V2Transport final : public Transport
{
private:
    static constexpr std::array<std::byte, 0> VERSION_CONTENTS = {};
    static constexpr size_t V1_PREFIX_LEN = 16;

    enum class RecvState : uint8_t {
        KEY_MAYBE_V1,
        KEY,
        GARB_GARBTERM,
        VERSION,
        APP,
        APP_READY,
        V1,
    };

    enum class SendState : uint8_t {
        MAYBE_V1,
        AWAITING_KEY,
        READY,
        V1,
    };

    BIP324Cipher m_cipher;
    const bool m_initiating;
    const NodeId m_nodeid;
    V1Transport m_v1_fallback;

    mutable CCriticalSection m_recv_mutex;
    uint32_t m_recv_len GUARDED_BY(m_recv_mutex) {0};
    std::vector<uint8_t> m_recv_buffer GUARDED_BY(m_recv_mutex);
    std::vector<uint8_t> m_recv_aad GUARDED_BY(m_recv_mutex);
    std::vector<uint8_t> m_recv_decode_buffer GUARDED_BY(m_recv_mutex);
    RecvState m_recv_state GUARDED_BY(m_recv_mutex);

    mutable CCriticalSection m_send_mutex;
    std::vector<uint8_t> m_send_buffer GUARDED_BY(m_send_mutex);
    uint32_t m_send_pos GUARDED_BY(m_send_mutex) {0};
    std::vector<uint8_t> m_send_garbage GUARDED_BY(m_send_mutex);
    std::string m_send_type GUARDED_BY(m_send_mutex);
    bool m_sent_v1_header_worth GUARDED_BY(m_send_mutex) {false};
    SendState m_send_state GUARDED_BY(m_send_mutex);

    void SetReceiveState(RecvState recv_state) noexcept EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);
    void SetSendState(SendState send_state) noexcept EXCLUSIVE_LOCKS_REQUIRED(m_send_mutex);
    void StartSendingHandshake() noexcept EXCLUSIVE_LOCKS_REQUIRED(m_send_mutex);
    size_t GetMaxBytesToProcess() noexcept EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);
    void ProcessReceivedMaybeV1Bytes() noexcept EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);
    bool ProcessReceivedKeyBytes() noexcept EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);
    bool ProcessReceivedGarbageBytes() noexcept EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);
    bool ProcessReceivedPacketBytes() noexcept EXCLUSIVE_LOCKS_REQUIRED(m_recv_mutex);

public:
    static constexpr size_t MAX_GARBAGE_LEN = 4095;
    static constexpr size_t MAX_V2_CONTENTS_LEN = (1U << 24) - 1;

    V2Transport(NodeId nodeid, bool initiating) noexcept;
    V2Transport(NodeId nodeid, bool initiating, const CKey& key, std::span<const std::byte> ent32, std::vector<uint8_t> garbage) noexcept;

    Info GetInfo() const noexcept override;
    bool ReceivedMessageComplete() const noexcept override;
    bool ReceivedBytes(std::span<const uint8_t>& msg_bytes) noexcept override;
    CNetMessage GetReceivedMessage(int64_t time, bool& reject_message) noexcept override;
    bool SetMessageToSend(CSerializedNetMsg& msg) noexcept override;
    BytesToSend GetBytesToSend(bool have_next_message) const noexcept override;
    void MarkBytesSent(size_t bytes_sent) noexcept override;
    size_t GetSendMemoryUsage() const noexcept override;
    bool ShouldReconnectV1() const noexcept override;

    static std::optional<std::string> GetMessageType(std::span<const uint8_t>& contents) noexcept;
};


/** Information about a peer */
class CNode
{
    friend class CConnman;
public:
    // socket
    std::atomic<ServiceFlags> nServices{NODE_NONE};
    SOCKET hSocket GUARDED_BY(cs_hSocket);
    size_t nSendSize{0}; // total size of all vSendMsg entries
    uint64_t nSendBytes GUARDED_BY(cs_vSend){0};
    std::deque<CSerializedNetMsg> vSendMsg GUARDED_BY(cs_vSend);
    std::unique_ptr<Transport> m_transport;
    CCriticalSection cs_vSend;
    CCriticalSection cs_hSocket;
    CCriticalSection cs_vRecv;

    CCriticalSection cs_vProcessMsg;
    std::list<CNetMessage> vProcessMsg GUARDED_BY(cs_vProcessMsg);
    size_t nProcessQueueSize{0};

    CCriticalSection cs_sendProcessing;

    std::deque<CInv> vRecvGetData;
    uint64_t nRecvBytes GUARDED_BY(cs_vRecv){0};
    std::atomic<int> nRecvVersion{INIT_PROTO_VERSION};

    std::atomic<int64_t> nLastSend{0};
    std::atomic<int64_t> nLastRecv{0};
    const int64_t nTimeConnected;
    std::atomic<int64_t> nTimeOffset{0};
    // Address of this peer
    const CAddress addr;
    // Bind address of our side of the connection
    const CAddress addrBind;
    std::atomic<int> nVersion{0};
    RecursiveMutex cs_SubVer;
    /**
     * cleanSubVer is a sanitized string of the user agent byte array we read
     * from the wire. This cleaned string can safely be logged or displayed.
     */
    std::string cleanSubVer GUARDED_BY(cs_SubVer){};
    bool m_prefer_evict{false}; // This peer is preferred for eviction.
    bool HasPermission(NetPermissionFlags permission) const {
        return NetPermissions::HasFlag(m_permissionFlags, permission);
    }
    // This boolean is unusued in actual processing, only present for backward compatibility at RPC/QT level
    bool m_legacyWhitelisted{false};
    bool fFeeler{false}; // If true this node is being used as a short lived feeler.
    bool fOneShot{false};
    bool m_manual_connection{false};
    //! True if this connection was opened towards an operator-configured anchor peer.
    bool m_is_anchor_peer{false};
    //! Whether the peer is an operator-configured anchor peer.
    bool IsAnchorPeer() const { return m_is_anchor_peer; }
    bool fClient{false}; // set by version message
    bool m_limited_node{false}; //after BIP159, set by version message
    const bool fInbound;
    const ConnectionType m_conn_type;
    bool IsFullOutboundConn() const { return m_conn_type == ConnectionType::OUTBOUND_FULL_RELAY; }
    bool IsBlockOnlyConn() const { return m_conn_type == ConnectionType::BLOCK_RELAY; }
    bool IsInboundConn() const { return m_conn_type == ConnectionType::INBOUND; }
    bool IsManualConn() const { return m_conn_type == ConnectionType::MANUAL; }
    bool IsFeelerConn() const { return m_conn_type == ConnectionType::FEELER; }
    bool IsAddrFetchConn() const { return m_conn_type == ConnectionType::ADDR_FETCH; }
    std::atomic_bool fSuccessfullyConnected{false};
    // Setting fDisconnect to true will cause the node to be disconnected the
    // next time DisconnectNodes() runs
    std::atomic_bool fDisconnect{false};
    // We use fRelayTxes for two purposes -
    // a) it allows us to not relay tx invs before receiving the peer's version message
    // b) the peer may tell us in its version message that we should not relay tx invs
    //    unless it loads a bloom filter.
    bool fRelayTxes GUARDED_BY(cs_filter){false};
    bool fSentAddr{false};
    CSemaphoreGrant grantOutbound;
    mutable CCriticalSection cs_filter;
    std::unique_ptr<CBloomFilter> pfilter PT_GUARDED_BY(cs_filter);
    std::atomic<int> nRefCount{0};

    const uint64_t nKeyedNetGroup;
    std::atomic_bool fPauseRecv{false};
    std::atomic_bool fPauseSend{false};

    /**
     * Network key used to prevent fingerprinting our node across networks.
     *
     * Influenced by the network of the remote peer and by our own bind address
     * (+ the bind port for inbound connections). It identifies the "getaddr"
     * response cache entry which is served to this peer.
     */
    const uint64_t m_network_key;

protected:
    mapMsgCmdSize mapSendBytesPerMsgCmd;
    mapMsgCmdSize mapRecvBytesPerMsgCmd GUARDED_BY(cs_vRecv);

public:
    uint256 hashContinue;
    std::atomic<int> nStartingHeight{-1};

    // flood relay
    std::vector<CAddress> vAddrToSend;
    CRollingBloomFilter addrKnown;
    bool fGetAddr{false};

    /** Number of addresses that can be processed from this peer. */
    double nAddrTokenBucket{1}; // initialize to 1 to allow self-announcement

    /** When nAddrTokenBucket was last updated, in microseconds */
    int64_t nAddrTokenTimestamp;

    std::atomic<uint64_t> nProcessedAddrs{};
    std::atomic<uint64_t> nRatelimitedAddrs{};

    std::set<uint256> setKnown;
    int64_t nNextAddrSend GUARDED_BY(cs_sendProcessing){0};
    int64_t nNextLocalAddrSend GUARDED_BY(cs_sendProcessing){0};

    // inventory based relay
    CRollingBloomFilter filterInventoryKnown GUARDED_BY(cs_inventory);
    // Set of transaction ids we still have to announce.
    // They are sorted by the mempool before relay, so the order is not important.
    std::set<uint256> setInventoryTxToSend;
    // List of block ids we still have announce.
    // There is no final sorting before sending, as they are always sent immediately
    // and in the order requested.
    std::vector<uint256> vInventoryBlockToSend GUARDED_BY(cs_inventory);
    CCriticalSection cs_inventory;
    int64_t nNextInvSend{0};
    // Used for headers announcements - unfiltered blocks to relay
    std::vector<uint256> vBlockHashesToAnnounce GUARDED_BY(cs_inventory);
    // Used for BIP35 mempool sending
    bool fSendMempool GUARDED_BY(cs_inventory){false};

    // Last time a "MEMPOOL" request was serviced.
    std::atomic<int64_t> timeLastMempoolReq{0};

    // Block and TXN accept times
    std::atomic<int64_t> nLastBlockTime{0};
    std::atomic<int64_t> nLastTXTime{0};

    // Ping time measurement:
    // The pong reply we're expecting, or 0 if no pong expected.
    std::atomic<uint64_t> nPingNonceSent{0};
    // Time (in usec) the last ping was sent, or 0 if no ping was ever sent.
    std::atomic<int64_t> nPingUsecStart{0};
    // Last measured round-trip time.
    std::atomic<int64_t> nPingUsecTime{0};
    // Best measured round-trip time.
    std::atomic<int64_t> nMinPingUsecTime{std::numeric_limits<int64_t>::max()};
    // Whether a ping is requested.
    std::atomic<bool> fPingQueued{false};
    // Whether this peer supports BIP 339 wtxid transaction relay.
    std::atomic<bool> m_wtxid_relay{false};
    // Whether this peer announced its support for the BIP155 address relay
    // with a "sendaddrv2" message. The flag only selects the format of the
    // addresses we send; both message formats are always accepted.
    std::atomic<bool> m_wants_addrv2{false};
    // We selected peer as (compact blocks) high-bandwidth peer (BIP152)
    std::atomic<bool> m_bip152_highbandwidth_to{false};
    // Peer selected us as (compact blocks) high-bandwidth peer (BIP152)
    std::atomic<bool> m_bip152_highbandwidth_from{false};
    // Minimum fee rate with which to filter inv's to this node
    CAmount minFeeFilter GUARDED_BY(cs_feeFilter){0};
    CCriticalSection cs_feeFilter;
    CAmount lastSentFeeFilter{0};
    int64_t nextSendTimeFeeFilter{0};

    std::set<uint256> orphan_work_set;

    CNode(NodeId id, ServiceFlags nLocalServicesIn, int nMyStartingHeightIn, SOCKET hSocketIn, const CAddress &addrIn, uint64_t nKeyedNetGroupIn, uint64_t nLocalHostNonceIn, const CAddress &addrBindIn, uint64_t networkKeyIn, const std::string &addrNameIn = "", ConnectionType conn_type_in = ConnectionType::INBOUND, std::unique_ptr<Transport> transport = nullptr);
    ~CNode();
    CNode(const CNode&) = delete;
    CNode& operator=(const CNode&) = delete;

private:
    const NodeId id;
    const uint64_t nLocalHostNonce;
    // Services offered to this peer
    const ServiceFlags nLocalServices;
    const int nMyStartingHeight;
    int nSendVersion{0};
    NetPermissionFlags m_permissionFlags{ PF_NONE };
    std::list<CNetMessage> vRecvMsg;  // Used only by SocketHandler thread

    mutable CCriticalSection cs_addrName;
    std::string addrName GUARDED_BY(cs_addrName);

    // Our address, as reported by the peer
    CService addrLocal GUARDED_BY(cs_addrLocal);
    mutable CCriticalSection cs_addrLocal;
public:

    NodeId GetId() const {
        return id;
    }

    uint64_t GetLocalNonce() const {
        return nLocalHostNonce;
    }

    int GetMyStartingHeight() const {
        return nMyStartingHeight;
    }

    int GetRefCount() const
    {
        assert(nRefCount >= 0);
        return nRefCount;
    }

    bool ReceiveMsgBytes(const char *pch, unsigned int nBytes, bool& complete);

    void SetRecvVersion(int nVersionIn)
    {
        nRecvVersion = nVersionIn;
    }
    int GetRecvVersion() const
    {
        return nRecvVersion;
    }
    void SetSendVersion(int nVersionIn);
    int GetSendVersion() const;

    CService GetAddrLocal() const;
    //! May not be called more than once
    void SetAddrLocal(const CService& addrLocalIn);

    CNode* AddRef()
    {
        nRefCount++;
        return this;
    }

    void Release()
    {
        nRefCount--;
    }



    void AddAddressKnown(const CAddress& _addr)
    {
        addrKnown.insert(_addr.GetKey());
    }

    /**
     * Whether this peer can receive the given address.
     *
     * Addresses without a legacy (pre-BIP155) representation (Tor v3 onion
     * addresses and I2P destinations) require the BIP155 (ADDRv2) format, so
     * they can only be sent to the peers that announced the support for the
     * BIP155 address relay with a "sendaddrv2" message.
     */
    bool IsAddrCompatible(const CAddress& _addr) const
    {
        return m_wants_addrv2 || _addr.IsAddrV1Compatible();
    }

    void PushAddress(const CAddress& _addr, FastRandomContext &insecure_rand)
    {
        // Known checking here is only to save space from duplicates.
        // SendMessages will filter it again for knowns that were added
        // after addresses were pushed.
        // Addresses that need the BIP155 format are only queued for the
        // peers that are able to decode them.
        if (_addr.IsValid() && !addrKnown.contains(_addr.GetKey()) && IsAddrCompatible(_addr)) {
            if (vAddrToSend.size() >= MAX_ADDR_TO_SEND) {
                vAddrToSend[insecure_rand.randrange(vAddrToSend.size())] = _addr;
            } else {
                vAddrToSend.push_back(_addr);
            }
        }
    }


    void AddInventoryKnown(const CInv& inv)
    {
        {
            LOCK(cs_inventory);
            filterInventoryKnown.insert(inv.hash);
        }
    }

    /** Queue an inventory item to send; transaction inventories must be pushed as MSG_TX (by txid). */
    void PushInventory(const CInv& inv)
    {
        assert(!inv.IsMsgWtx());
        LOCK(cs_inventory);
        if (inv.type == MSG_TX) {
            if (!filterInventoryKnown.contains(inv.hash)) {
                setInventoryTxToSend.insert(inv.hash);
            }
        } else if (inv.type == MSG_BLOCK) {
            vInventoryBlockToSend.push_back(inv.hash);
        }
    }

    void PushBlockHash(const uint256 &hash)
    {
        LOCK(cs_inventory);
        vBlockHashesToAnnounce.push_back(hash);
    }

    void CloseSocketDisconnect();

    void copyStats(CNodeStats &stats);

    ServiceFlags GetLocalServices() const
    {
        return nLocalServices;
    }

    std::string GetAddrName() const;
    //! Sets the addrName only if it was not previously set
    void MaybeSetAddrName(const std::string& addrNameIn);
};





/** Return a timestamp in the future (in microseconds) for exponentially distributed events. */
int64_t PoissonNextSend(int64_t now, int average_interval_seconds);

#endif // DEFI_NET_H
