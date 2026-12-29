// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2018 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <validation.h>

#include <ain_rs_exports.h>
#include <arith_uint256.h>
#include <chain.h>
#include <chainparams.h>
#include <checkqueue.h>
#include <consensus/consensus.h>
#include <consensus/merkle.h>
#include <consensus/tx_check.h>
#include <consensus/tx_verify.h>
#include <consensus/validation.h>
#include <core_io.h>  /// ValueFromAmount
#include <cuckoocache.h>
#include <dfi/accountshistory.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/historywriter.h>
#include <dfi/mn_checks.h>
#include <dfi/threadpool.h>
#include <dfi/validation.h>
#include <dfi/vaulthistory.h>
#include <ffi/ffiexports.h>
#include <ffi/ffihelpers.h>
#include <flatfile.h>
#include <hash.h>
#include <index/txindex.h>
#include <net_processing.h>
#include <policy/fees.h>
#include <policy/policy.h>
#include <policy/settings.h>
#include <pos.h>
#include <pos_kernel.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <random.h>
#include <reverse_iterator.h>
#include <rpc/resultcache.h>
#include <script/script.h>
#include <script/sigcache.h>
#include <script/standard.h>
#include <shutdown.h>
#include <spv/spv_wrapper.h>
#include <timedata.h>
#include <tinyformat.h>
#include <txdb.h>
#include <txmempool.h>
#include <ui_interface.h>
#include <uint256.h>
#include <undo.h>
#include <util/moneystr.h>
#include <util/rbf.h>
#include <util/strencodings.h>
#include <util/system.h>
#include <util/translation.h>
#include <util/validation.h>
#include <validationinterface.h>
#include <wallet/wallet.h>
#include <warnings.h>

#include <future>
#include <memory>
#include <optional>
#include <string>

#include <boost/algorithm/string/replace.hpp>

#if defined(NDEBUG)
#error "Defi cannot be compiled without assertions."
#endif

#define MICRO 0.000001
#define MILLI 0.001

UniValue blockToJSON(CCustomCSView &view,
                     const CBlock &block,
                     const CBlockIndex *tip,
                     const CBlockIndex *blockindex,
                     bool txDetails,
                     int version);

bool CBlockIndexWorkComparator::operator()(const CBlockIndex *pa, const CBlockIndex *pb) const {
    // First sort by most total work, ...
    if (pa->nChainWork > pb->nChainWork) {
        return false;
    }
    if (pa->nChainWork < pb->nChainWork) {
        return true;
    }

    // ... then by earliest time received, ...
    if (pa->nSequenceId < pb->nSequenceId) {
        return false;
    }
    if (pa->nSequenceId > pb->nSequenceId) {
        return true;
    }

    // Use pointer address as tie breaker (should only happen with blocks
    // loaded from disk, as those all have id 0).
    if (pa < pb) {
        return false;
    }
    if (pa > pb) {
        return true;
    }

    // Identical blocks.
    return false;
}

namespace {
    // Store subsidy at each reduction
    std::map<uint32_t, CAmount> subsidyReductions;
}  // namespace

// The global block manager (tree of blocks, prune locks, ...).
BlockManager g_blockman;

std::unique_ptr<CChainState> g_chainstate;

CChainState &ChainstateActive() {
    assert(g_chainstate);
    return *g_chainstate;
}

CChain &ChainActive() {
    assert(g_chainstate);
    return g_chainstate->m_chain;
}

/**
 * Mutex to guard access to validation specific variables, such as reading
 * or changing the chainstate.
 *
 * This may also need to be locked when updating the transaction pool, e.g. on
 * AcceptToMemoryPool. See CTxMemPool::cs comment for details.
 *
 * The transaction pool has a separate lock to allow reading from it and the
 * chainstate at the same time.
 */
RecursiveMutex cs_main;

CBlockIndex *pindexBestHeader = nullptr;
Mutex g_best_block_mutex;
std::condition_variable g_best_block_cv;
uint256 g_best_block;
bool g_parallel_script_checks{false};
std::atomic_bool fImporting(false);
std::atomic_bool fReindex(false);
bool fHavePruned = false;
bool fPruneMode = false;
bool fRequireStandard = true;
bool fCheckBlockIndex = false;

bool fInterrupt = false;
std::string fInterruptBlockHash = "";
int fInterruptBlockHeight = -1;

size_t nCoinCacheUsage = 5000 * 300;
size_t nCustomMemUsage = nDefaultDbCache << 10;
uint64_t nPruneTarget = 0;
bool fIsFakeNet = false;
int64_t nMaxTipAge = DEFAULT_MAX_TIP_AGE;

arith_uint256 nMinimumChainWork;

CFeeRate minRelayTxFee = CFeeRate(DEFAULT_MIN_RELAY_TX_FEE);

// The fee estimator is only created when transaction relay is enabled, see
// SetupNetwork() and AppInitMain() in init.cpp. It stays null otherwise, in
// which case fee estimation is disabled.
std::unique_ptr<CBlockPolicyEstimator> feeEstimator;
CTxMemPool mempool(nullptr);

/** Constant stuff for coinbase transactions we create: */
CScript COINBASE_FLAGS;

// used for db compacting
TBytes compactBegin;
TBytes compactEnd;

// Internal stuff
namespace {
    CBlockIndex *pindexBestInvalid = nullptr;

    CCriticalSection cs_LastBlockFile;
    std::vector<CBlockFileInfo> vinfoBlockFile;
    int nLastBlockFile = 0;
    /** Global flag to indicate we should check to see if there are
     *  block/undo files that should be deleted.  Set on startup
     *  or if we allocate more file space when we're in prune mode
     */
    bool fCheckForPruning = false;

    /** Dirty block index entries. */
    std::set<CBlockIndex *> setDirtyBlockIndex;

    /** Dirty block file entries. */
    std::set<int> setDirtyFileInfo;
}  // namespace

extern std::string ScriptToString(const CScript &script);

CBlockIndex *LookupBlockIndex(const uint256 &hash) {
    // std::cout << "!!!LookupBlockIndex : " << hash.ToString() << std::endl;
    AssertLockHeld(cs_main);
    BlockMap::const_iterator it = g_blockman.m_block_index.find(hash);
    return it == g_blockman.m_block_index.end() ? nullptr : it->second;
}

int64_t GetUnanchoredHeaderAllowance(int64_t peer_count,
                                     int64_t global_count,
                                     int64_t n_new,
                                     int64_t max_per_peer,
                                     int64_t max_global) {
    if (n_new <= 0) {
        return 0;
    }
    int64_t allowed = n_new;
    if (max_per_peer >= 0) {
        const int64_t remaining = max_per_peer - peer_count;
        allowed = std::min(allowed, std::max<int64_t>(remaining, 0));
    }
    if (max_global >= 0) {
        const int64_t remaining = max_global - global_count;
        allowed = std::min(allowed, std::max<int64_t>(remaining, 0));
    }
    return allowed;
}

CBlockIndex *FindForkInGlobalIndex(const CChain &chain, const CBlockLocator &locator) {
    AssertLockHeld(cs_main);

    // Find the latest block common to locator and chain - we expect that
    // locator.vHave is sorted descending by height.
    for (const uint256 &hash : locator.vHave) {
        CBlockIndex *pindex = LookupBlockIndex(hash);
        if (pindex) {
            if (chain.Contains(pindex)) {
                return pindex;
            }
            if (pindex->GetAncestor(chain.Height()) == chain.Tip()) {
                return chain.Tip();
            }
        }
    }
    return chain.Genesis();
}

std::unique_ptr<CBlockTreeDB> pblocktree;

// See definition for documentation
static void FindFilesToPruneManual(std::set<int> &setFilesToPrune, int nManualPruneHeight, int nLastPrune);
static void FindFilesToPrune(std::set<int> &setFilesToPrune, uint64_t nPruneAfterHeight, int nLastPrune);
static FILE *OpenUndoFile(const FlatFilePos &pos, bool fReadOnly = false);
static FlatFileSeq BlockFileSeq();
static FlatFileSeq UndoFileSeq();
/** True if the -fastprune debug option is set (smaller block files, regtest only). */
static bool FastPruneEnabled();
/** The pre-allocation chunk size of the blk?????.dat files. */
static unsigned int BlockFileChunkSize();
/** The maximum size of a blk?????.dat file. */
static unsigned int MaxBlockFileSize();

bool CheckFinalTx(const CTransaction &tx, int flags) {
    AssertLockHeld(cs_main);

    // By convention a negative value for flags indicates that the
    // current network-enforced consensus rules should be used. In
    // a future soft-fork scenario that would mean checking which
    // rules would be enforced for the next block and setting the
    // appropriate flags. At the present time no soft-forks are
    // scheduled, so no flags are set.
    flags = std::max(flags, 0);

    // CheckFinalTx() uses ::ChainActive().Height()+1 to evaluate
    // nLockTime because when IsFinalTx() is called within
    // CBlock::AcceptBlock(), the height of the block *being*
    // evaluated is what is used. Thus if we want to know if a
    // transaction can be part of the *next* block, we need to call
    // IsFinalTx() with one more than ::ChainActive().Height().
    const int nBlockHeight = ::ChainActive().Height() + 1;

    // BIP113 requires that time-locked transactions have nLockTime set to
    // less than the median time of the previous block they're contained in.
    // When the next block is created its previous block will be the current
    // chain tip, so we use that to calculate the median time passed to
    // IsFinalTx() if LOCKTIME_MEDIAN_TIME_PAST is set.
    const int64_t nBlockTime =
        (flags & LOCKTIME_MEDIAN_TIME_PAST) ? ::ChainActive().Tip()->GetMedianTimePast() : GetAdjustedTime();

    return IsFinalTx(tx, nBlockHeight, nBlockTime);
}

bool TestLockPointValidity(const LockPoints *lp) {
    AssertLockHeld(cs_main);
    assert(lp);
    // If there are relative lock times then the maxInputBlock will be set
    // If there are no relative lock times, the LockPoints don't depend on the chain
    if (lp->maxInputBlock) {
        // Check whether ::ChainActive() is an extension of the block at which the LockPoints
        // calculation was valid.  If not LockPoints are no longer valid
        if (!::ChainActive().Contains(lp->maxInputBlock)) {
            return false;
        }
    }

    // LockPoints still valid
    return true;
}

bool CheckSequenceLocks(const CTxMemPool &pool,
                        const CTransaction &tx,
                        int flags,
                        LockPoints *lp,
                        bool useExistingLockPoints,
                        const CCoinsViewMemPool *coins_view) {
    AssertLockHeld(cs_main);
    AssertLockHeld(pool.cs);

    CBlockIndex *tip = ::ChainActive().Tip();
    assert(tip != nullptr);

    CBlockIndex index;
    index.pprev = tip;
    // CheckSequenceLocks() uses ::ChainActive().Height()+1 to evaluate
    // height based locks because when SequenceLocks() is called within
    // ConnectBlock (), the height of the block *being*
    // evaluated is what is used.
    // Thus if we want to know if a transaction can be part of the
    // *next* block, we need to use one more than ::ChainActive().Height()
    index.nHeight = tip->nHeight + 1;

    std::pair<int, int64_t> lockPair;
    if (useExistingLockPoints) {
        assert(lp);
        lockPair.first = lp->height;
        lockPair.second = lp->time;
    } else {
        // CoinsTip() contains the UTXO set for ::ChainActive().Tip()
        CCoinsViewMemPool viewMemPool(&::ChainstateActive().CoinsTip(), pool);
        // During package validation the inputs may be spent by another transaction of the same
        // package, which is not in the mempool yet. Such a coins view is passed in by the caller.
        const CCoinsViewMemPool &view = coins_view != nullptr ? *coins_view : viewMemPool;
        std::vector<int> prevheights;
        prevheights.resize(tx.vin.size());
        for (size_t txinIndex = 0; txinIndex < tx.vin.size(); txinIndex++) {
            const CTxIn &txin = tx.vin[txinIndex];
            Coin coin;
            if (!view.GetCoin(txin.prevout, coin)) {
                return error("%s: Missing input", __func__);
            }
            if (coin.nHeight == MEMPOOL_HEIGHT) {
                // Assume all mempool transaction confirm in the next block
                prevheights[txinIndex] = tip->nHeight + 1;
            } else {
                prevheights[txinIndex] = coin.nHeight;
            }
        }
        lockPair = CalculateSequenceLocks(tx, flags, &prevheights, index);
        if (lp) {
            lp->height = lockPair.first;
            lp->time = lockPair.second;
            // Also store the hash of the block with the highest height of
            // all the blocks which have sequence locked prevouts.
            // This hash needs to still be on the chain
            // for these LockPoint calculations to be valid
            // Note: It is impossible to correctly calculate a maxInputBlock
            // if any of the sequence locked inputs depend on unconfirmed txs,
            // except in the special case where the relative lock time/height
            // is 0, which is equivalent to no sequence lock. Since we assume
            // input height of tip+1 for mempool txs and test the resulting
            // lockPair from CalculateSequenceLocks against tip+1.  We know
            // EvaluateSequenceLocks will fail if there was a non-zero sequence
            // lock on a mempool input, so we can use the return value of
            // CheckSequenceLocks to indicate the LockPoints validity
            int maxInputHeight = 0;
            for (const int height : prevheights) {
                // Can ignore mempool inputs since we'll fail if they had non-zero locks
                if (height != tip->nHeight + 1) {
                    maxInputHeight = std::max(maxInputHeight, height);
                }
            }
            lp->maxInputBlock = tip->GetAncestor(maxInputHeight);
        }
    }
    return EvaluateSequenceLocks(index, lockPair);
}

// Returns the script flags which should be checked for a given block
unsigned int GetBlockScriptFlags(const CBlockIndex *pindex, const Consensus::Params &chainparams);

void LimitMempoolSize(CTxMemPool &pool, size_t limit, int64_t age, int64_t evmAge)
    EXCLUSIVE_LOCKS_REQUIRED(pool.cs, ::cs_main) {
    const auto time = GetTime();
    int expired = pool.Expire(time - age, time - evmAge);
    if (expired != 0) {
        LogPrint(BCLog::MEMPOOL, "Expired %i transactions from the memory pool\n", expired);
    }

    std::vector<COutPoint> vNoSpendsRemaining;
    pool.TrimToSize(limit, &vNoSpendsRemaining);
    for (const COutPoint &removed : vNoSpendsRemaining) {
        ::ChainstateActive().CoinsTip().Uncache(removed);
    }
}

/* Make mempool consistent after a reorg, by re-adding or recursively erasing
 * disconnected block transactions from the mempool, and also removing any
 * other transactions from the mempool that are no longer valid given the new
 * tip/height.
 *
 * Note: we assume that disconnectpool only contains transactions that are NOT
 * confirmed in the current chain nor already in the mempool (otherwise,
 * in-mempool descendants of such transactions would be removed).
 *
 * Passing fAddToMempool=false will skip trying to add the transactions back,
 * and instead just erase from the mempool as needed.
 */

static void UpdateMempoolForReorg(DisconnectedBlockTransactions &disconnectpool, bool fAddToMempool)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, ::mempool.cs) {
    AssertLockHeld(cs_main);
    AssertLockHeld(::mempool.cs);
    std::vector<uint256> vHashUpdate;
    // disconnectpool's insertion_order index sorts the entries from
    // oldest to newest, but the oldest entry will be the last tx from the
    // latest mined block that was disconnected.
    // Iterate disconnectpool in reverse, so that we add transactions
    // back to the mempool starting with the earliest transaction that had
    // been previously seen in a block.
    TBytes dummy;
    bool possibleMintTokenAffected{false};
    auto it = disconnectpool.queuedTx.get<insertion_order>().rbegin();
    while (it != disconnectpool.queuedTx.get<insertion_order>().rend()) {
        if (GuessCustomTxType(**it, dummy) ==
            CustomTxType::CreateToken) {  // regardless of fAddToMempool and prooven CreateTokenTx
            possibleMintTokenAffected = true;
        }

        // ignore validation errors in resurrected transactions
        CValidationState stateDummy;
        if (!fAddToMempool || (*it)->IsCoinBase() ||
            !AcceptToMemoryPool(mempool,
                                stateDummy,
                                *it,
                                nullptr /* pfMissingInputs */,
                                nullptr /* plTxnReplaced */,
                                true /* bypass_limits */,
                                0 /* nAbsurdFee */)) {
            // If the transaction doesn't make it in to the mempool, remove any
            // transactions that depend on it (which would now be orphans).
            mempool.removeRecursive(**it, MemPoolRemovalReason::REORG);
        } else if (mempool.exists((*it)->GetHash())) {
            vHashUpdate.push_back((*it)->GetHash());
        }
        ++it;
    }
    disconnectpool.queuedTx.clear();

    // remove affected MintTokenTxs
    /// @todo tokens: refactor to mempool method?
    if (possibleMintTokenAffected) {
        std::vector<uint256> mintTokensToRemove;  // not sure about tx refs safety while recursive deletion, so hashes
        for (const CTxMemPoolEntry &e : mempool.mapTx) {
            auto tx = e.GetTx();
            if (GuessCustomTxType(tx, dummy) == CustomTxType::MintToken) {
                auto values = tx.GetValuesOut();
                for (const auto &pair : values) {
                    if (pair.first == DCT_ID{0}) {
                        continue;
                    }
                    // remove only if token does not exist any more
                    if (!pcustomcsview->GetToken(pair.first)) {
                        mintTokensToRemove.push_back(tx.GetHash());
                    }
                }
            }
        }
        for (const uint256 &hash : mintTokensToRemove) {
            CTransactionRef tx = mempool.get(hash);
            if (tx) {
                mempool.removeRecursive(*tx, MemPoolRemovalReason::REORG);
            }
        }
    }

    // AcceptToMemoryPool/addUnchecked all assume that new mempool entries have
    // no in-mempool children, which is generally not true when adding
    // previously-confirmed transactions back to the mempool.
    // UpdateTransactionsFromBlock finds descendants of any transactions in
    // the disconnectpool that were added back and cleans up the mempool state.
    mempool.UpdateTransactionsFromBlock(vHashUpdate);

    // We also need to remove any now-immature transactions
    mempool.removeForReorg(
        &::ChainstateActive().CoinsTip(), ::ChainActive().Tip()->nHeight + 1, STANDARD_LOCKTIME_VERIFY_FLAGS);
    // Re-limit mempool size, in case we added any transactions
    LimitMempoolSize(mempool,
                     MempoolSizeBytes(gArgs.GetArg("-maxmempool", DEFAULT_MAX_MEMPOOL_SIZE)),
                     MempoolExpirySeconds(gArgs.GetArg("-mempoolexpiry", DEFAULT_MEMPOOL_DVM_EXPIRY)),
                     MempoolExpirySeconds(gArgs.GetArg("-mempoolexpiryevm", DEFAULT_MEMPOOL_EVM_EXPIRY)));
}

/**
 * Return transaction in txOut, and if it was found inside a block, its hash is placed in hashBlock.
 * If blockIndex is provided, the transaction is fetched from the corresponding block.
 */
bool GetTransaction(const uint256 &hash,
                    CTransactionRef &txOut,
                    const Consensus::Params &consensusParams,
                    uint256 &hashBlock,
                    const CBlockIndex *const block_index) {
    for (auto &&genesisTx : Params().GenesisBlock().vtx) {
        if (genesisTx->GetHash() == hash) {
            // Return genesis tx
            hashBlock = consensusParams.hashGenesisBlock;
            txOut = genesisTx;
            return true;
        }
    }

    LOCK(cs_main);

    if (!block_index) {
        CTransactionRef ptx = mempool.get(hash);
        if (ptx) {
            txOut = ptx;
            return true;
        }

        if (g_txindex) {
            return g_txindex->FindTx(hash, hashBlock, txOut);
        }
    } else {
        CBlock block;
        if (ReadBlockFromDisk(block, block_index, consensusParams)) {
            for (const auto &tx : block.vtx) {
                if (tx->GetHash() == hash) {
                    txOut = tx;
                    hashBlock = block_index->GetBlockHash();
                    return true;
                }
            }
        }
    }

    return false;
}

//////////////////////////////////////////////////////////////////////////////
//
// CBlock and CBlockIndex
//

static bool WriteBlockToDisk(const CBlock &block,
                             FlatFilePos &pos,
                             const CMessageHeader::MessageStartChars &messageStart) {
    // Open history file to append
    CAutoFile fileout(OpenBlockFile(pos), SER_DISK, CLIENT_VERSION);
    if (fileout.IsNull()) {
        return error("WriteBlockToDisk: OpenBlockFile failed");
    }

    // Write index header
    unsigned int nSize = GetSerializeSize(block, fileout.GetVersion());
    fileout << messageStart << nSize;

    // Write block
    long fileOutPos = ftell(fileout.Get());
    if (fileOutPos < 0) {
        return error("WriteBlockToDisk: ftell failed");
    }
    pos.nPos = (unsigned int)fileOutPos;
    fileout << block;

    return true;
}

bool ReadBlockFromDisk(CBlock &block, const FlatFilePos &pos, const Consensus::Params &consensusParams) {
    block.SetNull();

    // Open history file to read
    CAutoFile filein(OpenBlockFile(pos, true), SER_DISK, CLIENT_VERSION);
    if (filein.IsNull()) {
        return error("ReadBlockFromDisk: OpenBlockFile failed for %s", pos.ToString());
    }

    // Read block
    try {
        filein >> block;
    } catch (const std::exception &e) {
        return error("%s: Deserialize or I/O error - %s at %s", __func__, e.what(), pos.ToString());
    }

    // Check the header
    if (!pos::CheckHeaderSignature(block)) {
        return error("ReadBlockFromDisk: Errors in block header at %s", pos.ToString());
    }

    return true;
}

bool ReadBlockFromDisk(CBlock &block, const CBlockIndex *pindex, const Consensus::Params &consensusParams) {
    if (pindex->GetBlockHash() == consensusParams.hashGenesisBlock) {
        // Return genesis block
        block = Params().GenesisBlock();
        return true;
    }

    FlatFilePos blockPos;
    {
        LOCK(cs_main);
        blockPos = pindex->GetBlockPos();
    }

    if (!ReadBlockFromDisk(block, blockPos, consensusParams)) {
        return false;
    }
    if (block.GetHash() != pindex->GetBlockHash()) {
        return error("ReadBlockFromDisk(CBlock&, CBlockIndex*): GetHash() doesn't match index for %s at %s",
                     pindex->ToString(),
                     pindex->GetBlockPos().ToString());
    }
    return true;
}

bool ReadRawBlockFromDisk(std::vector<uint8_t> &block,
                          const FlatFilePos &pos,
                          const CMessageHeader::MessageStartChars &message_start) {
    FlatFilePos hpos = pos;
    hpos.nPos -= 8;  // Seek back 8 bytes for meta header
    CAutoFile filein(OpenBlockFile(hpos, true), SER_DISK, CLIENT_VERSION);
    if (filein.IsNull()) {
        return error("%s: OpenBlockFile failed for %s", __func__, pos.ToString());
    }

    try {
        CMessageHeader::MessageStartChars blk_start;
        unsigned int blk_size;

        filein >> blk_start >> blk_size;

        if (memcmp(blk_start, message_start, CMessageHeader::MESSAGE_START_SIZE)) {
            return error("%s: Block magic mismatch for %s: %s versus expected %s",
                         __func__,
                         pos.ToString(),
                         HexStr(blk_start, blk_start + CMessageHeader::MESSAGE_START_SIZE),
                         HexStr(message_start, message_start + CMessageHeader::MESSAGE_START_SIZE));
        }

        if (blk_size > MAX_DESER_SIZE) {
            return error("%s: Block data is larger than maximum deserialization size for %s: %s versus %s",
                         __func__,
                         pos.ToString(),
                         blk_size,
                         MAX_DESER_SIZE);
        }

        block.resize(blk_size);  // Zeroing of memory is intentional here
        filein.read((char *)block.data(), blk_size);
    } catch (const std::exception &e) {
        return error("%s: Read from block file failed: %s for %s", __func__, e.what(), pos.ToString());
    }

    return true;
}

bool ReadRawBlockFromDisk(std::vector<uint8_t> &block,
                          const CBlockIndex *pindex,
                          const CMessageHeader::MessageStartChars &message_start) {
    FlatFilePos block_pos;
    {
        LOCK(cs_main);
        block_pos = pindex->GetBlockPos();
    }

    return ReadRawBlockFromDisk(block, block_pos, message_start);
}

CAmount GetBlockSubsidy(int nHeight, const Consensus::Params &consensusParams) {
    CAmount nSubsidy = consensusParams.baseBlockSubsidy;

    if (Params().NetworkIDString() != CBaseChainParams::REGTEST ||
        (Params().NetworkIDString() == CBaseChainParams::REGTEST && gArgs.GetBoolArg("-subsidytest", false))) {
        if (nHeight >= consensusParams.DF8EunosHeight) {
            nSubsidy = consensusParams.newBaseBlockSubsidy;
            const size_t reductions =
                (nHeight - consensusParams.DF8EunosHeight) / consensusParams.emissionReductionPeriod;

            // See if we already have this reduction calculated and return if found.
            if (subsidyReductions.find(reductions) != subsidyReductions.end()) {
                return subsidyReductions[reductions];
            }

            CAmount reductionAmount;
            for (size_t i = reductions; i > 0; --i) {
                reductionAmount = (nSubsidy * consensusParams.emissionReductionAmount) / 100000;
                if (!reductionAmount) {
                    nSubsidy = 0;
                    break;
                }

                nSubsidy -= reductionAmount;
            }

            // Store subsidy.
            subsidyReductions[reductions] = nSubsidy;
        }

        return nSubsidy;
    }

    int halvings = nHeight / consensusParams.nSubsidyHalvingInterval;
    // Force block reward to zero when right shift is undefined.
    if (halvings >= 64) {
        return 0;
    }

    // Subsidy is cut in half every 210,000 blocks which will occur approximately every 4 years.
    nSubsidy >>= halvings;
    return nSubsidy;
}

CoinsViews::CoinsViews(std::string ldb_name, size_t cache_size_bytes, bool in_memory, bool should_wipe)
    : m_dbview(GetDataDir() / ldb_name, cache_size_bytes, in_memory, should_wipe),
      m_catcherview(&m_dbview) {}

void CoinsViews::InitCache() {
    m_cacheview = std::make_unique<CCoinsViewCache>(&m_catcherview);
}

// NOTE: for now m_blockman is set to a global, but this will be changed
// in a future commit.
CChainState::CChainState()
    : m_blockman(g_blockman) {
    // The chainparams default is the fallback for the assumed-valid block, it is
    // disabled (null) on every network by default. The `-assumevalid` command
    // line option overrides it during start-up.
    m_assumed_valid = Params().GetConsensus().defaultAssumeValid;
}

void CChainState::InitCoinsDB(size_t cache_size_bytes, bool in_memory, bool should_wipe, std::string leveldb_name) {
    m_coins_views = std::make_unique<CoinsViews>(leveldb_name, cache_size_bytes, in_memory, should_wipe);
}

void CChainState::InitCoinsCache() {
    assert(m_coins_views != nullptr);
    m_coins_views->InitCache();
}

// Note that though this is marked const, we may end up modifying `m_cached_finished_ibd`, which
// is a performance-related implementation detail. This function must be marked
// `const` so that `CValidationInterface` clients (which are given a `const CChainState*`)
// can call it.
//
bool CChainState::IsInitialBlockDownload() const {
    // Optimization: pre-test latch before taking the lock.
    if (m_cached_finished_ibd.load(std::memory_order_relaxed)) {
        return false;
    }

    if (gArgs.GetBoolArg("-mocknet", false)) {
        return false;
    }

    LOCK(cs_main);
    if (m_cached_finished_ibd.load(std::memory_order_relaxed)) {
        return false;
    }
    if (fImporting || fReindex) {
        return true;
    }
    if (m_chain.Tip() == nullptr) {
        return true;
    }
    if (m_chain.Tip()->nChainWork < nMinimumChainWork) {
        return true;
    }
    // Allow nodes that auto-reset to nBalanceOverflowHeight - 1 to leave IBD even
    // when the reset tip is older than nMaxTipAge (e.g. mainnet height 6,564,034),
    // but only while no higher header is known.
    // Requiring nBalanceOverflowHeight > 1 prevents Regtest genesis (height 0 with
    // default nBalanceOverflowHeight == 1) from prematurely exiting IBD.
    const auto &consensus = Params().GetConsensus();
    const bool atAutoResetTip = consensus.nBalanceOverflowHeight > 1 &&
                                consensus.nBalanceOverflowHeight < std::numeric_limits<int>::max() &&
                                m_chain.Height() == consensus.nBalanceOverflowHeight - 1 &&
                                (!pindexBestHeader || pindexBestHeader->nHeight <= m_chain.Height());
    if (!atAutoResetTip && m_chain.Tip()->GetBlockTime() < (GetTime() - nMaxTipAge)) {
        return true;
    }
    LogPrintf("Leaving InitialBlockDownload (latching to false)\n");
    m_cached_finished_ibd.store(true, std::memory_order_relaxed);
    return false;
}

bool CChainState::IsDisconnectingTip() const {
    return m_disconnectTip;
}

static CBlockIndex *pindexBestForkTip = nullptr, *pindexBestForkBase = nullptr;

BlockMap &BlockIndex() {
    return g_blockman.m_block_index;
}

static void AlertNotify(const std::string &strMessage) {
    uiInterface.NotifyAlertChanged();
#if HAVE_SYSTEM
    std::string strCmd = gArgs.GetArg("-alertnotify", "");
    if (strCmd.empty()) {
        return;
    }

    // Alert text should be plain ascii coming from a trusted source, but to
    // be safe we first strip anything not in safeChars, then add single quotes around
    // the whole string before passing it to the shell:
    std::string singleQuote("'");
    std::string safeStatus = SanitizeString(strMessage);
    safeStatus = singleQuote + safeStatus + singleQuote;
    boost::replace_all(strCmd, "%s", safeStatus);

    std::thread t(runCommand, strCmd);
    t.detach();  // thread runs free
#endif
}

// Returns true if pindex lies on the pre-v4.2.7 legacy chain that lacks
// VERSION_BIT_BALANCE_OVERFLOW at nBalanceOverflowHeight (intentionally
// invalidated by auto-reset).
static bool IsLegacyBalanceOverflowChain(const CBlockIndex *pindex) {
    if (!pindex) {
        return false;
    }
    const auto &consensus = Params().GetConsensus();
    if (consensus.nBalanceOverflowHeight <= 0 ||
        consensus.nBalanceOverflowHeight == std::numeric_limits<int>::max() ||
        pindex->nHeight < consensus.nBalanceOverflowHeight) {
        return false;
    }
    const CBlockIndex *pindexActivation = pindex->GetAncestor(consensus.nBalanceOverflowHeight);
    return pindexActivation != nullptr &&
           (pindexActivation->nVersion & Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW) == 0;
}

static void CheckForkWarningConditions() EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
    AssertLockHeld(cs_main);
    // Before we get past initial download, we cannot reliably alert about forks
    // (we assume we don't get stuck on a fork before finishing our initial sync)
    if (::ChainstateActive().IsInitialBlockDownload()) {
        return;
    }

    // If our best fork is no longer within 1440 blocks (+/- 12 hours if no one mines it)
    // of our head, drop it
    if (pindexBestForkTip && ::ChainActive().Height() - pindexBestForkTip->nHeight >= 1440) {
        pindexBestForkTip = nullptr;
    }

    if (pindexBestForkTip ||
        (pindexBestInvalid && !IsLegacyBalanceOverflowChain(pindexBestInvalid) &&
         pindexBestInvalid->nChainWork >
             ::ChainActive().Tip()->nChainWork + (GetBlockProof(*::ChainActive().Tip()) * 120))) {
        if (!GetfLargeWorkForkFound() && pindexBestForkBase) {
            std::string warning = std::string("'Warning: Large-work fork detected, forking after block ") +
                                  pindexBestForkBase->phashBlock->ToString() + std::string("'");
            AlertNotify(warning);
        }
        if (pindexBestForkTip && pindexBestForkBase) {
            LogPrintf(
                "%s: Warning: Large valid fork found\n  forking the chain at height %d (%s)\n  lasting to height %d "
                "(%s).\nChain state database corruption likely.\n",
                __func__,
                pindexBestForkBase->nHeight,
                pindexBestForkBase->phashBlock->ToString(),
                pindexBestForkTip->nHeight,
                pindexBestForkTip->phashBlock->ToString());
            SetfLargeWorkForkFound(true);
        } else {
            LogPrintf(
                "%s: Warning: Found invalid chain at least ~120 blocks longer than our best chain.\nChain state "
                "database corruption likely.\n",
                __func__);
            SetfLargeWorkInvalidChainFound(true);
        }
    } else {
        SetfLargeWorkForkFound(false);
        SetfLargeWorkInvalidChainFound(false);
    }
}

static void CheckForkWarningConditionsOnNewFork(CBlockIndex *pindexNewForkTip) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
    AssertLockHeld(cs_main);
    // If we are on a fork that is sufficiently large, set a warning flag
    CBlockIndex *pfork = pindexNewForkTip;
    CBlockIndex *plonger = ::ChainActive().Tip();
    while (pfork && pfork != plonger) {
        while (plonger && plonger->nHeight > pfork->nHeight) {
            plonger = plonger->pprev;
        }
        if (pfork == plonger) {
            break;
        }
        pfork = pfork->pprev;
    }

    // We define a condition where we should warn the user about as a fork of at least 144 blocks
    // with a tip within 1440 blocks (+/- 12 hours if no one mines it) of ours
    // We use 144 blocks rather arbitrarily as it represents just under 10% of sustained network
    // hash rate operating on the fork.
    // or a chain that is entirely longer than ours and invalid (note that this should be detected by both)
    // We define it this way because it allows us to only store the highest fork tip (+ base) which meets
    // the 144-block condition and from this always have the most-likely-to-cause-warning fork
    if (pfork && (!pindexBestForkTip || pindexNewForkTip->nHeight > pindexBestForkTip->nHeight) &&
        pindexNewForkTip->nChainWork - pfork->nChainWork > (GetBlockProof(*pfork) * 144) &&
        ::ChainActive().Height() - pindexNewForkTip->nHeight < 1440) {
        pindexBestForkTip = pindexNewForkTip;
        pindexBestForkBase = pfork;
    }

    CheckForkWarningConditions();
}

void static InvalidChainFound(CBlockIndex *pindexNew) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
    if (!IsLegacyBalanceOverflowChain(pindexNew) &&
        (!pindexBestInvalid || pindexNew->nChainWork > pindexBestInvalid->nChainWork)) {
        pindexBestInvalid = pindexNew;
    }

    LogPrintf("%s: invalid block=%s  height=%d  log2_work=%.8g  date=%s\n",
              __func__,
              pindexNew->GetBlockHash().ToString(),
              pindexNew->nHeight,
              log(pindexNew->nChainWork.getdouble()) / log(2.0),
              FormatISO8601DateTime(pindexNew->GetBlockTime()));
    CBlockIndex *tip = ::ChainActive().Tip();
    assert(tip);
    LogPrintf("%s:  current best=%s  height=%d  log2_work=%.8g  date=%s\n",
              __func__,
              tip->GetBlockHash().ToString(),
              ::ChainActive().Height(),
              log(tip->nChainWork.getdouble()) / log(2.0),
              FormatISO8601DateTime(tip->GetBlockTime()));
    CheckForkWarningConditions();
}

void CChainState::InvalidBlockFound(CBlockIndex *pindex, const CValidationState &state) {
    if (state.GetReason() != ValidationInvalidReason::BLOCK_MUTATED) {
        pindex->nStatus |= BLOCK_FAILED_VALID;
        m_blockman.m_failed_blocks.insert(pindex);
        setDirtyBlockIndex.insert(pindex);
        setBlockIndexCandidates.erase(pindex);
        InvalidChainFound(pindex);
    }
}

void UpdateCoins(const CTransaction &tx, CCoinsViewCache &inputs, CTxUndo &txundo, int nHeight) {
    if (IsEVMTx(tx)) {
        return;
    }
    // mark inputs spent
    if (!tx.IsCoinBase()) {
        txundo.vprevout.reserve(tx.vin.size());
        for (const CTxIn &txin : tx.vin) {
            txundo.vprevout.emplace_back();
            bool is_spent = inputs.SpendCoin(txin.prevout, &txundo.vprevout.back());
            assert(is_spent);
        }
    }
    // add outputs
    AddCoins(inputs, tx, nHeight);
}

void UpdateCoins(const CTransaction &tx, CCoinsViewCache &inputs, int nHeight) {
    CTxUndo txundo;
    UpdateCoins(tx, inputs, txundo, nHeight);
}

bool CScriptCheck::operator()() {
    const CScript &scriptSig = ptxTo->vin[nIn].scriptSig;
    const CScriptWitness *witness = &ptxTo->vin[nIn].scriptWitness;
    return VerifyScript(scriptSig,
                        m_tx_out.scriptPubKey,
                        witness,
                        nFlags,
                        CachingTransactionSignatureChecker(ptxTo, nIn, m_tx_out.nValue, cacheStore, *txdata),
                        &error);
}

int GetSpendHeight(const CCoinsViewCache &inputs) {
    LOCK(cs_main);
    CBlockIndex *pindexPrev = LookupBlockIndex(inputs.GetBestBlock());
    return pindexPrev->nHeight + 1;
}

static CuckooCache::cache<uint256, SignatureCacheHasher> scriptExecutionCache;
static uint256 scriptExecutionCacheNonce(GetRandHash());

void InitScriptExecutionCache() {
    // nMaxCacheSize is unsigned. If -maxsigcachesize is set to zero,
    // setup_bytes creates the minimum possible cache (2 elements).
    size_t nMaxCacheSize =
        std::min(std::max((int64_t)0, gArgs.GetArg("-maxsigcachesize", DEFAULT_MAX_SIG_CACHE_SIZE) / 2),
                 MAX_MAX_SIG_CACHE_SIZE) *
        ((size_t)1 << 20);
    size_t nElems = scriptExecutionCache.setup_bytes(nMaxCacheSize);
    LogPrintf("Using %zu MiB out of %zu/2 requested for script execution cache, able to store %zu elements\n",
              (nElems * sizeof(uint256)) >> 20,
              (nMaxCacheSize * 2) >> 20,
              nElems);
}

bool CheckBurnSpend(const CTransaction &tx, const CCoinsViewCache &inputs) {
    Coin coin;
    for (size_t i = 0; i < tx.vin.size(); ++i) {
        if (inputs.GetCoin(tx.vin[i].prevout, coin) && coin.out.scriptPubKey == Params().GetConsensus().burnAddress) {
            return false;
        }
    }

    return true;
}

/**
 * Check whether all inputs of this transaction are valid (no double spends, scripts & sigs, amounts)
 * This does not modify the UTXO set.
 *
 * If pvChecks is not nullptr, script checks are pushed onto it instead of being performed inline. Any
 * script checks which are not necessary (eg due to script execution cache hits) are, obviously,
 * not pushed onto pvChecks/run.
 *
 * Setting cacheSigStore/cacheFullScriptStore to false will remove elements from the corresponding cache
 * which are matched. This is useful for checking blocks where we will likely never need the cache
 * entry again.
 *
 * Note that we may set state.reason to NOT_STANDARD for extra soft-fork flags in flags, block-checking
 * callers should probably reset it to CONSENSUS in such cases.
 *
 * Non-static (and re-declared) in src/test/txvalidationcache_tests.cpp
 */
bool CheckInputs(const CTransaction &tx,
                 CValidationState &state,
                 const CCoinsViewCache &inputs,
                 bool fScriptChecks,
                 unsigned int flags,
                 bool cacheSigStore,
                 bool cacheFullScriptStore,
                 PrecomputedTransactionData &txdata,
                 std::vector<CScriptCheck> *pvChecks) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
    if (!CheckBurnSpend(tx, inputs)) {
        return (state.Invalid(ValidationInvalidReason::CONSENSUS,
                              error("CheckBurnSpend: Trying to spend burnt outputs"),
                              "burnt-output"));
    }

    if (!tx.IsCoinBase() && !IsEVMTx(tx)) {
        if (pvChecks) {
            pvChecks->reserve(tx.vin.size());
        }

        // The first loop above does all the inexpensive checks.
        // Only if ALL inputs pass do we perform expensive ECDSA signature checks.
        // Helps prevent CPU exhaustion attacks.

        // Skip script verification when connecting blocks under the
        // assumevalid block. Assuming the assumevalid block is valid this
        // is safe because block merkle hashes are still computed and checked,
        // Of course, if an assumed valid block is invalid due to false scriptSigs
        // this optimization would allow an invalid chain to be accepted.
        if (fScriptChecks) {
            // First check if script executions have been cached with the same
            // flags. Note that this assumes that the inputs provided are
            // correct (ie that the transaction hash which is in tx's prevouts
            // properly commits to the scriptPubKey in the inputs view of that
            // transaction).
            uint256 hashCacheEntry;
            // We only use the first 19 bytes of nonce to avoid a second SHA
            // round - giving us 19 + 32 + 4 = 55 bytes (+ 8 + 1 = 64)
            static_assert(55 - sizeof(flags) - 32 >= 128 / 8,
                          "Want at least 128 bits of nonce for script execution cache");
            CSHA256()
                .Write(scriptExecutionCacheNonce.begin(), 55 - sizeof(flags) - 32)
                .Write(tx.GetWitnessHash().begin(), 32)
                .Write((unsigned char *)&flags, sizeof(flags))
                .Finalize(hashCacheEntry.begin());
            AssertLockHeld(cs_main);  // TODO: Remove this requirement by making CuckooCache not require external locks
            if (scriptExecutionCache.contains(hashCacheEntry, !cacheFullScriptStore)) {
                return true;
            }

            for (unsigned int i = 0; i < tx.vin.size(); i++) {
                const COutPoint &prevout = tx.vin[i].prevout;
                const Coin &coin = inputs.AccessCoin(prevout);
                assert(!coin.IsSpent());

                // We very carefully only pass in things to CScriptCheck which
                // are clearly committed to by tx' witness hash. This provides
                // a sanity check that our caching is not introducing consensus
                // failures through additional data in, eg, the coins being
                // spent being checked as a part of CScriptCheck.

                // Verify signature
                CScriptCheck check(coin.out, tx, i, flags, cacheSigStore, &txdata);
                if (pvChecks) {
                    pvChecks->push_back(CScriptCheck());
                    check.swap(pvChecks->back());
                } else if (!check()) {
                    if (flags & STANDARD_NOT_MANDATORY_VERIFY_FLAGS) {
                        // Check whether the failure was caused by a
                        // non-mandatory script verification check, such as
                        // non-standard DER encodings or non-null dummy
                        // arguments; if so, ensure we return NOT_STANDARD
                        // instead of CONSENSUS to avoid downstream users
                        // splitting the network between upgraded and
                        // non-upgraded nodes by banning CONSENSUS-failing
                        // data providers.
                        CScriptCheck check2(
                            coin.out, tx, i, flags & ~STANDARD_NOT_MANDATORY_VERIFY_FLAGS, cacheSigStore, &txdata);
                        if (check2()) {
                            return state.Invalid(ValidationInvalidReason::TX_NOT_STANDARD,
                                                 false,
                                                 strprintf("non-mandatory-script-verify-flag (%s)",
                                                           ScriptErrorString(check.GetScriptError())));
                        }
                    }
                    // MANDATORY flag failures correspond to
                    // ValidationInvalidReason::CONSENSUS. Because CONSENSUS
                    // failures are the most serious case of validation
                    // failures, we may need to consider using
                    // RECENT_CONSENSUS_CHANGE for any script failure that
                    // could be due to non-upgraded nodes which we may want to
                    // support, to avoid splitting the network (but this
                    // depends on the details of how net_processing handles
                    // such errors).
                    return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                         false,
                                         strprintf("mandatory-script-verify-flag-failed (%s)",
                                                   ScriptErrorString(check.GetScriptError())));
                }
            }

            if (cacheFullScriptStore && !pvChecks) {
                // We executed all of the provided scripts, and were told to
                // cache the result. Do so now.
                scriptExecutionCache.insert(hashCacheEntry);
            }
        }
    }

    return true;
}

static bool UndoWriteToDisk(const CBlockUndo &blockundo,
                            FlatFilePos &pos,
                            const uint256 &hashBlock,
                            const CMessageHeader::MessageStartChars &messageStart) {
    // Open history file to append
    CAutoFile fileout(OpenUndoFile(pos), SER_DISK, CLIENT_VERSION);
    if (fileout.IsNull()) {
        return error("%s: OpenUndoFile failed", __func__);
    }

    // Write index header
    unsigned int nSize = GetSerializeSize(blockundo, fileout.GetVersion());
    fileout << messageStart << nSize;

    // Write undo data
    long fileOutPos = ftell(fileout.Get());
    if (fileOutPos < 0) {
        return error("%s: ftell failed", __func__);
    }
    pos.nPos = (unsigned int)fileOutPos;
    fileout << blockundo;

    // calculate & write checksum
    CHashWriter hasher(SER_GETHASH, PROTOCOL_VERSION);
    hasher << hashBlock;
    hasher << blockundo;
    fileout << hasher.GetHash();

    return true;
}

bool UndoReadFromDisk(CBlockUndo &blockundo, const CBlockIndex *pindex) {
    FlatFilePos pos = pindex->GetUndoPos();
    if (pos.IsNull()) {
        return error("%s: no undo data available", __func__);
    }

    // Open history file to read
    CAutoFile filein(OpenUndoFile(pos, true), SER_DISK, CLIENT_VERSION);
    if (filein.IsNull()) {
        return error("%s: OpenUndoFile failed", __func__);
    }

    // Read block
    uint256 hashChecksum;
    CHashVerifier<CAutoFile> verifier(&filein);  // We need a CHashVerifier as reserializing may lose data
    try {
        verifier << pindex->pprev->GetBlockHash();
        verifier >> blockundo;
        filein >> hashChecksum;
    } catch (const std::exception &e) {
        return error("%s: Deserialize or I/O error - %s", __func__, e.what());
    }

    // Verify checksum
    if (hashChecksum != verifier.GetHash()) {
        return error("%s: Checksum mismatch", __func__);
    }

    return true;
}

/** Abort with a message */
static bool AbortNode(const std::string &strMessage, const std::string &userMessage = "", unsigned int prefix = 0) {
    SetMiscWarning(strMessage);
    LogPrintf("*** %s\n", strMessage);
    if (!userMessage.empty()) {
        uiInterface.ThreadSafeMessageBox(userMessage, "", CClientUIInterface::MSG_ERROR | prefix);
    } else {
        uiInterface.ThreadSafeMessageBox(
            _("Error: A fatal internal error occurred, see debug.log for details").translated,
            "",
            CClientUIInterface::MSG_ERROR | CClientUIInterface::MSG_NOPREFIX);
    }
    StartShutdown();
    return false;
}

static bool AbortNode(CValidationState &state,
                      const std::string &strMessage,
                      const std::string &userMessage = "",
                      unsigned int prefix = 0) {
    AbortNode(strMessage, userMessage, prefix);
    return state.Error(strMessage);
}

/**
 * Restore the UTXO in a Coin at a given COutPoint
 * @param undo The Coin to be restored.
 * @param view The coins view to which to apply the changes.
 * @param out The out point that corresponds to the tx input.
 * @return A DisconnectResult as an int
 */
int ApplyTxInUndo(Coin &&undo, CCoinsViewCache &view, const COutPoint &out) {
    bool fClean = true;

    if (view.HaveCoin(out)) {
        fClean = false;  // overwriting transaction output
    }

    if (undo.nHeight == 0) {
        // Missing undo metadata (height and coinbase). Older versions included this
        // information only in undo records for the last spend of a transactions'
        // outputs. This implies that it must be present for some other output of the same tx.
        const Coin &alternate = AccessByTxid(view, out.hash);
        if (!alternate.IsSpent()) {
            undo.nHeight = alternate.nHeight;
            undo.fCoinBase = alternate.fCoinBase;
        } else {
            return DISCONNECT_FAILED;  // adding output for transaction without known metadata
        }
    }
    // The potential_overwrite parameter to AddCoin is only allowed to be false if we know for
    // sure that the coin did not already exist in the cache. As we have queried for that above
    // using HaveCoin, we don't need to guess. When fClean is false, a coin already existed and
    // it is an overwrite.
    view.AddCoin(out, std::move(undo), !fClean);

    return fClean ? DISCONNECT_OK : DISCONNECT_UNCLEAN;
}

static bool GetCreationTransactions(const CBlock &block,
                                    const uint32_t id,
                                    const CAmount multiplier,
                                    uint256 &tokenCreationTx,
                                    std::vector<uint256> &poolCreationTx) {
    bool opcodes{false};
    std::vector<unsigned char> metadata;
    uint32_t type;
    uint32_t metaId;
    int32_t metaMultiplier;

    for (const auto &tx : block.vtx) {
        if (ParseScriptByMarker(tx->vout[0].scriptPubKey, DfTokenSplitMarker, metadata, opcodes)) {
            try {
                CDataStream ss(metadata, SER_NETWORK, PROTOCOL_VERSION);
                ss >> type;
                ss >> metaId;
                ss >> metaMultiplier;

                if (id == metaId && multiplier == metaMultiplier) {
                    if (type == 0) {
                        tokenCreationTx = tx->GetHash();
                    } else if (type > 0) {
                        poolCreationTx.push_back(tx->GetHash());
                    }
                }
            } catch (const std::ios_base::failure &) {
                LogPrintf("Failed to read ID and multiplier from token split coinbase TXs. TX: %s\n",
                          tx->GetHash().ToString());
            }
        }
    }

    if (tokenCreationTx == uint256{}) {
        LogPrintf("%s: Token split failed. Coinbase TX for new token not found.\n", __func__);
        return false;
    }

    return true;
}

/** Undo the effects of this block (with given index) on the UTXO set represented by coins.
 *  When FAILED is returned, view is left in an indeterminate state. */
DisconnectResult CChainState::DisconnectBlock(const CBlock &block,
                                              const CBlockIndex *pindex,
                                              CCoinsViewCache &view,
                                              CCustomCSView &mnview,
                                              std::vector<CAnchorConfirmMessage> &disconnectedAnchorConfirms) {
    AssertLockHeld(cs_main);

    // The genesis block is never disconnected, so every disconnected block must have a
    // predecessor. Guard against a corrupted block index instead of dereferencing a null pointer.
    if (pindex == nullptr || pindex->pprev == nullptr) {
        error("%s: block %s has no predecessor", __func__, pindex ? pindex->GetBlockHash().ToString() : "(null)");
        return DISCONNECT_FAILED;
    }

    bool fClean = true;

    CBlockUndo blockUndo;
    if (!UndoReadFromDisk(blockUndo, pindex)) {
        error("%s: failure reading undo data", __func__);
        return DISCONNECT_FAILED;
    }

    if (blockUndo.vtxundo.size() + 1 != block.vtx.size()) {
        error("%s: block and undo data inconsistent", __func__);
        return DISCONNECT_FAILED;
    }

    if (mnview.GetLastHeight() != pindex->nHeight) {
        error("%s: mnview: wrong last processed block hash (view: %d, current: %d)",
              __func__,
              mnview.GetLastHeight(),
              pindex->nHeight);
        return DISCONNECT_FAILED;
    }

    // special case: possible undo (first) of custom 'complex changes' for the whole block (expired orders and/or
    // prices)
    mnview.OnUndoTx(uint256(), static_cast<uint32_t>(pindex->nHeight));                       // undo for "zero hash"
    mnview.OnUndoTx(uint256S(std::string(64, '1')), static_cast<uint32_t>(pindex->nHeight));  // undo for "one hash"

    auto consensus = Params().GetConsensus();
    // Undo community balance increments
    ReverseGeneralCoinbaseTx(mnview, pindex->nHeight, consensus);

    CKeyID minterKey;
    std::optional<uint256> nodeId;

    if (!fIsFakeNet) {
        minterKey = pindex->minterKey();

        // Get node id and node now from mnview before undo
        nodeId = mnview.GetMasternodeIdByOperator(minterKey);
        assert(nodeId);
    }

    std::vector<AccountHistoryKey> eraseBurnEntries;

    // undo transactions in reverse order
    for (int i = block.vtx.size() - 1; i >= 0; i--) {
        const CTransaction &tx = *(block.vtx[i]);
        uint256 hash = tx.GetHash();
        bool is_coinbase = tx.IsCoinBase();

        if (is_coinbase) {
            std::vector<unsigned char> metadata;
            if (IsAnchorRewardTxPlus(tx, metadata)) {
                LogPrint(BCLog::ANCHORING,
                         "%s: disconnecting finalization tx: %s block: %d\n",
                         __func__,
                         tx.GetHash().GetHex(),
                         pindex->nHeight);
                CDataStream ss(metadata, SER_NETWORK, PROTOCOL_VERSION);
                CAnchorFinalizationMessagePlus finMsg;
                ss >> finMsg;

                LogPrint(BCLog::ANCHORING, "%s: Add community balance %d\n", __func__, tx.GetValueOut());
                mnview.AddCommunityBalance(CommunityAccountType::AnchorReward, tx.GetValueOut());
                mnview.RemoveRewardForAnchor(finMsg.btcTxHash);
                mnview.EraseAnchorConfirmData(finMsg.btcTxHash);

                CAnchorConfirmMessage message(static_cast<CAnchorConfirmDataPlus &>(finMsg));
                for (auto &&sig : finMsg.sigs) {
                    message.signature = sig;
                    disconnectedAnchorConfirms.push_back(message);
                }

                LogPrint(BCLog::ANCHORING,
                         "%s: disconnected finalization tx: %s block: %d\n",
                         __func__,
                         tx.GetHash().GetHex(),
                         pindex->nHeight);
            } else if (IsAnchorRewardTx(tx, metadata)) {
                LogPrint(BCLog::ANCHORING,
                         "%s: disconnecting finalization tx: %s block: %d\n",
                         __func__,
                         tx.GetHash().GetHex(),
                         pindex->nHeight);
                CDataStream ss(metadata, SER_NETWORK, PROTOCOL_VERSION);
                CAnchorFinalizationMessage finMsg;
                ss >> finMsg;

                mnview.SetTeam(finMsg.currentTeam);

                if (pindex->nHeight >= Params().GetConsensus().DF1AMKHeight) {
                    mnview.AddCommunityBalance(CommunityAccountType::AnchorReward,
                                               tx.GetValueOut());  // or just 'Set..'
                    LogPrint(
                        BCLog::ANCHORING, "%s: post AMK logic, add community balance %d\n", __func__, tx.GetValueOut());
                } else {  // pre-AMK logic:
                    assert(mnview.GetFoundationsDebt() >= tx.GetValueOut());
                    mnview.SetFoundationsDebt(mnview.GetFoundationsDebt() - tx.GetValueOut());
                }
                mnview.RemoveRewardForAnchor(finMsg.btcTxHash);
                mnview.EraseAnchorConfirmData(finMsg.btcTxHash);

                LogPrint(BCLog::ANCHORING,
                         "%s: disconnected finalization tx: %s block: %d\n",
                         __func__,
                         tx.GetHash().GetHex(),
                         pindex->nHeight);
            }
        }

        // Check that all outputs are available and match the outputs in the block itself
        // exactly.
        for (size_t o = 0; o < tx.vout.size(); o++) {
            if (!tx.vout[o].scriptPubKey.IsUnspendable()) {
                COutPoint out(hash, o);
                Coin coin;
                bool is_spent = view.SpendCoin(out, &coin);
                if (!is_spent || tx.vout[o] != coin.out || pindex->nHeight != coin.nHeight ||
                    is_coinbase != coin.fCoinBase) {
                    fClean = false;  // transaction output mismatch
                }

                // Check for burn outputs
                if (tx.vout[o].scriptPubKey == consensus.burnAddress) {
                    eraseBurnEntries.push_back(
                        {tx.vout[o].scriptPubKey, static_cast<uint32_t>(pindex->nHeight), static_cast<uint32_t>(i)});
                }
            }
        }

        // restore inputs
        TBytes dummy;
        if (i > 0 && !IsAnchorRewardTx(tx, dummy) && !IsAnchorRewardTxPlus(tx, dummy) && !IsTokenSplitTx(tx, dummy) &&
            !IsEVMTx(tx)) {  // not coinbases or EVM TX
            CTxUndo &txundo = blockUndo.vtxundo[i - 1];
            if (txundo.vprevout.size() != tx.vin.size()) {
                error("%s: transaction and undo data inconsistent", __func__);
                return DISCONNECT_FAILED;
            }
            for (unsigned int j = tx.vin.size(); j-- > 0;) {
                const COutPoint &out = tx.vin[j].prevout;
                int res = ApplyTxInUndo(std::move(txundo.vprevout[j]), view, out);
                if (res == DISCONNECT_FAILED) {
                    return DISCONNECT_FAILED;
                }
                fClean = fClean && res != DISCONNECT_UNCLEAN;
            }
            // At this point, all of txundo.vprevout should have been moved out.
        }

        // process transactions revert for masternodes
        mnview.OnUndoTx(tx.GetHash(), (uint32_t)pindex->nHeight);
    }

    // one time downgrade to revert CInterestRateV2 structure
    if (pindex->nHeight == consensus.DF14FortCanningHillHeight) {
        auto time = GetTimeMillis();
        LogPrintf("Interest rate reverting ...\n");
        mnview.RevertInterestRateToV1();
        LogPrint(BCLog::BENCH, "    - Interest rate reverting took: %dms\n", GetTimeMillis() - time);
    }

    // one time downgrade to revert CInterestRateV3 structure
    if (pindex->nHeight == consensus.DF18FortCanningGreatWorldHeight) {
        auto time = GetTimeMillis();
        LogPrintf("Interest rate reverting ...\n");
        mnview.RevertInterestRateToV2();
        LogPrint(BCLog::BENCH, "    - Interest rate reverting took: %dms\n", GetTimeMillis() - time);
    }

    mnview.GetHistoryWriters().EraseHistory(pindex->nHeight, eraseBurnEntries);

    // move best block pointer to prevout block
    view.SetBestBlock(pindex->pprev->GetBlockHash());

    if (!fIsFakeNet) {
        mnview.DecrementMintedBy(*nodeId);
        if (pindex->nHeight >= consensus.DF10EunosPayaHeight) {
            mnview.EraseSubNodesLastBlockTime(*nodeId, static_cast<uint32_t>(pindex->nHeight));
        } else {
            mnview.EraseMasternodeLastBlockTime(*nodeId, static_cast<uint32_t>(pindex->nHeight));
        }
    }
    auto prevHeight = pindex->pprev->nHeight;

    mnview.SetLastHeight(prevHeight);

    return fClean ? DISCONNECT_OK : DISCONNECT_UNCLEAN;
}

void static FlushBlockFile(bool fFinalize = false) {
    LOCK(cs_LastBlockFile);

    FlatFilePos block_pos_old(nLastBlockFile, vinfoBlockFile[nLastBlockFile].nSize);
    FlatFilePos undo_pos_old(nLastBlockFile, vinfoBlockFile[nLastBlockFile].nUndoSize);

    bool status = true;
    status &= BlockFileSeq().Flush(block_pos_old, fFinalize);
    status &= UndoFileSeq().Flush(undo_pos_old, fFinalize);
    if (!status) {
        AbortNode("Flushing block file to disk failed. This is likely the result of an I/O error.");
    }
}

static bool FindUndoPos(CValidationState &state, int nFile, FlatFilePos &pos, unsigned int nAddSize);

static bool WriteUndoDataForBlock(const CBlockUndo &blockundo,
                                  CValidationState &state,
                                  CBlockIndex *pindex,
                                  const CChainParams &chainparams) {
    // Write undo information to disk
    if (pindex->GetUndoPos().IsNull()) {
        FlatFilePos _pos;
        if (!FindUndoPos(state, pindex->nFile, _pos, ::GetSerializeSize(blockundo, CLIENT_VERSION) + 40)) {
            return error("%s: FindUndoPos failed", __func__);
        }
        if (!UndoWriteToDisk(blockundo, _pos, pindex->pprev->GetBlockHash(), chainparams.MessageStart())) {
            return AbortNode(state, "Failed to write undo data");
        }

        // update nUndoPos in block index
        pindex->nUndoPos = _pos.nPos;
        pindex->nStatus |= BLOCK_HAVE_UNDO;
        setDirtyBlockIndex.insert(pindex);
    }

    return true;
}

static const unsigned int SCRIPT_CHECK_BATCH_SIZE = 128;

std::unique_ptr<CScriptCheckQueue> g_script_check_queue;

CScriptCheckQueue::CScriptCheckQueue(int worker_threads)
    : m_queue(std::make_unique<CCheckQueue<CScriptCheck>>(SCRIPT_CHECK_BATCH_SIZE)) {
    if (worker_threads > 0) {
        m_queue->StartWorkerThreads(worker_threads);
    }
}

CScriptCheckQueue::~CScriptCheckQueue() = default;

CCheckQueue<CScriptCheck>& CScriptCheckQueue::GetQueue() {
    return *m_queue;
}

bool CScriptCheckQueue::HasThreads() const {
    return m_queue->HasThreads();
}

bool UseParallelScriptChecks(bool fScriptChecks) {
    return fScriptChecks && g_parallel_script_checks && g_script_check_queue && g_script_check_queue->HasThreads();
}

VersionBitsCache versionbitscache GUARDED_BY(cs_main);

int32_t ComputeBlockVersion(const CBlockIndex *pindexPrev, const Consensus::Params &params) {
    LOCK(cs_main);
    int32_t nVersion = VERSIONBITS_TOP_BITS;

    for (int i = 0; i < (int)Consensus::MAX_VERSION_BITS_DEPLOYMENTS; i++) {
        ThresholdState state =
            VersionBitsState(pindexPrev, params, static_cast<Consensus::DeploymentPos>(i), versionbitscache);
        if (state == ThresholdState::LOCKED_IN || state == ThresholdState::STARTED) {
            nVersion |= VersionBitsMask(params, static_cast<Consensus::DeploymentPos>(i));
        }
    }

    // From the masternode version gate height on, every block has to signal the
    // balance overflow fix via VERSION_BIT_BALANCE_OVERFLOW. Expect that bit here
    // as well, otherwise the version of such blocks is reported as unexpected and
    // the unknown versionbit warning is raised.
    const int nHeight = pindexPrev ? pindexPrev->nHeight + 1 : 0;
    if (nHeight >= params.nMNVersionGateHeight) {
        nVersion |= Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW;
    }

    return nVersion;
}

WarningBitsConditionChecker::WarningBitsConditionChecker(const CChainParams &chainParams, int bitIn)
    : bit(bitIn),
      period(2016),
      threshold(1815) {
    if (chainParams.NetworkIDString() == CBaseChainParams::REGTEST) {
        period = chainParams.GetConsensus().nMinerConfirmationWindow;
        threshold = chainParams.GetConsensus().nRuleChangeActivationThreshold;
    }
}

bool WarningBitsConditionChecker::Condition(const CBlockIndex *pindex, const Consensus::Params &params) const {
    return pindex->nHeight >= params.MinBIP9WarningHeight &&
           ((pindex->nVersion & VERSIONBITS_TOP_MASK) == VERSIONBITS_TOP_BITS) &&
           ((pindex->nVersion >> bit) & 1) != 0 && ((ComputeBlockVersion(pindex->pprev, params) >> bit) & 1) == 0;
}

static ThresholdConditionCache warningcache[VERSIONBITS_NUM_BITS] GUARDED_BY(cs_main);

// 0.13.0 was shipped with a segwit deployment defined for testnet, but not for
// mainnet. We no longer need to support disabling the segwit deployment
// except for testing purposes, due to limitations of the functional test
// environment. See test/functional/p2p-segwit.py.
static bool IsScriptWitnessEnabled(const Consensus::Params &params) {
    return params.SegwitHeight != std::numeric_limits<int>::max();
}

unsigned int GetBlockScriptFlags(const CBlockIndex *pindex, const Consensus::Params &consensusparams)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
    AssertLockHeld(cs_main);

    unsigned int flags = SCRIPT_VERIFY_NONE;

    // BIP16 didn't become active until Apr 1 2012 (on mainnet, and
    // retroactively applied to testnet)
    // However, only one historical block violated the P2SH rules (on both
    // mainnet and testnet), so for simplicity, always leave P2SH
    // on except for the one violating block.
    if (consensusparams.BIP16Exception.IsNull() ||  // no bip16 exception on this chain
        pindex->phashBlock == nullptr ||            // this is a new candidate block, eg from TestBlockValidity()
        *pindex->phashBlock != consensusparams.BIP16Exception)  // this block isn't the historical exception
    {
        flags |= SCRIPT_VERIFY_P2SH;
    }

    // Enforce WITNESS rules whenever P2SH is in effect (and the segwit
    // deployment is defined).
    if (flags & SCRIPT_VERIFY_P2SH && IsScriptWitnessEnabled(consensusparams)) {
        flags |= SCRIPT_VERIFY_WITNESS;
    }

    // Start enforcing the DERSIG (BIP66) rule
    if (pindex->nHeight >= consensusparams.BIP66Height) {
        flags |= SCRIPT_VERIFY_DERSIG;
    }

    // Start enforcing CHECKLOCKTIMEVERIFY (BIP65) rule
    if (pindex->nHeight >= consensusparams.BIP65Height) {
        flags |= SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
    }

    // Start enforcing BIP112 (CHECKSEQUENCEVERIFY)
    if (pindex->nHeight >= consensusparams.CSVHeight) {
        flags |= SCRIPT_VERIFY_CHECKSEQUENCEVERIFY;
    }

    // Start enforcing BIP147 NULLDUMMY (activated simultaneously with segwit)
    if (IsWitnessEnabled(pindex->pprev, consensusparams)) {
        flags |= SCRIPT_VERIFY_NULLDUMMY;
    }

    // Start enforcing DF25 DVM SIGHASH_FORKID (0x40) with DF25_FORK_ID domain separation
    if (Consensus::IsDF25Active(static_cast<uint32_t>(pindex->nHeight), consensusparams)) {
        flags |= SCRIPT_VERIFY_DF25_FORKID;
    }

    return flags;
}

Res ApplyGeneralCoinbaseTx(CCustomCSView &mnview,
                           const CTransaction &tx,
                           int height,
                           CAmount nFees,
                           const Consensus::Params &consensus) {
    const TAmounts cbValues = tx.GetValuesOut();
    CAmount blockReward = GetBlockSubsidy(height, consensus);
    if (cbValues.size() != 1 || cbValues.begin()->first != DCT_ID{0}) {
        return Res::ErrDbg("bad-cb-wrong-tokens", "coinbase should pay only Defi coins");
    }

    if (height >= consensus.DF1AMKHeight) {
        CAmount foundationReward{0};
        if (height >= consensus.DF20GrandCentralHeight) {
            // no foundation utxo reward check anymore
        } else if (height >= consensus.DF8EunosHeight) {
            foundationReward = CalculateCoinbaseReward(blockReward, consensus.dist.community);
        } else if (!consensus.foundationShareScript.empty() && consensus.foundationShareDFIP1) {
            foundationReward = blockReward * consensus.foundationShareDFIP1 / COIN;
        }

        if (foundationReward) {
            bool foundationsRewardfound = false;
            for (auto &txout : tx.vout) {
                if (txout.scriptPubKey == consensus.foundationShareScript) {
                    if (txout.nValue < foundationReward) {
                        return Res::ErrDbg("bad-cb-foundation-reward",
                                           "coinbase doesn't pay proper foundation reward! (actual=%d vs expected=%d",
                                           txout.nValue,
                                           foundationReward);
                    }

                    foundationsRewardfound = true;
                    break;
                }
            }

            if (!foundationsRewardfound) {
                return Res::ErrDbg("bad-cb-foundation-reward", "coinbase doesn't pay foundation reward!");
            }
        }

        // count and subtract for non-UTXO community rewards
        CAmount nonUtxoTotal = 0;
        if (height >= consensus.DF8EunosHeight) {
            CAmount subsidy;
            for (const auto &kv : consensus.blockTokenRewards) {
                if (kv.first == CommunityAccountType::CommunityDevFunds) {
                    if (height < consensus.DF20GrandCentralHeight) {
                        continue;
                    }
                }

                subsidy = CalculateCoinbaseReward(blockReward, kv.second);

                Res res = Res::Ok();

                // Loan below FC and Options are unused and all go to Unallocated (burnt) pot.
                if ((height < consensus.DF11FortCanningHeight && kv.first == CommunityAccountType::Loan) ||
                    (height < consensus.DF20GrandCentralHeight && kv.first == CommunityAccountType::Options)) {
                    res = mnview.AddCommunityBalance(CommunityAccountType::Unallocated, subsidy);
                    if (res) {
                        LogPrint(BCLog::ACCOUNTCHANGE,
                                 "AccountChange: hash=%s fund=%s change=%s\n",
                                 tx.GetHash().ToString(),
                                 GetCommunityAccountName(CommunityAccountType::Unallocated),
                                 (CBalances{{{{0}, subsidy}}}.ToString()));
                    }
                } else {
                    if (height >= consensus.DF20GrandCentralHeight) {
                        const auto attributes = mnview.GetAttributesConst();

                        if (kv.first == CommunityAccountType::CommunityDevFunds) {
                            CDataStructureV0 enabledKey{
                                AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovernanceEnabled};

                            if (!attributes->GetValue(enabledKey, false)) {
                                res = mnview.AddBalance(consensus.foundationShareScript, {DCT_ID{0}, subsidy});
                                LogPrint(BCLog::ACCOUNTCHANGE,
                                         "AccountChange: hash=%s fund=%s change=%s\n",
                                         tx.GetHash().ToString(),
                                         ScriptToString(consensus.foundationShareScript),
                                         (CBalances{{{{0}, subsidy}}}.ToString()));
                                nonUtxoTotal += subsidy;

                                continue;
                            }
                        } else if (kv.first == CommunityAccountType::Unallocated ||
                                   kv.first == CommunityAccountType::Options) {
                            CDataStructureV0 enabledKey{
                                AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EmissionUnusedFund};

                            if (attributes->GetValue(enabledKey, false)) {
                                res = mnview.AddBalance(consensus.unusedEmission, {DCT_ID{0}, subsidy});
                                if (res) {
                                    LogPrint(BCLog::ACCOUNTCHANGE,
                                             "AccountChange: hash=%s fund=%s change=%s\n",
                                             tx.GetHash().ToString(),
                                             ScriptToString(consensus.unusedEmission),
                                             (CBalances{{{{0}, subsidy}}}.ToString()));
                                }
                            } else {
                                // Previous behaviour was for Options and Unallocated to go to Unallocated
                                res = mnview.AddCommunityBalance(CommunityAccountType::Unallocated, subsidy);
                                if (res) {
                                    LogPrint(BCLog::ACCOUNTCHANGE,
                                             "AccountChange: hash=%s fund=%s change=%s\n",
                                             tx.GetHash().ToString(),
                                             GetCommunityAccountName(CommunityAccountType::Unallocated),
                                             (CBalances{{{{0}, subsidy}}}.ToString()));
                                }
                            }

                            nonUtxoTotal += subsidy;

                            continue;
                        }
                    }

                    res = mnview.AddCommunityBalance(kv.first, subsidy);
                    if (res) {
                        LogPrint(BCLog::ACCOUNTCHANGE,
                                 "AccountChange: hash=%s fund=%s change=%s\n",
                                 tx.GetHash().ToString(),
                                 GetCommunityAccountName(kv.first),
                                 (CBalances{{{{0}, subsidy}}}.ToString()));
                    }
                }

                if (!res.ok) {
                    return Res::ErrDbg("bad-cb-community-rewards",
                                       "Cannot take non-UTXO community share from coinbase");
                }

                nonUtxoTotal += subsidy;
            }
        } else {
            for (const auto &kv : consensus.blockTokenRewardsLegacy) {
                CAmount subsidy = blockReward * kv.second / COIN;
                Res res = mnview.AddCommunityBalance(kv.first, subsidy);
                if (!res.ok) {
                    return Res::ErrDbg("bad-cb-community-rewards", "can't take non-UTXO community share from coinbase");
                } else {
                    LogPrint(BCLog::ACCOUNTCHANGE,
                             "AccountChange: hash=%s fund=%s change=%s\n",
                             tx.GetHash().ToString(),
                             GetCommunityAccountName(kv.first),
                             (CBalances{{{{0}, subsidy}}}.ToString()));
                }
                nonUtxoTotal += subsidy;
            }
        }

        blockReward -= nonUtxoTotal;
    }

    // pre-AMK logic, compatible after prev blockReward mod:
    if (cbValues.at(DCT_ID{0}) > blockReward + nFees) {
        return Res::ErrDbg("bad-cb-amount",
                           "coinbase pays too much (actual=%d vs limit=%d)",
                           cbValues.at(DCT_ID{0}),
                           blockReward + nFees);
    }

    return Res::Ok();
}

void ReverseGeneralCoinbaseTx(CCustomCSView &mnview, int height, const Consensus::Params &consensus) {
    CAmount blockReward = GetBlockSubsidy(height, Params().GetConsensus());

    if (height >= Params().GetConsensus().DF1AMKHeight) {
        if (height >= Params().GetConsensus().DF8EunosHeight) {
            for (const auto &kv : Params().GetConsensus().blockTokenRewards) {
                if (kv.first == CommunityAccountType::CommunityDevFunds) {
                    if (height < Params().GetConsensus().DF20GrandCentralHeight) {
                        continue;
                    }
                }

                CAmount subsidy = CalculateCoinbaseReward(blockReward, kv.second);

                // Remove Loan and Options balances from Unallocated
                if ((height < Params().GetConsensus().DF11FortCanningHeight &&
                     kv.first == CommunityAccountType::Loan) ||
                    (height < consensus.DF20GrandCentralHeight && kv.first == CommunityAccountType::Options)) {
                    mnview.SubCommunityBalance(CommunityAccountType::Unallocated, subsidy);
                } else {
                    if (height >= consensus.DF20GrandCentralHeight) {
                        const auto attributes = mnview.GetAttributesConst();

                        if (kv.first == CommunityAccountType::CommunityDevFunds) {
                            CDataStructureV0 enabledKey{
                                AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovernanceEnabled};

                            if (!attributes->GetValue(enabledKey, false)) {
                                if (auto res = mnview.SubBalance(consensus.foundationShareScript, {DCT_ID{0}, subsidy}); !res) {
                                    LogPrintf("%s: SubBalance failed for foundationShareScript: %s\n", __func__, res.msg);
                                }

                                continue;
                            }
                        } else if (kv.first == CommunityAccountType::Unallocated ||
                                   kv.first == CommunityAccountType::Options) {
                            CDataStructureV0 enabledKey{
                                AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EmissionUnusedFund};

                            if (attributes->GetValue(enabledKey, false)) {
                                if (auto res = mnview.SubBalance(consensus.unusedEmission, {DCT_ID{0}, subsidy}); !res) {
                                    LogPrintf("%s: SubBalance failed for unusedEmission: %s\n", __func__, res.msg);
                                }
                            } else {
                                mnview.SubCommunityBalance(CommunityAccountType::Unallocated, subsidy);
                            }

                            continue;
                        }
                    }

                    mnview.SubCommunityBalance(kv.first, subsidy);
                }
            }
        } else {
            for (const auto &kv : Params().GetConsensus().blockTokenRewardsLegacy) {
                CAmount subsidy = blockReward * kv.second / COIN;
                mnview.SubCommunityBalance(kv.first, subsidy);
            }
        }
    }
}

static int64_t nTimeCheck = 0;
static int64_t nTimeForks = 0;
static int64_t nTimeVerify = 0;
static int64_t nTimeConnect = 0;
static int64_t nTimeIndex = 0;
static int64_t nTimeCallbacks = 0;
static int64_t nTimeTotal = 0;
static int64_t nBlocksTotal = 0;

// Holds position for burn TXs appended to block in burn history
std::vector<CTransactionRef>::size_type nPhantomBurnTx{};
static uint32_t nPhantomAccTx{};

std::map<CScript, CBalances> mapBurnAmounts;

uint32_t GetNextAccPosition() {
    return nPhantomAccTx--;
}

bool StopOrInterruptConnect(const CBlockIndex *pIndex, CValidationState &state) {
    if (!fInterrupt) {
        return false;
    }

    const auto checkMatch = [](const CBlockIndex *index, const int height, const std::string &hash) {
        return height == index->nHeight || (!hash.empty() && hash == index->phashBlock->ToString());
    };

    if (checkMatch(pIndex, fInterruptBlockHeight, fInterruptBlockHash)) {
        state.Invalid(
            ValidationInvalidReason::CONSENSUS, error("%s: user interrupt", __func__), "user-interrupt-request");
        return true;
    }

    return false;
}

static void LogApplyCustomTx(TransactionContext &txCtx, const int64_t start) {
    const auto &tx = txCtx.GetTransaction();
    const auto txType = txCtx.GetTxType();

    // Only log once for one of the following categories. Log BENCH first for consistent formatting.
    if (LogAcceptCategory(BCLog::BENCH)) {
        std::vector<unsigned char> metadata;
        LogPrint(BCLog::BENCH,
                 "    - ApplyCustomTx: %s Type: %s Time: %.2fms\n",
                 tx.GetHash().ToString(),
                 ToString(txType),
                 (GetTimeMicros() - start) * MILLI);
    } else if (LogAcceptCategory(BCLog::CUSTOMTXBENCH)) {
        std::vector<unsigned char> metadata;
        LogPrint(BCLog::CUSTOMTXBENCH,
                 "Bench::ApplyCustomTx: %s Type: %s Time: %.2fms\n",
                 tx.GetHash().ToString(),
                 ToString(txType),
                 (GetTimeMicros() - start) * MILLI);
    }
}

template <typename T>
static bool GetTokenMigrationCreationTxs(CCustomCSView &view,
                                         const CBlock &block,
                                         const CBlockIndex *pindex,
                                         const T splits,
                                         CreationTxs &creationTxs,
                                         CValidationState &state) {
    auto counter_n = 1;
    for (const auto &[id, multiplier] : splits) {
        LogPrintf("Preparing for token split (id=%d, mul=%d, n=%d/%d, height: %d)\n",
                  id,
                  multiplier,
                  counter_n++,
                  splits.size(),
                  pindex->nHeight);
        uint256 tokenCreationTx{};
        std::vector<uint256> poolCreationTx;
        if (!GetCreationTransactions(block, id, multiplier, tokenCreationTx, poolCreationTx)) {
            return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                 error("%s: coinbase missing split token creation TX", __func__),
                                 "bad-cb-token-split");
        }

        std::vector<DCT_ID> poolsToMigrate;
        view.ForEachPoolPair([&, id = id](DCT_ID const &poolId, const CPoolPair &pool) {
            if (pool.idTokenA.v == id || pool.idTokenB.v == id) {
                const auto tokenA = view.GetToken(pool.idTokenA);
                const auto tokenB = view.GetToken(pool.idTokenB);
                assert(tokenA);
                assert(tokenB);
                if ((tokenA->destructionHeight == -1 && tokenA->destructionTx == uint256{}) &&
                    (tokenB->destructionHeight == -1 && tokenB->destructionTx == uint256{})) {
                    poolsToMigrate.push_back(poolId);
                }
            }
            return true;
        });

        std::stringstream poolIdStr;
        for (size_t i{0}; i < poolsToMigrate.size(); i++) {
            if (i != 0) {
                poolIdStr << ", ";
            }
            poolIdStr << poolsToMigrate[i].ToString();
        }

        LogPrintf("Pools to migrate for token %d: (count: %d, ids: %s)\n", id, poolsToMigrate.size(), poolIdStr.str());

        if (poolsToMigrate.size() != poolCreationTx.size()) {
            return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                 error("%s: coinbase missing split pool creation TX", __func__),
                                 "bad-cb-pool-split");
        }

        std::vector<std::pair<DCT_ID, uint256>> poolPairs;
        poolPairs.reserve(poolsToMigrate.size());
        std::transform(poolsToMigrate.begin(),
                       poolsToMigrate.end(),
                       poolCreationTx.begin(),
                       std::back_inserter(poolPairs),
                       [](DCT_ID a, uint256 b) { return std::make_pair(a, b); });

        creationTxs.emplace(id, std::make_pair(tokenCreationTx, poolPairs));
    }

    return true;
}

bool CanSkipScriptChecks(const CBlockIndex* assumed_valid_index,
                         const CBlockIndex* pindex,
                         const CBlockIndex* pindex_best_header,
                         const arith_uint256& minimum_chain_work,
                         const Consensus::Params& params,
                         std::string& out_reason)
{
    assert(pindex != nullptr);

    if (assumed_valid_index == nullptr) {
        out_reason = "assumevalid hash not in headers";
        return false;
    }
    // The block must be an ancestor of the assumed-valid block.
    if (assumed_valid_index->GetAncestor(pindex->nHeight) != pindex) {
        out_reason = (pindex->nHeight > assumed_valid_index->nHeight) ? "block height above assumevalid height"
                                                                      : "block not in assumevalid chain";
        return false;
    }
    // The block must be an ancestor of the best header.
    if (pindex_best_header == nullptr || pindex_best_header->GetAncestor(pindex->nHeight) != pindex) {
        out_reason = "block not in best header chain";
        return false;
    }
    // The test against the minimum chain work prevents the skipping when denied
    // access to any chain at least as good as the expected chain.
    if (pindex_best_header->nChainWork < minimum_chain_work) {
        out_reason = "best header chainwork below minimumchainwork";
        return false;
    }
    // The equivalent time check discourages hash power from extorting the network via DOS attack
    //  into accepting an invalid block through telling users they must manually set assumevalid.
    //  Requiring a software change or burying the invalid block, regardless of the setting, makes
    //  it hard to hide the implication of the demand.  This also avoids having release candidates
    //  that are hardly doing any signature verification at all in testing without having to
    //  artificially set the default assumed verified block further back.
    if (GetBlockProofEquivalentTime(*pindex_best_header, *pindex, *pindex_best_header, params) <=
        60 * 60 * 24 * 7 * 2) {
        out_reason = "block too recent relative to best header";
        return false;
    }
    return true;
}

/** Apply the effects of this block (with given index) on the UTXO set represented by coins.
 *  Validity checks that depend on the UTXO set are also done; ConnectBlock ()
 *  can fail if those validity checks fail (among other reasons). */
bool CChainState::ConnectBlock(const CBlock &block,
                               CValidationState &state,
                               CBlockIndex *pindex,
                               CCoinsViewCache &view,
                               CCustomCSView &mnview,
                               const CChainParams &chainparams,
                               bool &rewardedAnchors,
                               bool fJustCheck) {
    AssertLockHeld(cs_main);
    assert(pindex);
    assert(*pindex->phashBlock == block.GetHash());
    int64_t nTimeStart = GetTimeMicros();

    // Interrupt on hash or height requested. Invalidate the block.
    if (StopOrInterruptConnect(pindex, state)) {
        return false;
    }

    // Enforce the masternode version gate even for blocks whose headers were
    // already stored in the block index before upgrade or reconsidered via RPC.
    {
        std::string rejectReason;
        std::string debugMessage;
        if (!CheckMNVersionGate(block.nVersion,
                                block.GetBlockTime(),
                                pindex->nHeight,
                                chainparams.GetConsensus(),
                                &rejectReason,
                                &debugMessage)) {
            return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                 error("%s: %s", __func__, debugMessage),
                                 rejectReason,
                                 debugMessage);
        }
    }

    // Reset phanton TX to block TX count
    nPhantomBurnTx = block.vtx.size();

    // Reset phantom TX to end of block TX count
    nPhantomAccTx = std::numeric_limits<uint32_t>::max();

    // Wipe burn map, we only want TXs added during ConnectBlock
    mapBurnAmounts.clear();

    // Check it again in case a previous version let a bad block in
    // NOTE: We don't currently (re-)invoke ContextualCheckBlock() or
    // ContextualCheckBlockHeader() here. This means that if we add a new
    // consensus rule that is enforced in one of those two functions, then we
    // may have let in a block that violates the rule prior to updating the
    // software, and we would NOT be enforcing the rule here. Fully solving
    // upgrade from one software version to the next after a consensus rule
    // change is potentially tricky and issue-specific (see RewindBlockIndex()
    // for one general approach that was used for BIP 141 deployment).
    // Also, currently the rule against blocks more than 2 hours in the future
    // is enforced in ContextualCheckBlockHeader(); we wouldn't want to
    // re-enforce that rule here (at least until we make it impossible for
    // GetAdjustedTime() to go backward).

    CheckContextState ctxState;

    if (!CheckBlock(block, state, chainparams.GetConsensus(), ctxState, !fJustCheck, pindex->nHeight, !fJustCheck)) {
        if (state.GetReason() == ValidationInvalidReason::BLOCK_MUTATED) {
            // We don't write down blocks to disk if they may have been
            // corrupted, so this should be impossible unless we're having hardware
            // problems.
            return AbortNode(state, "Corrupt block found indicating potential hardware failure; shutting down");
        }

        // Add sleep here to avoid hot looping over failed but not invalidated block.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return error("%s: Consensus::CheckBlock: %s", __func__, FormatStateMessage(state));
    }

    // verify that the view's current state corresponds to the previous block
    uint256 hashPrevBlock = pindex->pprev == nullptr ? uint256() : pindex->pprev->GetBlockHash();
    assert(hashPrevBlock == view.GetBestBlock());

    // verify that the mn view's current state corresponds to the previous block
    if (pindex->nHeight != 0) {
        if (mnview.GetLastHeight() != pindex->nHeight - 1) {
            return AbortNode(state,
                             "Masternodes database is corrupted (height mismatch)! DB prev block = " +
                                 std::to_string(mnview.GetLastHeight()) + ", current block = " +
                                 std::to_string(pindex->nHeight) + ". Please restart with -reindex to recover.");
        }
    }

    // Special case for the genesis block
    if (block.GetHash() == chainparams.GetConsensus().hashGenesisBlock) {
        if (!fJustCheck) {
            view.SetBestBlock(pindex->GetBlockHash());
            mnview.CreateDFIToken();
            // Do not track burns in genesis
            mnview.GetHistoryWriters().GetBurnView() = nullptr;
            for (size_t i = 0; i < block.vtx.size(); ++i) {
                BlockContext blockCtx(pindex->nHeight, pindex->GetBlockTime(), chainparams.GetConsensus(), &mnview);
                auto txCtx = TransactionContext{
                    view,
                    *block.vtx[i],
                    blockCtx,
                    static_cast<uint32_t>(i),
                };
                const auto res = ApplyCustomTx(blockCtx, txCtx);
                if (!res.ok) {
                    return error("%s: Genesis block ApplyCustomTx failed. TX: %s Error: %s",
                                 __func__,
                                 block.vtx[i]->GetHash().ToString(),
                                 res.msg);
                }
                AddCoins(view, *block.vtx[i], 0);
            }
        }
        return true;
    }

    // one time upgrade to convert the old CInterestRate data structure
    // we don't neeed it in undos
    if (pindex->nHeight == chainparams.GetConsensus().DF14FortCanningHillHeight) {
        auto time = GetTimeMillis();
        LogPrintf("Interest rate migration ...\n");
        mnview.MigrateInterestRateToV2(mnview, static_cast<uint32_t>(pindex->nHeight));
        LogPrint(BCLog::BENCH, "    - Interest rate migration took: %dms\n", GetTimeMillis() - time);
    }

    if (pindex->nHeight == chainparams.GetConsensus().DF18FortCanningGreatWorldHeight) {
        auto time = GetTimeMillis();
        LogPrintf("Interest rate migration ...\n");
        mnview.MigrateInterestRateToV3(mnview, static_cast<uint32_t>(pindex->nHeight));
        LogPrint(BCLog::BENCH, "    - Interest rate migration took: %dms\n", GetTimeMillis() - time);
    }

    CKeyID minterKey;
    std::optional<uint256> nodeId;
    std::optional<CMasternode> nodePtr;

    // We are forced not to check this due to the block wasn't signed yet if called by TestBlockValidity()
    if (!fJustCheck && !fIsFakeNet) {
        // Check only that mintedBlocks counter is correct (MN existence and activation was partially checked before in
        // checkblock()->contextualcheckproofofstake(), but not in the case of fJustCheck)
        minterKey = pindex->minterKey();
        nodeId = mnview.GetMasternodeIdByOperator(minterKey);
        assert(nodeId);
        nodePtr = mnview.GetMasternode(*nodeId);
        assert(nodePtr);

        if (nodePtr->mintedBlocks + 1 != block.mintedBlocks) {
            return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                 error("%s: masternode's %s mintedBlocks should be %d, got %d!",
                                       __func__,
                                       nodeId->ToString(),
                                       nodePtr->mintedBlocks + 1,
                                       block.mintedBlocks),
                                 "bad-minted-blocks");
        }
        uint256 stakeModifierPrevBlock = pindex->pprev == nullptr ? uint256() : pindex->pprev->stakeModifier;
        const auto stakeModifier = pos::ComputeStakeModifier(stakeModifierPrevBlock, nodePtr->operatorAuthAddress);
        if (block.stakeModifier != stakeModifier) {
            return state.Invalid(
                ValidationInvalidReason::CONSENSUS,
                error("%s: block's stake Modifier should be %d, got %d!",
                      __func__,
                      block.stakeModifier.ToString(),
                      pos::ComputeStakeModifier(stakeModifierPrevBlock, nodePtr->operatorAuthAddress).ToString()),
                "bad-minted-blocks");
        }
    }

    nBlocksTotal++;

    bool fScriptChecks = true;
    // Reason why script verification is (not) skipped for this block. It is
    // empty when the verification is skipped because the block is part of the
    // assumed-valid range.
    std::string script_check_reason = "assumevalid=0 (always verify)";
    if (!m_assumed_valid.IsNull()) {
        // We've been configured with the hash of a block which has been externally verified to have a valid history.
        // A suitable default value is included with the software and updated from time to time.  Because validity
        //  relative to a piece of software is an objective fact these defaults can be easily reviewed.
        // This setting doesn't force the selection of any particular chain but makes validating some faster by
        //  effectively caching the result of part of the verification.
        BlockMap::const_iterator it = m_blockman.m_block_index.find(m_assumed_valid);
        if (it == m_blockman.m_block_index.end()) {
            script_check_reason = "assumevalid hash not in headers";
        } else {
            std::string reason;
            if (CanSkipScriptChecks(it->second, pindex, pindexBestHeader, nMinimumChainWork,
                                    chainparams.GetConsensus(), reason)) {
                // This block is a member of the assumed verified chain and an ancestor of the best header.
                // Only the script verification (transaction signature checks) is skipped, all DeFiChain
                // consensus rules (stake modifier, minted blocks, custom transactions, ...) stay active.
                script_check_reason.clear();
            } else {
                script_check_reason = reason;
            }
        }
    }
    fScriptChecks = !script_check_reason.empty();
    if (script_check_reason != m_last_script_check_reason_logged) {
        LogPrintf("Script verification %s for block %s at height %d: %s\n",
                  fScriptChecks ? "enabled" : "skipped",
                  pindex->GetBlockHash().GetHex(),
                  pindex->nHeight,
                  script_check_reason.empty() ? "assumevalid range" : script_check_reason);
        m_last_script_check_reason_logged = script_check_reason;
    }

    int64_t nTime1 = GetTimeMicros();
    nTimeCheck += nTime1 - nTimeStart;
    LogPrint(BCLog::BENCH,
             "    - Sanity checks: %.2fms [%.2fs (%.2fms/blk)]\n",
             MILLI * (nTime1 - nTimeStart),
             nTimeCheck * MICRO,
             nTimeCheck * MILLI / nBlocksTotal);

    // Do not allow blocks that contain transactions which 'overwrite' older transactions,
    // unless those are already completely spent.
    // If such overwrites are allowed, coinbases and transactions depending upon those
    // can be duplicated to remove the ability to spend the first instance -- even after
    // being sent to another address.
    // See BIP30 and http://r6.ca/blog/20120206T005236Z.html for more information.
    // This logic is not necessary for memory pool transactions, as AcceptToMemoryPool
    // already refuses previously-known transaction ids entirely.
    // This rule was originally applied to all blocks with a timestamp after March 15, 2012, 0:00 UTC.
    // Now that the whole chain is irreversibly beyond that time it is applied to all blocks except the
    // two in the chain that violate it. This prevents exploiting the issue against nodes during their
    // initial block download.
    bool fEnforceBIP30 =
        !((pindex->nHeight == 91842 &&
           pindex->GetBlockHash() == uint256S("0x00000000000a4d0a398161ffc163c503763b1f4360639393e0e4c8e300e0caec")) ||
          (pindex->nHeight == 91880 &&
           pindex->GetBlockHash() == uint256S("0x00000000000743f190a18c5577a3c2d2a1f610ae9601ac046a38084ccb7cd721")));

    // Once BIP34 activated it was not possible to create new duplicate coinbases and thus other than starting
    // with the 2 existing duplicate coinbase pairs, not possible to create overwriting txs.  But by the
    // time BIP34 activated, in each of the existing pairs the duplicate coinbase had overwritten the first
    // before the first had been spent.  Since those coinbases are sufficiently buried it's no longer possible to create
    // further duplicate transactions descending from the known pairs either. If we're on the known chain at height
    // greater than where BIP34 activated, we can save the db accesses needed for the BIP30 check.

    // BIP34 requires that a block at height X (block X) has its coinbase
    // scriptSig start with a CScriptNum of X (indicated height X).  The above
    // logic of no longer requiring BIP30 once BIP34 activates is flawed in the
    // case that there is a block X before the BIP34 height of 227,931 which has
    // an indicated height Y where Y is greater than X.  The coinbase for block
    // X would also be a valid coinbase for block Y, which could be a BIP30
    // violation.  An exhaustive search of all mainnet coinbases before the
    // BIP34 height which have an indicated height greater than the block height
    // reveals many occurrences. The 3 lowest indicated heights found are
    // 209,921, 490,897, and 1,983,702 and thus coinbases for blocks at these 3
    // heights would be the first opportunity for BIP30 to be violated.

    // The search reveals a great many blocks which have an indicated height
    // greater than 1,983,702, so we simply remove the optimization to skip
    // BIP30 checking for blocks at height 1,983,702 or higher.  Before we reach
    // that block in another 25 years or so, we should take advantage of a
    // future consensus change to do a new and improved version of BIP34 that
    // will actually prevent ever creating any duplicate coinbases in the
    // future.
    static constexpr int BIP34_IMPLIES_BIP30_LIMIT = 1983702;

    // There is no potential to create a duplicate coinbase at block 209,921
    // because this is still before the BIP34 height and so explicit BIP30
    // checking is still active.

    // The final case is block 176,684 which has an indicated height of
    // 490,897. Unfortunately, this issue was not discovered until about 2 weeks
    // before block 490,897 so there was not much opportunity to address this
    // case other than to carefully analyze it and determine it would not be a
    // problem. Block 490,897 was, in fact, mined with a different coinbase than
    // block 176,684, but it is important to note that even if it hadn't been or
    // is remined on an alternate fork with a duplicate coinbase, we would still
    // not run into a BIP30 violation.  This is because the coinbase for 176,684
    // is spent in block 185,956 in transaction
    // d4f7fbbf92f4a3014a230b2dc70b8058d02eb36ac06b4a0736d9d60eaa9e8781.  This
    // spending transaction can't be duplicated because it also spends coinbase
    // 0328dd85c331237f18e781d692c92de57649529bd5edf1d01036daea32ffde29.  This
    // coinbase has an indicated height of over 4.2 billion, and wouldn't be
    // duplicatable until that height, and it's currently impossible to create a
    // chain that long. Nevertheless we may wish to consider a future soft fork
    // which retroactively prevents block 490,897 from creating a duplicate
    // coinbase. The two historical BIP30 violations often provide a confusing
    // edge case when manipulating the UTXO and it would be simpler not to have
    // another edge case to deal with.

    // testnet3 has no blocks before the BIP34 height with indicated heights
    // post BIP34 before approximately height 486,000,000 and presumably will
    // be reset before it reaches block 1,983,702 and starts doing unnecessary
    // BIP30 checking again.
    assert(pindex->pprev);
    CBlockIndex *pindexBIP34height = pindex->pprev->GetAncestor(chainparams.GetConsensus().BIP34Height);
    // Only continue to enforce if we're below BIP34 activation height or the block hash at that height doesn't
    // correspond.
    fEnforceBIP30 = fEnforceBIP30 && (!pindexBIP34height ||
                                      !(pindexBIP34height->GetBlockHash() == chainparams.GetConsensus().BIP34Hash));

    // TODO: Remove BIP30 checking from block height 1,983,702 on, once we have a
    // consensus change that ensures coinbases at those heights can not
    // duplicate earlier coinbases.
    if (fEnforceBIP30 || pindex->nHeight >= BIP34_IMPLIES_BIP30_LIMIT) {
        for (const auto &tx : block.vtx) {
            for (size_t o = 0; o < tx->vout.size(); o++) {
                if (view.HaveCoin(COutPoint(tx->GetHash(), o))) {
                    return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                         error("%s: tried to overwrite transaction", __func__),
                                         "bad-txns-BIP30");
                }
            }
        }
    }

    // Start enforcing BIP68 (sequence locks)
    int nLockTimeFlags = 0;
    if (pindex->nHeight >= chainparams.GetConsensus().CSVHeight) {
        nLockTimeFlags |= LOCKTIME_VERIFY_SEQUENCE;
    }

    // Get the script flags for this block
    unsigned int flags = GetBlockScriptFlags(pindex, chainparams.GetConsensus());

    int64_t nTime2 = GetTimeMicros();
    nTimeForks += nTime2 - nTime1;
    LogPrint(BCLog::BENCH,
             "    - Fork checks: %.2fms [%.2fs (%.2fms/blk)]\n",
             MILLI * (nTime2 - nTime1),
             nTimeForks * MICRO,
             nTimeForks * MILLI / nBlocksTotal);

    CBlockUndo blockundo;

    // The parallel script check decision must be taken exactly once: the same
    // flag decides whether a queue control is created and whether the script
    // checks are collected for the queue (see UseParallelScriptChecks()).
    const bool use_parallel_script_checks = UseParallelScriptChecks(fScriptChecks);

    std::optional<CCheckQueueControl<CScriptCheck>> control;
    if (use_parallel_script_checks) {
        control.emplace(g_script_check_queue->GetQueue());
    }

    std::vector<std::pair<AccountHistoryKey, AccountHistoryValue>> writeBurnEntries;
    std::vector<int> prevheights;
    CAmount nFees = 0;
    int nInputs = 0;
    int64_t nSigOpsCost = 0;
    // it's used for account changes by the block
    // to calculate their merkle root in isolation
    CCustomCSView accountsView(mnview);
    blockundo.vtxundo.reserve(block.vtx.size() - 1);
    std::vector<PrecomputedTransactionData> txdata;

    const auto attributes = accountsView.GetAttributesConst();

    txdata.reserve(
        block.vtx.size());  // Required so that pointers to individual PrecomputedTransactionData don't get invalidated

    const auto &consensus = chainparams.GetConsensus();

    auto blockCtx =
        BlockContext(pindex->nHeight, pindex->GetBlockTime(), consensus, &accountsView, IsEVMEnabled(attributes));
    auto isEvmEnabledForBlock = blockCtx.GetEVMEnabledForBlock();
    auto &evmTemplate = blockCtx.GetEVMTemplate();

    // Note: TaskGroup needs to be alive until the end of the boost IO pool completion.
    // So, we allocate it outside of the pre-cache scope, and ensure it's cancelled on
    // all return paths.
    TaskGroup evmEccPreCacheTaskPool;
    std::map<size_t, TransactionContext> txContexts;

    if (isEvmEnabledForBlock) {
        auto xvmRes = XVM::TryFrom(block.vtx[0]->vout[1].scriptPubKey);
        if (!xvmRes) {
            return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                 error("%s: Failed to process XVM in coinbase", __func__),
                                 "bad-xvm-coinbase");
        }
        blockCtx.SetEVMTemplate(
            CScopedTemplate::Create(pindex->nHeight,
                                    xvmRes->evm.beneficiary,
                                    block.nBits,
                                    pindex->GetBlockTime(),
                                    static_cast<std::size_t>(reinterpret_cast<uintptr_t>(&mnview))));
        if (!evmTemplate) {
            return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                 error("%s: Failed to create block template", __func__),
                                 "bad-evm-template");
        }
        XResultThrowOnErr(evm_try_unsafe_update_state_in_template(result, evmTemplate->GetTemplate()));

        auto eccPreCacheControl = gArgs.GetArg("-eccprecache", DEFAULT_ECC_PRECACHE_WORKERS);
        auto isEccPreCacheEnabled = eccPreCacheControl == -1 || eccPreCacheControl > 0;
        if (isEccPreCacheEnabled) {
            // Pre-warm validation cache
            auto &pool = DfTxTaskPool->pool;

            auto isFirstTx = true;
            for (uint32_t i{}; i < block.vtx.size(); i++) {
                const auto &tx = *(block.vtx[i]);

                if (tx.IsCoinBase()) {
                    continue;
                }

                auto txCtx = TransactionContext{
                    view,
                    tx,
                    blockCtx,
                    static_cast<uint32_t>(i),
                };

                const auto txType = txCtx.GetTxType();
                txContexts.emplace(i, txCtx);

                if (txType == CustomTxType::EvmTx) {
                    if (isFirstTx) {
                        // Minor optimization: We skip the first one, since in most scenarios
                        // it will result in a single duplicated computation of the first cache
                        // not being available since validation will hit the cache request before
                        // the pool completes the ECC recovery of the first one. This duplicate
                        // adds up during fresh sync.
                        isFirstTx = false;
                        continue;
                    }

                    auto &[r, txMessage] = txCtx.GetTxMessage();
                    if (!r) {
                        continue;
                    }

                    evmEccPreCacheTaskPool.AddTask();
                    boost::asio::post(pool, [&evmEccPreCacheTaskPool, evmMsg = std::move(txMessage)] {
                        if (!evmEccPreCacheTaskPool.IsCancelled()) {
                            const auto obj = std::get<CEvmTxMessage>(evmMsg);

                            const auto rawEvmTx = HexStr(obj.evmTx);
                            auto v = XResultValueLogged(evm_try_unsafe_make_signed_tx(result, rawEvmTx));
                            if (v) {
                                XResultStatusLogged(evm_try_unsafe_cache_signed_tx(result, rawEvmTx, *v));
                            }
                        }
                        evmEccPreCacheTaskPool.RemoveTask();
                    });
                }
            }
        }
    }

    // Execute TXs
    for (unsigned int i = 0; i < block.vtx.size(); i++) {
        const CTransaction &tx = *(block.vtx[i]);
        nInputs += tx.vin.size();

        if (!tx.IsCoinBase()) {
            CAmount txfee = 0;
            if (!Consensus::CheckTxInputs(tx, state, view, accountsView, pindex->nHeight, txfee, chainparams)) {
                if (!IsBlockReason(state.GetReason())) {
                    // CheckTxInputs may return MISSING_INPUTS or
                    // PREMATURE_SPEND but we can't return that, as it's not
                    // defined for a block, so we reset the reason flag to
                    // CONSENSUS here.
                    state.Invalid(
                        ValidationInvalidReason::CONSENSUS, false, state.GetRejectReason(), state.GetDebugMessage());
                }
                return error("%s: Consensus::CheckTxInputs: %s, %s",
                             __func__,
                             tx.GetHash().ToString(),
                             FormatStateMessage(state));
            }
            nFees += txfee;
            if (!MoneyRange(nFees)) {
                return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                     error("%s: accumulated fee in the block out of range.", __func__),
                                     "bad-txns-accumulated-fee-outofrange");
            }

            // Check that transaction is BIP68 final
            // BIP68 lock checks (as opposed to nLockTime checks) must
            // be in ConnectBlock because they require the UTXO set
            prevheights.resize(tx.vin.size());
            for (size_t j = 0; j < tx.vin.size(); j++) {
                prevheights[j] = view.AccessCoin(tx.vin[j].prevout).nHeight;
            }

            if (!SequenceLocks(tx, nLockTimeFlags, &prevheights, *pindex)) {
                return state.Invalid(ValidationInvalidReason::CONSENSUS,
                                     error("%s: contains a non-BIP68-final transaction", __func__),
                                     "bad-txns-nonfinal");
            }
        }

        // GetTransactionSigOpCost counts 3 types of sigops:
        // * legacy (always)
        // * p2sh (when P2SH enabled in flags and excludes coinbase)
        // * witness (when witness enabled in flags and excludes coinbase)
        nSigOpsCost += GetTransactionSigOpCost(tx, view, flags);
        if (nSigOpsCost > MAX_BLOCK_SIGOPS_COST) {
            return state.Invalid(
                ValidationInvalidReason::CONSENSUS, error("%s: too many sigops", __func__), "bad-blk-sigops");
        }

        txdata.emplace_back(tx);
        if (!tx.IsCoinBase()) {
            std::vector<CScriptCheck> vChecks;
            bool fCacheResults = fJustCheck; /* Don't cache results if we're actually connecting blocks (still consult
                                                the cache, though) */
            if (!CheckInputs(tx,
                             state,
                             view,
                             fScriptChecks,
                             flags,
                             fCacheResults,
                             fCacheResults,
                             txdata[i],
                             use_parallel_script_checks ? &vChecks : nullptr)) {
                if (state.GetReason() == ValidationInvalidReason::TX_NOT_STANDARD) {
                    // CheckInputs may return NOT_STANDARD for extra flags we passed,
                    // but we can't return that, as it's not defined for a block, so
                    // we reset the reason flag to CONSENSUS here.
                    // In the event of a future soft-fork, we may need to
                    // consider whether rewriting to CONSENSUS or
                    // RECENT_CONSENSUS_CHANGE would be more appropriate.
                    state.Invalid(
                        ValidationInvalidReason::CONSENSUS, false, state.GetRejectReason(), state.GetDebugMessage());
                }
                return error("%s: CheckInputs on %s failed with %s",
                             __func__,
                             tx.GetHash().ToString(),
                             FormatStateMessage(state));
            }

            const auto applyCustomTxTime = GetTimeMicros();

            auto txCtx = txContexts.count(i) ? txContexts.at(i)
                                             : TransactionContext{
                                                   view,
                                                   tx,
                                                   blockCtx,
                                                   static_cast<uint32_t>(i),
                                               };
            const auto res = ApplyCustomTx(blockCtx, txCtx);

            LogApplyCustomTx(txCtx, applyCustomTxTime);
            if (!res.ok && (res.code & CustomTxErrCodes::Fatal)) {
                if (pindex->nHeight >= consensus.DF8EunosHeight) {
                    return state.Invalid(
                        ValidationInvalidReason::CONSENSUS,
                        error("%s: ApplyCustomTx on %s failed with %s", __func__, tx.GetHash().ToString(), res.msg),
                        "bad-custom-tx");
                } else {
                    // we will never fail, but skip, unless transaction mints UTXOs
                    return error("%s: ApplyCustomTx on %s failed with %s", __func__, tx.GetHash().ToString(), res.msg);
                }
            }
            // log
            if (!fJustCheck && !res.msg.empty()) {
                if (res.ok) {
                    LogPrintf("applied tx %s: %s\n", block.vtx[i]->GetHash().GetHex(), res.msg);
                } else {
                    LogPrintf("skipped tx %s: %s\n", block.vtx[i]->GetHash().GetHex(), res.msg);
                }
            }

            // The checks are only collected when the parallel path is used, in
            // which case the control is always present.
            assert(vChecks.empty() || control.has_value());
            if (control) {
                control->Add(vChecks);
            }
        } else {
            std::vector<unsigned char> metadata;
            if (IsAnchorRewardTxPlus(tx, metadata)) {
                if (!fJustCheck) {
                    LogPrint(BCLog::ANCHORING,
                             "%s: connecting finalization tx: %s block: %d\n",
                             __func__,
                             tx.GetHash().GetHex(),
                             pindex->nHeight);
                }
                ResVal<uint256> res = ApplyAnchorRewardTxPlus(mnview, tx, pindex->nHeight, metadata, consensus);
                if (!res.ok) {
                    return state.Invalid(
                        ValidationInvalidReason::CONSENSUS, error("%s: %s", __func__, res.msg), res.dbgMsg);
                }
                rewardedAnchors = true;
                if (!fJustCheck) {
                    LogPrint(BCLog::ANCHORING,
                             "%s: connected finalization tx: %s block: %d\n",
                             __func__,
                             tx.GetHash().GetHex(),
                             pindex->nHeight);
                }
            } else if (IsAnchorRewardTx(tx, metadata)) {
                if (!fJustCheck) {
                    LogPrint(BCLog::ANCHORING,
                             "%s: connecting finalization tx: %s block: %d\n",
                             __func__,
                             tx.GetHash().GetHex(),
                             pindex->nHeight);
                }
                ResVal<uint256> res = ApplyAnchorRewardTx(mnview,
                                                          tx,
                                                          pindex->nHeight,
                                                          pindex->pprev ? pindex->pprev->stakeModifier : uint256(),
                                                          metadata,
                                                          consensus);
                if (!res.ok) {
                    return state.Invalid(
                        ValidationInvalidReason::CONSENSUS, error("%s: %s", __func__, res.msg), res.dbgMsg);
                }
                rewardedAnchors = true;
                if (!fJustCheck) {
                    LogPrint(BCLog::ANCHORING,
                             "%s: connected finalization tx: %s block: %d\n",
                             __func__,
                             tx.GetHash().GetHex(),
                             pindex->nHeight);
                }
            }
        }

        std::vector<unsigned char> metadata;
        for (uint32_t j = 0; j < tx.vout.size(); ++j) {
            // Search for burn outputs
            if (tx.vout[j].scriptPubKey == consensus.burnAddress) {
                writeBurnEntries.push_back({
                    {tx.vout[j].scriptPubKey, static_cast<uint32_t>(pindex->nHeight), i},
                    {block.vtx[i]->GetHash(),
                     static_cast<uint8_t>(CustomTxType::None),
                     {{DCT_ID{0}, tx.vout[j].nValue}}                                  }
                });
            }
        }

        CTxUndo undoDummy;
        if (i > 0) {
            blockundo.vtxundo.push_back(CTxUndo());
        }
        UpdateCoins(tx, view, i == 0 ? undoDummy : blockundo.vtxundo.back(), pindex->nHeight);
    }

    // If it's not completed by now, we don't need it anymore.
    // Bail here so that other concurrent tasks won't be awaiting on these
    // unnecessarily.
    evmEccPreCacheTaskPool.MarkCancelled();

    int64_t nTime3 = GetTimeMicros();
    nTimeConnect += nTime3 - nTime2;
    LogPrint(BCLog::BENCH,
             "      - Connect %u transactions: %.2fms (%.3fms/tx, %.3fms/txin) [%.2fs (%.2fms/blk)]\n",
             (unsigned)block.vtx.size(),
             MILLI * (nTime3 - nTime2),
             MILLI * (nTime3 - nTime2) / block.vtx.size(),
             nInputs <= 1 ? 0 : MILLI * (nTime3 - nTime2) / (nInputs - 1),
             nTimeConnect * MICRO,
             nTimeConnect * MILLI / nBlocksTotal);

    // check main coinbase
    Res res = ApplyGeneralCoinbaseTx(accountsView, *block.vtx[0], pindex->nHeight, nFees, consensus);
    if (!res.ok) {
        return state.Invalid(ValidationInvalidReason::CONSENSUS, error("%s: %s", __func__, res.msg), res.dbgMsg);
    }

    if (control && !control->Wait()) {
        return state.Invalid(
            ValidationInvalidReason::CONSENSUS, error("%s: CheckQueue failed", __func__), "block-validation-failed");
    }

    int64_t nTime4 = GetTimeMicros();
    nTimeVerify += nTime4 - nTime2;
    LogPrint(BCLog::BENCH,
             "    - Verify %u txins: %.2fms (%.3fms/txin) [%.2fs (%.2fms/blk)]\n",
             nInputs - 1,
             MILLI * (nTime4 - nTime2),
             nInputs <= 1 ? 0 : MILLI * (nTime4 - nTime2) / (nInputs - 1),
             nTimeVerify * MICRO,
             nTimeVerify * MILLI / nBlocksTotal);

    // Reject block without token split coinbase TX outputs.
    CreationTxs creationTxs;
    bool isSplitsBlock{};
    CDataStructureV0 splitKey{AttributeTypes::Oracles, OracleIDs::Splits, static_cast<uint32_t>(pindex->nHeight)};

    if (const auto splits32 = attributes->GetValue(splitKey, OracleSplits{}); !splits32.empty()) {
        if (!GetTokenMigrationCreationTxs(accountsView, block, pindex, splits32, creationTxs, state)) {
            return false;
        }
        isSplitsBlock = true;
    } else if (const auto splits64 = attributes->GetValue(splitKey, OracleSplits64{}); !splits64.empty()) {
        if (!GetTokenMigrationCreationTxs(accountsView, block, pindex, splits64, creationTxs, state)) {
            return false;
        }
        isSplitsBlock = true;
    }

    if (fJustCheck) {
        return accountsView.Flush();  // keeps compatibility
    }

    // validates account changes as well
    if (pindex->nHeight >= consensus.DF8EunosHeight && pindex->nHeight < consensus.DF9EunosKampungHeight) {
        bool mutated;
        uint256 hashMerkleRoot2 = BlockMerkleRoot(block, &mutated);
        if (block.hashMerkleRoot != Hash2(hashMerkleRoot2, accountsView.MerkleRoot())) {
            return state.Invalid(
                ValidationInvalidReason::BLOCK_MUTATED, false, "bad-txnmrklroot", "hashMerkleRoot mismatch");
        }

        // Check for merkle tree malleability (CVE-2012-2459): repeating sequences
        // of transactions in a block without affecting the merkle root of a block,
        // while still invalidating it.
        if (mutated) {
            return state.Invalid(
                ValidationInvalidReason::BLOCK_MUTATED, false, "bad-txns-duplicate", "duplicate transaction");
        }
    }

    // account changes are validated
    accountsView.Flush();

    // Set to ConnectBlock CCustomCSView
    blockCtx.SetView(mnview);

    // Execute EVM Queue
    res = ProcessDeFiEventFallible(block, pindex, chainparams, creationTxs, blockCtx);
    if (!res.ok) {
        return state.Invalid(ValidationInvalidReason::CONSENSUS, error("%s: %s", __func__, res.msg), res.dbgMsg);
    }

    if (!WriteUndoDataForBlock(blockundo, state, pindex, chainparams)) {
        return false;
    }

    if (!pindex->IsValid(BLOCK_VALID_SCRIPTS)) {
        pindex->RaiseValidity(BLOCK_VALID_SCRIPTS);
        setDirtyBlockIndex.insert(pindex);
    }

    assert(pindex->phashBlock);
    // add this block to the view's block chain
    view.SetBestBlock(pindex->GetBlockHash());

    ProcessDeFiEvent(block, pindex, view, creationTxs, blockCtx);

    // Write any UTXO burns
    for (const auto &[key, value] : writeBurnEntries) {
        mnview.GetHistoryWriters().WriteAccountHistory(key, value);
    }

    if (!fIsFakeNet) {
        mnview.IncrementMintedBy(*nodeId);

        // Store block staker height for use in coinage
        if (pindex->nHeight >= consensus.DF10EunosPayaHeight) {
            mnview.SetSubNodesBlockTime(
                minterKey, static_cast<uint32_t>(pindex->nHeight), ctxState.subNode, pindex->GetBlockTime());
        } else if (pindex->nHeight >= consensus.DF7DakotaCrescentHeight) {
            mnview.SetMasternodeLastBlockTime(
                minterKey, static_cast<uint32_t>(pindex->nHeight), pindex->GetBlockTime());
        }
    }
    mnview.SetLastHeight(pindex->nHeight);

    auto &checkpoints = chainparams.Checkpoints().mapCheckpoints;
    auto it = checkpoints.find(pindex->nHeight);
    if (it != checkpoints.end()) {
        auto &[height, _] = *it;
        PruneCheckpoint(mnview, height, compactBegin, compactEnd);
        // we can safety delete old interest keys
        if (it->first > consensus.DF14FortCanningHillHeight) {
            CCustomCSView view(mnview);
            mnview.ForEachVaultInterest([&](const CVaultId &vaultId, DCT_ID tokenId, CInterestRate) {
                view.EraseBy<CLoanView::LoanInterestByVault>(std::make_pair(vaultId, tokenId));
                return true;
            });
            view.Flush();
        }
    } else if (ShouldPrunePreCheckpointUndo(pindex->nHeight, chainparams.Checkpoints())) {
        PruneCheckpoint(mnview, pindex->nHeight, compactBegin, compactEnd);
    }

    if (isSplitsBlock) {
        LogPrintf("Token split block validation time: %.2fms\n", MILLI * (GetTimeMicros() - nTime1));
    }

    // Finalize items
    if (isEvmEnabledForBlock) {
        XResultThrowOnErr(evm_try_unsafe_commit_block(result, evmTemplate->GetTemplate()));
    }

    int64_t nTime5 = GetTimeMicros();
    nTimeIndex += nTime5 - nTime4;
    LogPrint(BCLog::BENCH,
             "    - Index writing: %.2fms [%.2fs (%.2fms/blk)]\n",
             MILLI * (nTime5 - nTime4),
             nTimeIndex * MICRO,
             nTimeIndex * MILLI / nBlocksTotal);

    int64_t nTime6 = GetTimeMicros();
    nTimeCallbacks += nTime6 - nTime5;
    LogPrint(BCLog::BENCH,
             "    - Callbacks: %.2fms [%.2fs (%.2fms/blk)]\n",
             MILLI * (nTime6 - nTime5),
             nTimeCallbacks * MICRO,
             nTimeCallbacks * MILLI / nBlocksTotal);

    return true;
}

bool ShouldPrunePreCheckpointUndo(int height, const CCheckpointData &checkpoints) {
    if (height <= 0 || checkpoints.mapCheckpoints.empty()) {
        return false;
    }
    const int maxCheckpointHeight = checkpoints.mapCheckpoints.rbegin()->first;
    return height < maxCheckpointHeight && (height % PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL) == 0;
}

void PruneCheckpoint(CCustomCSView &mnview,
                     const int height,
                     std::vector<unsigned char> &begin,
                     std::vector<unsigned char> &end) {
    bool pruneStarted{};
    auto time = GetTimeMillis();
    CCustomCSView pruned(mnview);
    mnview.ForEachUndo([&](const UndoKey &key, CLazySerialize<CUndo>) {
        if (key.height >= static_cast<uint32_t>(height)) {  // don't erase checkpoint height
            return false;
        }
        if (!pruneStarted) {
            pruneStarted = true;
            LogPrintf("Pruning undo data prior %d, it can take a while...\n", height);
        }
        return pruned.DelUndo(key).ok;
    });
    if (pruneStarted) {
        pruned.Flush();
        LogPrintf("Pruning undo data finished.\n");
        LogPrint(BCLog::BENCH, "    - Pruning undo data takes: %dms\n", GetTimeMillis() - time);
    }
    if (height > 0) {
        // Always span the full undo prefix up to height so previously tombstoned
        // undo SSTables stranded by earlier snapshots are reclaimed on checkpoint
        // crossings and restarts even when no live keys remain below height.
        begin = DbTypeToBytes(std::make_pair(CUndosView::ByUndoKey::prefix(), UndoKey{0, uint256{}}));
        end = DbTypeToBytes(
            std::make_pair(CUndosView::ByUndoKey::prefix(), UndoKey{static_cast<uint32_t>(height), uint256{}}));
    }
}

static size_t GetHistoryDBSizeEstimate() {
    AssertLockHeld(cs_main);
    size_t size = 0;
    if (paccountHistoryDB) {
        size += paccountHistoryDB->SizeEstimate();
    }
    if (pburnHistoryDB) {
        size += pburnHistoryDB->SizeEstimate();
    }
    if (pvaultHistoryDB) {
        size += pvaultHistoryDB->SizeEstimate();
    }
    return size;
}

static bool FlushHistoryDBs() {
    AssertLockHeld(cs_main);
    if (paccountHistoryDB && !paccountHistoryDB->Flush()) {
        return false;
    }
    if (pburnHistoryDB && !pburnHistoryDB->Flush()) {
        return false;
    }
    if (pvaultHistoryDB && !pvaultHistoryDB->Flush()) {
        return false;
    }
    return true;
}

bool CChainState::FlushStateToDisk(const CChainParams &chainparams,
                                   CValidationState &state,
                                   FlushStateMode mode,
                                   int nManualPruneHeight) {
    int64_t nMempoolUsage = mempool.DynamicMemoryUsage();
    LOCK2(cs_main, cs_LastBlockFile);
    assert(this->CanFlushToDisk());
    static int64_t nLastWrite = 0;
    static int64_t nLastFlush = 0;
    std::set<int> setFilesToPrune;
    bool full_flush_completed = false;
    try {
        {
            bool fFlushForPrune = false;
            bool fDoFullFlush = false;
            if (fPruneMode && (fCheckForPruning || nManualPruneHeight > 0) && !fReindex) {
                // Make sure we don't prune above the best block of an index
                // which still needs the block (and undo) data on disk, e.g. the
                // block filter index. The lock derived height bounds both the
                // automatic and the manual prune path.
                std::string limiting_lock;
                const int last_prune = GetLastPrunableHeight(g_blockman.m_prune_locks, m_chain.Height(), &limiting_lock);
                if (!limiting_lock.empty()) {
                    LogPrint(BCLog::PRUNE, "%s limited pruning to height %d\n", limiting_lock, last_prune);
                }
                if (nManualPruneHeight > 0) {
                    FindFilesToPruneManual(setFilesToPrune, std::min(last_prune, nManualPruneHeight), last_prune);
                } else {
                    FindFilesToPrune(setFilesToPrune, chainparams.PruneAfterHeight(), last_prune);
                    fCheckForPruning = false;
                }
                if (!setFilesToPrune.empty()) {
                    fFlushForPrune = true;
                    if (!fHavePruned) {
                        pblocktree->WriteFlag("prunedblockfiles", true);
                        fHavePruned = true;
                    }
                }
            }
            int64_t nNow = GetTimeMicros();
            // Avoid writing/flushing immediately after startup.
            if (nLastWrite == 0) {
                nLastWrite = nNow;
            }
            if (nLastFlush == 0) {
                nLastFlush = nNow;
            }
            int64_t nMempoolSizeMax = gArgs.GetArg("-maxmempool", DEFAULT_MAX_MEMPOOL_SIZE) * 1000000;
            int64_t cacheSize = CoinsTip().DynamicMemoryUsage();
            int64_t nTotalSpace = nCoinCacheUsage + std::max<int64_t>(nMempoolSizeMax - nMempoolUsage, 0);
            // The cache is large and we're within 10% and 10 MiB of the limit, but we have time now (not in the middle
            // of a block processing).
            bool fCacheLarge =
                mode == FlushStateMode::PERIODIC &&
                cacheSize > std::max((9 * nTotalSpace) / 10, nTotalSpace - MAX_BLOCK_COINSDB_USAGE * 1024 * 1024);
            // The cache is over the limit, we have to write now.
            bool fCacheCritical = mode == FlushStateMode::IF_NEEDED && cacheSize > nTotalSpace;
            // Use a bit more custom-state memory in normal usage.
            const size_t memoryCacheSizeMax = IsInitialBlockDownload() ? nCustomMemUsage : (nCustomMemUsage << 1);
            bool fCustomCacheCritical =
                mode == FlushStateMode::IF_NEEDED && pcustomcsview && pcustomcsview->SizeEstimate() > memoryCacheSizeMax;
            // It's been a while since we wrote the block index to disk. Do this frequently, so we don't need to
            // redownload after a crash.
            bool fPeriodicWrite =
                mode == FlushStateMode::PERIODIC && nNow > nLastWrite + (int64_t)DATABASE_WRITE_INTERVAL * 1000000;
            // It's been very long since we flushed the cache. Do this infrequently, to optimize cache usage.
            bool fPeriodicFlush =
                mode == FlushStateMode::PERIODIC && nNow > nLastFlush + (int64_t)DATABASE_FLUSH_INTERVAL * 1000000;
            // Combine all conditions that result in a full cache flush.
            fDoFullFlush = (mode == FlushStateMode::ALWAYS) || fCacheLarge || fCacheCritical || fCustomCacheCritical ||
                           fPeriodicFlush || fFlushForPrune;
            // Write blocks and block index to disk.
            if (fDoFullFlush || fPeriodicWrite) {
                // Depend on nMinDiskSpace to ensure we can write block index
                if (!CheckDiskSpace(GetBlocksDir())) {
                    return AbortNode(state,
                                     "Disk space is too low!",
                                     _("Error: Disk space is too low!").translated,
                                     CClientUIInterface::MSG_NOPREFIX);
                }
                // First make sure all block and undo data is flushed to disk.
                FlushBlockFile();
                // Then update all block file information (which may refer to block and undo files).
                {
                    std::vector<std::pair<int, const CBlockFileInfo *>> vFiles;
                    vFiles.reserve(setDirtyFileInfo.size());
                    for (std::set<int>::iterator it = setDirtyFileInfo.begin(); it != setDirtyFileInfo.end();) {
                        vFiles.push_back(std::make_pair(*it, &vinfoBlockFile[*it]));
                        setDirtyFileInfo.erase(it++);
                    }
                    std::vector<const CBlockIndex *> vBlocks;
                    vBlocks.reserve(setDirtyBlockIndex.size());
                    for (std::set<CBlockIndex *>::iterator it = setDirtyBlockIndex.begin();
                         it != setDirtyBlockIndex.end();) {
                        vBlocks.push_back(*it);
                        setDirtyBlockIndex.erase(it++);
                    }
                    if (!pblocktree->WriteBatchSync(vFiles, nLastBlockFile, vBlocks)) {
                        return AbortNode(state, "Failed to write to block index database");
                    }
                }
                // Finally remove any pruned files
                if (fFlushForPrune) {
                    UnlinkPrunedFiles(setFilesToPrune);
                }
                nLastWrite = nNow;
            }
            const size_t historyBatchSize = GetHistoryDBSizeEstimate();
            // Flush best chain related state. This can only be done if the blocks / block index write was also done.
            if (fDoFullFlush && !CoinsTip().GetBestBlock().IsNull()) {
                // Flush view first to estimate size on disk later
                if (!pcustomcsview->Flush()) {
                    return AbortNode(state, "Failed to write db batch");
                }
                // Typical Coin structures on disk are around 48 bytes in size.
                // Pushing a new one to the database can cause it to be written
                // twice (once in the log, and once in the tables). This is already
                // an overestimation, as most will delete an existing entry or
                // overwrite one. Still, use a conservative safety factor of 2.
                if (!CheckDiskSpace(GetDataDir(),
                                    48 * 2 * 2 * CoinsTip().GetCacheSize() + pcustomcsDB->SizeEstimate() +
                                        historyBatchSize)) {
                    return AbortNode(state,
                                     "Disk space is too low!",
                                     _("Error: Disk space is too low!").translated,
                                     CClientUIInterface::MSG_NOPREFIX);
                }
                // Flush the chainstate (which may refer to block index entries).
                if (!CoinsTip().Flush() || !pcustomcsDB->Flush() || !FlushHistoryDBs()) {
                    return AbortNode(state, "Failed to write to coin, masternode, or history db to disk");
                }
                // Flush the EVM chainstate
                if (IsEVMEnabled(pcustomcsview->GetAttributesConst())) {
                    auto res = XResultStatusLogged(evm_try_flush_db(result));
                    if (!res) {
                        return AbortNode(state, "Failed to write to EVM db to disk");
                    }
                }
                if (!compactBegin.empty() && !compactEnd.empty()) {
                    auto time = GetTimeMillis();
                    pcustomcsDB->Compact(compactBegin, compactEnd);
                    compactBegin.clear();
                    compactEnd.clear();
                    LogPrint(BCLog::BENCH, "    - DB compacting takes: %dms\n", GetTimeMillis() - time);
                }
                nLastFlush = nNow;
                full_flush_completed = true;
            } else if (historyBatchSize > 0 &&
                       (mode == FlushStateMode::ALWAYS ||
                        historyBatchSize > std::min<size_t>(nCustomMemUsage / 4, 64ULL << 20))) {
                // Flush history DB batches independently when exceeding the memory cap (or on ALWAYS)
                // so IBD RAM usage stays bounded without prematurely evicting UTXO/custom-state caches.
                if (!CheckDiskSpace(GetDataDir(), historyBatchSize)) {
                    return AbortNode(state,
                                     "Disk space is too low!",
                                     _("Error: Disk space is too low!").translated,
                                     CClientUIInterface::MSG_NOPREFIX);
                }
                if (!FlushHistoryDBs()) {
                    return AbortNode(state, "Failed to write history db to disk");
                }
            }
        }
        if (full_flush_completed) {
            // Update best block in wallet (so we can detect restored wallets).
            GetMainSignals().ChainStateFlushed(m_chain.GetLocator());
        }
    } catch (const std::runtime_error &e) {
        return AbortNode(state, std::string("System error while flushing: ") + e.what());
    }
    return true;
}

void CChainState::ForceFlushStateToDisk() {
    CValidationState state;
    const CChainParams &chainparams = Params();
    if (!this->FlushStateToDisk(chainparams, state, FlushStateMode::ALWAYS)) {
        LogPrintf("%s: failed to flush state (%s)\n", __func__, FormatStateMessage(state));
    }
}

void CChainState::PruneAndFlush() {
    CValidationState state;
    fCheckForPruning = true;
    const CChainParams &chainparams = Params();

    if (!this->FlushStateToDisk(chainparams, state, FlushStateMode::NONE)) {
        LogPrintf("%s: failed to flush state (%s)\n", __func__, FormatStateMessage(state));
    }
}

static void DoWarning(const std::string &strWarning) {
    static bool fWarned = false;
    SetMiscWarning(strWarning);
    if (!fWarned) {
        AlertNotify(strWarning);
        fWarned = true;
    }
}

/** Private helper function that concatenates warning messages. */
static void AppendWarning(std::string &res, const std::string &warn) {
    if (!res.empty()) {
        res += ", ";
    }
    res += warn;
}

/** Check warning conditions and do some notifications on new chain tip set. */
void static UpdateTip(const CBlockIndex *pindexNew, const CChainParams &chainParams)
    EXCLUSIVE_LOCKS_REQUIRED(::cs_main) {
    // New best block
    mempool.AddTransactionsUpdated(1);

    {
        LOCK(g_best_block_mutex);
        g_best_block = pindexNew->GetBlockHash();
        g_best_block_cv.notify_all();
    }

    std::string warningMessages;
    if (!::ChainstateActive().IsInitialBlockDownload()) {
        int nUpgraded = 0;
        const CBlockIndex *pindex = pindexNew;
        for (int bit = 0; bit < VERSIONBITS_NUM_BITS; bit++) {
            WarningBitsConditionChecker checker(chainParams, bit);
            ThresholdState state = checker.GetStateFor(pindex, chainParams.GetConsensus(), warningcache[bit]);
            if (state == ThresholdState::ACTIVE || state == ThresholdState::LOCKED_IN) {
                const std::string strWarning =
                    strprintf(_("Warning: unknown new rules activated (versionbit %i)").translated, bit);
                if (state == ThresholdState::ACTIVE) {
                    DoWarning(strWarning);
                } else {
                    AppendWarning(warningMessages, strWarning);
                }
            }
        }
        // Check the version of the last 100 blocks to see if we need to upgrade:
        for (int i = 0; i < 100 && pindex != nullptr; i++) {
            int32_t nExpectedVersion = ComputeBlockVersion(pindex->pprev, chainParams.GetConsensus());
            if (pindex->nVersion > VERSIONBITS_LAST_OLD_BLOCK_VERSION && (pindex->nVersion & ~nExpectedVersion) != 0) {
                ++nUpgraded;
            }
            pindex = pindex->pprev;
        }
        if (nUpgraded > 0) {
            AppendWarning(warningMessages,
                          strprintf(_("%d of last 100 blocks have unexpected version").translated, nUpgraded));
        }
    }

    static int64_t lastTipTime = 0;
    auto currentTime = GetSystemTimeInSeconds();
    if (!warningMessages.empty() || !::ChainstateActive().IsInitialBlockDownload() || lastTipTime < currentTime - 20) {
        lastTipTime = currentTime;
        LogPrintf("%s: height=%d hash=%s date='%s' tx=%lu log2_work=%#.8g progress=%f",
                  __func__, /* Continued */
                  pindexNew->nHeight,
                  pindexNew->GetBlockHash().ToString(),
                  FormatISO8601DateTime(pindexNew->GetBlockTime()),
                  (unsigned long)pindexNew->nChainTx,
                  log(pindexNew->nChainWork.getdouble()) / log(2.0),
                  GuessVerificationProgress(chainParams.TxData(), pindexNew));
        if (!warningMessages.empty()) {
            LogPrintf(" warning='%s'", warningMessages); /* Continued */
        }
        LogPrintf("\n");
    }
}

static bool BlockchainNearTip(const int64_t blockTime) {
    return blockTime > (GetTime() - nMaxTipAge);
}

/** Disconnect m_chain's tip.
 * After calling, the mempool will be in an inconsistent state, with
 * transactions from disconnected blocks being added to disconnectpool.  You
 * should make the mempool consistent again by calling UpdateMempoolForReorg.
 * with cs_main held.
 *
 * If disconnectpool is nullptr, then no disconnected transactions are added to
 * disconnectpool (note that the caller is responsible for mempool consistency
 * in any case).
 */
bool CChainState::DisconnectTip(CValidationState &state,
                                const CChainParams &chainparams,
                                DisconnectedBlockTransactions *disconnectpool) {
    m_disconnectTip = true;
    CBlockIndex *pindexDelete = m_chain.Tip();
    assert(pindexDelete);
    // Read block from disk.
    std::shared_ptr<CBlock> pblock = std::make_shared<CBlock>();
    CBlock &block = *pblock;
    if (!ReadBlockFromDisk(block, pindexDelete, chainparams.GetConsensus())) {
        m_disconnectTip = false;
        return error("DisconnectTip(): Failed to read block");
    }
    // Apply the block atomically to the chain state.
    int64_t nStart = GetTimeMicros();
    {
        CCoinsViewCache view(&CoinsTip());
        CCustomCSView mnview(*pcustomcsview, paccountHistoryDB.get(), pburnHistoryDB.get(), pvaultHistoryDB.get());
        assert(view.GetBestBlock() == pindexDelete->GetBlockHash());
        std::vector<CAnchorConfirmMessage> disconnectedConfirms;
        if (DisconnectBlock(block, pindexDelete, view, mnview, disconnectedConfirms) != DISCONNECT_OK) {
            m_disconnectTip = false;
            return error("DisconnectTip(): DisconnectBlock %s failed", pindexDelete->GetBlockHash().ToString());
        }

        if (block.vtx[0]->vout.size() > 1 && XVM::TryFrom(block.vtx[0]->vout[1].scriptPubKey)) {
            XResultThrowOnErr(evm_try_disconnect_latest_block(result));
        }

        if (gArgs.GetBoolArg("-oceanarchive", DEFAULT_OCEAN_INDEXER_ENABLED) ||
            gArgs.GetBoolArg("-expr-oceanarchive", DEFAULT_OCEAN_INDEXER_ENABLED)) {
            const UniValue b = blockToJSON(mnview, block, pindexDelete, pindexDelete, true, 2);
            XResultStatusLogged(ocean_invalidate_block(result, b.write()));
        }

        bool flushed = view.Flush() && mnview.Flush() && mnview.GetHistoryWriters().FlushDB();
        assert(flushed);

        if (!disconnectedConfirms.empty()) {
            for (const auto &confirm : disconnectedConfirms) {
                panchorAwaitingConfirms->Add(confirm);
            }
            // we do not clear ALL votes (even they are stale) for the case of rapid tip changing. At least, they'll be
            // deleted after their rewards
            if (!IsInitialBlockDownload()) {
                panchorAwaitingConfirms->ReVote();
            }
        }
    }
    LogPrint(BCLog::BENCH, "- Disconnect block: %.2fms\n", (GetTimeMicros() - nStart) * MILLI);
    {
        // Prune locks that began at or after the tip should be moved backward so
        // they get a chance to reorg.
        const int max_height_first{pindexDelete->nHeight - 1};
        WITH_LOCK(cs_main, {
            for (auto &prune_lock : g_blockman.m_prune_locks) {
                if (prune_lock.second.height_first <= max_height_first) continue;

                prune_lock.second.height_first = max_height_first;
                LogPrint(BCLog::PRUNE, "%s prune lock moved back to %d\n", prune_lock.first, max_height_first);
            }
        });
    }
    // Write the chain state to disk, if necessary.
    if (!FlushStateToDisk(chainparams, state, FlushStateMode::IF_NEEDED)) {
        m_disconnectTip = false;
        return false;
    }

    if (disconnectpool) {
        // Save transactions to re-add to mempool at end of reorg
        for (auto it = block.vtx.rbegin(); it != block.vtx.rend(); ++it) {
            disconnectpool->addTransaction(*it);
        }
        while (disconnectpool->DynamicMemoryUsage() > MAX_DISCONNECTED_TX_POOL_SIZE * 1000) {
            // Drop the earliest entry, and remove its children from the mempool.
            auto it = disconnectpool->queuedTx.get<insertion_order>().begin();
            mempool.removeRecursive(**it, MemPoolRemovalReason::REORG);
            disconnectpool->removeEntry(it);
        }
    }

    m_chain.SetTip(pindexDelete->pprev);

    UpdateTip(pindexDelete->pprev, chainparams);

    SetLastValidatedHeight(pindexDelete->pprev->nHeight);

    // DisconnectTip might be called before psnapshotManager has been initialised
    // as part of start-up so check psnapshotManager before using it.
    if (psnapshotManager) {
        psnapshotManager->SetBlockSnapshots(pcustomcsview->GetStorage(),
                                            paccountHistoryDB.get(),
                                            pvaultHistoryDB.get(),
                                            pindexDelete->pprev,
                                            BlockchainNearTip(pindexDelete->pprev->GetBlockTime()));
    }

    // Let wallets know transactions went from 1-confirmed to
    // 0-confirmed or conflicted:
    GetMainSignals().BlockDisconnected(pblock);
    m_disconnectTip = false;
    return true;
}

static int64_t nTimeReadFromDisk = 0;
static int64_t nTimeConnectTotal = 0;
static int64_t nTimeFlush = 0;
static int64_t nTimeChainState = 0;
static int64_t nTimePostConnect = 0;

struct PerBlockConnectTrace {
    CBlockIndex *pindex = nullptr;
    std::shared_ptr<const CBlock> pblock;
    std::shared_ptr<std::vector<CTransactionRef>> conflictedTxs;
    PerBlockConnectTrace()
        : conflictedTxs(std::make_shared<std::vector<CTransactionRef>>()) {}
};
/**
 * Used to track blocks whose transactions were applied to the UTXO state as a
 * part of a single ActivateBestChainStep call.
 *
 * This class also tracks transactions that are removed from the mempool as
 * conflicts (per block) and can be used to pass all those transactions
 * through SyncTransaction.
 *
 * This class assumes (and asserts) that the conflicted transactions for a given
 * block are added via mempool callbacks prior to the BlockConnected() associated
 * with those transactions. If any transactions are marked conflicted, it is
 * assumed that an associated block will always be added.
 *
 * This class is single-use, once you call GetBlocksConnected() you have to throw
 * it away and make a new one.
 */
class ConnectTrace {
private:
    std::vector<PerBlockConnectTrace> blocksConnected;
    CTxMemPool &pool;
    boost::signals2::scoped_connection m_connNotifyEntryRemoved;

public:
    explicit ConnectTrace(CTxMemPool &_pool)
        : blocksConnected(1),
          pool(_pool) {
        m_connNotifyEntryRemoved = pool.NotifyEntryRemoved.connect(
            std::bind(&ConnectTrace::NotifyEntryRemoved, this, std::placeholders::_1, std::placeholders::_2));
    }

    void BlockConnected(CBlockIndex *pindex, std::shared_ptr<const CBlock> pblock) {
        assert(!blocksConnected.back().pindex);
        assert(pindex);
        assert(pblock);
        blocksConnected.back().pindex = pindex;
        blocksConnected.back().pblock = std::move(pblock);
        blocksConnected.emplace_back();
    }

    std::vector<PerBlockConnectTrace> &GetBlocksConnected() {
        // We always keep one extra block at the end of our list because
        // blocks are added after all the conflicted transactions have
        // been filled in. Thus, the last entry should always be an empty
        // one waiting for the transactions from the next block. We pop
        // the last entry here to make sure the list we return is sane.
        assert(!blocksConnected.back().pindex);
        assert(blocksConnected.back().conflictedTxs->empty());
        blocksConnected.pop_back();
        return blocksConnected;
    }

    void NotifyEntryRemoved(CTransactionRef txRemoved, MemPoolRemovalReason reason) {
        assert(!blocksConnected.back().pindex);
        if (reason == MemPoolRemovalReason::CONFLICT) {
            blocksConnected.back().conflictedTxs->emplace_back(std::move(txRemoved));
        }
    }
};

/**
 * Connect a new block to m_chain. pblock is either nullptr or a pointer to a CBlock
 * corresponding to pindexNew, to bypass loading it again from disk.
 *
 * The block is added to connectTrace if connection succeeds.
 */
bool CChainState::ConnectTip(CValidationState &state,
                             const CChainParams &chainparams,
                             CBlockIndex *pindexNew,
                             const std::shared_ptr<const CBlock> &pblock,
                             ConnectTrace &connectTrace,
                             DisconnectedBlockTransactions &disconnectpool) {
    assert(pindexNew->pprev == m_chain.Tip());
    // Read block from disk.
    int64_t nTime1 = GetTimeMicros();
    std::shared_ptr<const CBlock> pthisBlock;
    if (!pblock) {
        std::shared_ptr<CBlock> pblockNew = std::make_shared<CBlock>();
        if (!ReadBlockFromDisk(*pblockNew, pindexNew, chainparams.GetConsensus())) {
            return AbortNode(state, "Failed to read block");
        }
        pthisBlock = pblockNew;
    } else {
        pthisBlock = pblock;
    }
    const CBlock &blockConnecting = *pthisBlock;
    // Apply the block atomically to the chain state.
    int64_t nTime2 = GetTimeMicros();
    nTimeReadFromDisk += nTime2 - nTime1;
    int64_t nTime3;
    LogPrint(BCLog::BENCH,
             "  - Load block from disk: %.2fms [%.2fs]\n",
             (nTime2 - nTime1) * MILLI,
             nTimeReadFromDisk * MICRO);
    {
        CCoinsViewCache view(&CoinsTip());
        CCustomCSView mnview(*pcustomcsview, paccountHistoryDB.get(), pburnHistoryDB.get(), pvaultHistoryDB.get());
        bool rewardedAnchors{};
        auto invalidStateReturn = [&](CValidationState &s, CBlockIndex *p, CCustomCSView &m) {
            if (s.IsInvalid()) {
                InvalidBlockFound(p, s);
            }
            return error("ConnectBlock %s failed, %s", p->GetBlockHash().ToString(), FormatStateMessage(s));
        };

        bool rv = ConnectBlock(blockConnecting, state, pindexNew, view, mnview, chainparams, rewardedAnchors, false);
        GetMainSignals().BlockChecked(blockConnecting, state);
        if (!rv) {
            return invalidStateReturn(state, pindexNew, mnview);
        }

        nTime3 = GetTimeMicros();
        nTimeConnectTotal += nTime3 - nTime2;
        LogPrint(BCLog::BENCH,
                 "  - Connect total: %.2fms [%.2fs (%.2fms/blk)]\n",
                 (nTime3 - nTime2) * MILLI,
                 nTimeConnectTotal * MICRO,
                 nTimeConnectTotal * MILLI / nBlocksTotal);

        bool flushed = view.Flush() && mnview.Flush();
        assert(flushed);
        if (!IsInitialBlockDownload()) {
            if (!mnview.GetHistoryWriters().FlushDB()) {
                return AbortNode(state, "Failed to write history db to disk");
            }
        }

        // Delete all other confirms from memory
        if (rewardedAnchors) {
            std::vector<uint256> oldConfirms;
            panchorAwaitingConfirms->ForEachConfirm([&oldConfirms](const CAnchorConfirmMessage &confirm) {
                oldConfirms.push_back(confirm.btcTxHash);
                return true;
            });

            for (const auto &confirm : oldConfirms) {
                panchorAwaitingConfirms->EraseAnchor(confirm);
            }
        }
    }
    int64_t nTime4 = GetTimeMicros();
    nTimeFlush += nTime4 - nTime3;
    LogPrint(BCLog::BENCH,
             "  - Flush: %.2fms [%.2fs (%.2fms/blk)]\n",
             (nTime4 - nTime3) * MILLI,
             nTimeFlush * MICRO,
             nTimeFlush * MILLI / nBlocksTotal);
    // Write the chain state to disk, if necessary.
    if (!FlushStateToDisk(chainparams, state, FlushStateMode::IF_NEEDED)) {
        return false;
    }
    int64_t nTime5 = GetTimeMicros();
    nTimeChainState += nTime5 - nTime4;
    LogPrint(BCLog::BENCH,
             "  - Writing chainstate: %.2fms [%.2fs (%.2fms/blk)]\n",
             (nTime5 - nTime4) * MILLI,
             nTimeChainState * MICRO,
             nTimeChainState * MILLI / nBlocksTotal);
    // Remove conflicting transactions from the mempool.;
    mempool.removeForBlock(blockConnecting.vtx, pindexNew->nHeight);
    disconnectpool.removeForBlock(blockConnecting.vtx);
    // Update m_chain & related variables.
    m_chain.SetTip(pindexNew);
    UpdateTip(pindexNew, chainparams);

    // Update teams every anchoringTeamChange number of blocks
    if (pindexNew->nHeight >= Params().GetConsensus().DF6DakotaHeight &&
        pindexNew->nHeight % Params().GetConsensus().mn.anchoringTeamChange == 0) {
        pcustomcsview->CalcAnchoringTeams(blockConnecting.stakeModifier, pindexNew);

        // Delete old and now invalid anchor confirms
        panchorAwaitingConfirms->Clear();

        // Revote to pay any unrewarded anchor confirms
        if (!IsInitialBlockDownload()) {
            panchorAwaitingConfirms->ReVote();
        }
    }

    SetLastValidatedHeight(pindexNew->nHeight);

    // Re-evaluate pindexBestHeader now that pindexNew is validated (BLOCK_VALID_SCRIPTS).
    // If a forged high-work fork at the previous tip temporarily won the tie-break,
    // advancing the anchored height snaps pindexBestHeader back to the honest chain.
    // Do NOT call NotifyHeaderTip() here (it is LOCKS_EXCLUDED(cs_main)); ActivateBestChain()
    // emits the notification outside cs_main.
    if (IsBetterHeaderTip(pindexNew, pindexBestHeader, m_chain.Tip(), m_blockman.GetHeaderTipMode())) {
        pindexBestHeader = pindexNew;
    }

    // ConnectTip might be called before psnapshotManager has been initialised
    // as part of start-up so check psnapshotManager before using it.
    if (psnapshotManager) {
        psnapshotManager->SetBlockSnapshots(pcustomcsview->GetStorage(),
                                            paccountHistoryDB.get(),
                                            pvaultHistoryDB.get(),
                                            pindexNew,
                                            BlockchainNearTip(pindexNew->GetBlockTime()));
    }

    int64_t nTime6 = GetTimeMicros();
    nTimePostConnect += nTime6 - nTime5;
    nTimeTotal += nTime6 - nTime1;
    LogPrint(BCLog::BENCH,
             "  - Connect postprocess: %.2fms [%.2fs (%.2fms/blk)]\n",
             (nTime6 - nTime5) * MILLI,
             nTimePostConnect * MICRO,
             nTimePostConnect * MILLI / nBlocksTotal);
    LogPrint(BCLog::BENCH,
             "- Connect block: %.2fms [%.2fs (%.2fms/blk)]\n",
             (nTime6 - nTime1) * MILLI,
             nTimeTotal * MICRO,
             nTimeTotal * MILLI / nBlocksTotal);

    if (LogAcceptCategory(BCLog::CONNECT)) {
        LogPrintf("ConnectTip: %s\n", blockToJSON(*pcustomcsview, *pthisBlock, pindexNew, pindexNew, true, 4).write(2));
    }
    connectTrace.BlockConnected(pindexNew, std::move(pthisBlock));
    return true;
}

/**
 * Return the tip of the chain with the most work in it, that isn't
 * known to be invalid (it's however far from certain to be valid).
 */
CBlockIndex *CChainState::FindMostWorkChain() {
    do {
        CBlockIndex *pindexNew = nullptr;

        // Find the best candidate header.
        {
            std::set<CBlockIndex *, CBlockIndexWorkComparator>::reverse_iterator it = setBlockIndexCandidates.rbegin();
            if (it == setBlockIndexCandidates.rend()) {
                return nullptr;
            }
            pindexNew = *it;
        }

        // Check whether all blocks on the path between the currently active chain and the candidate are valid.
        // Just going until the active chain is an optimization, as we know all blocks in it are valid already.
        CBlockIndex *pindexTest = pindexNew;
        bool fInvalidAncestor = false;
        while (pindexTest && !m_chain.Contains(pindexTest)) {
            assert(pindexTest->HaveTxsDownloaded() || pindexTest->nHeight == 0);

            // Pruned nodes may have entries in setBlockIndexCandidates for
            // which block files have been deleted.  Remove those as candidates
            // for the most work chain if we come across them; we can't switch
            // to a chain unless we have all the non-active-chain parent blocks.
            bool fFailedChain = pindexTest->nStatus & BLOCK_FAILED_MASK;
            bool fMissingData = !(pindexTest->nStatus & BLOCK_HAVE_DATA);
            if (fFailedChain || fMissingData) {
                // Candidate chain is not usable (either invalid or missing data)
                if (fFailedChain && !IsLegacyBalanceOverflowChain(pindexNew) &&
                    (pindexBestInvalid == nullptr || pindexNew->nChainWork > pindexBestInvalid->nChainWork)) {
                    pindexBestInvalid = pindexNew;
                }
                CBlockIndex *pindexFailed = pindexNew;
                // Remove the entire chain from the set.
                while (pindexTest != pindexFailed) {
                    if (fFailedChain) {
                        pindexFailed->nStatus |= BLOCK_FAILED_CHILD;
                    } else if (fMissingData) {
                        // If we're missing data, then add back to m_blocks_unlinked,
                        // so that if the block arrives in the future we can try adding
                        // to setBlockIndexCandidates again.
                        m_blockman.m_blocks_unlinked.insert(std::make_pair(pindexFailed->pprev, pindexFailed));
                    }
                    setBlockIndexCandidates.erase(pindexFailed);
                    pindexFailed = pindexFailed->pprev;
                }
                setBlockIndexCandidates.erase(pindexTest);
                fInvalidAncestor = true;
                break;
            }
            pindexTest = pindexTest->pprev;
        }
        if (!fInvalidAncestor) {
            return pindexNew;
        }
    } while (true);
}

/** Delete all entries in setBlockIndexCandidates that are worse than the current tip. */
void CChainState::PruneBlockIndexCandidates() {
    // Note that we can't delete the current block itself, as we may need to return to it later in case a
    // reorganization to a better block fails.
    std::set<CBlockIndex *, CBlockIndexWorkComparator>::iterator it = setBlockIndexCandidates.begin();
    while (it != setBlockIndexCandidates.end() && setBlockIndexCandidates.value_comp()(*it, m_chain.Tip())) {
        setBlockIndexCandidates.erase(it++);
    }
    // Either the current tip or a successor of it we're working towards is left in setBlockIndexCandidates.
    if (setBlockIndexCandidates.empty()) {
        throw std::runtime_error("ERROR:: Data corruption detected. Please resync or use a snapshot");
    }
    //    LogPrintf("TRACE PruneBlockIndexCandidates() after: setBlockIndexCandidates: %i\n",
    //    setBlockIndexCandidates.size());
}

//! Returns last CBlockIndex* that is a checkpoint
static CBlockIndex *GetLastCheckpoint(const CCheckpointData &data) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
    const MapCheckpoints &checkpoints = data.mapCheckpoints;

    for (const MapCheckpoints::value_type &i : reverse_iterate(checkpoints)) {
        const uint256 &hash = i.second;
        CBlockIndex *pindex = LookupBlockIndex(hash);
        if (pindex) {
            return pindex;
        }
    }
    return nullptr;
}

/**
 * Try to make some progress towards making pindexMostWork the active block.
 * pblock is either nullptr or a pointer to a CBlock corresponding to pindexMostWork.
 */
bool CChainState::ActivateBestChainStep(CValidationState &state,
                                        const CChainParams &chainparams,
                                        CBlockIndex *pindexMostWork,
                                        const std::shared_ptr<const CBlock> &pblock,
                                        bool &fInvalidFound,
                                        ConnectTrace &connectTrace) {
    AssertLockHeld(cs_main);

    const CBlockIndex *pindexOldTip = m_chain.Tip();
    const CBlockIndex *pindexFork = m_chain.FindFork(pindexMostWork);

    // Disconnect active blocks which are no longer in the best chain.
    bool fBlocksDisconnected = false;
    DisconnectedBlockTransactions disconnectpool;
    auto disconnectBlocksTo = [&](const CBlockIndex *pindex) -> bool {
        while (m_chain.Tip() && m_chain.Tip() != pindex) {
            if (!DisconnectTip(state, chainparams, &disconnectpool)) {
                // This is likely a fatal error, but keep the mempool consistent,
                // just in case. Only remove from the mempool in this case.
                UpdateMempoolForReorg(disconnectpool, false);

                // If we're unable to disconnect a block during normal operation,
                // then that is a failure of our local system -- we should abort
                // rather than stay on a less work chain.
                return AbortNode(state, "Failed to disconnect block; see debug.log for details");
            }
            fBlocksDisconnected = true;

            if (ShutdownRequested()) {
                break;
            }
        }
        return true;
    };

    if (!disconnectBlocksTo(pindexFork)) {
        return false;
    }

    // Build list of new blocks to connect.
    std::vector<CBlockIndex *> vpindexToConnect;
    bool fContinue = true;
    int nHeight = pindexFork ? pindexFork->nHeight : -1;
    while (fContinue && nHeight != pindexMostWork->nHeight) {
        // Don't iterate the entire list of potential improvements toward the best tip, as we likely only need
        // a few blocks along the way.
        int nTargetHeight = std::min(nHeight + 32, pindexMostWork->nHeight);
        vpindexToConnect.clear();
        vpindexToConnect.reserve(nTargetHeight - nHeight);
        CBlockIndex *pindexIter = pindexMostWork->GetAncestor(nTargetHeight);
        while (pindexIter && pindexIter->nHeight != nHeight) {
            vpindexToConnect.push_back(pindexIter);
            pindexIter = pindexIter->pprev;
        }
        nHeight = nTargetHeight;

        // Connect new blocks.
        for (CBlockIndex *pindexConnect : reverse_iterate(vpindexToConnect)) {
            state = CValidationState();
            if (!ConnectTip(state,
                            chainparams,
                            pindexConnect,
                            pindexConnect == pindexMostWork ? pblock : std::shared_ptr<const CBlock>(),
                            connectTrace,
                            disconnectpool)) {
                if (state.IsInvalid()) {
                    fContinue = false;
                    if (state.GetRejectReason() == "high-hash" ||
                        (pindexConnect == pindexMostWork &&
                         pindexConnect->nHeight >= chainparams.GetConsensus().DF13FortCanningParkHeight &&
                         state.GetDebugMessage() == "bad-custom-tx")) {
                        UpdateMempoolForReorg(disconnectpool, false);
                        return false;
                    }
                    fInvalidFound = true;
                    InvalidChainFound(vpindexToConnect.front());
                    if (state.GetReason() == ValidationInvalidReason::BLOCK_MUTATED) {
                        // prior DF8EunosHeight we shoutdown node on mutated block
                        if (ShutdownRequested()) {
                            return false;
                        }
                        // now block cannot be part of blockchain either
                        // but it can be produced by outdated/malicious masternode
                        // so we should not shutdown entire network
                        if (auto blockIndex = ChainActive()[vpindexToConnect.front()->nHeight]) {
                            auto checkPoint = GetLastCheckpoint(chainparams.Checkpoints());
                            if (checkPoint && blockIndex->nHeight > checkPoint->nHeight) {
                                disconnectBlocksTo(blockIndex);
                            }
                        }
                    }
                    if (pindexConnect == pindexMostWork &&
                        (pindexConnect->nHeight < chainparams.GetConsensus().DF8EunosHeight ||
                         state.GetDebugMessage() == "bad-custom-tx")) {
                        // NOTE: Invalidate blocks back to last checkpoint
                        auto &checkpoints = chainparams.Checkpoints().mapCheckpoints;
                        // calculate the latest suitable checkpoint block height
                        auto checkpointIt = checkpoints.lower_bound(pindexConnect->nHeight);
                        auto fallbackCheckpointBlockHeight =
                            (checkpointIt != checkpoints.begin()) ? (--checkpointIt)->first : 0;

                        CBlockIndex *blockIndex = nullptr;
                        // check spv and anchors are available and try it first
                        if (spv::pspv && panchors) {
                            auto fallbackAnchor = panchors->GetLatestAnchorUpToDeFiHeight(pindexConnect->nHeight);
                            if (fallbackAnchor &&
                                (fallbackAnchor->anchor.height > static_cast<THeight>(fallbackCheckpointBlockHeight))) {
                                blockIndex = LookupBlockIndex(fallbackAnchor->anchor.blockHash);
                            }
                        }
                        if (!blockIndex &&
                            fallbackCheckpointBlockHeight > 0) {  // it doesn't makes sense backward to genesis
                            blockIndex = LookupBlockIndex(checkpointIt->second);
                        }
                        // fallback
                        if (blockIndex) {
                            if (!disconnectBlocksTo(blockIndex)) {
                                return false;
                            }
                        }
                    }
                    break;
                } else {
                    // A system error occurred (disk space, database error, ...).
                    // Make the mempool consistent with the current tip, just in case
                    // any observers try to use it before shutdown.
                    UpdateMempoolForReorg(disconnectpool, false);
                    return false;
                }
            } else {
                PruneBlockIndexCandidates();
                if (!pindexOldTip || m_chain.Tip()->nChainWork > pindexOldTip->nChainWork) {
                    // We're in a better position than we were. Return temporarily to release the lock.
                    fContinue = false;
                    break;
                }
            }
        }
    }

    if (fBlocksDisconnected) {
        // If any blocks were disconnected, disconnectpool may be non empty.  Add
        // any disconnected transactions back to the mempool.
        UpdateMempoolForReorg(disconnectpool, true);
    }
    mempool.xcheck(&CoinsTip(), pcustomcsview.get(), chainparams);

    // Callbacks/notifications for a new best chain.
    if (fInvalidFound) {
        CheckForkWarningConditionsOnNewFork(vpindexToConnect.back());
    } else {
        CheckForkWarningConditions();
    }

    return true;
}

static bool NotifyHeaderTip() LOCKS_EXCLUDED(cs_main) {
    bool fNotify = false;
    bool fInitialBlockDownload = false;
    static CBlockIndex *pindexHeaderOld = nullptr;
    CBlockIndex *pindexHeader = nullptr;
    {
        LOCK(cs_main);
        pindexHeader = pindexBestHeader;

        if (pindexHeader != pindexHeaderOld) {
            fNotify = true;
            fInitialBlockDownload = ::ChainstateActive().IsInitialBlockDownload();
            pindexHeaderOld = pindexHeader;
        }
    }
    // Send block tip changed notifications without cs_main
    if (fNotify) {
        uiInterface.NotifyHeaderTip(fInitialBlockDownload, pindexHeader);
    }
    return fNotify;
}

static void LimitValidationInterfaceQueue() LOCKS_EXCLUDED(cs_main) {
    AssertLockNotHeld(cs_main);

    if (GetMainSignals().CallbacksPending() > 10) {
        SyncWithValidationInterfaceQueue();
    }
}

/**
 * Make the best chain active, in multiple steps. The result is either failure
 * or an activated best chain. pblock is either nullptr or a pointer to a block
 * that is already loaded (to avoid loading it again from disk).
 *
 * ActivateBestChain is split into steps (see ActivateBestChainStep) so that
 * we avoid holding cs_main for an extended period of time; the length of this
 * call may be quite long during reindexing or a substantial reorg.
 */
bool CChainState::ActivateBestChain(CValidationState &state,
                                    const CChainParams &chainparams,
                                    std::shared_ptr<const CBlock> pblock) {
    // Note that while we're often called here from ProcessNewBlock, this is
    // far from a guarantee. Things in the P2P/RPC will often end up calling
    // us in the middle of ProcessNewBlock - do not assume pblock is set
    // sanely for performance or correctness!
    AssertLockNotHeld(cs_main);

    // ABC maintains a fair degree of expensive-to-calculate internal state
    // because this function periodically releases cs_main so that it does not lock up other threads for too long
    // during large connects - and to allow for e.g. the callback queue to drain
    // we use m_cs_chainstate to enforce mutual exclusion so that only one caller may execute this function at a time
    LOCK(m_cs_chainstate);

    CBlockIndex *pindexMostWork = nullptr;
    CBlockIndex *pindexNewTip = nullptr;
    int nStopAtHeight = gArgs.GetArg("-stopatheight", DEFAULT_STOPATHEIGHT);
    do {
        // Block until the validation queue drains. This should largely
        // never happen in normal operation, however may happen during
        // reindex, causing memory blowup if we run too far ahead.
        // Note that if a validationinterface callback ends up calling
        // ActivateBestChain this may lead to a deadlock! We should
        // probably have a DEBUG_LOCKORDER test for this in the future.
        LimitValidationInterfaceQueue();
        {
            LOCK2(cs_main,
                  ::mempool
                      .cs);  // Lock transaction pool for at least as long as it takes for connectTrace to be consumed
            CBlockIndex *starting_tip = m_chain.Tip();
            bool blocks_connected = false;
            do {
                // We absolutely may not unlock cs_main until we've made forward progress
                // (with the exception of shutdown due to hardware issues, low disk space, etc).
                ConnectTrace connectTrace(mempool);  // Destructed before cs_main is unlocked

                if (pindexMostWork == nullptr) {
                    pindexMostWork = FindMostWorkChain();
                }

                // Whether we have anything to do at all.
                if (pindexMostWork == nullptr || pindexMostWork == m_chain.Tip()) {
                    break;
                }

                bool fInvalidFound = false;
                std::shared_ptr<const CBlock> nullBlockPtr;
                if (!ActivateBestChainStep(
                        state,
                        chainparams,
                        pindexMostWork,
                        pblock && pblock->GetHash() == pindexMostWork->GetBlockHash() ? pblock : nullBlockPtr,
                        fInvalidFound,
                        connectTrace)) {
                    return false;
                }
                blocks_connected = true;

                if (fInvalidFound) {
                    // Wipe cache, we may need another branch now.
                    pindexMostWork = nullptr;
                }

                pindexNewTip = m_chain.Tip();

                for (const PerBlockConnectTrace &trace : connectTrace.GetBlocksConnected()) {
                    assert(trace.pblock && trace.pindex);
                    GetMainSignals().BlockConnected(trace.pblock, trace.pindex, trace.conflictedTxs);
                }
            } while (!m_chain.Tip() || (starting_tip && CBlockIndexWorkComparator()(m_chain.Tip(), starting_tip)));
            if (!blocks_connected) {
                return true;
            }

            const CBlockIndex *pindexFork = m_chain.FindFork(starting_tip);
            bool fInitialDownload = IsInitialBlockDownload();

            // Notify external listeners about the new tip.
            // Enqueue while holding cs_main to ensure that UpdatedBlockTip is called in the order in which blocks are
            // connected
            if (pindexFork != pindexNewTip) {
                // Notify ValidationInterface subscribers
                GetMainSignals().UpdatedBlockTip(pindexNewTip, pindexFork, fInitialDownload);

                // Always notify the UI if a new block tip was connected
                uiInterface.NotifyBlockTip(fInitialDownload, pindexNewTip);
            }
        }
        // When we reach this point, we switched to a new tip (stored in pindexNewTip).

        if (nStopAtHeight && pindexNewTip && pindexNewTip->nHeight >= nStopAtHeight) {
            StartShutdown();
        }

        // We check shutdown only after giving ActivateBestChainStep a chance to run once so that we
        // never shutdown before connecting the genesis block during LoadChainTip(). Previously this
        // caused an assert() failure during shutdown in such cases as the UTXO DB flushing checks
        // that the best block hash is non-null.
        if (ShutdownRequested()) {
            break;
        }
    } while (pindexNewTip != pindexMostWork);
    CheckBlockIndex(chainparams.GetConsensus());

    // Write changes periodically to disk, after relay.
    if (!FlushStateToDisk(chainparams, state, FlushStateMode::PERIODIC)) {
        return false;
    }

    return true;
}

bool ActivateBestChain(CValidationState &state, const CChainParams &chainparams, std::shared_ptr<const CBlock> pblock) {
    return ::ChainstateActive().ActivateBestChain(state, chainparams, std::move(pblock));
}

bool CChainState::PreciousBlock(CValidationState &state, const CChainParams &params, CBlockIndex *pindex) {
    {
        LOCK(cs_main);
        if (pindex->nChainWork < m_chain.Tip()->nChainWork) {
            // Nothing to do, this block is not at the tip.
            return true;
        }
        if (m_chain.Tip()->nChainWork > nLastPreciousChainwork) {
            // The chain has been extended since the last call, reset the counter.
            nBlockReverseSequenceId = -1;
        }
        nLastPreciousChainwork = m_chain.Tip()->nChainWork;
        setBlockIndexCandidates.erase(pindex);
        pindex->nSequenceId = nBlockReverseSequenceId;
        if (nBlockReverseSequenceId > std::numeric_limits<int32_t>::min()) {
            // We can't keep reducing the counter if somebody really wants to
            // call preciousblock 2**31-1 times on the same set of tips...
            nBlockReverseSequenceId--;
        }
        if (pindex->IsValid(BLOCK_VALID_TRANSACTIONS) && pindex->HaveTxsDownloaded()) {
            setBlockIndexCandidates.insert(pindex);
            PruneBlockIndexCandidates();
        }
    }

    return ActivateBestChain(state, params, std::shared_ptr<const CBlock>());
}
bool PreciousBlock(CValidationState &state, const CChainParams &params, CBlockIndex *pindex) {
    return ::ChainstateActive().PreciousBlock(state, params, pindex);
}

bool CChainState::InvalidateBlock(CValidationState &state, const CChainParams &chainparams, CBlockIndex *pindex) {
    // The genesis block can never be invalidated: doing so would leave the node without a
    // valid chain. Guard before any access to the block's predecessor (candidate loop below).
    assert(pindex);
    if (pindex->nHeight == 0) {
        state.Invalid(ValidationInvalidReason::CONSENSUS,
                      error("Cannot invalidate the genesis block"),
                      "genesis-block");
        return false;
    }

    CBlockIndex *to_mark_failed = pindex;
    bool pindex_was_in_chain = false;
    int disconnected = 0;

    // We do not allow ActivateBestChain() to run while InvalidateBlock() is
    // running, as that could cause the tip to change while we disconnect
    // blocks.
    LOCK(m_cs_chainstate);

    // We'll be acquiring and releasing cs_main below, to allow the validation
    // callbacks to run. However, we should keep the block index in a
    // consistent state as we disconnect blocks -- in particular we need to
    // add equal-work blocks to setBlockIndexCandidates as we disconnect.
    // To avoid walking the block index repeatedly in search of candidates,
    // build a map once so that we can look up candidate blocks by chain
    // work as we go.
    std::multimap<const arith_uint256, CBlockIndex *> candidate_blocks_by_work;

    {
        LOCK(cs_main);
        CBlockIndex *pcheckpoint = GetLastCheckpoint(chainparams.Checkpoints());
        if (pcheckpoint && pindex->nHeight <= pcheckpoint->nHeight) {
            return state.Invalid(ValidationInvalidReason::BLOCK_CHECKPOINT,
                                 error("Cannot invalidate block prior last checkpoint height %d", pcheckpoint->nHeight),
                                 "");
        }

        for (const auto &entry : m_blockman.m_block_index) {
            CBlockIndex *candidate = entry.second;
            // We don't need to put anything in our active chain into the
            // multimap, because those candidates will be found and considered
            // as we disconnect.
            // Instead, consider only non-active-chain blocks that have at
            // least as much work as where we expect the new tip to end up.
            if (!m_chain.Contains(candidate) && !CBlockIndexWorkComparator()(candidate, pindex->pprev) &&
                candidate->IsValid(BLOCK_VALID_TRANSACTIONS) && candidate->HaveTxsDownloaded()) {
                candidate_blocks_by_work.insert(std::make_pair(candidate->nChainWork, candidate));
            }
        }
    }

    // Disconnect (descendants of) pindex, and mark them invalid.
    while (true) {
        if (ShutdownRequested()) {
            break;
        }

        // Make sure the queue of validation callbacks doesn't grow unboundedly.
        LimitValidationInterfaceQueue();

        LOCK2(cs_main,
              ::mempool.cs);  // Lock for as long as disconnectpool is in scope to make sure UpdateMempoolForReorg is
                              // called after DisconnectTip without unlocking in between
        if (!m_chain.Contains(pindex)) {
            break;
        }
        pindex_was_in_chain = true;
        CBlockIndex *invalid_walk_tip = m_chain.Tip();

        // ActivateBestChain considers blocks already in m_chain
        // unconditionally valid already, so force disconnect away from it.
        DisconnectedBlockTransactions disconnectpool;
        bool ret = DisconnectTip(state, chainparams, &disconnectpool);
        // DisconnectTip will add transactions to disconnectpool.
        // Adjust the mempool to be consistent with the new tip, adding
        // transactions back to the mempool if disconnecting was successful,
        // and we're not doing a very deep invalidation (in which case
        // keeping the mempool up to date is probably futile anyway).
        UpdateMempoolForReorg(disconnectpool, /* fAddToMempool = */ (++disconnected <= 10) && ret);
        if (!ret) {
            return false;
        }
        assert(invalid_walk_tip->pprev == m_chain.Tip());
        if (disconnected % 1000 == 0) {
            LogPrintf("Rewinding the chain: %d blocks undone, now at height %d, target height %d. Do not stop the node.\n",
                      disconnected,
                      m_chain.Height(),
                      pindex->nHeight - 1);
        }

        // We immediately mark the disconnected blocks as invalid.
        // This prevents a case where pruned nodes may fail to invalidateblock
        // and be left unable to start as they have no tip candidates (as there
        // are no blocks that meet the "have data and are not invalid per
        // nStatus" criteria for inclusion in setBlockIndexCandidates).
        invalid_walk_tip->nStatus |= BLOCK_FAILED_VALID;
        setDirtyBlockIndex.insert(invalid_walk_tip);
        setBlockIndexCandidates.erase(invalid_walk_tip);
        setBlockIndexCandidates.insert(invalid_walk_tip->pprev);
        if (invalid_walk_tip->pprev == to_mark_failed && (to_mark_failed->nStatus & BLOCK_FAILED_VALID)) {
            // We only want to mark the last disconnected block as BLOCK_FAILED_VALID; its children
            // need to be BLOCK_FAILED_CHILD instead.
            to_mark_failed->nStatus = (to_mark_failed->nStatus ^ BLOCK_FAILED_VALID) | BLOCK_FAILED_CHILD;
            setDirtyBlockIndex.insert(to_mark_failed);
        }

        // Add any equal or more work headers to setBlockIndexCandidates
        auto candidate_it = candidate_blocks_by_work.lower_bound(invalid_walk_tip->pprev->nChainWork);
        while (candidate_it != candidate_blocks_by_work.end()) {
            if (!CBlockIndexWorkComparator()(candidate_it->second, invalid_walk_tip->pprev)) {
                setBlockIndexCandidates.insert(candidate_it->second);
                candidate_it = candidate_blocks_by_work.erase(candidate_it);
            } else {
                ++candidate_it;
            }
        }

        // Track the last disconnected block, so we can correct its BLOCK_FAILED_CHILD status in future
        // iterations, or, if it's the last one, call InvalidChainFound on it.
        to_mark_failed = invalid_walk_tip;
    }

    {
        LOCK(cs_main);
        if (m_chain.Contains(to_mark_failed)) {
            // If the to-be-marked invalid block is in the active chain, something is interfering and we can't proceed.
            return false;
        }

        // Mark pindex (or the last disconnected block) as invalid, even when it never was in the main chain
        to_mark_failed->nStatus |= BLOCK_FAILED_VALID;
        setDirtyBlockIndex.insert(to_mark_failed);
        setBlockIndexCandidates.erase(to_mark_failed);
        m_blockman.m_failed_blocks.insert(to_mark_failed);

        // The resulting new best tip may not be in setBlockIndexCandidates anymore, so
        // add it again.
        BlockMap::iterator it = m_blockman.m_block_index.begin();
        while (it != m_blockman.m_block_index.end()) {
            if (it->second->IsValid(BLOCK_VALID_TRANSACTIONS) && it->second->HaveTxsDownloaded() &&
                !setBlockIndexCandidates.value_comp()(it->second, m_chain.Tip())) {
                setBlockIndexCandidates.insert(it->second);
            }
            it++;
        }

        InvalidChainFound(to_mark_failed);

        // If pindexBestHeader itself was invalidated or descends from to_mark_failed,
        // recompute the best surviving header tip. Otherwise O(1) no-op.
        if (pindexBestHeader != nullptr &&
            ((pindexBestHeader->nStatus & BLOCK_FAILED_MASK) ||
             (pindexBestHeader->nHeight >= to_mark_failed->nHeight &&
              pindexBestHeader->GetAncestor(to_mark_failed->nHeight) == to_mark_failed))) {
            m_blockman.RecomputeBestHeader(m_chain.Tip());
        }
    }

    // Only notify about a new block tip if the active chain was modified.
    if (pindex_was_in_chain) {
        uiInterface.NotifyBlockTip(IsInitialBlockDownload(), to_mark_failed->pprev);
    }
    return true;
}

bool InvalidateBlock(CValidationState &state, const CChainParams &chainparams, CBlockIndex *pindex) {
    return ::ChainstateActive().InvalidateBlock(state, chainparams, pindex);
}

bool CChainState::EnforceMNVersionGate(CValidationState &state,
                                       const CChainParams &chainparams,
                                       bool fAllowRewind,
                                       int &nRewound) {
    nRewound = 0;
    const auto &consensus = chainparams.GetConsensus();
    if (consensus.nMNVersionGateHeight <= 0 ||
        consensus.nMNVersionGateHeight == std::numeric_limits<int>::max()) {
        return true;
    }

    CBlockIndex *pindexRewind = nullptr;
    size_t markedSideBlocks = 0;
    int nHeightBefore = 0;
    std::string rewindReasonDetail;

    {
        LOCK(cs_main);
        nHeightBefore = m_chain.Height();

        // 1. Collect all non-failed blocks at or above nMNVersionGateHeight that fail the gate.
        std::set<CBlockIndex *> violators;
        for (const auto &entry : m_blockman.m_block_index) {
            CBlockIndex *candidate = entry.second;
            if (!candidate || candidate->nHeight < consensus.nMNVersionGateHeight) {
                continue;
            }
            if (candidate->nStatus & BLOCK_FAILED_MASK) {
                continue;
            }
            if (!CheckMNVersionGate(candidate->nVersion, candidate->GetBlockTime(), candidate->nHeight, consensus)) {
                violators.insert(candidate);
            }
        }

        if (violators.empty()) {
            return true;
        }

        // 2. Find lowest-height violator on the active chain, if any.
        for (CBlockIndex *violator : violators) {
            if (m_chain.Contains(violator)) {
                if (!pindexRewind || violator->nHeight < pindexRewind->nHeight) {
                    pindexRewind = violator;
                }
            }
        }

        // Pre-flight fail-closed checks BEFORE mutating any block index state.
        if (pindexRewind != nullptr) {
            std::string rewindRejectReason;
            std::string rewindDebugMessage;
            CheckMNVersionGate(pindexRewind->nVersion,
                               pindexRewind->GetBlockTime(),
                               pindexRewind->nHeight,
                               consensus,
                               &rewindRejectReason,
                               &rewindDebugMessage);
            if (!rewindRejectReason.empty() && !rewindDebugMessage.empty()) {
                rewindReasonDetail = strprintf("%s: %s", rewindRejectReason, rewindDebugMessage);
            } else if (!rewindRejectReason.empty()) {
                rewindReasonDetail = rewindRejectReason;
            } else if (!rewindDebugMessage.empty()) {
                rewindReasonDetail = rewindDebugMessage;
            } else {
                rewindReasonDetail = "unknown";
            }

            if (!fAllowRewind) {
                return state.Invalid(
                    ValidationInvalidReason::CONSENSUS,
                    false,
                    "gate-rewind-disabled",
                    strprintf("The active chain has blocks from height %d that break the masternode version gate (%s), "
                              "and -autoreset=0 forbids the rewind. Remove -autoreset=0 to rewind to height %d",
                              pindexRewind->nHeight,
                              rewindReasonDetail,
                              pindexRewind->nHeight - 1));
            }
            for (const CBlockIndex *walk = m_chain.Tip();
                 walk != nullptr && walk->nHeight >= pindexRewind->nHeight;
                 walk = walk->pprev) {
                if (!(walk->nStatus & BLOCK_HAVE_DATA) || !(walk->nStatus & BLOCK_HAVE_UNDO)) {
                    return state.Invalid(
                        ValidationInvalidReason::CONSENSUS,
                        false,
                        "gate-rewind-no-data",
                        strprintf("Cannot rewind to height %d: the data of block %d is not on disk (pruned node?). "
                                  "Sync again from an upgraded node, or use a data folder from height %d or below",
                                  pindexRewind->nHeight - 1,
                                  walk->nHeight,
                                  pindexRewind->nHeight - 1));
                }
            }
        }

        // 3. Mark all non-active-chain violators as failed.
        // Include m_chain.Contains(violator->pprev) in fRoot so a side-branch violator
        // whose parent is on the active chain always has a BLOCK_FAILED_VALID root even
        // if InvalidateBlock() stops early (CheckBlockIndex invariant).
        std::vector<CBlockIndex *> newFailedRoots;
        for (CBlockIndex *violator : violators) {
            if (m_chain.Contains(violator)) {
                continue;
            }
            const bool fRoot = !violator->pprev || m_chain.Contains(violator->pprev) ||
                               (violators.count(violator->pprev) == 0 &&
                                !(violator->pprev->nStatus & BLOCK_FAILED_MASK));
            violator->nStatus |= fRoot ? BLOCK_FAILED_VALID : BLOCK_FAILED_CHILD;
            setDirtyBlockIndex.insert(violator);
            setBlockIndexCandidates.erase(violator);
            if (fRoot) {
                m_blockman.m_failed_blocks.insert(violator);
                newFailedRoots.push_back(violator);
            }
            ++markedSideBlocks;
        }

        // 4. Propagate BLOCK_FAILED_CHILD to any compliant non-active-chain descendants
        // of the newly failed side-branch roots.
        if (!newFailedRoots.empty()) {
            for (const auto &entry : m_blockman.m_block_index) {
                CBlockIndex *candidate = entry.second;
                if (!candidate || (candidate->nStatus & BLOCK_FAILED_MASK) || m_chain.Contains(candidate)) {
                    continue;
                }
                for (CBlockIndex *root : newFailedRoots) {
                    if (candidate->nHeight > root->nHeight &&
                        candidate->GetAncestor(root->nHeight) == root) {
                        candidate->nStatus |= BLOCK_FAILED_CHILD;
                        setDirtyBlockIndex.insert(candidate);
                        setBlockIndexCandidates.erase(candidate);
                        ++markedSideBlocks;
                        break;
                    }
                }
            }
        }

        if (markedSideBlocks > 0) {
            LogPrintf("Masternode version gate: marked %zu stored non-compliant side-branch block(s) at/above height %d as invalid.\n",
                      markedSideBlocks,
                      consensus.nMNVersionGateHeight);
            if (pindexBestHeader != nullptr && (pindexBestHeader->nStatus & BLOCK_FAILED_MASK) &&
                m_chain.Tip() != nullptr) {
                m_blockman.RecomputeBestHeader(m_chain.Tip());
            }
        }
    }

    if (pindexRewind == nullptr) {
        if (markedSideBlocks > 0) {
            if (!FlushStateToDisk(chainparams, state, FlushStateMode::ALWAYS)) {
                return false;
            }
        }
        return true;
    }

    // 5. Rewind active chain past the lowest-height violator and flush state to disk.
    const int nBlocksToRewind = nHeightBefore - pindexRewind->nHeight + 1;
    LogPrintf("Masternode version gate: rewinding %d block(s) from height %d to height %d "
              "(block %s failed the gate: %s). "
              "This can take a long time. Do not stop the node.\n",
              nBlocksToRewind,
              nHeightBefore,
              pindexRewind->nHeight - 1,
              pindexRewind->GetBlockHash().ToString(),
              rewindReasonDetail);

    const bool fInvalidated = InvalidateBlock(state, chainparams, pindexRewind);

    int nHeightAfter = 0;
    {
        LOCK(cs_main);
        nHeightAfter = m_chain.Height();
        nRewound = nHeightBefore - nHeightAfter;
        if (!fInvalidated || m_chain.Contains(pindexRewind)) {
            if (ShutdownRequested()) {
                LogPrintf("Masternode version gate: rewind interrupted by shutdown after %d block(s) (now at height %d).\n",
                          nRewound,
                          nHeightAfter);
                return false;
            }
            if (state.IsValid()) {
                state.Invalid(ValidationInvalidReason::CONSENSUS,
                              false,
                              "gate-rewind-failed",
                              strprintf("Failed to rewind active chain past height %d (current height %d)",
                                        pindexRewind->nHeight,
                                        nHeightAfter));
            }
            LogPrintf("Masternode version gate: InvalidateBlock failed: %s\n", FormatStateMessage(state));
            return false;
        }

        // Propagate BLOCK_FAILED_CHILD to any remaining non-active-chain descendants
        // of pindexRewind (e.g., compliant blocks built on top of the invalidated active chain).
        bool markedDescendant = false;
        for (const auto &entry : m_blockman.m_block_index) {
            CBlockIndex *candidate = entry.second;
            if (!candidate || (candidate->nStatus & BLOCK_FAILED_MASK) || m_chain.Contains(candidate)) {
                continue;
            }
            if (candidate->nHeight > pindexRewind->nHeight &&
                candidate->GetAncestor(pindexRewind->nHeight) == pindexRewind) {
                candidate->nStatus |= BLOCK_FAILED_CHILD;
                setDirtyBlockIndex.insert(candidate);
                setBlockIndexCandidates.erase(candidate);
                markedDescendant = true;
            }
        }
        if (markedDescendant && pindexBestHeader != nullptr &&
            (pindexBestHeader->nStatus & BLOCK_FAILED_MASK) && m_chain.Tip() != nullptr) {
            m_blockman.RecomputeBestHeader(m_chain.Tip());
        }
    }

    if (!FlushStateToDisk(chainparams, state, FlushStateMode::ALWAYS)) {
        return false;
    }

    LogPrintf("Masternode version gate: finished rewinding %d block(s) to height %d and flushed state to disk.\n",
              nRewound,
              nHeightAfter);
    return true;
}

bool EnforceMNVersionGate(CValidationState &state,
                          const CChainParams &chainparams,
                          bool fAllowRewind,
                          int &nRewound) {
    return ::ChainstateActive().EnforceMNVersionGate(state, chainparams, fAllowRewind, nRewound);
}

std::string FormatMNVersionGateInitError(const CValidationState &state) {
    const std::string &reason = state.GetRejectReason();
    if (reason == "gate-rewind-disabled" || reason == "gate-rewind-no-data") {
        return strprintf(
            "The chain could not be brought in line with the masternode version gate: %s. "
            "The node stops here so that it does not run on the old chain.",
            FormatStateMessage(state));
    }
    return strprintf(
        "The chain could not be brought in line with the masternode version gate: %s. "
        "The node stops here so that it does not run on the old chain. "
        "If the error repeats, restart with -reindex",
        FormatStateMessage(state));
}

void CChainState::ResetBlockFailureFlags(CBlockIndex *pindex) {
    AssertLockHeld(cs_main);

    int nHeight = pindex->nHeight;

    // Remove the invalidity flag from this block and all its descendants.
    BlockMap::iterator it = m_blockman.m_block_index.begin();
    while (it != m_blockman.m_block_index.end()) {
        if (!it->second->IsValid() && it->second->GetAncestor(nHeight) == pindex) {
            it->second->nStatus &= ~BLOCK_FAILED_MASK;
            setDirtyBlockIndex.insert(it->second);
            if (it->second->IsValid(BLOCK_VALID_TRANSACTIONS) && it->second->HaveTxsDownloaded() &&
                setBlockIndexCandidates.value_comp()(m_chain.Tip(), it->second)) {
                setBlockIndexCandidates.insert(it->second);
            }
            if (it->second == pindexBestInvalid) {
                // Reset invalid block marker if it was pointing to one of those.
                pindexBestInvalid = nullptr;
            }
            m_blockman.m_failed_blocks.erase(it->second);
        }
        it++;
    }

    // Remove the invalidity flag from all ancestors too.
    while (pindex != nullptr) {
        if (pindex->nStatus & BLOCK_FAILED_MASK) {
            pindex->nStatus &= ~BLOCK_FAILED_MASK;
            setDirtyBlockIndex.insert(pindex);
            m_blockman.m_failed_blocks.erase(pindex);
        }
        pindex = pindex->pprev;
    }
}

void ResetBlockFailureFlags(CBlockIndex *pindex) {
    return ::ChainstateActive().ResetBlockFailureFlags(pindex);
}

void BlockManager::NoteUnanchoredHeader(const CBlockIndex *pindex, int64_t peer_id) {
    AssertLockHeld(cs_main);
    if (m_unanchored_headers.emplace(pindex, peer_id).second) {
        ++m_unanchored_header_count;
    }
}

std::map<int64_t, int64_t> BlockManager::UnanchorHeaders(const CBlockIndex *tip) {
    AssertLockHeld(cs_main);
    std::map<int64_t, int64_t> unanchored;
    const CBlockIndex *pindex = tip;
    while (pindex != nullptr && pindex->nHeight > 0) {
        auto it = m_unanchored_headers.find(pindex);
        if (it != m_unanchored_headers.end()) {
            // The header is part of a chain that contains a validated block now,
            // it is not side chain material any more.
            ++unanchored[it->second];
            m_unanchored_headers.erase(it);
            --m_unanchored_header_count;
        }
        const CBlockIndex *pprev = pindex->pprev;
        // Everything below the last validated block is anchored already.
        if (pprev == nullptr || (pprev->nStatus & BLOCK_VALID_SCRIPTS)) {
            break;
        }
        pindex = pprev;
    }
    return unanchored;
}

bool ParseHeaderTipMode(const std::string &str, HeaderTipMode &mode) {
    if (str == "anchored") {
        mode = HeaderTipMode::ANCHORED;
        return true;
    }
    if (str == "chainwork") {
        mode = HeaderTipMode::CHAINWORK;
        return true;
    }
    return false;
}

int GetAnchoredHeight(const CBlockIndex *pindex, const CBlockIndex *active_tip, int max_walk_depth) {
    if (pindex == nullptr || (pindex->nStatus & BLOCK_FAILED_MASK)) {
        return 0;
    }
    if (pindex->IsValid(BLOCK_VALID_SCRIPTS)) {
        return pindex->nHeight;
    }
    // Active-chain fast path: O(log N) via pskip so honest headers-first IBD works
    // arbitrarily far ahead of active_tip without hitting the bounded walk limit.
    if (active_tip != nullptr && pindex->nHeight >= active_tip->nHeight) {
        const CBlockIndex *anc = pindex->GetAncestor(active_tip->nHeight);
        if (anc != nullptr && anc == active_tip) {
            return active_tip->nHeight;
        }
    }
    // Bounded pprev walk for non-active side chains or startup before active_tip is set.
    const CBlockIndex *p = pindex->pprev;
    for (int steps = 0; p != nullptr && steps < max_walk_depth; p = p->pprev, ++steps) {
        if (p->nStatus & BLOCK_FAILED_MASK) {
            return 0;
        }
        if (p->IsValid(BLOCK_VALID_SCRIPTS)) {
            return p->nHeight;
        }
    }
    return 0;
}

namespace {
bool IsBetterHeaderTipTieBreak(const CBlockIndex *candidate, const CBlockIndex *current) {
    if (candidate->nChainWork != current->nChainWork) {
        return candidate->nChainWork > current->nChainWork;
    }
    if (candidate->phashBlock != nullptr && current->phashBlock != nullptr) {
        return candidate->GetBlockHash() < current->GetBlockHash();
    }
    return candidate < current;
}
} // namespace

bool IsBetterHeaderTip(const CBlockIndex *candidate,
                       const CBlockIndex *current,
                       const CBlockIndex *active_tip,
                       HeaderTipMode mode) {
    if (candidate == nullptr) {
        return false;
    }
    if (current == nullptr) {
        return true;
    }
    if (candidate == current) {
        return false;
    }
    if (mode == HeaderTipMode::ANCHORED) {
        const int cand_anchored = GetAnchoredHeight(candidate, active_tip);
        const int curr_anchored = GetAnchoredHeight(current, active_tip);
        if (cand_anchored != curr_anchored) {
            return cand_anchored > curr_anchored;
        }
    }
    return IsBetterHeaderTipTieBreak(candidate, current);
}

void BlockManager::RecomputeBestHeader(const CBlockIndex *active_tip) {
    AssertLockHeld(cs_main);
    pindexBestHeader = nullptr;
    int best_anchored = 0;
    for (const auto &entry : m_block_index) {
        CBlockIndex *pindex = entry.second;
        if (!pindex->IsValid(BLOCK_VALID_TREE) || (pindex->nStatus & BLOCK_FAILED_MASK)) {
            continue;
        }
        if (pindexBestHeader != nullptr) {
            if (m_header_tip_mode == HeaderTipMode::ANCHORED) {
                // GetAnchoredHeight(pindex, active_tip) <= pindex->nHeight always holds,
                // so entries strictly below best_anchored cannot beat pindexBestHeader.
                if (pindex->nHeight < best_anchored) {
                    continue;
                }
            } else if (pindex->nChainWork < pindexBestHeader->nChainWork) {
                continue;
            }
        }
        bool has_failed_ancestor = false;
        for (const CBlockIndex *failed : m_failed_blocks) {
            if (pindex->nHeight >= failed->nHeight && pindex->GetAncestor(failed->nHeight) == failed) {
                has_failed_ancestor = true;
                break;
            }
        }
        if (has_failed_ancestor) {
            continue;
        }
        if (m_header_tip_mode == HeaderTipMode::ANCHORED) {
            const int cand_anchored = GetAnchoredHeight(pindex, active_tip);
            if (pindexBestHeader == nullptr ||
                cand_anchored > best_anchored ||
                (cand_anchored == best_anchored && IsBetterHeaderTipTieBreak(pindex, pindexBestHeader))) {
                pindexBestHeader = pindex;
                best_anchored = cand_anchored;
            }
        } else if (IsBetterHeaderTip(pindex, pindexBestHeader, active_tip, m_header_tip_mode)) {
            pindexBestHeader = pindex;
        }
    }
}

CBlockIndex *BlockManager::AddToBlockIndex(const CBlockHeader &block) {
    AssertLockHeld(cs_main);

    // Check for duplicate
    uint256 hash = block.GetHash();
    BlockMap::iterator it = m_block_index.find(hash);
    if (it != m_block_index.end()) {
        return it->second;
    }

    // Construct new block index object
    CBlockIndex *pindexNew = new CBlockIndex(block);
    // We assign the sequence id to blocks only when the full data is available,
    // to avoid miners withholding blocks but broadcasting headers, to get a
    // competitive advantage.
    pindexNew->nSequenceId = 0;
    BlockMap::iterator mi = m_block_index.insert(std::make_pair(hash, pindexNew)).first;
    pindexNew->phashBlock = &((*mi).first);
    BlockMap::iterator miPrev = m_block_index.find(block.hashPrevBlock);
    if (miPrev != m_block_index.end()) {
        pindexNew->pprev = (*miPrev).second;
        pindexNew->nHeight = pindexNew->pprev->nHeight + 1;
        pindexNew->BuildSkip();
    }
    pindexNew->nTimeMax =
        (pindexNew->pprev ? std::max(pindexNew->pprev->nTimeMax, pindexNew->nTime) : pindexNew->nTime);
    pindexNew->nChainWork = (pindexNew->pprev ? pindexNew->pprev->nChainWork : 0) + GetBlockProof(*pindexNew);
    pindexNew->RaiseValidity(BLOCK_VALID_TREE);
    if (IsBetterHeaderTip(pindexNew, pindexBestHeader, ::ChainActive().Tip(), m_header_tip_mode)) {
        pindexBestHeader = pindexNew;
    }

    setDirtyBlockIndex.insert(pindexNew);

    return pindexNew;
}

/** Mark a block as having its data received and checked (up to BLOCK_VALID_TRANSACTIONS). */
void CChainState::ReceivedBlockTransactions(const CBlock &block,
                                            CBlockIndex *pindexNew,
                                            const FlatFilePos &pos,
                                            const Consensus::Params &consensusParams) {
    pindexNew->nTx = block.vtx.size();
    pindexNew->nChainTx = 0;
    pindexNew->nFile = pos.nFile;
    pindexNew->nDataPos = pos.nPos;
    pindexNew->nUndoPos = 0;
    pindexNew->nStatus |= BLOCK_HAVE_DATA;
    if (IsWitnessEnabled(pindexNew->pprev, consensusParams)) {
        pindexNew->nStatus |= BLOCK_OPT_WITNESS;
    }
    pindexNew->RaiseValidity(BLOCK_VALID_TRANSACTIONS);
    setDirtyBlockIndex.insert(pindexNew);

    if (pindexNew->pprev == nullptr || pindexNew->pprev->HaveTxsDownloaded()) {
        // If pindexNew is the genesis block or all parents are BLOCK_VALID_TRANSACTIONS.
        std::deque<CBlockIndex *> queue;
        queue.push_back(pindexNew);

        // Recursively process any descendant blocks that now may be eligible to be connected.
        while (!queue.empty()) {
            CBlockIndex *pindex = queue.front();
            queue.pop_front();
            pindex->nChainTx = (pindex->pprev ? pindex->pprev->nChainTx : 0) + pindex->nTx;
            {
                LOCK(cs_nBlockSequenceId);
                pindex->nSequenceId = nBlockSequenceId++;
            }
            if (m_chain.Tip() == nullptr || !setBlockIndexCandidates.value_comp()(pindex, m_chain.Tip())) {
                setBlockIndexCandidates.insert(pindex);
                //                LogPrintf("TRACE ReceivedBlockTransactions() after: setBlockIndexCandidates: %i\n",
                //                setBlockIndexCandidates.size());
            }
            std::pair<std::multimap<CBlockIndex *, CBlockIndex *>::iterator,
                      std::multimap<CBlockIndex *, CBlockIndex *>::iterator>
                range = m_blockman.m_blocks_unlinked.equal_range(pindex);
            while (range.first != range.second) {
                std::multimap<CBlockIndex *, CBlockIndex *>::iterator it = range.first;
                queue.push_back(it->second);
                range.first++;
                m_blockman.m_blocks_unlinked.erase(it);
            }
        }
    } else {
        if (pindexNew->pprev && pindexNew->pprev->IsValid(BLOCK_VALID_TREE)) {
            m_blockman.m_blocks_unlinked.insert(std::make_pair(pindexNew->pprev, pindexNew));
        }
    }
}

static bool FindBlockPos(FlatFilePos &pos,
                         unsigned int nAddSize,
                         unsigned int nHeight,
                         uint64_t nTime,
                         bool fKnown = false) {
    LOCK(cs_LastBlockFile);

    // Use smaller blockfiles in test-only -fastprune mode - but avoid
    // the possibility of having a block not fit into the block file.
    uint64_t maxBlockFileSize{MaxBlockFileSize()};
    if (FastPruneEnabled() && nAddSize >= maxBlockFileSize) {
        // dynamically adjust the blockfile size to be larger than the added size
        maxBlockFileSize = static_cast<uint64_t>(nAddSize) + 1;
    }
    assert(nAddSize < maxBlockFileSize);

    unsigned int nFile = fKnown ? pos.nFile : nLastBlockFile;
    if (vinfoBlockFile.size() <= nFile) {
        vinfoBlockFile.resize(nFile + 1);
    }

    if (!fKnown) {
        while (static_cast<uint64_t>(vinfoBlockFile[nFile].nSize) + nAddSize >= maxBlockFileSize) {
            nFile++;
            if (vinfoBlockFile.size() <= nFile) {
                vinfoBlockFile.resize(nFile + 1);
            }
        }
        pos.nFile = nFile;
        pos.nPos = vinfoBlockFile[nFile].nSize;
    }

    if ((int)nFile != nLastBlockFile) {
        if (!fKnown) {
            LogPrintf("Leaving block file %i: %s\n", nLastBlockFile, vinfoBlockFile[nLastBlockFile].ToString());
        }
        FlushBlockFile(!fKnown);
        nLastBlockFile = nFile;
    }

    vinfoBlockFile[nFile].AddBlock(nHeight, nTime);
    if (fKnown) {
        vinfoBlockFile[nFile].nSize = std::max(pos.nPos + nAddSize, vinfoBlockFile[nFile].nSize);
    } else {
        vinfoBlockFile[nFile].nSize += nAddSize;
    }

    if (!fKnown) {
        bool out_of_space;
        size_t bytes_allocated = BlockFileSeq().Allocate(pos, nAddSize, out_of_space);
        if (out_of_space) {
            return AbortNode("Disk space is too low!",
                             _("Error: Disk space is too low!").translated,
                             CClientUIInterface::MSG_NOPREFIX);
        }
        if (bytes_allocated != 0 && fPruneMode) {
            fCheckForPruning = true;
        }
    }

    setDirtyFileInfo.insert(nFile);
    return true;
}

static bool FindUndoPos(CValidationState &state, int nFile, FlatFilePos &pos, unsigned int nAddSize) {
    pos.nFile = nFile;

    LOCK(cs_LastBlockFile);

    pos.nPos = vinfoBlockFile[nFile].nUndoSize;
    vinfoBlockFile[nFile].nUndoSize += nAddSize;
    setDirtyFileInfo.insert(nFile);

    bool out_of_space;
    size_t bytes_allocated = UndoFileSeq().Allocate(pos, nAddSize, out_of_space);
    if (out_of_space) {
        return AbortNode(state,
                         "Disk space is too low!",
                         _("Error: Disk space is too low!").translated,
                         CClientUIInterface::MSG_NOPREFIX);
    }
    if (bytes_allocated != 0 && fPruneMode) {
        fCheckForPruning = true;
    }

    return true;
}

/**
 * Context-independent validity checks of a block.
 *
 * This function is free of any shared mutable state: it neither caches its result on the
 * block object nor modifies the block in any way. The verdict therefore only depends on the
 * arguments (block contents, consensus params and the check flags), which makes the function
 * re-entrant and safe to call concurrently on the same CBlock instance.
 *
 * Note: the proof-of-stake contextual branch (fCheckPOS == true) reads the custom CS view
 * (masternode state) and therefore still requires cs_main to be held by the caller.
 */
bool CheckBlock(const CBlock &block,
                CValidationState &state,
                const Consensus::Params &consensusParams,
                CheckContextState &ctxState,
                bool fCheckPOS,
                const int height,
                bool fCheckMerkleRoot) {
    // These are checks that are independent of context.

    // Check that the header is valid (particularly PoW).  This is mostly
    // redundant with the call in AcceptBlockHeader.
    if (!fIsFakeNet && fCheckPOS &&
        !pos::ContextualCheckProofOfStake(block, consensusParams, pcustomcsview.get(), ctxState, height)) {
        return state.Invalid(
            ValidationInvalidReason::BLOCK_INVALID_HEADER, false, "high-hash", "proof of stake failed");
    }

    // Check the merkle root.
    // block merkle root is delayed to ConnectBlock to ensure account changes
    if (fCheckMerkleRoot &&
        (height < consensusParams.DF8EunosHeight || height >= consensusParams.DF9EunosKampungHeight)) {
        bool mutated;
        uint256 hashMerkleRoot2 = BlockMerkleRoot(block, &mutated);
        if (block.hashMerkleRoot != hashMerkleRoot2) {
            return state.Invalid(
                ValidationInvalidReason::BLOCK_MUTATED, false, "bad-txnmrklroot", "hashMerkleRoot mismatch");
        }

        // Check for merkle tree malleability (CVE-2012-2459): repeating sequences
        // of transactions in a block without affecting the merkle root of a block,
        // while still invalidating it.
        if (mutated) {
            return state.Invalid(
                ValidationInvalidReason::BLOCK_MUTATED, false, "bad-txns-duplicate", "duplicate transaction");
        }
    }

    // All potential-corruption validation must be done before we do any
    // transaction validation, as otherwise we may mark the header as invalid
    // because we receive the wrong transactions for it.
    // Note that witness malleability is checked in ContextualCheckBlock, so no
    // checks that use witness data may be performed here.

    // Size limits
    if (block.vtx.empty() || block.vtx.size() * WITNESS_SCALE_FACTOR > MAX_BLOCK_WEIGHT ||
        ::GetSerializeSize(block, PROTOCOL_VERSION | SERIALIZE_TRANSACTION_NO_WITNESS) * WITNESS_SCALE_FACTOR >
            MAX_BLOCK_WEIGHT) {
        return state.Invalid(ValidationInvalidReason::CONSENSUS, false, "bad-blk-length", "size limits failed");
    }

    // First transaction must be coinbase, the rest must not be
    if (block.vtx.empty() || !block.vtx[0]->IsCoinBase()) {
        return state.Invalid(ValidationInvalidReason::CONSENSUS, false, "bad-cb-missing", "first tx is not coinbase");
    }

    // skip this validation if it is Genesis (due to mn creation txs)
    if (block.GetHash() != consensusParams.hashGenesisBlock) {
        TBytes dummy;
        for (unsigned int i = 1; i < block.vtx.size(); i++) {
            if (block.vtx[i]->IsCoinBase() &&
                !IsAnchorRewardTx(*block.vtx[i], dummy, height >= consensusParams.DF11FortCanningHeight) &&
                !IsAnchorRewardTxPlus(*block.vtx[i], dummy, height >= consensusParams.DF11FortCanningHeight) &&
                !IsTokenSplitTx(*block.vtx[i], dummy, height >= consensusParams.DF16FortCanningCrunchHeight)) {
                return state.Invalid(
                    ValidationInvalidReason::CONSENSUS, false, "bad-cb-multiple", "more than one coinbase");
            }
        }
    }

    // Check transactions
    // skip this validation if it is Genesis (due to mn creation txs)
    if (block.GetHash() != consensusParams.hashGenesisBlock) {
        for (const auto &tx : block.vtx) {
            if (!CheckTransaction(*tx, state, true)) {
                return state.Invalid(
                    state.GetReason(),
                    false,
                    state.GetRejectReason(),
                    strprintf(
                        "Transaction check failed (tx hash %s) %s", tx->GetHash().ToString(), state.GetDebugMessage()));
            }
        }
    }

    if (!fIsFakeNet && fCheckPOS && height >= consensusParams.DF11FortCanningHeight) {
        CKeyID minter;
        // this is safe cause pos::ContextualCheckProofOfStake checked
        block.ExtractMinterKey(minter);
        auto nodeId = pcustomcsview->GetMasternodeIdByOperator(minter);
        auto node = pcustomcsview->GetMasternode(*nodeId);
        if (node->rewardAddressType != 0) {
            CTxDestination destination;
            if (height < consensusParams.DF22MetachainHeight) {
                destination = FromOrDefaultKeyIDToDestination(
                    node->rewardAddress, TxDestTypeToKeyType(node->rewardAddressType), KeyType::MNOwnerKeyType);
            } else {
                destination = FromOrDefaultKeyIDToDestination(
                    node->rewardAddress, TxDestTypeToKeyType(node->rewardAddressType), KeyType::MNRewardKeyType);
            }

            if (block.vtx[0]->vout[0].scriptPubKey != GetScriptForDestination(destination)) {
                return state.Invalid(
                    ValidationInvalidReason::BLOCK_INVALID_HEADER, false, "bad-rewardaddress", "proof of stake failed");
            }
        }
    }

    unsigned int nSigOps = 0;
    for (const auto &tx : block.vtx) {
        nSigOps += GetLegacySigOpCount(*tx);
    }
    if (nSigOps * WITNESS_SCALE_FACTOR > MAX_BLOCK_SIGOPS_COST) {
        return state.Invalid(ValidationInvalidReason::CONSENSUS, false, "bad-blk-sigops", "out-of-bounds SigOpCount");
    }

    return true;
}

bool IsWitnessEnabled(const CBlockIndex *pindexPrev, const Consensus::Params &params) {
    int height = pindexPrev == nullptr ? 0 : pindexPrev->nHeight + 1;
    return (height >= params.SegwitHeight);
}

// Compute at which vout of the block's coinbase transaction the witness
// commitment occurs, or -1 if not found.
static int GetWitnessCommitmentIndex(const CBlock &block) {
    int commitpos = -1;
    if (!block.vtx.empty()) {
        for (size_t o = 0; o < block.vtx[0]->vout.size(); o++) {
            if (block.vtx[0]->vout[o].scriptPubKey.size() >= 38 && block.vtx[0]->vout[o].scriptPubKey[0] == OP_RETURN &&
                block.vtx[0]->vout[o].scriptPubKey[1] == 0x24 && block.vtx[0]->vout[o].scriptPubKey[2] == 0xaa &&
                block.vtx[0]->vout[o].scriptPubKey[3] == 0x21 && block.vtx[0]->vout[o].scriptPubKey[4] == 0xa9 &&
                block.vtx[0]->vout[o].scriptPubKey[5] == 0xed) {
                commitpos = o;
            }
        }
    }
    return commitpos;
}

void UpdateUncommittedBlockStructures(CBlock &block,
                                      const CBlockIndex *pindexPrev,
                                      const Consensus::Params &consensusParams) {
    int commitpos = GetWitnessCommitmentIndex(block);
    static const std::vector<unsigned char> nonce(32, 0x00);
    if (commitpos != -1 && IsWitnessEnabled(pindexPrev, consensusParams) && !block.vtx[0]->HasWitness()) {
        CMutableTransaction tx(*block.vtx[0]);
        tx.vin[0].scriptWitness.stack.resize(1);
        tx.vin[0].scriptWitness.stack[0] = nonce;
        block.vtx[0] = MakeTransactionRef(std::move(tx));
    }
}

std::vector<unsigned char> GenerateCoinbaseCommitment(CBlock &block,
                                                      const CBlockIndex *pindexPrev,
                                                      const Consensus::Params &consensusParams) {
    std::vector<unsigned char> commitment;
    int commitpos = GetWitnessCommitmentIndex(block);
    std::vector<unsigned char> ret(32, 0x00);
    if (consensusParams.SegwitHeight != std::numeric_limits<int>::max()) {
        if (commitpos == -1) {
            uint256 witnessroot = BlockWitnessMerkleRoot(block, nullptr);
            CHash256().Write(witnessroot.begin(), 32).Write(ret.data(), 32).Finalize(witnessroot.begin());
            CTxOut out;
            out.nValue = 0;
            out.scriptPubKey.resize(38);
            out.scriptPubKey[0] = OP_RETURN;
            out.scriptPubKey[1] = 0x24;
            out.scriptPubKey[2] = 0xaa;
            out.scriptPubKey[3] = 0x21;
            out.scriptPubKey[4] = 0xa9;
            out.scriptPubKey[5] = 0xed;
            memcpy(&out.scriptPubKey[6], witnessroot.begin(), 32);
            commitment = std::vector<unsigned char>(out.scriptPubKey.begin(), out.scriptPubKey.end());
            CMutableTransaction tx(*block.vtx[0]);
            tx.vout.push_back(out);
            block.vtx[0] = MakeTransactionRef(std::move(tx));
        }
    }
    UpdateUncommittedBlockStructures(block, pindexPrev, consensusParams);
    return commitment;
}

/** Context-dependent validity checks.
 *  By "context", we mean only the previous block headers, but not the UTXO
 *  set; UTXO-related validity checks are done in ConnectBlock ().
 *  NOTE: This function is not currently invoked by ConnectBlock (), so we
 *  should consider upgrade issues if we change which consensus rules are
 *  enforced in this function (eg by adding a new consensus rule). See comment
 *  in ConnectBlock ().
 *  Note that -reindex-chainstate skips the validation that happens here!
 */
bool CheckMNVersionGate(int32_t nVersion,
                        int64_t nBlockTime,
                        int nHeight,
                        const Consensus::Params &consensusParams,
                        std::string *rejectReason,
                        std::string *debugMessage) {
    if (nHeight < consensusParams.nMNVersionGateHeight) {
        return true;
    }
    if ((nVersion & Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW) == 0) {
        if (rejectReason) {
            *rejectReason = strprintf("bad-version(0x%08x)", nVersion);
        }
        if (debugMessage) {
            *debugMessage = strprintf(
                "rejected outdated nVersion=0x%08x block at height %d (missing overflow fix signal)",
                nVersion,
                nHeight);
        }
        return false;
    }
    if (consensusParams.nMNVersionGateMinTime > 0 && nBlockTime < consensusParams.nMNVersionGateMinTime) {
        if (rejectReason) {
            *rejectReason = "time-before-restart";
        }
        if (debugMessage) {
            *debugMessage = strprintf(
                "block at height %d is dated before the restart time. Block time: %d Min time: %d",
                nHeight,
                nBlockTime,
                consensusParams.nMNVersionGateMinTime);
        }
        return false;
    }
    return true;
}

static bool ContextualCheckBlockHeader(const CBlockHeader &block,
                                       CValidationState &state,
                                       const CChainParams &params,
                                       const CBlockIndex *pindexPrev) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
    assert(pindexPrev != nullptr);
    const int nHeight = pindexPrev->nHeight + 1;

    if (nHeight >= params.GetConsensus().DF12FortCanningMuseumHeight &&
        static_cast<uint64_t>(nHeight) != block.deprecatedHeight) {
        return state.Invalid(ValidationInvalidReason::BLOCK_INVALID_HEADER,
                             false,
                             "incorrect-height",
                             "incorrect height set in block header");
    }

    // Check proof of work
    const Consensus::Params &consensusParams = params.GetConsensus();
    if (block.nBits != pos::GetNextWorkRequired(pindexPrev, block.nTime, consensusParams)) {
        return state.Invalid(
            ValidationInvalidReason::BLOCK_INVALID_HEADER, false, "bad-diffbits", "incorrect proof of work");
    }

    // Check against checkpoints
    // Don't accept any forks from the main chain prior to last checkpoint.
    // GetLastCheckpoint finds the last checkpoint in MapCheckpoints that's in our
    // g_blockman.m_block_index.
    CBlockIndex *pcheckpoint = GetLastCheckpoint(params.Checkpoints());
    if (pcheckpoint && nHeight <= pcheckpoint->nHeight) {
        return state.Invalid(ValidationInvalidReason::BLOCK_CHECKPOINT,
                             error("%s: forked chain older than last checkpoint (height %d)", __func__, nHeight),
                             "bad-fork-prior-to-checkpoint");
    }

    const auto attributes = pcustomcsview->GetAttributesConst();
    CDataStructureV0 enabledKey{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::AscendingBlockTime};

    // Check timestamp against prev
    if (attributes->GetValue(enabledKey, false)) {
        if (block.GetBlockTime() <= pindexPrev->GetBlockTime()) {
            return state.Invalid(ValidationInvalidReason::BLOCK_INVALID_HEADER,
                                 false,
                                 "time-before-prev",
                                 "block's timestamp cannot be the same or before previous block's timestamp");
        }
    } else {
        if (block.GetBlockTime() <= pindexPrev->GetMedianTimePast()) {
            return state.Invalid(ValidationInvalidReason::BLOCK_INVALID_HEADER,
                                 false,
                                 "time-too-old",
                                 strprintf("block's timestamp is too early. Block time: %d Min time: %d",
                                           block.GetBlockTime(),
                                           pindexPrev->GetMedianTimePast()));
        }
    }

    // Check timestamp
    if (Params().NetworkIDString() != CBaseChainParams::REGTEST && nHeight >= consensusParams.DF10EunosPayaHeight) {
        if (block.GetBlockTime() > GetTime() + MAX_FUTURE_BLOCK_TIME_EUNOSPAYA) {
            return state.Invalid(ValidationInvalidReason::BLOCK_TIME_FUTURE,
                                 false,
                                 "time-too-new",
                                 strprintf("block timestamp too far in the future. Block time: %d Max time: %d",
                                           block.GetBlockTime(),
                                           GetTime() + MAX_FUTURE_BLOCK_TIME_EUNOSPAYA));
        }
    }

    // Rule B (2 hours). Below the DF25 activation height the legacy peer adjusted clock is used,
    // so that the acceptance window for historical blocks stays byte identical to the pre-DF25
    // behaviour. From the DF25 activation height on the unadjusted clock is used and the peer
    // derived time offset can no longer influence block acceptance.
    if (block.GetBlockTime() > GetFutureBlockTimeLimit(nHeight, consensusParams, GetLegacyTimeOffset())) {
        return state.Invalid(
            ValidationInvalidReason::BLOCK_TIME_FUTURE, false, "time-too-new", "block timestamp too far in the future");
    }

    if (nHeight >= consensusParams.DF7DakotaCrescentHeight) {
        if (block.GetBlockTime() > GetTime() + MAX_FUTURE_BLOCK_TIME_DAKOTACRESCENT) {
            return state.Invalid(ValidationInvalidReason::BLOCK_TIME_FUTURE,
                                 false,
                                 "time-too-new",
                                 strprintf("block timestamp too far in the future. Block time: %d Max time: %d",
                                           block.GetBlockTime(),
                                           GetTime() + MAX_FUTURE_BLOCK_TIME_DAKOTACRESCENT));
        }
    }

    // Reject outdated version blocks when 95% (75% on testnet) of the network has upgraded:
    // check for version 2, 3 and 4 upgrades
    if ((block.nVersion < 2 && nHeight >= consensusParams.BIP34Height) ||
        (block.nVersion < 3 && nHeight >= consensusParams.BIP66Height) ||
        (block.nVersion < 4 && nHeight >= consensusParams.BIP65Height)) {
        return state.Invalid(ValidationInvalidReason::BLOCK_INVALID_HEADER,
                             false,
                             strprintf("bad-version(0x%08x)", block.nVersion),
                             strprintf("rejected nVersion=0x%08x block", block.nVersion));
    }

    // Masternode Version Gate: reject blocks that do not signal the overflow fix
    // or are dated before the coordinated restart time.
    {
        std::string rejectReason;
        std::string debugMessage;
        if (!CheckMNVersionGate(block.nVersion,
                                block.GetBlockTime(),
                                nHeight,
                                consensusParams,
                                &rejectReason,
                                &debugMessage)) {
            // Missing bit 24 is a version skew of legacy peer software and not
            // misbehaviour; keep BLOCK_INVALID_HEADER_VERSION so MaybePunishNode()
            // does not ban legacy peers. A timestamp violation on an upgraded
            // block uses BLOCK_INVALID_HEADER so AcceptBlockHeader() preserves
            // the "time-before-restart" rejection reason.
            const auto reason = (rejectReason == "time-before-restart")
                                    ? ValidationInvalidReason::BLOCK_INVALID_HEADER
                                    : ValidationInvalidReason::BLOCK_INVALID_HEADER_VERSION;
            return state.Invalid(reason, false, rejectReason, debugMessage);
        }
    }

    return true;
}

/** NOTE: This function is not currently invoked by ConnectBlock (), so we
 *  should consider upgrade issues if we change which consensus rules are
 *  enforced in this function (eg by adding a new consensus rule). See comment
 *  in ConnectBlock ().
 *  Note that -reindex-chainstate skips the validation that happens here!
 */
static bool ContextualCheckBlock(const CBlock &block,
                                 CValidationState &state,
                                 const Consensus::Params &consensusParams,
                                 const CBlockIndex *pindexPrev) {
    const int nHeight = pindexPrev == nullptr ? 0 : pindexPrev->nHeight + 1;
    // std::cout << "!!!ContextualCheckBlock  : " << nHeight << std::endl;
    //  Start enforcing BIP113 (Median Time Past).
    int nLockTimeFlags = 0;
    if (nHeight >= consensusParams.CSVHeight) {
        assert(pindexPrev != nullptr);
        nLockTimeFlags |= LOCKTIME_MEDIAN_TIME_PAST;
    }

    int64_t nLockTimeCutoff =
        (nLockTimeFlags & LOCKTIME_MEDIAN_TIME_PAST) ? pindexPrev->GetMedianTimePast() : block.GetBlockTime();

    // Check that all transactions are finalized
    for (const auto &tx : block.vtx) {
        if (!IsFinalTx(*tx, nHeight, nLockTimeCutoff)) {
            return state.Invalid(
                ValidationInvalidReason::CONSENSUS, false, "bad-txns-nonfinal", "non-final transaction");
        }
    }

    // Enforce rule that the coinbase starts with serialized block height
    if (nHeight >= consensusParams.BIP34Height) {
        CScript expect = CScript() << nHeight;
        if (block.vtx[0]->vin[0].scriptSig.size() < expect.size() ||
            !std::equal(expect.begin(), expect.end(), block.vtx[0]->vin[0].scriptSig.begin())) {
            return state.Invalid(
                ValidationInvalidReason::CONSENSUS, false, "bad-cb-height", "block height mismatch in coinbase");
        }
    }

    // Validation for witness commitments.
    // * We compute the witness hash (which is the hash including witnesses) of all the block's transactions, except the
    //   coinbase (where 0x0000....0000 is used instead).
    // * The coinbase scriptWitness is a stack of a single 32-byte vector, containing a witness reserved value
    // (unconstrained).
    // * We build a merkle tree with all those witness hashes as leaves (similar to the hashMerkleRoot in the block
    // header).
    // * There must be at least one output whose scriptPubKey is a single 36-byte push, the first 4 bytes of which are
    //   {0xaa, 0x21, 0xa9, 0xed}, and the following 32 bytes are SHA256^2(witness root, witness reserved value). In
    //   case there are multiple, the last one is used.
    bool fHaveWitness = false;
    if (nHeight >= consensusParams.SegwitHeight) {
        int commitpos = GetWitnessCommitmentIndex(block);
        if (commitpos != -1) {
            bool malleated = false;
            uint256 hashWitness = BlockWitnessMerkleRoot(block, &malleated);
            // The malleation check is ignored; as the transaction tree itself
            // already does not permit it, it is impossible to trigger in the
            // witness tree.
            if (block.vtx[0]->vin[0].scriptWitness.stack.size() != 1 ||
                block.vtx[0]->vin[0].scriptWitness.stack[0].size() != 32) {
                return state.Invalid(ValidationInvalidReason::BLOCK_MUTATED,
                                     false,
                                     "bad-witness-nonce-size",
                                     strprintf("%s : invalid witness reserved value size", __func__));
            }
            CHash256()
                .Write(hashWitness.begin(), 32)
                .Write(&block.vtx[0]->vin[0].scriptWitness.stack[0][0], 32)
                .Finalize(hashWitness.begin());
            if (memcmp(hashWitness.begin(), &block.vtx[0]->vout[commitpos].scriptPubKey[6], 32)) {
                return state.Invalid(ValidationInvalidReason::BLOCK_MUTATED,
                                     false,
                                     "bad-witness-merkle-match",
                                     strprintf("%s : witness merkle commitment mismatch", __func__));
            }
            fHaveWitness = true;
        }
    }

    // No witness data is allowed in blocks that don't commit to witness data, as this would otherwise leave room for
    // spam
    if (!fHaveWitness) {
        for (const auto &tx : block.vtx) {
            if (tx->HasWitness()) {
                return state.Invalid(ValidationInvalidReason::BLOCK_MUTATED,
                                     false,
                                     "unexpected-witness",
                                     strprintf("%s : unexpected witness data found", __func__));
            }
        }
    }

    // After the coinbase witness reserved value and commitment are verified,
    // we can check if the block weight passes (before we've checked the
    // coinbase witness, it would be possible for the weight to be too
    // large by filling up the coinbase witness, which doesn't change
    // the block hash, so we couldn't mark the block as permanently
    // failed).
    if (GetBlockWeight(block) > MAX_BLOCK_WEIGHT) {
        return state.Invalid(ValidationInvalidReason::CONSENSUS,
                             false,
                             "bad-blk-weight",
                             strprintf("%s : weight limit failed", __func__));
    }

    return true;
}

bool BlockManager::AcceptBlockHeader(const CBlockHeader &block,
                                     CValidationState &state,
                                     const CChainParams &chainparams,
                                     CBlockIndex **ppindex) {
    AssertLockHeld(cs_main);
    // Check for duplicate
    uint256 hash = block.GetHash();
    BlockMap::iterator miSelf = m_block_index.find(hash);
    CBlockIndex *pindex = nullptr;
    if (hash != chainparams.GetConsensus().hashGenesisBlock) {
        if (miSelf != m_block_index.end()) {
            // Block header is already known.
            pindex = miSelf->second;
            if (ppindex) {
                *ppindex = pindex;
            }
            if (pindex->nStatus & BLOCK_FAILED_MASK) {
                return state.Invalid(ValidationInvalidReason::CACHED_INVALID,
                                     error("%s: block %s is marked invalid", __func__, hash.ToString()),
                                     "duplicate");
            }
            if (pindex->IsValid(BLOCK_VALID_TREE) &&
                IsBetterHeaderTip(pindex, pindexBestHeader, ::ChainActive().Tip(), m_header_tip_mode)) {
                pindexBestHeader = pindex;
            }
            return true;
        }

        if (!fIsFakeNet && !pos::CheckHeaderSignature(block)) {
            return state.Invalid(ValidationInvalidReason::BLOCK_INVALID_HEADER,
                                 error("%s: Consensus::CheckHeaderSignature: block %s: bad-pos-header-signature",
                                       __func__,
                                       hash.ToString()),
                                 "bad-pos-header-signature");
        }

        // Get prev block index
        CBlockIndex *pindexPrev = nullptr;
        BlockMap::iterator mi = m_block_index.find(block.hashPrevBlock);
        if (mi == m_block_index.end()) {
            return state.Invalid(ValidationInvalidReason::BLOCK_MISSING_PREV,
                                 error("%s: prev block not found", __func__),
                                 "prev-blk-not-found");
        }
        pindexPrev = (*mi).second;
        if (pindexPrev->nStatus & BLOCK_FAILED_MASK) {
            return state.Invalid(
                ValidationInvalidReason::BLOCK_INVALID_PREV, error("%s: prev block invalid", __func__), "bad-prevblk");
        }
        bool versionGateMismatch = false;
        if (!ContextualCheckBlockHeader(block, state, chainparams, pindexPrev)) {
            if (state.GetReason() != ValidationInvalidReason::BLOCK_INVALID_HEADER_VERSION) {
                return error("%s: Consensus::ContextualCheckBlockHeader: %s, %s",
                             __func__,
                             hash.ToString(),
                             FormatStateMessage(state));
            }
            // The header is rejected because it does not signal the masternode version gate
            // (VERSION_BIT_BALANCE_OVERFLOW). That is a version skew of the peer software and
            // not a misbehaviour. Continue with the remaining header checks to make sure that
            // the header is not invalid for any other reason as well: only a header that is
            // solely missing the version bit may be reported as version skew, every other
            // reason keeps its ban worthy classification.
            versionGateMismatch = true;
            state = CValidationState();
        }

        // Now with pindexPrev we can check stake modifier
        if (!fIsFakeNet && !pos::CheckStakeModifier(pindexPrev, block)) {
            return state.Invalid(ValidationInvalidReason::BLOCK_INVALID_HEADER,
                                 error("%s: block %s: bad PoS stake modifier", __func__, hash.ToString()),
                                 "bad-stakemodifier");
        }

        if (versionGateMismatch) {
            return state.Invalid(
                ValidationInvalidReason::BLOCK_INVALID_HEADER_VERSION,
                false,
                strprintf("bad-version(0x%08x)", block.nVersion),
                strprintf("rejected outdated nVersion=0x%08x block at height %d (missing overflow fix signal)",
                          block.nVersion,
                          pindexPrev->nHeight + 1));
        }

        /* Determine if this block descends from any block which has been found
         * invalid (m_failed_blocks), then mark pindexPrev and any blocks between
         * them as failed. For example:
         *
         *                D3
         *              /
         *      B2 - C2
         *    /         \
         *  A             D2 - E2 - F2
         *    \
         *      B1 - C1 - D1 - E1
         *
         * In the case that we attempted to reorg from E1 to F2, only to find
         * C2 to be invalid, we would mark D2, E2, and F2 as BLOCK_FAILED_CHILD
         * but NOT D3 (it was not in any of our candidate sets at the time).
         *
         * In any case D3 will also be marked as BLOCK_FAILED_CHILD at restart
         * in LoadBlockIndex.
         */
        if (!pindexPrev->IsValid(BLOCK_VALID_SCRIPTS)) {
            // The above does not mean "invalid": it checks if the previous block
            // hasn't been validated up to BLOCK_VALID_SCRIPTS. This is a performance
            // optimization, in the common case of adding a new block to the tip,
            // we don't need to iterate over the failed blocks list.
            for (const CBlockIndex *failedit : m_failed_blocks) {
                if (pindexPrev->GetAncestor(failedit->nHeight) == failedit) {
                    assert(failedit->nStatus & BLOCK_FAILED_VALID);
                    CBlockIndex *invalid_walk = pindexPrev;
                    while (invalid_walk != failedit) {
                        invalid_walk->nStatus |= BLOCK_FAILED_CHILD;
                        setDirtyBlockIndex.insert(invalid_walk);
                        invalid_walk = invalid_walk->pprev;
                    }
                    return state.Invalid(ValidationInvalidReason::BLOCK_INVALID_PREV,
                                         error("%s: prev block invalid", __func__),
                                         "bad-prevblk");
                }
            }
        }
    }
    if (pindex == nullptr) {
        pindex = AddToBlockIndex(block);
    }

    if (ppindex) {
        *ppindex = pindex;
    }

    return true;
}

// Exposed wrapper for AcceptBlockHeader
bool ProcessNewBlockHeaders(const std::vector<CBlockHeader> &headers,
                            CValidationState &state,
                            const CChainParams &chainparams,
                            const CBlockIndex **ppindex,
                            CBlockHeader *first_invalid) {
    if (first_invalid != nullptr) {
        first_invalid->SetNull();
    }
    {
        LOCK(cs_main);

        for (const CBlockHeader &header : headers) {
            CBlockIndex *pindex = nullptr;  // Use a temp pindex instead of ppindex to avoid a const_cast
            bool accepted = g_blockman.AcceptBlockHeader(header, state, chainparams, &pindex);
            ::ChainstateActive().CheckBlockIndex(chainparams.GetConsensus());

            if (!accepted) {
                if (first_invalid) {
                    *first_invalid = header;
                }
                return false;
            }
            if (ppindex) {
                *ppindex = pindex;
            }
        }
    }
    if (NotifyHeaderTip()) {
        LOCK(cs_main);
        if (::ChainstateActive().IsInitialBlockDownload() && ppindex && *ppindex) {
            LogPrintf("Synchronizing blockheaders, height: %d (~%.2f%%)\n",
                      (*ppindex)->nHeight,
                      100.0 /
                          ((*ppindex)->nHeight + (GetAdjustedTime() - (*ppindex)->GetBlockTime()) /
                                                     Params().GetConsensus().pos.nTargetSpacing) *
                          (*ppindex)->nHeight);
        }
    }
    return true;
}

/** Store block on disk. If dbp is non-nullptr, the file is known to already reside on disk */
static FlatFilePos SaveBlockToDisk(const CBlock &block,
                                   int nHeight,
                                   const CChainParams &chainparams,
                                   const FlatFilePos *dbp) {
    unsigned int nBlockSize = ::GetSerializeSize(block, CLIENT_VERSION);
    FlatFilePos blockPos;
    if (dbp != nullptr) {
        blockPos = *dbp;
    }
    if (!FindBlockPos(blockPos, nBlockSize + 8, nHeight, block.GetBlockTime(), dbp != nullptr)) {
        error("%s: FindBlockPos failed", __func__);
        return FlatFilePos();
    }
    if (dbp == nullptr) {
        if (!WriteBlockToDisk(block, blockPos, chainparams.MessageStart())) {
            AbortNode("Failed to write block");
            return FlatFilePos();
        }
    }
    return blockPos;
}

/** Store block on disk. If dbp is non-nullptr, the file is known to already reside on disk */
bool CChainState::AcceptBlock(const std::shared_ptr<const CBlock> &pblock,
                              CValidationState &state,
                              const CChainParams &chainparams,
                              CBlockIndex **ppindex,
                              bool fRequested,
                              const FlatFilePos *dbp,
                              bool *fNewBlock,
                              int nCheckedHeight) {
    const CBlock &block = *pblock;

    if (fNewBlock) {
        *fNewBlock = false;
    }
    AssertLockHeld(cs_main);

    CBlockIndex *pindexDummy = nullptr;
    CBlockIndex *&pindex = ppindex ? *ppindex : pindexDummy;

    bool accepted_header = m_blockman.AcceptBlockHeader(block, state, chainparams, &pindex);
    CheckBlockIndex(chainparams.GetConsensus());

    if (!accepted_header) {
        return false;
    }

    // Try to process all requested blocks that we don't have, but only
    // process an unrequested block if it's new and has enough work to
    // advance our tip, and isn't too many blocks ahead.
    bool fAlreadyHave = pindex->nStatus & BLOCK_HAVE_DATA;
    bool fHasMoreOrSameWork = (m_chain.Tip() ? pindex->nChainWork >= m_chain.Tip()->nChainWork : true);
    // Blocks that are too out-of-order needlessly limit the effectiveness of
    // pruning, because pruning will not delete block files that contain any
    // blocks which are too close in height to the tip.  Apply this test
    // regardless of whether pruning is enabled; it should generally be safe to
    // not process unrequested blocks.
    bool fTooFarAhead = (pindex->nHeight > int(m_chain.Height() + MIN_BLOCKS_TO_KEEP));

    // TODO: Decouple this function from the block download logic by removing fRequested
    // This requires some new chain data structure to efficiently look up if a
    // block is in a chain leading to a candidate for best tip, despite not
    // being such a candidate itself.

    // TODO: deal better with return value and error conditions for duplicate
    // and unrequested blocks.
    if (fAlreadyHave) {
        return true;
    }
    if (!fRequested) {  // If we didn't ask for it:
        if (pindex->nTx != 0) {
            return true;  // This is a previously-processed block that was pruned
        }
        if (!fHasMoreOrSameWork) {
            return true;  // Don't process less-work chains
        }
        if (fTooFarAhead) {
            return true;  // Block height is too high
        }

        // Protect against DoS attacks from low-work chains.
        // If our tip is behind, a peer could try to send us
        // low-work blocks on a fake chain that we would never
        // request; don't process these.
        if (pindex->nChainWork < nMinimumChainWork) {
            return true;
        }
    }

    CheckContextState ctxState;
    // The caller may have already executed the identical stateless check for this block at this
    // height (see ProcessNewBlock()). In that case the duplicate execution is skipped, but only
    // if the height of the block index that was just created matches exactly - otherwise the
    // check is run here as before.
    bool checkPassed{true};
    if (nCheckedHeight < 0 || nCheckedHeight != pindex->nHeight) {
        checkPassed = CheckBlock(block,
                                 state,
                                 chainparams.GetConsensus(),
                                 ctxState,
                                 false,
                                 pindex->nHeight);  // false cause we can check pos context only on ConnectBlock
    }
    if (!checkPassed ||
        !ContextualCheckBlock(block, state, chainparams.GetConsensus(), pindex->pprev)) {
        assert(IsBlockReason(state.GetReason()));
        if (state.IsInvalid() && state.GetReason() != ValidationInvalidReason::BLOCK_MUTATED) {
            pindex->nStatus |= BLOCK_FAILED_VALID;
            setDirtyBlockIndex.insert(pindex);
        }
        return error("%s: %s", __func__, FormatStateMessage(state));
    }

    // Header is valid/has work, merkle tree and segwit merkle tree are good...RELAY NOW
    // (but if it does not build on our best tip, let the SendMessages loop relay it)
    if (!IsInitialBlockDownload() && m_chain.Tip() == pindex->pprev) {
        GetMainSignals().NewPoWValidBlock(pindex, pblock);
    }

    // Write block to history file
    if (fNewBlock) {
        *fNewBlock = true;
    }
    try {
        FlatFilePos blockPos = SaveBlockToDisk(block, pindex->nHeight, chainparams, dbp);
        if (blockPos.IsNull()) {
            state.Error(strprintf("%s: Failed to find position to write new block to disk", __func__));
            return false;
        }
        ReceivedBlockTransactions(block, pindex, blockPos, chainparams.GetConsensus());
    } catch (const std::runtime_error &e) {
        return AbortNode(state, std::string("System error: ") + e.what());
    }

    FlushStateToDisk(chainparams, state, FlushStateMode::NONE);

    CheckBlockIndex(chainparams.GetConsensus());

    return true;
}

void ProcessAuthsIfTipChanged(const CBlockIndex *oldTip, const CBlockIndex *tip, const Consensus::Params &consensus) {
    AssertLockNotHeld(cs_main);
    assert(oldTip);
    assert(tip);
    assert(tip != oldTip);

    LOCK(cs_main);

    auto topAnchor = panchors->GetActiveAnchor();
    CTeamView::CTeam team;
    int teamChange = tip->nHeight;
    const auto teamDakota = pcustomcsview->GetAuthTeam(tip->nHeight);
    if (!teamDakota || teamDakota->empty()) {
        return;
    }
    team = *teamDakota;

    // Calc how far back team changes, do not generate auths below that height.
    teamChange = teamChange % Params().GetConsensus().mn.anchoringTeamChange;

    int topAnchorHeight = topAnchor ? static_cast<uint64_t>(topAnchor->anchor.height) : 0;
    // we have no need to ask for auths at all if we have topAnchor higher than current chain
    if (tip->nHeight <= topAnchorHeight) {
        return;
    }

    const CBlockIndex *pindexFork = ::ChainActive().FindFork(oldTip);
    auto forkHeight = pindexFork && pindexFork->nHeight >= consensus.mn.anchoringFrequency
                          ? pindexFork->nHeight - consensus.mn.anchoringFrequency
                          : 0;
    // limit fork height - trim it by the top anchor, if any
    forkHeight = std::max(forkHeight, topAnchorHeight);
    pindexFork = ::ChainActive()[forkHeight];

    if (tip->pprev != oldTip) {
        // asking all auths that may be skipped (rather we have switch the chain or not)
        LogPrint(BCLog::ANCHORING, "request getauths from %d to %d\n", pindexFork->nHeight, tip->nHeight);
        RelayGetAnchorAuths(pindexFork->GetBlockHash(), tip->GetBlockHash(), *g_connman);
    }

    // masternode key and operator auth address
    auto operatorDetails = AmISignerNow(tip->nHeight, team);

    if (operatorDetails.empty()) {
        return;
    }

    // trying to create auths between pindexFork and new tip (descending)
    std::vector<CInv> vInv;
    for (const CBlockIndex *pindex = tip; pindex && pindex != pindexFork && teamChange >= 0;
         pindex = pindex->pprev, --teamChange) {
        // Only anchor by specified frequency
        if (pindex->nHeight % consensus.mn.anchoringFrequency != 0) {
            continue;
        }

        // Get start anchor height
        int anchorHeight = static_cast<int>(pindex->nHeight) - consensus.mn.anchoringFrequency;

        // Get anchor block from specified time depth
        int64_t timeDepth = consensus.mn.anchoringTimeDepth;
        while (anchorHeight > 0 && ::ChainActive()[anchorHeight]->nTime + timeDepth > pindex->nTime) {
            --anchorHeight;
        }

        // Select a block further back to avoid Anchor too new error.
        if (pindex->nHeight >= consensus.DF11FortCanningHeight) {
            timeDepth += consensus.mn.anchoringAdditionalTimeDepth;
            while (anchorHeight > 0 && ::ChainActive()[anchorHeight]->nTime + timeDepth > pindex->nTime) {
                --anchorHeight;
            }
        }

        // Rollback to height consistent with anchoringFrequency
        while (anchorHeight > 0 && anchorHeight % consensus.mn.anchoringFrequency != 0) {
            --anchorHeight;
        }

        if (anchorHeight <= 0 || (topAnchor && topAnchor->anchor.height >=
                                                   (THeight)anchorHeight)) {  // important to check prev anchor height!
            break;
        }

        const auto anchorBlock = ::ChainActive()[anchorHeight];

        // Create team data
        CTeamView::CTeam team;
        std::vector<unsigned char> teamDetailsVector;

        // Embed height and partial hash into CKeyID to find team later and validate chain
        size_t prefixLength{CKeyID().size() - spv::BtcAnchorMarker.size() - sizeof(uint64_t)};
        std::vector<unsigned char> hashPrefix{pindex->GetBlockHash().begin(),
                                              pindex->GetBlockHash().begin() + prefixLength};
        teamDetailsVector.insert(
            teamDetailsVector.end(), spv::BtcAnchorMarker.begin(), spv::BtcAnchorMarker.end());  // 3 Bytes
        uint64_t anchorCreationHeight = pindex->nHeight;
        teamDetailsVector.insert(
            teamDetailsVector.end(),
            reinterpret_cast<unsigned char *>(&anchorCreationHeight),
            reinterpret_cast<unsigned char *>(&anchorCreationHeight) + sizeof(uint64_t));         // 8 Bytes
        teamDetailsVector.insert(teamDetailsVector.end(), hashPrefix.begin(), hashPrefix.end());  // 9 Bytes

        CKeyID teamDetails{uint160{teamDetailsVector}};
        team.insert(teamDetails);

        // trying to create and sign new auth
        CAnchorAuthMessage auth({topAnchor ? topAnchor->txHash : uint256(),
                                 static_cast<THeight>(anchorHeight),
                                 anchorBlock->GetBlockHash(),
                                 team});

        for (const auto &keys : operatorDetails) {
            if (!panchorauths->GetVote(auth.GetSignHash(), keys.first)) {
                auth.SignWithKey(keys.second);
                LogPrint(BCLog::ANCHORING,
                         "Anchor auth message signed, hash: %s, height: %d, prev: %s, teamSize: %ld, signHash: %s\n",
                         auth.GetHash().ToString(),
                         auth.height,
                         auth.previousAnchor.ToString(),
                         auth.nextTeam.size(),
                         auth.GetSignHash().ToString());

                panchorauths->AddAuth(auth);
                vInv.push_back(CInv(MSG_ANCHOR_AUTH, auth.GetHash()));
            }
        }
    }
    if (vInv.size() > 0) {
        RelayAnchorAuths(vInv, *g_connman);
    }
}

bool ProcessNewBlock(const CChainParams &chainparams,
                     const std::shared_ptr<const CBlock> pblock,
                     bool fForceProcessing,
                     bool *fNewBlock) {
    AssertLockNotHeld(cs_main);

    {
        CBlockIndex *pindex = nullptr;
        if (fNewBlock) {
            *fNewBlock = false;
        }
        CValidationState state;

        bool ret{true};
        // Height of the block that is being checked. Only the plain height (an int) crosses the
        // cs_main boundary: a CBlockIndex pointer must not be dereferenced after the lock has
        // been released, because BlockManager::Unload() may delete the index objects.
        int checkedHeight{-1};

        // Phase 1 (under cs_main): resolve the anchor of the block and capture its height.
        {
            LOCK(cs_main);

            // Get previous block index
            const auto prevIndex = LookupBlockIndex(pblock->hashPrevBlock);
            if (!prevIndex) {
                ret = false;
                state.Invalid(ValidationInvalidReason::BLOCK_MISSING_PREV,
                              error("%s: prev block not found", __func__),
                              "prev-blk-not-found");
            } else {
                checkedHeight = prevIndex->nHeight + 1;
            }
        }
        if (!ret) {
            GetMainSignals().BlockChecked(*pblock, state);
            return error("%s: AcceptBlock FAILED (%s)", __func__, FormatStateMessage(state));
        }

        // Phase 2 (outside cs_main): ensure that CheckBlock() passes before calling
        // AcceptBlock, as belt-and-suspenders.
        // reverts a011b9db38ce6d3d5c1b67c1e3bad9365b86f2ce
        // we can end up in isolation banning all other nodes
        //
        // CheckBlock() is free of any shared mutable state (it neither caches its verdict on the
        // block nor modifies it), so it does not require cs_main and can run outside of the
        // critical section. The fCheckPOS branch is not taken here (the PoS contextual checks
        // are performed in ConnectBlock), therefore no chain state is touched at all.
        CheckContextState ctxState;
        ret = CheckBlock(*pblock,
                         state,
                         chainparams.GetConsensus(),
                         ctxState,
                         false,
                         checkedHeight);  // false cause we can check pos context only on ConnectBlock
        if (!ret) {
            GetMainSignals().BlockChecked(*pblock, state);
            return error("%s: AcceptBlock FAILED (%s)", __func__, FormatStateMessage(state));
        }

        // Phase 3 (under cs_main): re-resolve the anchor and store the block. The height of a
        // block is a pure function of the height of its parent index and a CBlockIndex never
        // changes its height, so the height can only differ if the anchor was replaced in the
        // meantime (e.g. by a reindex). In that rare case the stateless check is repeated with
        // the corrected height.
        {
            LOCK(cs_main);

            const auto prevIndex = LookupBlockIndex(pblock->hashPrevBlock);
            if (!prevIndex) {
                ret = false;
                state.Invalid(ValidationInvalidReason::BLOCK_MISSING_PREV,
                              error("%s: prev block not found", __func__),
                              "prev-blk-not-found");
            } else if (prevIndex->nHeight + 1 != checkedHeight) {
                checkedHeight = prevIndex->nHeight + 1;
                ret = CheckBlock(*pblock,
                                 state,
                                 chainparams.GetConsensus(),
                                 ctxState,
                                 false,
                                 checkedHeight);
            }
            if (ret) {
                // Store to disk
                ret = ::ChainstateActive().AcceptBlock(
                    pblock, state, chainparams, &pindex, fForceProcessing, nullptr, fNewBlock, checkedHeight);
            }
        }
        if (!ret) {
            GetMainSignals().BlockChecked(*pblock, state);
            return error("%s: AcceptBlock FAILED (%s)", __func__, FormatStateMessage(state));
        }
    }

    NotifyHeaderTip();

    // save old tip
    const auto oldTip = ::ChainActive().Tip();

    CValidationState state;  // Only used to report errors, not invalidity - ignore it
    if (!::ChainstateActive().ActivateBestChain(state, chainparams, pblock)) {
        return error("%s: ActivateBestChain failed (%s)", __func__, FormatStateMessage(state));
    }

    const auto tip = ::ChainActive().Tip();

    // special case for the first run after IBD
    static bool firstRunAfterIBD = true;
    if (!::ChainstateActive().IsInitialBlockDownload() && tip && firstRunAfterIBD &&
        spv::pspv)  // spv::pspv not necessary here, but for disabling in old tests
    {
        int sinceHeight = std::max(::ChainActive().Height() - chainparams.GetConsensus().mn.anchoringFrequency * 5, 0);
        LogPrint(BCLog::ANCHORING, "Trying to request some auths after IBD, since %i...\n", sinceHeight);
        RelayGetAnchorAuths(::ChainActive()[sinceHeight]->GetBlockHash(), tip->GetBlockHash(), *g_connman);
        firstRunAfterIBD = false;
    }
    // only if tip was changed
    if (!::ChainstateActive().IsInitialBlockDownload() && tip && tip != oldTip) {
        if (spv::pspv)  // spv::pspv not necessary here, but for disabling in old tests
        {
            ProcessAuthsIfTipChanged(oldTip, tip, chainparams.GetConsensus());

            if (tip->nHeight >= chainparams.GetConsensus().DF6DakotaHeight) {
                panchors->CheckPendingAnchors();
            }
        } else {
            const int anchoringFrequency = chainparams.GetConsensus().mn.anchoringFrequency;
            if (anchoringFrequency > 0 && tip->nHeight % anchoringFrequency == 0) {
                const int retentionBlocks = anchoringFrequency * 20;
                if (tip->nHeight > retentionBlocks) {
                    LOCK(cs_main);
                    panchorauths->PruneOlderThan(static_cast<THeight>(tip->nHeight - retentionBlocks));
                }
            }
        }
    }

    return true;
}

bool TestBlockValidity(CValidationState &state,
                       const CChainParams &chainparams,
                       const CBlock &block,
                       CBlockIndex *pindexPrev,
                       bool fCheckMerkleRoot) {
    AssertLockHeld(cs_main);
    assert(pindexPrev && pindexPrev == ::ChainActive().Tip());
    CCoinsViewCache viewNew(&::ChainstateActive().CoinsTip());
    bool dummyRewardedAnchors{};
    CCustomCSView mnview(*pcustomcsview);
    uint256 block_hash(block.GetHash());
    CBlockIndex indexDummy(block);
    indexDummy.pprev = pindexPrev;
    indexDummy.nHeight = pindexPrev->nHeight + 1;
    indexDummy.phashBlock = &block_hash;
    CheckContextState ctxState;

    // NOTE: ContextualCheckProofOfStake is called by CheckBlock
    if (!ContextualCheckBlockHeader(block, state, chainparams, pindexPrev)) {
        return error("%s: Consensus::ContextualCheckBlockHeader: %s", __func__, FormatStateMessage(state));
    }

    if (!CheckBlock(block, state, chainparams.GetConsensus(), ctxState, false, indexDummy.nHeight, fCheckMerkleRoot)) {
        return error("%s: Consensus::CheckBlock: %s", __func__, FormatStateMessage(state));
    }

    if (!ContextualCheckBlock(block, state, chainparams.GetConsensus(), pindexPrev)) {
        return error("%s: Consensus::ContextualCheckBlock: %s", __func__, FormatStateMessage(state));
    }

    if (!::ChainstateActive().ConnectBlock(
            block, state, &indexDummy, viewNew, mnview, chainparams, dummyRewardedAnchors, true)) {
        return false;
    }

    assert(state.IsValid());

    return true;
}

/**
 * BLOCK PRUNING CODE
 */

/**
 * The -fastprune debug option (regtest only) makes the node use much smaller
 * block files and a lower minimum prune height. It exists so that the pruning
 * code (and the interaction between pruning and the indexes) can be tested
 * without having to write gigabytes of block data.
 *
 * Note that a data directory created with -fastprune uses a different on-disk
 * layout and must not be reused without the option (and vice versa).
 */
static bool FastPruneEnabled() {
    return gArgs.GetBoolArg("-fastprune", false);
}

/** The pre-allocation chunk size of the blk?????.dat files. */
static unsigned int BlockFileChunkSize() {
    return FastPruneEnabled() ? FASTPRUNE_BLOCKFILE_CHUNK_SIZE : BLOCKFILE_CHUNK_SIZE;
}

/** The maximum size of a blk?????.dat file. */
static unsigned int MaxBlockFileSize() {
    return FastPruneEnabled() ? FASTPRUNE_MAX_BLOCKFILE_SIZE : MAX_BLOCKFILE_SIZE;
}

/* Calculate the amount of disk space the block & undo files currently use */
uint64_t CalculateCurrentUsage() {
    LOCK(cs_LastBlockFile);

    uint64_t retval = 0;
    for (const CBlockFileInfo &file : vinfoBlockFile) {
        retval += file.nSize + file.nUndoSize;
    }
    return retval;
}

/* Prune a block file (modify associated database entries)*/
void PruneOneBlockFile(const int fileNumber) {
    LOCK(cs_LastBlockFile);

    for (const auto &entry : g_blockman.m_block_index) {
        CBlockIndex *pindex = entry.second;
        if (pindex->nFile == fileNumber) {
            pindex->nStatus &= ~BLOCK_HAVE_DATA;
            pindex->nStatus &= ~BLOCK_HAVE_UNDO;
            pindex->nFile = 0;
            pindex->nDataPos = 0;
            pindex->nUndoPos = 0;
            setDirtyBlockIndex.insert(pindex);

            // Prune from m_blocks_unlinked -- any block we prune would have
            // to be downloaded again in order to consider its chain, at which
            // point it would be considered as a candidate for
            // m_blocks_unlinked or setBlockIndexCandidates.
            auto range = g_blockman.m_blocks_unlinked.equal_range(pindex->pprev);
            while (range.first != range.second) {
                std::multimap<CBlockIndex *, CBlockIndex *>::iterator _it = range.first;
                range.first++;
                if (_it->second == pindex) {
                    g_blockman.m_blocks_unlinked.erase(_it);
                }
            }
        }
    }

    vinfoBlockFile[fileNumber].SetNull();
    setDirtyFileInfo.insert(fileNumber);
}

void UnlinkPrunedFiles(const std::set<int> &setFilesToPrune) {
    for (std::set<int>::iterator it = setFilesToPrune.begin(); it != setFilesToPrune.end(); ++it) {
        FlatFilePos pos(*it, 0);
        fs::remove(BlockFileSeq().FileName(pos));
        fs::remove(UndoFileSeq().FileName(pos));
        LogPrintf("Prune: %s deleted blk/rev (%05u)\n", __func__, *it);
    }
}

/* Calculate the block/rev files to delete based on height specified by user with RPC command pruneblockchain */
static void FindFilesToPruneManual(std::set<int> &setFilesToPrune, int nManualPruneHeight, int nLastPrune) {
    assert(fPruneMode && nManualPruneHeight > 0);

    LOCK2(cs_main, cs_LastBlockFile);
    if (::ChainActive().Tip() == nullptr) {
        return;
    }

    // last block to prune is the lesser of (user-specified height, the height
    // which may be pruned according to the prune locks, MIN_BLOCKS_TO_KEEP from
    // the tip)
    const int tip_height = ::ChainActive().Tip()->nHeight;
    const unsigned int max_prunable = tip_height > static_cast<int>(MIN_BLOCKS_TO_KEEP)
                                          ? static_cast<unsigned int>(tip_height - MIN_BLOCKS_TO_KEEP)
                                          : 0;
    unsigned int nLastBlockWeCanPrune = std::min(static_cast<unsigned int>(nManualPruneHeight), max_prunable);
    nLastBlockWeCanPrune = std::min(nLastBlockWeCanPrune, (unsigned)std::max(0, nLastPrune));
    int count = 0;
    for (int fileNumber = 0; fileNumber < nLastBlockFile; fileNumber++) {
        if (vinfoBlockFile[fileNumber].nSize == 0 || vinfoBlockFile[fileNumber].nHeightLast > nLastBlockWeCanPrune) {
            continue;
        }
        PruneOneBlockFile(fileNumber);
        setFilesToPrune.insert(fileNumber);
        count++;
    }
    LogPrintf("Prune (Manual): prune_height=%d removed %d blk/rev pairs\n", nLastBlockWeCanPrune, count);
}

/* This function is called from the RPC code for pruneblockchain */
void PruneBlockFilesManual(int nManualPruneHeight) {
    CValidationState state;
    const CChainParams &chainparams = Params();
    if (!::ChainstateActive().FlushStateToDisk(chainparams, state, FlushStateMode::NONE, nManualPruneHeight)) {
        LogPrintf("%s: failed to flush state (%s)\n", __func__, FormatStateMessage(state));
    }
}

/**
 * Prune block and undo files (blk???.dat and undo???.dat) so that the disk space used is less than a user-defined
 * target. The user sets the target (in MB) on the command line or in config file.  This will be run on startup and
 * whenever new space is allocated in a block or undo file, staying below the target. Changing back to unpruned requires
 * a reindex (which in this case means the blockchain must be re-downloaded.)
 *
 * Pruning functions are called from FlushStateToDisk when the global fCheckForPruning flag has been set.
 * Block and undo files are deleted in lock-step (when blk00003.dat is deleted, so is rev00003.dat.)
 * Pruning cannot take place until the longest chain is at least a certain length (100000 on mainnet, 1000 on testnet,
 * 1000 on regtest). Pruning will never delete a block within a defined distance (currently 288) from the active chain's
 * tip. The block index is updated by unsetting HAVE_DATA and HAVE_UNDO for any blocks that were stored in the deleted
 * files. A db flag records the fact that at least some block files have been pruned.
 *
 * @param[out]   setFilesToPrune   The set of file indices that can be unlinked will be returned
 */
static void FindFilesToPrune(std::set<int> &setFilesToPrune, uint64_t nPruneAfterHeight, int nLastPrune) {
    LOCK2(cs_main, cs_LastBlockFile);
    if (::ChainActive().Tip() == nullptr || nPruneTarget == 0) {
        return;
    }
    if ((uint64_t)::ChainActive().Tip()->nHeight <= nPruneAfterHeight) {
        return;
    }

    unsigned int nLastBlockWeCanPrune = ::ChainActive().Tip()->nHeight - MIN_BLOCKS_TO_KEEP;
    // Never prune above the height which is allowed by the prune locks of the
    // running indexes (e.g. the block filter index).
    nLastBlockWeCanPrune = std::min(nLastBlockWeCanPrune, (unsigned)std::max(0, nLastPrune));
    uint64_t nCurrentUsage = CalculateCurrentUsage();
    // We don't check to prune until after we've allocated new space for files
    // So we should leave a buffer under our target to account for another allocation
    // before the next pruning.
    uint64_t nBuffer = BlockFileChunkSize() + UNDOFILE_CHUNK_SIZE;
    uint64_t nBytesToPrune;
    int count = 0;

    if (nCurrentUsage + nBuffer >= nPruneTarget) {
        // On a prune event, the chainstate DB is flushed.
        // To avoid excessive prune events negating the benefit of high dbcache
        // values, we should not prune too rapidly.
        // So when pruning in IBD, increase the buffer a bit to avoid a re-prune too soon.
        if (::ChainstateActive().IsInitialBlockDownload()) {
            // Since this is only relevant during IBD, we use a fixed 10%
            nBuffer += nPruneTarget / 10;
        }

        for (int fileNumber = 0; fileNumber < nLastBlockFile; fileNumber++) {
            nBytesToPrune = vinfoBlockFile[fileNumber].nSize + vinfoBlockFile[fileNumber].nUndoSize;

            if (vinfoBlockFile[fileNumber].nSize == 0) {
                continue;
            }

            if (nCurrentUsage + nBuffer < nPruneTarget) {  // are we below our target?
                break;
            }

            // don't prune files that could have a block within MIN_BLOCKS_TO_KEEP of the main chain's tip but keep
            // scanning
            if (vinfoBlockFile[fileNumber].nHeightLast > nLastBlockWeCanPrune) {
                continue;
            }

            PruneOneBlockFile(fileNumber);
            // Queue up the files for removal
            setFilesToPrune.insert(fileNumber);
            nCurrentUsage -= nBytesToPrune;
            count++;
        }
    }

    LogPrint(BCLog::PRUNE,
             "Prune: target=%dMiB actual=%dMiB diff=%dMiB max_prune_height=%d removed %d blk/rev pairs\n",
             nPruneTarget / 1024 / 1024,
             nCurrentUsage / 1024 / 1024,
             ((int64_t)nPruneTarget - (int64_t)nCurrentUsage) / 1024 / 1024,
             nLastBlockWeCanPrune,
             count);
}

static FlatFileSeq BlockFileSeq() {
    return FlatFileSeq(GetBlocksDir(), "blk", BlockFileChunkSize());
}

static FlatFileSeq UndoFileSeq() {
    return FlatFileSeq(GetBlocksDir(), "rev", UNDOFILE_CHUNK_SIZE);
}

FILE *OpenBlockFile(const FlatFilePos &pos, bool fReadOnly) {
    return BlockFileSeq().Open(pos, fReadOnly);
}

/** Open an undo file (rev?????.dat) */
static FILE *OpenUndoFile(const FlatFilePos &pos, bool fReadOnly) {
    return UndoFileSeq().Open(pos, fReadOnly);
}

fs::path GetBlockPosFilename(const FlatFilePos &pos) {
    return BlockFileSeq().FileName(pos);
}

void BlockManager::UpdatePruneLock(const std::string &name, const PruneLockInfo &lock_info) {
    AssertLockHeld(cs_main);
    m_prune_locks[name] = lock_info;
}

bool BlockManager::DeletePruneLock(const std::string &name) {
    AssertLockHeld(cs_main);
    return m_prune_locks.erase(name) > 0;
}

int GetLastPrunableHeight(const std::unordered_map<std::string, PruneLockInfo> &prune_locks,
                          int tip_height,
                          std::string *limiting_lock) {
    // The last height we may prune. Without any prune lock this is the tip of
    // the active chain, i.e. only the MIN_BLOCKS_TO_KEEP window limits the
    // pruning (see FindFilesToPrune()).
    int last_prune = std::max(0, tip_height);
    if (limiting_lock) limiting_lock->clear();

    for (const auto &prune_lock : prune_locks) {
        if (prune_lock.second.height_first == std::numeric_limits<int>::max()) continue;
        // Remove the buffer and one additional block here to get the actual
        // height that is outside of the buffer.
        const int lock_height = prune_lock.second.height_first - static_cast<int>(PRUNE_LOCK_BUFFER) - 1;
        last_prune = std::max(1, std::min(last_prune, lock_height));
        if (last_prune == lock_height && limiting_lock) {
            *limiting_lock = prune_lock.first;
        }
    }
    return last_prune;
}

CBlockIndex *BlockManager::InsertBlockIndex(const uint256 &hash) {
    AssertLockHeld(cs_main);

    if (hash.IsNull()) {
        return nullptr;
    }

    // Return existing
    BlockMap::iterator mi = m_block_index.find(hash);
    if (mi != m_block_index.end()) {
        return (*mi).second;
    }

    // Create new
    CBlockIndex *pindexNew = new CBlockIndex();
    mi = m_block_index.insert(std::make_pair(hash, pindexNew)).first;
    pindexNew->phashBlock = &((*mi).first);

    return pindexNew;
}

bool BlockManager::LoadBlockIndex(const Consensus::Params &consensus_params,
                                  CBlockTreeDB &blocktree,
                                  std::set<CBlockIndex *, CBlockIndexWorkComparator> &block_index_candidates) {
    if (!blocktree.LoadBlockIndexGuts(
            consensus_params,
            [this](const uint256 &hash) EXCLUSIVE_LOCKS_REQUIRED(cs_main) { return this->InsertBlockIndex(hash); },
            fIsFakeNet)) {
        return false;
    }

    // Calculate nChainWork
    std::vector<std::pair<int, CBlockIndex *>> vSortedByHeight;
    vSortedByHeight.reserve(m_block_index.size());
    for (const std::pair<const uint256, CBlockIndex *> &item : m_block_index) {
        CBlockIndex *pindex = item.second;
        vSortedByHeight.push_back(std::make_pair(pindex->nHeight, pindex));
    }
    sort(vSortedByHeight.begin(), vSortedByHeight.end());
    for (const std::pair<int, CBlockIndex *> &item : vSortedByHeight) {
        if (ShutdownRequested()) {
            return false;
        }
        CBlockIndex *pindex = item.second;
        pindex->nChainWork = (pindex->pprev ? pindex->pprev->nChainWork : 0) + GetBlockProof(*pindex);
        pindex->nTimeMax = (pindex->pprev ? std::max(pindex->pprev->nTimeMax, pindex->nTime) : pindex->nTime);
        // We can link the chain of blocks for which we've received transactions at some point.
        // Pruned nodes may have deleted the block.
        if (pindex->nTx > 0) {
            if (pindex->pprev) {
                if (pindex->pprev->HaveTxsDownloaded()) {
                    pindex->nChainTx = pindex->pprev->nChainTx + pindex->nTx;
                } else {
                    pindex->nChainTx = 0;
                    m_blocks_unlinked.insert(std::make_pair(pindex->pprev, pindex));
                }
            } else {
                pindex->nChainTx = pindex->nTx;
            }
        }
        if (!(pindex->nStatus & BLOCK_FAILED_MASK) && pindex->pprev && (pindex->pprev->nStatus & BLOCK_FAILED_MASK)) {
            pindex->nStatus |= BLOCK_FAILED_CHILD;
            setDirtyBlockIndex.insert(pindex);
        }
        if (pindex->IsValid(BLOCK_VALID_TRANSACTIONS) && (pindex->HaveTxsDownloaded() || pindex->pprev == nullptr)) {
            block_index_candidates.insert(pindex);
        }
        if (pindex->pprev) {
            pindex->BuildSkip();
        }
        if ((pindex->nStatus & BLOCK_FAILED_MASK) && !IsLegacyBalanceOverflowChain(pindex) &&
            (!pindexBestInvalid || pindex->nChainWork > pindexBestInvalid->nChainWork)) {
            pindexBestInvalid = pindex;
        }
        // Active tip is not yet known during LoadBlockIndex(); validated blocks are O(1)
        // via IsValid(BLOCK_VALID_SCRIPTS) and unvalidated on-disk headers fall back to
        // the bounded pprev walk.
        if (pindex->IsValid(BLOCK_VALID_TREE) &&
            IsBetterHeaderTip(pindex, pindexBestHeader, nullptr, m_header_tip_mode)) {
            pindexBestHeader = pindex;
        }
    }

    return true;
}

void BlockManager::Unload() {
    m_failed_blocks.clear();
    m_blocks_unlinked.clear();

    for (const BlockMap::value_type &entry : m_block_index) {
        delete entry.second;
    }

    m_block_index.clear();
}

bool static LoadBlockIndexDB(const CChainParams &chainparams) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
    if (!g_blockman.LoadBlockIndex(
            chainparams.GetConsensus(), *pblocktree, ::ChainstateActive().setBlockIndexCandidates)) {
        return false;
    }

    // Load block file info
    pblocktree->ReadLastBlockFile(nLastBlockFile);
    vinfoBlockFile.resize(nLastBlockFile + 1);
    LogPrintf("%s: last block file = %i\n", __func__, nLastBlockFile);
    for (int nFile = 0; nFile <= nLastBlockFile; nFile++) {
        pblocktree->ReadBlockFileInfo(nFile, vinfoBlockFile[nFile]);
    }
    LogPrintf("%s: last block file info: %s\n", __func__, vinfoBlockFile[nLastBlockFile].ToString());
    for (int nFile = nLastBlockFile + 1; true; nFile++) {
        CBlockFileInfo info;
        if (pblocktree->ReadBlockFileInfo(nFile, info)) {
            vinfoBlockFile.push_back(info);
        } else {
            break;
        }
    }

    // Check presence of blk files
    LogPrintf("Checking all blk files are present...\n");
    std::set<int> setBlkDataFiles;
    for (const std::pair<const uint256, CBlockIndex *> &item : g_blockman.m_block_index) {
        CBlockIndex *pindex = item.second;
        if (pindex->nStatus & BLOCK_HAVE_DATA) {
            setBlkDataFiles.insert(pindex->nFile);
        }
    }
    for (std::set<int>::iterator it = setBlkDataFiles.begin(); it != setBlkDataFiles.end(); it++) {
        FlatFilePos pos(*it, 0);
        if (CAutoFile(OpenBlockFile(pos, true), SER_DISK, CLIENT_VERSION).IsNull()) {
            return false;
        }
    }

    // Check whether we have ever pruned block & undo files
    pblocktree->ReadFlag("prunedblockfiles", fHavePruned);
    if (fHavePruned) {
        LogPrintf("LoadBlockIndexDB(): Block files have previously been pruned\n");
    }

    // Check whether we need to continue reindexing
    bool fReindexing = false;
    pblocktree->ReadReindexing(fReindexing);
    if (fReindexing) {
        fReindex = true;
    }

    return true;
}

bool LoadChainTip(const CChainParams &chainparams) {
    AssertLockHeld(cs_main);
    const CCoinsViewCache &coins_cache = ::ChainstateActive().CoinsTip();
    assert(!coins_cache.GetBestBlock().IsNull());  // Never called when the coins view is empty

    if (::ChainActive().Tip() && ::ChainActive().Tip()->GetBlockHash() == coins_cache.GetBestBlock()) {
        return true;
    }

    // Load pointer to end of best chain
    CBlockIndex *pindex = LookupBlockIndex(coins_cache.GetBestBlock());
    if (!pindex) {
        return false;
    }
    ::ChainActive().SetTip(pindex);

    ::ChainstateActive().PruneBlockIndexCandidates();

    g_blockman.RecomputeBestHeader(::ChainActive().Tip());

    LogPrintf("Loaded best chain: hashBestChain=%s height=%d date=%s progress=%f\n",
              ::ChainActive().Tip()->GetBlockHash().ToString(),
              ::ChainActive().Height(),
              FormatISO8601DateTime(::ChainActive().Tip()->GetBlockTime()),
              GuessVerificationProgress(chainparams.TxData(), ::ChainActive().Tip()));
    return true;
}

CVerifyDB::CVerifyDB() {
    uiInterface.ShowProgress(_("Verifying blocks...").translated, 0, false);
}

CVerifyDB::~CVerifyDB() {
    uiInterface.ShowProgress("", 100, false);
}

bool CVerifyDB::VerifyDB(const CChainParams &chainparams, CCoinsView *coinsview, int nCheckLevel, int nCheckDepth) {
    LOCK(cs_main);
    if (::ChainActive().Tip() == nullptr || ::ChainActive().Tip()->pprev == nullptr) {
        return true;
    }

    // Verify blocks in the best chain
    if (nCheckDepth <= 0 || nCheckDepth > ::ChainActive().Height()) {
        nCheckDepth = ::ChainActive().Height();
    }
    nCheckLevel = std::max(0, std::min(4, nCheckLevel));
    LogPrintf("Verifying last %i blocks at level %i\n", nCheckDepth, nCheckLevel);
    CCoinsViewCache coins(coinsview);
    auto consensus = chainparams.GetConsensus();
    CCustomCSView mnview(*pcustomcsview);
    CBlockIndex *pindex;
    CBlockIndex *pindexFailure = nullptr;
    int nGoodTransactions = 0;
    CValidationState state;
    int reportDone = 0;

    LogPrintf("[0%%]..."); /* Continued */
    for (pindex = ::ChainActive().Tip(); pindex && pindex->pprev; pindex = pindex->pprev) {
        const int percentageDone = std::max(1,
                                            std::min(99,
                                                     (int)(((double)(::ChainActive().Height() - pindex->nHeight)) /
                                                           (double)nCheckDepth * (nCheckLevel >= 4 ? 50 : 100))));
        if (reportDone < percentageDone / 10) {
            // report every 10% step
            LogPrintf("[%d%%]...", percentageDone); /* Continued */
            reportDone = percentageDone / 10;
        }
        uiInterface.ShowProgress(_("Verifying blocks...").translated, percentageDone, false);
        if (pindex->nHeight <= ::ChainActive().Height() - nCheckDepth) {
            break;
        }
        if (fPruneMode && !(pindex->nStatus & BLOCK_HAVE_DATA)) {
            // If pruning, only go back as far as we have data.
            LogPrintf("VerifyDB(): block verification stopping at height %d (pruning, no data)\n", pindex->nHeight);
            break;
        }
        CBlock block;
        CheckContextState ctxState;

        // check level 0: read from disk
        if (!ReadBlockFromDisk(block, pindex, consensus)) {
            return error("VerifyDB(): *** ReadBlockFromDisk failed at %d, hash=%s",
                         pindex->nHeight,
                         pindex->GetBlockHash().ToString());
        }
        // check level 1: verify block validity
        if (nCheckLevel >= 1 &&
            !CheckBlock(block,
                        state,
                        chainparams.GetConsensus(),
                        ctxState,
                        false,
                        pindex->nHeight)) {  // false cause we can check pos context only on ConnectBlock
            return error("%s: *** found bad block at %d, hash=%s (%s)\n",
                         __func__,
                         pindex->nHeight,
                         pindex->GetBlockHash().ToString(),
                         FormatStateMessage(state));
        }
        // check level 2: verify undo validity
        if (nCheckLevel >= 2 && pindex) {
            CBlockUndo undo;
            if (!pindex->GetUndoPos().IsNull()) {
                if (!UndoReadFromDisk(undo, pindex)) {
                    return error("VerifyDB(): *** found bad undo data at %d, hash=%s\n",
                                 pindex->nHeight,
                                 pindex->GetBlockHash().ToString());
                }
            }
        }
        // check level 3: check for inconsistencies during memory-only disconnect of tip blocks
        if (nCheckLevel >= 3 &&
            (coins.DynamicMemoryUsage() + ::ChainstateActive().CoinsTip().DynamicMemoryUsage()) <= nCoinCacheUsage) {
            assert(coins.GetBestBlock() == pindex->GetBlockHash());
            std::vector<CAnchorConfirmMessage> disconnectedConfirms;  // dummy
            DisconnectResult res =
                ::ChainstateActive().DisconnectBlock(block, pindex, coins, mnview, disconnectedConfirms);
            if (res == DISCONNECT_FAILED) {
                return error("VerifyDB(): *** irrecoverable inconsistency in block data at %d, hash=%s",
                             pindex->nHeight,
                             pindex->GetBlockHash().ToString());
            }
            if (res == DISCONNECT_UNCLEAN) {
                nGoodTransactions = 0;
                pindexFailure = pindex;
            } else {
                nGoodTransactions += block.vtx.size();
            }
        }
        if (ShutdownRequested()) {
            return true;
        }
    }
    if (pindexFailure) {
        return error(
            "VerifyDB(): *** coin database inconsistencies found (last %i blocks, %i good transactions before that)\n",
            ::ChainActive().Height() - pindexFailure->nHeight + 1,
            nGoodTransactions);
    }

    // store block count as we move pindex at check level >= 4
    int block_count = ::ChainActive().Height() - pindex->nHeight;

    // check level 4: try reconnecting blocks
    if (nCheckLevel >= 4) {
        while (pindex != ::ChainActive().Tip()) {
            const int percentageDone = std::max(
                1,
                std::min(
                    99,
                    100 - (int)(((double)(::ChainActive().Height() - pindex->nHeight)) / (double)nCheckDepth * 50)));
            if (reportDone < percentageDone / 10) {
                // report every 10% step
                LogPrintf("[%d%%]...", percentageDone); /* Continued */
                reportDone = percentageDone / 10;
            }
            uiInterface.ShowProgress(_("Verifying blocks...").translated, percentageDone, false);
            pindex = ::ChainActive().Next(pindex);
            CBlock block;
            if (!ReadBlockFromDisk(block, pindex, consensus)) {
                return error("VerifyDB(): *** ReadBlockFromDisk failed at %d, hash=%s",
                             pindex->nHeight,
                             pindex->GetBlockHash().ToString());
            }

            bool dummyRewardedAnchors{};
            auto res = ::ChainstateActive().ConnectBlock(
                block, state, pindex, coins, mnview, chainparams, dummyRewardedAnchors);
            if (!res) {
                return error("VerifyDB(): *** found unconnectable block at %d, hash=%s (%s)",
                             pindex->nHeight,
                             pindex->GetBlockHash().ToString(),
                             FormatStateMessage(state));
            }
            if (ShutdownRequested()) {
                return true;
            }
        }
    }

    LogPrintf("[DONE].\n");
    LogPrintf("No coin database inconsistencies in last %i blocks (%i transactions)\n", block_count, nGoodTransactions);

    return true;
}

/** Apply the effects of a block on the utxo cache, ignoring that it may already have been applied. */
bool CChainState::RollforwardBlock(const CBlockIndex *pindex,
                                   CCoinsViewCache &inputs,
                                   CCustomCSView &mnview,
                                   const CChainParams &params) {
    // TODO: merge with ConnectBlock
    CBlock block;
    if (!ReadBlockFromDisk(block, pindex, params.GetConsensus())) {
        return error("ReplayBlock(): ReadBlockFromDisk failed at %d, hash=%s",
                     pindex->nHeight,
                     pindex->GetBlockHash().ToString());
    }

    for (const CTransactionRef &tx : block.vtx) {
        if (!tx->IsCoinBase()) {
            for (const CTxIn &txin : tx->vin) {
                inputs.SpendCoin(txin.prevout);
            }
        }
        // Pass check = true as every addition may be an overwrite.
        AddCoins(inputs, *tx, pindex->nHeight, true);

        /// @todo turn it on when you are sure it is safe
        //        CheckCustomTx(mnview, inputs, *tx, params.GetConsensus(), pindex->nHeight, i, false);
    }
    return true;
}

bool CChainState::ReplayBlocks(const CChainParams &params, CCoinsView *view, CCustomCSView *mnview) {
    LOCK(cs_main);

    CCoinsViewCache cache(view);
    CCustomCSView mncache(*mnview, paccountHistoryDB.get(), pburnHistoryDB.get(), pvaultHistoryDB.get());

    std::vector<uint256> hashHeads = view->GetHeadBlocks();
    if (hashHeads.empty()) {
        return true;  // We're already in a consistent state.
    }
    if (hashHeads.size() != 2) {
        return error("ReplayBlocks(): unknown inconsistent state");
    }

    /// @todo may be it is possible to keep it run? how to safely connect blocks for mndb?
    return error("ReplayBlocks() turned off for safety reasons. Make reindex!");

    uiInterface.ShowProgress(_("Replaying blocks...").translated, 0, false);
    LogPrintf("Replaying blocks\n");

    const CBlockIndex *pindexOld = nullptr;   // Old tip during the interrupted flush.
    const CBlockIndex *pindexNew;             // New tip during the interrupted flush.
    const CBlockIndex *pindexFork = nullptr;  // Latest block common to both the old and the new tip.

    if (m_blockman.m_block_index.count(hashHeads[0]) == 0) {
        return error("ReplayBlocks(): reorganization to unknown block requested");
    }
    pindexNew = m_blockman.m_block_index[hashHeads[0]];

    if (!hashHeads[1].IsNull()) {  // The old tip is allowed to be 0, indicating it's the first flush.
        if (m_blockman.m_block_index.count(hashHeads[1]) == 0) {
            return error("ReplayBlocks(): reorganization from unknown block requested");
        }
        pindexOld = m_blockman.m_block_index[hashHeads[1]];
        pindexFork = LastCommonAncestor(pindexOld, pindexNew);
        assert(pindexFork != nullptr);
    }

    // Rollback along the old branch.
    while (pindexOld != pindexFork) {
        if (pindexOld->nHeight > 0) {  // Never disconnect the genesis block.
            CBlock block;
            if (!ReadBlockFromDisk(block, pindexOld, params.GetConsensus())) {
                return error("RollbackBlock(): ReadBlockFromDisk() failed at %d, hash=%s",
                             pindexOld->nHeight,
                             pindexOld->GetBlockHash().ToString());
            }
            LogPrintf("Rolling back %s (%i)\n", pindexOld->GetBlockHash().ToString(), pindexOld->nHeight);
            std::vector<CAnchorConfirmMessage> disconnectedConfirms;  // dummy
            DisconnectResult res = DisconnectBlock(block, pindexOld, cache, mncache, disconnectedConfirms);
            if (res == DISCONNECT_FAILED) {
                return error("RollbackBlock(): DisconnectBlock failed at %d, hash=%s",
                             pindexOld->nHeight,
                             pindexOld->GetBlockHash().ToString());
            }
            // If DISCONNECT_UNCLEAN is returned, it means a non-existing UTXO was deleted, or an existing UTXO was
            // overwritten. It corresponds to cases where the block-to-be-disconnect never had all its operations
            // applied to the UTXO set. However, as both writing a UTXO and deleting a UTXO are idempotent operations,
            // the result is still a version of the UTXO set with the effects of that block undone.
        }
        pindexOld = pindexOld->pprev;
    }

    // Roll forward from the forking point to the new tip.
    int nForkHeight = pindexFork ? pindexFork->nHeight : 0;
    for (int nHeight = nForkHeight + 1; nHeight <= pindexNew->nHeight; ++nHeight) {
        const CBlockIndex *pindex = pindexNew->GetAncestor(nHeight);
        LogPrintf("Rolling forward %s (%i)\n", pindex->GetBlockHash().ToString(), nHeight);
        uiInterface.ShowProgress(_("Replaying blocks...").translated,
                                 (int)((nHeight - nForkHeight) * 100.0 / (pindexNew->nHeight - nForkHeight)),
                                 false);
        if (!RollforwardBlock(pindex, cache, mncache, params)) {
            return false;
        }
    }

    cache.SetBestBlock(pindexNew->GetBlockHash());
    cache.Flush();
    mncache.Flush();
    mncache.GetHistoryWriters().FlushDB();
    uiInterface.ShowProgress("", 100, false);
    return true;
}

bool ReplayBlocks(const CChainParams &params, CCoinsView *view, CCustomCSView *mnview) {
    return ::ChainstateActive().ReplayBlocks(params, view, mnview);
}

//! Helper for CChainState::RewindBlockIndex
void CChainState::EraseBlockData(CBlockIndex *index) {
    AssertLockHeld(cs_main);
    assert(!m_chain.Contains(index));  // Make sure this block isn't active

    // Reduce validity
    index->nStatus = std::min<unsigned int>(index->nStatus & BLOCK_VALID_MASK, BLOCK_VALID_TREE) |
                     (index->nStatus & ~BLOCK_VALID_MASK);
    // Remove have-data flags.
    index->nStatus &= ~(BLOCK_HAVE_DATA | BLOCK_HAVE_UNDO);
    // Remove storage location.
    index->nFile = 0;
    index->nDataPos = 0;
    index->nUndoPos = 0;
    // Remove various other things
    index->nTx = 0;
    index->nChainTx = 0;
    index->nSequenceId = 0;
    // Make sure it gets written.
    setDirtyBlockIndex.insert(index);
    // Update indexes
    setBlockIndexCandidates.erase(index);
    auto ret = m_blockman.m_blocks_unlinked.equal_range(index->pprev);
    while (ret.first != ret.second) {
        if (ret.first->second == index) {
            m_blockman.m_blocks_unlinked.erase(ret.first++);
        } else {
            ++ret.first;
        }
    }
    // Mark parent as eligible for main chain again
    if (index->pprev && index->pprev->IsValid(BLOCK_VALID_TRANSACTIONS) && index->pprev->HaveTxsDownloaded()) {
        setBlockIndexCandidates.insert(index->pprev);
    }
}

bool CChainState::RewindBlockIndex(const CChainParams &params) {
    // Note that during -reindex-chainstate we are called with an empty m_chain!

    bool best_header_affected = false;
    auto is_best_header_or_ancestor = [](const CBlockIndex *target) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
        return pindexBestHeader != nullptr && target != nullptr &&
               pindexBestHeader->nHeight >= target->nHeight &&
               pindexBestHeader->GetAncestor(target->nHeight) == target;
    };

    // First erase all post-segwit blocks without witness not in the main chain,
    // as this can we done without costly DisconnectTip calls. Active
    // blocks will be dealt with below (releasing cs_main in between).
    {
        LOCK(cs_main);
        for (const auto &entry : m_blockman.m_block_index) {
            if (IsWitnessEnabled(entry.second->pprev, params.GetConsensus()) &&
                !(entry.second->nStatus & BLOCK_OPT_WITNESS) && !m_chain.Contains(entry.second)) {
                if (is_best_header_or_ancestor(entry.second)) {
                    best_header_affected = true;
                }
                EraseBlockData(entry.second);
            }
        }
    }

    // Find what height we need to reorganize to.
    CBlockIndex *tip;
    int nHeight = 1;
    {
        LOCK(cs_main);
        while (nHeight <= m_chain.Height()) {
            // Although SCRIPT_VERIFY_WITNESS is now generally enforced on all
            // blocks in ConnectBlock, we don't need to go back and
            // re-download/re-verify blocks from before segwit actually activated.
            if (IsWitnessEnabled(m_chain[nHeight - 1], params.GetConsensus()) &&
                !(m_chain[nHeight]->nStatus & BLOCK_OPT_WITNESS)) {
                break;
            }
            nHeight++;
        }

        tip = m_chain.Tip();
    }
    // nHeight is now the height of the first insufficiently-validated block, or tipheight + 1

    CValidationState state;
    // Loop until the tip is below nHeight, or we reach a pruned block.
    while (!ShutdownRequested()) {
        {
            LOCK2(cs_main, ::mempool.cs);
            // Make sure nothing changed from under us (this won't happen because RewindBlockIndex runs before
            // importing/network are active)
            assert(tip == m_chain.Tip());
            if (tip == nullptr || tip->nHeight < nHeight) {
                break;
            }
            if (fPruneMode && !(tip->nStatus & BLOCK_HAVE_DATA)) {
                // If pruning, don't try rewinding past the HAVE_DATA point;
                // since older blocks can't be served anyway, there's
                // no need to walk further, and trying to DisconnectTip()
                // will fail (and require a needless reindex/redownload
                // of the blockchain).
                break;
            }

            // Disconnect block
            if (!DisconnectTip(state, params, nullptr)) {
                return error("RewindBlockIndex: unable to disconnect block at height %i (%s)",
                             tip->nHeight,
                             FormatStateMessage(state));
            }

            // Reduce validity flag and have-data flags.
            // We do this after actual disconnecting, otherwise we'll end up writing the lack of data
            // to disk before writing the chainstate, resulting in a failure to continue if interrupted.
            // Note: If we encounter an insufficiently validated block that
            // is on m_chain, it must be because we are a pruning node, and
            // this block or some successor doesn't HAVE_DATA, so we were unable to
            // rewind all the way.  Blocks remaining on m_chain at this point
            // must not have their validity reduced.
            if (is_best_header_or_ancestor(tip)) {
                best_header_affected = true;
            }
            EraseBlockData(tip);

            tip = tip->pprev;
        }
        // Make sure the queue of validation callbacks doesn't grow unboundedly.
        LimitValidationInterfaceQueue();

        // Occasionally flush state to disk.
        if (!FlushStateToDisk(params, state, FlushStateMode::PERIODIC)) {
            LogPrintf("RewindBlockIndex: unable to flush state to disk (%s)\n", FormatStateMessage(state));
            return false;
        }
    }

    {
        LOCK(cs_main);
        if (best_header_affected) {
            m_blockman.RecomputeBestHeader(m_chain.Tip());
        }
        if (m_chain.Tip() != nullptr) {
            // We can't prune block index candidates based on our tip if we have
            // no tip due to m_chain being empty!
            PruneBlockIndexCandidates();

            CheckBlockIndex(params.GetConsensus());
        }
    }

    return true;
}

bool RewindBlockIndex(const CChainParams &params) {
    if (!::ChainstateActive().RewindBlockIndex(params)) {
        return false;
    }

    LOCK(cs_main);
    if (::ChainActive().Tip() != nullptr) {
        // FlushStateToDisk can possibly read ::ChainActive(). Be conservative
        // and skip it here, we're about to -reindex-chainstate anyway, so
        // it'll get called a bunch real soon.
        CValidationState state;
        if (!::ChainstateActive().FlushStateToDisk(params, state, FlushStateMode::ALWAYS)) {
            LogPrintf("RewindBlockIndex: unable to flush state to disk (%s)\n", FormatStateMessage(state));
            return false;
        }
    }

    return true;
}

void CChainState::UnloadBlockIndex() {
    nBlockSequenceId = 1;
    setBlockIndexCandidates.clear();
}

// May NOT be used after any connections are up as much
// of the peer-processing logic assumes a consistent
// block index state
void UnloadBlockIndex() {
    LOCK(cs_main);
    ::ChainActive().SetTip(nullptr);
    g_blockman.Unload();
    pindexBestInvalid = nullptr;
    pindexBestHeader = nullptr;
    mempool.clear();
    vinfoBlockFile.clear();
    nLastBlockFile = 0;
    setDirtyBlockIndex.clear();
    setDirtyFileInfo.clear();
    versionbitscache.Clear();
    for (int b = 0; b < VERSIONBITS_NUM_BITS; b++) {
        warningcache[b].clear();
    }
    fHavePruned = false;

    ::ChainstateActive().UnloadBlockIndex();
}

bool LoadBlockIndex(const CChainParams &chainparams) {
    // Load block index from databases
    bool needs_init = fReindex;
    if (!fReindex) {
        bool ret = LoadBlockIndexDB(chainparams);
        if (!ret) {
            return false;
        }
        needs_init = g_blockman.m_block_index.empty();
    }

    if (needs_init) {
        // Everything here is for *new* reindex/DBs. Thus, though
        // LoadBlockIndexDB may have set fReindex if we shut down
        // mid-reindex previously, we don't check fReindex and
        // instead only check it prior to LoadBlockIndexDB to set
        // needs_init.

        LogPrintf("Initializing databases...\n");
    }
    return true;
}

bool CChainState::LoadGenesisBlock(const CChainParams &chainparams) {
    LOCK(cs_main);

    // Check whether we're already initialized by checking for genesis in
    // m_blockman.m_block_index. Note that we can't use m_chain here, since it is
    // set based on the coins db, not the block index db, which is the only
    // thing loaded at this point.
    if (m_blockman.m_block_index.count(chainparams.GenesisBlock().GetHash())) {
        return true;
    }

    try {
        const CBlock &block = chainparams.GenesisBlock();
        FlatFilePos blockPos = SaveBlockToDisk(block, 0, chainparams, nullptr);
        if (blockPos.IsNull()) {
            return error("%s: writing genesis block to disk failed", __func__);
        }
        CBlockIndex *pindex = m_blockman.AddToBlockIndex(block);
        ReceivedBlockTransactions(block, pindex, blockPos, chainparams.GetConsensus());
    } catch (const std::runtime_error &e) {
        return error("%s: failed to write genesis block: %s", __func__, e.what());
    }

    return true;
}

bool LoadGenesisBlock(const CChainParams &chainparams) {
    return ::ChainstateActive().LoadGenesisBlock(chainparams);
}

void LoadExternalBlockFile(const CChainParams &chainparams, FILE *fileIn, FlatFilePos *dbp) {
    // Map of disk positions for blocks with unknown parent (only used for reindex)
    static std::multimap<uint256, FlatFilePos> mapBlocksUnknownParent;
    int64_t nStart = GetTimeMillis();

    int nLoaded = 0;
    try {
        // This takes over fileIn and calls fclose() on it in the CBufferedFile destructor
        CBufferedFile blkdat(
            fileIn, 2 * MAX_BLOCK_SERIALIZED_SIZE, MAX_BLOCK_SERIALIZED_SIZE + 8, SER_DISK, CLIENT_VERSION);
        uint64_t nRewind = blkdat.GetPos();
        while (!blkdat.eof()) {
            if (ShutdownRequested()) {
                return;
            }

            blkdat.SetPos(nRewind);
            nRewind++;          // start one byte further next time, in case of failure
            blkdat.SetLimit();  // remove former limit
            unsigned int nSize = 0;
            try {
                // locate a header
                unsigned char buf[CMessageHeader::MESSAGE_START_SIZE];
                blkdat.FindByte(chainparams.MessageStart()[0]);
                nRewind = blkdat.GetPos() + 1;
                blkdat >> buf;
                if (memcmp(buf, chainparams.MessageStart(), CMessageHeader::MESSAGE_START_SIZE)) {
                    continue;
                }
                // read size
                blkdat >> nSize;
                if (nSize < 80 || nSize > MAX_BLOCK_SERIALIZED_SIZE) {
                    continue;
                }
            } catch (const std::exception &) {
                // no valid block header found; don't complain
                break;
            }
            try {
                // read block
                uint64_t nBlockPos = blkdat.GetPos();
                if (dbp) {
                    dbp->nPos = nBlockPos;
                }
                blkdat.SetLimit(nBlockPos + nSize);
                blkdat.SetPos(nBlockPos);
                std::shared_ptr<CBlock> pblock = std::make_shared<CBlock>();
                CBlock &block = *pblock;
                blkdat >> block;
                nRewind = blkdat.GetPos();

                uint256 hash = block.GetHash();
                {
                    LOCK(cs_main);
                    // detect out of order blocks, and store them for later
                    if (hash != chainparams.GetConsensus().hashGenesisBlock && !LookupBlockIndex(block.hashPrevBlock)) {
                        LogPrint(BCLog::REINDEX,
                                 "%s: Out of order block %s, parent %s not known\n",
                                 __func__,
                                 hash.ToString(),
                                 block.hashPrevBlock.ToString());
                        if (dbp) {
                            mapBlocksUnknownParent.insert(std::make_pair(block.hashPrevBlock, *dbp));
                        }
                        continue;
                    }

                    // process in case the block isn't known yet
                    CBlockIndex *pindex = LookupBlockIndex(hash);
                    if (!pindex || (pindex->nStatus & BLOCK_HAVE_DATA) == 0) {
                        CValidationState state;
                        if (::ChainstateActive().AcceptBlock(pblock, state, chainparams, nullptr, true, dbp, nullptr)) {
                            nLoaded++;
                        }
                        if (state.IsError()) {
                            break;
                        }
                    } else if (hash != chainparams.GetConsensus().hashGenesisBlock && pindex->nHeight % 1000 == 0) {
                        LogPrint(BCLog::REINDEX,
                                 "Block Import: already had block %s at height %d\n",
                                 hash.ToString(),
                                 pindex->nHeight);
                    }
                }

                // Activate the genesis block so normal node progress can continue
                if (hash == chainparams.GetConsensus().hashGenesisBlock) {
                    CValidationState state;
                    if (!ActivateBestChain(state, chainparams)) {
                        break;
                    }
                }

                NotifyHeaderTip();

                // Recursively process earlier encountered successors of this block
                std::deque<uint256> queue;
                queue.push_back(hash);
                while (!queue.empty()) {
                    uint256 head = queue.front();
                    queue.pop_front();
                    std::pair<std::multimap<uint256, FlatFilePos>::iterator,
                              std::multimap<uint256, FlatFilePos>::iterator>
                        range = mapBlocksUnknownParent.equal_range(head);
                    while (range.first != range.second) {
                        std::multimap<uint256, FlatFilePos>::iterator it = range.first;
                        std::shared_ptr<CBlock> pblockrecursive = std::make_shared<CBlock>();
                        if (ReadBlockFromDisk(*pblockrecursive, it->second, chainparams.GetConsensus())) {
                            LogPrint(BCLog::REINDEX,
                                     "%s: Processing out of order child %s of %s\n",
                                     __func__,
                                     pblockrecursive->GetHash().ToString(),
                                     head.ToString());
                            LOCK(cs_main);
                            CValidationState dummy;
                            if (::ChainstateActive().AcceptBlock(
                                    pblockrecursive, dummy, chainparams, nullptr, true, &it->second, nullptr)) {
                                nLoaded++;
                                queue.push_back(pblockrecursive->GetHash());
                            }
                        }
                        range.first++;
                        mapBlocksUnknownParent.erase(it);
                        NotifyHeaderTip();
                    }
                }
            } catch (const std::exception &e) {
                LogPrintf("%s: Deserialize or I/O error - %s\n", __func__, e.what());
            }
        }
    } catch (const std::runtime_error &e) {
        AbortNode(std::string("System error: ") + e.what());
    }
    LogPrintf("Loaded %i blocks from external file in %dms\n", nLoaded, GetTimeMillis() - nStart);
}

void CChainState::CheckBlockIndex(const Consensus::Params &consensusParams) {
    if (!fCheckBlockIndex) {
        return;
    }

    LOCK(cs_main);

    // During a reindex, we read the genesis block and call CheckBlockIndex before ActivateBestChain,
    // so we have the genesis block in m_blockman.m_block_index but no active chain. (A few of the
    // tests when iterating the block tree require that m_chain has been initialized.)
    if (m_chain.Height() < 0) {
        assert(m_blockman.m_block_index.size() <= 1);
        return;
    }

    // Build forward-pointing map of the entire block tree.
    std::multimap<CBlockIndex *, CBlockIndex *> forward;
    for (const std::pair<const uint256, CBlockIndex *> &entry : m_blockman.m_block_index) {
        forward.insert(std::make_pair(entry.second->pprev, entry.second));
    }

    assert(forward.size() == m_blockman.m_block_index.size());

    std::pair<std::multimap<CBlockIndex *, CBlockIndex *>::iterator,
              std::multimap<CBlockIndex *, CBlockIndex *>::iterator>
        rangeGenesis = forward.equal_range(nullptr);
    CBlockIndex *pindex = rangeGenesis.first->second;
    rangeGenesis.first++;
    assert(rangeGenesis.first == rangeGenesis.second);  // There is only one index entry with parent nullptr.

    // Iterate over the entire block tree, using depth-first search.
    // Along the way, remember whether there are blocks on the path from genesis
    // block being explored which are the first to have certain properties.
    size_t nNodes = 0;
    int nHeight = 0;
    CBlockIndex *pindexFirstInvalid = nullptr;         // Oldest ancestor of pindex which is invalid.
    CBlockIndex *pindexFirstMissing = nullptr;         // Oldest ancestor of pindex which does not have BLOCK_HAVE_DATA.
    CBlockIndex *pindexFirstNeverProcessed = nullptr;  // Oldest ancestor of pindex for which nTx == 0.
    CBlockIndex *pindexFirstNotTreeValid =
        nullptr;  // Oldest ancestor of pindex which does not have BLOCK_VALID_TREE (regardless of being valid or not).
    CBlockIndex *pindexFirstNotTransactionsValid =
        nullptr;  // Oldest ancestor of pindex which does not have BLOCK_VALID_TRANSACTIONS (regardless of being valid
                  // or not).
    CBlockIndex *pindexFirstNotChainValid =
        nullptr;  // Oldest ancestor of pindex which does not have BLOCK_VALID_CHAIN (regardless of being valid or not).
    CBlockIndex *pindexFirstNotScriptsValid = nullptr;  // Oldest ancestor of pindex which does not have
                                                        // BLOCK_VALID_SCRIPTS (regardless of being valid or not).
    while (pindex != nullptr) {
        nNodes++;
        if (pindexFirstInvalid == nullptr && pindex->nStatus & BLOCK_FAILED_VALID) {
            pindexFirstInvalid = pindex;
        }
        if (pindexFirstMissing == nullptr && !(pindex->nStatus & BLOCK_HAVE_DATA)) {
            pindexFirstMissing = pindex;
        }
        if (pindexFirstNeverProcessed == nullptr && pindex->nTx == 0) {
            pindexFirstNeverProcessed = pindex;
        }
        if (pindex->pprev != nullptr && pindexFirstNotTreeValid == nullptr &&
            (pindex->nStatus & BLOCK_VALID_MASK) < BLOCK_VALID_TREE) {
            pindexFirstNotTreeValid = pindex;
        }
        if (pindex->pprev != nullptr && pindexFirstNotTransactionsValid == nullptr &&
            (pindex->nStatus & BLOCK_VALID_MASK) < BLOCK_VALID_TRANSACTIONS) {
            pindexFirstNotTransactionsValid = pindex;
        }
        if (pindex->pprev != nullptr && pindexFirstNotChainValid == nullptr &&
            (pindex->nStatus & BLOCK_VALID_MASK) < BLOCK_VALID_CHAIN) {
            pindexFirstNotChainValid = pindex;
        }
        if (pindex->pprev != nullptr && pindexFirstNotScriptsValid == nullptr &&
            (pindex->nStatus & BLOCK_VALID_MASK) < BLOCK_VALID_SCRIPTS) {
            pindexFirstNotScriptsValid = pindex;
        }

        // Begin: actual consistency checks.
        if (pindex->pprev == nullptr) {
            // Genesis block checks.
            assert(pindex->GetBlockHash() == consensusParams.hashGenesisBlock);  // Genesis block's hash must match.
            assert(pindex == m_chain.Genesis());  // The current active chain's genesis block must be this block.
        }
        if (!pindex->HaveTxsDownloaded()) {
            assert(pindex->nSequenceId <= 0);  // nSequenceId can't be set positive for blocks that aren't linked
                                               // (negative is used for preciousblock)
        }
        // VALID_TRANSACTIONS is equivalent to nTx > 0 for all nodes (whether or not pruning has occurred).
        // HAVE_DATA is only equivalent to nTx > 0 (or VALID_TRANSACTIONS) if no pruning has occurred.
        if (!fHavePruned) {
            // If we've never pruned, then HAVE_DATA should be equivalent to nTx > 0
            assert(!(pindex->nStatus & BLOCK_HAVE_DATA) == (pindex->nTx == 0));
            assert(pindexFirstMissing == pindexFirstNeverProcessed);
        } else {
            // If we have pruned, then we can only say that HAVE_DATA implies nTx > 0
            if (pindex->nStatus & BLOCK_HAVE_DATA) {
                assert(pindex->nTx > 0);
            }
        }
        if (pindex->nStatus & BLOCK_HAVE_UNDO) {
            assert(pindex->nStatus & BLOCK_HAVE_DATA);
        }
        assert(((pindex->nStatus & BLOCK_VALID_MASK) >= BLOCK_VALID_TRANSACTIONS) ==
               (pindex->nTx > 0));  // This is pruning-independent.
        // All parents having had data (at some point) is equivalent to all parents being VALID_TRANSACTIONS, which is
        // equivalent to HaveTxsDownloaded().
        assert((pindexFirstNeverProcessed == nullptr) == pindex->HaveTxsDownloaded());
        assert((pindexFirstNotTransactionsValid == nullptr) == pindex->HaveTxsDownloaded());
        assert(pindex->nHeight == nHeight);  // nHeight must be consistent.
        assert(pindex->pprev == nullptr ||
               pindex->nChainWork >= pindex->pprev->nChainWork);  // For every block except the genesis block, the
                                                                  // chainwork must be larger than the parent's.
        assert(nHeight < 2 ||
               (pindex->pskip && (pindex->pskip->nHeight <
                                  nHeight)));  // The pskip pointer must point back for all but the first 2 blocks.
        assert(pindexFirstNotTreeValid == nullptr);  // All m_blockman.m_block_index entries must at least be TREE valid
        if ((pindex->nStatus & BLOCK_VALID_MASK) >= BLOCK_VALID_TREE) {
            assert(pindexFirstNotTreeValid == nullptr);  // TREE valid implies all parents are TREE valid
        }
        if ((pindex->nStatus & BLOCK_VALID_MASK) >= BLOCK_VALID_CHAIN) {
            assert(pindexFirstNotChainValid == nullptr);  // CHAIN valid implies all parents are CHAIN valid
        }
        if ((pindex->nStatus & BLOCK_VALID_MASK) >= BLOCK_VALID_SCRIPTS) {
            assert(pindexFirstNotScriptsValid == nullptr);  // SCRIPTS valid implies all parents are SCRIPTS valid
        }
        if (pindexFirstInvalid == nullptr) {
            // Checks for not-invalid blocks.
            assert((pindex->nStatus & BLOCK_FAILED_MASK) ==
                   0);  // The failed mask cannot be set for blocks without invalid parents.
        }
        if (!CBlockIndexWorkComparator()(pindex, m_chain.Tip()) && pindexFirstNeverProcessed == nullptr) {
            if (pindexFirstInvalid == nullptr) {
                // If this block sorts at least as good as the current tip and
                // is valid and we have all data for its parents, it must be in
                // setBlockIndexCandidates.  m_chain.Tip() must also be there
                // even if some data has been pruned.
                if (pindexFirstMissing == nullptr || pindex == m_chain.Tip()) {
                    assert(setBlockIndexCandidates.count(pindex));
                }
                // If some parent is missing, then it could be that this block was in
                // setBlockIndexCandidates but had to be removed because of the missing data.
                // In this case it must be in m_blocks_unlinked -- see test below.
            }
        } else {  // If this block sorts worse than the current tip or some ancestor's block has never been seen, it
                  // cannot be in setBlockIndexCandidates.
            assert(setBlockIndexCandidates.count(pindex) == 0);
        }
        // Check whether this block is in m_blocks_unlinked.
        std::pair<std::multimap<CBlockIndex *, CBlockIndex *>::iterator,
                  std::multimap<CBlockIndex *, CBlockIndex *>::iterator>
            rangeUnlinked = m_blockman.m_blocks_unlinked.equal_range(pindex->pprev);
        bool foundInUnlinked = false;
        while (rangeUnlinked.first != rangeUnlinked.second) {
            assert(rangeUnlinked.first->first == pindex->pprev);
            if (rangeUnlinked.first->second == pindex) {
                foundInUnlinked = true;
                break;
            }
            rangeUnlinked.first++;
        }
        if (pindex->pprev && (pindex->nStatus & BLOCK_HAVE_DATA) && pindexFirstNeverProcessed != nullptr &&
            pindexFirstInvalid == nullptr) {
            // If this block has block data available, some parent was never received, and has no invalid parents, it
            // must be in m_blocks_unlinked.
            assert(foundInUnlinked);
        }
        if (!(pindex->nStatus & BLOCK_HAVE_DATA)) {
            assert(!foundInUnlinked);  // Can't be in m_blocks_unlinked if we don't HAVE_DATA
        }
        if (pindexFirstMissing == nullptr) {
            assert(!foundInUnlinked);  // We aren't missing data for any parent -- cannot be in m_blocks_unlinked.
        }
        if (pindex->pprev && (pindex->nStatus & BLOCK_HAVE_DATA) && pindexFirstNeverProcessed == nullptr &&
            pindexFirstMissing != nullptr) {
            // We HAVE_DATA for this block, have received data for all parents at some point, but we're currently
            // missing data for some parent.
            assert(fHavePruned);  // We must have pruned.
            // This block may have entered m_blocks_unlinked if:
            //  - it has a descendant that at some point had more work than the
            //    tip, and
            //  - we tried switching to that descendant but were missing
            //    data for some intermediate block between m_chain and the
            //    tip.
            // So if this block is itself better than m_chain.Tip() and it wasn't in
            // setBlockIndexCandidates, then it must be in m_blocks_unlinked.
            if (!CBlockIndexWorkComparator()(pindex, m_chain.Tip()) && setBlockIndexCandidates.count(pindex) == 0) {
                if (pindexFirstInvalid == nullptr) {
                    assert(foundInUnlinked);
                }
            }
        }
        // assert(pindex->GetBlockHash() == pindex->GetBlockHeader().GetHash()); // Perhaps too slow
        // End: actual consistency checks.

        // Try descending into the first subnode.
        std::pair<std::multimap<CBlockIndex *, CBlockIndex *>::iterator,
                  std::multimap<CBlockIndex *, CBlockIndex *>::iterator>
            range = forward.equal_range(pindex);
        if (range.first != range.second) {
            // A subnode was found.
            pindex = range.first->second;
            nHeight++;
            continue;
        }
        // This is a leaf node.
        // Move upwards until we reach a node of which we have not yet visited the last child.
        while (pindex) {
            // We are going to either move to a parent or a sibling of pindex.
            // If pindex was the first with a certain property, unset the corresponding variable.
            if (pindex == pindexFirstInvalid) {
                pindexFirstInvalid = nullptr;
            }
            if (pindex == pindexFirstMissing) {
                pindexFirstMissing = nullptr;
            }
            if (pindex == pindexFirstNeverProcessed) {
                pindexFirstNeverProcessed = nullptr;
            }
            if (pindex == pindexFirstNotTreeValid) {
                pindexFirstNotTreeValid = nullptr;
            }
            if (pindex == pindexFirstNotTransactionsValid) {
                pindexFirstNotTransactionsValid = nullptr;
            }
            if (pindex == pindexFirstNotChainValid) {
                pindexFirstNotChainValid = nullptr;
            }
            if (pindex == pindexFirstNotScriptsValid) {
                pindexFirstNotScriptsValid = nullptr;
            }
            // Find our parent.
            CBlockIndex *pindexPar = pindex->pprev;
            // Find which child we just visited.
            std::pair<std::multimap<CBlockIndex *, CBlockIndex *>::iterator,
                      std::multimap<CBlockIndex *, CBlockIndex *>::iterator>
                rangePar = forward.equal_range(pindexPar);
            while (rangePar.first->second != pindex) {
                assert(rangePar.first !=
                       rangePar.second);  // Our parent must have at least the node we're coming from as child.
                rangePar.first++;
            }
            // Proceed to the next one.
            rangePar.first++;
            if (rangePar.first != rangePar.second) {
                // Move to the sibling.
                pindex = rangePar.first->second;
                break;
            } else {
                // Move up further.
                pindex = pindexPar;
                nHeight--;
                continue;
            }
        }
    }

    // Check that we actually traversed the entire map.
    assert(nNodes == forward.size());
}

std::string CBlockFileInfo::ToString() const {
    return strprintf("CBlockFileInfo(blocks=%u, size=%u, heights=%u...%u, time=%s...%s)",
                     nBlocks,
                     nSize,
                     nHeightFirst,
                     nHeightLast,
                     FormatISO8601Date(nTimeFirst),
                     FormatISO8601Date(nTimeLast));
}

CBlockFileInfo *GetBlockFileInfo(size_t n) {
    LOCK(cs_LastBlockFile);

    return &vinfoBlockFile.at(n);
}

ThresholdState VersionBitsTipState(const Consensus::Params &params, Consensus::DeploymentPos pos) {
    LOCK(cs_main);
    return VersionBitsState(::ChainActive().Tip(), params, pos, versionbitscache);
}

BIP9Stats VersionBitsTipStatistics(const Consensus::Params &params, Consensus::DeploymentPos pos) {
    LOCK(cs_main);
    return VersionBitsStatistics(::ChainActive().Tip(), params, pos);
}

int VersionBitsTipStateSinceHeight(const Consensus::Params &params, Consensus::DeploymentPos pos) {
    LOCK(cs_main);
    return VersionBitsStateSinceHeight(::ChainActive().Tip(), params, pos, versionbitscache);
}

//! Guess how far we are in the verification process at the given block index
//! require cs_main if pindex has not been validated yet (because nChainTx might be unset)
double GuessVerificationProgress(const ChainTxData &data, const CBlockIndex *pindex) {
    if (pindex == nullptr) {
        return 0.0;
    }

    int64_t nNow = time(nullptr);

    double fTxTotal;

    if (pindex->nChainTx <= data.nTxCount) {
        fTxTotal = data.nTxCount + (nNow - data.nTime) * data.dTxRate;
    } else {
        fTxTotal = pindex->nChainTx + (nNow - pindex->GetBlockTime()) * data.dTxRate;
    }

    return pindex->nChainTx / fTxTotal;
}

class CMainCleanup {
public:
    CMainCleanup() {}
    ~CMainCleanup() {
        // block headers
        BlockMap::iterator it1 = g_blockman.m_block_index.begin();
        for (; it1 != g_blockman.m_block_index.end(); it1++) {
            delete (*it1).second;
        }
        g_blockman.m_block_index.clear();
    }
};
static CMainCleanup instance_of_cmaincleanup;

BlockContext::BlockContext(const uint32_t height,
                           const uint64_t time,
                           const Consensus::Params &consensus,
                           CCustomCSView *view,
                           const std::optional<bool> enabled,
                           const std::shared_ptr<CScopedTemplate> &evmTemplate,
                           const bool prevalidate)
    : view(view),
      isEvmEnabledForBlock(enabled),
      evmTemplate(evmTemplate),
      evmPreValidate(prevalidate),
      height(height),
      time(time),
      consensus(consensus) {
    if (this->view) {
        this->view->SetEnforceAccountMaxMoney(Consensus::IsDF25Active(height, consensus));
    }
}

BlockContext::BlockContext(BlockContext &other, CCustomCSView &otherView)
    : view(&otherView),
      isEvmEnabledForBlock(other.GetEVMEnabledForBlock()),
      evmTemplate(other.GetEVMTemplate()),
      evmPreValidate(other.GetEVMPreValidate()),
      height(other.GetHeight()),
      time(other.GetTime()),
      consensus(other.GetConsensus()) {
    view->SetEnforceAccountMaxMoney(Consensus::IsDF25Active(height, consensus));
}

CCustomCSView &BlockContext::GetView() {
    if (!view) {
        cache = std::make_shared<CCustomCSView>(*pcustomcsview);
        view = cache.get();
    }
    view->SetEnforceAccountMaxMoney(Consensus::IsDF25Active(height, consensus));
    return *view;
}

bool BlockContext::GetEVMEnabledForBlock() {
    if (!isEvmEnabledForBlock) {
        isEvmEnabledForBlock = IsEVMEnabled(GetView());
    }
    return *isEvmEnabledForBlock;
}

bool BlockContext::GetEVMPreValidate() const {
    return evmPreValidate;
}

const std::shared_ptr<CScopedTemplate> &BlockContext::GetEVMTemplate() const {
    return evmTemplate;
}

const uint32_t &BlockContext::GetHeight() const {
    return height;
};

const uint64_t &BlockContext::GetTime() const {
    return time;
};

const Consensus::Params &BlockContext::GetConsensus() const {
    return consensus;
};

void BlockContext::SetView(CCustomCSView &other) {
    view = &other;
    view->SetEnforceAccountMaxMoney(Consensus::IsDF25Active(height, consensus));
}

void BlockContext::SetEVMPreValidate(const bool other) {
    evmPreValidate = other;
}

void BlockContext::SetEVMTemplate(const std::shared_ptr<CScopedTemplate> &id) {
    evmTemplate = id;
}
