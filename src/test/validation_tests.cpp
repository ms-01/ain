// Copyright (c) 2014-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <consensus/merkle.h>
#include <consensus/params.h>
#include <consensus/validation.h>
#include <init.h>
#include <key.h>
#include <net.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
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

BOOST_AUTO_TEST_SUITE_END()
