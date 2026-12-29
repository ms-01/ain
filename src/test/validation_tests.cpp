// Copyright (c) 2014-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <consensus/merkle.h>
#include <consensus/params.h>
#include <consensus/validation.h>
#include <dfi/accountshistory.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/historywriter.h>
#include <dfi/masternodes.h>
#include <dfi/snapshotmanager.h>
#include <dfi/vaulthistory.h>
#include <init.h>
#include <key.h>
#include <net.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <script/standard.h>
#include <streams.h>
#include <txdb.h>
#include <util/system.h>
#include <validation.h>
#include <validationinterface.h>

#include <test/setup_common.h>

#include <boost/signals2/signal.hpp>
#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

BOOST_FIXTURE_TEST_SUITE(validation_tests, TestingSetup)

static void TestBlockSubsidyHalvings(const Consensus::Params& consensusParams)
{
    /// OFF due to disabled halvings
    return;

    int maxHalvings = 64;
    CAmount nInitialSubsidy = consensusParams.baseBlockSubsidy;

    CAmount nPreviousSubsidy = nInitialSubsidy * 2; // for height == 0
    BOOST_CHECK_EQUAL(nPreviousSubsidy, nInitialSubsidy * 2);
    for (int nHalvings = 0; nHalvings < maxHalvings; nHalvings++) {
        int nHeight = nHalvings * consensusParams.nSubsidyHalvingInterval;
        CAmount nSubsidy = GetBlockSubsidy(nHeight, consensusParams);
        BOOST_CHECK(nSubsidy <= nInitialSubsidy);
        BOOST_CHECK_EQUAL(nSubsidy, nPreviousSubsidy / 2);
        nPreviousSubsidy = nSubsidy;
    }
    BOOST_CHECK_EQUAL(GetBlockSubsidy(maxHalvings * consensusParams.nSubsidyHalvingInterval, consensusParams), 0);
}

static void TestBlockSubsidyHalvings(int nSubsidyHalvingInterval, CAmount baseBlockSubsidy)
{
    Consensus::Params consensusParams;
    consensusParams.nSubsidyHalvingInterval = nSubsidyHalvingInterval;
    consensusParams.baseBlockSubsidy = baseBlockSubsidy;
    TestBlockSubsidyHalvings(consensusParams);
}

BOOST_AUTO_TEST_CASE(block_subsidy_test)
{
    const auto chainParams = CreateChainParams(CBaseChainParams::MAIN);
    TestBlockSubsidyHalvings(chainParams->GetConsensus()); // As in main
    TestBlockSubsidyHalvings(150, 50*COIN); // As in regtest
    TestBlockSubsidyHalvings(1000, 50*COIN); // Just another interval
}

BOOST_AUTO_TEST_CASE(subsidy_limit_test)
{
    /// OFF due to disabled halvings
//    const auto chainParams = CreateChainParams(CBaseChainParams::MAIN);
//    CAmount nSum = 0;
//    for (int nHeight = 0; nHeight < 14000000; nHeight += 1000) {
//        CAmount nSubsidy = GetBlockSubsidy(nHeight, chainParams->GetConsensus());
//        BOOST_CHECK(nSubsidy <= chainParams->GetConsensus().baseBlockSubsidy);
//        nSum += nSubsidy * 1000;
//        BOOST_CHECK(MoneyRange(nSum));
//    }
//    BOOST_CHECK_EQUAL(nSum, CAmount{280000000000000000});
//    BOOST_CHECK_EQUAL(nSum, CAmount{8399999997690000});
//    BOOST_CHECK_EQUAL(nSum, CAmount{2099999997690000});
}

static bool ReturnFalse() { return false; }
static bool ReturnTrue() { return true; }

BOOST_AUTO_TEST_CASE(test_combiner_all)
{
    boost::signals2::signal<bool (), CombinerAll> Test;
    BOOST_CHECK(Test());
    Test.connect(&ReturnFalse);
    BOOST_CHECK(!Test());
    Test.connect(&ReturnTrue);
    BOOST_CHECK(!Test());
    Test.disconnect(&ReturnFalse);
    BOOST_CHECK(Test());
    Test.disconnect(&ReturnTrue);
    BOOST_CHECK(Test());
}

BOOST_AUTO_TEST_CASE(cache_sizes_budget_and_scaling)
{
    const auto savedDbCache = gArgs.GetArg("-dbcache", "");
    const size_t savedCoinCache = nCoinCacheUsage;
    const size_t savedCustomMem = nCustomMemUsage;

    auto runWithDbCache = [](const std::string& mb) {
        gArgs.ForceSetArg("-dbcache", mb);
        CacheSizes sizes{};
        SetupCacheSizes(sizes);
        return sizes;
    };

    // Minimum -dbcache=4: no negative budgets or underflow
    CacheSizes minSizes = runWithDbCache("4");
    BOOST_CHECK_GT(minSizes.customCacheSize, 0);
    BOOST_CHECK_GT(nCustomMemUsage, 0U);
    BOOST_CHECK_GT(nCoinCacheUsage, 0U);

    // Default -dbcache=512: nCustomMemUsage is ~25% of remaining in-memory cache (not 1/256)
    CacheSizes defSizes = runWithDbCache("512");
    BOOST_CHECK_GT(nCustomMemUsage, static_cast<size_t>(50) << 20);
    BOOST_CHECK_GT(nCoinCacheUsage, nCustomMemUsage);
    BOOST_CHECK_LT(defSizes.customCacheSize * 5, 512LL << 20);

    // Large -dbcache=4096: nCustomMemUsage and customCacheSize scale proportionally
    CacheSizes largeSizes = runWithDbCache("4096");
    BOOST_CHECK_GT(nCustomMemUsage, static_cast<size_t>(500) << 20);
    BOOST_CHECK_GE(largeSizes.customCacheSize, defSizes.customCacheSize);
    BOOST_CHECK_LE(largeSizes.customCacheSize * 5, nMaxCoinsDBCache << 20);
    BOOST_CHECK_LE(largeSizes.customCacheSize * 5 + largeSizes.coinDBCache +
                       largeSizes.blockTreeDBCache + largeSizes.txIndexCache +
                       static_cast<int64_t>(nCustomMemUsage + nCoinCacheUsage),
                   4096LL << 20);

    gArgs.ForceSetArg("-dbcache", savedDbCache.empty() ? std::to_string(nDefaultDbCache) : savedDbCache);
    nCoinCacheUsage = savedCoinCache;
    nCustomMemUsage = savedCustomMem;
}

//! Build a minimal block with a single (valid) coinbase transaction.
static CBlock MakeCheckBlockTestBlock()
{
    CBlock block;
    block.nVersion = 1;
    block.hashPrevBlock = uint256();
    block.nTime = 1231006505;
    block.nBits = 0x207fffff;

    CMutableTransaction coinbase;
    coinbase.vin.resize(1);
    coinbase.vin[0].scriptSig = CScript() << OP_0 << OP_0;
    coinbase.vin[0].nSequence = 0xffffffff;
    coinbase.vout.resize(1);
    coinbase.vout[0].nValue = 50 * COIN;
    coinbase.vout[0].scriptPubKey = CScript() << OP_TRUE;
    block.vtx.push_back(MakeTransactionRef(std::move(coinbase)));

    return block;
}

//! Consensus params with the merkle root check enabled for every height > 0.
static Consensus::Params MerkleRootAlwaysCheckedParams()
{
    Consensus::Params params = Params().GetConsensus();
    params.DF8EunosHeight = 1;
    params.DF9EunosKampungHeight = 1;
    return params;
}

static std::vector<uint8_t> SerializeBlockForTest(const CBlock &block)
{
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << block;
    return std::vector<uint8_t>(ss.begin(), ss.end());
}

BOOST_AUTO_TEST_CASE(check_block_is_stateless)
{
    // CheckBlock() must not cache its verdict on the block object: it has to be a pure
    // function of the block contents and the given parameters.
    const Consensus::Params consensus = MerkleRootAlwaysCheckedParams();

    CBlock block = MakeCheckBlockTestBlock();
    block.hashMerkleRoot = BlockMerkleRoot(block);

    const std::vector<uint8_t> serializedBefore = SerializeBlockForTest(block);

    CheckContextState ctxState;
    CValidationState state;
    BOOST_CHECK(CheckBlock(block, state, consensus, ctxState, false, 100, true));
    BOOST_CHECK(state.IsValid());

    // The block must not be modified by the check.
    BOOST_CHECK(serializedBefore == SerializeBlockForTest(block));

    // A repeated check must yield the same verdict (no hidden "already checked" state).
    CheckContextState ctxState2;
    CValidationState state2;
    BOOST_CHECK(CheckBlock(block, state2, consensus, ctxState2, false, 100, true));
    BOOST_CHECK(state2.IsValid());
    BOOST_CHECK(serializedBefore == SerializeBlockForTest(block));

    // A block mutated after a successful check must be rejected by the next check.
    CMutableTransaction mutated(*block.vtx[0]);
    mutated.vout[0].nValue = 49 * COIN;
    block.vtx[0] = MakeTransactionRef(std::move(mutated));

    CheckContextState ctxState3;
    CValidationState state3;
    BOOST_CHECK(!CheckBlock(block, state3, consensus, ctxState3, false, 100, true));
    BOOST_CHECK(state3.IsInvalid());
    BOOST_CHECK_EQUAL(state3.GetRejectReason(), "bad-txnmrklroot");
}

BOOST_AUTO_TEST_CASE(check_block_merkle_window_parameter_sensitivity)
{
    // A block with a deliberately wrong merkle root.
    CBlock block = MakeCheckBlockTestBlock();
    block.hashMerkleRoot = uint256();

    // Inside the [DF8EunosHeight, DF9EunosKampungHeight) window the merkle root check is
    // skipped, so the block is accepted.
    Consensus::Params windowed = Params().GetConsensus();
    windowed.DF8EunosHeight = 1;
    windowed.DF9EunosKampungHeight = 1000;

    // Outside of that window the merkle root check is active for the very same height.
    Consensus::Params active = Params().GetConsensus();
    active.DF8EunosHeight = 1;
    active.DF9EunosKampungHeight = 50;

    const int height = 100;

    CheckContextState ctxState;
    CValidationState state;
    BOOST_CHECK(CheckBlock(block, state, windowed, ctxState, true, height, true));
    BOOST_CHECK(state.IsValid());

    // The same block must be rejected once the merkle root check applies. A cached
    // "already checked" state would wrongly accept it here.
    CheckContextState ctxState2;
    CValidationState state2;
    BOOST_CHECK(!CheckBlock(block, state2, active, ctxState2, true, height, true));
    BOOST_CHECK(state2.IsInvalid());
    BOOST_CHECK_EQUAL(state2.GetRejectReason(), "bad-txnmrklroot");
}

/**
 * The minter key of a header must be recovered on demand: CBlockHeader must not keep the
 * recovered key in a mutable member, because a block is shared between the net thread, the
 * validation thread and the RPC layer via a std::shared_ptr<const CBlock>.
 */
BOOST_AUTO_TEST_CASE(extract_minter_key_is_pure_and_reentrant)
{
    CBlock block = MakeCheckBlockTestBlock();

    CKey key;
    key.MakeNewKey(true);
    BOOST_REQUIRE(key.SignCompact(block.GetHashToSign(), block.sig));
    const CKeyID expectedKeyID = key.GetPubKey().GetID();

    CKeyID recoveredKeyID;
    BOOST_REQUIRE(block.ExtractMinterKey(recoveredKeyID));
    BOOST_CHECK(recoveredKeyID == expectedKeyID);

    // The extraction must not modify the header in any way.
    const std::vector<uint8_t> serializedBefore = SerializeBlockForTest(block);
    CKeyID recoveredKeyID2;
    BOOST_REQUIRE(block.ExtractMinterKey(recoveredKeyID2));
    BOOST_CHECK(recoveredKeyID2 == expectedKeyID);
    BOOST_CHECK(serializedBefore == SerializeBlockForTest(block));

    // Concurrent readers of the very same (shared, immutable) block must all see the same
    // results - there is no shared mutable state that could be raced on.
    std::shared_ptr<const CBlock> sharedBlock = std::make_shared<const CBlock>(block);
    const uint256 expectedHash = sharedBlock->GetHash();

    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&sharedBlock, &expectedKeyID, expectedHash, &failures]() {
            for (int j = 0; j < 100; ++j) {
                CKeyID keyID;
                if (!sharedBlock->ExtractMinterKey(keyID) || keyID != expectedKeyID) {
                    ++failures;
                }
                if (sharedBlock->GetHash() != expectedHash) {
                    ++failures;
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    BOOST_CHECK_EQUAL(failures.load(), 0);
}

/**
 * The stateless block check must not require cs_main: it is executed outside of the critical
 * section of the block admission path.
 */
BOOST_AUTO_TEST_CASE(check_block_does_not_require_cs_main)
{
    const Consensus::Params consensus = MerkleRootAlwaysCheckedParams();

    CBlock block = MakeCheckBlockTestBlock();
    block.hashMerkleRoot = BlockMerkleRoot(block);

    std::promise<void> done;
    auto future = done.get_future();
    std::thread worker([&block, &consensus, &done]() {
        CheckContextState ctxState;
        CValidationState state;
        CheckBlock(block, state, consensus, ctxState, false, 1, true);
        done.set_value();
    });

    {
        // While cs_main is held by this thread the stateless check has to make progress.
        LOCK(cs_main);
        BOOST_CHECK(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    }
    worker.join();
}

/**
 * Collects the reject reason of the last block that failed the stateless check.
 */
class BlockCheckedCatcher : public CValidationInterface
{
public:
    std::string rejectReason;

    void BlockChecked(const CBlock& block, const CValidationState& state) override
    {
        rejectReason = state.GetRejectReason();
    }
};

/**
 * A block with an unknown parent must still be rejected with "prev-blk-not-found".
 */
BOOST_AUTO_TEST_CASE(process_new_block_rejects_unknown_parent)
{
    CBlock block = MakeCheckBlockTestBlock();
    block.hashPrevBlock = uint256S("0x01");

    BlockCheckedCatcher catcher;
    RegisterValidationInterface(&catcher);

    bool newBlock{false};
    const bool processed = ProcessNewBlock(Params(), std::make_shared<CBlock>(block), true, &newBlock);

    UnregisterValidationInterface(&catcher);

    BOOST_CHECK(!processed);
    BOOST_CHECK_EQUAL(catcher.rejectReason, "prev-blk-not-found");
}

/**
 * A block with a manipulated merkle root must still be rejected with "bad-txnmrklroot".
 */
BOOST_AUTO_TEST_CASE(process_new_block_rejects_manipulated_merkle_root)
{
    CBlock block = MakeCheckBlockTestBlock();
    block.hashPrevBlock = Params().GenesisBlock().GetHash();
    block.hashMerkleRoot = uint256();

    BlockCheckedCatcher catcher;
    RegisterValidationInterface(&catcher);

    bool newBlock{false};
    const bool processed = ProcessNewBlock(Params(), std::make_shared<CBlock>(block), true, &newBlock);

    UnregisterValidationInterface(&catcher);

    BOOST_CHECK(!processed);
    BOOST_CHECK_EQUAL(catcher.rejectReason, "bad-txnmrklroot");
}

/**
 * Verify that IsInitialBlockDownload() bypasses the nMaxTipAge check strictly
 * at m_chain.Height() == consensus.nBalanceOverflowHeight - 1 (when
 * 1 < nBalanceOverflowHeight < INT_MAX and nChainWork >= nMinimumChainWork).
 */
BOOST_AUTO_TEST_CASE(ibd_maxtipage_bypass_at_autoreset_height)
{
    auto &consensus = const_cast<Consensus::Params &>(Params().GetConsensus());
    const int origOverflowHeight = consensus.nBalanceOverflowHeight;
    const arith_uint256 origMinWork = nMinimumChainWork;
    const int64_t origMaxTipAge = nMaxTipAge;
    CBlockIndex *const origBestHeader = pindexBestHeader;

    // Restore global state even if an assertion fails.
    struct RestoreGuard {
        Consensus::Params &c;
        int h;
        arith_uint256 w;
        int64_t age;
        CBlockIndex *bestHeader;
        ~RestoreGuard() {
            c.nBalanceOverflowHeight = h;
            nMinimumChainWork = w;
            nMaxTipAge = age;
            pindexBestHeader = bestHeader;
        }
    } guard{consensus, origOverflowHeight, origMinWork, origMaxTipAge, origBestHeader};

    nMaxTipAge = 3600;
    nMinimumChainWork = arith_uint256(10);
    pindexBestHeader = nullptr;
    const uint32_t agedTime = static_cast<uint32_t>(GetTime() - nMaxTipAge - 86400);

    // Build a small 5-block chain (heights 0..4) with an aged timestamp.
    std::vector<CBlockIndex> blocks(5);
    for (int i = 0; i < 5; ++i) {
        blocks[i].nHeight = i;
        blocks[i].nTime = agedTime;
        blocks[i].nChainWork = arith_uint256(10);
        blocks[i].pprev = (i > 0) ? &blocks[i - 1] : nullptr;
    }

    // 1. Regtest default (nBalanceOverflowHeight == 1) at genesis (height 0): must stay in IBD.
    {
        consensus.nBalanceOverflowHeight = 1;
        CChainState cs;
        cs.m_chain.SetTip(&blocks[0]);
        BOOST_CHECK(cs.IsInitialBlockDownload());
    }

    // 2. Aged tip below nBalanceOverflowHeight - 1 (height 2 vs 4 - 1 = 3): must stay in IBD.
    {
        consensus.nBalanceOverflowHeight = 4;
        CChainState cs;
        cs.m_chain.SetTip(&blocks[2]);
        BOOST_CHECK(cs.IsInitialBlockDownload());
    }

    // 3. Aged tip at nBalanceOverflowHeight - 1 (height 3 == 4 - 1) with sufficient chain work: exits IBD.
    {
        consensus.nBalanceOverflowHeight = 4;
        CChainState cs;
        cs.m_chain.SetTip(&blocks[3]);
        BOOST_CHECK(!cs.IsInitialBlockDownload());
    }

    // 4. Aged tip at nBalanceOverflowHeight - 1 but below nMinimumChainWork: must stay in IBD.
    {
        consensus.nBalanceOverflowHeight = 4;
        blocks[3].nChainWork = arith_uint256(5);
        CChainState cs;
        cs.m_chain.SetTip(&blocks[3]);
        BOOST_CHECK(cs.IsInitialBlockDownload());
        blocks[3].nChainWork = arith_uint256(10);
    }

    // 5. Disabled / INT_MAX height: must stay in IBD.
    {
        consensus.nBalanceOverflowHeight = std::numeric_limits<int>::max();
        CChainState cs;
        cs.m_chain.SetTip(&blocks[3]);
        BOOST_CHECK(cs.IsInitialBlockDownload());
    }

    // 6. Aged tip at nBalanceOverflowHeight - 1 with a higher header known (headers > blocks): must stay in IBD.
    {
        consensus.nBalanceOverflowHeight = 4;
        pindexBestHeader = &blocks[4];
        CChainState cs;
        cs.m_chain.SetTip(&blocks[3]);
        BOOST_CHECK(cs.IsInitialBlockDownload());
    }

    // 7. Aged tip at nBalanceOverflowHeight - 1 with best header at tip height (headers == blocks): exits IBD.
    {
        consensus.nBalanceOverflowHeight = 4;
        pindexBestHeader = &blocks[3];
        CChainState cs;
        cs.m_chain.SetTip(&blocks[3]);
        BOOST_CHECK(!cs.IsInitialBlockDownload());
    }
}

/**
 * Verify EnforceMNVersionGate() pre-flight fail-closed checks:
 *   1. fAllowRewind == false on a violating active chain fails with "gate-rewind-disabled"
 *      without mutating active chain tip or side-branch block index flags.
 *   2. Missing BLOCK_HAVE_UNDO or BLOCK_HAVE_DATA in the rewind range fails with
 *      "gate-rewind-no-data" without mutating active chain tip or side-branch flags.
 */
BOOST_AUTO_TEST_CASE(enforce_mn_version_gate_preflight_fail_closed)
{
    auto &consensus = const_cast<Consensus::Params &>(Params().GetConsensus());
    const int origGateHeight = consensus.nMNVersionGateHeight;
    const int64_t origGateMinTime = consensus.nMNVersionGateMinTime;

    struct RestoreGuard {
        Consensus::Params &c;
        int h;
        int64_t minTime;
        ~RestoreGuard() {
            c.nMNVersionGateHeight = h;
            c.nMNVersionGateMinTime = minTime;
        }
    } guard{consensus, origGateHeight, origGateMinTime};

    consensus.nMNVersionGateHeight = 3;
    consensus.nMNVersionGateMinTime = 0;

    // Build a 5-block active chain (heights 0..4) where heights 3 and 4 lack VERSION_BIT_BALANCE_OVERFLOW,
    // plus a violating side-branch block at height 3 off height 2.
    std::vector<uint256> hashes(6);
    std::vector<CBlockIndex> blocks(6);
    for (int i = 0; i < 6; ++i) {
        hashes[i] = uint256S(strprintf("%064x", i + 1));
        blocks[i].phashBlock = &hashes[i];
        blocks[i].nVersion = 0x20000000; // legacy version without bit 24
        blocks[i].nTime = 1700000000 + i * 30;
        blocks[i].nStatus = BLOCK_VALID_SCRIPTS | BLOCK_HAVE_DATA | BLOCK_HAVE_UNDO;
    }
    for (int i = 0; i < 5; ++i) {
        blocks[i].nHeight = i;
        blocks[i].pprev = (i > 0) ? &blocks[i - 1] : nullptr;
    }
    // Side-branch violator at height 3 attached to height 2.
    blocks[5].nHeight = 3;
    blocks[5].pprev = &blocks[2];

    BlockManager blockman;
    {
        LOCK(cs_main);
        for (int i = 0; i < 6; ++i) {
            blockman.m_block_index.emplace(hashes[i], &blocks[i]);
        }
    }
    CChainState cs(blockman);
    cs.m_chain.SetTip(&blocks[4]);

    // 1. fAllowRewind == false must fail closed with "gate-rewind-disabled" without mutating state.
    {
        CValidationState state;
        int nRewound = -1;
        BOOST_CHECK(!cs.EnforceMNVersionGate(state, Params(), /*fAllowRewind=*/false, nRewound));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "gate-rewind-disabled");
        BOOST_CHECK_EQUAL(nRewound, 0);
        BOOST_CHECK_EQUAL(cs.m_chain.Height(), 4);
        BOOST_CHECK_EQUAL(blocks[3].nStatus & BLOCK_FAILED_MASK, 0);
        BOOST_CHECK_EQUAL(blocks[4].nStatus & BLOCK_FAILED_MASK, 0);
        BOOST_CHECK_EQUAL(blocks[5].nStatus & BLOCK_FAILED_MASK, 0);
        const std::string initErr = FormatMNVersionGateInitError(state);
        BOOST_CHECK(initErr.find("gate-rewind-disabled") != std::string::npos);
        BOOST_CHECK(initErr.find("bad-version(0x20000000)") != std::string::npos);
        BOOST_CHECK(initErr.find("missing overflow fix signal") != std::string::npos);
        BOOST_CHECK(initErr.find("time-before-restart") == std::string::npos);
        BOOST_CHECK(initErr.find("Remove -autoreset=0") != std::string::npos);
        BOOST_CHECK(initErr.find("-reindex") == std::string::npos);
    }

    // 2. Missing BLOCK_HAVE_UNDO on a block in the rewind range must fail closed with "gate-rewind-no-data".
    {
        blocks[3].nStatus &= ~BLOCK_HAVE_UNDO;
        CValidationState state;
        int nRewound = -1;
        BOOST_CHECK(!cs.EnforceMNVersionGate(state, Params(), /*fAllowRewind=*/true, nRewound));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "gate-rewind-no-data");
        BOOST_CHECK_EQUAL(nRewound, 0);
        BOOST_CHECK_EQUAL(cs.m_chain.Height(), 4);
        BOOST_CHECK_EQUAL(blocks[5].nStatus & BLOCK_FAILED_MASK, 0);
        const std::string initErr = FormatMNVersionGateInitError(state);
        BOOST_CHECK(initErr.find("gate-rewind-no-data") != std::string::npos);
        BOOST_CHECK(initErr.find("Sync again from an upgraded node") != std::string::npos);
        BOOST_CHECK(initErr.find("-reindex") == std::string::npos);
        blocks[3].nStatus |= BLOCK_HAVE_UNDO;
    }

    // 3. Missing BLOCK_HAVE_DATA on the tip block in the rewind range must also fail closed with "gate-rewind-no-data".
    {
        blocks[4].nStatus &= ~BLOCK_HAVE_DATA;
        CValidationState state;
        int nRewound = -1;
        BOOST_CHECK(!cs.EnforceMNVersionGate(state, Params(), /*fAllowRewind=*/true, nRewound));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "gate-rewind-no-data");
        BOOST_CHECK_EQUAL(nRewound, 0);
        BOOST_CHECK_EQUAL(cs.m_chain.Height(), 4);
        BOOST_CHECK_EQUAL(blocks[5].nStatus & BLOCK_FAILED_MASK, 0);
        const std::string initErr = FormatMNVersionGateInitError(state);
        BOOST_CHECK(initErr.find("gate-rewind-no-data") != std::string::npos);
        BOOST_CHECK(initErr.find("-reindex") == std::string::npos);
        blocks[4].nStatus |= BLOCK_HAVE_DATA;
    }

    // 4. Bit-24 block dated before nMNVersionGateMinTime must report "time-before-restart"
    //    and include the block/min timestamps in the refusal message.
    {
        for (int i = 3; i < 6; ++i) {
            blocks[i].nVersion = 0x20000000 | Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW;
        }
        const int64_t minTime = blocks[3].nTime + 60;
        consensus.nMNVersionGateMinTime = minTime;

        CValidationState state;
        int nRewound = -1;
        BOOST_CHECK(!cs.EnforceMNVersionGate(state, Params(), /*fAllowRewind=*/false, nRewound));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "gate-rewind-disabled");
        BOOST_CHECK_EQUAL(nRewound, 0);
        const std::string debugMsg = state.GetDebugMessage();
        BOOST_CHECK(debugMsg.find("time-before-restart") != std::string::npos);
        BOOST_CHECK(debugMsg.find(strprintf("Block time: %d Min time: %d", blocks[3].nTime, minTime)) != std::string::npos);
        BOOST_CHECK(debugMsg.find("bad-version") == std::string::npos);
        const std::string initErr = FormatMNVersionGateInitError(state);
        BOOST_CHECK(initErr.find("gate-rewind-disabled") != std::string::npos);
        BOOST_CHECK(initErr.find("time-before-restart") != std::string::npos);
        BOOST_CHECK(initErr.find("Remove -autoreset=0") != std::string::npos);
        BOOST_CHECK(initErr.find("-reindex") == std::string::npos);
    }

    {
        LOCK(cs_main);
        blockman.m_block_index.clear();
    }
}

BOOST_AUTO_TEST_CASE(format_mn_version_gate_init_error)
{
    {
        CValidationState state;
        state.Invalid(ValidationInvalidReason::CONSENSUS, false, "gate-rewind-disabled",
                      "Remove -autoreset=0 to rewind to height 10");
        const std::string msg = FormatMNVersionGateInitError(state);
        BOOST_CHECK(msg.find("gate-rewind-disabled") != std::string::npos);
        BOOST_CHECK(msg.find("Remove -autoreset=0") != std::string::npos);
        BOOST_CHECK(msg.find("-reindex") == std::string::npos);
    }

    {
        CValidationState state;
        state.Invalid(ValidationInvalidReason::CONSENSUS, false, "gate-rewind-no-data",
                      "Sync again from an upgraded node");
        const std::string msg = FormatMNVersionGateInitError(state);
        BOOST_CHECK(msg.find("gate-rewind-no-data") != std::string::npos);
        BOOST_CHECK(msg.find("Sync again from an upgraded node") != std::string::npos);
        BOOST_CHECK(msg.find("-reindex") == std::string::npos);
    }

    {
        CValidationState state;
        state.Invalid(ValidationInvalidReason::CONSENSUS, false, "gate-rewind-failed",
                      "InvalidateBlock stopped early");
        const std::string msg = FormatMNVersionGateInitError(state);
        BOOST_CHECK(msg.find("gate-rewind-failed") != std::string::npos);
        BOOST_CHECK(msg.find("-reindex") != std::string::npos);
    }

    {
        CValidationState state;
        state.Error("flush-state-failed");
        const std::string msg = FormatMNVersionGateInitError(state);
        BOOST_CHECK(msg.find("flush-state-failed") != std::string::npos);
        BOOST_CHECK(msg.find("-reindex") != std::string::npos);
    }
}

BOOST_AUTO_TEST_CASE(block_subsidy_eunos_emission_reduction)
{
    const auto chainParams = CreateChainParams(CBaseChainParams::MAIN);
    const Consensus::Params& consensus = chainParams->GetConsensus();

    // Below Eunos height: baseBlockSubsidy
    BOOST_CHECK_EQUAL(GetBlockSubsidy(0, consensus), consensus.baseBlockSubsidy);
    BOOST_CHECK_EQUAL(GetBlockSubsidy(consensus.DF8EunosHeight - 1, consensus), consensus.baseBlockSubsidy);

    // At Eunos height: newBaseBlockSubsidy
    const CAmount eunosStart = GetBlockSubsidy(consensus.DF8EunosHeight, consensus);
    BOOST_CHECK_EQUAL(eunosStart, consensus.newBaseBlockSubsidy);

    // Within first reduction period: constant
    BOOST_CHECK_EQUAL(GetBlockSubsidy(consensus.DF8EunosHeight + consensus.emissionReductionPeriod - 1, consensus),
                      eunosStart);

    // After 1 and 2 reduction periods: strictly decreasing
    const CAmount after1 = GetBlockSubsidy(consensus.DF8EunosHeight + consensus.emissionReductionPeriod, consensus);
    const CAmount after2 = GetBlockSubsidy(consensus.DF8EunosHeight + 2 * consensus.emissionReductionPeriod, consensus);
    BOOST_CHECK(after1 > 0 && after1 < eunosStart);
    BOOST_CHECK(after2 > 0 && after2 < after1);

    // Far future height: decays to zero
    const int farHeight = consensus.DF8EunosHeight + 2000 * consensus.emissionReductionPeriod;
    BOOST_CHECK_EQUAL(GetBlockSubsidy(farHeight, consensus), 0);
}

BOOST_AUTO_TEST_CASE(check_block_error_branches)
{
    const auto chainParams = CreateChainParams(CBaseChainParams::REGTEST);
    const Consensus::Params& consensus = chainParams->GetConsensus();

    auto makeCoinbase = [](int height, CAmount value) {
        CMutableTransaction cb;
        cb.vin.resize(1);
        cb.vin[0].prevout.SetNull();
        cb.vin[0].scriptSig = CScript() << height << OP_0;
        cb.vout.resize(1);
        cb.vout[0].nValue = value;
        cb.vout[0].scriptPubKey = CScript() << OP_TRUE;
        return MakeTransactionRef(std::move(cb));
    };

    auto makeRegularTx = [](const uint256& prevHash, uint32_t idx, CAmount value) {
        CMutableTransaction tx;
        tx.vin.emplace_back(COutPoint(prevHash, idx), CScript() << OP_TRUE);
        tx.vout.emplace_back(value, CScript() << OP_TRUE);
        return MakeTransactionRef(std::move(tx));
    };

    // 1. Empty vtx -> bad-blk-length
    {
        CBlock block;
        block.hashMerkleRoot = BlockMerkleRoot(block);
        CValidationState state;
        CheckContextState ctx;
        BOOST_CHECK(!CheckBlock(block, state, consensus, ctx, /*fCheckPOS=*/false, 1, /*fCheckMerkleRoot=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-blk-length");
    }

    // 2. First tx is not coinbase -> bad-cb-missing
    {
        CBlock block;
        block.vtx.push_back(makeRegularTx(uint256S("01"), 0, 1000));
        block.hashMerkleRoot = BlockMerkleRoot(block);
        CValidationState state;
        CheckContextState ctx;
        BOOST_CHECK(!CheckBlock(block, state, consensus, ctx, /*fCheckPOS=*/false, 1, /*fCheckMerkleRoot=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-cb-missing");
    }

    // 3. Multiple coinbases -> bad-cb-multiple
    {
        CBlock block;
        block.vtx.push_back(makeCoinbase(1, 50 * COIN));
        block.vtx.push_back(makeCoinbase(2, 50 * COIN));
        block.hashMerkleRoot = BlockMerkleRoot(block);
        CValidationState state;
        CheckContextState ctx;
        BOOST_CHECK(!CheckBlock(block, state, consensus, ctx, /*fCheckPOS=*/false, 1, /*fCheckMerkleRoot=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-cb-multiple");
    }

    // 4. Duplicate transaction (CVE-2012-2459 merkle malleability) -> bad-txns-duplicate
    {
        CBlock block;
        block.vtx.push_back(makeCoinbase(1, 50 * COIN));
        block.vtx.push_back(makeRegularTx(uint256S("01"), 0, 1000));
        auto dupTx = makeRegularTx(uint256S("02"), 0, 1000);
        block.vtx.push_back(dupTx);
        block.vtx.push_back(dupTx);
        block.hashMerkleRoot = BlockMerkleRoot(block);
        CValidationState state;
        CheckContextState ctx;
        BOOST_CHECK(!CheckBlock(block, state, consensus, ctx, /*fCheckPOS=*/false, 1, /*fCheckMerkleRoot=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-duplicate");
    }

    // 5. Bad merkle root -> bad-txnmrklroot
    {
        CBlock block;
        block.vtx.push_back(makeCoinbase(1, 50 * COIN));
        block.hashMerkleRoot = uint256S("deadbeef");
        CValidationState state;
        CheckContextState ctx;
        BOOST_CHECK(!CheckBlock(block, state, consensus, ctx, /*fCheckPOS=*/false, 1, /*fCheckMerkleRoot=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txnmrklroot");
    }

    // 6. Invalid transaction inside block (negative output value) -> bad-txns-vout-negative
    {
        CBlock block;
        block.vtx.push_back(makeCoinbase(1, 50 * COIN));
        block.vtx.push_back(makeRegularTx(uint256S("03"), 0, -1));
        block.hashMerkleRoot = BlockMerkleRoot(block);
        CValidationState state;
        CheckContextState ctx;
        BOOST_CHECK(!CheckBlock(block, state, consensus, ctx, /*fCheckPOS=*/false, 1, /*fCheckMerkleRoot=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-vout-negative");
    }

    // 7. Invalid PoS signature when fCheckPOS=true and fIsFakeNet=false -> high-hash
    {
        const bool prevFakeNet = fIsFakeNet;
        fIsFakeNet = false;
        struct FakeNetGuard {
            bool prev;
            ~FakeNetGuard() { fIsFakeNet = prev; }
        } guard{prevFakeNet};

        CBlock block;
        block.vtx.push_back(makeCoinbase(1, 50 * COIN));
        block.hashMerkleRoot = BlockMerkleRoot(block);
        CValidationState state;
        CheckContextState ctx;
        BOOST_CHECK(!CheckBlock(block, state, consensus, ctx, /*fCheckPOS=*/true, 1, /*fCheckMerkleRoot=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "high-hash");
    }
}

BOOST_AUTO_TEST_CASE(apply_and_reverse_general_coinbase_tx)
{
    auto& consensus = const_cast<Consensus::Params&>(Params().GetConsensus());
    const Consensus::Params origConsensus = consensus;
    struct ConsensusGuard {
        Consensus::Params& ref;
        Consensus::Params saved;
        ~ConsensusGuard() { ref = saved; }
    } guard{consensus, origConsensus};

    consensus.DF1AMKHeight = 10;
    consensus.DF8EunosHeight = 20;
    consensus.DF11FortCanningHeight = 30;
    consensus.DF20GrandCentralHeight = 40;
    consensus.foundationShareScript = CScript() << OP_1 << OP_CHECKSIG;
    consensus.foundationShareDFIP1 = 199 * COIN / 1000;
    consensus.blockTokenRewardsLegacy.clear();
    consensus.blockTokenRewardsLegacy.emplace(CommunityAccountType::IncentiveFunding, 10 * COIN / 50);
    consensus.blockTokenRewardsLegacy.emplace(CommunityAccountType::AnchorReward, COIN / 10 / 50);
    consensus.blockTokenRewards.clear();
    consensus.blockTokenRewards.emplace(CommunityAccountType::IncentiveFunding, 2545);
    consensus.blockTokenRewards.emplace(CommunityAccountType::AnchorReward, 2);
    consensus.blockTokenRewards.emplace(CommunityAccountType::Loan, 2468);
    consensus.blockTokenRewards.emplace(CommunityAccountType::Options, 988);
    consensus.blockTokenRewards.emplace(CommunityAccountType::CommunityDevFunds, 491);
    consensus.dist.community = 491;

    const CScript minerScript = CScript() << OP_2 << OP_CHECKSIG;

    auto makeCb = [&](const std::vector<CTxOut>& outs) {
        CMutableTransaction mtx;
        mtx.vin.resize(1);
        mtx.vin[0].prevout.SetNull();
        mtx.vin[0].scriptSig = CScript() << 1 << OP_0;
        mtx.vout = outs;
        return CTransaction(mtx);
    };

    // 1. Wrong token ID in coinbase -> bad-cb-wrong-tokens
    {
        CCustomCSView view(*pcustomcsview);
        CTxOut badTokenOut(50 * COIN, minerScript, DCT_ID{1});
        auto res = ApplyGeneralCoinbaseTx(view, makeCb({badTokenOut}), 5, 0, consensus);
        BOOST_CHECK(!res);
        BOOST_CHECK_EQUAL(res.code, 0u);
    }

    // 2. Pre-AMK: valid coinbase passes; over-subsidy fails
    {
        CCustomCSView view(*pcustomcsview);
        const CAmount subsidy = GetBlockSubsidy(5, consensus);
        const CAmount fees = 1000;
        BOOST_CHECK(ApplyGeneralCoinbaseTx(view, makeCb({CTxOut(subsidy + fees, minerScript)}), 5, fees, consensus));
        BOOST_CHECK(!ApplyGeneralCoinbaseTx(view, makeCb({CTxOut(subsidy + fees + 1, minerScript)}), 5, fees, consensus));
    }

    // 3. AMK height: missing foundation share fails, underpaid foundation share fails, valid passes and reverses
    {
        CCustomCSView view(*pcustomcsview);
        const int h = 15;
        const CAmount subsidy = GetBlockSubsidy(h, consensus);
        const CAmount foundReward = subsidy * consensus.foundationShareDFIP1 / COIN;

        // Missing foundation output
        BOOST_CHECK(!ApplyGeneralCoinbaseTx(view, makeCb({CTxOut(subsidy, minerScript)}), h, 0, consensus));
        // Underpaid foundation output
        BOOST_CHECK(!ApplyGeneralCoinbaseTx(
            view,
            makeCb({CTxOut(foundReward - 1, consensus.foundationShareScript), CTxOut(1000, minerScript)}),
            h,
            0,
            consensus));

        // Valid AMK coinbase (only foundation + miner up to remaining after legacy non-UTXO community rewards)
        CAmount nonUtxo = 0;
        for (const auto& kv : consensus.blockTokenRewardsLegacy) {
            nonUtxo += subsidy * kv.second / COIN;
        }
        const CAmount minerReward = subsidy - nonUtxo - foundReward;
        const CAmount prevInc = view.GetCommunityBalance(CommunityAccountType::IncentiveFunding);
        const CAmount prevAnc = view.GetCommunityBalance(CommunityAccountType::AnchorReward);

        BOOST_CHECK(ApplyGeneralCoinbaseTx(
            view,
            makeCb({CTxOut(foundReward, consensus.foundationShareScript), CTxOut(minerReward, minerScript)}),
            h,
            0,
            consensus));
        BOOST_CHECK(view.GetCommunityBalance(CommunityAccountType::IncentiveFunding) > prevInc);
        BOOST_CHECK(view.GetCommunityBalance(CommunityAccountType::AnchorReward) > prevAnc);

        ReverseGeneralCoinbaseTx(view, h, consensus);
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::IncentiveFunding), prevInc);
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::AnchorReward), prevAnc);
    }

    // 4. Eunos height (below FortCanning): Loan & Options route to Unallocated, and reverse cleanly
    {
        CCustomCSView view(*pcustomcsview);
        const int h = 25;
        const CAmount subsidy = GetBlockSubsidy(h, consensus);
        const CAmount foundReward = CalculateCoinbaseReward(subsidy, consensus.dist.community);
        const CAmount prevUnalloc = view.GetCommunityBalance(CommunityAccountType::Unallocated);
        const CAmount prevLoan = view.GetCommunityBalance(CommunityAccountType::Loan);

        BOOST_CHECK(ApplyGeneralCoinbaseTx(
            view,
            makeCb({CTxOut(foundReward, consensus.foundationShareScript), CTxOut(1000, minerScript)}),
            h,
            0,
            consensus));
        const CAmount expectedUnallocDelta =
            CalculateCoinbaseReward(subsidy, 2468) + CalculateCoinbaseReward(subsidy, 988);
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::Unallocated), prevUnalloc + expectedUnallocDelta);
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::Loan), prevLoan);

        ReverseGeneralCoinbaseTx(view, h, consensus);
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::Unallocated), prevUnalloc);
    }

    // 5. FortCanning height (below GrandCentral): Loan routes to Loan, Options routes to Unallocated
    {
        CCustomCSView view(*pcustomcsview);
        const int h = 35;
        const CAmount subsidy = GetBlockSubsidy(h, consensus);
        const CAmount foundReward = CalculateCoinbaseReward(subsidy, consensus.dist.community);
        const CAmount prevLoan = view.GetCommunityBalance(CommunityAccountType::Loan);
        const CAmount prevUnalloc = view.GetCommunityBalance(CommunityAccountType::Unallocated);

        BOOST_CHECK(ApplyGeneralCoinbaseTx(
            view,
            makeCb({CTxOut(foundReward, consensus.foundationShareScript), CTxOut(1000, minerScript)}),
            h,
            0,
            consensus));
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::Loan),
                          prevLoan + CalculateCoinbaseReward(subsidy, 2468));
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::Unallocated),
                          prevUnalloc + CalculateCoinbaseReward(subsidy, 988));

        ReverseGeneralCoinbaseTx(view, h, consensus);
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::Loan), prevLoan);
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::Unallocated), prevUnalloc);
    }

    // 6. GrandCentral height: GovernanceEnabled=false -> CommunityDevFunds to foundationShareScript balance;
    //    GovernanceEnabled=true -> CommunityDevFunds community balance; both reverse cleanly.
    {
        CCustomCSView view(*pcustomcsview);
        const int h = 45;
        const CAmount subsidy = GetBlockSubsidy(h, consensus);
        const CAmount devFunds = CalculateCoinbaseReward(subsidy, 491);
        const CAmount prevFoundBal = view.GetBalance(consensus.foundationShareScript, DCT_ID{0}).nValue;

        BOOST_CHECK(ApplyGeneralCoinbaseTx(view, makeCb({CTxOut(1000, minerScript)}), h, 0, consensus));
        BOOST_CHECK_EQUAL(view.GetBalance(consensus.foundationShareScript, DCT_ID{0}).nValue, prevFoundBal + devFunds);
        ReverseGeneralCoinbaseTx(view, h, consensus);
        BOOST_CHECK_EQUAL(view.GetBalance(consensus.foundationShareScript, DCT_ID{0}).nValue, prevFoundBal);

        // Enable governance attribute
        auto attrs = view.GetAttributes();
        CDataStructureV0 govKey{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovernanceEnabled};
        attrs->SetValue(govKey, true);
        BOOST_CHECK(view.SetVariable(*attrs));

        const CAmount prevDevBal = view.GetCommunityBalance(CommunityAccountType::CommunityDevFunds);
        BOOST_CHECK(ApplyGeneralCoinbaseTx(view, makeCb({CTxOut(1000, minerScript)}), h, 0, consensus));
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::CommunityDevFunds), prevDevBal + devFunds);
        ReverseGeneralCoinbaseTx(view, h, consensus);
        BOOST_CHECK_EQUAL(view.GetCommunityBalance(CommunityAccountType::CommunityDevFunds), prevDevBal);
    }
}

BOOST_AUTO_TEST_CASE(header_tip_and_prune_helpers)
{
    // ParseHeaderTipMode
    HeaderTipMode mode = HeaderTipMode::ANCHORED;
    BOOST_CHECK(ParseHeaderTipMode("chainwork", mode));
    BOOST_CHECK(mode == HeaderTipMode::CHAINWORK);
    BOOST_CHECK(ParseHeaderTipMode("anchored", mode));
    BOOST_CHECK(mode == HeaderTipMode::ANCHORED);
    BOOST_CHECK(!ParseHeaderTipMode("invalid-mode", mode));

    // GetUnanchoredHeaderAllowance
    BOOST_CHECK_EQUAL(GetUnanchoredHeaderAllowance(0, 0, 100, 50, 200), 50);
    BOOST_CHECK_EQUAL(GetUnanchoredHeaderAllowance(40, 0, 100, 50, 200), 10);
    BOOST_CHECK_EQUAL(GetUnanchoredHeaderAllowance(0, 190, 100, 50, 200), 10);
    BOOST_CHECK_EQUAL(GetUnanchoredHeaderAllowance(50, 0, 100, 50, 200), 0);
    BOOST_CHECK_EQUAL(GetUnanchoredHeaderAllowance(0, 0, 100, -1, -1), 100);
    BOOST_CHECK_EQUAL(GetUnanchoredHeaderAllowance(0, 0, 0, 50, 200), 0);

    // GetLastPrunableHeight
    std::unordered_map<std::string, PruneLockInfo> locks;
    std::string limiting;
    BOOST_CHECK_EQUAL(GetLastPrunableHeight(locks, 500, &limiting), 500);
    BOOST_CHECK(limiting.empty());
    locks["txindex"] = PruneLockInfo{300};
    locks["blockfilter"] = PruneLockInfo{200};
    // GetLastPrunableHeight applies a safety buffer below the minimum prune lock height
    BOOST_CHECK_EQUAL(GetLastPrunableHeight(locks, 500, &limiting), 189);
    BOOST_CHECK_EQUAL(limiting, "blockfilter");
    locks["zero"] = PruneLockInfo{0};
    BOOST_CHECK_EQUAL(GetLastPrunableHeight(locks, 500, &limiting), 1);

    // GetAnchoredHeight & IsBetterHeaderTip
    uint256 h0 = uint256S("01");
    uint256 h1 = uint256S("02");
    uint256 h2 = uint256S("03");
    uint256 hFork = uint256S("04");
    CBlockIndex b0, b1, b2, bFork;
    b0.phashBlock = &h0; b0.nHeight = 0; b0.nChainWork = 10; b0.nStatus = BLOCK_VALID_SCRIPTS;
    b1.phashBlock = &h1; b1.pprev = &b0; b1.nHeight = 1; b1.nChainWork = 20; b1.nStatus = BLOCK_VALID_SCRIPTS;
    b2.phashBlock = &h2; b2.pprev = &b1; b2.nHeight = 2; b2.nChainWork = 30; b2.nStatus = BLOCK_VALID_TREE;
    bFork.phashBlock = &hFork; bFork.pprev = &b0; bFork.nHeight = 1; bFork.nChainWork = 50; bFork.nStatus = BLOCK_VALID_TREE;

    BOOST_CHECK_EQUAL(GetAnchoredHeight(nullptr, &b1), 0);
    BOOST_CHECK_EQUAL(GetAnchoredHeight(&b2, &b1), 1);
    BOOST_CHECK_EQUAL(GetAnchoredHeight(&bFork, &b1), 0);

    // In ANCHORED mode, b2 (anchored at 1) beats bFork (anchored at 0) despite lower chainwork
    BOOST_CHECK(IsBetterHeaderTip(&b2, &bFork, &b1, HeaderTipMode::ANCHORED));
    BOOST_CHECK(!IsBetterHeaderTip(&bFork, &b2, &b1, HeaderTipMode::ANCHORED));

    // In CHAINWORK mode, bFork (work=50) beats b2 (work=30)
    BOOST_CHECK(IsBetterHeaderTip(&bFork, &b2, &b1, HeaderTipMode::CHAINWORK));
    BOOST_CHECK(!IsBetterHeaderTip(&b2, &bFork, &b1, HeaderTipMode::CHAINWORK));
    BOOST_CHECK(IsBetterHeaderTip(&b1, nullptr, &b1, HeaderTipMode::ANCHORED));
    BOOST_CHECK(!IsBetterHeaderTip(nullptr, &b1, &b1, HeaderTipMode::ANCHORED));
}

BOOST_AUTO_TEST_CASE(check_burn_spend_paths)
{
    CCoinsView dummyView;
    CCoinsViewCache coins(&dummyView);

    const uint256 normalTxid = uint256S("1111");
    const uint256 burnTxid = uint256S("2222");

    coins.AddCoin(COutPoint(normalTxid, 0), Coin(CTxOut(10 * COIN, CScript() << OP_TRUE), 1, false), false);
    coins.AddCoin(COutPoint(burnTxid, 0), Coin(CTxOut(10 * COIN, Params().GetConsensus().burnAddress), 1, false), false);

    // Spending a normal output is allowed
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(COutPoint(normalTxid, 0));
        mtx.vout.emplace_back(9 * COIN, CScript() << OP_TRUE);
        BOOST_CHECK(CheckBurnSpend(CTransaction(mtx), coins));
    }

    // Spending from the burn address is forbidden
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(COutPoint(burnTxid, 0));
        mtx.vout.emplace_back(9 * COIN, CScript() << OP_TRUE);
        BOOST_CHECK(!CheckBurnSpend(CTransaction(mtx), coins));
    }
}

BOOST_AUTO_TEST_CASE(prune_checkpoint_erases_only_below_height)
{
    CCustomCSView view(*pcustomcsview);

    const UndoKey k5{5, uint256S("05")};
    const UndoKey k9{9, uint256S("09")};
    const UndoKey k10{10, uint256S("10")};
    const UndoKey k15{15, uint256S("15")};

    CUndo dummyUndo;
    BOOST_REQUIRE(view.SetUndo(k5, dummyUndo).ok);
    BOOST_REQUIRE(view.SetUndo(k9, dummyUndo).ok);
    BOOST_REQUIRE(view.SetUndo(k10, dummyUndo).ok);
    BOOST_REQUIRE(view.SetUndo(k15, dummyUndo).ok);

    // Pruning below height 10 removes k5 and k9 while keeping k10 and k15.
    std::vector<unsigned char> beginKey;
    std::vector<unsigned char> endKey;
    PruneCheckpoint(view, 10, beginKey, endKey);

    BOOST_CHECK(!beginKey.empty());
    BOOST_CHECK(!endKey.empty());
    BOOST_CHECK(!view.GetUndo(k5).has_value());
    BOOST_CHECK(!view.GetUndo(k9).has_value());
    BOOST_CHECK(view.GetUndo(k10).has_value());
    BOOST_CHECK(view.GetUndo(k15).has_value());

    // Calling PruneCheckpoint when no live undo entries exist below the cutoff
    // still emits the full undo prefix range [u_0, u_height) so previously
    // tombstoned undo SSTables are reclaimed on checkpoint crossings and restarts.
    const auto expectedBegin = DbTypeToBytes(std::make_pair(CUndosView::ByUndoKey::prefix(), UndoKey{0, uint256{}}));
    const auto expectedEnd = DbTypeToBytes(std::make_pair(CUndosView::ByUndoKey::prefix(), UndoKey{10, uint256{}}));
    BOOST_CHECK(beginKey == expectedBegin);
    BOOST_CHECK(endKey == expectedEnd);

    std::vector<unsigned char> emptyBegin;
    std::vector<unsigned char> emptyEnd;
    PruneCheckpoint(view, 10, emptyBegin, emptyEnd);
    BOOST_CHECK(emptyBegin == expectedBegin);
    BOOST_CHECK(emptyEnd == expectedEnd);
    BOOST_CHECK(view.GetUndo(k10).has_value());
    BOOST_CHECK(view.GetUndo(k15).has_value());

    // height <= 0 leaves compaction bounds untouched.
    std::vector<unsigned char> zeroBegin;
    std::vector<unsigned char> zeroEnd;
    PruneCheckpoint(view, 0, zeroBegin, zeroEnd);
    BOOST_CHECK(zeroBegin.empty());
    BOOST_CHECK(zeroEnd.empty());
}

BOOST_AUTO_TEST_CASE(should_prune_pre_checkpoint_undo)
{
    // Empty checkpoints (-checkpoints=0): never prune periodically.
    CCheckpointData empty;
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(0, empty));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL, empty));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(50000, empty));

    // Genesis-only checkpoints (regtest): never prune periodically.
    CCheckpointData genesisOnly;
    genesisOnly.mapCheckpoints[0] = uint256();
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(0, genesisOnly));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL, genesisOnly));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL * 2, genesisOnly));

    // Mainnet-style checkpoints up to 50000: prune strictly below max at interval multiples.
    CCheckpointData checkpoints;
    checkpoints.mapCheckpoints[0] = uint256();
    checkpoints.mapCheckpoints[50000] = uint256();

    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(-PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL, checkpoints));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(0, checkpoints));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(1, checkpoints));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL - 1, checkpoints));
    BOOST_CHECK(ShouldPrunePreCheckpointUndo(PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL, checkpoints));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL + 1, checkpoints));
    BOOST_CHECK(ShouldPrunePreCheckpointUndo(PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL * 2, checkpoints));
    BOOST_CHECK(ShouldPrunePreCheckpointUndo(50000 - PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL, checkpoints));
    // Exact max checkpoint and above are excluded.
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(50000, checkpoints));
    BOOST_CHECK(!ShouldPrunePreCheckpointUndo(50000 + PRE_CHECKPOINT_UNDO_PRUNE_INTERVAL, checkpoints));
}

BOOST_AUTO_TEST_CASE(snapshot_manager_no_leak_and_full_prefix_undo_compaction)
{
    auto &db = pcustomcsview->GetStorage().GetStorageLevelDB()->GetDB();
    const auto undoBegin = DbTypeToBytes(std::make_pair(CUndosView::ByUndoKey::prefix(), UndoKey{0, uint256{}}));
    const auto undoEnd = DbTypeToBytes(std::make_pair(CUndosView::ByUndoKey::prefix(), UndoKey{50, uint256{}}));

    // Populate substantial incompressible undo data below height 50 so LevelDB persists SSTables.
    {
        FastRandomContext rng(/*fDeterministic=*/true);
        CCustomCSView view(*pcustomcsview);
        for (uint32_t i = 1; i <= 200; ++i) {
            auto payload = rng.randbytes(8192);
            CUndo undo;
            undo.before[TBytes{'p', static_cast<unsigned char>(i)}] = std::move(payload);
            BOOST_REQUIRE(view.SetUndo(UndoKey{i % 40 + 1, GetRandHash()}, undo).ok);
        }
        view.Flush();
        pcustomcsview->Flush();
        BOOST_REQUIRE(pcustomcsDB->Flush());
        pcustomcsDB->Compact(undoBegin, undoEnd);
    }

    const size_t sizeBefore = db->EstimateSize(refTBytes(const_cast<TBytes &>(undoBegin)),
                                               refTBytes(const_cast<TBytes &>(undoEnd)));
    BOOST_REQUIRE_GT(sizeBefore, 100000U);

    // Trigger repeated same-key GetSnapshots() calls (no near-tip cached snapshot)
    // and keep handles across current*Snapshot replacement to verify zero leaks
    // and safe lifetime after overwrite.
    std::vector<SnapshotCollection> heldSnapshots;
    psnapshotManager->SetBlockSnapshots(pcustomcsview->GetStorage(),
                                        paccountHistoryDB.get(),
                                        pvaultHistoryDB.get(),
                                        ::ChainActive().Tip(),
                                        false);
    for (int i = 0; i < 4; ++i) {
        heldSnapshots.push_back(GetSnapshots());
    }

    // Concurrent calls at the same block height must not leak or corrupt snapshots.
    {
        std::vector<std::future<SnapshotCollection>> futures;
        for (int i = 0; i < 4; ++i) {
            futures.push_back(std::async(std::launch::async, [] { return GetSnapshots(); }));
        }
        for (auto &f : futures) {
            heldSnapshots.push_back(f.get());
        }
    }

    // Prune and compact while snapshots are still pinned (tombstones stay behind snapshot).
    {
        std::vector<unsigned char> begin;
        std::vector<unsigned char> end;
        PruneCheckpoint(*pcustomcsview, 50, begin, end);
        pcustomcsview->Flush();
        BOOST_REQUIRE(pcustomcsDB->Flush());
        pcustomcsDB->Compact(begin, end);
    }

    // While snapshots are pinned, tombstoned undo data cannot be reclaimed by compaction.
    const size_t sizeWhilePinned = db->EstimateSize(refTBytes(const_cast<TBytes &>(undoBegin)),
                                                    refTBytes(const_cast<TBytes &>(undoEnd)));
    BOOST_CHECK_GT(sizeWhilePinned, sizeBefore / 2);

    // Replacing current snapshots with nearTip=false while callers still hold earlier
    // handles must keep those handles valid until destroyed.
    psnapshotManager->SetBlockSnapshots(pcustomcsview->GetStorage(),
                                        paccountHistoryDB.get(),
                                        pvaultHistoryDB.get(),
                                        ::ChainActive().Tip(),
                                        false);
    for (const auto &snap : heldSnapshots) {
        BOOST_CHECK(std::get<0>(snap) != nullptr);
    }

    // Release all checked-out handles and clear current snapshots.
    heldSnapshots.clear();
    psnapshotManager->SetBlockSnapshots(pcustomcsview->GetStorage(),
                                        paccountHistoryDB.get(),
                                        pvaultHistoryDB.get(),
                                        ::ChainActive().Tip(),
                                        false);

    // Second PruneCheckpoint with zero live undo keys below height 50 must still
    // emit the full undo prefix range so compaction reclaims tombstoned SSTables.
    std::vector<unsigned char> begin2;
    std::vector<unsigned char> end2;
    PruneCheckpoint(*pcustomcsview, 50, begin2, end2);
    BOOST_CHECK(begin2 == undoBegin);
    BOOST_CHECK(end2 == undoEnd);

    pcustomcsDB->Compact(begin2, end2);

    const size_t sizeAfter = db->EstimateSize(refTBytes(const_cast<TBytes &>(undoBegin)),
                                              refTBytes(const_cast<TBytes &>(undoEnd)));
    BOOST_CHECK_LT(sizeAfter, sizeBefore / 10);
}

BOOST_AUTO_TEST_CASE(storage_leveldb_flush_skips_empty_batch)
{
    CStorageLevelDB storage(GetDataDir() / "test_empty_flush_db", 1 << 20, true, true);

    // Flushing an empty batch short-circuits cleanly.
    BOOST_CHECK_EQUAL(storage.SizeEstimate(), 0U);
    BOOST_CHECK(storage.Flush());
    BOOST_CHECK_EQUAL(storage.SizeEstimate(), 0U);

    const TBytes key{'k', '1'};
    const TBytes val{'v', '1'};
    TBytes out;

    // Write buffers into CDBBatch; not visible in LevelDB until Flush().
    BOOST_REQUIRE(storage.Write(key, val));
    BOOST_CHECK_GT(storage.SizeEstimate(), 0U);
    BOOST_CHECK(!storage.Read(key, out));

    // Flush commits and resets SizeEstimate() to 0.
    BOOST_REQUIRE(storage.Flush());
    BOOST_CHECK_EQUAL(storage.SizeEstimate(), 0U);
    BOOST_REQUIRE(storage.Read(key, out));
    BOOST_CHECK(out == val);

    // Repeated empty flush remains a safe no-op.
    BOOST_CHECK(storage.Flush());
    BOOST_CHECK_EQUAL(storage.SizeEstimate(), 0U);

    // Erase buffers into CDBBatch and commits on Flush().
    BOOST_REQUIRE(storage.Erase(key));
    BOOST_CHECK_GT(storage.SizeEstimate(), 0U);
    BOOST_REQUIRE(storage.Flush());
    BOOST_CHECK_EQUAL(storage.SizeEstimate(), 0U);
    BOOST_CHECK(!storage.Exists(key));
}

BOOST_AUTO_TEST_CASE(history_writers_batched_flush_and_erase_before_flush)
{
    CAccountHistoryStorage historyDB(GetDataDir() / "test_hist_ibd", 1 << 20, true, true);
    CBurnHistoryStorage burnDB(GetDataDir() / "test_burn_ibd", 1 << 20, true, true);
    CVaultHistoryStorage vaultDB(GetDataDir() / "test_vault_ibd", 1 << 20, true, true);

    CHistoryWriters writers(&historyDB, &burnDB, &vaultDB);

    // Empty FlushDB() succeeds without writing.
    BOOST_CHECK(writers.FlushDB());
    BOOST_CHECK_EQUAL(historyDB.SizeEstimate(), 0U);
    BOOST_CHECK_EQUAL(burnDB.SizeEstimate(), 0U);
    BOOST_CHECK_EQUAL(vaultDB.SizeEstimate(), 0U);

    const CScript owner = CScript() << OP_1;
    const CScript burnAddr = Params().GetConsensus().burnAddress;
    const uint256 vaultId = uint256S("00000000000000000000000000000000000000000000000000000000000000aa");
    const uint256 txid10 = uint256S("0000000000000000000000000000000000000000000000000000000000000010");
    const uint256 txid11 = uint256S("0000000000000000000000000000000000000000000000000000000000000011");

    // Buffer writes for two heights without calling FlushDB() (simulating IBD deferral).
    const uint32_t h10 = static_cast<uint32_t>(Params().GetConsensus().DF11FortCanningHeight) + 10;
    const uint32_t h11 = h10 + 1;

    historyDB.WriteAccountHistory({owner, h10, 1}, {txid10, 1, {{DCT_ID{0}, 100}}});
    historyDB.WriteAccountHistory({owner, h11, 1}, {txid11, 1, {{DCT_ID{0}, 200}}});

    burnDB.WriteAccountHistory({burnAddr, h10, 1}, {txid10, 1, {{DCT_ID{0}, 10}}});
    burnDB.WriteAccountHistory({burnAddr, h11, 1}, {txid11, 1, {{DCT_ID{0}, 20}}});

    vaultDB.WriteVaultHistory({h10, vaultId, 1, owner}, {txid10, 1, {{DCT_ID{0}, 50}}});
    vaultDB.WriteVaultHistory({h11, vaultId, 1, owner}, {txid11, 1, {{DCT_ID{0}, 75}}});

    BOOST_CHECK_GT(historyDB.SizeEstimate(), 0U);
    BOOST_CHECK_GT(burnDB.SizeEstimate(), 0U);
    BOOST_CHECK_GT(vaultDB.SizeEstimate(), 0U);

    // EraseHistory(h11) must flush uncommitted writes before scanning LevelDB, so h11 is erased
    // while h10 remains intact once FlushDB() commits the erasures.
    std::vector<AccountHistoryKey> eraseBurnEntries;
    writers.EraseHistory(h11, eraseBurnEntries);
    BOOST_REQUIRE(writers.FlushDB());

    BOOST_CHECK_EQUAL(historyDB.SizeEstimate(), 0U);
    BOOST_CHECK_EQUAL(burnDB.SizeEstimate(), 0U);
    BOOST_CHECK_EQUAL(vaultDB.SizeEstimate(), 0U);

    BOOST_CHECK(historyDB.ReadAccountHistory({owner, h10, 1}).has_value());
    BOOST_CHECK(!historyDB.ReadAccountHistory({owner, h11, 1}).has_value());

    BOOST_CHECK(burnDB.ReadAccountHistory({burnAddr, h10, 1}).has_value());
    BOOST_CHECK(!burnDB.ReadAccountHistory({burnAddr, h11, 1}).has_value());

    int vaultCount10 = 0;
    int vaultCount11 = 0;
    vaultDB.ForEachVaultHistory([&](const VaultHistoryKey &k, CLazySerialize<VaultHistoryValue>) {
        if (k.blockHeight == h10) {
            ++vaultCount10;
        } else if (k.blockHeight == h11) {
            ++vaultCount11;
        }
        return true;
    });
    BOOST_CHECK_EQUAL(vaultCount10, 1);
    BOOST_CHECK_EQUAL(vaultCount11, 0);
}

BOOST_AUTO_TEST_SUITE_END()
