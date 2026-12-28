// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2018 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <net_processing.h>

#include <addrman.h>
#include <banman.h>
#include <arith_uint256.h>
#include <blockencodings.h>
#include <chainparams.h>
#include <consensus/tx_check.h>
#include <consensus/validation.h>
#include <hash.h>
#include <node/txorphanage.h>
#include <validation.h>
#include <dfi/anchors.h>
#include <dfi/masternodes.h>
#include <merkleblock.h>
#include <netmessagemaker.h>
#include <netbase.h>
#include <policy/fees.h>
#include <policy/packages.h>
#include <policy/policy.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <spv/spv_wrapper.h>
#include <random.h>
#include <timedata.h>
#include <reverse_iterator.h>
#include <scheduler.h>
#include <tinyformat.h>
#include <txmempool.h>
#include <txrequest.h>
#include <util/system.h>
#include <util/strencodings.h>
#include <util/validation.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <random>

#if defined(NDEBUG)
# error "DeFi Blockchain cannot be compiled without assertions."
#endif

/** Minimum time between orphan transactions expire time checks in seconds */
static constexpr int64_t ORPHAN_TX_EXPIRE_INTERVAL = 5 * 60;
/** Headers download timeout expressed in microseconds
 *  Timeout = base + per_header * (expected number of headers) */
static constexpr int64_t HEADERS_DOWNLOAD_TIMEOUT_BASE = 15 * 60 * 1000000; // 15 minutes
static constexpr int64_t HEADERS_DOWNLOAD_TIMEOUT_PER_HEADER = 1000; // 1ms/header
/** Protect at least this many outbound peers from disconnection due to slow/
 * behind headers chain.
 */
static constexpr int32_t MAX_OUTBOUND_PEERS_TO_PROTECT_FROM_DISCONNECT = 4;
/** Timeout for (unprotected) outbound peers to sync to our chainwork, in seconds */
static constexpr int64_t CHAIN_SYNC_TIMEOUT = 20 * 60; // 20 minutes
/** How frequently to check for stale tips, in seconds */
static constexpr int64_t STALE_CHECK_INTERVAL = 10 * 60; // 10 minutes
/** Base timeout to use in place of nTargetSpacing */
static constexpr int64_t BASE_TIMEOUT_INTERVAL = 5 * 60; // 5 minutes
/** How frequently to check for extra outbound peers and disconnect, in seconds */
static constexpr int64_t EXTRA_PEER_CHECK_INTERVAL = 45;
/** How frequently to evaluate the masternode version gate stall diagnostic, in seconds */
static constexpr int64_t MN_VERSION_GATE_STALL_CHECK_INTERVAL = 60; // 1 minute
/** Minimum time between two masternode version gate stall warnings, in seconds */
static constexpr int64_t MN_VERSION_GATE_STALL_LOG_INTERVAL = 10 * 60; // 10 minutes
/** Minimum time an outbound-peer-eviction candidate must be connected for, in order to evict, in seconds */
static constexpr int64_t MINIMUM_CONNECT_TIME = 30;
/** SHA256("main address relay")[0:8] */
static constexpr uint64_t RANDOMIZER_ID_ADDRESS_RELAY = 0x3cac0035b5866b90ULL;
/// Age after which a stale block will no longer be served if requested as
/// protection against fingerprinting. Set to one month, denominated in seconds.
static constexpr int STALE_RELAY_AGE_LIMIT = 30 * 24 * 60 * 60;
/// Age after which a block is considered historical for purposes of rate
/// limiting block relay. Set to one week, denominated in seconds.
static constexpr int HISTORICAL_BLOCK_AGE = 7 * 24 * 60 * 60;
/** Maximum number of in-flight transactions from a peer */
static constexpr int32_t MAX_PEER_TX_IN_FLIGHT = 100;
/** Maximum number of announced transactions from a peer */
static constexpr int32_t MAX_PEER_TX_ANNOUNCEMENTS = 5000;
/** How many microseconds to delay requesting transactions from non-preferred (inbound) peers */
static constexpr std::chrono::microseconds INBOUND_PEER_TX_DELAY{std::chrono::seconds{2}};
/** How many microseconds to delay requesting transactions by txid when wtxidrelay peers exist */
static constexpr std::chrono::microseconds TXID_RELAY_DELAY{std::chrono::seconds{2}};
/** How many microseconds to delay requesting transactions from overloaded peers */
static constexpr std::chrono::microseconds OVERLOADED_PEER_TX_DELAY{std::chrono::seconds{2}};
/** How long to wait (in microseconds) before downloading a transaction from an additional peer */
static constexpr std::chrono::microseconds GETDATA_TX_INTERVAL{std::chrono::seconds{60}};
/** Limit to avoid sending big packets. Not used in processing incoming GETDATA for compatibility */
static const unsigned int MAX_GETDATA_SZ = 1000;
/** Maximum number of in-flight anchor auth/confirm GETDATA requests per peer */
static constexpr size_t MAX_PEER_ANCHOR_IN_FLIGHT = 200;
/** Timeout before an unanswered in-flight anchor request slot expires */
static constexpr std::chrono::microseconds ANCHOR_IN_FLIGHT_TIMEOUT{std::chrono::seconds{60}};
/** Maximum number of anchor items processed from vRecvGetData per ProcessGetData turn */
static constexpr size_t MAX_ANCHOR_GETDATA_PER_TURN = 100;
/** Maximum number of anchor auth INV entries returned in a single GETANCHORAUTHS response */
static constexpr size_t MAX_ANCHOR_AUTHS_PER_RESPONSE = 1000;
/** Misbehavior score accrued for an invalid ANCHORAUTH or non-benign invalid ANCHORCONFIRM */
static constexpr int INVALID_ANCHOR_MISBEHAVIOR_SCORE = 10;
/** Capacity of recentConfirmed rolling bloom filter, scaled 10x over Bitcoin Core for DeFiChain's 64M block weight and 30s block cadence. */
static constexpr unsigned int RECENT_CONFIRMED_FILTER_SIZE = 480000;

double maxAddrRatePerSecond;
size_t maxAddrProcessingTokenBucket;

/*
 * ============================================================================
 * Lock hierarchy of the P2P layer
 * ============================================================================
 *
 * (outermost)
 *   pto->cs_sendProcessing      per-peer lock, acquired by the message-handler
 *                               thread in CConnman::ThreadMessageHandler()
 *                               before SendMessages() is called.
 *       -> g_cs_peer_state      global peer/relay bookkeeping (mapNodeState,
 *                               mapRelay, mapBlocksInFlight, ...).
 *           -> cs_main          chain state (block index, coins cache, ...)
 *               -> g_cs_orphans orphan transaction pool
 *           -> pfrom->cs_inventory / pfrom->cs_filter / pfrom->cs_feeFilter
 *                               (leaves)
 *   g_cs_deferred_actions        strict leaf: it is never held while another
 *                               lock is acquired.
 * (innermost)
 *
 * Rules:
 *   R1  g_cs_peer_state is NEVER acquired while cs_main is held.
 *   R2  g_cs_deferred_actions is a strict leaf. Enqueue = lock / push / unlock,
 *       drain = lock / swap / unlock. The collected actions are executed after
 *       the leaf lock has been released.
 *   R3  cs_sendProcessing is the outermost lock, therefore g_cs_peer_state is
 *       always *inside* cs_sendProcessing and never outside.
 *   R4  The pre-existing orders cs_main -> g_cs_orphans and
 *       cs_main -> cs_vNodes are unchanged.
 *
 * The validation thread never touches the peer state. It only hands plain data
 * over to the message-handler thread through the deferred-action queue
 * (g_cs_deferred_actions), see EnqueueDeferredAction() / ProcessDeferredActions().
 * ============================================================================
 */

/** Guards all peer/relay bookkeeping (see the lock hierarchy above). */
RecursiveMutex g_cs_peer_state;

/*
 * The LOCK() macro always uses the same variable name, so several locks cannot
 * be taken in the same scope. These helpers allow taking the peer state lock
 * and the chain lock (and the orphan lock) in the documented order, i.e. the
 * peer state lock is always acquired first.
 *
 * The locks are acquired one after the other (and not with std::lock()), so
 * that the acquisition order is deterministic and the -DDEBUG_LOCKORDER lock
 * order checker always sees the same order.
 */
#if defined(DEBUG_LOCKCONTENTION)
#define LOCK_PEER() DebugLock<decltype(g_cs_peer_state)> criticalblock_peer(g_cs_peer_state, "g_cs_peer_state", __FILE__, __LINE__)
#define LOCK_CHAIN() DebugLock<decltype(cs_main)> criticalblock_chain(cs_main, "cs_main", __FILE__, __LINE__)
#define LOCK_ORPHANS() DebugLock<decltype(g_cs_orphans)> criticalblock_orphans(g_cs_orphans, "g_cs_orphans", __FILE__, __LINE__)
#else
#define LOCK_PEER() unique_lock_type<decltype(g_cs_peer_state)> criticalblock_peer(g_cs_peer_state)
#define LOCK_CHAIN() unique_lock_type<decltype(cs_main)> criticalblock_chain(cs_main)
#define LOCK_ORPHANS() unique_lock_type<decltype(g_cs_orphans)> criticalblock_orphans(g_cs_orphans)
#endif

CCriticalSection g_cs_orphans;

void EraseOrphansFor(NodeId peer);

/** Increase a node's misbehavior score. */
void Misbehaving(NodeId nodeid, int howmuch, const std::string& message="") EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state);

/** Average delay between local address broadcasts in seconds. */
static constexpr unsigned int AVG_LOCAL_ADDRESS_BROADCAST_INTERVAL = 24 * 60 * 60;
/** Average delay between peer address broadcasts in seconds. */
static const unsigned int AVG_ADDRESS_BROADCAST_INTERVAL = 30;
/** Average delay between trickled inventory transmissions in seconds.
 *  Blocks and whitelisted receivers bypass this, outbound peers get half this delay. */
static const unsigned int INVENTORY_BROADCAST_INTERVAL = 5;
/** Maximum number of inventory items to send per transmission.
 *  Limits the impact of low-fee transaction floods. */
static constexpr unsigned int INVENTORY_BROADCAST_MAX = 7 * INVENTORY_BROADCAST_INTERVAL;
/** Average delay between feefilter broadcasts in seconds. */
static constexpr unsigned int AVG_FEEFILTER_BROADCAST_INTERVAL = 10 * 60;
/** Maximum feefilter broadcast delay after significant change. */
static constexpr unsigned int MAX_FEEFILTER_CHANGE_DELAY = 5 * 60;

// Internal stuff
namespace {
    /** Number of nodes with fSyncStarted. */
    int nSyncStarted GUARDED_BY(g_cs_peer_state) = 0;

    /**
     * Sources of received blocks, saved to be able punish them when processing
     * happens afterwards.
     * Set mapBlockSource[hash].second to false if the node should not be
     * punished if the block is invalid.
     */
    std::map<uint256, std::pair<NodeId, bool>> mapBlockSource GUARDED_BY(g_cs_peer_state);

    /**
     * Filter for transactions that were recently rejected by
     * AcceptToMemoryPool. These are not rerequested until the chain tip
     * changes, at which point the entire filter is reset.
     *
     * Without this filter we'd be re-requesting txs from each of our peers,
     * increasing bandwidth consumption considerably. For instance, with 100
     * peers, half of which relay a tx we don't accept, that might be a 50x
     * bandwidth increase. A flooding attacker attempting to roll-over the
     * filter using minimum-sized, 60byte, transactions might manage to send
     * 1000/sec if we have fast peers, so we pick 120,000 to give our peers a
     * two minute window to send invs to us.
     *
     * Decreasing the false positive rate is fairly cheap, so we pick one in a
     * million to make it highly unlikely for users to have issues with this
     * filter.
     *
     * Memory used: 1.3 MB
     */
    std::unique_ptr<CRollingBloomFilter> recentRejects GUARDED_BY(g_cs_peer_state);
    /** Filter of transactions rejected for fee/mempool-full policy reasons that may be
     *  reconsidered as part of a 1-parent-1-child package, as well as rejected package hashes. */
    std::unique_ptr<CRollingBloomFilter> recentRejectsReconsiderable GUARDED_BY(g_cs_peer_state);
    uint256 hashRecentRejectsChainTip GUARDED_BY(g_cs_peer_state);

    /** Rolling bloom filter of recently confirmed txids and wtxids so AlreadyHave
     *  suppresses redundant MSG_WTX requests for already-mined transactions. */
    CCriticalSection cs_recent_confirmed;
    std::unique_ptr<CRollingBloomFilter> recentConfirmed GUARDED_BY(cs_recent_confirmed);

    /** Blocks that are in flight, and that are in the queue to be downloaded. */
    struct QueuedBlock {
        uint256 hash;
        const CBlockIndex* pindex;                               //!< Optional.
        bool fValidatedHeaders;                                  //!< Whether this block has validated headers at the time of request.
        std::unique_ptr<PartiallyDownloadedBlock> partialBlock;  //!< Optional, used for CMPCTBLOCK downloads
    };
    std::map<uint256, std::pair<NodeId, std::list<QueuedBlock>::iterator> > mapBlocksInFlight GUARDED_BY(g_cs_peer_state);

    /** Stack of nodes which we have set to announce using compact blocks */
    std::list<NodeId> lNodesAnnouncingHeaderAndIDs GUARDED_BY(g_cs_peer_state);

    /** Number of preferable block download peers. */
    int nPreferredDownload GUARDED_BY(g_cs_peer_state) = 0;

    /** Number of peers from which we're downloading blocks. */
    int nPeersWithValidatedDownloads GUARDED_BY(g_cs_peer_state) = 0;

    /** Number of outbound peers with m_chain_sync.m_protect. */
    int g_outbound_peers_with_protect_from_disconnect GUARDED_BY(g_cs_peer_state) = 0;

    /** Number of connected peers that negotiated wtxidrelay. */
    int g_wtxid_relay_peers GUARDED_BY(g_cs_peer_state) = 0;

    /** When our tip was last updated. */
    std::atomic<int64_t> g_last_tip_update(0);

    /**
     * Number of headers that were rejected because the peer did not signal the masternode
     * version gate (VERSION_BIT_BALANCE_OVERFLOW). This is a pure counter used for the
     * operator diagnostic of a version-gated chain stall.
     */
    std::atomic<int64_t> g_version_gate_rejected_headers(0);

    /** Relay map */
    typedef std::map<uint256, CTransactionRef> MapRelay;
    MapRelay mapRelay GUARDED_BY(g_cs_peer_state);
    /** Expiration-time ordered list of (expire time, relay map entry) pairs. */
    std::deque<std::pair<int64_t, MapRelay::iterator>> vRelayExpiration GUARDED_BY(g_cs_peer_state);

    static size_t vExtraTxnForCompactIt GUARDED_BY(g_cs_orphans) = 0;
    static std::vector<std::pair<uint256, CTransactionRef>> vExtraTxnForCompact GUARDED_BY(g_cs_orphans);
} // namespace

namespace {
/**
 * Maintain validation-specific state about nodes, protected by cs_main, instead
 * by CNode's own locks. This simplifies asynchronous operation, where
 * processing of incoming data is done after the ProcessMessage call returns,
 * and we're no longer holding the node's locks.
 */
struct CNodeState {
    //! The peer's address
    const CService address;
    //! Whether we have a fully established connection.
    bool fCurrentlyConnected;
    //! Accumulated misbehaviour score for this peer.
    int nMisbehavior;
    //! Whether this peer should be disconnected and banned (unless whitelisted).
    bool fShouldBan;
    //! String name of this peer (debugging/logging purposes).
    const std::string name;
    //! The best known block we know this peer has announced.
    const CBlockIndex *pindexBestKnownBlock;
    //! The hash of the last unknown block this peer has announced.
    uint256 hashLastUnknownBlock;
    //! The last full block we both have.
    const CBlockIndex *pindexLastCommonBlock;
    //! The best header we have sent our peer.
    const CBlockIndex *pindexBestHeaderSent;
    //! Length of current-streak of unconnecting headers announcements
    int nUnconnectingHeaders;
    /**
     * Number of headers that this peer added to the block index as side chain
     * material, i.e. headers that do not extend the best header chain. Such
     * headers are cheap to create on a proof of stake chain, so the amount of
     * them is bounded per peer and globally. The counter is given back when the
     * headers of the peer become anchored, i.e. when the chain of the headers
     * contains a validated block.
     */
    int64_t nUnanchoredHeaders{0};
    //! Whether we've started headers synchronization with this peer.
    bool fSyncStarted;
    //! When to potentially disconnect peer for stalling headers download
    int64_t nHeadersSyncTimeout;
    //! Since when we're stalling block download progress (in microseconds), or 0.
    int64_t nStallingSince;
    //! Until when block downloads from this peer are paused (in microseconds), or 0.
    int64_t nBlockDownloadPausedUntil;
    std::list<QueuedBlock> vBlocksInFlight;
    //! When the first entry in vBlocksInFlight started downloading. Don't care when vBlocksInFlight is empty.
    int64_t nDownloadingSince;
    int nBlocksInFlight;
    int nBlocksInFlightValidHeaders;
    //! Whether we consider this a preferred download peer.
    bool fPreferredDownload;
    //! Whether this peer wants invs or headers (when possible) for block announcements.
    bool fPreferHeaders;
    //! Whether this peer wants invs or cmpctblocks (when possible) for block announcements.
    bool fPreferHeaderAndIDs;
    /**
      * Whether this peer will send us cmpctblocks if we request them.
      * This is not used to gate request logic, as we really only care about fSupportsDesiredCmpctVersion,
      * but is used as a flag to "lock in" the version of compact blocks (fWantsCmpctWitness) we send.
      */
    bool fProvidesHeaderAndIDs;
    //! Whether this peer can give us witnesses
    bool fHaveWitness;
    //! Whether this peer wants witnesses in cmpctblocks/blocktxns
    bool fWantsCmpctWitness;
    /**
     * If we've announced NODE_WITNESS to this peer: whether the peer sends witnesses in cmpctblocks/blocktxns,
     * otherwise: whether this peer sends non-witnesses in cmpctblocks/blocktxns.
     */
    bool fSupportsDesiredCmpctVersion;

    /** State used to enforce CHAIN_SYNC_TIMEOUT
      * Only in effect for outbound, non-manual connections, with
      * m_protect == false
      * Algorithm: if a peer's best known block has less work than our tip,
      * set a timeout CHAIN_SYNC_TIMEOUT seconds in the future:
      *   - If at timeout their best known block now has more work than our tip
      *     when the timeout was set, then either reset the timeout or clear it
      *     (after comparing against our current tip's work)
      *   - If at timeout their best known block still has less work than our
      *     tip did when the timeout was set, then send a getheaders message,
      *     and set a shorter timeout, HEADERS_RESPONSE_TIME seconds in future.
      *     If their best known block is still behind when that new timeout is
      *     reached, disconnect.
      */
    struct ChainSyncTimeoutState {
        //! A timeout used for checking whether our peer has sufficiently synced
        int64_t m_timeout;
        //! A header with the work we require on our peer's chain
        const CBlockIndex * m_work_header;
        //! After timeout is reached, set to true after sending getheaders
        bool m_sent_getheaders;
        //! Whether this peer is protected from disconnection due to a bad/slow chain
        bool m_protect;
    };

    ChainSyncTimeoutState m_chain_sync;

    //! Time of last new block announcement
    int64_t m_last_block_announcement;

    /*
     * State associated with transaction download.
     *
     * Tx download algorithm:
     *
     *   When inv comes in, queue up (process_time, txid) inside the peer's
     *   CNodeState (m_tx_process_time) as long as m_tx_announced for the peer
     *   isn't too big (MAX_PEER_TX_ANNOUNCEMENTS).
     *
     *   The process_time for a transaction is set to nNow for outbound peers,
     *   nNow + 2 seconds for inbound peers. This is the time at which we'll
     *   consider trying to request the transaction from the peer in
     *   SendMessages(). The delay for inbound peers is to allow outbound peers
     *   a chance to announce before we request from inbound peers, to prevent
     *   an adversary from using inbound connections to blind us to a
     *   transaction (InvBlock).
     *
     *   When we call SendMessages() for a given peer,
     *   we will loop over the transactions in m_tx_process_time, looking
     *   at the transactions whose process_time <= nNow. We'll request each
     *   such transaction that we don't have already and that hasn't been
     *   requested from another peer recently, up until we hit the
     *   MAX_PEER_TX_IN_FLIGHT limit for the peer. Then we'll update
     *   g_already_asked_for for each requested txid, storing the time of the
     *   GETDATA request. We use g_already_asked_for to coordinate transaction
     *   requests amongst our peers.
     *
     *   For transactions that we still need but we have already recently
     *   requested from some other peer, we'll reinsert (process_time, txid)
     *   back into the peer's m_tx_process_time at the point in the future at
     *   which the most recent GETDATA request would time out (ie
     *   GETDATA_TX_INTERVAL + the request time stored in g_already_asked_for).
     *   We add an additional delay for inbound peers, again to prefer
     *   attempting download from outbound peers first.
     *   We also add an extra small random delay up to 2 seconds
     *   to avoid biasing some peers over others. (e.g., due to fixed ordering
     *   of peer processing in ThreadMessageHandler).
     *
     *   When we receive a transaction from a peer, we remove the txid from the
     *   peer's m_tx_in_flight set and from their recently announced set
     *   (m_tx_announced).  We also clear g_already_asked_for for that entry, so
     *   that if somehow the transaction is not accepted but also not added to
     *   the reject filter, then we will eventually redownload from other
     *   peers.
     */
    //! Whether this peer is an inbound connection
    bool m_is_inbound;

    //! Whether this peer is a manual connection
    bool m_is_manual_connection;

    //! Whether this peer negotiated BIP 339 wtxid relay
    bool m_wtxid_relay{false};

    //! In-flight MSG_ANCHOR_AUTH / MSG_ANCHOR_CONFIRM requests keyed by hash with request timestamp
    std::map<uint256, std::chrono::microseconds> m_anchor_in_flight;

    CNodeState(CAddress addrIn, std::string addrNameIn, bool is_inbound, bool is_manual) :
        address(addrIn), name(std::move(addrNameIn)), m_is_inbound(is_inbound),
        m_is_manual_connection (is_manual)
    {
        fCurrentlyConnected = false;
        nMisbehavior = 0;
        fShouldBan = false;
        pindexBestKnownBlock = nullptr;
        hashLastUnknownBlock.SetNull();
        pindexLastCommonBlock = nullptr;
        pindexBestHeaderSent = nullptr;
        nUnconnectingHeaders = 0;
        fSyncStarted = false;
        nHeadersSyncTimeout = 0;
        nStallingSince = 0;
        nBlockDownloadPausedUntil = 0;
        nDownloadingSince = 0;
        nBlocksInFlight = 0;
        nBlocksInFlightValidHeaders = 0;
        fPreferredDownload = false;
        fPreferHeaders = false;
        fPreferHeaderAndIDs = false;
        fProvidesHeaderAndIDs = false;
        fHaveWitness = false;
        fWantsCmpctWitness = false;
        fSupportsDesiredCmpctVersion = false;
        m_chain_sync = { 0, nullptr, false, false };
        m_last_block_announcement = 0;
    }
};

/** Central tracker for transaction announcements and in-flight requests across all peers. */
static TxRequestTracker g_txrequest GUARDED_BY(g_cs_peer_state);

/** Map maintaining per-node state. */
static std::map<NodeId, CNodeState> mapNodeState GUARDED_BY(g_cs_peer_state);

static CNodeState *State(NodeId pnode) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state) {
    std::map<NodeId, CNodeState>::iterator it = mapNodeState.find(pnode);
    if (it == mapNodeState.end())
        return nullptr;
    return &it->second;
}

static void UpdatePreferredDownload(CNode* node, CNodeState* state) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state)
{
    nPreferredDownload -= state->fPreferredDownload;

    // Whether this node should be marked as a preferred download node.
    state->fPreferredDownload = (!node->fInbound || node->HasPermission(PF_NOBAN)) && !node->fOneShot && !node->fClient;

    nPreferredDownload += state->fPreferredDownload;
}

static void PushNodeVersion(CNode *pnode, CConnman* connman, int64_t nTime)
{
    ServiceFlags nLocalNodeServices = pnode->GetLocalServices();
    uint64_t nonce = pnode->GetLocalNonce();
    int nNodeStartingHeight = pnode->GetMyStartingHeight();
    NodeId nodeid = pnode->GetId();
    CAddress addr = pnode->addr;

    CAddress addrYou = (addr.IsRoutable() && !IsProxy(addr) ? addr : CAddress(CService(), addr.nServices));
    CAddress addrMe = CAddress(CService(), nLocalNodeServices);

    const bool relay_txes = pnode->IsBlockOnlyConn() ? false : ::g_relay_txes;
    connman->PushMessage(pnode, CNetMsgMaker(INIT_PROTO_VERSION).Make(NetMsgType::VERSION, PROTOCOL_VERSION, (uint64_t)nLocalNodeServices, nTime, addrYou, addrMe,
            nonce, strSubVersion, nNodeStartingHeight, relay_txes));

    if (fLogIPs) {
        LogPrint(BCLog::NET, "send version message: version %d, blocks=%d, us=%s, them=%s, peer=%d\n", PROTOCOL_VERSION, nNodeStartingHeight, addrMe.ToString(), addrYou.ToString(), nodeid);
    } else {
        LogPrint(BCLog::NET, "send version message: version %d, blocks=%d, us=%s, peer=%d\n", PROTOCOL_VERSION, nNodeStartingHeight, addrMe.ToString(), nodeid);
    }
}

// Returns a bool indicating whether we requested this block.
// Also used if a block was /not/ received and timed out or started with another peer
static bool MarkBlockAsReceived(const uint256& hash) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state) {
    std::map<uint256, std::pair<NodeId, std::list<QueuedBlock>::iterator> >::iterator itInFlight = mapBlocksInFlight.find(hash);
    if (itInFlight != mapBlocksInFlight.end()) {
        CNodeState *state = State(itInFlight->second.first);
        assert(state != nullptr);
        state->nBlocksInFlightValidHeaders -= itInFlight->second.second->fValidatedHeaders;
        if (state->nBlocksInFlightValidHeaders == 0 && itInFlight->second.second->fValidatedHeaders) {
            // Last validated block on the queue was received.
            nPeersWithValidatedDownloads--;
        }
        if (state->vBlocksInFlight.begin() == itInFlight->second.second) {
            // First block on the queue was received, update the start download time for the next one
            state->nDownloadingSince = std::max(state->nDownloadingSince, GetTimeMicros());
        }
        state->vBlocksInFlight.erase(itInFlight->second.second);
        state->nBlocksInFlight--;
        state->nStallingSince = 0;
        mapBlocksInFlight.erase(itInFlight);
        return true;
    }
    return false;
}

/** Release all block requests that are currently in flight for the given peer.
 *
 *  The released blocks are not marked as received, so that they can be requested from
 *  other peers again. MarkBlockAsReceived() keeps mapBlocksInFlight, vBlocksInFlight,
 *  nBlocksInFlight, nBlocksInFlightValidHeaders, nDownloadingSince and
 *  nPeersWithValidatedDownloads consistent and also clears the stall marker of the peer.
 *
 *  Must be called with g_cs_peer_state being held. */
static void ReleaseInFlightBlockRequests(NodeId nodeid) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state) {
    CNodeState *state = State(nodeid);
    assert(state != nullptr);

    // Collect the hashes first, as MarkBlockAsReceived() modifies vBlocksInFlight.
    std::vector<uint256> hashes;
    hashes.reserve(state->vBlocksInFlight.size());
    for (const QueuedBlock &block : state->vBlocksInFlight) {
        hashes.push_back(block.hash);
    }
    for (const uint256 &hash : hashes) {
        MarkBlockAsReceived(hash);
    }
}

// returns false, still setting pit, if the block was already in flight from the same peer
// pit will only be valid as long as the same g_cs_peer_state lock is being held
static bool MarkBlockAsInFlight(NodeId nodeid, const uint256& hash, const CBlockIndex* pindex = nullptr, std::list<QueuedBlock>::iterator** pit = nullptr) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state) {
    CNodeState *state = State(nodeid);
    assert(state != nullptr);

    // Short-circuit most stuff in case it is from the same node
    std::map<uint256, std::pair<NodeId, std::list<QueuedBlock>::iterator> >::iterator itInFlight = mapBlocksInFlight.find(hash);
    if (itInFlight != mapBlocksInFlight.end() && itInFlight->second.first == nodeid) {
        if (pit) {
            *pit = &itInFlight->second.second;
        }
        return false;
    }

    // Make sure it's not listed somewhere already.
    MarkBlockAsReceived(hash);

    std::list<QueuedBlock>::iterator it = state->vBlocksInFlight.insert(state->vBlocksInFlight.end(),
            {hash, pindex, pindex != nullptr, std::unique_ptr<PartiallyDownloadedBlock>(pit ? new PartiallyDownloadedBlock(&mempool) : nullptr)});
    state->nBlocksInFlight++;
    state->nBlocksInFlightValidHeaders += it->fValidatedHeaders;
    if (state->nBlocksInFlight == 1) {
        // We're starting a block download (batch) from this peer.
        state->nDownloadingSince = GetTimeMicros();
    }
    if (state->nBlocksInFlightValidHeaders == 1 && pindex != nullptr) {
        nPeersWithValidatedDownloads++;
    }
    itInFlight = mapBlocksInFlight.insert(std::make_pair(hash, std::make_pair(nodeid, it))).first;
    if (pit)
        *pit = &itInFlight->second.second;
    return true;
}

/** Check whether the last unknown block a peer advertised is not yet known.
 *
 *  Requires g_cs_peer_state; the block index lookup is done in a short
 *  cs_main scope (g_cs_peer_state is always the outer lock). */
static void ProcessBlockAvailability(NodeId nodeid) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state) {
    CNodeState *state = State(nodeid);
    assert(state != nullptr);

    if (!state->hashLastUnknownBlock.IsNull()) {
        const CBlockIndex* pindex = nullptr;
        {
            LOCK(cs_main);
            pindex = LookupBlockIndex(state->hashLastUnknownBlock);
        }
        if (pindex && pindex->nChainWork > 0) {
            if (state->pindexBestKnownBlock == nullptr || pindex->nChainWork >= state->pindexBestKnownBlock->nChainWork) {
                state->pindexBestKnownBlock = pindex;
            }
            state->hashLastUnknownBlock.SetNull();
        }
    }
}

/** Update tracking information about which blocks a peer is assumed to have.
 *
 *  Requires g_cs_peer_state; the block index lookup is done in a short
 *  cs_main scope (g_cs_peer_state is always the outer lock). */
static void UpdateBlockAvailability(NodeId nodeid, const uint256 &hash) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state) {
    CNodeState *state = State(nodeid);
    assert(state != nullptr);

    ProcessBlockAvailability(nodeid);

    const CBlockIndex* pindex = nullptr;
    {
        LOCK(cs_main);
        pindex = LookupBlockIndex(hash);
    }
    if (pindex && pindex->nChainWork > 0) {
        // An actually better block was announced.
        if (state->pindexBestKnownBlock == nullptr || pindex->nChainWork >= state->pindexBestKnownBlock->nChainWork) {
            state->pindexBestKnownBlock = pindex;
        }
    } else {
        // An unknown block was announced; just assume that the latest one is the best one.
        state->hashLastUnknownBlock = hash;
    }
}

/**
 * When a peer sends us a valid block, instruct it to announce blocks to us
 * using CMPCTBLOCK if possible by adding its nodeid to the end of
 * lNodesAnnouncingHeaderAndIDs, and keeping that list under a certain size by
 * removing the first element if necessary.
 */
static void MaybeSetPeerAsAnnouncingHeaderAndIDs(NodeId nodeid, CConnman* connman) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state)
{
    AssertLockHeld(g_cs_peer_state);
    CNodeState* nodestate = State(nodeid);
    if (!nodestate || !nodestate->fSupportsDesiredCmpctVersion) {
        // Never ask from peers who can't provide witnesses.
        return;
    }
    if (nodestate->fProvidesHeaderAndIDs) {
        int num_outbound_hb_peers = 0;
        for (std::list<NodeId>::iterator it = lNodesAnnouncingHeaderAndIDs.begin(); it != lNodesAnnouncingHeaderAndIDs.end(); it++) {
            if (*it == nodeid) {
                lNodesAnnouncingHeaderAndIDs.erase(it);
                lNodesAnnouncingHeaderAndIDs.push_back(nodeid);
                return;
            }
            CNodeState *state = State(*it);
            if (state != nullptr && !state->m_is_inbound) ++num_outbound_hb_peers;
        }
        if (nodestate->m_is_inbound) {
            // If we're adding an inbound HB peer, make sure we're not removing
            // our last outbound HB peer in the process.
            if (lNodesAnnouncingHeaderAndIDs.size() >= 3 && num_outbound_hb_peers == 1) {
                CNodeState *remove_node = State(lNodesAnnouncingHeaderAndIDs.front());
                if (remove_node != nullptr && !remove_node->m_is_inbound) {
                    // Put the HB outbound peer in the second slot, so that it
                    // doesn't get removed.
                    std::swap(lNodesAnnouncingHeaderAndIDs.front(), *std::next(lNodesAnnouncingHeaderAndIDs.begin()));
                }
            }
        }
        connman->ForNode(nodeid, [connman](CNode* pfrom){
            AssertLockHeld(g_cs_peer_state);
            uint64_t nCMPCTBLOCKVersion = (pfrom->GetLocalServices() & NODE_WITNESS) ? 2 : 1;
            if (lNodesAnnouncingHeaderAndIDs.size() >= 3) {
                // As per BIP152, we only get 3 of our peers to announce
                // blocks using compact encodings.
                connman->ForNode(lNodesAnnouncingHeaderAndIDs.front(), [connman, nCMPCTBLOCKVersion](CNode* pnodeStop){
                    AssertLockHeld(g_cs_peer_state);
                    connman->PushMessage(pnodeStop, CNetMsgMaker(pnodeStop->GetSendVersion()).Make(NetMsgType::SENDCMPCT, /*fAnnounceUsingCMPCTBLOCK=*/false, nCMPCTBLOCKVersion));
                    // Save BIP152 bandwidth state: we select peer to be low-bandwidth.
                    pnodeStop->m_bip152_highbandwidth_to = false;
                    return true;
                });
                lNodesAnnouncingHeaderAndIDs.pop_front();
            }
            connman->PushMessage(pfrom, CNetMsgMaker(pfrom->GetSendVersion()).Make(NetMsgType::SENDCMPCT, /*fAnnounceUsingCMPCTBLOCK=*/true, nCMPCTBLOCKVersion));
            // Save BIP152 bandwidth state: we select peer to be high-bandwidth.
            pfrom->m_bip152_highbandwidth_to = true;
            lNodesAnnouncingHeaderAndIDs.push_back(pfrom->GetId());
            return true;
        });
    }
}

static bool TipMayBeStale(const Consensus::Params &consensusParams) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state)
{
    AssertLockHeld(g_cs_peer_state);
    if (g_last_tip_update == 0) {
        g_last_tip_update = GetTime();
    }
    return g_last_tip_update < GetTime() - BASE_TIMEOUT_INTERVAL && mapBlocksInFlight.empty();
}

static bool CanDirectFetch(const Consensus::Params &consensusParams) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (gArgs.GetBoolArg("-mocknet", false)) {
        return true;
    }

    return ::ChainActive().Tip()->GetBlockTime() > GetAdjustedTime() - consensusParams.pos.nTargetSpacing * 20;
}

static bool PeerHasHeader(CNodeState *state, const CBlockIndex *pindex) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state, cs_main)
{
    if (state->pindexBestKnownBlock && pindex == state->pindexBestKnownBlock->GetAncestor(pindex->nHeight))
        return true;
    if (state->pindexBestHeaderSent && pindex == state->pindexBestHeaderSent->GetAncestor(pindex->nHeight))
        return true;
    return false;
}

/** Update pindexLastCommonBlock and add not-in-flight missing successors to vBlocks, until it has
 *  at most count entries. */
static void FindNextBlocksToDownload(NodeId nodeid, unsigned int count, std::vector<const CBlockIndex*>& vBlocks, NodeId& nodeStaller, const Consensus::Params& consensusParams) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state, cs_main)
{
    if (count == 0)
        return;

    vBlocks.reserve(vBlocks.size() + count);
    CNodeState *state = State(nodeid);
    assert(state != nullptr);

    // Make sure pindexBestKnownBlock is up to date, we'll need it.
    ProcessBlockAvailability(nodeid);

//    LogPrintf("    TRACE FB1: peer %li, BestKnownBlock: %li, LastCommonBlock: %li, BKB->chainwork: %s, Tip()->nChainWork: %s, nMinimumChainWork: %s\n", nodeid,
//              state->pindexBestKnownBlock ? state->pindexBestKnownBlock->height : -1,
//              state->pindexLastCommonBlock ? state->pindexLastCommonBlock->height: -1,
//              state->pindexBestKnownBlock ? state->pindexBestKnownBlock->nChainWork.ToString() : "none",
//              ChainActive().Tip()->nChainWork.ToString(),
//              nMinimumChainWork.ToString()
//              );

    if (state->pindexBestKnownBlock == nullptr || state->pindexBestKnownBlock->nChainWork < ::ChainActive().Tip()->nChainWork || state->pindexBestKnownBlock->nChainWork < nMinimumChainWork) {
        // This peer has nothing interesting.
        return;
    }

    if (state->pindexLastCommonBlock == nullptr) {
        // Bootstrap quickly by guessing a parent of our best tip is the forking point.
        // Guessing wrong in either direction is not a problem.
        state->pindexLastCommonBlock = ::ChainActive()[std::min(state->pindexBestKnownBlock->nHeight, ::ChainActive().Height())];
    }

    // If the peer reorganized, our previous pindexLastCommonBlock may not be an ancestor
    // of its current tip anymore. Go back enough to fix that.
    state->pindexLastCommonBlock = LastCommonAncestor(state->pindexLastCommonBlock, state->pindexBestKnownBlock);
    if (state->pindexLastCommonBlock == state->pindexBestKnownBlock)
        return;

    std::vector<const CBlockIndex*> vToFetch;
    const CBlockIndex *pindexWalk = state->pindexLastCommonBlock;
    // Never fetch further than the best block we know the peer has, or more than BLOCK_DOWNLOAD_WINDOW + 1 beyond the last
    // linked block we have in common with this peer. The +1 is so we can detect stalling, namely if we would be able to
    // download that next block if the window were 1 larger.
    int nWindowEnd = state->pindexLastCommonBlock->nHeight + BLOCK_DOWNLOAD_WINDOW;
    int nMaxHeight = std::min<int>(state->pindexBestKnownBlock->nHeight, nWindowEnd + 1);
    NodeId waitingfor = -1;
    while (pindexWalk->nHeight < nMaxHeight) {
        // Read up to 128 (or more, if more blocks than that are needed) successors of pindexWalk (towards
        // pindexBestKnownBlock) into vToFetch. We fetch 128, because CBlockIndex::GetAncestor may be as expensive
        // as iterating over ~100 CBlockIndex* entries anyway.
        int nToFetch = std::min(nMaxHeight - pindexWalk->nHeight, std::max<int>(count - vBlocks.size(), 128));
        vToFetch.resize(nToFetch);
        pindexWalk = state->pindexBestKnownBlock->GetAncestor(pindexWalk->nHeight + nToFetch);
        vToFetch[nToFetch - 1] = pindexWalk;
        for (unsigned int i = nToFetch - 1; i > 0; i--) {
            vToFetch[i - 1] = vToFetch[i]->pprev;
        }

        // Iterate over those blocks in vToFetch (in forward direction), adding the ones that
        // are not yet downloaded and not in flight to vBlocks. In the meantime, update
        // pindexLastCommonBlock as long as all ancestors are already downloaded, or if it's
        // already part of our chain (and therefore don't need it even if pruned).
        for (const CBlockIndex* pindex : vToFetch) {
            if (!pindex->IsValid(BLOCK_VALID_TREE)) {
                // We consider the chain that this peer is on invalid.
                return;
            }
            if (!State(nodeid)->fHaveWitness && IsWitnessEnabled(pindex->pprev, consensusParams)) {
                // We wouldn't download this block or its descendants from this peer.
                return;
            }
            if (pindex->nStatus & BLOCK_HAVE_DATA || ::ChainActive().Contains(pindex)) {
                if (pindex->HaveTxsDownloaded())
                    state->pindexLastCommonBlock = pindex;
            } else if (mapBlocksInFlight.count(pindex->GetBlockHash()) == 0) {
                // The block is not already downloaded, and not yet in flight.
                if (pindex->nHeight > nWindowEnd) {
                    // We reached the end of the window.
                    if (vBlocks.size() == 0 && waitingfor != nodeid) {
                        // We aren't able to fetch anything, but we would be if the download window was one larger.
                        nodeStaller = waitingfor;
                    }
                    return;
                }
                vBlocks.push_back(pindex);
                if (vBlocks.size() == count) {
                    return;
                }
            } else if (waitingfor == -1) {
                // This is the first already-in-flight block.
                waitingfor = mapBlocksInFlight[pindex->GetBlockHash()].first;
            }
        }
    }
}

void AddTxAnnouncement(const CNode& node, const GenTxid& gtxid, std::chrono::microseconds current_time) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state)
{
    NodeId nodeid = node.GetId();
    if (!node.HasPermission(PF_RELAY) && g_txrequest.Count(nodeid) >= MAX_PEER_TX_ANNOUNCEMENTS) {
        // Too many queued announcements from this peer
        return;
    }
    const CNodeState* state = State(nodeid);

    // Decide the TxRequestTracker parameters for this announcement:
    // - "preferred": if fPreferredDownload is set (= outbound, or PF_NOBAN permission)
    // - "reqtime": current time plus delays for:
    //   - INBOUND_PEER_TX_DELAY for announcements from non-preferred connections
    //   - TXID_RELAY_DELAY for txid announcements while wtxid peers are available
    //   - OVERLOADED_PEER_TX_DELAY for announcements from peers which have at least
    //     MAX_PEER_TX_IN_FLIGHT requests in flight (and don't have PF_RELAY).
    auto delay = std::chrono::microseconds{0};
    const bool preferred = state->fPreferredDownload;
    if (!preferred) delay += INBOUND_PEER_TX_DELAY;
    if (!gtxid.IsWtxid() && g_wtxid_relay_peers > 0) delay += TXID_RELAY_DELAY;
    const bool overloaded = !node.HasPermission(PF_RELAY) &&
        g_txrequest.CountInFlight(nodeid) >= MAX_PEER_TX_IN_FLIGHT;
    if (overloaded) delay += OVERLOADED_PEER_TX_DELAY;
    g_txrequest.ReceivedInv(nodeid, gtxid, preferred, current_time + delay);
}

} // namespace

// This function is used for testing the stale tip eviction logic, see
// denialofservice_tests.cpp
void UpdateLastBlockAnnounceTime(NodeId node, int64_t time_in_seconds)
{
    LOCK_PEER();
    CNodeState *state = State(node);
    if (state) state->m_last_block_announcement = time_in_seconds;
}

// Returns true for outbound peers, excluding manual connections, feelers, and
// one-shots
static bool IsOutboundDisconnectionCandidate(const CNode *node)
{
    return !(node->fInbound || node->m_manual_connection || node->fFeeler || node->fOneShot);
}

void PeerLogicValidation::InitializeNode(CNode *pnode) {
    CAddress addr = pnode->addr;
    std::string addrName = pnode->GetAddrName();
    NodeId nodeid = pnode->GetId();
    {
        LOCK_PEER();
        mapNodeState.emplace_hint(mapNodeState.end(), std::piecewise_construct, std::forward_as_tuple(nodeid), std::forward_as_tuple(addr, std::move(addrName), pnode->fInbound, pnode->m_manual_connection));
        assert(g_txrequest.Count(nodeid) == 0);
    }
    if(!pnode->fInbound)
        PushNodeVersion(pnode, connman, GetTime());
}

void PeerLogicValidation::FinalizeNode(NodeId nodeid, bool& fUpdateConnectionTime) {
    fUpdateConnectionTime = false;
    LOCK_PEER();
    CNodeState *state = State(nodeid);
    assert(state != nullptr);

    if (state->fSyncStarted)
        nSyncStarted--;

    if (state->nMisbehavior == 0 && state->fCurrentlyConnected) {
        fUpdateConnectionTime = true;
    }

    for (const QueuedBlock& entry : state->vBlocksInFlight) {
        mapBlocksInFlight.erase(entry.hash);
    }
    EraseOrphansFor(nodeid);
    g_txrequest.DisconnectedPeer(nodeid);
    nPreferredDownload -= state->fPreferredDownload;
    nPeersWithValidatedDownloads -= (state->nBlocksInFlightValidHeaders != 0);
    assert(nPeersWithValidatedDownloads >= 0);
    g_outbound_peers_with_protect_from_disconnect -= state->m_chain_sync.m_protect;
    assert(g_outbound_peers_with_protect_from_disconnect >= 0);
    g_wtxid_relay_peers -= state->m_wtxid_relay;
    assert(g_wtxid_relay_peers >= 0);

    mapNodeState.erase(nodeid);

    if (mapNodeState.empty()) {
        // Do a consistency check after the last peer is removed.
        assert(mapBlocksInFlight.empty());
        assert(nPreferredDownload == 0);
        assert(nPeersWithValidatedDownloads == 0);
        assert(g_outbound_peers_with_protect_from_disconnect == 0);
        assert(g_wtxid_relay_peers == 0);
        assert(g_txrequest.Size() == 0);
    }
    LogPrint(BCLog::NET, "Cleared nodestate for peer=%d\n", nodeid);
}

bool GetNodeStateStats(NodeId nodeid, CNodeStateStats &stats) {
    LOCK_PEER();
    CNodeState *state = State(nodeid);
    if (state == nullptr)
        return false;
    stats.nMisbehavior = state->nMisbehavior;
    {
        // The heights are read from the CBlockIndex objects, which are guarded
        // by cs_main (g_cs_peer_state is the outer lock here).
        LOCK(cs_main);
        stats.nSyncHeight = state->pindexBestKnownBlock ? state->pindexBestKnownBlock->nHeight : -1;
        stats.nCommonHeight = state->pindexLastCommonBlock ? state->pindexLastCommonBlock->nHeight : -1;
        for (const QueuedBlock& queue : state->vBlocksInFlight) {
            if (queue.pindex)
                stats.vHeightInFlight.push_back(queue.pindex->nHeight);
        }
    }
    return true;
}

//////////////////////////////////////////////////////////////////////////////
//
// Orphan transaction pool (node::TxOrphanage)
//
// The orphan pool is a node::TxOrphanage instance (see src/node/txorphanage.h) that is
// externally synchronized by g_cs_orphans. It provides per-peer accounting, so that a peer
// that floods the node with orphans cannot evict the orphans of other peers, and it keeps
// track of all announcers of an orphan, so that a disconnecting peer only loses its own
// announcement.
//

namespace {
/**
 * The global orphan transaction pool.
 *
 * The pool is intentionally never destroyed: it is accessed during the shutdown sequence as
 * well (e.g. when the last peer disconnects), and destroying it at exit would make its
 * lifetime depend on the static destruction order. The memory is reclaimed by the OS when the
 * process exits.
 */
node::TxOrphanage& OrphanageInstance()
{
    static node::TxOrphanage* orphanage = node::MakeTxOrphanage().release();
    return *orphanage;
}
} // namespace

node::TxOrphanage& GetOrphanage()
{
    return OrphanageInstance();
}

static void AddToCompactExtraTransactions(const CTransactionRef& tx) EXCLUSIVE_LOCKS_REQUIRED(g_cs_orphans)
{
    size_t max_extra_txn = gArgs.GetArg("-blockreconstructionextratxn", DEFAULT_BLOCK_RECONSTRUCTION_EXTRA_TXN);
    if (max_extra_txn <= 0)
        return;
    if (!vExtraTxnForCompact.size())
        vExtraTxnForCompact.resize(max_extra_txn);
    vExtraTxnForCompact[vExtraTxnForCompactIt] = std::make_pair(tx->GetWitnessHash(), tx);
    vExtraTxnForCompactIt = (vExtraTxnForCompactIt + 1) % max_extra_txn;
}

bool AddOrphanTx(const CTransactionRef& tx, NodeId peer) EXCLUSIVE_LOCKS_REQUIRED(g_cs_orphans)
{
    // The orphanage rejects transactions that are too large and transactions that are already
    // known. It returns true only if the transaction was not known before.
    if (!GetOrphanage().AddTx(tx, peer)) return false;

    AddToCompactExtraTransactions(tx);
    return true;
}

int static EraseOrphanTx(uint256 hash) EXCLUSIVE_LOCKS_REQUIRED(g_cs_orphans)
{
    return GetOrphanage().EraseTxByTxid(hash) ? 1 : 0;
}

void EraseOrphansFor(NodeId peer)
{
    LOCK_ORPHANS();
    // Only the announcement of the given peer is removed: an orphan that was announced by
    // other peers as well survives the disconnect of this peer.
    GetOrphanage().EraseForPeer(peer);
}

/** Remove all orphan announcements that expired (chain specific). */
static void SweepExpiredOrphans()
{
    LOCK_ORPHANS();
    GetOrphanage().ExpireOrphans(GetTime());
}

unsigned int LimitOrphanTxSize(unsigned int nMaxOrphans)
{
    LOCK_ORPHANS();

    unsigned int nEvicted = 0;
    static int64_t nNextSweep;
    int64_t nNow = GetTime();
    if (nNextSweep <= nNow) {
        // Sweep out expired orphan pool entries:
        nEvicted += GetOrphanage().ExpireOrphans(nNow);
        // Sweep again 5 minutes later in order to batch the linear scan.
        nNextSweep = nNow + ORPHAN_TX_EXPIRE_INTERVAL;
    }
    // Enforce the global orphan count limit (-maxorphantx). The eviction only affects the
    // announcements of the peer that is exceeding its share of the limit, so that no peer can
    // trigger the eviction of another peer's orphans.
    nEvicted += GetOrphanage().LimitOrphanCount(nMaxOrphans);
    return nEvicted;
}

/**
 * Mark a misbehaving peer to be banned depending upon the value of `-banscore`.
 */
void Misbehaving(NodeId pnode, int howmuch, const std::string& message) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state)
{
    if (howmuch == 0)
        return;

    CNodeState *state = State(pnode);
    if (state == nullptr)
        return;

    state->nMisbehavior += howmuch;
    int banscore = gArgs.GetArg("-banscore", DEFAULT_BANSCORE_THRESHOLD);
    std::string message_prefixed = message.empty() ? "" : (": " + message);
    if (state->nMisbehavior >= banscore && state->nMisbehavior - howmuch < banscore)
    {
        LogPrint(BCLog::NET, "%s: %s peer=%d (%d -> %d) BAN THRESHOLD EXCEEDED%s\n", __func__, state->name, pnode, state->nMisbehavior-howmuch, state->nMisbehavior, message_prefixed);
        state->fShouldBan = true;
    } else
        LogPrint(BCLog::NET, "%s: %s peer=%d (%d -> %d)%s\n", __func__, state->name, pnode, state->nMisbehavior-howmuch, state->nMisbehavior, message_prefixed);
}

/**
 * Returns true if the given validation state result may result in a peer
 * banning/disconnecting us. We use this to determine which unaccepted
 * transactions from a whitelisted peer that we can safely relay.
 */
static bool TxRelayMayResultInDisconnect(const CValidationState& state)
{
    assert(IsTransactionReason(state.GetReason()));
    return state.GetReason() == ValidationInvalidReason::CONSENSUS;
}

/**
 * Determine whether the given invalid reason would lead to a punishment of
 * the peer, without touching any peer state.
 *
 * This is used on the validation thread (where the peer state must not be
 * touched, see the lock hierarchy in the file header) to decide whether the
 * orphan processing loop has to stop processing further orphans of the same
 * peer.
 */
static bool ShouldPunishNode(ValidationInvalidReason reason, bool via_compact_block)
{
    switch (reason) {
    case ValidationInvalidReason::CONSENSUS:
    case ValidationInvalidReason::BLOCK_MUTATED:
        return !via_compact_block;
    case ValidationInvalidReason::CACHED_INVALID:
        // The peer state decides whether an inbound / manual peer is punished
        // as well; assume the worst case here.
        return true;
    case ValidationInvalidReason::BLOCK_INVALID_HEADER:
    case ValidationInvalidReason::BLOCK_CHECKPOINT:
    case ValidationInvalidReason::BLOCK_INVALID_PREV:
    case ValidationInvalidReason::BLOCK_MISSING_PREV:
        return true;
    default:
        return false;
    }
}

/**
 * Potentially ban a node based on the contents of a CValidationState object
 *
 * @param[in] via_compact_block: this bool is passed in because net_processing should
 * punish peers differently depending on whether the data was provided in a compact
 * block message or not. If the compact block had a valid header, but contained invalid
 * txs, the peer should not be punished. See BIP 152.
 *
 * @return Returns true if the peer was punished (probably disconnected)
 *
 * Changes here may need to be reflected in TxRelayMayResultInDisconnect().
 */
static bool MaybePunishNode(NodeId nodeid, ValidationInvalidReason reason, bool via_compact_block, const std::string& message = "") {
    LOCK_PEER();
    switch (reason) {
    case ValidationInvalidReason::NONE:
        break;
    // The node is providing invalid data:
    case ValidationInvalidReason::CONSENSUS:
    case ValidationInvalidReason::BLOCK_MUTATED:
        if (!via_compact_block) {
            Misbehaving(nodeid, 100, message);
            return true;
        }
        break;
    case ValidationInvalidReason::CACHED_INVALID:
        {
            CNodeState *node_state = State(nodeid);
            if (node_state == nullptr) {
                break;
            }

            // Ban outbound (but not inbound) peers if on an invalid chain.
            // Exempt HB compact block peers and manual connections.
            if (!via_compact_block && !node_state->m_is_inbound && !node_state->m_is_manual_connection) {
                Misbehaving(nodeid, 100, message);
                return true;
            }
            break;
        }
    case ValidationInvalidReason::BLOCK_INVALID_HEADER:
    case ValidationInvalidReason::BLOCK_CHECKPOINT:
    case ValidationInvalidReason::BLOCK_INVALID_PREV:
        {
            Misbehaving(nodeid, 100, message);
        }
        return true;
    case ValidationInvalidReason::BLOCK_INVALID_HEADER_VERSION:
        {
            // The peer is running software that does not signal the masternode version gate
            // (VERSION_BIT_BALANCE_OVERFLOW). This is a version skew and not a misbehaviour of
            // the peer, so it is not punished here. Punishing it would ban every peer that has
            // not upgraded yet and would isolate the node from the whole network.
            LogPrint(BCLog::NET, "peer=%d: header rejected by the masternode version gate, peer software is too old: %s\n", nodeid, message);
            // Count the rejected headers for the operator diagnostic of a version-gated
            // chain stall. This does not change the misbehaviour handling of the peer.
            g_version_gate_rejected_headers.fetch_add(1, std::memory_order_relaxed);
        }
        return false;
    // Conflicting (but not necessarily invalid) data or different policy:
    case ValidationInvalidReason::BLOCK_MISSING_PREV:
        {
            // TODO: Handle this much more gracefully (10 DoS points is super arbitrary)
            Misbehaving(nodeid, 10, message);
        }
        return true;
    case ValidationInvalidReason::RECENT_CONSENSUS_CHANGE:
    case ValidationInvalidReason::BLOCK_TIME_FUTURE:
    case ValidationInvalidReason::TX_NOT_STANDARD:
    case ValidationInvalidReason::TX_INPUTS_NOT_STANDARD:
    case ValidationInvalidReason::TX_MISSING_INPUTS:
    case ValidationInvalidReason::TX_PREMATURE_SPEND:
    case ValidationInvalidReason::TX_WITNESS_MUTATED:
    case ValidationInvalidReason::TX_WITNESS_STRIPPED:
    case ValidationInvalidReason::TX_CONFLICT:
    case ValidationInvalidReason::TX_MEMPOOL_POLICY:
    case ValidationInvalidReason::TX_RECONSIDERABLE:
        break;
    }
    if (message != "") {
        LogPrint(BCLog::NET, "peer=%d: %s\n", nodeid, message);
    }
    return false;
}

//////////////////////////////////////////////////////////////////////////////
//
// Deferred peer actions
//
// The validation thread must never touch the peer state: it runs with cs_main
// held (e.g. from CChainState::ConnectTip() -> BlockChecked() or
// CChainState::AcceptBlock() -> NewPoWValidBlock()) and acquiring
// g_cs_peer_state there would invert the lock order documented in the file
// header (R1).
//
// Instead, the validation thread only hands *plain data* over to the
// message-handler thread, which applies the peer-side effects while holding
// g_cs_peer_state. The queue itself is guarded by a strict leaf lock (R2), so
// no thread can ever hold it while waiting for another lock.
//////////////////////////////////////////////////////////////////////////////

namespace {

/** The kinds of peer-side actions the validation thread hands over. */
enum class DeferredActionType {
    /** A block was checked: apply the peer-side effects (punish / announce). */
    BlockChecked,
    /** A new PoW-valid block arrived: announce it as a compact block. */
    AnnounceCompactBlock,
    /** Increase the misbehaviour score of a peer. */
    PunishNode,
    /** Insert a transaction into the recent-rejects filter. */
    InsertRecentReject,
};

struct DeferredAction {
    DeferredActionType type;

    // BlockChecked / InsertRecentReject
    uint256 hash;
    uint256 wtxid;
    bool is_valid{false};
    bool is_invalid{false};
    ValidationInvalidReason reason{ValidationInvalidReason::NONE};

    // AnnounceCompactBlock
    const CBlockIndex* pindex{nullptr};
    std::shared_ptr<const CBlockHeaderAndShortTxIDs> cmpctblock;
    bool fWitnessEnabled{false};

    // PunishNode
    NodeId nodeid{-1};
    bool via_compact_block{false};
    std::string message;
};

/** Strict leaf lock (R2): it is never held while another lock is acquired. */
Mutex g_cs_deferred_actions;
/** The queued deferred actions. */
std::vector<DeferredAction> g_deferred_actions;

/** Hard cap for the deferred-action queue (protection against unbounded growth). */
static constexpr size_t MAX_DEFERRED_ACTIONS = 10000;

} // namespace

/** Queue a peer-side action for the message-handler thread. */
static void EnqueueDeferredAction(CConnman* connman, DeferredAction&& action)
{
    {
        LOCK(g_cs_deferred_actions);
        if (g_deferred_actions.size() >= MAX_DEFERRED_ACTIONS) {
            LogPrint(BCLog::NET, "deferred action queue is full (%u entries), dropping action\n", (unsigned int)g_deferred_actions.size());
            return;
        }
        g_deferred_actions.push_back(std::move(action));
    }
    if (connman != nullptr) {
        connman->WakeMessageHandler();
    }
}








//////////////////////////////////////////////////////////////////////////////
//
// blockchain -> download logic notification
//

// To prevent fingerprinting attacks, only send blocks/headers outside of the
// active chain if they are no more than a month older (both in time, and in
// best equivalent proof of work) than the best header chain we know about and
// we fully-validated them at some point.
static bool BlockRequestAllowed(const CBlockIndex* pindex, const Consensus::Params& consensusParams) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    AssertLockHeld(cs_main);
    if (::ChainActive().Contains(pindex)) return true;
    return pindex->IsValid(BLOCK_VALID_SCRIPTS) && (pindexBestHeader != nullptr) &&
        (pindexBestHeader->GetBlockTime() - pindex->GetBlockTime() < STALE_RELAY_AGE_LIMIT) &&
        (GetBlockProofEquivalentTime(*pindexBestHeader, *pindex, *pindexBestHeader, consensusParams) < STALE_RELAY_AGE_LIMIT);
}

PeerLogicValidation::PeerLogicValidation(CConnman* connmanIn, BanMan* banman, CScheduler &scheduler)
    : connman(connmanIn), m_banman(banman), m_stale_tip_check_time(0) {
    // Initialize global variables that cannot be constructed at startup.
    recentRejects.reset(new CRollingBloomFilter(120000, 0.000001));
    recentRejectsReconsiderable.reset(new CRollingBloomFilter(120000, 0.000001));
    {
        LOCK(cs_recent_confirmed);
        recentConfirmed.reset(new CRollingBloomFilter(RECENT_CONFIRMED_FILTER_SIZE, 0.000001));
    }

    const Consensus::Params& consensusParams = Params().GetConsensus();
    // Stale tip checking and peer eviction are on two different timers, but we
    // don't want them to get out of sync due to drift in the scheduler, so we
    // combine them in one function and schedule at the quicker (peer-eviction)
    // timer.
    static_assert(EXTRA_PEER_CHECK_INTERVAL < STALE_CHECK_INTERVAL, "peer eviction timer should be less than stale tip check timer");
    scheduler.scheduleEvery(std::bind(&PeerLogicValidation::CheckForStaleTipAndEvictPeers, this, consensusParams), EXTRA_PEER_CHECK_INTERVAL * 1000);
    // Operator diagnostic for a chain that is stalled above the masternode version gate.
    scheduler.scheduleEvery(std::bind(&PeerLogicValidation::CheckForMasternodeVersionGateStall, this, consensusParams), MN_VERSION_GATE_STALL_CHECK_INTERVAL * 1000);
    // Periodically sweep expired orphans out of the orphan pool. Without this, expired orphans
    // would only be removed when a new orphan arrives, and they would occupy the orphan budget
    // in the meantime.
    scheduler.scheduleEvery(SweepExpiredOrphans, ORPHAN_TX_EXPIRE_INTERVAL * 1000);
}

void static ProcessOrphanTx(CConnman* connman, std::set<uint256>& orphan_work_set, std::list<CTransactionRef>& removed_txn, const CChainParams& chainparams) EXCLUSIVE_LOCKS_REQUIRED(cs_main, g_cs_orphans);

/**
 * Evict orphan txn pool entries (EraseOrphanTx) based on a newly connected
 * block, and re-evaluate orphans whose missing parents were confirmed.
 * Also save the time of the last tip update and possibly reduce the dynamic
 * block stalling timeout.
 */
void PeerLogicValidation::BlockConnected(const std::shared_ptr<const CBlock>& pblock, const CBlockIndex* pindex, const std::vector<CTransactionRef>& vtxConflicted) {
    // In case the dynamic timeout was doubled once or more, reduce it slowly back to its default value
    auto stalling_timeout = m_block_stalling_timeout.load();
    if (stalling_timeout != BLOCK_STALLING_TIMEOUT_DEFAULT) {
        const auto new_timeout = NextStallingTimeoutAfterBlock(stalling_timeout);
        if (m_block_stalling_timeout.compare_exchange_strong(stalling_timeout, new_timeout)) {
            LogPrint(BCLog::NET, "Decreased stalling timeout to %d seconds\n", (int)new_timeout.count());
        }
    }

    {
        LOCK(cs_recent_confirmed);
        if (recentConfirmed) {
            for (const CTransactionRef& ptx : pblock->vtx) {
                recentConfirmed->insert(ptx->GetHash());
                if (ptx->HasWitness()) {
                    recentConfirmed->insert(ptx->GetWitnessHash());
                }
            }
        }
    }

    std::set<uint256> orphan_work_set;
    {
        LOCK_ORPHANS();

        // Erase orphan transactions included or precluded by this block
        GetOrphanage().EraseForBlock(*pblock);

        // Queue remaining orphans whose missing parent outputs were just confirmed by this block
        for (const CTransactionRef& ptx : pblock->vtx) {
            for (const auto& [child_txid, child_peer] : GetOrphanage().GetChildren(ptx)) {
                orphan_work_set.insert(child_txid);
            }
        }
    }

    if (!orphan_work_set.empty()) {
        std::list<CTransactionRef> removed_txn;
        LOCK_CHAIN();
        LOCK_ORPHANS();
        while (!orphan_work_set.empty()) {
            ProcessOrphanTx(connman, orphan_work_set, removed_txn, Params());
        }
        for (const CTransactionRef& removedTx : removed_txn) {
            AddToCompactExtraTransactions(removedTx);
        }
    }

    g_last_tip_update = GetTime();
}

// All of the following cache a recent block, and are protected by cs_most_recent_block
static CCriticalSection cs_most_recent_block;
static std::shared_ptr<const CBlock> most_recent_block GUARDED_BY(cs_most_recent_block);
static std::shared_ptr<const CBlockHeaderAndShortTxIDs> most_recent_compact_block GUARDED_BY(cs_most_recent_block);
static uint256 most_recent_block_hash GUARDED_BY(cs_most_recent_block);
static bool fWitnessesPresentInMostRecentCompactBlock GUARDED_BY(cs_most_recent_block);

/**
 * Maintain state about the best-seen block and fast-announce a compact block
 * to compatible peers.
 */
void PeerLogicValidation::NewPoWValidBlock(const CBlockIndex *pindex, const std::shared_ptr<const CBlock>& pblock) {
    std::shared_ptr<const CBlockHeaderAndShortTxIDs> pcmpctblock = std::make_shared<const CBlockHeaderAndShortTxIDs> (*pblock, true);

    // The chain-side work stays in the validation thread; the announcement
    // itself is a peer-side effect and is handed over to the message-handler
    // thread (the validation thread must not touch the peer state, see the
    // lock hierarchy in the file header).
    bool fWitnessEnabled = false;
    uint256 hashBlock(pblock->GetHash());
    {
        LOCK(cs_main);

        static int nHighestFastAnnounce = 0;
        if (pindex->nHeight <= nHighestFastAnnounce)
            return;
        nHighestFastAnnounce = pindex->nHeight;

        fWitnessEnabled = IsWitnessEnabled(pindex->pprev, Params().GetConsensus());

        {
            LOCK(cs_most_recent_block);
            most_recent_block_hash = hashBlock;
            most_recent_block = pblock;
            most_recent_compact_block = pcmpctblock;
            fWitnessesPresentInMostRecentCompactBlock = fWitnessEnabled;
        }
    } // release cs_main

    DeferredAction action;
    action.type = DeferredActionType::AnnounceCompactBlock;
    action.hash = hashBlock;
    action.pindex = pindex;
    action.cmpctblock = pcmpctblock;
    action.fWitnessEnabled = fWitnessEnabled;
    EnqueueDeferredAction(connman, std::move(action));
}

/**
 * Update our best height and announce any block hashes which weren't previously
 * in ::ChainActive() to our peers.
 */
void PeerLogicValidation::UpdatedBlockTip(const CBlockIndex *pindexNew, const CBlockIndex *pindexFork, bool fInitialDownload) {
    const int nNewHeight = pindexNew->nHeight;
    connman->SetBestHeight(nNewHeight);

    SetServiceFlagsIBDCache(!fInitialDownload);
    if (!fInitialDownload) {
        // Find the hashes of all blocks that weren't previously in the best chain.
        std::vector<uint256> vHashes;
        const CBlockIndex *pindexToAnnounce = pindexNew;
        while (pindexToAnnounce != pindexFork) {
            vHashes.push_back(pindexToAnnounce->GetBlockHash());
            pindexToAnnounce = pindexToAnnounce->pprev;
            if (vHashes.size() == MAX_BLOCKS_TO_ANNOUNCE) {
                // Limit announcements in case of a huge reorganization.
                // Rely on the peer's synchronization mechanism in that case.
                break;
            }
        }
        // Relay inventory, but don't relay old inventory during initial block download.
        connman->ForEachNode([nNewHeight, &vHashes](CNode* pnode) {
            if (nNewHeight > (pnode->nStartingHeight != -1 ? pnode->nStartingHeight - 2000 : 0)) {
                for (const uint256& hash : reverse_iterate(vHashes)) {
                    pnode->PushBlockHash(hash);
                }
            }
        });
        connman->WakeMessageHandler();
    }
}

/**
 * Handle invalid block rejection and consequent peer banning, maintain which
 * peers announce compact blocks.
 */
void PeerLogicValidation::BlockChecked(const CBlock& block, const CValidationState& state) {
    // This callback may run on the validation thread with cs_main held (e.g.
    // from CChainState::ConnectTip()), so the peer-side effects are handed
    // over to the message-handler thread instead of being applied here.
    DeferredAction action;
    action.type = DeferredActionType::BlockChecked;
    action.hash = block.GetHash();
    action.is_valid = state.IsValid();
    action.is_invalid = state.IsInvalid();
    action.reason = state.GetReason();
    EnqueueDeferredAction(connman, std::move(action));
}

//////////////////////////////////////////////////////////////////////////////
//
// Messages
//


static void InsertRecentReject(const CTransaction& tx, ValidationInvalidReason reason) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state)
{
    assert(recentRejects);
    assert(recentRejectsReconsiderable);
    if (reason == ValidationInvalidReason::TX_RECONSIDERABLE) {
        // Store only wtxid (never legacy txid) so malleated variants are not
        // conflated and orphan parent fetches by txid can still reconsider it.
        recentRejectsReconsiderable->insert(tx.GetWitnessHash());
        return;
    }
    recentRejects->insert(tx.GetWitnessHash());
    // When inputs failed policy (independent of witness), also suppress legacy
    // txid announcements and orphan parent fetches by txid.
    if (reason == ValidationInvalidReason::TX_INPUTS_NOT_STANDARD && tx.HasWitness()) {
        recentRejects->insert(tx.GetHash());
    }
}

/** Insert a transaction into the recent-rejects filter from plain data only.
 *
 *  This is used by the deferred-action queue, which cannot carry a
 *  CTransaction around. */
static void InsertRecentRejectHashes(const uint256& wtxid, const uint256& txid, ValidationInvalidReason reason) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state)
{
    assert(recentRejects);
    assert(recentRejectsReconsiderable);
    if (reason == ValidationInvalidReason::TX_RECONSIDERABLE) {
        recentRejectsReconsiderable->insert(wtxid);
        return;
    }
    recentRejects->insert(wtxid);
    // When inputs failed policy (independent of witness), also suppress legacy
    // txid announcements and orphan parent fetches by txid. A wtxid that
    // differs from the txid means that the transaction carries a witness.
    if (reason == ValidationInvalidReason::TX_INPUTS_NOT_STANDARD && txid != wtxid) {
        recentRejects->insert(txid);
    }
}

bool static AlreadyHave(const CInv& inv, bool include_reconsiderable = true) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state)
{
    switch (inv.type)
    {
    case MSG_TX:
    case MSG_WITNESS_TX:
    case MSG_WTX:
        {
            assert(recentRejects);
            assert(recentRejectsReconsiderable);
            {
                // If the chain tip has changed previously rejected transactions
                // might be now valid, e.g. due to a nLockTime'd tx becoming valid,
                // or a double-spend. Reset the rejects filter and give those
                // txs a second chance.
                // The tip is read under cs_main; g_cs_peer_state is the outer lock.
                LOCK(cs_main);
                if (::ChainActive().Tip()->GetBlockHash() != hashRecentRejectsChainTip)
                {
                    hashRecentRejectsChainTip = ::ChainActive().Tip()->GetBlockHash();
                    recentRejects->reset();
                    recentRejectsReconsiderable->reset();
                }
            }

            {
                LOCK_ORPHANS();
                if (inv.IsMsgWtx() ? GetOrphanage().HaveTx(Wtxid::FromUint256(inv.hash)) : GetOrphanage().HaveTxByTxid(inv.hash)) return true;
            }
            const GenTxid gtxid = ToGenTxid(inv);
            bool fRecentConfirmed = false;
            {
                LOCK(cs_recent_confirmed);
                fRecentConfirmed = recentConfirmed && recentConfirmed->contains(inv.hash);
            }

            if (fRecentConfirmed ||
                recentRejects->contains(inv.hash) ||
                (include_reconsiderable && recentRejectsReconsiderable->contains(inv.hash)) ||
                mempool.exists(gtxid)) {
                return true;
            }
            if (!gtxid.IsWtxid()) {
                LOCK(cs_main);
                const CCoinsViewCache& coins_cache = ::ChainstateActive().CoinsTip();
                // Best effort: only try output 0 and 1
                return coins_cache.HaveCoinInCache(COutPoint(inv.hash, 0)) ||
                       coins_cache.HaveCoinInCache(COutPoint(inv.hash, 1));
            }
            return false;
        }
    case MSG_BLOCK:
    case MSG_WITNESS_BLOCK:
        {
            LOCK(cs_main);
            return LookupBlockIndex(inv.hash) != nullptr;
        }

    case MSG_ANCHOR_AUTH:
        {
            LOCK(cs_main);
            return panchorauths->GetAuth(inv.hash) != nullptr;
        }
    case MSG_ANCHOR_CONFIRM:
        {
            LOCK(cs_main);
            return panchorAwaitingConfirms->GetConfirm(inv.hash) != nullptr;
        }
    }
    // Don't know what it is, just say we already got one
    return true;
}

/** Apply the peer-side effects of the queued deferred actions.
 *
 *  This runs on the message-handler thread, where the peer state may be
 *  touched. The queue lock is released before the actions are executed (R2),
 *  so no thread can hold it while waiting for g_cs_peer_state or cs_main. */
static void ProcessDeferredActions(CConnman* connman)
{
    std::vector<DeferredAction> actions;
    {
        LOCK(g_cs_deferred_actions);
        actions.swap(g_deferred_actions);
    }

    for (const DeferredAction& action : actions) {
        switch (action.type) {
        case DeferredActionType::BlockChecked: {
            LOCK_PEER();
            std::map<uint256, std::pair<NodeId, bool>>::iterator it = mapBlockSource.find(action.hash);

            // If the block failed validation, we know where it came from and we're still connected
            // to that peer, maybe punish.
            if (action.is_invalid &&
                it != mapBlockSource.end() &&
                State(it->second.first)) {
                    MaybePunishNode(/*nodeid=*/ it->second.first, action.reason, /*via_compact_block=*/ !it->second.second);
            }
            // Check that:
            // 1. The block is valid
            // 2. We're not in initial block download
            // 3. This is currently the best block we're aware of. We haven't updated
            //    the tip yet so we have no way to check this directly here. Instead we
            //    just check that there are currently no other blocks in flight.
            else if (action.is_valid) {
                bool fInitialBlockDownload;
                {
                    LOCK(cs_main);
                    fInitialBlockDownload = ::ChainstateActive().IsInitialBlockDownload();
                }
                if (!fInitialBlockDownload &&
                    mapBlocksInFlight.count(action.hash) == mapBlocksInFlight.size()) {
                    if (it != mapBlockSource.end()) {
                        MaybeSetPeerAsAnnouncingHeaderAndIDs(it->second.first, connman);
                    }
                }
            }
            if (it != mapBlockSource.end())
                mapBlockSource.erase(it);
            break;
        }
        case DeferredActionType::AnnounceCompactBlock: {
            if (!action.cmpctblock || action.pindex == nullptr) break;
            std::vector<NodeId> vAnnounceNodes;
            {
                LOCK_PEER();
                LOCK_CHAIN();
                connman->ForEachNode([&vAnnounceNodes, &action](CNode* pnode) {
                    if (pnode->nVersion < INVALID_CB_NO_BAN_VERSION || pnode->fDisconnect)
                        return;
                    ProcessBlockAvailability(pnode->GetId());
                    CNodeState *state = State(pnode->GetId());
                    if (state == nullptr) return;
                    // If the peer has, or we announced to them the previous block already,
                    // but we don't think they have this one, go ahead and announce it
                    if (state->fPreferHeaderAndIDs && (!action.fWitnessEnabled || state->fWantsCmpctWitness) &&
                            !PeerHasHeader(state, action.pindex) && PeerHasHeader(state, action.pindex->pprev)) {

                        vAnnounceNodes.push_back(pnode->GetId());
                    }
                });
            } // release cs_main before pushing the compact blocks

            if (vAnnounceNodes.empty())
                break;

            const CNetMsgMaker msgMaker(PROTOCOL_VERSION);
            connman->ForEachNode([&vAnnounceNodes, &action, &msgMaker, connman](CNode* pnode) {
                if (std::find(vAnnounceNodes.begin(), vAnnounceNodes.end(), pnode->GetId()) == vAnnounceNodes.end())
                    return;

                LogPrint(BCLog::NET, "%s sending header-and-ids %s to peer=%d\n", "PeerLogicValidation::NewPoWValidBlock",
                        action.hash.ToString(), pnode->GetId());
                connman->PushMessage(pnode, msgMaker.Make(NetMsgType::CMPCTBLOCK, *action.cmpctblock));
            });

            {
                LOCK_PEER();
                for (const NodeId& nodeid : vAnnounceNodes) {
                    CNodeState *state = State(nodeid);
                    if (state != nullptr) {
                        state->pindexBestHeaderSent = action.pindex;
                    }
                }
            }
            break;
        }
        case DeferredActionType::PunishNode: {
            MaybePunishNode(action.nodeid, action.reason, action.via_compact_block, action.message);
            break;
        }
        case DeferredActionType::InsertRecentReject: {
            LOCK_PEER();
            InsertRecentRejectHashes(action.wtxid, action.hash, action.reason);
            break;
        }
        }
    }
}

void RelayGetAnchorAuths(const uint256& lowHash, const uint256& highHash, CConnman& connman)
{
    connman.ForEachNode([&lowHash, &highHash, &connman](CNode* pnode)
    {
        const CNetMsgMaker msgMaker(pnode->GetSendVersion());
        LogPrint(BCLog::ANCHORING, "send getauths: from hash: %s to hash: %s, peer=%d\n", lowHash.ToString(), highHash.ToString(), pnode->GetId());
        connman.PushMessage(pnode, msgMaker.Make(NetMsgType::GETANCHORAUTHS, lowHash, highHash));
    });
}

void RelayAnchorAuths(std::vector<CInv> const & vInv, CConnman& connman, CNode* skipNode)
{
    connman.ForEachNode([&vInv, &connman, &skipNode](CNode* pnode)
    {
        if (pnode != skipNode) {
            const CNetMsgMaker msgMaker(pnode->GetSendVersion());
            if (vInv.size() == 1) {
                LogPrint(BCLog::ANCHORING, "send inv: auth, hash: %s, peer=%d\n", vInv[0].hash.ToString(), pnode->GetId());
            }
            else {
                LogPrint(BCLog::ANCHORING, "send invs: auths, count = %i, peer=%d\n", vInv.size(), pnode->GetId());
            }
            connman.PushMessage(pnode, msgMaker.Make(NetMsgType::INV, vInv));
        }
    });
}

void ResyncHeaders(CConnman & connman)
{
    LOCK_PEER();
    connman.ForEachNode([](CNode* pnode)
    {
        LogPrintf("Ask for initial resync for peer=%d\n", pnode->GetId());
        CNodeState *state = State(pnode->GetId());
        if (state == nullptr) return;
        state->pindexBestKnownBlock = nullptr;
        state->pindexLastCommonBlock = nullptr;
        state->fSyncStarted = false;
    });
}

void RelayAnchorConfirm(const uint256& hash, CConnman& connman, CNode* skipNode)
{
    CInv inv(MSG_ANCHOR_CONFIRM, hash);
    connman.ForEachNode([&inv, &connman, &skipNode](CNode* pnode)
    {
        if (pnode != skipNode) {
            const CNetMsgMaker msgMaker(pnode->GetSendVersion());
            LogPrint(BCLog::ANCHORING, "%s: inv: confirm message, hash: %s, peer=%d\n", __func__, inv.hash.ToString(), pnode->GetId());
            connman.PushMessage(pnode, msgMaker.Make(NetMsgType::INV, std::vector<CInv>{inv}));
//           pnode->PushInventory(inv);
        }
    });
}

void RelayTransaction(const uint256& txid, const CConnman& connman)
{
    CInv inv(MSG_TX, txid);
    connman.ForEachNode([&inv](CNode* pnode)
    {
        if (!pnode->IsBlockOnlyConn()) {
            pnode->PushInventory(inv);
        }
    });
}

static void RelayAddress(const CAddress& addr, bool fReachable, CConnman* connman)
{
    // Addresses without a legacy (pre-BIP155) representation - Tor v3 onion
    // addresses and I2P destinations - cannot be serialized into the v1 ADDR
    // message. They are only relayed to the peers that announced the support
    // for the BIP155 address relay with a "sendaddrv2" message.
    unsigned int nRelayNodes = fReachable ? 2 : 1; // limited relaying of addresses outside our network(s)

    // Relay to a limited number of other nodes
    // Use deterministic randomness to send to the same nodes for 24 hours
    // at a time so the addrKnowns of the chosen nodes prevent repeats
    uint64_t hashAddr = addr.GetHash();
    const CSipHasher hasher = connman->GetDeterministicRandomizer(RANDOMIZER_ID_ADDRESS_RELAY).Write(hashAddr << 32).Write((GetTime() + hashAddr) / (24*60*60));
    FastRandomContext insecure_rand;

    std::array<std::pair<uint64_t, CNode*>,2> best{{{0, nullptr}, {0, nullptr}}};
    assert(nRelayNodes <= best.size());

    auto sortfunc = [&best, &hasher, nRelayNodes, &addr](CNode* pnode) {
        if (!pnode->IsBlockOnlyConn() && pnode->nVersion >= CADDR_TIME_VERSION && pnode->IsAddrCompatible(addr)) {
            uint64_t hashKey = CSipHasher(hasher).Write(pnode->GetId()).Finalize();
            for (unsigned int i = 0; i < nRelayNodes; i++) {
                 if (hashKey > best[i].first) {
                     std::copy(best.begin() + i, best.begin() + nRelayNodes - 1, best.begin() + i + 1);
                     best[i] = std::make_pair(hashKey, pnode);
                     break;
                 }
            }
        }
    };

    auto pushfunc = [&addr, &best, nRelayNodes, &insecure_rand] {
        for (unsigned int i = 0; i < nRelayNodes && best[i].first != 0; i++) {
            best[i].second->PushAddress(addr, insecure_rand);
        }
    };

    connman->ForEachNodeThen(std::move(sortfunc), std::move(pushfunc));
}

void static ProcessGetBlockData(CNode* pfrom, const CChainParams& chainparams, const CInv& inv, CConnman* connman)
{
    bool send = false;
    std::shared_ptr<const CBlock> a_recent_block;
    std::shared_ptr<const CBlockHeaderAndShortTxIDs> a_recent_compact_block;
    bool fWitnessesPresentInARecentCompactBlock;
    const Consensus::Params& consensusParams = chainparams.GetConsensus();
    {
        LOCK(cs_most_recent_block);
        a_recent_block = most_recent_block;
        a_recent_compact_block = most_recent_compact_block;
        fWitnessesPresentInARecentCompactBlock = fWitnessesPresentInMostRecentCompactBlock;
    }

    bool need_activate_chain = false;
    {
        LOCK(cs_main);
        const CBlockIndex* pindex = LookupBlockIndex(inv.hash);
        if (pindex) {
            if (pindex->HaveTxsDownloaded() && !pindex->IsValid(BLOCK_VALID_SCRIPTS) &&
                    pindex->IsValid(BLOCK_VALID_TREE)) {
                // If we have the block and all of its parents, but have not yet validated it,
                // we might be in the middle of connecting it (ie in the unlock of cs_main
                // before ActivateBestChain but after AcceptBlock).
                // In this case, we need to run ActivateBestChain prior to checking the relay
                // conditions below.
                need_activate_chain = true;
            }
        }
    } // release cs_main before calling ActivateBestChain
    if (need_activate_chain) {
        CValidationState state;
        if (!ActivateBestChain(state, Params(), a_recent_block)) {
            LogPrint(BCLog::NET, "failed to activate chain (%s)\n", FormatStateMessage(state));
        }
    }

    // All chain state that is needed to serve the request is collected while
    // holding cs_main; the block itself is read from disk and serialized
    // *after* releasing the lock, so that a slow filesystem cannot stall
    // ConnectTip()/FlushStateToDisk() in the validation thread.
    const CNetMsgMaker msgMaker(pfrom->GetSendVersion());
    FlatFilePos block_pos;
    uint256 block_hash;
    uint256 tip_hash;
    int block_height = 0;
    int tip_height = 0;
    bool have_block_data = false;
    bool fPeerWantsWitness = false;
    bool can_direct_fetch = false;
    {
        LOCK_PEER();
        LOCK_CHAIN();
        const CBlockIndex* pindex = LookupBlockIndex(inv.hash);
        if (pindex) {
            send = BlockRequestAllowed(pindex, consensusParams);
            if (!send) {
                LogPrint(BCLog::NET, "%s: ignoring request from peer=%i for old block that isn't in the main chain\n", __func__, pfrom->GetId());
            }
        }
        // disconnect node in case we have reached the outbound limit for serving historical blocks
        // never disconnect whitelisted nodes
        if (send && connman->OutboundTargetReached(true) && ( ((pindexBestHeader != nullptr) && (pindexBestHeader->GetBlockTime() - pindex->GetBlockTime() > HISTORICAL_BLOCK_AGE)) || inv.type == MSG_FILTERED_BLOCK) && !pfrom->HasPermission(PF_NOBAN))
        {
            LogPrint(BCLog::NET, "historical block serving limit reached, disconnect peer=%d\n", pfrom->GetId());

            //disconnect node
            pfrom->fDisconnect = true;
            send = false;
        }
        // Avoid leaking prune-height by never sending blocks below the NODE_NETWORK_LIMITED threshold
        if (send && !pfrom->HasPermission(PF_NOBAN) && (
                (((pfrom->GetLocalServices() & NODE_NETWORK_LIMITED) == NODE_NETWORK_LIMITED) && ((pfrom->GetLocalServices() & NODE_NETWORK) != NODE_NETWORK) && (::ChainActive().Tip()->nHeight - pindex->nHeight > (int)NODE_NETWORK_LIMITED_MIN_BLOCKS + 2 /* add two blocks buffer extension for possible races */) )
           )) {
            LogPrint(BCLog::NET, "Ignore block request below NODE_NETWORK_LIMITED threshold from peer=%d\n", pfrom->GetId());

            //disconnect node and prevent it from stalling (would otherwise wait for the missing block)
            pfrom->fDisconnect = true;
            send = false;
        }
        if (send) {
            // Pruned nodes may have deleted the block, so check whether
            // it's available before trying to send.
            have_block_data = (pindex->nStatus & BLOCK_HAVE_DATA);
            block_pos = pindex->GetBlockPos();
            block_hash = pindex->GetBlockHash();
            block_height = pindex->nHeight;
            tip_height = ::ChainActive().Height();
            tip_hash = ::ChainActive().Tip()->GetBlockHash();
            fPeerWantsWitness = State(pfrom->GetId())->fWantsCmpctWitness;
            can_direct_fetch = CanDirectFetch(consensusParams);
        }
    } // release cs_main before reading the block from disk

    if (send && have_block_data)
    {
        std::shared_ptr<const CBlock> pblock;
        if (a_recent_block && a_recent_block->GetHash() == block_hash) {
            pblock = a_recent_block;
        } else if (inv.type == MSG_WITNESS_BLOCK) {
            // Fast-path: in this case it is possible to serve the block directly from disk,
            // as the network format matches the format on disk
            std::vector<uint8_t> block_data;
            if (!ReadRawBlockFromDisk(block_data, block_pos, chainparams.MessageStart())) {
                // The block may have been pruned or the block file may have been
                // pruned concurrently. Disconnect the peer instead of crashing.
                LogPrint(BCLog::NET, "%s: cannot load block %s from disk, disconnecting peer=%d\n", __func__, inv.hash.ToString(), pfrom->GetId());
                pfrom->fDisconnect = true;
                return;
            }
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::BLOCK, MakeSpan(block_data)));
            // Don't set pblock as we've sent the block
        } else {
            // Send block from disk
            std::shared_ptr<CBlock> pblockRead = std::make_shared<CBlock>();
            if (!ReadBlockFromDisk(*pblockRead, block_pos, consensusParams)) {
                // The block may have been pruned or the block file may have been
                // pruned concurrently. Disconnect the peer instead of crashing.
                LogPrint(BCLog::NET, "%s: cannot load block %s from disk, disconnecting peer=%d\n", __func__, inv.hash.ToString(), pfrom->GetId());
                pfrom->fDisconnect = true;
                return;
            }
            pblock = pblockRead;
        }
        if (pblock) {
            if (inv.type == MSG_BLOCK)
                connman->PushMessage(pfrom, msgMaker.Make(SERIALIZE_TRANSACTION_NO_WITNESS, NetMsgType::BLOCK, *pblock));
            else if (inv.type == MSG_WITNESS_BLOCK)
                connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::BLOCK, *pblock));
            else if (inv.type == MSG_FILTERED_BLOCK)
            {
                bool sendMerkleBlock = false;
                CMerkleBlock merkleBlock;
                {
                    LOCK(pfrom->cs_filter);
                    if (pfrom->pfilter) {
                        sendMerkleBlock = true;
                        merkleBlock = CMerkleBlock(*pblock, *pfrom->pfilter);
                    }
                }
                if (sendMerkleBlock) {
                    connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::MERKLEBLOCK, merkleBlock));
                    // CMerkleBlock just contains hashes, so also push any transactions in the block the client did not see
                    // This avoids hurting performance by pointlessly requiring a round-trip
                    // Note that there is currently no way for a node to request any single transactions we didn't send here -
                    // they must either disconnect and retry or request the full block.
                    // Thus, the protocol spec specified allows for us to provide duplicate txn here,
                    // however we MUST always provide at least what the remote peer needs
                    typedef std::pair<unsigned int, uint256> PairType;
                    for (PairType& pair : merkleBlock.vMatchedTxn)
                        connman->PushMessage(pfrom, msgMaker.Make(SERIALIZE_TRANSACTION_NO_WITNESS, NetMsgType::TX, *pblock->vtx[pair.first]));
                }
                // else
                    // no response
            }
            else if (inv.type == MSG_CMPCT_BLOCK)
            {
                // If a peer is asking for old blocks, we're almost guaranteed
                // they won't have a useful mempool to match against a compact block,
                // and we don't feel like constructing the object for them, so
                // instead we respond with the full, non-compact block.
                int nSendFlags = fPeerWantsWitness ? 0 : SERIALIZE_TRANSACTION_NO_WITNESS;
                if (can_direct_fetch && block_height >= tip_height - MAX_CMPCTBLOCK_DEPTH) {
                    if ((fPeerWantsWitness || !fWitnessesPresentInARecentCompactBlock) && a_recent_compact_block && a_recent_compact_block->header.GetHash() == block_hash) {
                        connman->PushMessage(pfrom, msgMaker.Make(nSendFlags, NetMsgType::CMPCTBLOCK, *a_recent_compact_block));
                    } else {
                        CBlockHeaderAndShortTxIDs cmpctblock(*pblock, fPeerWantsWitness);
                        connman->PushMessage(pfrom, msgMaker.Make(nSendFlags, NetMsgType::CMPCTBLOCK, cmpctblock));
                    }
                } else {
                    connman->PushMessage(pfrom, msgMaker.Make(nSendFlags, NetMsgType::BLOCK, *pblock));
                }
            }
        }

        // Trigger the peer node to send a getblocks request for the next batch of inventory
        if (inv.hash == pfrom->hashContinue)
        {
            // Bypass PushInventory, this must send even if redundant,
            // and we want it right after the last block so they don't
            // wait for other stuff first.
            std::vector<CInv> vInv;
            vInv.push_back(CInv(MSG_BLOCK, tip_hash));
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::INV, vInv));
            pfrom->hashContinue.SetNull();
        }
    }
}

void static ProcessGetData(CNode* pfrom, const CChainParams& chainparams, CConnman* connman, const std::atomic<bool>& interruptMsgProc) LOCKS_EXCLUDED(cs_main)
{
    AssertLockNotHeld(cs_main);

    std::deque<CInv>::iterator it = pfrom->vRecvGetData.begin();
    std::vector<CInv> vNotFound;
    const CNetMsgMaker msgMaker(pfrom->GetSendVersion());
    // Transactions to serve are collected under cs_main (they are looked up in
    // mapRelay / the mempool), but they are serialized and pushed to the peer
    // only after the lock has been released.
    std::vector<std::pair<CTransactionRef, int>> vTxToSend;
    {
        LOCK_PEER();
        LOCK_CHAIN();

        while (it != pfrom->vRecvGetData.end() && it->IsGenTxMsg()) {
            if (interruptMsgProc)
                return;
            // Don't bother if send buffer is too full to respond anyway
            if (pfrom->fPauseSend)
                break;

            const CInv &inv = *it;
            it++;

            if (pfrom->IsBlockOnlyConn()) {
                continue;
            }

            // Send stream from relay memory
            bool push = false;
            auto mi = mapRelay.find(inv.hash);
            int nSendFlags = (inv.IsMsgTx() ? SERIALIZE_TRANSACTION_NO_WITNESS : 0);
            if (mi != mapRelay.end()) {
                vTxToSend.emplace_back(mi->second, nSendFlags);
                push = true;
            } else if (pfrom->timeLastMempoolReq) {
                auto txinfo = mempool.info(ToGenTxid(inv));
                // To protect privacy, do not answer getdata using the mempool when
                // that TX couldn't have been INVed in reply to a MEMPOOL request.
                if (txinfo.tx && txinfo.nTime <= pfrom->timeLastMempoolReq) {
                    vTxToSend.emplace_back(txinfo.tx, nSendFlags);
                    push = true;
                }
            }
            if (!push) {
                vNotFound.push_back(inv);
            }
        }
    } // release cs_main

    // Serialize and push the transactions without holding cs_main.
    for (const auto& [tx, nSendFlags] : vTxToSend) {
        connman->PushMessage(pfrom, msgMaker.Make(nSendFlags, NetMsgType::TX, *tx));
    }

    if (it != pfrom->vRecvGetData.end() && !pfrom->fPauseSend) {
        const CInv &inv = *it;
        if (inv.type == MSG_BLOCK || inv.type == MSG_FILTERED_BLOCK || inv.type == MSG_CMPCT_BLOCK || inv.type == MSG_WITNESS_BLOCK) {
            it++;
            ProcessGetBlockData(pfrom, chainparams, inv, connman);
        }
    }

    std::vector<CAnchorAuthMessage> vAnchorAuthsToSend;
    std::vector<CAnchorConfirmMessage> vAnchorConfirmsToSend;
    {
        LOCK(cs_main);

        size_t nAnchorProcessed = 0;
        while (it != pfrom->vRecvGetData.end() && (it->type == MSG_ANCHOR_AUTH || it->type == MSG_ANCHOR_CONFIRM)) {
            if (interruptMsgProc) {
                return;
            }
            if (pfrom->fPauseSend || nAnchorProcessed >= MAX_ANCHOR_GETDATA_PER_TURN) {
                break;
            }

            const CInv &inv = *it;
            it++;
            nAnchorProcessed++;

            if (inv.type == MSG_ANCHOR_AUTH) {
                LogPrint(BCLog::ANCHORING, "Searching anchorauth, hash: %s\n", inv.hash.ToString());
                CAnchorAuthMessage const * auth = panchorauths->GetAuth(inv.hash);
                if (auth) {
                    vAnchorAuthsToSend.push_back(*auth);
                }
            }
            if (inv.type == MSG_ANCHOR_CONFIRM) {
                CAnchorConfirmMessage const * message = panchorAwaitingConfirms->GetConfirm(inv.hash);
                if (message) {
                    vAnchorConfirmsToSend.push_back(*message);
                }
            }
        }
    } // release cs_main

    for (const auto &auth : vAnchorAuthsToSend) {
        if (interruptMsgProc) {
            return;
        }
        if (pfrom->fPauseSend) {
            break;
        }
        LogPrint(BCLog::ANCHORING, "PushMessage anchorauth, hash: %s\n", auth.GetHash().ToString());
        connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::ANCHORAUTH, auth));
    }
    for (const auto &message : vAnchorConfirmsToSend) {
        if (interruptMsgProc) {
            return;
        }
        if (pfrom->fPauseSend) {
            break;
        }
        LogPrint(BCLog::ANCHORING, "PushMessage anchorconfirm, hash: %s\n", message.GetHash().ToString());
        connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::ANCHORCONFIRM, message));
    }

    // Unknown types in the GetData stay in vRecvGetData and block any future
    // message from this peer, see vRecvGetData check in ProcessMessages().
    // Depending on future p2p changes, we might either drop unknown getdata on
    // the floor or disconnect the peer.

    pfrom->vRecvGetData.erase(pfrom->vRecvGetData.begin(), it);

    if (!vNotFound.empty()) {
        // Let the peer know that we didn't find what it asked for, so it doesn't
        // have to wait around forever.
        // SPV clients care about this message: it's needed when they are
        // recursively walking the dependencies of relevant unconfirmed
        // transactions. SPV clients want to do that because they want to know
        // about (and store and rebroadcast and risk analyze) the dependencies
        // of transactions relevant to them, without having to download the
        // entire memory pool.
        // Also, other nodes can use these messages to automatically request a
        // transaction from some other peer that annnounced it, and stop
        // waiting for us to respond.
        // In normal operation, we often send NOTFOUND messages for parents of
        // transactions that we relay; if a peer is missing a parent, they may
        // assume we have them and request the parents from us.
        connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::NOTFOUND, vNotFound));
    }
}

static uint32_t GetFetchFlags(CNode* pfrom) EXCLUSIVE_LOCKS_REQUIRED(g_cs_peer_state) {
    uint32_t nFetchFlags = 0;
    if ((pfrom->GetLocalServices() & NODE_WITNESS) && State(pfrom->GetId())->fHaveWitness) {
        nFetchFlags |= MSG_WITNESS_FLAG;
    }
    return nFetchFlags;
}

std::optional<std::string> FetchBlock(NodeId peer_id, const uint256& hash)
{
    if (g_connman == nullptr) {
        return "Node is not running";
    }

    LOCK_PEER();
    // Ensure this peer exists and has not been disconnected in the meantime.
    if (State(peer_id) == nullptr) {
        return "Peer does not exist";
    }
    // Mark the block as in-flight for the requested peer. This also forgets
    // about all prior requests for this block. The block index lookup is done
    // in a short cs_main scope (g_cs_peer_state is always the outer lock).
    {
        LOCK(cs_main);
        const CBlockIndex *pindex = LookupBlockIndex(hash);
        if (pindex == nullptr) {
            return "Block header missing";
        }
        if (!MarkBlockAsInFlight(peer_id, hash, pindex)) {
            return "Already requested from this peer";
        }
    }

    // Construct the block request message and send it to the peer.
    bool success = g_connman->ForNode(peer_id, [&hash](CNode *node) {
        std::vector<CInv> invs{CInv(MSG_BLOCK | GetFetchFlags(node), hash)};
        const CNetMsgMaker msgMaker(node->GetSendVersion());
        g_connman->PushMessage(node, msgMaker.Make(NetMsgType::GETDATA, invs));
        return true;
    });

    if (!success) {
        // The peer disconnected in the meantime, undo the in-flight bookkeeping.
        MarkBlockAsReceived(hash);
        return "Peer not fully connected";
    }

    LogPrint(BCLog::NET, "Requesting block %s from peer=%d\n", hash.GetHex(), peer_id);
    return std::nullopt;
}

inline void static SendBlockTransactions(const CBlock& block, const BlockTransactionsRequest& req, CNode* pfrom, CConnman* connman) {
    BlockTransactions resp(req);
    for (size_t i = 0; i < req.indexes.size(); i++) {
        if (req.indexes[i] >= block.vtx.size()) {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 100, strprintf("Peer %d sent us a getblocktxn with out-of-bounds tx indices", pfrom->GetId()));
            return;
        }
        resp.txn[i] = block.vtx[req.indexes[i]];
    }
    LOCK_PEER();
    const CNetMsgMaker msgMaker(pfrom->GetSendVersion());
    int nSendFlags = State(pfrom->GetId())->fWantsCmpctWitness ? 0 : SERIALIZE_TRANSACTION_NO_WITNESS;
    connman->PushMessage(pfrom, msgMaker.Make(nSendFlags, NetMsgType::BLOCKTXN, resp));
}

/**
 * Give the side chain header accounting of the headers of a chain back when the
 * chain becomes anchored: the headers between the last validated block and the
 * tip of the chain are part of a chain that contains a validated block now.
 *
 * The headers of a peer are counted against the peer that introduced them. The
 * counter of the peer is given back here, so that a peer is never punished
 * cumulatively for headers that it delivered honestly.
 */
static void UnanchorConnectedHeaders(const uint256& block_hash)
{
    LOCK_PEER();
    LOCK_CHAIN();
    const CBlockIndex *pindex = LookupBlockIndex(block_hash);
    if (pindex == nullptr || !::ChainActive().Contains(pindex)) {
        // The block is not part of the active chain: the headers of its chain
        // stay unanchored.
        return;
    }
    const std::map<int64_t, int64_t> unanchored = g_blockman.UnanchorHeaders(pindex);
    for (const auto& entry : unanchored) {
        CNodeState *nodestate = State(entry.first);
        if (nodestate == nullptr) {
            // The peer is gone: its headers stay in the block index, so they stay
            // accounted for in the global budget.
            continue;
        }
        nodestate->nUnanchoredHeaders -= entry.second;
        if (nodestate->nUnanchoredHeaders < 0) {
            nodestate->nUnanchoredHeaders = 0;
        }
        LogPrint(BCLog::NET, "peer=%d: %d side chain headers are anchored now (peer=%d)\n",
                 entry.first, entry.second, nodestate->nUnanchoredHeaders);
    }
}

static bool IsHeaderTipAtVersionGate(const CBlockIndex* pindex, const Consensus::Params& consensusParams)
{
    return consensusParams.nMNVersionGateHeight > 0 &&
           consensusParams.nMNVersionGateHeight != std::numeric_limits<int>::max() &&
           pindex != nullptr &&
           pindex->nHeight == consensusParams.nMNVersionGateHeight - 1;
}

bool static ProcessHeadersMessage(CNode *pfrom, CConnman *connman, std::vector<CBlockHeader>& headers, const CChainParams& chainparams, bool via_compact_block)
{
    const CNetMsgMaker msgMaker(pfrom->GetSendVersion());
    size_t nCount = headers.size();

    if (nCount == 0) {
        // Nothing interesting. Stop asking this peers for more headers.
        return true;
    }

    bool received_new_header = false;
    const CBlockIndex *pindexLast = nullptr;
    bool fUnconnectingHeaders = false;
    bool fDisconnect = false;
    int nMisbehavior = 0;
    std::string strMisbehaviorMessage;
    // Index of the first header of the batch that is not known yet. The headers
    // of a batch are continuous, so all headers after the first unknown header
    // are unknown as well. Both are needed for the side chain header budget
    // below.
    size_t nFirstNewHeader = 0;
    size_t nNewHeaders = 0;
    // Whether the new headers of the batch continue the current best header
    // chain. Headers that do not continue it are side chain material.
    bool fExtendsBestHeaderChain = true;
    {
        LOCK_PEER();
        LOCK_CHAIN();
        CNodeState *nodestate = State(pfrom->GetId());

        // If this looks like it could be a block announcement (nCount <
        // MAX_BLOCKS_TO_ANNOUNCE), use special logic for handling headers that
        // don't connect:
        // - Send a getheaders message in response to try to connect the chain.
        // - The peer can send up to MAX_UNCONNECTING_HEADERS in a row that
        //   don't connect before giving DoS points
        // - Once a headers message is received that is valid and does connect,
        //   nUnconnectingHeaders gets reset back to 0.
        if (!LookupBlockIndex(headers[0].hashPrevBlock) && nCount < MAX_BLOCKS_TO_ANNOUNCE) {
            nodestate->nUnconnectingHeaders++;
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETHEADERS, ::ChainActive().GetLocator(pindexBestHeader), uint256()));
            LogPrint(BCLog::NET, "received header %s: missing prev block %s, sending getheaders (%d) to end (peer=%d, nUnconnectingHeaders=%d)\n",
                    headers[0].GetHash().ToString(),
                    headers[0].hashPrevBlock.ToString(),
                    pindexBestHeader->nHeight,
                    pfrom->GetId(), nodestate->nUnconnectingHeaders);
            // Set hashLastUnknownBlock for this peer, so that if we
            // eventually get the headers - even from a different peer -
            // we can use this peer to download.
            UpdateBlockAvailability(pfrom->GetId(), headers.back().GetHash());

            if (nodestate->nUnconnectingHeaders % MAX_UNCONNECTING_HEADERS == 0) {
                nMisbehavior = 20;
            }
            fUnconnectingHeaders = true;
        } else {
            uint256 hashLastBlock;
            for (const CBlockHeader& header : headers) {
                if (!hashLastBlock.IsNull() && header.hashPrevBlock != hashLastBlock) {
                    nMisbehavior = 20;
                    strMisbehaviorMessage = "non-continuous headers sequence";
                    fDisconnect = true;
                    break;
                }
                hashLastBlock = header.GetHash();
            }

            // If we don't have the last header, then they'll have given us
            // something new (if these headers are valid).
            if (!fDisconnect && !LookupBlockIndex(hashLastBlock)) {
                received_new_header = true;
            }

            if (!fDisconnect) {
                // Find the first header of the batch that is not known yet. The
                // headers of a batch are continuous, so all headers after the
                // first unknown header are unknown as well.
                nFirstNewHeader = 0;
                while (nFirstNewHeader < nCount && LookupBlockIndex(headers[nFirstNewHeader].GetHash()) != nullptr) {
                    ++nFirstNewHeader;
                }
                nNewHeaders = nCount - nFirstNewHeader;

                if (nNewHeaders > 0) {
                    // The base of the new headers is the last header of the batch
                    // that is known already or, if the batch starts with unknown
                    // headers, the parent of the first header of the batch.
                    const CBlockIndex *pindexBase = nullptr;
                    if (nFirstNewHeader > 0) {
                        pindexBase = LookupBlockIndex(headers[nFirstNewHeader - 1].GetHash());
                    } else {
                        pindexBase = LookupBlockIndex(headers[0].hashPrevBlock);
                    }
                    // Headers that continue the current best header chain are
                    // not side chain material: they are the headers of the chain
                    // that the node downloads the blocks of. Everything else is
                    // side chain material and is bounded by a budget, because on
                    // a proof of stake chain such headers are cheap to create:
                    // a peer only needs a key pair to produce an arbitrary
                    // number of headers that pass all header level checks.
                    //
                    // Residual risk: the budget does not cover the headers of a
                    // chain that a peer makes the best header chain of the node.
                    // On a proof of stake chain the claimed chain work of a
                    // header chain is cheap to inflate, so a peer can take over
                    // the header tip of the node with a forged chain. The
                    // headers of such a chain continue the best header chain and
                    // are therefore not counted. The memory that the block index
                    // of the node uses is bounded by the headers of the peers
                    // that do not take over the header tip only.
                    fExtendsBestHeaderChain = (pindexBase != nullptr && pindexBase == pindexBestHeader);

                    if (!fExtendsBestHeaderChain) {
                        const int64_t maxPerPeer = gArgs.GetArg("-maxunanchoredheadersperpeer", DEFAULT_MAX_UNANCHORED_HEADERS_PER_PEER);
                        const int64_t maxGlobal = gArgs.GetArg("-maxunanchoredheaders", DEFAULT_MAX_UNANCHORED_HEADERS);
                        const int64_t allowance = GetUnanchoredHeaderAllowance(nodestate->nUnanchoredHeaders,
                                                                              g_blockman.GetUnanchoredHeaderCount(),
                                                                              nNewHeaders,
                                                                              maxPerPeer,
                                                                              maxGlobal);
                        if (allowance < static_cast<int64_t>(nNewHeaders)) {
                            // Only the offending excess headers are dropped, the
                            // peer is punished with a small misbehaviour score
                            // only: a peer that runs into the budget is not
                            // necessarily malicious.
                            const size_t nDropped = static_cast<size_t>(nNewHeaders) - static_cast<size_t>(allowance);
                            LogPrint(BCLog::NET,
                                     "peer=%d: dropping %d side chain headers, the side chain header budget is exhausted "
                                     "(peer=%d/%d, global=%d/%d). Note that the headers of a chain that takes over the "
                                     "header tip of the node are not covered by this budget\n",
                                     pfrom->GetId(), nDropped, nodestate->nUnanchoredHeaders, maxPerPeer,
                                     g_blockman.GetUnanchoredHeaderCount(), maxGlobal);
                            headers.resize(nFirstNewHeader + static_cast<size_t>(allowance));
                            strMisbehaviorMessage = "too many side chain headers";
                            nMisbehavior = 10;
                        }
                    }
                }
            }
        }
    }

    // The misbehaviour score is peer state; it is applied outside of cs_main.
    if (nMisbehavior > 0) {
        LOCK_PEER();
        Misbehaving(pfrom->GetId(), nMisbehavior, strMisbehaviorMessage);
    }
    if (fDisconnect) {
        return false;
    }
    if (fUnconnectingHeaders) {
        return true;
    }
    if (headers.empty()) {
        // All headers of the batch were dropped: the peer exceeded its side chain
        // header budget. There is nothing left to process.
        return true;
    }

    CValidationState state;
    CBlockHeader first_invalid_header;
    const bool fHeadersAccepted = ProcessNewBlockHeaders(headers, state, chainparams, &pindexLast, &first_invalid_header);

    if (nNewHeaders > 0 && !fExtendsBestHeaderChain) {
        // Account the side chain headers that were added to the block index. The
        // headers are counted once, when they are inserted, and are given back
        // when they become anchored, i.e. when the chain of the headers contains
        // a validated block.
        LOCK_PEER();
        LOCK_CHAIN();
        CNodeState *nodestate = State(pfrom->GetId());
        size_t nInserted = 0;
        for (size_t i = nFirstNewHeader; i < headers.size(); ++i) {
            const CBlockIndex *pindex = LookupBlockIndex(headers[i].GetHash());
            if (pindex == nullptr) {
                // The insertion stopped at an invalid header.
                break;
            }
            g_blockman.NoteUnanchoredHeader(pindex, pfrom->GetId());
            ++nInserted;
        }
        nodestate->nUnanchoredHeaders += nInserted;
        LogPrint(BCLog::NET, "peer=%d: %d side chain headers added to the block index (peer=%d, global=%d)\n",
                 pfrom->GetId(), nInserted, nodestate->nUnanchoredHeaders, g_blockman.GetUnanchoredHeaderCount());
    }

    if (!fHeadersAccepted && state.IsInvalid()) {
        MaybePunishNode(pfrom->GetId(), state.GetReason(), via_compact_block, "invalid header received");
        if (state.GetReason() == ValidationInvalidReason::BLOCK_INVALID_HEADER_VERSION) {
            LOCK_PEER();
            LOCK_CHAIN();
            CNodeState *nodestate = State(pfrom->GetId());
            if (nodestate != nullptr) {
                const CBlockIndex *pindexValid = pindexLast;
                if (pindexValid == nullptr) {
                    const CBlockIndex *pindexPrev = LookupBlockIndex(headers[0].hashPrevBlock);
                    if (pindexPrev != nullptr && pindexPrev->IsValid(BLOCK_VALID_TREE) && !(pindexPrev->nStatus & BLOCK_FAILED_MASK)) {
                        pindexValid = pindexPrev;
                    }
                }
                if (pindexValid != nullptr) {
                    if (nodestate->nUnconnectingHeaders > 0) {
                        LogPrint(BCLog::NET, "peer=%d: resetting nUnconnectingHeaders (%d -> 0)\n", pfrom->GetId(), nodestate->nUnconnectingHeaders);
                    }
                    nodestate->nUnconnectingHeaders = 0;
                    UpdateBlockAvailability(pfrom->GetId(), pindexValid->GetBlockHash());
                    if (IsHeaderTipAtVersionGate(pindexBestHeader, chainparams.GetConsensus()) &&
                        pindexValid->nChainWork >= pindexBestHeader->nChainWork) {
                        nodestate->nHeadersSyncTimeout = std::numeric_limits<int64_t>::max();
                    }
                }
            }
        }
        return false;
    }

    {
        LOCK_PEER();
        LOCK_CHAIN();
        CNodeState *nodestate = State(pfrom->GetId());
        if (nodestate->nUnconnectingHeaders > 0) {
            LogPrint(BCLog::NET, "peer=%d: resetting nUnconnectingHeaders (%d -> 0)\n", pfrom->GetId(), nodestate->nUnconnectingHeaders);
        }
        nodestate->nUnconnectingHeaders = 0;

        assert(pindexLast);
        UpdateBlockAvailability(pfrom->GetId(), pindexLast->GetBlockHash());

        // From here, pindexBestKnownBlock should be guaranteed to be non-null,
        // because it is set in UpdateBlockAvailability. Some nullptr checks
        // are still present, however, as belt-and-suspenders.

        if (received_new_header && pindexLast->nChainWork > ::ChainActive().Tip()->nChainWork) {
            nodestate->m_last_block_announcement = GetTime();
        }

        if (nCount == MAX_HEADERS_RESULTS) {
            // Headers message had its maximum size; the peer may have more headers.
            // TODO: optimize: if pindexLast is an ancestor of ::ChainActive().Tip or pindexBestHeader, continue
            // from there instead.
            LogPrint(BCLog::NET, "more getheaders (%d) to end to peer=%d (startheight:%d)\n", pindexLast->nHeight, pfrom->GetId(), pfrom->nStartingHeight);
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETHEADERS, ::ChainActive().GetLocator(pindexLast), uint256()));
        }

        bool fCanDirectFetch = CanDirectFetch(chainparams.GetConsensus());
        // If this set of headers is valid and ends in a block with at least as
        // much work as our tip, download as much as possible.
        if (fCanDirectFetch && pindexLast->IsValid(BLOCK_VALID_TREE) && ::ChainActive().Tip()->nChainWork <= pindexLast->nChainWork) {
            std::vector<const CBlockIndex*> vToFetch;
            const CBlockIndex *pindexWalk = pindexLast;
            // Calculate all the blocks we'd need to switch to pindexLast, up to a limit.
            while (pindexWalk && !::ChainActive().Contains(pindexWalk) && vToFetch.size() <= MAX_BLOCKS_IN_TRANSIT_PER_PEER) {
                if (!(pindexWalk->nStatus & BLOCK_HAVE_DATA) &&
                        !mapBlocksInFlight.count(pindexWalk->GetBlockHash()) &&
                        (!IsWitnessEnabled(pindexWalk->pprev, chainparams.GetConsensus()) || State(pfrom->GetId())->fHaveWitness)) {
                    // We don't have this block, and it's not yet in flight.
                    vToFetch.push_back(pindexWalk);
                }
                pindexWalk = pindexWalk->pprev;
            }
            // If pindexWalk still isn't on our main chain, we're looking at a
            // very large reorg at a time we think we're close to caught up to
            // the main chain -- this shouldn't really happen.  Bail out on the
            // direct fetch and rely on parallel download instead.
            if (!::ChainActive().Contains(pindexWalk) && !gArgs.GetBoolArg("-mocknet", false)) {
                LogPrint(BCLog::NET, "Large reorg, won't direct fetch to %s (%d)\n",
                        pindexLast->GetBlockHash().ToString(),
                        pindexLast->nHeight);
            } else {
                std::vector<CInv> vGetData;
                // Download as much as possible, from earliest to latest.
                for (const CBlockIndex *pindex : reverse_iterate(vToFetch)) {
                    if (nodestate->nBlocksInFlight >= MAX_BLOCKS_IN_TRANSIT_PER_PEER) {
                        // Can't download any more from this peer
                        break;
                    }
                    uint32_t nFetchFlags = GetFetchFlags(pfrom);
                    vGetData.push_back(CInv(MSG_BLOCK | nFetchFlags, pindex->GetBlockHash()));
                    MarkBlockAsInFlight(pfrom->GetId(), pindex->GetBlockHash(), pindex);
                    LogPrint(BCLog::NET, "Requesting block %s from  peer=%d\n",
                            pindex->GetBlockHash().ToString(), pfrom->GetId());
                }
                if (vGetData.size() > 1) {
                    LogPrint(BCLog::NET, "Downloading blocks toward %s (%d) via headers direct fetch\n",
                            pindexLast->GetBlockHash().ToString(), pindexLast->nHeight);
                }
                if (vGetData.size() > 0) {
                    if (nodestate->fSupportsDesiredCmpctVersion && vGetData.size() == 1 && mapBlocksInFlight.size() == 1 && pindexLast->pprev->IsValid(BLOCK_VALID_CHAIN)) {
                        // In any case, we want to download using a compact block, not a regular one
                        vGetData[0] = CInv(MSG_CMPCT_BLOCK, vGetData[0].hash);
                    }
                    connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETDATA, vGetData));
                }
            }
        }
        // If we're in IBD, we want outbound peers that will serve us a useful
        // chain. Disconnect peers that are on chains with insufficient work.
        if (::ChainstateActive().IsInitialBlockDownload() && nCount != MAX_HEADERS_RESULTS) {
            // When nCount < MAX_HEADERS_RESULTS, we know we have no more
            // headers to fetch from this peer.
            if (nodestate->pindexBestKnownBlock && nodestate->pindexBestKnownBlock->nChainWork < nMinimumChainWork) {
                // This peer has too little work on their headers chain to help
                // us sync -- disconnect if using an outbound slot (unless
                // whitelisted or addnode).
                // Note: We compare their tip to nMinimumChainWork (rather than
                // ::ChainActive().Tip()) because we won't start block download
                // until we have a headers chain that has at least
                // nMinimumChainWork, even if a peer has a chain past our tip,
                // as an anti-DoS measure.
                if (IsOutboundDisconnectionCandidate(pfrom)) {
                    LogPrintf("Disconnecting outbound peer %d -- headers chain has insufficient work\n", pfrom->GetId());
                    pfrom->fDisconnect = true;
                }
            }
        }

        if (!pfrom->fDisconnect && IsOutboundDisconnectionCandidate(pfrom) && nodestate->pindexBestKnownBlock != nullptr) {
            // If this is an outbound peer, check to see if we should protect
            // it from the bad/lagging chain logic.
            if (g_outbound_peers_with_protect_from_disconnect < MAX_OUTBOUND_PEERS_TO_PROTECT_FROM_DISCONNECT && nodestate->pindexBestKnownBlock->nChainWork >= ::ChainActive().Tip()->nChainWork && !nodestate->m_chain_sync.m_protect) {
                LogPrint(BCLog::NET, "Protecting outbound peer=%d from eviction\n", pfrom->GetId());
                nodestate->m_chain_sync.m_protect = true;
                ++g_outbound_peers_with_protect_from_disconnect;
            }
        }
    }

    return true;
}

void static ProcessOrphanTx(CConnman* connman, std::set<uint256>& orphan_work_set, std::list<CTransactionRef>& removed_txn, const CChainParams& chainparams) EXCLUSIVE_LOCKS_REQUIRED(cs_main, g_cs_orphans)
{
    AssertLockHeld(cs_main);
    AssertLockHeld(g_cs_orphans);
    std::set<NodeId> setMisbehaving;
    bool done = false;
    while (!done && !orphan_work_set.empty()) {
        const uint256 orphanHash = *orphan_work_set.begin();
        orphan_work_set.erase(orphan_work_set.begin());

        const CTransactionRef porphanTx = GetOrphanage().GetTxByTxid(orphanHash);
        if (!porphanTx) continue;

        const CTransaction& orphanTx = *porphanTx;
        const NodeId fromPeer = GetOrphanage().GetPrimaryAnnouncer(orphanHash);
        bool fMissingInputs2 = false;
        // Use a new CValidationState because orphans come from different peers (and we call
        // MaybePunishNode based on the source peer from the orphan map, not based on the peer
        // that relayed the previous transaction).
        CValidationState orphan_state;

        if (setMisbehaving.count(fromPeer)) continue;
        if (AcceptToMemoryPool(mempool, orphan_state, porphanTx, &fMissingInputs2, &removed_txn, false /* bypass_limits */, 0 /* nAbsurdFee */)) {
            LogPrint(BCLog::MEMPOOL, "   accepted orphan tx %s\n", orphanHash.ToString());
            RelayTransaction(orphanHash, *connman);
            for (const auto& [child_txid, child_peer] : GetOrphanage().GetChildren(porphanTx)) {
                orphan_work_set.insert(child_txid);
            }
            GetOrphanage().EraseTxByTxid(orphanHash);
            done = true;
        } else if (!fMissingInputs2) {
            if (orphan_state.IsInvalid()) {
                // Punish peer that gave us an invalid orphan tx. The peer state
                // must not be touched here (cs_main is held), so the punishment
                // is handed over to the message-handler thread.
                if (ShouldPunishNode(orphan_state.GetReason(), /*via_compact_block*/ false)) {
                    setMisbehaving.insert(fromPeer);
                }
                DeferredAction action;
                action.type = DeferredActionType::PunishNode;
                action.nodeid = fromPeer;
                action.reason = orphan_state.GetReason();
                action.via_compact_block = false;
                EnqueueDeferredAction(connman, std::move(action));
                LogPrint(BCLog::MEMPOOL, "   invalid orphan tx %s\n", orphanHash.ToString());
            }
            // Has inputs but not accepted to mempool
            // Probably non-standard or insufficient fee
            LogPrint(BCLog::MEMPOOL, "   removed orphan tx %s\n", orphanHash.ToString());
            assert(IsTransactionReason(orphan_state.GetReason()));
            if (orphan_state.GetReason() != ValidationInvalidReason::TX_WITNESS_STRIPPED) {
                // Do not use rejection cache for witness-stripped transactions,
                // as they can have been malleated. Key by wtxid per BIP 339.
                // The reject cache is peer state, so it is filled by the
                // message-handler thread.
                DeferredAction action;
                action.type = DeferredActionType::InsertRecentReject;
                action.wtxid = orphanTx.GetWitnessHash();
                action.hash = orphanTx.GetHash();
                action.reason = orphan_state.GetReason();
                EnqueueDeferredAction(connman, std::move(action));
            }
            EraseOrphanTx(orphanHash);
            done = true;
        }
        mempool.xcheck(&::ChainstateActive().CoinsTip(), pcustomcsview.get(), chainparams);
    }
}

/**
 * Process a batch of addresses that was received from a peer.
 *
 * The function is shared by the "addr" and the "addrv2" message handlers, so
 * that both message formats are subject to the same rate limiting, the same
 * size limit and the same relay policy. There is no way to bypass the rate
 * limit by switching to the "addrv2" message.
 *
 * @param[in] pfrom     the peer the addresses were received from
 * @param[in] msgType   the message type the addresses were received in
 * @param[in] nEntries  the number of entries the message announced
 * @param[in] vAddr     the decoded addresses
 * @param[in] connman   the connection manager
 * @param[in] interruptMsgProc the interrupt condition of the message processing
 * @return false if the peer should be disconnected
 */
static bool ProcessAddrs(CNode* pfrom, const char* msgType, size_t nEntries, std::vector<CAddress>&& vAddr, CConnman* connman, const std::atomic<bool>& interruptMsgProc)
{
    // Store the new addresses
    std::vector<CAddress> vAddrOk;
    int64_t nNow = GetAdjustedTime();
    int64_t nSince = nNow - 10 * 60;

    // track rate limiting within this message
    uint64_t nProcessedAddrs = 0;
    uint64_t nRatelimitedAddrs = 0;

    // Update/increment addr rate limiting bucket.
    const uint64_t nCurrentTime = GetTimeMicros();
    if (pfrom->nAddrTokenBucket < maxAddrProcessingTokenBucket) {
        const uint64_t nTimeElapsed = std::max(nCurrentTime - pfrom->nAddrTokenTimestamp, uint64_t(0));
        const double nIncrement = nTimeElapsed * maxAddrRatePerSecond / 1e6;
        pfrom->nAddrTokenBucket = std::min<double>(pfrom->nAddrTokenBucket + nIncrement, maxAddrProcessingTokenBucket);
    }
    pfrom->nAddrTokenTimestamp = nCurrentTime;

    // Randomize entries before processing, to prevent an attacker to
    // determine which entries will make it through the rate limit
    {
        // Generate an fairly indeterministic seed out variables we already have
        // from a peer point of view.
        FastRandomContext insecure_rand;
        auto seed = insecure_rand.randrange(nCurrentTime) * getpid();
        std::shuffle(vAddr.begin(), vAddr.end(), std::default_random_engine{static_cast<unsigned int>(seed)});
    }

    for (CAddress& addr : vAddr)
    {
        if (interruptMsgProc)
            return true;

        // Apply rate limiting
        if (!pfrom->HasPermission(PF_NOBAN)) {
            if (pfrom->nAddrTokenBucket < 1.0) {
                nRatelimitedAddrs++;
                continue;
            }
            pfrom->nAddrTokenBucket -= 1.0;
        }

        nProcessedAddrs++;

        // We only bother storing full nodes, though this may include
        // things which we would not make an outbound connection to, in
        // part because we may make feeler connections to them.
        if (!MayHaveUsefulAddressDB(addr.nServices) && !HasAllDesirableServiceFlags(addr.nServices))
            continue;

        if (addr.nTime <= 100000000 || addr.nTime > nNow + 10 * 60)
            addr.nTime = nNow - 5 * 24 * 60 * 60;
        pfrom->AddAddressKnown(addr);
        if (g_banman->IsBanned(addr)) continue; // Do not process banned addresses beyond remembering we received them
        bool fReachable = IsReachable(addr);
        if (addr.nTime > nSince && !pfrom->fGetAddr && vAddr.size() <= 10 && addr.IsRoutable())
        {
            // Relay to a limited number of other nodes
            RelayAddress(addr, fReachable, connman);
        }
        // Do not store addresses outside our network
        if (fReachable)
            vAddrOk.push_back(addr);
    }
    pfrom->nProcessedAddrs += nProcessedAddrs;
    pfrom->nRatelimitedAddrs += nRatelimitedAddrs;

    LogPrint(BCLog::NET, "Received %s: %u addresses (%u processed, %u rate-limited) peer=%d\n",
             msgType, vAddr.size(), nProcessedAddrs, nRatelimitedAddrs, pfrom->GetId());

    connman->AddNewAddresses(vAddrOk, pfrom->addr, 2 * 60 * 60);
    if (nEntries < 1000)
        pfrom->fGetAddr = false;
    if (pfrom->fOneShot)
        pfrom->fDisconnect = true;
    return true;
}

bool static ProcessMessage(CNode* pfrom, const std::string& strCommand, CDataStream& vRecv, int64_t nTimeReceived, const CChainParams& chainparams, CConnman* connman, const std::atomic<bool>& interruptMsgProc)
{
    LogPrint(BCLog::NET, "received: %s (%u bytes) peer=%d\n", SanitizeString(strCommand), vRecv.size(), pfrom->GetId());
    if (gArgs.IsArgSet("-dropmessagestest") && GetRand(gArgs.GetArg("-dropmessagestest", 0)) == 0)
    {
        LogPrintf("dropmessagestest DROPPING RECV MESSAGE\n");
        return true;
    }


    if (!(pfrom->GetLocalServices() & NODE_BLOOM) &&
              (strCommand == NetMsgType::FILTERLOAD ||
               strCommand == NetMsgType::FILTERADD))
    {
        if (pfrom->nVersion >= NO_BLOOM_VERSION) {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 100);
            return false;
        } else {
            pfrom->fDisconnect = true;
            return false;
        }
    }

    if (strCommand == NetMsgType::VERSION) {
        // Each connection can only send one version message
        if (pfrom->nVersion != 0)
        {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 1);
            return false;
        }

        int64_t nTime;
        CAddress addrMe;
        CAddress addrFrom;
        uint64_t nNonce = 1;
        uint64_t nServiceInt;
        ServiceFlags nServices;
        int nVersion;
        int nSendVersion;
        std::string cleanSubVer;
        int nStartingHeight = -1;
        bool fRelay = true;

        vRecv >> nVersion >> nServiceInt >> nTime >> addrMe;
        nSendVersion = std::min(nVersion, PROTOCOL_VERSION);
        nServices = ServiceFlags(nServiceInt);
        if (!pfrom->fInbound)
        {
            connman->SetServices(pfrom->addr, nServices);
        }
        if (!pfrom->fInbound && !pfrom->fFeeler && !pfrom->m_manual_connection && !HasAllDesirableServiceFlags(nServices))
        {
            LogPrint(BCLog::NET, "peer=%d does not offer the expected services (%08x offered, %08x expected); disconnecting\n", pfrom->GetId(), nServices, GetDesirableServiceFlags(nServices));
            pfrom->fDisconnect = true;
            return false;
        }

        if (nVersion < MIN_PEER_PROTO_VERSION) {
            // disconnect from peers older than this proto version
            LogPrint(BCLog::NET, "peer=%d using obsolete version %i; disconnecting\n", pfrom->GetId(), nVersion);
            pfrom->fDisconnect = true;
            return false;
        }

        if (!vRecv.empty())
            vRecv >> addrFrom >> nNonce;
        if (!vRecv.empty()) {
            std::string strSubVer;
            vRecv >> LIMITED_STRING(strSubVer, MAX_SUBVERSION_LENGTH);
            cleanSubVer = SanitizeString(strSubVer);
        }
        if (!vRecv.empty()) {
            vRecv >> nStartingHeight;
        }
        if (!vRecv.empty())
            vRecv >> fRelay;
        // Disconnect if we connected to ourself
        if (pfrom->fInbound && !connman->CheckIncomingNonce(nNonce))
        {
            LogPrintf("connected to self at %s, disconnecting\n", pfrom->addr.ToString());
            pfrom->fDisconnect = true;
            return true;
        }

        if (pfrom->fInbound && addrMe.IsRoutable())
        {
            SeenLocal(addrMe);
        }

        // Be shy and don't send version until we hear
        if (pfrom->fInbound)
            PushNodeVersion(pfrom, connman, GetAdjustedTime());

        if (nSendVersion >= WTXID_RELAY_VERSION) {
            connman->PushMessage(pfrom, CNetMsgMaker(INIT_PROTO_VERSION).Make(NetMsgType::WTXIDRELAY));
        }

        connman->PushMessage(pfrom, CNetMsgMaker(INIT_PROTO_VERSION).Make(NetMsgType::VERACK));

        // Announce the support for the BIP155 address relay. The message is
        // queued after our own verack, so that a peer which does not know the
        // message does not receive it in the window in which it still expects
        // the verack. Unknown messages are ignored by the older peers.
        if (!pfrom->IsBlockOnlyConn()) {
            connman->PushMessage(pfrom, CNetMsgMaker(INIT_PROTO_VERSION).Make(NetMsgType::SENDADDRV2));
        }

        pfrom->nServices = nServices;
        pfrom->SetAddrLocal(addrMe);
        {
            LOCK(pfrom->cs_SubVer);
            pfrom->cleanSubVer = cleanSubVer;
        }
        pfrom->nStartingHeight = nStartingHeight;

        // set nodes not relaying blocks and tx and not serving (parts) of the historical blockchain as "clients"
        pfrom->fClient = (!(nServices & NODE_NETWORK) && !(nServices & NODE_NETWORK_LIMITED));

        // set nodes not capable of serving the complete blockchain history as "limited nodes"
        pfrom->m_limited_node = (!(nServices & NODE_NETWORK) && (nServices & NODE_NETWORK_LIMITED));

        {
            LOCK(pfrom->cs_filter);
            pfrom->fRelayTxes = pfrom->IsBlockOnlyConn() ? false : fRelay; // set to true after we get the first filter* message
        }

        // Change version
        pfrom->SetSendVersion(nSendVersion);
        pfrom->nVersion = nVersion;

        if((nServices & NODE_WITNESS))
        {
            LOCK_PEER();
            State(pfrom->GetId())->fHaveWitness = true;
        }

        // Potentially mark this peer as a preferred download peer.
        {
        LOCK_PEER();
        UpdatePreferredDownload(pfrom, State(pfrom->GetId()));
        }

        if (!pfrom->fInbound)
        {
            if (!pfrom->IsBlockOnlyConn()) {
                // Advertise our address
                if (fListen && !::ChainstateActive().IsInitialBlockDownload())
                {
                    CAddress addr = GetLocalAddress(&pfrom->addr, pfrom->GetLocalServices());
                    FastRandomContext insecure_rand;
                    if (addr.IsRoutable())
                    {
                        LogPrint(BCLog::NET, "ProcessMessages: advertising address %s\n", addr.ToString());
                        pfrom->PushAddress(addr, insecure_rand);
                    } else if (IsPeerAddrLocalGood(pfrom)) {
                        addr.SetIP(addrMe);
                        LogPrint(BCLog::NET, "ProcessMessages: advertising address %s\n", addr.ToString());
                        pfrom->PushAddress(addr, insecure_rand);
                    }
                }

                // Get recent addresses
                if (pfrom->fOneShot || pfrom->nVersion >= CADDR_TIME_VERSION || connman->GetAddressCount() < 1000)
                {
                    connman->PushMessage(pfrom, CNetMsgMaker(nSendVersion).Make(NetMsgType::GETADDR));
                    pfrom->fGetAddr = true;

                    // When requesting a getaddr, accept an additional MAX_ADDR_TO_SEND addresses in response
                    // (bypassing the MAX_ADDR_PROCESSING_TOKEN_BUCKET limit).
                    pfrom->nAddrTokenBucket += MAX_ADDR_TO_SEND;
                }
            }
            connman->MarkAddressGood(pfrom->addr);
        }

        std::string remoteAddr;
        if (fLogIPs)
            remoteAddr = ", peeraddr=" + pfrom->addr.ToString();

        LogPrint(BCLog::NET, "receive version message: %s: version %d, blocks=%d, us=%s, peer=%d%s\n",
                  cleanSubVer, pfrom->nVersion,
                  pfrom->nStartingHeight, addrMe.ToString(), pfrom->GetId(),
                  remoteAddr);

        int64_t nTimeOffset = nTime - GetTime();
        pfrom->nTimeOffset = nTimeOffset;
        AddTimeData(pfrom->addr, nTimeOffset);
        if (!pfrom->fInbound) {
            // Only the clocks of our outbound peers are sampled for the time offset tracker, the
            // same way upstream Bitcoin Core does it.
            AddTimeOffsetSample(nTimeOffset);
            GetTimeOffsets().WarnIfOutOfSync();
        }

        // If the peer is old enough to have the old alert system, send it the final alert.
        if (pfrom->nVersion <= 70012) {
            CDataStream finalAlert(ParseHex("60010000000000000000000000ffffff7f00000000ffffff7ffeffff7f01ffffff7f00000000ffffff7f00ffffff7f002f555247454e543a20416c657274206b657920636f6d70726f6d697365642c2075706772616465207265717569726564004630440220653febd6410f470f6bae11cad19c48413becb1ac2c17f908fd0fd53bdc3abd5202206d0e9c96fe88d4a0f01ed9dedae2b6f9e00da94cad0fecaae66ecf689bf71b50"), SER_NETWORK, PROTOCOL_VERSION);
            connman->PushMessage(pfrom, CNetMsgMaker(nSendVersion).Make("alert", finalAlert));
        }

        // Feeler connections exist only to verify if address is online.
        if (pfrom->fFeeler) {
            assert(pfrom->fInbound == false);
            pfrom->fDisconnect = true;
        }
        return true;
    }

    if (pfrom->nVersion == 0) {
        // Must have a version message before anything else
        LOCK_PEER();
        Misbehaving(pfrom->GetId(), 1);
        return false;
    }

    // At this point, the outgoing message serialization version can't change.
    const CNetMsgMaker msgMaker(pfrom->GetSendVersion());

    if (strCommand == NetMsgType::VERACK)
    {
        pfrom->SetRecvVersion(std::min(pfrom->nVersion.load(), PROTOCOL_VERSION));

        if (!pfrom->fInbound) {
            // Mark this node as currently connected, so we update its timestamp later.
            LOCK_PEER();
            State(pfrom->GetId())->fCurrentlyConnected = true;
            LogPrintf("New outbound peer connected: version: %d, blocks=%d, peer=%d%s\n",
                      pfrom->nVersion.load(), pfrom->nStartingHeight, pfrom->GetId(),
                      (fLogIPs ? strprintf(", peeraddr=%s", pfrom->addr.ToString()) : ""));
        }

        if (pfrom->nVersion >= SENDHEADERS_VERSION) {
            // Tell our peer we prefer to receive headers rather than inv's
            // We send this to non-NODE NETWORK peers as well, because even
            // non-NODE NETWORK peers can announce blocks (such as pruning
            // nodes)
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::SENDHEADERS));
        }
        if (pfrom->nVersion >= SHORT_IDS_BLOCKS_VERSION) {
            // Tell our peer we are willing to provide version 1 or 2 cmpctblocks
            // However, we do not request new block announcements using
            // cmpctblock messages.
            // We send this to non-NODE NETWORK peers as well, because
            // they may wish to request compact blocks from us
            bool fAnnounceUsingCMPCTBLOCK = false;
            uint64_t nCMPCTBLOCKVersion = 2;
            if (pfrom->GetLocalServices() & NODE_WITNESS)
                connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::SENDCMPCT, fAnnounceUsingCMPCTBLOCK, nCMPCTBLOCKVersion));
            nCMPCTBLOCKVersion = 1;
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::SENDCMPCT, fAnnounceUsingCMPCTBLOCK, nCMPCTBLOCKVersion));
        }
        pfrom->fSuccessfullyConnected = true;

        if (pfrom->IsAnchorPeer() && connman != nullptr) {
            // The version handshake with the anchor peer succeeded: the retry
            // backoff of the anchor peer is cleared, so that a lost anchor
            // connection is re-established without an additional delay.
            connman->ClearAnchorBackoff(pfrom->addr);
        }

        // announcing existent anchor confirmations for new connected node:
        {
            LOCK_PEER();
            CNodeState* state = State(pfrom->GetId());
            if (state && pfrom->m_wtxid_relay && !state->m_wtxid_relay) {
                state->m_wtxid_relay = true;
                ++g_wtxid_relay_peers;
            }
        }
        {
            LOCK(cs_main);
            panchorAwaitingConfirms->ForEachConfirm([&connman, &msgMaker, &pfrom](const CAnchorConfirmMessage & confirm) {
                CInv inv(MSG_ANCHOR_CONFIRM, confirm.GetHash());
                LogPrint(BCLog::ANCHORING, "%s: inv: confirm message for NEW PEER, hash: %s, peer=%d\n", __func__, inv.hash.ToString(), pfrom->GetId());
                connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::INV, std::vector<CInv>{inv}));
            });
        }

        return true;
    }

    // BIP 339 defines feature negotiation of wtxid relay, which must happen between
    // VERSION and VERACK to avoid relay problems from switching after a connection is up.
    if (strCommand == NetMsgType::WTXIDRELAY) {
        if (pfrom->fSuccessfullyConnected) {
            // Disconnect peers that send a wtxidrelay message after VERACK.
            LogPrint(BCLog::NET, "wtxidrelay received after verack, peer=%d\n", pfrom->GetId());
            pfrom->fDisconnect = true;
            return true;
        }
        if (std::min(pfrom->nVersion.load(), PROTOCOL_VERSION) >= WTXID_RELAY_VERSION) {
            if (!pfrom->m_wtxid_relay) {
                pfrom->m_wtxid_relay = true;
            } else {
                LogPrint(BCLog::NET, "ignoring duplicate wtxidrelay from peer=%d\n", pfrom->GetId());
            }
        } else {
            LogPrint(BCLog::NET, "ignoring wtxidrelay due to old version=%d from peer=%d\n", pfrom->nVersion.load(), pfrom->GetId());
        }
        return true;
    }

    // BIP155 defines the "sendaddrv2" capability message, which announces that
    // the peer understands the "addrv2" message.
    //
    // In contrast to upstream Bitcoin Core, which disconnects the peers that
    // send the message after their verack and sends it between the version and
    // the verack message, the message is accepted before and after the verack
    // here. The deployed peers are pre-change DeFiChain nodes, and the
    // protocol version of this chain is aliased to the network upgrade height,
    // so it cannot be used to detect the support of the message. The message
    // is never a reason to misbehave and never disconnects the peer.
    if (strCommand == NetMsgType::SENDADDRV2) {
        if (!pfrom->m_wants_addrv2) {
            pfrom->m_wants_addrv2 = true;
            LogPrint(BCLog::NET, "Peer supports the BIP155 address relay, peer=%d\n", pfrom->GetId());
            // The peer can now receive the addresses in the BIP155 format,
            // so the local privacy network services are announced to it.
            AdvertiseLocalPrivacy(pfrom);
        } else {
            LogPrint(BCLog::NET, "Ignoring duplicate sendaddrv2 from peer=%d\n", pfrom->GetId());
        }
        return true;
    }

    if (!pfrom->fSuccessfullyConnected) {
        // Must have a verack message before anything else
        LOCK_PEER();
        Misbehaving(pfrom->GetId(), 1);
        return false;
    }

    if (strCommand == NetMsgType::ADDR) {
        if (pfrom->IsBlockOnlyConn()) {
            LogPrint(BCLog::NET, "Ignoring \"addr\" from block-relay-only peer=%d\n", pfrom->GetId());
            return true;
        }
        std::vector<CAddress> vAddr;
        vRecv >> vAddr;

        // Don't want addr from older versions unless seeding
        if (pfrom->nVersion < CADDR_TIME_VERSION && connman->GetAddressCount() > 1000)
            return true;
        if (vAddr.size() > 1000)
        {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 20, strprintf("message addr size() = %u", vAddr.size()));
            return false;
        }

        return ProcessAddrs(pfrom, NetMsgType::ADDR, vAddr.size(), std::move(vAddr), connman, interruptMsgProc);
    }

    if (strCommand == NetMsgType::ADDRV2) {
        if (pfrom->IsBlockOnlyConn()) {
            LogPrint(BCLog::NET, "Ignoring \"addrv2\" from block-relay-only peer=%d\n", pfrom->GetId());
            return true;
        }
        std::vector<CAddress> vAddr;
        // The entries are decoded one by one. An invalid entry is ignored, it
        // never misbehaves and never disconnects the peer.
        const uint64_t nCount = DecodeAddrV2Message(vRecv, vAddr);

        // Don't want addr from older versions unless seeding
        if (pfrom->nVersion < CADDR_TIME_VERSION && connman->GetAddressCount() > 1000)
            return true;
        if (nCount > MAX_ADDRV2_ENTRIES)
        {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 20, strprintf("message addrv2 size() = %u", nCount));
            return false;
        }

        return ProcessAddrs(pfrom, NetMsgType::ADDRV2, nCount, std::move(vAddr), connman, interruptMsgProc);
    }

    if (strCommand == NetMsgType::SENDHEADERS) {
        LOCK_PEER();
        State(pfrom->GetId())->fPreferHeaders = true;
        return true;
    }

    if (strCommand == NetMsgType::SENDCMPCT) {
        bool fAnnounceUsingCMPCTBLOCK = false;
        uint64_t nCMPCTBLOCKVersion = 0;
        vRecv >> fAnnounceUsingCMPCTBLOCK >> nCMPCTBLOCKVersion;
        if (nCMPCTBLOCKVersion == 1 || ((pfrom->GetLocalServices() & NODE_WITNESS) && nCMPCTBLOCKVersion == 2)) {
            LOCK_PEER();
            // fProvidesHeaderAndIDs is used to "lock in" version of compact blocks we send (fWantsCmpctWitness)
            if (!State(pfrom->GetId())->fProvidesHeaderAndIDs) {
                State(pfrom->GetId())->fProvidesHeaderAndIDs = true;
                State(pfrom->GetId())->fWantsCmpctWitness = nCMPCTBLOCKVersion == 2;
            }
            if (State(pfrom->GetId())->fWantsCmpctWitness == (nCMPCTBLOCKVersion == 2)) { // ignore later version announces
                State(pfrom->GetId())->fPreferHeaderAndIDs = fAnnounceUsingCMPCTBLOCK;
                // Save whether the peer selects us as BIP152 high-bandwidth peer
                // (receiving sendcmpct(1) signals high-bandwidth, sendcmpct(0) low-bandwidth).
                // Note: as in upstream Bitcoin Core, the flag is only updated when the announced
                // compact block version matches the locked-in version, hence a version-mismatched
                // sendcmpct does not reset an already set flag.
                pfrom->m_bip152_highbandwidth_from = fAnnounceUsingCMPCTBLOCK;
            }
            if (!State(pfrom->GetId())->fSupportsDesiredCmpctVersion) {
                if (pfrom->GetLocalServices() & NODE_WITNESS)
                    State(pfrom->GetId())->fSupportsDesiredCmpctVersion = (nCMPCTBLOCKVersion == 2);
                else
                    State(pfrom->GetId())->fSupportsDesiredCmpctVersion = (nCMPCTBLOCKVersion == 1);
            }
        }
        return true;
    }

    if (strCommand == NetMsgType::INV) {
        std::vector<CInv> vInv;
        vRecv >> vInv;
        if (vInv.size() > MAX_INV_SZ)
        {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 20, strprintf("message inv size() = %u", vInv.size()));
            return false;
        }

        bool fBlocksOnly = !g_relay_txes || pfrom->IsBlockOnlyConn();

        // Allow whitelisted peers to send data other than blocks in blocks only mode if whitelistrelay is true
        if (!pfrom->IsBlockOnlyConn() && pfrom->HasPermission(PF_RELAY))
            fBlocksOnly = false;

        // The inventory loop does not hold cs_main anymore: the peer
        // bookkeeping runs under g_cs_peer_state and the chain state is read in
        // short, dedicated scopes (AlreadyHave() and UpdateBlockAvailability()
        // take cs_main themselves, with g_cs_peer_state as the outer lock).
        LOCK_PEER();

        uint32_t nFetchFlags = GetFetchFlags(pfrom);
        const auto current_time = GetTime<std::chrono::microseconds>();
        uint256* best_block{nullptr};
        const bool fInIBD = ::ChainstateActive().IsInitialBlockDownload();
        std::vector<CInv> vAnchorGetData;
        std::set<uint256> seenAnchorInvs;
        CNodeState* pnodeState = State(pfrom->GetId());
        if (pnodeState) {
            for (auto itFlight = pnodeState->m_anchor_in_flight.begin(); itFlight != pnodeState->m_anchor_in_flight.end(); ) {
                if (current_time - itFlight->second >= ANCHOR_IN_FLIGHT_TIMEOUT) {
                    itFlight = pnodeState->m_anchor_in_flight.erase(itFlight);
                } else {
                    ++itFlight;
                }
            }
        }

        for (CInv &inv : vInv)
        {
            if (interruptMsgProc)
                return true;

            if ((inv.IsMsgWtx() && !pfrom->m_wtxid_relay) ||
                ((inv.IsMsgTx() || inv.type == MSG_WITNESS_TX) && pfrom->m_wtxid_relay)) {
                LogPrint(BCLog::NET, "ignoring %s inv incompatible with wtxidrelay=%d from peer=%d\n",
                         inv.ToString(), pfrom->m_wtxid_relay, pfrom->GetId());
                continue;
            }

            bool fAlreadyHave = AlreadyHave(inv);
            LogPrint(BCLog::NET, "got inv: %s  %s peer=%d\n", inv.ToString(), fAlreadyHave ? "have" : "new", pfrom->GetId());

            if (inv.type == MSG_TX) {
                inv.type |= nFetchFlags;
            }

            if (inv.type == MSG_BLOCK) {
                UpdateBlockAvailability(pfrom->GetId(), inv.hash);
                if (!fAlreadyHave && !fImporting && !fReindex && !mapBlocksInFlight.count(inv.hash)) {
                    // Headers-first is the primary method of announcement on
                    // the network. If a node fell back to sending blocks by inv,
                    // it's probably for a re-org. The final block hash
                    // provided should be the highest, so send a getheaders and
                    // then fetch the blocks we need to catch up.
                    best_block = &inv.hash;
                }
            }
            else if (inv.type == MSG_ANCHOR_AUTH || inv.type == MSG_ANCHOR_CONFIRM) {
                if (!fAlreadyHave && !fImporting && !fReindex && !fInIBD &&
                    seenAnchorInvs.insert(inv.hash).second && pnodeState &&
                    !pnodeState->m_anchor_in_flight.count(inv.hash) &&
                    pnodeState->m_anchor_in_flight.size() < MAX_PEER_ANCHOR_IN_FLIGHT) {
                    pnodeState->m_anchor_in_flight.emplace(inv.hash, current_time);
                    vAnchorGetData.push_back(inv);
                }
            }
            else if (inv.IsGenTxMsg())
            {
                pfrom->AddInventoryKnown(inv);
                if (fBlocksOnly) {
                    LogPrint(BCLog::NET, "transaction (%s) inv sent in violation of protocol peer=%d\n", inv.hash.ToString(), pfrom->GetId());
                } else if (!fAlreadyHave && !fImporting && !fReindex && !::ChainstateActive().IsInitialBlockDownload()) {
                    AddTxAnnouncement(*pfrom, ToGenTxid(inv), current_time);
                }
            }
        }

        for (size_t offset = 0; offset < vAnchorGetData.size(); offset += MAX_GETDATA_SZ) {
            const size_t end = std::min(offset + static_cast<size_t>(MAX_GETDATA_SZ), vAnchorGetData.size());
            std::vector<CInv> batch(vAnchorGetData.begin() + offset, vAnchorGetData.begin() + end);
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETDATA, batch));
        }

        if (best_block != nullptr) {
            LOCK(cs_main);
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETHEADERS, ::ChainActive().GetLocator(pindexBestHeader), *best_block));
            LogPrint(BCLog::NET, "getheaders (%d) %s to peer=%d\n", pindexBestHeader->nHeight, best_block->ToString(), pfrom->GetId());
        }

        return true;
    }

    if (strCommand == NetMsgType::GETDATA) {
        std::vector<CInv> vInv;
        vRecv >> vInv;
        if (vInv.size() > MAX_INV_SZ)
        {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 20, strprintf("message getdata size() = %u", vInv.size()));
            return false;
        }

        LogPrint(BCLog::NET, "received getdata (%u invsz) peer=%d\n", vInv.size(), pfrom->GetId());

        if (vInv.size() > 0) {
            LogPrint(BCLog::NET, "received getdata for: %s peer=%d\n", vInv[0].ToString(), pfrom->GetId());
        }

        pfrom->vRecvGetData.insert(pfrom->vRecvGetData.end(), vInv.begin(), vInv.end());
        ProcessGetData(pfrom, chainparams, connman, interruptMsgProc);
        return true;
    }

    if (strCommand == NetMsgType::ANCHORAUTH) {
        // Ignore until we have chain context to validate auth
        if (fImporting || fReindex || ::ChainstateActive().IsInitialBlockDownload()) {
            LogPrint(BCLog::NET, "Ignoring anchorauth from peer=%d because node is in initial block download\n", pfrom->GetId());
            return true;
        }
        CAnchorAuthMessage auth;
        vRecv >> auth;
        const uint256 authHash = auth.GetHash();

        bool fAccepted = false;
        bool fInvalidAuth = false;
        bool fDoubleSign = false;
        // don't check spv here, but only our anchor index!
        {
            LOCK(cs_main);
            if (panchorauths->GetAuth(authHash)) {
                // reject ? or just skip
            } else if (panchorauths->GetVote(auth.GetSignHash(), auth.GetSigner())) {
                // disconnect immediately! possible even ban here, but only if sender peer is an author itself
                pfrom->fDisconnect = true;
                fDoubleSign = true;
            } else {
                LogPrint(BCLog::ANCHORING, "Got anchor auth, hash %s, blockheight: %d\n", authHash.ToString(), auth.height);

                // if valid, add and rebroadcast
                if (panchorauths->ValidateAuth(auth)) {
                    panchorauths->AddAuth(auth);
                    RelayAnchorAuths({CInv(MSG_ANCHOR_AUTH, authHash)}, *connman, pfrom);
                    fAccepted = true;
                } else {
                    fInvalidAuth = true;
                }
            }
        } // release cs_main before acquiring g_cs_peer_state

        {
            LOCK_PEER();
            if (CNodeState* pnodeState = State(pfrom->GetId())) {
                pnodeState->m_anchor_in_flight.erase(authHash);
            }
            if (fInvalidAuth) {
                Misbehaving(pfrom->GetId(), INVALID_ANCHOR_MISBEHAVIOR_SCORE,
                            strprintf("invalid anchorauth %s", authHash.ToString()));
            }
        }
        return !fDoubleSign && fAccepted;
    }

    if (strCommand == NetMsgType::ANCHORCONFIRM) {
        if (fImporting || fReindex || ::ChainstateActive().IsInitialBlockDownload()) {
            LogPrint(BCLog::NET, "Ignoring anchorconfirm from peer=%d because node is in initial block download\n", pfrom->GetId());
            return true;
        }

        CAnchorConfirmMessage confirmMessage;
        vRecv >> confirmMessage;
        const uint256 confirmHash = confirmMessage.GetHash();

        bool fPenalizeConfirm = false;
        {
            LOCK(cs_main);

            if (!panchorAwaitingConfirms->GetConfirm(confirmHash)) {
                LogPrint(BCLog::ANCHORING, "Got anchor confirm, hash %s, Anchor Message hash: %d\n", confirmHash.ToString(), confirmMessage.btcTxHash.ToString());
                // if valid, AND UNIQUE AGAINST VOTER (this is encapsulated in the index itself) - add and rebroadcast
                if (panchorAwaitingConfirms->Validate(confirmMessage)) {
                    if (panchorAwaitingConfirms->Add(confirmMessage)) {
                        RelayAnchorConfirm(confirmHash, *connman, pfrom);
                    }
                } else {
                    const bool fBenignConfirmFailure =
                        !confirmMessage.GetSigner().IsNull() &&
                        (!::ChainActive()[confirmMessage.anchorHeight] ||
                         static_cast<bool>(pcustomcsview->GetRewardForAnchor(confirmMessage.btcTxHash)));
                    fPenalizeConfirm = !fBenignConfirmFailure;
                }
            }
        } // release cs_main before acquiring g_cs_peer_state

        {
            LOCK_PEER();
            if (CNodeState* pnodeState = State(pfrom->GetId())) {
                pnodeState->m_anchor_in_flight.erase(confirmHash);
            }
            if (fPenalizeConfirm) {
                Misbehaving(pfrom->GetId(), INVALID_ANCHOR_MISBEHAVIOR_SCORE,
                            strprintf("invalid anchorconfirm %s", confirmHash.ToString()));
            }
        }

        return !fPenalizeConfirm;
    }

    if (strCommand == NetMsgType::GETBLOCKS) {
        CBlockLocator locator;
        uint256 hashStop;
        vRecv >> locator >> hashStop;

        if (locator.vHave.size() > MAX_LOCATOR_SZ) {
            LogPrint(BCLog::NET, "getblocks locator size %lld > %d, disconnect peer=%d\n", locator.vHave.size(), MAX_LOCATOR_SZ, pfrom->GetId());
            pfrom->fDisconnect = true;
            return true;
        }

        // We might have announced the currently-being-connected tip using a
        // compact block, which resulted in the peer sending a getblocks
        // request, which we would otherwise respond to without the new block.
        // To avoid this situation we simply verify that we are on our best
        // known chain now. This is super overkill, but we handle it better
        // for getheaders requests, and there are no known nodes which support
        // compact blocks but still use getblocks to request blocks.
        {
            std::shared_ptr<const CBlock> a_recent_block;
            {
                LOCK(cs_most_recent_block);
                a_recent_block = most_recent_block;
            }
            CValidationState state;
            if (!ActivateBestChain(state, Params(), a_recent_block)) {
                LogPrint(BCLog::NET, "failed to activate chain (%s)\n", FormatStateMessage(state));
            }
        }

        LOCK(cs_main);

        // Find the last block the caller has in the main chain
        const CBlockIndex* pindex = FindForkInGlobalIndex(::ChainActive(), locator);

        // Send the rest of the chain
        if (pindex)
            pindex = ::ChainActive().Next(pindex);
        int nLimit = 500;
        LogPrint(BCLog::NET, "getblocks %d to %s limit %d from peer=%d\n", (pindex ? pindex->nHeight : -1), hashStop.IsNull() ? "end" : hashStop.ToString(), nLimit, pfrom->GetId());
        for (; pindex; pindex = ::ChainActive().Next(pindex))
        {
            if (pindex->GetBlockHash() == hashStop)
            {
                LogPrint(BCLog::NET, "  getblocks stopping at %d %s\n", pindex->nHeight, pindex->GetBlockHash().ToString());
                break;
            }
            // If pruning, don't inv blocks unless we have on disk and are likely to still have
            // for some reasonable time window (1 hour) that block relay might require.
            const int nPrunedBlocksLikelyToHave = MIN_BLOCKS_TO_KEEP - 3600 / chainparams.GetConsensus().pos.nTargetSpacing;
            if (fPruneMode && (!(pindex->nStatus & BLOCK_HAVE_DATA) || pindex->nHeight <= ::ChainActive().Tip()->nHeight - nPrunedBlocksLikelyToHave))
            {
                LogPrint(BCLog::NET, " getblocks stopping, pruned or too old block at %d %s\n", pindex->nHeight, pindex->GetBlockHash().ToString());
                break;
            }
            pfrom->PushInventory(CInv(MSG_BLOCK, pindex->GetBlockHash()));
            if (--nLimit <= 0)
            {
                // When this block is requested, we'll send an inv that'll
                // trigger the peer to getblocks the next batch of inventory.
                LogPrint(BCLog::NET, "  getblocks stopping at limit %d %s\n", pindex->nHeight, pindex->GetBlockHash().ToString());
                pfrom->hashContinue = pindex->GetBlockHash();
                break;
            }
        }
        return true;
    }

    if (strCommand == NetMsgType::GETBLOCKTXN) {
        BlockTransactionsRequest req;
        vRecv >> req;

        std::shared_ptr<const CBlock> recent_block;
        {
            LOCK(cs_most_recent_block);
            if (most_recent_block_hash == req.blockhash)
                recent_block = most_recent_block;
            // Unlock cs_most_recent_block to avoid cs_main lock inversion
        }
        if (recent_block) {
            SendBlockTransactions(*recent_block, req, pfrom, connman);
            return true;
        }

        CBlock block;
        {
            LOCK_PEER();
            LOCK_CHAIN();

            const CBlockIndex* pindex = LookupBlockIndex(req.blockhash);
            if (!pindex || !(pindex->nStatus & BLOCK_HAVE_DATA)) {
                LogPrint(BCLog::NET, "Peer %d sent us a getblocktxn for a block we don't have\n", pfrom->GetId());
                return true;
            }

            if (pindex->nHeight < ::ChainActive().Height() - MAX_BLOCKTXN_DEPTH) {
                // If an older block is requested (should never happen in practice,
                // but can happen in tests) send a block response instead of a
                // blocktxn response. Sending a full block response instead of a
                // small blocktxn response is preferable in the case where a peer
                // might maliciously send lots of getblocktxn requests to trigger
                // expensive disk reads, because it will require the peer to
                // actually receive all the data read from disk over the network.
                LogPrint(BCLog::NET, "Peer %d sent us a getblocktxn for a block > %i deep\n", pfrom->GetId(), MAX_BLOCKTXN_DEPTH);
                CInv inv;
                inv.type = State(pfrom->GetId())->fWantsCmpctWitness ? MSG_WITNESS_BLOCK : MSG_BLOCK;
                inv.hash = req.blockhash;
                pfrom->vRecvGetData.push_back(inv);
                // The message processing loop will go around again (without pausing) and we'll respond then (without cs_main)
                return true;
            }

            bool ret = ReadBlockFromDisk(block, pindex, chainparams.GetConsensus());
            assert(ret);
        }

        SendBlockTransactions(block, req, pfrom, connman);
        return true;
    }

    if (strCommand == NetMsgType::GETHEADERS) {
        CBlockLocator locator;
        uint256 hashStop;
        vRecv >> locator >> hashStop;

        if (locator.vHave.size() > MAX_LOCATOR_SZ) {
            LogPrint(BCLog::NET, "getheaders locator size %lld > %d, disconnect peer=%d\n", locator.vHave.size(), MAX_LOCATOR_SZ, pfrom->GetId());
            pfrom->fDisconnect = true;
            return true;
        }

        LOCK_PEER();
        LOCK_CHAIN();
        if (::ChainstateActive().IsInitialBlockDownload() && !pfrom->HasPermission(PF_NOBAN)) {
            if (fImporting || fReindex) {
                // While the block index is imported or rebuilt the headers of the active chain
                // are not served at all, the peer has to wait until the import has finished.
                LogPrint(BCLog::NET, "Ignoring getheaders from peer=%d because the node is importing or reindexing\n", pfrom->GetId());
                return true;
            }
            const CBlockIndex* tip = ::ChainActive().Tip();
            if (tip == nullptr || tip->nChainWork < nMinimumChainWork) {
                // The active chain does not have the minimum amount of work yet, so its headers
                // are not served. Answer with an empty headers message instead of staying
                // silent, so that the peer does not consider the node unresponsive.
                LogPrint(BCLog::NET, "getheaders from peer=%d answered with an empty headers message because the active chain has less than the minimum chain work\n", pfrom->GetId());
                connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::HEADERS, std::vector<CBlock>()));
                return true;
            }
            // Serving the headers during the initial block download is required to not dead-lock
            // the header sync between nodes whose tips are older than the maximum tip age.
            LogPrint(BCLog::NET, "getheaders from peer=%d served during the initial block download\n", pfrom->GetId());
        }

        CNodeState *nodestate = State(pfrom->GetId());
        const CBlockIndex* pindex = nullptr;
        if (locator.IsNull())
        {
            // If locator is null, return the hashStop block
            pindex = LookupBlockIndex(hashStop);
            if (!pindex) {
                return true;
            }

            if (!BlockRequestAllowed(pindex, chainparams.GetConsensus())) {
                LogPrint(BCLog::NET, "%s: ignoring request from peer=%i for old block header that isn't in the main chain\n", __func__, pfrom->GetId());
                return true;
            }
        }
        else
        {
            // Find the last block the caller has in the main chain
            pindex = FindForkInGlobalIndex(::ChainActive(), locator);
            if (pindex)
                pindex = ::ChainActive().Next(pindex);
        }

        // we must use CBlocks, as CBlockHeaders won't include the 0x00 nTx count at the end
        std::vector<CBlock> vHeaders;
        int nLimit = MAX_HEADERS_RESULTS;
        LogPrint(BCLog::NET, "getheaders %d to %s from peer=%d\n", (pindex ? pindex->nHeight : -1), hashStop.IsNull() ? "end" : hashStop.ToString(), pfrom->GetId());
        for (; pindex; pindex = ::ChainActive().Next(pindex))
        {
            vHeaders.push_back(pindex->GetBlockHeader());
            if (--nLimit <= 0 || pindex->GetBlockHash() == hashStop)
                break;
        }
        // pindex can be nullptr either if we sent ::ChainActive().Tip() OR
        // if our peer has ::ChainActive().Tip() (and thus we are sending an empty
        // headers message). In both cases it's safe to update
        // pindexBestHeaderSent to be our tip.
        //
        // It is important that we simply reset the BestHeaderSent value here,
        // and not max(BestHeaderSent, newHeaderSent). We might have announced
        // the currently-being-connected tip using a compact block, which
        // resulted in the peer sending a headers request, which we respond to
        // without the new block. By resetting the BestHeaderSent, we ensure we
        // will re-announce the new block via headers (or compact blocks again)
        // in the SendMessages logic.
        nodestate->pindexBestHeaderSent = pindex ? pindex : ::ChainActive().Tip();
        connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::HEADERS, vHeaders));
        return true;
    }

    if (strCommand == NetMsgType::GETANCHORAUTHS) {
        uint256 lowHash, highHash;
        vRecv >> lowHash >> highHash;

        LOCK(cs_main);
        CBlockIndex const * pLowRequested = LookupBlockIndex(lowHash);
        if (!pLowRequested || !::ChainActive().Contains(pLowRequested)) {
            LogPrint(BCLog::NET, "getauths: requested block hash %s not found or is not in active chain\n", lowHash.GetHex());
            return false;
        }

        // walking from tip down to the topAnchor or requested block (depends on which is higher)
        // sending all existing auths that belongs to active chain
        // possible optimization: stops when first quorum reached (irl, no need to walk deeper)
        auto topAnchor = panchors->GetActiveAnchor();
        // limit requested by the top anchor, if any
        if (topAnchor && topAnchor->anchor.height > static_cast<THeight>(pLowRequested->nHeight) && topAnchor->anchor.height <= (uint64_t) ::ChainActive().Height()) {
            pLowRequested = ::ChainActive()[topAnchor->anchor.height];
            assert(pLowRequested);
        }

        CBlockIndex const * pHighRequested = LookupBlockIndex(highHash);
        if (!pHighRequested)
            pHighRequested = ::ChainActive().Tip();

        LogPrint(BCLog::NET, "getauths down from %d to %d for peer=%d\n", pHighRequested->nHeight, pLowRequested->nHeight, pfrom->GetId());
        std::vector<CInv> vInv;
        panchorauths->ForEachAnchorAuthByHeight([pLowRequested, pHighRequested, &vInv](const CAnchorAuthIndex::Auth & auth) {
            if ((int)auth.height > pHighRequested->nHeight)
                return true; // continue
            if ((int)auth.height < pLowRequested->nHeight)
                return false; // break

            CBlockIndex const * pindex = LookupBlockIndex(auth.blockHash);
            if (pindex && ::ChainActive().Contains(pindex)) {
                vInv.push_back(CInv(MSG_ANCHOR_AUTH, auth.GetHash()));
                if (vInv.size() >= MAX_ANCHOR_AUTHS_PER_RESPONSE) {
                    return false; // cap reached
                }
            }
            return true;
        });
        if (vInv.size() > 0) {
            LogPrint(BCLog::NET, "getauths: send auths invs: %d to peer=%d\n", vInv.size(), pfrom->GetId());
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::INV, vInv));
        }
        return true;
    }

    if (strCommand == NetMsgType::TX) {
        // Stop processing the transaction early if
        // We are in blocks only mode and peer is either not whitelisted or whitelistrelay is off,
        // or if this is a block-relay-only connection.
        if (pfrom->IsBlockOnlyConn() || (!g_relay_txes && !pfrom->HasPermission(PF_RELAY)))
        {
            LogPrint(BCLog::NET, "transaction sent in violation of protocol peer=%d\n", pfrom->GetId());
            return true;
        }

        CTransactionRef ptx;
        vRecv >> ptx;
        const CTransaction& tx = *ptx;

        const CInv wtx_inv(MSG_WTX, tx.GetWitnessHash());
        CInv inv(pfrom->m_wtxid_relay ? MSG_WTX : MSG_TX, pfrom->m_wtxid_relay ? tx.GetWitnessHash() : tx.GetHash());
        pfrom->AddInventoryKnown(inv);
        if (pfrom->m_wtxid_relay) {
            pfrom->AddInventoryKnown(CInv(MSG_TX, tx.GetHash()));
        }

        // The peer bookkeeping does not need the chain lock: it is done under
        // g_cs_peer_state, while the mempool acceptance below keeps cs_main
        // (AcceptToMemoryPool() requires it, see the Stage B follow-up).
        {
            LOCK_PEER();
            g_txrequest.ReceivedResponse(pfrom->GetId(), tx.GetHash());
            g_txrequest.ReceivedResponse(pfrom->GetId(), tx.GetWitnessHash());
        }

        bool fMissingInputs = false;
        CValidationState state;

        std::list<CTransactionRef> lRemovedTxn;

        bool fAlreadyHave = false;
        bool fReconsiderable = false;
        {
            // AlreadyHave() accesses the peer state (recentRejects,
            // hashRecentRejectsChainTip) and acquires cs_main internally, so it
            // must be called with g_cs_peer_state held (lock order:
            // g_cs_peer_state -> cs_main).
            LOCK_PEER();
            fAlreadyHave = AlreadyHave(wtx_inv, /*include_reconsiderable=*/false);
            fReconsiderable = !fAlreadyHave && recentRejectsReconsiderable->contains(tx.GetWitnessHash());
        }

        // Helper: find an eligible same-peer orphan child to form a 1-parent-1-child package.
        // Never holds g_cs_peer_state and g_cs_orphans simultaneously and never acquires cs_main.
        auto find_1p1c_package = [&](const CTransactionRef& parent_tx, NodeId nodeid) -> std::optional<Package> {
            std::vector<CTransactionRef> children;
            {
                LOCK_ORPHANS();
                children = GetOrphanage().GetChildrenFromSamePeer(parent_tx, nodeid);
            }
            for (const CTransactionRef& child : children) {
                if (mempool.exists(GenTxid::Txid(child->GetHash()))) {
                    LOCK_ORPHANS();
                    GetOrphanage().EraseTx(Wtxid::FromUint256(child->GetWitnessHash()));
                    continue;
                }
                Package pkg{parent_tx, child};
                const uint256 pkg_hash = GetPackageHash(pkg);
                {
                    LOCK_PEER();
                    if (recentRejectsReconsiderable->contains(pkg_hash) ||
                        recentRejects->contains(child->GetHash()) ||
                        recentRejects->contains(child->GetWitnessHash())) {
                        continue;
                    }
                }
                return pkg;
            }
            return std::nullopt;
        };

        // Helper: validate and submit a 1p1c package, handling relay, orphanage cleanup, and reject caching.
        // ProcessNewPackage() acquires cs_main internally; do not call under cs_main or LOCK_ORPHANS().
        auto try_process_1p1c_package = [&](const Package& pkg) -> bool {
            const PackageMempoolAcceptResult pkg_result =
                ProcessNewPackage(mempool, pkg, /*max_tx_fees=*/{}, /*test_accept=*/false);
            const bool pkg_accepted =
                pkg_result.m_result_type == PackageValidationResult::PCKG_RESULT_UNSET &&
                pkg_result.m_package_error.empty() &&
                !pkg_result.m_tx_results.empty() &&
                std::all_of(pkg_result.m_tx_results.begin(), pkg_result.m_tx_results.end(),
                            [](const PackageTxResult& r) { return r.allowed; });

            if (!pkg_accepted) {
                {
                    LOCK_PEER();
                    recentRejectsReconsiderable->insert(GetPackageHash(pkg));
                }
                LogPrint(BCLog::MEMPOOLREJ, "1p1c package (%s, %s) from peer=%d was not accepted: %s\n",
                    pkg.front()->GetHash().ToString(),
                    pkg.back()->GetHash().ToString(),
                    pfrom->GetId(),
                    pkg_result.m_package_error);
                return false;
            }

            {
                LOCK_CHAIN();
                LOCK_ORPHANS();
                mempool.xcheck(&::ChainstateActive().CoinsTip(), pcustomcsview.get(), chainparams);
                for (const CTransactionRef& pkg_tx : pkg) {
                    RelayTransaction(pkg_tx->GetHash(), *connman);
                    for (const auto& [child_txid, child_peer] : GetOrphanage().GetChildren(pkg_tx)) {
                        pfrom->orphan_work_set.insert(child_txid);
                    }
                }
                GetOrphanage().EraseTx(Wtxid::FromUint256(pkg.back()->GetWitnessHash()));
                pfrom->nLastTXTime = GetTime();
                LogPrint(BCLog::MEMPOOL, "AcceptPackage: peer=%d: accepted 1p1c package (%s, %s) (poolsz %u txn, %u kB)\n",
                    pfrom->GetId(),
                    pkg.front()->GetHash().ToString(),
                    pkg.back()->GetHash().ToString(),
                    mempool.size(), mempool.DynamicMemoryUsage() / 1000);
                ProcessOrphanTx(connman, pfrom->orphan_work_set, lRemovedTxn, chainparams);
            }
            {
                LOCK_PEER();
                for (const CTransactionRef& pkg_tx : pkg) {
                    g_txrequest.ForgetTxHash(pkg_tx->GetHash());
                    g_txrequest.ForgetTxHash(pkg_tx->GetWitnessHash());
                }
            }
            return true;
        };

        if (fAlreadyHave) {
            {
                LOCK_PEER();
                g_txrequest.ForgetTxHash(tx.GetHash());
                g_txrequest.ForgetTxHash(tx.GetWitnessHash());
            }
            // The transaction is already known. If it is an orphan, record the new announcer:
            // the orphan must survive the disconnect of this peer as long as another peer
            // announced it as well.
            LOCK_ORPHANS();
            const Wtxid wtxid{Wtxid::FromUint256(ptx->GetWitnessHash())};
            if (GetOrphanage().HaveTx(wtxid)) {
                GetOrphanage().AddAnnouncer(wtxid, pfrom->GetId());
            }
        }

        bool fAccepted = false;
        if (fReconsiderable) {
            // Previously rejected for a reconsiderable policy reason (e.g., low fee).
            // Do not re-run single-tx validation; opportunistically try 1p1c package
            // acceptance with a same-peer orphan child if one is available.
            if (const auto pkg = find_1p1c_package(ptx, pfrom->GetId())) {
                fAccepted = try_process_1p1c_package(*pkg);
            }
            if (!fAccepted) {
                LOCK_PEER();
                g_txrequest.ForgetTxHash(tx.GetHash());
                g_txrequest.ForgetTxHash(tx.GetWitnessHash());
            }
            fAlreadyHave = true;
        }

        if (!fAlreadyHave) {
            LOCK_CHAIN();
            LOCK_ORPHANS();
            if (AcceptToMemoryPool(mempool, state, ptx, &fMissingInputs, &lRemovedTxn, false /* bypass_limits */, 0 /* nAbsurdFee */)) {
                fAccepted = true;
                mempool.xcheck(&::ChainstateActive().CoinsTip(), pcustomcsview.get(), chainparams);
                RelayTransaction(tx.GetHash(), *connman);
                for (const auto& [child_txid, child_peer] : GetOrphanage().GetChildren(ptx)) {
                    pfrom->orphan_work_set.insert(child_txid);
                }

                pfrom->nLastTXTime = GetTime();

                LogPrint(BCLog::MEMPOOL, "AcceptToMemoryPool: peer=%d: accepted %s (poolsz %u txn, %u kB)\n",
                    pfrom->GetId(),
                    tx.GetHash().ToString(),
                    mempool.size(), mempool.DynamicMemoryUsage() / 1000);

                // Recursively process any orphan transactions that depended on this one
                ProcessOrphanTx(connman, pfrom->orphan_work_set, lRemovedTxn, chainparams);
            }
        }

        if (fAccepted) {
            // Once accepted into the mempool, we can forget about any requests for it.
            LOCK_PEER();
            g_txrequest.ForgetTxHash(tx.GetHash());
            g_txrequest.ForgetTxHash(tx.GetWitnessHash());
        }

        if (!fAccepted && !fAlreadyHave && !fMissingInputs &&
            state.GetReason() == ValidationInvalidReason::TX_RECONSIDERABLE) {
            // Record in recentRejectsReconsiderable first, then opportunistically try
            // 1p1c package acceptance if a same-peer orphan child is already waiting.
            {
                LOCK_PEER();
                InsertRecentReject(tx, state.GetReason());
            }
            if (const auto pkg = find_1p1c_package(ptx, pfrom->GetId())) {
                if (try_process_1p1c_package(*pkg)) {
                    fAccepted = true;
                    state = CValidationState();
                }
            }
        }

        if (!fAccepted && fMissingInputs)
        {
            bool fRejectedParents = false; // It may be the case that the orphans parents have all been rejected
            {
                std::set<uint256> unique_parents;
                for (const CTxIn& txin : tx.vin) {
                    unique_parents.insert(txin.prevout.hash);
                }
                size_t reconsiderable_parents = 0;
                LOCK_PEER();
                for (const uint256& parent_txid : unique_parents) {
                    if (recentRejects->contains(parent_txid)) {
                        fRejectedParents = true;
                        break;
                    }
                    if (recentRejectsReconsiderable->contains(parent_txid) &&
                        !mempool.exists(GenTxid::Txid(parent_txid))) {
                        ++reconsiderable_parents;
                        if (reconsiderable_parents > 1) {
                            fRejectedParents = true;
                            break;
                        }
                    }
                }
            }
            if (!fRejectedParents) {
                const auto current_time = GetTime<std::chrono::microseconds>();

                {
                    LOCK_PEER();
                    uint32_t nFetchFlags = GetFetchFlags(pfrom);
                    for (const CTxIn& txin : tx.vin) {
                        // Request missing parents by txid regardless of m_wtxid_relay
                        // (TXID_RELAY_DELAY gives in-flight MSG_WTX announcements priority).
                        // Allow re-requesting a parent that is only in recentRejectsReconsiderable.
                        CInv _inv(MSG_TX | nFetchFlags, txin.prevout.hash);
                        pfrom->AddInventoryKnown(_inv);
                        if (!AlreadyHave(_inv, /*include_reconsiderable=*/false)) AddTxAnnouncement(*pfrom, ToGenTxid(_inv), current_time);
                    }
                    // Once added to the orphan pool, a tx is considered AlreadyHave, and we shouldn't request it anymore.
                    g_txrequest.ForgetTxHash(tx.GetHash());
                    g_txrequest.ForgetTxHash(tx.GetWitnessHash());
                }
                {
                    LOCK_ORPHANS();
                    AddOrphanTx(ptx, pfrom->GetId());
                }

                // DoS prevention: do not allow the orphan pool to grow unbounded
                unsigned int nMaxOrphanTx = (unsigned int)std::max((int64_t)0, gArgs.GetArg("-maxorphantx", DEFAULT_MAX_ORPHAN_TRANSACTIONS));
                unsigned int nEvicted = LimitOrphanTxSize(nMaxOrphanTx);
                if (nEvicted > 0) {
                    LogPrint(BCLog::MEMPOOL, "mapOrphan overflow, removed %u tx\n", nEvicted);
                }
            } else {
                LogPrint(BCLog::MEMPOOL, "not keeping orphan with rejected parents %s\n",tx.GetHash().ToString());
                // We will continue to reject this tx since it has rejected
                // parents so avoid re-requesting it from other peers.
                LOCK_PEER();
                recentRejects->insert(tx.GetHash());
                recentRejects->insert(tx.GetWitnessHash());
            }
        } else if (!fAccepted) {
            assert(IsTransactionReason(state.GetReason()));
            if (state.GetReason() != ValidationInvalidReason::TX_WITNESS_STRIPPED) {
                // Do not use rejection cache for witness-stripped transactions,
                // as they can have been malleated. Key by wtxid per BIP 339.
                {
                    LOCK_PEER();
                    InsertRecentReject(tx, state.GetReason());
                }
                if (RecursiveDynamicUsage(*ptx) < 100000) {
                    LOCK_ORPHANS();
                    AddToCompactExtraTransactions(ptx);
                }
            }

            if (pfrom->HasPermission(PF_FORCERELAY)) {
                // Always relay transactions received from whitelisted peers, even
                // if they were already in the mempool or rejected from it due
                // to policy, allowing the node to function as a gateway for
                // nodes hidden behind it.
                //
                // Never relay transactions that might result in being
                // disconnected (or banned).
                if (state.IsInvalid() && TxRelayMayResultInDisconnect(state)) {
                    LogPrintf("Not relaying invalid transaction %s from whitelisted peer=%d (%s)\n", tx.GetHash().ToString(), pfrom->GetId(), FormatStateMessage(state));
                } else {
                    LogPrintf("Force relaying tx %s from whitelisted peer=%d\n", tx.GetHash().ToString(), pfrom->GetId());
                    RelayTransaction(tx.GetHash(), *connman);
                }
            }
        }

        {
            LOCK_ORPHANS();
            for (const CTransactionRef& removedTx : lRemovedTxn)
                AddToCompactExtraTransactions(removedTx);
        }

        // If a tx has been detected by recentRejects, we will have reached
        // this point and the tx will have been ignored. Because we haven't run
        // the tx through AcceptToMemoryPool, we won't have computed a DoS
        // score for it or determined exactly why we consider it invalid.
        //
        // This means we won't penalize any peer subsequently relaying a DoSy
        // tx (even if we penalized the first peer who gave it to us) because
        // we have to account for recentRejects showing false positives. In
        // other words, we shouldn't penalize a peer if we aren't *sure* they
        // submitted a DoSy tx.
        //
        // Note that recentRejects doesn't just record DoSy or invalid
        // transactions, but any tx not accepted by the mempool, which may be
        // due to node policy (vs. consensus). So we can't blanket penalize a
        // peer simply for relaying a tx that our recentRejects has caught,
        // regardless of false positives.

        if (state.IsInvalid())
        {
            LogPrint(BCLog::MEMPOOLREJ, "%s from peer=%d was not accepted: %s\n", tx.GetHash().ToString(),
                pfrom->GetId(),
                FormatStateMessage(state));
            MaybePunishNode(pfrom->GetId(), state.GetReason(), /*via_compact_block*/ false);
            {
                LOCK_PEER();
                g_txrequest.ForgetTxHash(tx.GetHash());
                g_txrequest.ForgetTxHash(tx.GetWitnessHash());
            }
        }
        return true;
    }

    if (strCommand == NetMsgType::CMPCTBLOCK)
    {
        // Ignore cmpctblock received while importing
        if (fImporting || fReindex) {
            LogPrint(BCLog::NET, "Unexpected cmpctblock message received from peer %d\n", pfrom->GetId());
            return true;
        }

        CBlockHeaderAndShortTxIDs cmpctblock;
        vRecv >> cmpctblock;

        bool received_new_header = false;

        {
        LOCK(cs_main);

        if (!LookupBlockIndex(cmpctblock.header.hashPrevBlock)) {
            // Doesn't connect (or is genesis), instead of DoSing in AcceptBlockHeader, request deeper headers
            if (!::ChainstateActive().IsInitialBlockDownload())
                connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETHEADERS, ::ChainActive().GetLocator(pindexBestHeader), uint256()));
            return true;
        }

        if (!LookupBlockIndex(cmpctblock.header.GetHash())) {
            received_new_header = true;
        }
        }

        const CBlockIndex *pindex = nullptr;
        CValidationState state;
        if (!ProcessNewBlockHeaders({cmpctblock.header}, state, chainparams, &pindex)) {
            if (state.IsInvalid()) {
                MaybePunishNode(pfrom->GetId(), state.GetReason(), /*via_compact_block*/ true, "invalid header via cmpctblock");
                return true;
            }
        }

        // When we succeed in decoding a block's txids from a cmpctblock
        // message we typically jump to the BLOCKTXN handling code, with a
        // dummy (empty) BLOCKTXN message, to re-use the logic there in
        // completing processing of the putative block (without cs_main).
        bool fProcessBLOCKTXN = false;
        CDataStream blockTxnMsg(SER_NETWORK, PROTOCOL_VERSION);

        // If we end up treating this as a plain headers message, call that as well
        // without cs_main.
        bool fRevertToHeaderProcessing = false;

        // Keep a CBlock for "optimistic" compactblock reconstructions (see
        // below)
        std::shared_ptr<CBlock> pblock = std::make_shared<CBlock>();
        bool fBlockReconstructed = false;

        {
        // The peer state is the outer lock here, cs_main and g_cs_orphans are
        // the inner ones (see the lock hierarchy in the file header).
        LOCK_PEER();
        LOCK_CHAIN();
        LOCK_ORPHANS();
        // If AcceptBlockHeader returned true, it set pindex
        assert(pindex);
        UpdateBlockAvailability(pfrom->GetId(), pindex->GetBlockHash());

        CNodeState *nodestate = State(pfrom->GetId());

        // If this was a new header with more work than our tip, update the
        // peer's last block announcement time
        if (received_new_header && pindex->nChainWork > ::ChainActive().Tip()->nChainWork) {
            nodestate->m_last_block_announcement = GetTime();
        }

        std::map<uint256, std::pair<NodeId, std::list<QueuedBlock>::iterator> >::iterator blockInFlightIt = mapBlocksInFlight.find(pindex->GetBlockHash());
        bool fAlreadyInFlight = blockInFlightIt != mapBlocksInFlight.end();

        if (pindex->nStatus & BLOCK_HAVE_DATA) // Nothing to do here
            return true;

        if (pindex->nChainWork <= ::ChainActive().Tip()->nChainWork || // We know something better
                pindex->nTx != 0) { // We had this block at some point, but pruned it
            if (fAlreadyInFlight) {
                // We requested this block for some reason, but our mempool will probably be useless
                // so we just grab the block via normal getdata
                std::vector<CInv> vInv(1);
                vInv[0] = CInv(MSG_BLOCK | GetFetchFlags(pfrom), cmpctblock.header.GetHash());
                connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETDATA, vInv));
            }
            return true;
        }

        // If we're not close to tip yet, give up and let parallel block fetch work its magic
        if (!fAlreadyInFlight && !CanDirectFetch(chainparams.GetConsensus()))
            return true;

        if (IsWitnessEnabled(pindex->pprev, chainparams.GetConsensus()) && !nodestate->fSupportsDesiredCmpctVersion) {
            // Don't bother trying to process compact blocks from v1 peers
            // after segwit activates.
            return true;
        }

        // We want to be a bit conservative just to be extra careful about DoS
        // possibilities in compact block processing...
        if (pindex->nHeight <= ::ChainActive().Height() + 2) {
            if ((!fAlreadyInFlight && nodestate->nBlocksInFlight < MAX_BLOCKS_IN_TRANSIT_PER_PEER) ||
                 (fAlreadyInFlight && blockInFlightIt->second.first == pfrom->GetId())) {
                std::list<QueuedBlock>::iterator* queuedBlockIt = nullptr;
                if (!MarkBlockAsInFlight(pfrom->GetId(), pindex->GetBlockHash(), pindex, &queuedBlockIt)) {
                    if (!(*queuedBlockIt)->partialBlock)
                        (*queuedBlockIt)->partialBlock.reset(new PartiallyDownloadedBlock(&mempool));
                    else {
                        // The block was already in flight using compact blocks from the same peer
                        LogPrint(BCLog::NET, "Peer sent us compact block we were already syncing!\n");
                        return true;
                    }
                }

                PartiallyDownloadedBlock& partialBlock = *(*queuedBlockIt)->partialBlock;
                ReadStatus status = partialBlock.InitData(cmpctblock, vExtraTxnForCompact);
                if (status == READ_STATUS_INVALID) {
                    MarkBlockAsReceived(pindex->GetBlockHash()); // Reset in-flight state in case of whitelist
                    Misbehaving(pfrom->GetId(), 100, strprintf("Peer %d sent us invalid compact block\n", pfrom->GetId()));
                    return true;
                } else if (status == READ_STATUS_FAILED) {
                    // Duplicate txindexes, the block is now in-flight, so just request it
                    std::vector<CInv> vInv(1);
                    vInv[0] = CInv(MSG_BLOCK | GetFetchFlags(pfrom), cmpctblock.header.GetHash());
                    connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETDATA, vInv));
                    return true;
                }

                BlockTransactionsRequest req;
                for (size_t i = 0; i < cmpctblock.BlockTxCount(); i++) {
                    if (!partialBlock.IsTxAvailable(i))
                        req.indexes.push_back(i);
                }
                if (req.indexes.empty()) {
                    // Dirty hack to jump to BLOCKTXN code (TODO: move message handling into their own functions)
                    BlockTransactions txn;
                    txn.blockhash = cmpctblock.header.GetHash();
                    blockTxnMsg << txn;
                    fProcessBLOCKTXN = true;
                } else {
                    req.blockhash = pindex->GetBlockHash();
                    connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETBLOCKTXN, req));
                }
            } else {
                // This block is either already in flight from a different
                // peer, or this peer has too many blocks outstanding to
                // download from.
                // Optimistically try to reconstruct anyway since we might be
                // able to without any round trips.
                PartiallyDownloadedBlock tempBlock(&mempool);
                ReadStatus status = tempBlock.InitData(cmpctblock, vExtraTxnForCompact);
                if (status != READ_STATUS_OK) {
                    // TODO: don't ignore failures
                    return true;
                }
                std::vector<CTransactionRef> dummy;
                status = tempBlock.FillBlock(*pblock, dummy, pindex->nHeight);
                if (status == READ_STATUS_OK) {
                    fBlockReconstructed = true;
                }
            }
        } else {
            if (fAlreadyInFlight) {
                // We requested this block, but its far into the future, so our
                // mempool will probably be useless - request the block normally
                std::vector<CInv> vInv(1);
                vInv[0] = CInv(MSG_BLOCK | GetFetchFlags(pfrom), cmpctblock.header.GetHash());
                connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETDATA, vInv));
                return true;
            } else {
                // If this was an announce-cmpctblock, we want the same treatment as a header message
                fRevertToHeaderProcessing = true;
            }
        }
        } // cs_main

        if (fProcessBLOCKTXN)
            return ProcessMessage(pfrom, NetMsgType::BLOCKTXN, blockTxnMsg, nTimeReceived, chainparams, connman, interruptMsgProc);

        if (fRevertToHeaderProcessing) {
            // Headers received from HB compact block peers are permitted to be
            // relayed before full validation (see BIP 152), so we don't want to disconnect
            // the peer if the header turns out to be for an invalid block.
            // Note that if a peer tries to build on an invalid chain, that
            // will be detected and the peer will be banned.
            std::vector<CBlockHeader> cmpct_headers{cmpctblock.header};
            return ProcessHeadersMessage(pfrom, connman, cmpct_headers, chainparams, /*via_compact_block=*/true);
        }

        if (fBlockReconstructed) {
            // If we got here, we were able to optimistically reconstruct a
            // block that is in flight from some other peer.
            {
                LOCK_PEER();
                mapBlockSource.emplace(pblock->GetHash(), std::make_pair(pfrom->GetId(), false));
            }
            bool fNewBlock = false;
            // Setting fForceProcessing to true means that we bypass some of
            // our anti-DoS protections in AcceptBlock, which filters
            // unrequested blocks that might be trying to waste our resources
            // (eg disk space). Because we only try to reconstruct blocks when
            // we're close to caught up (via the CanDirectFetch() requirement
            // above, combined with the behavior of not requesting blocks until
            // we have a chain with at least nMinimumChainWork), and we ignore
            // compact blocks with less work than our tip, it is safe to treat
            // reconstructed compact blocks as having been requested.
            ProcessNewBlock(chainparams, pblock, /*fForceProcessing=*/true, &fNewBlock);
            UnanchorConnectedHeaders(pblock->GetHash());
            if (fNewBlock) {
                pfrom->nLastBlockTime = GetTime();
            } else {
                LOCK_PEER();
                mapBlockSource.erase(pblock->GetHash());
            }
            {
                LOCK_PEER();
                LOCK_CHAIN(); // hold cs_main for CBlockIndex::IsValid()
                if (pindex->IsValid(BLOCK_VALID_TRANSACTIONS)) {
                    // Clear download state for this block, which is in
                    // process from some other peer.  We do this after calling
                    // ProcessNewBlock so that a malleated cmpctblock announcement
                    // can't be used to interfere with block relay.
                    MarkBlockAsReceived(pblock->GetHash());
                }
            }
        }
        return true;
    }

    if (strCommand == NetMsgType::BLOCKTXN)
    {
        // Ignore blocktxn received while importing
        if (fImporting || fReindex) {
            LogPrint(BCLog::NET, "Unexpected blocktxn message received from peer %d\n", pfrom->GetId());
            return true;
        }

        BlockTransactions resp;
        vRecv >> resp;

        std::shared_ptr<CBlock> pblock = std::make_shared<CBlock>();
        bool fBlockRead = false;
        {
            LOCK_PEER();
            LOCK_CHAIN();

            std::map<uint256, std::pair<NodeId, std::list<QueuedBlock>::iterator> >::iterator it = mapBlocksInFlight.find(resp.blockhash);
            if (it == mapBlocksInFlight.end() || !it->second.second->partialBlock ||
                    it->second.first != pfrom->GetId()) {
                LogPrint(BCLog::NET, "Peer %d sent us block transactions for block we weren't expecting\n", pfrom->GetId());
                return true;
            }

            PartiallyDownloadedBlock& partialBlock = *it->second.second->partialBlock;
            if (partialBlock.header.IsNull()) {
                // Possible if a previous compact block reconstruction attempt failed
                MarkBlockAsReceived(resp.blockhash);
                Misbehaving(pfrom->GetId(), 100, strprintf("Peer %d sent us block transactions for a compact block whose previous reconstruction attempt failed\n", pfrom->GetId()));
                return true;
            }
            const auto prevIndex = LookupBlockIndex(partialBlock.header.hashPrevBlock);
            if (!prevIndex) {
                // Should never get here. Valid header including hashPrevBlock should be checked in CMPCTBLOCK.
                return true;
            }
            ReadStatus status = partialBlock.FillBlock(*pblock, resp.txn, prevIndex->nHeight + 1);
            if (status == READ_STATUS_INVALID) {
                MarkBlockAsReceived(resp.blockhash); // Reset in-flight state in case of whitelist
                Misbehaving(pfrom->GetId(), 100, strprintf("Peer %d sent us invalid compact block/non-matching block transactions\n", pfrom->GetId()));
                return true;
            } else if (status == READ_STATUS_FAILED) {
                // Might have collided, fall back to getdata now :(
                std::vector<CInv> invs;
                invs.push_back(CInv(MSG_BLOCK | GetFetchFlags(pfrom), resp.blockhash));
                connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::GETDATA, invs));
            } else {
                // Block is either okay, or possibly we received
                // READ_STATUS_CHECKBLOCK_FAILED.
                // Note that CheckBlock can only fail for one of a few reasons:
                // 1. bad-proof-of-work (impossible here, because we've already
                //    accepted the header)
                // 2. merkleroot doesn't match the transactions given (already
                //    caught in FillBlock with READ_STATUS_FAILED, so
                //    impossible here)
                // 3. the block is otherwise invalid (eg invalid coinbase,
                //    block is too big, too many legacy sigops, etc).
                // So if CheckBlock failed, #3 is the only possibility.
                // Under BIP 152, we don't DoS-ban unless proof of work is
                // invalid (we don't require all the stateless checks to have
                // been run).  This is handled below, so just treat this as
                // though the block was successfully read, and rely on the
                // handling in ProcessNewBlock to ensure the block index is
                // updated, etc.
                MarkBlockAsReceived(resp.blockhash); // it is now an empty pointer
                fBlockRead = true;
                // mapBlockSource is used for potentially punishing peers and
                // updating which peers send us compact blocks, so the race
                // between here and cs_main in ProcessNewBlock is fine.
                // BIP 152 permits peers to relay compact blocks after validating
                // the header only; we should not punish peers if the block turns
                // out to be invalid.
                mapBlockSource.emplace(resp.blockhash, std::make_pair(pfrom->GetId(), false));
            }
        } // Don't hold cs_main when we call into ProcessNewBlock
        if (fBlockRead) {
            bool fNewBlock = false;
            // Since we requested this block (it was in mapBlocksInFlight), force it to be processed,
            // even if it would not be a candidate for new tip (missing previous block, chain not long enough, etc)
            // This bypasses some anti-DoS logic in AcceptBlock (eg to prevent
            // disk-space attacks), but this should be safe due to the
            // protections in the compact block handler -- see related comment
            // in compact block optimistic reconstruction handling.
            ProcessNewBlock(chainparams, pblock, /*fForceProcessing=*/true, &fNewBlock);
            UnanchorConnectedHeaders(pblock->GetHash());
            if (fNewBlock) {
                pfrom->nLastBlockTime = GetTime();
            } else {
                LOCK_PEER();
                mapBlockSource.erase(pblock->GetHash());
            }
        }
        return true;
    }

    if (strCommand == NetMsgType::HEADERS)
    {
        // Ignore headers received while importing
        if (fImporting || fReindex) {
            LogPrint(BCLog::NET, "Unexpected headers message received from peer %d\n", pfrom->GetId());
            return true;
        }

        std::vector<CBlockHeader> headers;

        // Bypass the normal CBlock deserialization, as we don't want to risk deserializing 2000 full blocks.
        unsigned int nCount = ReadCompactSize(vRecv);
        if (nCount > MAX_HEADERS_RESULTS) {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 20, strprintf("headers message size = %u", nCount));
            return false;
        }
        headers.resize(nCount);
        for (unsigned int n = 0; n < nCount; n++) {
            vRecv >> headers[n];
            ReadCompactSize(vRecv); // ignore tx count; assume it is 0.
        }

        return ProcessHeadersMessage(pfrom, connman, headers, chainparams, /*via_compact_block=*/false);
    }

    if (strCommand == NetMsgType::BLOCK)
    {
        // Ignore block received while importing
        if (fImporting || fReindex) {
            LogPrint(BCLog::NET, "Unexpected block message received from peer %d\n", pfrom->GetId());
            return true;
        }

        std::shared_ptr<CBlock> pblock = std::make_shared<CBlock>();
        vRecv >> *pblock;

        LogPrint(BCLog::NET, "received block %s peer=%d\n", pblock->GetHash().ToString(), pfrom->GetId());

        bool forceProcessing = false;
        const uint256 hash(pblock->GetHash());
        {
            LOCK_PEER();
            LOCK_CHAIN();
            // Also always process if we requested the block explicitly, as we may
            // need it even though it is not a candidate for a new best tip.
            forceProcessing |= MarkBlockAsReceived(hash);
            // mapBlockSource is only used for punishing peers and setting
            // which peers send us compact blocks, so the race between here and
            // cs_main in ProcessNewBlock is fine.
            mapBlockSource.emplace(hash, std::make_pair(pfrom->GetId(), true));
        }
        bool fNewBlock = false;
        ProcessNewBlock(chainparams, pblock, forceProcessing, &fNewBlock);
        UnanchorConnectedHeaders(pblock->GetHash());
        if (fNewBlock) {
            pfrom->nLastBlockTime = GetTime();
        } else {
            LOCK_PEER();
            mapBlockSource.erase(pblock->GetHash());
        }
        return true;
    }

    if (strCommand == NetMsgType::GETADDR) {
        // This asymmetric behavior for inbound and outbound connections was introduced
        // to prevent a fingerprinting attack: an attacker can send specific fake addresses
        // to users' AddrMan and later request them by sending getaddr messages.
        // Making nodes which are behind NAT and can only make outgoing connections ignore
        // the getaddr message mitigates the attack.
        if (!pfrom->fInbound) {
            LogPrint(BCLog::NET, "Ignoring \"getaddr\" from outbound connection. peer=%d\n", pfrom->GetId());
            return true;
        }

        // Only send one GetAddr response per connection to reduce resource waste
        //  and discourage addr stamping of INV announcements.
        if (pfrom->fSentAddr) {
            LogPrint(BCLog::NET, "Ignoring repeated \"getaddr\". peer=%d\n", pfrom->GetId());
            return true;
        }
        pfrom->fSentAddr = true;

        pfrom->vAddrToSend.clear();
        // The response is served from the "getaddr" response cache, so that a
        // peer cannot scrape the address manager by reconnecting repeatedly.
        //
        // The format of the response is not decided here, but when the
        // addresses are sent: a peer that announced the support for the
        // BIP155 address relay receives them in the "addrv2" format, all other
        // peers receive them in the legacy "addr" format. Both sides announce
        // their support after their verack, so a "getaddr" that arrives before
        // the "sendaddrv2" message of the peer is answered with the legacy
        // format. This race is expected and does not need a retry.
        std::vector<CAddress> vAddr = connman->GetAddresses(*pfrom);
        FastRandomContext insecure_rand;
        for (const CAddress &addr : vAddr) {
            if (!g_banman->IsBanned(addr)) {
                pfrom->PushAddress(addr, insecure_rand);
            }
        }
        return true;
    }

    if (strCommand == NetMsgType::MEMPOOL) {
        if (pfrom->IsBlockOnlyConn()) {
            LogPrint(BCLog::NET, "Ignoring \"mempool\" from block-relay-only peer=%d\n", pfrom->GetId());
            return true;
        }
        if (!(pfrom->GetLocalServices() & NODE_BLOOM) && !pfrom->HasPermission(PF_MEMPOOL))
        {
            if (!pfrom->HasPermission(PF_NOBAN))
            {
                LogPrint(BCLog::NET, "mempool request with bloom filters disabled, disconnect peer=%d\n", pfrom->GetId());
                pfrom->fDisconnect = true;
            }
            return true;
        }

        if (connman->OutboundTargetReached(false) && !pfrom->HasPermission(PF_MEMPOOL))
        {
            if (!pfrom->HasPermission(PF_NOBAN))
            {
                LogPrint(BCLog::NET, "mempool request with bandwidth limit reached, disconnect peer=%d\n", pfrom->GetId());
                pfrom->fDisconnect = true;
            }
            return true;
        }

        LOCK(pfrom->cs_inventory);
        pfrom->fSendMempool = true;
        return true;
    }

    if (strCommand == NetMsgType::PING) {
        if (pfrom->nVersion > BIP0031_VERSION)
        {
            uint64_t nonce = 0;
            vRecv >> nonce;
            // Echo the message back with the nonce. This allows for two useful features:
            //
            // 1) A remote node can quickly check if the connection is operational
            // 2) Remote nodes can measure the latency of the network thread. If this node
            //    is overloaded it won't respond to pings quickly and the remote node can
            //    avoid sending us more work, like chain download requests.
            //
            // The nonce stops the remote getting confused between different pings: without
            // it, if the remote node sends a ping once per second and this node takes 5
            // seconds to respond to each, the 5th ping the remote sends would appear to
            // return very quickly.
            connman->PushMessage(pfrom, msgMaker.Make(NetMsgType::PONG, nonce));
        }
        return true;
    }

    if (strCommand == NetMsgType::PONG) {
        int64_t pingUsecEnd = nTimeReceived;
        uint64_t nonce = 0;
        size_t nAvail = vRecv.in_avail();
        bool bPingFinished = false;
        std::string sProblem;

        if (nAvail >= sizeof(nonce)) {
            vRecv >> nonce;

            // Only process pong message if there is an outstanding ping (old ping without nonce should never pong)
            if (pfrom->nPingNonceSent != 0) {
                if (nonce == pfrom->nPingNonceSent) {
                    // Matching pong received, this ping is no longer outstanding
                    bPingFinished = true;
                    int64_t pingUsecTime = pingUsecEnd - pfrom->nPingUsecStart;
                    if (pingUsecTime > 0) {
                        // Successful ping time measurement, replace previous
                        pfrom->nPingUsecTime = pingUsecTime;
                        pfrom->nMinPingUsecTime = std::min(pfrom->nMinPingUsecTime.load(), pingUsecTime);
                    } else {
                        // This should never happen
                        sProblem = "Timing mishap";
                    }
                } else {
                    // Nonce mismatches are normal when pings are overlapping
                    sProblem = "Nonce mismatch";
                    if (nonce == 0) {
                        // This is most likely a bug in another implementation somewhere; cancel this ping
                        bPingFinished = true;
                        sProblem = "Nonce zero";
                    }
                }
            } else {
                sProblem = "Unsolicited pong without ping";
            }
        } else {
            // This is most likely a bug in another implementation somewhere; cancel this ping
            bPingFinished = true;
            sProblem = "Short payload";
        }

        if (!(sProblem.empty())) {
            LogPrint(BCLog::NET, "pong peer=%d: %s, %x expected, %x received, %u bytes\n",
                pfrom->GetId(),
                sProblem,
                pfrom->nPingNonceSent,
                nonce,
                nAvail);
        }
        if (bPingFinished) {
            pfrom->nPingNonceSent = 0;
        }
        return true;
    }

    if (strCommand == NetMsgType::FILTERLOAD) {
        if (pfrom->IsBlockOnlyConn()) {
            LogPrint(BCLog::NET, "Ignoring \"filterload\" from block-relay-only peer=%d\n", pfrom->GetId());
            return true;
        }
        CBloomFilter filter;
        vRecv >> filter;

        if (!filter.IsWithinSizeConstraints())
        {
            // There is no excuse for sending a too-large filter
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 100);
        }
        else
        {
            LOCK(pfrom->cs_filter);
            pfrom->pfilter.reset(new CBloomFilter(filter));
            pfrom->pfilter->UpdateEmptyFull();
            if (!pfrom->IsBlockOnlyConn()) {
                pfrom->fRelayTxes = true;
            }
        }
        return true;
    }

    if (strCommand == NetMsgType::FILTERADD) {
        if (pfrom->IsBlockOnlyConn()) {
            LogPrint(BCLog::NET, "Ignoring \"filteradd\" from block-relay-only peer=%d\n", pfrom->GetId());
            return true;
        }
        std::vector<unsigned char> vData;
        vRecv >> vData;

        // Nodes must NEVER send a data item > 520 bytes (the max size for a script data object,
        // and thus, the maximum size any matched object can have) in a filteradd message
        bool bad = false;
        if (vData.size() > MAX_SCRIPT_ELEMENT_SIZE) {
            bad = true;
        } else {
            LOCK(pfrom->cs_filter);
            if (pfrom->pfilter) {
                pfrom->pfilter->insert(vData);
            } else {
                bad = true;
            }
        }
        if (bad) {
            LOCK_PEER();
            Misbehaving(pfrom->GetId(), 100);
        }
        return true;
    }

    if (strCommand == NetMsgType::FILTERCLEAR) {
        if (pfrom->IsBlockOnlyConn()) {
            LogPrint(BCLog::NET, "Ignoring \"filterclear\" from block-relay-only peer=%d\n", pfrom->GetId());
            return true;
        }
        LOCK(pfrom->cs_filter);
        if (pfrom->GetLocalServices() & NODE_BLOOM) {
            pfrom->pfilter.reset(new CBloomFilter());
        }
        if (!pfrom->IsBlockOnlyConn()) {
            pfrom->fRelayTxes = true;
        }
        return true;
    }

    if (strCommand == NetMsgType::FEEFILTER) {
        if (pfrom->IsBlockOnlyConn()) {
            LogPrint(BCLog::NET, "Ignoring \"feefilter\" from block-relay-only peer=%d\n", pfrom->GetId());
            return true;
        }
        CAmount newFeeFilter = 0;
        vRecv >> newFeeFilter;
        if (MoneyRange(newFeeFilter)) {
            {
                LOCK(pfrom->cs_feeFilter);
                pfrom->minFeeFilter = newFeeFilter;
            }
            LogPrint(BCLog::NET, "received: feefilter of %s from peer=%d\n", CFeeRate(newFeeFilter).ToString(), pfrom->GetId());
        }
        return true;
    }

    if (strCommand == NetMsgType::NOTFOUND) {
        // Remove the NOTFOUND transactions from the peer
        LOCK_PEER();
        std::vector<CInv> vInv;
        vRecv >> vInv;
        if (vInv.size() <= MAX_PEER_TX_IN_FLIGHT + MAX_BLOCKS_IN_TRANSIT_PER_PEER) {
            for (CInv &inv : vInv) {
                if (inv.IsGenTxMsg()) {
                    // If we receive a NOTFOUND message for a tx we requested, mark the
                    // announcement for it as completed in TxRequestTracker.
                    g_txrequest.ReceivedResponse(pfrom->GetId(), inv.hash);
                }
            }
        }
        return true;
    }

    // Ignore unknown commands for extensibility
    LogPrint(BCLog::NET, "Unknown command \"%s\" from peer=%d\n", SanitizeString(strCommand), pfrom->GetId());
    return true;
}

bool PeerLogicValidation::CheckIfBanned(CNode* pnode)
{
    AssertLockHeld(g_cs_peer_state);
    CNodeState *nodestate = State(pnode->GetId());
    if (nodestate == nullptr) {
        return false;
    }
    CNodeState &state = *nodestate;

    if (state.fShouldBan) {
        state.fShouldBan = false;
        if (pnode->HasPermission(PF_NOBAN))
            LogPrintf("Warning: not punishing whitelisted peer %s!\n", pnode->addr.ToString());
        else if (pnode->m_manual_connection)
            LogPrintf("Warning: not punishing manually-connected peer %s!\n", pnode->addr.ToString());
        else if (pnode->addr.IsLocal()) {
            // Disconnect but don't ban _this_ local node
            LogPrintf("Warning: disconnecting but not banning local peer %s!\n", pnode->addr.ToString());
            pnode->fDisconnect = true;
        } else {
            // Disconnect and ban all nodes sharing the address
            if (m_banman) {
                m_banman->Ban(pnode->addr, BanReasonNodeMisbehaving);
            }
            connman->DisconnectNode(pnode->addr);
        }
        return true;
    }
    return false;
}

bool PeerLogicValidation::ProcessMessages(CNode* pfrom, std::atomic<bool>& interruptMsgProc)
{
    const CChainParams& chainparams = Params();
    //
    // Message format
    //  (4) message start
    //  (12) command
    //  (4) size
    //  (4) checksum
    //  (x) data
    //
    bool fMoreWork = false;

    // Apply the peer-side effects that the validation thread has handed over
    // (see the deferred-action queue in the file header). This is done here,
    // because this is the only place that runs on the message-handler thread
    // without any chain lock being held.
    ProcessDeferredActions(connman);

    if (!pfrom->vRecvGetData.empty())
        ProcessGetData(pfrom, chainparams, connman, interruptMsgProc);

    if (!pfrom->orphan_work_set.empty()) {
        std::list<CTransactionRef> removed_txn;
        LOCK_CHAIN();
        LOCK_ORPHANS();
        ProcessOrphanTx(connman, pfrom->orphan_work_set, removed_txn, chainparams);
        for (const CTransactionRef& removedTx : removed_txn) {
            AddToCompactExtraTransactions(removedTx);
        }
    }

    if (pfrom->fDisconnect)
        return false;

    // this maintains the order of responses
    // and prevents vRecvGetData to grow unbounded
    if (!pfrom->vRecvGetData.empty()) return true;
    if (!pfrom->orphan_work_set.empty()) return true;

    // Don't bother if send buffer is too full to respond anyway
    if (pfrom->fPauseSend)
        return false;

    std::list<CNetMessage> msgs;
    {
        LOCK(pfrom->cs_vProcessMsg);
        if (pfrom->vProcessMsg.empty())
            return false;
        // Just take one message
        msgs.splice(msgs.begin(), pfrom->vProcessMsg, pfrom->vProcessMsg.begin());
        pfrom->nProcessQueueSize -= msgs.front().m_raw_message_size;
        pfrom->fPauseRecv = pfrom->nProcessQueueSize > connman->GetReceiveFloodSize();
        fMoreWork = !pfrom->vProcessMsg.empty();
    }
    CNetMessage& msg(msgs.front());

    msg.SetVersion(pfrom->GetRecvVersion());
    std::string strCommand = msg.m_type;
    unsigned int nMessageSize = msg.m_message_size;
    CDataStream& vRecv = msg.m_recv;

    // Process message
    bool fRet = false;
    try
    {
        fRet = ProcessMessage(pfrom, strCommand, vRecv, msg.m_time, chainparams, connman, interruptMsgProc);
        if (interruptMsgProc)
            return false;
        if (!pfrom->vRecvGetData.empty())
            fMoreWork = true;
    }
    catch (const std::ios_base::failure& e)
    {
        if (strstr(e.what(), "end of data")) {
            // Allow exceptions from under-length message on vRecv
            LogPrint(BCLog::NET, "%s(%s, %u bytes): Exception '%s' caught, normally caused by a message being shorter than its stated length\n", __func__, SanitizeString(strCommand), nMessageSize, e.what());
        } else if (strstr(e.what(), "size too large")) {
            // Allow exceptions from over-long size
            LogPrint(BCLog::NET, "%s(%s, %u bytes): Exception '%s' caught\n", __func__, SanitizeString(strCommand), nMessageSize, e.what());
        } else if (strstr(e.what(), "non-canonical ReadCompactSize()")) {
            // Allow exceptions from non-canonical encoding
            LogPrint(BCLog::NET, "%s(%s, %u bytes): Exception '%s' caught\n", __func__, SanitizeString(strCommand), nMessageSize, e.what());
        } else if (strstr(e.what(), "Superfluous witness record")) {
            // Allow exceptions from illegal witness encoding
            LogPrint(BCLog::NET, "%s(%s, %u bytes): Exception '%s' caught\n", __func__, SanitizeString(strCommand), nMessageSize, e.what());
        } else if (strstr(e.what(), "Unknown transaction optional data")) {
            // Allow exceptions from unknown witness encoding
            LogPrint(BCLog::NET, "%s(%s, %u bytes): Exception '%s' caught\n", __func__, SanitizeString(strCommand), nMessageSize, e.what());
        } else {
            PrintExceptionContinue(&e, "ProcessMessages()");
        }
    }
    catch (const std::exception& e) {
        PrintExceptionContinue(&e, "ProcessMessages()");
    } catch (...) {
        PrintExceptionContinue(nullptr, "ProcessMessages()");
    }

    if (!fRet) {
        LogPrint(BCLog::NET, "%s(%s, %u bytes) FAILED peer=%d\n", __func__, SanitizeString(strCommand), nMessageSize, pfrom->GetId());
    }

    // Apply the peer-side effects that the validation thread handed over
    // while the message was processed (e.g. the DoS score of an invalid
    // block). This keeps the effect within the same message round.
    ProcessDeferredActions(connman);

    LOCK_PEER();
    CheckIfBanned(pfrom);

    return fMoreWork;
}

void PeerLogicValidation::ConsiderEviction(CNode *pto, int64_t time_in_seconds)
{
    AssertLockHeld(g_cs_peer_state);
    AssertLockHeld(cs_main);

    CNodeState *nodestate = State(pto->GetId());
    if (nodestate == nullptr) {
        return;
    }
    CNodeState &state = *nodestate;
    const CNetMsgMaker msgMaker(pto->GetSendVersion());

    if (!state.m_chain_sync.m_protect && IsOutboundDisconnectionCandidate(pto) && state.fSyncStarted) {
        // This is an outbound peer subject to disconnection if they don't
        // announce a block with as much work as the current tip within
        // CHAIN_SYNC_TIMEOUT + HEADERS_RESPONSE_TIME seconds (note: if
        // their chain has more work than ours, we should sync to it,
        // unless it's invalid, in which case we should find that out and
        // disconnect from them elsewhere).
        if (state.pindexBestKnownBlock != nullptr && state.pindexBestKnownBlock->nChainWork >= ::ChainActive().Tip()->nChainWork) {
            if (state.m_chain_sync.m_timeout != 0) {
                state.m_chain_sync.m_timeout = 0;
                state.m_chain_sync.m_work_header = nullptr;
                state.m_chain_sync.m_sent_getheaders = false;
            }
        } else if (state.m_chain_sync.m_timeout == 0 || (state.m_chain_sync.m_work_header != nullptr && state.pindexBestKnownBlock != nullptr && state.pindexBestKnownBlock->nChainWork >= state.m_chain_sync.m_work_header->nChainWork)) {
            // Our best block known by this peer is behind our tip, and we're either noticing
            // that for the first time, OR this peer was able to catch up to some earlier point
            // where we checked against our tip.
            // Either way, set a new timeout based on current tip.
            state.m_chain_sync.m_timeout = time_in_seconds + CHAIN_SYNC_TIMEOUT;
            state.m_chain_sync.m_work_header = ::ChainActive().Tip();
            state.m_chain_sync.m_sent_getheaders = false;
        } else if (state.m_chain_sync.m_timeout > 0 && time_in_seconds > state.m_chain_sync.m_timeout) {
            // No evidence yet that our peer has synced to a chain with work equal to that
            // of our tip, when we first detected it was behind. Send a single getheaders
            // message to give the peer a chance to update us.
            if (state.m_chain_sync.m_sent_getheaders) {
                // They've run out of time to catch up!
                LogPrintf("Disconnecting outbound peer %d for old chain, best known block = %s\n", pto->GetId(), state.pindexBestKnownBlock != nullptr ? state.pindexBestKnownBlock->GetBlockHash().ToString() : "<none>");
                pto->fDisconnect = true;
            } else {
                assert(state.m_chain_sync.m_work_header);
                LogPrint(BCLog::NET, "sending getheaders to outbound peer=%d to verify chain work (current best known block:%s, benchmark blockhash: %s)\n", pto->GetId(), state.pindexBestKnownBlock != nullptr ? state.pindexBestKnownBlock->GetBlockHash().ToString() : "<none>", state.m_chain_sync.m_work_header->GetBlockHash().ToString());
                connman->PushMessage(pto, msgMaker.Make(NetMsgType::GETHEADERS, ::ChainActive().GetLocator(state.m_chain_sync.m_work_header->pprev), uint256()));
                state.m_chain_sync.m_sent_getheaders = true;
                constexpr int64_t HEADERS_RESPONSE_TIME = 120; // 2 minutes
                // Bump the timeout to allow a response, which could clear the timeout
                // (if the response shows the peer has synced), reset the timeout (if
                // the peer syncs to the required work but not to our tip), or result
                // in disconnect (if we advance to the timeout and pindexBestKnownBlock
                // has not sufficiently progressed)
                state.m_chain_sync.m_timeout = time_in_seconds + HEADERS_RESPONSE_TIME;
            }
        }
    }
}

void PeerLogicValidation::EvictExtraOutboundPeers(int64_t time_in_seconds)
{
    // Check whether we have too many outbound peers
    int extra_peers = connman->GetExtraOutboundCount();
    if (extra_peers > 0) {
        // If we have more outbound peers than we target, disconnect one.
        // Pick the outbound peer that least recently announced
        // us a new block, with ties broken by choosing the more recent
        // connection (higher node id)
        NodeId worst_peer = -1;
        int64_t oldest_block_announcement = std::numeric_limits<int64_t>::max();

        connman->ForEachNode([&](CNode* pnode) {
            AssertLockHeld(g_cs_peer_state);

            // Ignore non-outbound peers, or nodes marked for disconnect already
            if (!IsOutboundDisconnectionCandidate(pnode) || pnode->fDisconnect) return;
            CNodeState *state = State(pnode->GetId());
            if (state == nullptr) return; // shouldn't be possible, but just in case
            // Don't evict our protected peers
            if (state->m_chain_sync.m_protect) return;
            if (state->m_last_block_announcement < oldest_block_announcement || (state->m_last_block_announcement == oldest_block_announcement && pnode->GetId() > worst_peer)) {
                worst_peer = pnode->GetId();
                oldest_block_announcement = state->m_last_block_announcement;
            }
        });
        if (worst_peer != -1) {
            bool disconnected = connman->ForNode(worst_peer, [&](CNode *pnode) {
                AssertLockHeld(g_cs_peer_state);

                // Only disconnect a peer that has been connected to us for
                // some reasonable fraction of our check-frequency, to give
                // it time for new information to have arrived.
                // Also don't disconnect any peer we're trying to download a
                // block from.
                CNodeState *nodestate = State(pnode->GetId());
                if (nodestate == nullptr) {
                    return false;
                }
                CNodeState &state = *nodestate;
                if (time_in_seconds - pnode->nTimeConnected > MINIMUM_CONNECT_TIME && state.nBlocksInFlight == 0) {
                    LogPrint(BCLog::NET, "disconnecting extra outbound peer=%d (last block announcement received at time %d)\n", pnode->GetId(), oldest_block_announcement);
                    pnode->fDisconnect = true;
                    return true;
                } else {
                    LogPrint(BCLog::NET, "keeping outbound peer=%d chosen for eviction (connect time: %d, blocks_in_flight: %d)\n", pnode->GetId(), pnode->nTimeConnected, state.nBlocksInFlight);
                    return false;
                }
            });
            if (disconnected) {
                // If we disconnected an extra peer, that means we successfully
                // connected to at least one peer after the last time we
                // detected a stale tip. Don't try any more extra peers until
                // we next detect a stale tip, to limit the load we put on the
                // network from these extra connections.
                connman->SetTryNewOutboundPeer(false);
            }
        }
    }
}

void PeerLogicValidation::CheckForStaleTipAndEvictPeers(const Consensus::Params &consensusParams)
{
    LOCK_PEER();

    if (connman == nullptr) return;

    int64_t time_in_seconds = GetTime();

    EvictExtraOutboundPeers(time_in_seconds);

    if (time_in_seconds > m_stale_tip_check_time) {
        // Check whether our tip is stale, and if so, allow using an extra
        // outbound peer
        if (!fImporting && !fReindex && connman->GetNetworkActive() && connman->GetUseAddrmanOutgoing() && TipMayBeStale(consensusParams)) {
            LogPrintf("Potential stale tip detected, will try using extra outbound peer (last tip update: %d seconds ago)\n", time_in_seconds - g_last_tip_update);
            connman->SetTryNewOutboundPeer(true);
        } else if (connman->GetTryNewOutboundPeer()) {
            connman->SetTryNewOutboundPeer(false);
        }
        m_stale_tip_check_time = time_in_seconds + STALE_CHECK_INTERVAL;
    }
}

void PeerLogicValidation::CheckForMasternodeVersionGateStall(const Consensus::Params& consensusParams)
{
    // The gate is not scheduled on networks where it is disabled (INT_MAX). Never report a
    // stall in that case, even though the integer comparison below would also be false.
    if (consensusParams.nMNVersionGateHeight == std::numeric_limits<int>::max()) return;

    // While importing or reindexing the chain is expected to make progress, a stall is not
    // a reason to warn the operator.
    if (fImporting || fReindex) return;

    const int64_t now = GetTime();

    // g_last_tip_update is refreshed whenever a block is connected (see BlockConnected()),
    // so it is a reliable "the chain did not progress" signal. It is deliberately not
    // refreshed by the periodic peer checks, otherwise a stalled chain would look alive.
    int64_t last_tip_update = g_last_tip_update.load(std::memory_order_relaxed);
    if (last_tip_update == 0) {
        // No block has been connected yet, so there is no progress signal to evaluate.
        g_last_tip_update.store(now, std::memory_order_relaxed);
        return;
    }

    // Only report a stall: the chain must not have progressed for longer than the maximum
    // tip age. A node that is syncing makes progress continuously and never triggers this.
    if (last_tip_update >= now - nMaxTipAge) return;

    int tip_height{0};
    int next_height{0};
    {
        LOCK(cs_main);
        const CBlockIndex* tip = ::ChainActive().Tip();
        if (tip == nullptr) return;
        tip_height = tip->nHeight;
        next_height = tip->nHeight + 1;
    }

    // Only relevant if the next block is subject to the masternode version gate.
    if (next_height < consensusParams.nMNVersionGateHeight) return;

    // Rate limit the warning, an operator does not need it more than every few minutes.
    if (now < m_mn_version_gate_stall_log_time) return;
    m_mn_version_gate_stall_log_time = now + MN_VERSION_GATE_STALL_LOG_INTERVAL;

    LogPrintf("Masternode version gate stall detected: no chain progress for %d seconds "
              "(tip height %d, next block height %d, masternode version gate height %d, "
              "required version bit 0x%08x). Producing block %d requires a quorum of "
              "masternodes running gate-capable software, this node cannot advance the chain "
              "on its own. Version-gate rejected headers so far: %d\n",
              (int)(now - last_tip_update),
              tip_height,
              next_height,
              consensusParams.nMNVersionGateHeight,
              (unsigned int)Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW,
              next_height,
              (int64_t)g_version_gate_rejected_headers.load(std::memory_order_relaxed));
}

namespace {
class CompareInvMempoolOrder
{
    CTxMemPool *mp;
public:
    explicit CompareInvMempoolOrder(CTxMemPool *_mempool)
    {
        mp = _mempool;
    }

    bool operator()(std::set<uint256>::iterator a, std::set<uint256>::iterator b)
    {
        /* As std::make_heap produces a max-heap, we want the entries with the
         * fewest ancestors/highest fee to sort later. */
        return mp->CompareDepthAndScore(*b, *a);
    }
};
}

bool PeerLogicValidation::SendMessages(CNode* pto)
{
    const Consensus::Params& consensusParams = Params().GetConsensus();
    {
        // Don't send anything until the version handshake is complete
        if (!pto->fSuccessfullyConnected || pto->fDisconnect)
            return true;

        // If we get here, the outgoing message serialization version is set and can't change.
        const CNetMsgMaker msgMaker(pto->GetSendVersion());

        //
        // Message: ping
        //
        bool pingSend = false;
        if (pto->fPingQueued) {
            // RPC ping request by user
            pingSend = true;
        }
        if (pto->nPingNonceSent == 0 && pto->nPingUsecStart + PING_INTERVAL * 1000000 < GetTimeMicros()) {
            // Ping automatically sent as a latency probe & keepalive.
            pingSend = true;
        }
        if (pingSend) {
            uint64_t nonce = 0;
            while (nonce == 0) {
                GetRandBytes((unsigned char*)&nonce, sizeof(nonce));
            }
            pto->fPingQueued = false;
            pto->nPingUsecStart = GetTimeMicros();
            if (pto->nVersion > BIP0031_VERSION) {
                pto->nPingNonceSent = nonce;
                connman->PushMessage(pto, msgMaker.Make(NetMsgType::PING, nonce));
            } else {
                // Peer is too old to support ping command with nonce, pong will never arrive.
                pto->nPingNonceSent = 0;
                connman->PushMessage(pto, msgMaker.Make(NetMsgType::PING));
            }
        }

        // cs_main is only taken in short, dedicated scopes below. Everything that
        // does not depend on chain or peer state (ping, addr, feefilter) is done
        // without holding it. This way the P2P thread neither blocks nor silently
        // skips a whole round of messages while the validation thread is busy
        // connecting a block or flushing the chain state to disk.

        int64_t nNow = GetTimeMicros();

        {
            // The ban state is part of the peer state, which is protected by
            // g_cs_peer_state.
            LOCK_PEER();
            if (CheckIfBanned(pto)) return true;
        }

        // Address refresh broadcast
        if (!pto->IsBlockOnlyConn() && !::ChainstateActive().IsInitialBlockDownload() && pto->nNextLocalAddrSend < nNow) {
            AdvertiseLocal(pto);
            pto->nNextLocalAddrSend = PoissonNextSend(nNow, AVG_LOCAL_ADDRESS_BROADCAST_INTERVAL);
        }

        //
        // Message: addr
        //
        if (!pto->IsBlockOnlyConn() && pto->nNextAddrSend < nNow) {
            pto->nNextAddrSend = PoissonNextSend(nNow, AVG_ADDRESS_BROADCAST_INTERVAL);
            // Peers that announced the support for the BIP155 address relay
            // with a "sendaddrv2" message receive the addresses in the
            // "addrv2" format, all other peers receive them in the legacy
            // "addr" format. The capability only selects the format of the
            // addresses we send; both formats are always accepted.
            const bool useAddrV2 = pto->m_wants_addrv2;
            auto sendAddrMessage = [&](const std::vector<CAddress>& vAddr) {
                if (useAddrV2) {
                    connman->PushMessage(pto, msgMaker.Make(NetMsgType::ADDRV2, CAddrV2Message(vAddr)));
                } else {
                    connman->PushMessage(pto, msgMaker.Make(NetMsgType::ADDR, vAddr));
                }
            };
            std::vector<CAddress> vAddr;
            vAddr.reserve(pto->vAddrToSend.size());
            for (const CAddress& addr : pto->vAddrToSend)
            {
                // Addresses without a legacy (pre-BIP155) representation can
                // only be sent in the "addrv2" message. They are skipped for
                // a peer that did not announce the support for the BIP155
                // address relay and must not be marked as known for it
                // either.
                if (!pto->IsAddrCompatible(addr)) {
                    continue;
                }
                if (!pto->addrKnown.contains(addr.GetKey()))
                {
                    pto->addrKnown.insert(addr.GetKey());
                    // Addresses without a BIP155 representation (the legacy Tor
                    // v2 OnionCat form) cannot be encoded in the "addrv2"
                    // message and are therefore not announced to a peer that
                    // only understands that format.
                    if (useAddrV2 && !addr.IsAddrV2Compatible()) {
                        continue;
                    }
                    vAddr.push_back(addr);
                    // receiver rejects addr messages larger than 1000
                    if (vAddr.size() >= 1000)
                    {
                        sendAddrMessage(vAddr);
                        vAddr.clear();
                    }
                }
            }
            pto->vAddrToSend.clear();
            if (!vAddr.empty())
                sendAddrMessage(vAddr);
            // we only send the big addr message once
            if (pto->vAddrToSend.capacity() > 40)
                pto->vAddrToSend.shrink_to_fit();
        }

        // Start block sync
        bool fFetch = false;
        {
            LOCK_PEER();
            LOCK_CHAIN();
            CNodeState &state = *State(pto->GetId());
            if (pindexBestHeader == nullptr)
                pindexBestHeader = ::ChainActive().Tip();
            fFetch = state.fPreferredDownload || (nPreferredDownload == 0 && !pto->fClient && !pto->fOneShot); // Download if this is a nice peer, or we have no nice peers and this one might do.
            if (!state.fSyncStarted && !pto->fClient && !fImporting && !fReindex) {

                // Only actively request headers from a single peer, unless we're close to today
                // or the header tip is capped at the masternode version gate boundary.
                if ((nSyncStarted == 0 && fFetch) ||
                    pindexBestHeader->GetBlockTime() > GetAdjustedTime() - 24 * 60 * 60 ||
                    IsHeaderTipAtVersionGate(pindexBestHeader, consensusParams)) {
                    state.fSyncStarted = true;
                    state.nHeadersSyncTimeout = GetTimeMicros() + HEADERS_DOWNLOAD_TIMEOUT_BASE + HEADERS_DOWNLOAD_TIMEOUT_PER_HEADER * (GetAdjustedTime() - pindexBestHeader->GetBlockTime())/(consensusParams.pos.nTargetSpacing);
                    nSyncStarted++;
                    const CBlockIndex *pindexStart = pindexBestHeader;
                    /* If possible, start at the block preceding the currently
                       best known header.  This ensures that we always get a
                       non-empty list of headers back as long as the peer
                       is up-to-date.  With a non-empty response, we can initialise
                       the peer's known best block.  This wouldn't be possible
                       if we requested starting at pindexBestHeader and
                       got back an empty response.  */
                    if (pindexStart->pprev)
                        pindexStart = pindexStart->pprev;
                    LogPrint(BCLog::NET, "initial getheaders (%d) to peer=%d (startheight:%d)\n", pindexStart->nHeight, pto->GetId(), pto->nStartingHeight);
                    connman->PushMessage(pto, msgMaker.Make(NetMsgType::GETHEADERS, ::ChainActive().GetLocator(pindexStart), uint256()));
                }
            }
        }

        //
        // Try sending block announcements via headers
        //
        {
            // If we have less than MAX_BLOCKS_TO_ANNOUNCE in our
            // list of block hashes we're relaying, and our peer wants
            // headers announcements, then find the first header
            // not yet known to our peer but would connect, and send.
            // If no header would connect, or if we have too many
            // blocks, or if the peer doesn't want headers, just
            // add all to the inv queue.
            std::vector<CBlock> vHeaders;
            const CBlockIndex *pBestIndex = nullptr; // last header queued for delivery
            bool fRevertToInv = false;
            bool fSendCmpctBlock = false;
            bool fWantsCmpctWitness = false;
            {
                // The lock order is g_cs_peer_state -> cs_main -> cs_inventory:
                // cs_main is never acquired while cs_inventory is held.
                LOCK_PEER();
                LOCK_CHAIN();
                {
                    LOCK(pto->cs_inventory);
                    CNodeState &state = *State(pto->GetId());
                        fRevertToInv = ((!state.fPreferHeaders &&
                                             (!state.fPreferHeaderAndIDs || pto->vBlockHashesToAnnounce.size() > 1)) ||
                                        pto->vBlockHashesToAnnounce.size() > MAX_BLOCKS_TO_ANNOUNCE);
                        ProcessBlockAvailability(pto->GetId()); // ensure pindexBestKnownBlock is up-to-date

                    if (!fRevertToInv) {
                        bool fFoundStartingHeader = false;
                        // Try to find first header that our peer doesn't have, and
                        // then send all headers past that one.  If we come across any
                        // headers that aren't on ::ChainActive(), give up.
                        for (const uint256 &hash : pto->vBlockHashesToAnnounce) {
                            const CBlockIndex* pindex = LookupBlockIndex(hash);
                            assert(pindex);
                            if (::ChainActive()[pindex->nHeight] != pindex) {
                                // Bail out if we reorged away from this block
                                fRevertToInv = true;
                                break;
                            }
                            if (pBestIndex != nullptr && pindex->pprev != pBestIndex) {
                                // This means that the list of blocks to announce don't
                                // connect to each other.
                                // This shouldn't really be possible to hit during
                                // regular operation (because reorgs should take us to
                                // a chain that has some block not on the prior chain,
                                // which should be caught by the prior check), but one
                                // way this could happen is by using invalidateblock /
                                // reconsiderblock repeatedly on the tip, causing it to
                                // be added multiple times to vBlockHashesToAnnounce.
                                // Robustly deal with this rare situation by reverting
                                // to an inv.
                                fRevertToInv = true;
                                break;
                            }
                            pBestIndex = pindex;
                            if (fFoundStartingHeader) {
                                // add this to the headers message
                                vHeaders.push_back(pindex->GetBlockHeader());
                            } else if (PeerHasHeader(&state, pindex)) {
                                continue; // keep looking for the first new block
                            } else if (pindex->pprev == nullptr || PeerHasHeader(&state, pindex->pprev)) {
                                // Peer doesn't have this header but they do have the prior one.
                                // Start sending headers.
                                fFoundStartingHeader = true;
                                vHeaders.push_back(pindex->GetBlockHeader());
                            } else {
                                // Peer doesn't have this header or the prior one -- nothing will
                                // connect, so bail out.
                                fRevertToInv = true;
                                break;
                            }
                        }
                    }
                    if (!fRevertToInv && !vHeaders.empty()) {
                        if (vHeaders.size() == 1 && state.fPreferHeaderAndIDs) {
                            // We only send up to 1 block as header-and-ids, as otherwise
                            // probably means we're doing an initial-ish-sync or they're slow
                            LogPrint(BCLog::NET, "%s sending header-and-ids %s to peer=%d\n", __func__,
                                    vHeaders.front().GetHash().ToString(), pto->GetId());

                            // The compact block is constructed (and read from disk) after
                            // cs_main has been released, see below.
                            fSendCmpctBlock = true;
                            fWantsCmpctWitness = state.fWantsCmpctWitness;
                        } else if (state.fPreferHeaders) {
                            if (vHeaders.size() > 1) {
                                LogPrint(BCLog::NET, "%s: %u headers, range (%s, %s), to peer=%d\n", __func__,
                                        vHeaders.size(),
                                        vHeaders.front().GetHash().ToString(),
                                        vHeaders.back().GetHash().ToString(), pto->GetId());
                            } else {
                                LogPrint(BCLog::NET, "%s: sending header %s to peer=%d\n", __func__,
                                        vHeaders.front().GetHash().ToString(), pto->GetId());
                            }
                            connman->PushMessage(pto, msgMaker.Make(NetMsgType::HEADERS, vHeaders));
                            state.pindexBestHeaderSent = pBestIndex;
                        } else
                            fRevertToInv = true;
                    }
                    if (fRevertToInv) {
                        // If falling back to using an inv, just try to inv the tip.
                        // The last entry in vBlockHashesToAnnounce was our tip at some point
                        // in the past.
                        if (!pto->vBlockHashesToAnnounce.empty()) {
                            const uint256 &hashToAnnounce = pto->vBlockHashesToAnnounce.back();
                            const CBlockIndex* pindex = LookupBlockIndex(hashToAnnounce);
                            assert(pindex);

                            // Warn if we're announcing a block that is not on the main chain.
                            // This should be very rare and could be optimized out.
                            // Just log for now.
                            if (::ChainActive()[pindex->nHeight] != pindex) {
                                LogPrint(BCLog::NET, "Announcing block %s not on main chain (tip=%s)\n",
                                    hashToAnnounce.ToString(), ::ChainActive().Tip()->GetBlockHash().ToString());
                            }

                            // If the peer's chain has this block, don't inv it back.
                            if (!PeerHasHeader(&state, pindex)) {
                                pto->PushInventory(CInv(MSG_BLOCK, hashToAnnounce));
                                LogPrint(BCLog::NET, "%s: sending inv peer=%d hash=%s\n", __func__,
                                    pto->GetId(), hashToAnnounce.ToString());
                            }
                        }
                    }
                    pto->vBlockHashesToAnnounce.clear();
                }
            } // release cs_main and cs_inventory

            if (fSendCmpctBlock) {
                // Building the compact block and reading it from disk happens without
                // holding cs_main, so that a slow filesystem cannot stall the
                // validation thread.
                int nSendFlags = fWantsCmpctWitness ? 0 : SERIALIZE_TRANSACTION_NO_WITNESS;
                bool fGotBlockFromCache = false;
                std::shared_ptr<const CBlock> cachedBlock;
                std::shared_ptr<const CBlockHeaderAndShortTxIDs> cachedCmpctBlock;
                bool cachedHasWitnesses = false;
                {
                    LOCK(cs_most_recent_block);
                    if (most_recent_block_hash == pBestIndex->GetBlockHash()) {
                        cachedBlock = most_recent_block;
                        cachedCmpctBlock = most_recent_compact_block;
                        cachedHasWitnesses = fWitnessesPresentInMostRecentCompactBlock;
                        fGotBlockFromCache = true;
                    }
                }
                if (fGotBlockFromCache && cachedCmpctBlock && (fWantsCmpctWitness || !cachedHasWitnesses)) {
                    connman->PushMessage(pto, msgMaker.Make(nSendFlags, NetMsgType::CMPCTBLOCK, *cachedCmpctBlock));
                } else if (fGotBlockFromCache && cachedBlock) {
                    CBlockHeaderAndShortTxIDs cmpctblock(*cachedBlock, fWantsCmpctWitness);
                    connman->PushMessage(pto, msgMaker.Make(nSendFlags, NetMsgType::CMPCTBLOCK, cmpctblock));
                } else {
                    CBlock block;
                    bool ret = ReadBlockFromDisk(block, pBestIndex, consensusParams);
                    assert(ret);
                    CBlockHeaderAndShortTxIDs cmpctblock(block, fWantsCmpctWitness);
                    connman->PushMessage(pto, msgMaker.Make(nSendFlags, NetMsgType::CMPCTBLOCK, cmpctblock));
                }
                {
                    LOCK_PEER();
                    State(pto->GetId())->pindexBestHeaderSent = pBestIndex;
                }
            }
        }

        //
        // Message: inventory
        //
        std::vector<CInv> vInv;
        // Transactions that are relayed to this peer are inserted into the relay
        // map (which is protected by cs_main) after cs_inventory has been
        // released, to keep the lock order cs_main -> cs_inventory.
        std::vector<std::pair<uint256, CTransactionRef>> vRelayToInsert;
        {
            LOCK(pto->cs_inventory);
            vInv.reserve(std::max<size_t>(pto->vInventoryBlockToSend.size(), INVENTORY_BROADCAST_MAX));

            // Add blocks
            for (const uint256& hash : pto->vInventoryBlockToSend) {
                vInv.push_back(CInv(MSG_BLOCK, hash));
                if (vInv.size() == MAX_INV_SZ) {
                    connman->PushMessage(pto, msgMaker.Make(NetMsgType::INV, vInv));
                    vInv.clear();
                }
            }
            pto->vInventoryBlockToSend.clear();

            // Check whether periodic sends should happen
            bool fSendTrickle = pto->HasPermission(PF_NOBAN);
            if (pto->nNextInvSend < nNow) {
                fSendTrickle = true;
                if (pto->fInbound) {
                    pto->nNextInvSend = connman->PoissonNextSendInbound(nNow, INVENTORY_BROADCAST_INTERVAL);
                } else {
                    // Use half the delay for outbound peers, as there is less privacy concern for them.
                    pto->nNextInvSend = PoissonNextSend(nNow, INVENTORY_BROADCAST_INTERVAL >> 1);
                }
            }

            // Time to send but the peer has requested we not relay transactions.
            if (fSendTrickle) {
                LOCK(pto->cs_filter);
                if (!pto->fRelayTxes) pto->setInventoryTxToSend.clear();
            }

            // Respond to BIP35 mempool requests
            if (fSendTrickle && pto->fSendMempool && !pto->IsBlockOnlyConn()) {
                auto vtxinfo = mempool.infoAll();
                pto->fSendMempool = false;
                CAmount filterrate = 0;
                {
                    LOCK(pto->cs_feeFilter);
                    filterrate = pto->minFeeFilter;
                }

                LOCK(pto->cs_filter);

                for (const auto& txinfo : vtxinfo) {
                    const uint256& hash = txinfo.tx->GetHash();
                    const CInv inv = pto->m_wtxid_relay ? CInv(MSG_WTX, txinfo.tx->GetWitnessHash()) : CInv(MSG_TX, hash);
                    pto->setInventoryTxToSend.erase(hash);
                    if (filterrate) {
                        if (txinfo.feeRate.GetFeePerK() < filterrate)
                            continue;
                    }
                    if (pto->pfilter) {
                        if (!pto->pfilter->IsRelevantAndUpdate(*txinfo.tx)) continue;
                    }
                    pto->filterInventoryKnown.insert(inv.hash);
                    if (pto->m_wtxid_relay) {
                        pto->filterInventoryKnown.insert(hash);
                    }
                    vInv.push_back(inv);
                    if (vInv.size() == MAX_INV_SZ) {
                        connman->PushMessage(pto, msgMaker.Make(NetMsgType::INV, vInv));
                        vInv.clear();
                    }
                }
                pto->timeLastMempoolReq = GetTime();
            }

            // Determine transactions to relay
            if (fSendTrickle) {
                // Produce a vector with all candidates for sending
                std::vector<std::set<uint256>::iterator> vInvTx;
                vInvTx.reserve(pto->setInventoryTxToSend.size());
                for (std::set<uint256>::iterator it = pto->setInventoryTxToSend.begin(); it != pto->setInventoryTxToSend.end(); it++) {
                    vInvTx.push_back(it);
                }
                CAmount filterrate = 0;
                {
                    LOCK(pto->cs_feeFilter);
                    filterrate = pto->minFeeFilter;
                }
                // Topologically and fee-rate sort the inventory we send for privacy and priority reasons.
                // A heap is used so that not all items need sorting if only a few are being sent.
                CompareInvMempoolOrder compareInvMempoolOrder(&mempool);
                std::make_heap(vInvTx.begin(), vInvTx.end(), compareInvMempoolOrder);
                // No reason to drain out at many times the network's capacity,
                // especially since we have many peers and some will draw much shorter delays.
                unsigned int nRelayedTransactions = 0;
                LOCK(pto->cs_filter);
                while (!vInvTx.empty() && nRelayedTransactions < INVENTORY_BROADCAST_MAX) {
                    // Fetch the top element from the heap
                    std::pop_heap(vInvTx.begin(), vInvTx.end(), compareInvMempoolOrder);
                    std::set<uint256>::iterator it = vInvTx.back();
                    vInvTx.pop_back();
                    uint256 hash = *it;
                    // Remove it from the to-be-sent set
                    pto->setInventoryTxToSend.erase(it);
                    // Check if not in the filter already
                    if (pto->filterInventoryKnown.contains(hash)) {
                        continue;
                    }
                    // Not in the mempool anymore? don't bother sending it.
                    auto txinfo = mempool.info(hash);
                    if (!txinfo.tx) {
                        continue;
                    }
                    const CInv inv = pto->m_wtxid_relay ? CInv(MSG_WTX, txinfo.tx->GetWitnessHash()) : CInv(MSG_TX, hash);
                    if (pto->m_wtxid_relay && pto->filterInventoryKnown.contains(inv.hash)) {
                        continue;
                    }
                    if (!IsEVMTx(*txinfo.tx) && filterrate && txinfo.feeRate.GetFeePerK() < filterrate) {
                        continue;
                    }
                    if (pto->pfilter && !pto->pfilter->IsRelevantAndUpdate(*txinfo.tx)) continue;
                    // Send
                    vInv.push_back(inv);
                    nRelayedTransactions++;
                    {
                        // The relay map is protected by cs_main, which must not be
                        // acquired while cs_inventory is held. The entries are
                        // collected here and inserted below, after cs_inventory has
                        // been released.
                        //
                        // Key mapRelay by txid (and wtxid if distinct) so GETDATA requests from
                        // legacy and wtxid-relay peers (and orphan parent lookups) both hit
                        // without duplicating entries for non-witness transactions.
                        vRelayToInsert.emplace_back(hash, txinfo.tx);
                        const uint256& wtxid = txinfo.tx->GetWitnessHash();
                        if (wtxid != hash) {
                            vRelayToInsert.emplace_back(wtxid, txinfo.tx);
                        }
                    }
                    if (vInv.size() == MAX_INV_SZ) {
                        connman->PushMessage(pto, msgMaker.Make(NetMsgType::INV, vInv));
                        vInv.clear();
                    }
                    pto->filterInventoryKnown.insert(hash);
                    if (pto->m_wtxid_relay) {
                        pto->filterInventoryKnown.insert(inv.hash);
                    }
                }
            }
        }
        if (!vRelayToInsert.empty()) {
            LOCK_PEER();
            // Expire old relay messages
            while (!vRelayExpiration.empty() && vRelayExpiration.front().first < nNow)
            {
                mapRelay.erase(vRelayExpiration.front().second);
                vRelayExpiration.pop_front();
            }

            auto insert_relay = [&](const uint256& relay_hash, const CTransactionRef& relay_tx) {
                auto ret = mapRelay.insert(std::make_pair(relay_hash, relay_tx));
                if (ret.second) {
                    vRelayExpiration.push_back(std::make_pair(nNow + 15 * 60 * 1000000, ret.first));
                }
            };
            for (const auto& [relay_hash, relay_tx] : vRelayToInsert) {
                insert_relay(relay_hash, relay_tx);
            }
        }
        if (!vInv.empty())
            connman->PushMessage(pto, msgMaker.Make(NetMsgType::INV, vInv));

        // Detect whether we're stalling
        const auto current_time = GetTime<std::chrono::microseconds>();
        // nNow is the current system time (GetTimeMicros is not mockable) and
        // should be replaced by the mockable current_time eventually
        nNow = GetTimeMicros();
        // The value is updated in place by the compare-exchange below, so it must not be const.
        auto stalling_timeout = m_block_stalling_timeout.load();
        {
            LOCK_PEER();
            LOCK_CHAIN();
            CNodeState &state = *State(pto->GetId());
            if (state.nStallingSince && std::chrono::microseconds{state.nStallingSince} < current_time - stalling_timeout) {
                // Stalling only triggers when the block download window cannot move. During normal steady state,
                // the download window should be much larger than the to-be-downloaded set of blocks, so disconnection
                // should only happen during initial block download.
                if (pto->m_manual_connection) {
                    // Manual peers are not disconnected when they stall the block download. Instead, block
                    // downloads from them are paused for a cooldown period and their outstanding requests are
                    // released, so that the blocks can be requested from other peers again.
                    LogPrint(BCLog::NET, "Pausing block downloads from stalling manual peer=%d for %d seconds\n",
                             pto->GetId(), (int)std::chrono::duration_cast<std::chrono::seconds>(MANUAL_PEER_BLOCK_DOWNLOAD_COOLDOWN).count());
                    state.nBlockDownloadPausedUntil = current_time.count() + std::chrono::duration_cast<std::chrono::microseconds>(MANUAL_PEER_BLOCK_DOWNLOAD_COOLDOWN).count();
                    ReleaseInFlightBlockRequests(pto->GetId());
                } else {
                    LogPrintf("Peer=%d is stalling block download, disconnecting\n", pto->GetId());
                    pto->fDisconnect = true;
                }
                // Increase the timeout for the next peer, so that we don't repeatedly react to apparent
                // stalls caused by insufficient local bandwidth.
                const auto new_timeout = NextStallingTimeoutAfterStall(stalling_timeout);
                if (stalling_timeout != new_timeout && m_block_stalling_timeout.compare_exchange_strong(stalling_timeout, new_timeout)) {
                    LogPrint(BCLog::NET, "Increased stalling timeout temporarily to %d seconds\n", (int)new_timeout.count());
                }
                return true;
            }
            // In case there is a block that has been in flight from this peer for 2 + 0.5 * N times the block interval
            // (with N the number of peers from which we're downloading validated blocks), disconnect due to timeout.
            // We compensate for other peers to prevent killing off peers due to our own downstream link
            // being saturated. We only count validated in-flight blocks so peers can't advertise non-existing block hashes
            // to unreasonably increase our timeout.
            if (state.vBlocksInFlight.size() > 0) {
                QueuedBlock &queuedBlock = state.vBlocksInFlight.front();
                int nOtherPeersWithValidatedDownloads = nPeersWithValidatedDownloads - (state.nBlocksInFlightValidHeaders > 0);
                if (nNow > state.nDownloadingSince + BASE_TIMEOUT_INTERVAL * (BLOCK_DOWNLOAD_TIMEOUT_BASE + BLOCK_DOWNLOAD_TIMEOUT_PER_PEER * nOtherPeersWithValidatedDownloads)) {
                    LogPrintf("Timeout downloading block %s from peer=%d, disconnecting\n", queuedBlock.hash.ToString(), pto->GetId());
                    pto->fDisconnect = true;
                    return true;
                }
            }
            // Check for headers sync timeouts
            if (state.fSyncStarted && state.nHeadersSyncTimeout < std::numeric_limits<int64_t>::max()) {
                const bool fPeerAtVersionGate = IsHeaderTipAtVersionGate(pindexBestHeader, consensusParams) &&
                                                state.pindexBestKnownBlock != nullptr &&
                                                state.pindexBestKnownBlock->nChainWork >= pindexBestHeader->nChainWork;
                // Detect whether this is a stalling initial-headers-sync peer
                if (pindexBestHeader->GetBlockTime() <= GetAdjustedTime() - 24*60*60 && !fPeerAtVersionGate) {
                    if (nNow > state.nHeadersSyncTimeout && nSyncStarted == 1 && (nPreferredDownload - state.fPreferredDownload >= 1)) {
                        // Disconnect a (non-whitelisted) peer if it is our only sync peer,
                        // and we have others we could be using instead.
                        // Note: If all our peers are inbound, then we won't
                        // disconnect our sync peer for stalling; we have bigger
                        // problems if we can't get any outbound peers.
                        if (!pto->HasPermission(PF_NOBAN)) {
                            LogPrintf("Timeout downloading headers from peer=%d, disconnecting\n", pto->GetId());
                            pto->fDisconnect = true;
                            return true;
                        } else {
                            LogPrintf("Timeout downloading headers from whitelisted peer=%d, not disconnecting\n", pto->GetId());
                            // Reset the headers sync state so that we have a
                            // chance to try downloading from a different peer.
                            // Note: this will also result in at least one more
                            // getheaders message to be sent to
                            // this peer (eventually).
                            state.fSyncStarted = false;
                            nSyncStarted--;
                            state.nHeadersSyncTimeout = 0;
                        }
                    }
                } else {
                    // After we've caught up once, reset the timeout so we can't trigger
                    // disconnect later.
                    state.nHeadersSyncTimeout = std::numeric_limits<int64_t>::max();
                }
            }

            // Check that outbound peers have reasonable chains
            // GetTime() is used by this anti-DoS logic so we can test this using mocktime
            ConsiderEviction(pto, GetTime());

            //
            // Message: getdata (blocks)
            //
            std::vector<CInv> vGetData;
            // Block downloads from a peer are paused for a cooldown period after it stalled the
            // block download (manual peers only).
            const bool can_request_blocks_from_peer{current_time.count() >= state.nBlockDownloadPausedUntil};
            if (!pto->fClient && can_request_blocks_from_peer && ((fFetch && !pto->m_limited_node) || !::ChainstateActive().IsInitialBlockDownload()) && state.nBlocksInFlight < MAX_BLOCKS_IN_TRANSIT_PER_PEER) {
                std::vector<const CBlockIndex*> vToDownload;
                NodeId staller = -1;
                FindNextBlocksToDownload(pto->GetId(), MAX_BLOCKS_IN_TRANSIT_PER_PEER - state.nBlocksInFlight, vToDownload, staller, consensusParams);
                for (const CBlockIndex *pindex : vToDownload) {
                    uint32_t nFetchFlags = GetFetchFlags(pto);
                    vGetData.push_back(CInv(MSG_BLOCK | nFetchFlags, pindex->GetBlockHash()));
                    MarkBlockAsInFlight(pto->GetId(), pindex->GetBlockHash(), pindex);
                    LogPrint(BCLog::NET, "Requesting block %s (%d) peer=%d\n", pindex->GetBlockHash().ToString(),
                        pindex->nHeight, pto->GetId());
                }
                if (state.nBlocksInFlight == 0 && staller != -1) {
                    if (State(staller)->nStallingSince == 0) {
                        // Use the mockable clock here, so that the stalling behaviour can be tested
                        // deterministically. It must be the same clock that is used to evaluate the
                        // stalling timeout below.
                        State(staller)->nStallingSince = current_time.count();
                        LogPrint(BCLog::NET, "Stall started peer=%d\n", staller);
                    }
                }
            }

            //
            // Message: getdata (non-blocks)
            //

            std::vector<std::pair<NodeId, GenTxid>> expired;
            auto requestable = g_txrequest.GetRequestable(pto->GetId(), current_time, &expired);
            for (const auto& entry : expired) {
                LogPrint(BCLog::NET, "timeout of inflight %s %s from peer=%d\n",
                    entry.second.IsWtxid() ? "wtx" : "tx",
                    entry.second.GetHash().ToString(), entry.first);
            }
            for (const GenTxid& gtxid : requestable) {
                CInv inv(gtxid.IsWtxid() ? MSG_WTX : (MSG_TX | GetFetchFlags(pto)), gtxid.GetHash());
                if (!AlreadyHave(inv, /*include_reconsiderable=*/false)) {
                    if (g_txrequest.CountInFlight(pto->GetId()) >= MAX_PEER_TX_IN_FLIGHT) {
                        break;
                    }
                    LogPrint(BCLog::NET, "Requesting %s peer=%d\n", inv.ToString(), pto->GetId());
                    vGetData.push_back(inv);
                    if (vGetData.size() >= MAX_GETDATA_SZ) {
                        connman->PushMessage(pto, msgMaker.Make(NetMsgType::GETDATA, vGetData));
                        vGetData.clear();
                    }
                    g_txrequest.RequestedTx(pto->GetId(), gtxid.GetHash(), current_time + GETDATA_TX_INTERVAL);
                } else {
                    // We have already seen this transaction, no need to download. This is just a
                    // belt-and-suspenders, as this should already be called whenever a transaction
                    // becomes AlreadyHave().
                    g_txrequest.ForgetTxHash(gtxid.GetHash());
                }
            }


            if (!vGetData.empty())
                connman->PushMessage(pto, msgMaker.Make(NetMsgType::GETDATA, vGetData));
        } // release cs_main

        //
        // Message: feefilter
        //
        // We don't want white listed peers to filter txs to us if we have -whitelistforcerelay
        if (!pto->IsBlockOnlyConn() && pto->nVersion >= FEEFILTER_VERSION && gArgs.GetBoolArg("-feefilter", DEFAULT_FEEFILTER) &&
            !pto->HasPermission(PF_FORCERELAY)) {
            CAmount currentFilter = mempool.GetMinFee(gArgs.GetArg("-maxmempool", DEFAULT_MAX_MEMPOOL_SIZE) * 1000000).GetFeePerK();
            int64_t timeNow = GetTimeMicros();
            if (timeNow > pto->nextSendTimeFeeFilter) {
                static CFeeRate default_feerate(DEFAULT_MIN_RELAY_TX_FEE);
                static FeeFilterRounder filterRounder(default_feerate);
                CAmount filterToSend = filterRounder.round(currentFilter);
                // We always have a fee filter of at least minRelayTxFee
                filterToSend = std::max(filterToSend, ::minRelayTxFee.GetFeePerK());
                if (filterToSend != pto->lastSentFeeFilter) {
                    connman->PushMessage(pto, msgMaker.Make(NetMsgType::FEEFILTER, filterToSend));
                    pto->lastSentFeeFilter = filterToSend;
                }
                pto->nextSendTimeFeeFilter = PoissonNextSend(timeNow, AVG_FEEFILTER_BROADCAST_INTERVAL);
            }
            // If the fee filter has changed substantially and it's still more than MAX_FEEFILTER_CHANGE_DELAY
            // until scheduled broadcast, then move the broadcast to within MAX_FEEFILTER_CHANGE_DELAY.
            else if (timeNow + MAX_FEEFILTER_CHANGE_DELAY * 1000000 < pto->nextSendTimeFeeFilter &&
                     (currentFilter < 3 * pto->lastSentFeeFilter / 4 || currentFilter > 4 * pto->lastSentFeeFilter / 3)) {
                pto->nextSendTimeFeeFilter = timeNow + GetRandInt(MAX_FEEFILTER_CHANGE_DELAY) * 1000000;
            }
        }
    }
    return true;
}

// The orphan transaction pool is a global object (see GetOrphanage()) that is destroyed
// automatically when the process exits, so no explicit cleanup is needed here.
