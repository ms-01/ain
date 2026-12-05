// Copyright (c) 2014-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chain.h>
#include <versionbits.h>
#include <test/setup_common.h>
#include <chainparams.h>
#include <validation.h>
#include <consensus/params.h>

#include <boost/test/unit_test.hpp>

/* Define a virtual block time, one block per 10 minutes after Nov 14 2014, 0:55:36am */
static int32_t TestTime(int nHeight) { return 1415926536 + 600 * nHeight; }

static const Consensus::Params paramsDummy = Consensus::Params();

class TestConditionChecker : public AbstractThresholdConditionChecker
{
private:
    mutable ThresholdConditionCache cache;

public:
    int64_t BeginTime(const Consensus::Params& params) const override { return TestTime(10000); }
    int64_t EndTime(const Consensus::Params& params) const override { return TestTime(20000); }
    int Period(const Consensus::Params& params) const override { return 1000; }
    int Threshold(const Consensus::Params& params) const override { return 900; }
    bool Condition(const CBlockIndex* pindex, const Consensus::Params& params) const override { return (pindex->nVersion & 0x100); }

    ThresholdState GetStateFor(const CBlockIndex* pindexPrev) const { return AbstractThresholdConditionChecker::GetStateFor(pindexPrev, paramsDummy, cache); }
    int GetStateSinceHeightFor(const CBlockIndex* pindexPrev) const { return AbstractThresholdConditionChecker::GetStateSinceHeightFor(pindexPrev, paramsDummy, cache); }
};

class TestAlwaysActiveConditionChecker : public TestConditionChecker
{
public:
    int64_t BeginTime(const Consensus::Params& params) const override { return Consensus::BIP9Deployment::ALWAYS_ACTIVE; }
};

#define CHECKERS 6

class VersionBitsTester
{
    // A fake blockchain
    std::vector<CBlockIndex*> vpblock;

    // 6 independent checkers for the same bit.
    // The first one performs all checks, the second only 50%, the third only 25%, etc...
    // This is to test whether lack of cached information leads to the same results.
    TestConditionChecker checker[CHECKERS];
    // Another 6 that assume always active activation
    TestAlwaysActiveConditionChecker checker_always[CHECKERS];

    // Test counter (to identify failures)
    int num;

public:
    VersionBitsTester() : num(0) {}

    VersionBitsTester& Reset() {
        for (unsigned int i = 0; i < vpblock.size(); i++) {
            delete vpblock[i];
        }
        for (unsigned int  i = 0; i < CHECKERS; i++) {
            checker[i] = TestConditionChecker();
            checker_always[i] = TestAlwaysActiveConditionChecker();
        }
        vpblock.clear();
        return *this;
    }

    ~VersionBitsTester() {
         Reset();
    }

    VersionBitsTester& Mine(unsigned int height, int32_t nTime, int32_t nVersion) {
        while (vpblock.size() < height) {
            CBlockIndex* pindex = new CBlockIndex();
            pindex->nHeight = vpblock.size();
            pindex->pprev = vpblock.size() > 0 ? vpblock.back() : nullptr;
            pindex->nTime = nTime;
            pindex->nVersion = nVersion;
            pindex->BuildSkip();
            vpblock.push_back(pindex);
        }
        return *this;
    }

    VersionBitsTester& TestStateSinceHeight(int height) {
        for (int i = 0; i < CHECKERS; i++) {
            if (InsecureRandBits(i) == 0) {
                BOOST_CHECK_MESSAGE(checker[i].GetStateSinceHeightFor(vpblock.empty() ? nullptr : vpblock.back()) == height, strprintf("Test %i for StateSinceHeight", num));
                BOOST_CHECK_MESSAGE(checker_always[i].GetStateSinceHeightFor(vpblock.empty() ? nullptr : vpblock.back()) == 0, strprintf("Test %i for StateSinceHeight (always active)", num));
            }
        }
        num++;
        return *this;
    }

    VersionBitsTester& TestDefined() {
        for (int i = 0; i < CHECKERS; i++) {
            if (InsecureRandBits(i) == 0) {
                BOOST_CHECK_MESSAGE(checker[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::DEFINED, strprintf("Test %i for DEFINED", num));
                BOOST_CHECK_MESSAGE(checker_always[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::ACTIVE, strprintf("Test %i for ACTIVE (always active)", num));
            }
        }
        num++;
        return *this;
    }

    VersionBitsTester& TestStarted() {
        for (int i = 0; i < CHECKERS; i++) {
            if (InsecureRandBits(i) == 0) {
                BOOST_CHECK_MESSAGE(checker[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::STARTED, strprintf("Test %i for STARTED", num));
                BOOST_CHECK_MESSAGE(checker_always[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::ACTIVE, strprintf("Test %i for ACTIVE (always active)", num));
            }
        }
        num++;
        return *this;
    }

    VersionBitsTester& TestLockedIn() {
        for (int i = 0; i < CHECKERS; i++) {
            if (InsecureRandBits(i) == 0) {
                BOOST_CHECK_MESSAGE(checker[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::LOCKED_IN, strprintf("Test %i for LOCKED_IN", num));
                BOOST_CHECK_MESSAGE(checker_always[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::ACTIVE, strprintf("Test %i for ACTIVE (always active)", num));
            }
        }
        num++;
        return *this;
    }

    VersionBitsTester& TestActive() {
        for (int i = 0; i < CHECKERS; i++) {
            if (InsecureRandBits(i) == 0) {
                BOOST_CHECK_MESSAGE(checker[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::ACTIVE, strprintf("Test %i for ACTIVE", num));
                BOOST_CHECK_MESSAGE(checker_always[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::ACTIVE, strprintf("Test %i for ACTIVE (always active)", num));
            }
        }
        num++;
        return *this;
    }

    VersionBitsTester& TestFailed() {
        for (int i = 0; i < CHECKERS; i++) {
            if (InsecureRandBits(i) == 0) {
                BOOST_CHECK_MESSAGE(checker[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::FAILED, strprintf("Test %i for FAILED", num));
                BOOST_CHECK_MESSAGE(checker_always[i].GetStateFor(vpblock.empty() ? nullptr : vpblock.back()) == ThresholdState::ACTIVE, strprintf("Test %i for ACTIVE (always active)", num));
            }
        }
        num++;
        return *this;
    }

    CBlockIndex * Tip() { return vpblock.size() ? vpblock.back() : nullptr; }
};

BOOST_FIXTURE_TEST_SUITE(versionbits_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(versionbits_test)
{
    for (int i = 0; i < 64; i++) {
        // DEFINED -> FAILED
        VersionBitsTester().TestDefined().TestStateSinceHeight(0)
                           .Mine(1, TestTime(1), 0x100).TestDefined().TestStateSinceHeight(0)
                           .Mine(11, TestTime(11), 0x100).TestDefined().TestStateSinceHeight(0)
                           .Mine(989, TestTime(989), 0x100).TestDefined().TestStateSinceHeight(0)
                           .Mine(999, TestTime(20000), 0x100).TestDefined().TestStateSinceHeight(0)
                           .Mine(1000, TestTime(20000), 0x100).TestFailed().TestStateSinceHeight(1000)
                           .Mine(1999, TestTime(30001), 0x100).TestFailed().TestStateSinceHeight(1000)
                           .Mine(2000, TestTime(30002), 0x100).TestFailed().TestStateSinceHeight(1000)
                           .Mine(2001, TestTime(30003), 0x100).TestFailed().TestStateSinceHeight(1000)
                           .Mine(2999, TestTime(30004), 0x100).TestFailed().TestStateSinceHeight(1000)
                           .Mine(3000, TestTime(30005), 0x100).TestFailed().TestStateSinceHeight(1000)

        // DEFINED -> STARTED -> FAILED
                           .Reset().TestDefined().TestStateSinceHeight(0)
                           .Mine(1, TestTime(1), 0).TestDefined().TestStateSinceHeight(0)
                           .Mine(1000, TestTime(10000) - 1, 0x100).TestDefined().TestStateSinceHeight(0) // One second more and it would be defined
                           .Mine(2000, TestTime(10000), 0x100).TestStarted().TestStateSinceHeight(2000) // So that's what happens the next period
                           .Mine(2051, TestTime(10010), 0).TestStarted().TestStateSinceHeight(2000) // 51 old blocks
                           .Mine(2950, TestTime(10020), 0x100).TestStarted().TestStateSinceHeight(2000) // 899 new blocks
                           .Mine(3000, TestTime(20000), 0).TestFailed().TestStateSinceHeight(3000) // 50 old blocks (so 899 out of the past 1000)
                           .Mine(4000, TestTime(20010), 0x100).TestFailed().TestStateSinceHeight(3000)

        // DEFINED -> STARTED -> FAILED while threshold reached
                           .Reset().TestDefined().TestStateSinceHeight(0)
                           .Mine(1, TestTime(1), 0).TestDefined().TestStateSinceHeight(0)
                           .Mine(1000, TestTime(10000) - 1, 0x101).TestDefined().TestStateSinceHeight(0) // One second more and it would be defined
                           .Mine(2000, TestTime(10000), 0x101).TestStarted().TestStateSinceHeight(2000) // So that's what happens the next period
                           .Mine(2999, TestTime(30000), 0x100).TestStarted().TestStateSinceHeight(2000) // 999 new blocks
                           .Mine(3000, TestTime(30000), 0x100).TestFailed().TestStateSinceHeight(3000) // 1 new block (so 1000 out of the past 1000 are new)
                           .Mine(3999, TestTime(30001), 0).TestFailed().TestStateSinceHeight(3000)
                           .Mine(4000, TestTime(30002), 0).TestFailed().TestStateSinceHeight(3000)
                           .Mine(14333, TestTime(30003), 0).TestFailed().TestStateSinceHeight(3000)
                           .Mine(24000, TestTime(40000), 0).TestFailed().TestStateSinceHeight(3000)

        // DEFINED -> STARTED -> LOCKEDIN at the last minute -> ACTIVE
                           .Reset().TestDefined()
                           .Mine(1, TestTime(1), 0).TestDefined().TestStateSinceHeight(0)
                           .Mine(1000, TestTime(10000) - 1, 0x101).TestDefined().TestStateSinceHeight(0) // One second more and it would be defined
                           .Mine(2000, TestTime(10000), 0x101).TestStarted().TestStateSinceHeight(2000) // So that's what happens the next period
                           .Mine(2050, TestTime(10010), 0x200).TestStarted().TestStateSinceHeight(2000) // 50 old blocks
                           .Mine(2950, TestTime(10020), 0x100).TestStarted().TestStateSinceHeight(2000) // 900 new blocks
                           .Mine(2999, TestTime(19999), 0x200).TestStarted().TestStateSinceHeight(2000) // 49 old blocks
                           .Mine(3000, TestTime(29999), 0x200).TestLockedIn().TestStateSinceHeight(3000) // 1 old block (so 900 out of the past 1000)
                           .Mine(3999, TestTime(30001), 0).TestLockedIn().TestStateSinceHeight(3000)
                           .Mine(4000, TestTime(30002), 0).TestActive().TestStateSinceHeight(4000)
                           .Mine(14333, TestTime(30003), 0).TestActive().TestStateSinceHeight(4000)
                           .Mine(24000, TestTime(40000), 0).TestActive().TestStateSinceHeight(4000)

        // DEFINED multiple periods -> STARTED multiple periods -> FAILED
                           .Reset().TestDefined().TestStateSinceHeight(0)
                           .Mine(999, TestTime(999), 0).TestDefined().TestStateSinceHeight(0)
                           .Mine(1000, TestTime(1000), 0).TestDefined().TestStateSinceHeight(0)
                           .Mine(2000, TestTime(2000), 0).TestDefined().TestStateSinceHeight(0)
                           .Mine(3000, TestTime(10000), 0).TestStarted().TestStateSinceHeight(3000)
                           .Mine(4000, TestTime(10000), 0).TestStarted().TestStateSinceHeight(3000)
                           .Mine(5000, TestTime(10000), 0).TestStarted().TestStateSinceHeight(3000)
                           .Mine(6000, TestTime(20000), 0).TestFailed().TestStateSinceHeight(6000)
                           .Mine(7000, TestTime(20000), 0x100).TestFailed().TestStateSinceHeight(6000);
    }

    // Sanity checks of version bit deployments
    const auto chainParams = CreateChainParams(CBaseChainParams::MAIN);
    const Consensus::Params &mainnetParams = chainParams->GetConsensus();
    for (int i=0; i<(int) Consensus::MAX_VERSION_BITS_DEPLOYMENTS; i++) {
        uint32_t bitmask = VersionBitsMask(mainnetParams, static_cast<Consensus::DeploymentPos>(i));
        // Make sure that no deployment tries to set an invalid bit.
        BOOST_CHECK_EQUAL(bitmask & ~(uint32_t)VERSIONBITS_TOP_MASK, bitmask);

        // Verify that the deployment windows of different deployment using the
        // same bit are disjoint.
        // This test may need modification at such time as a new deployment
        // is proposed that reuses the bit of an activated soft fork, before the
        // end time of that soft fork.  (Alternatively, the end time of that
        // activated soft fork could be later changed to be earlier to avoid
        // overlap.)
        for (int j=i+1; j<(int) Consensus::MAX_VERSION_BITS_DEPLOYMENTS; j++) {
            if (VersionBitsMask(mainnetParams, static_cast<Consensus::DeploymentPos>(j)) == bitmask) {
                BOOST_CHECK(mainnetParams.vDeployments[j].nStartTime > mainnetParams.vDeployments[i].nTimeout ||
                        mainnetParams.vDeployments[i].nStartTime > mainnetParams.vDeployments[j].nTimeout);
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(versionbits_computeblockversion)
{
    // Check that ComputeBlockVersion will set the appropriate bit correctly
    // on mainnet.
    const auto chainParams = CreateChainParams(CBaseChainParams::MAIN);
    const Consensus::Params &mainnetParams = chainParams->GetConsensus();

    // Use the TESTDUMMY deployment for testing purposes.
    int64_t bit = mainnetParams.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].bit;
    int64_t nStartTime = mainnetParams.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nStartTime;
    int64_t nTimeout = mainnetParams.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nTimeout;

    assert(nStartTime < nTimeout);

    // In the first chain, test that the bit is set by CBV until it has failed.
    // In the second chain, test the bit is set by CBV while STARTED and
    // LOCKED-IN, and then no longer set while ACTIVE.
    VersionBitsTester firstChain, secondChain;

    // Start generating blocks before nStartTime
    int64_t nTime = nStartTime - 1;

    // Before MedianTimePast of the chain has crossed nStartTime, the bit
    // should not be set.
    CBlockIndex *lastBlock = nullptr;
    lastBlock = firstChain.Mine(mainnetParams.nMinerConfirmationWindow, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
    BOOST_CHECK_EQUAL(ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit), 0);

    // Mine more blocks (4 less than the adjustment period) at the old time, and check that CBV isn't setting the bit yet.
    for (uint32_t i = 1; i < mainnetParams.nMinerConfirmationWindow - 4; i++) {
        lastBlock = firstChain.Mine(mainnetParams.nMinerConfirmationWindow + i, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
        // This works because VERSIONBITS_LAST_OLD_BLOCK_VERSION happens
        // to be 4, and the bit we're testing happens to be bit 28.
        BOOST_CHECK_EQUAL(ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit), 0);
    }
    // Now mine 5 more blocks at the start time -- MTP should not have passed yet, so
    // CBV should still not yet set the bit.
    nTime = nStartTime;
    for (uint32_t i = mainnetParams.nMinerConfirmationWindow - 4; i <= mainnetParams.nMinerConfirmationWindow; i++) {
        lastBlock = firstChain.Mine(mainnetParams.nMinerConfirmationWindow + i, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
        BOOST_CHECK_EQUAL(ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit), 0);
    }

    // Advance to the next period and transition to STARTED,
    lastBlock = firstChain.Mine(mainnetParams.nMinerConfirmationWindow * 3, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
    // so ComputeBlockVersion should now set the bit,
    BOOST_CHECK((ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit)) != 0);
    // and should also be using the VERSIONBITS_TOP_BITS.
    BOOST_CHECK_EQUAL(ComputeBlockVersion(lastBlock, mainnetParams) & VERSIONBITS_TOP_MASK, VERSIONBITS_TOP_BITS);

    // Check that ComputeBlockVersion will set the bit until nTimeout
    nTime += 600;
    uint32_t blocksToMine = mainnetParams.nMinerConfirmationWindow * 2; // test blocks for up to 2 time periods
    uint32_t nHeight = mainnetParams.nMinerConfirmationWindow * 3;
    // These blocks are all before nTimeout is reached.
    while (nTime < nTimeout && blocksToMine > 0) {
        lastBlock = firstChain.Mine(nHeight+1, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
        BOOST_CHECK((ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit)) != 0);
        BOOST_CHECK_EQUAL(ComputeBlockVersion(lastBlock, mainnetParams) & VERSIONBITS_TOP_MASK, VERSIONBITS_TOP_BITS);
        blocksToMine--;
        nTime += 600;
        nHeight += 1;
    }

    nTime = nTimeout;
    // FAILED is only triggered at the end of a period, so CBV should be setting
    // the bit until the period transition.
    for (uint32_t i = 0; i < mainnetParams.nMinerConfirmationWindow - 1; i++) {
        lastBlock = firstChain.Mine(nHeight+1, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
        BOOST_CHECK((ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit)) != 0);
        nHeight += 1;
    }
    // The next block should trigger no longer setting the bit.
    lastBlock = firstChain.Mine(nHeight+1, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
    BOOST_CHECK_EQUAL(ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit), 0);

    // On a new chain:
    // verify that the bit will be set after lock-in, and then stop being set
    // after activation.
    nTime = nStartTime;

    // Mine one period worth of blocks, and check that the bit will be on for the
    // next period.
    lastBlock = secondChain.Mine(mainnetParams.nMinerConfirmationWindow, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
    BOOST_CHECK((ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit)) != 0);

    // Mine another period worth of blocks, signaling the new bit.
    lastBlock = secondChain.Mine(mainnetParams.nMinerConfirmationWindow * 2, nTime, VERSIONBITS_TOP_BITS | (1<<bit)).Tip();
    // After one period of setting the bit on each block, it should have locked in.
    // We keep setting the bit for one more period though, until activation.
    BOOST_CHECK((ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit)) != 0);

    // Now check that we keep mining the block until the end of this period, and
    // then stop at the beginning of the next period.
    lastBlock = secondChain.Mine((mainnetParams.nMinerConfirmationWindow * 3) - 1, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
    BOOST_CHECK((ComputeBlockVersion(lastBlock, mainnetParams) & (1 << bit)) != 0);
    lastBlock = secondChain.Mine(mainnetParams.nMinerConfirmationWindow * 3, nTime, VERSIONBITS_LAST_OLD_BLOCK_VERSION).Tip();
    BOOST_CHECK_EQUAL(ComputeBlockVersion(lastBlock, mainnetParams) & (1<<bit), 0);

    // Finally, verify that after a soft fork has activated, CBV no longer uses
    // VERSIONBITS_LAST_OLD_BLOCK_VERSION.
    //BOOST_CHECK_EQUAL(ComputeBlockVersion(lastBlock, mainnetParams) & VERSIONBITS_TOP_MASK, VERSIONBITS_TOP_BITS);
}

BOOST_AUTO_TEST_CASE(versionbits_mn_version_gate)
{
    // The expected block version has to contain VERSION_BIT_BALANCE_OVERFLOW from
    // the masternode version gate height on, otherwise blocks are reported as
    // having an unexpected version.
    const auto chainParams = CreateChainParams(CBaseChainParams::REGTEST);
    Consensus::Params params = chainParams->GetConsensus();
    params.nMNVersionGateHeight = 10;

    // The genesis block (no previous block) is below the gate height.
    BOOST_CHECK_EQUAL(ComputeBlockVersion(nullptr, params) & Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW, 0);

    VersionBitsTester chain;
    CBlockIndex *tip = chain.Mine(10, 0, VERSIONBITS_TOP_BITS).Tip();
    BOOST_REQUIRE(tip != nullptr);
    BOOST_CHECK_EQUAL(tip->nHeight, 9);

    // Expected version of the block at height 9 (below the gate height): no bit.
    BOOST_CHECK_EQUAL(ComputeBlockVersion(tip->pprev, params) & Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW, 0);

    // Expected version of the block at height 10 (the gate height): bit set.
    BOOST_CHECK_NE(ComputeBlockVersion(tip, params) & Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW, 0);
}

BOOST_AUTO_TEST_CASE(check_mn_version_gate)
{
    const auto chainParams = CreateChainParams(CBaseChainParams::REGTEST);
    Consensus::Params params = chainParams->GetConsensus();
    params.nMNVersionGateHeight = 205;
    params.nMNVersionGateMinTime = 0;

    const int32_t legacyVersion = VERSIONBITS_TOP_BITS;
    const int32_t upgradedVersion = VERSIONBITS_TOP_BITS | Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW;
    const int64_t minTime = 1796000000;

    std::string rejectReason;
    std::string debugMessage;

    // Below gate height: legacy version is accepted.
    BOOST_CHECK(CheckMNVersionGate(legacyVersion, minTime - 100, 204, params, &rejectReason, &debugMessage));
    BOOST_CHECK(rejectReason.empty());
    BOOST_CHECK(debugMessage.empty());

    // At gate height: legacy version is rejected with bad-version(...).
    BOOST_CHECK(!CheckMNVersionGate(legacyVersion, minTime, 205, params, &rejectReason, &debugMessage));
    BOOST_CHECK_EQUAL(rejectReason, "bad-version(0x20000000)");
    BOOST_CHECK(debugMessage.find("height 205") != std::string::npos);

    // Above gate height: legacy version is rejected.
    rejectReason.clear();
    debugMessage.clear();
    BOOST_CHECK(!CheckMNVersionGate(legacyVersion, minTime, 300, params, &rejectReason, &debugMessage));
    BOOST_CHECK_EQUAL(rejectReason, "bad-version(0x20000000)");

    // With nMNVersionGateMinTime == 0 (disabled): upgraded version passes regardless of timestamp.
    BOOST_CHECK(CheckMNVersionGate(upgradedVersion, 1, 205, params));
    BOOST_CHECK(CheckMNVersionGate(upgradedVersion, minTime, 300, params));

    // Enable minimum timestamp enforcement at or above gate height.
    params.nMNVersionGateMinTime = minTime;

    // Below gate height: timestamps before minTime are still accepted.
    rejectReason.clear();
    debugMessage.clear();
    BOOST_CHECK(CheckMNVersionGate(upgradedVersion, minTime - 1, 204, params, &rejectReason, &debugMessage));
    BOOST_CHECK(rejectReason.empty());

    // At gate height without bit 24 and before minTime: bit-24 check takes precedence
    // so legacy v4.2.5 blocks still fail with bad-version (non-bannable).
    rejectReason.clear();
    debugMessage.clear();
    BOOST_CHECK(!CheckMNVersionGate(legacyVersion, minTime - 1, 205, params, &rejectReason, &debugMessage));
    BOOST_CHECK_EQUAL(rejectReason, "bad-version(0x20000000)");

    // At gate height with bit 24 and timestamp == minTime - 1: rejected with time-before-restart.
    rejectReason.clear();
    debugMessage.clear();
    BOOST_CHECK(!CheckMNVersionGate(upgradedVersion, minTime - 1, 205, params, &rejectReason, &debugMessage));
    BOOST_CHECK_EQUAL(rejectReason, "time-before-restart");
    BOOST_CHECK(debugMessage.find("height 205") != std::string::npos);

    // Above gate height with bit 24 and timestamp < minTime: rejected with time-before-restart.
    rejectReason.clear();
    debugMessage.clear();
    BOOST_CHECK(!CheckMNVersionGate(upgradedVersion, minTime - 100, 300, params, &rejectReason, &debugMessage));
    BOOST_CHECK_EQUAL(rejectReason, "time-before-restart");

    // At and above gate height with bit 24 and timestamp >= minTime: accepted.
    rejectReason.clear();
    debugMessage.clear();
    BOOST_CHECK(CheckMNVersionGate(upgradedVersion, minTime, 205, params, &rejectReason, &debugMessage));
    BOOST_CHECK(rejectReason.empty());
    BOOST_CHECK(CheckMNVersionGate(upgradedVersion, minTime + 30, 300, params));
}

BOOST_AUTO_TEST_CASE(warningbits_network_params)
{
    const auto mainParams = CreateChainParams(CBaseChainParams::MAIN);
    const auto testParams = CreateChainParams(CBaseChainParams::TESTNET);
    const auto changiParams = CreateChainParams(CBaseChainParams::CHANGI);
    const auto devParams = CreateChainParams(CBaseChainParams::DEVNET);
    const auto regtestParams = CreateChainParams(CBaseChainParams::REGTEST);

    const WarningBitsConditionChecker mainChecker(*mainParams, 5);
    BOOST_CHECK_EQUAL(mainChecker.Period(mainParams->GetConsensus()), 2016);
    BOOST_CHECK_EQUAL(mainChecker.Threshold(mainParams->GetConsensus()), 1815);
    BOOST_CHECK_EQUAL(mainChecker.BeginHeight(mainParams->GetConsensus()), 6564035);

    const WarningBitsConditionChecker testChecker(*testParams, 5);
    BOOST_CHECK_EQUAL(testChecker.Period(testParams->GetConsensus()), 2016);
    BOOST_CHECK_EQUAL(testChecker.Threshold(testParams->GetConsensus()), 1815);
    BOOST_CHECK_EQUAL(testChecker.BeginHeight(testParams->GetConsensus()), 1810800);

    const WarningBitsConditionChecker changiChecker(*changiParams, 5);
    BOOST_CHECK_EQUAL(changiChecker.Period(changiParams->GetConsensus()), 2016);
    BOOST_CHECK_EQUAL(changiChecker.Threshold(changiParams->GetConsensus()), 1815);
    BOOST_CHECK_EQUAL(changiChecker.BeginHeight(changiParams->GetConsensus()), 2241000);

    const WarningBitsConditionChecker devChecker(*devParams, 5);
    BOOST_CHECK_EQUAL(devChecker.Period(devParams->GetConsensus()), 2016);
    BOOST_CHECK_EQUAL(devChecker.Threshold(devParams->GetConsensus()), 1815);
    BOOST_CHECK_EQUAL(devChecker.BeginHeight(devParams->GetConsensus()), 0);

    const WarningBitsConditionChecker regtestChecker(*regtestParams, 5);
    BOOST_CHECK_EQUAL(regtestChecker.Period(regtestParams->GetConsensus()),
                      static_cast<int>(regtestParams->GetConsensus().nMinerConfirmationWindow));
    BOOST_CHECK_EQUAL(regtestChecker.Threshold(regtestParams->GetConsensus()),
                      static_cast<int>(regtestParams->GetConsensus().nRuleChangeActivationThreshold));
    BOOST_CHECK_EQUAL(regtestChecker.BeginHeight(regtestParams->GetConsensus()), 0);
}

BOOST_AUTO_TEST_CASE(warningbits_bounded_scan_and_activation)
{
    const auto regtestParams = CreateChainParams(CBaseChainParams::REGTEST);
    Consensus::Params params = regtestParams->GetConsensus();
    const int period = static_cast<int>(params.nMinerConfirmationWindow); // 144
    const int minHeight = period * 10;                                    // 1440
    params.MinBIP9WarningHeight = minHeight;

    constexpr int unknownBit = 5;
    const int32_t signalingVersion = VERSIONBITS_TOP_BITS | (1 << unknownBit);
    const WarningBitsConditionChecker checker(*regtestParams, unknownBit);

    VersionBitsTester chain;
    // Mine 10 full periods below MinBIP9WarningHeight (heights 0..1439) plus block 1440,
    // all signaling the unknown bit.
    CBlockIndex *tip = chain.Mine(minHeight + 1, 1000, signalingVersion).Tip();
    BOOST_REQUIRE(tip != nullptr);
    BOOST_CHECK_EQUAL(tip->nHeight, minHeight);

    // First GetStateFor() at tip == MinBIP9WarningHeight must stop immediately at period
    // boundary 1439 (< 1440) without walking back to genesis.
    ThresholdConditionCache cache;
    BOOST_CHECK(checker.GetStateFor(tip, params, cache) == ThresholdState::DEFINED);
    BOOST_CHECK_EQUAL(cache.size(), 1U);

    // Complete the period [1440..1583] (tip height 1583): transitions DEFINED -> STARTED.
    tip = chain.Mine(minHeight + period, 2000, signalingVersion).Tip();
    BOOST_CHECK_EQUAL(tip->nHeight, minHeight + period - 1);
    BOOST_CHECK(checker.GetStateFor(tip, params, cache) == ThresholdState::STARTED);
    BOOST_CHECK_EQUAL(cache.size(), 2U);

    // Complete the next period [1584..1727] (tip height 1727) with all blocks signaling:
    // transitions STARTED -> LOCKED_IN.
    tip = chain.Mine(minHeight + period * 2, 3000, signalingVersion).Tip();
    BOOST_CHECK_EQUAL(tip->nHeight, minHeight + period * 2 - 1);
    BOOST_CHECK(checker.GetStateFor(tip, params, cache) == ThresholdState::LOCKED_IN);
    BOOST_CHECK_EQUAL(cache.size(), 3U);

    // Cold-cache GetStateFor() at height 1727 must stay bounded to O((tip - MinBIP9WarningHeight) / period).
    ThresholdConditionCache coldCache;
    BOOST_CHECK(checker.GetStateFor(tip, params, coldCache) == ThresholdState::LOCKED_IN);
    BOOST_CHECK_LE(coldCache.size(), static_cast<size_t>((tip->nHeight - minHeight) / period + 2));

    // Complete one more period [1728..1871] (tip height 1871): transitions LOCKED_IN -> ACTIVE.
    tip = chain.Mine(minHeight + period * 3, 4000, VERSIONBITS_TOP_BITS).Tip();
    BOOST_CHECK_EQUAL(tip->nHeight, minHeight + period * 3 - 1);
    BOOST_CHECK(checker.GetStateFor(tip, params, cache) == ThresholdState::ACTIVE);
    BOOST_CHECK_EQUAL(cache.size(), 4U);

    // Straddling period: Condition() must ignore signaling blocks below MinBIP9WarningHeight.
    Consensus::Params straddleParams = regtestParams->GetConsensus();
    // Period boundary 1439 is >= 1400 (so STARTED begins at 1440), while Condition() requires
    // height >= 1500, leaving only 84 blocks in [1500..1583] (< threshold 108).
    straddleParams.MinBIP9WarningHeight = minHeight - 40; // 1400
    VersionBitsTester straddleChain;
    CBlockIndex *straddleTip = straddleChain.Mine(minHeight, 1000, signalingVersion).Tip();
    BOOST_CHECK_EQUAL(straddleTip->nHeight, minHeight - 1); // 1439
    ThresholdConditionCache straddleCache;
    BOOST_CHECK(checker.GetStateFor(straddleTip, straddleParams, straddleCache) == ThresholdState::STARTED);

    // Raise MinBIP9WarningHeight to 1500 for Condition() check inside period [1440..1583].
    // Only blocks [1500..1583] (84 blocks < threshold 108) are eligible to count.
    straddleParams.MinBIP9WarningHeight = minHeight + 60; // 1500
    straddleTip = straddleChain.Mine(minHeight + period, 2000, signalingVersion).Tip();
    BOOST_CHECK_EQUAL(straddleTip->nHeight, minHeight + period - 1); // 1583
    BOOST_CHECK(checker.GetStateFor(straddleTip, straddleParams, straddleCache) == ThresholdState::STARTED);
}

BOOST_AUTO_TEST_CASE(warningbits_ignores_expected_bit24)
{
    const auto regtestParams = CreateChainParams(CBaseChainParams::REGTEST);
    Consensus::Params params = regtestParams->GetConsensus();
    params.nMNVersionGateHeight = 10;
    params.MinBIP9WarningHeight = 0;

    constexpr int bit24 = 24;
    const WarningBitsConditionChecker checker(*regtestParams, bit24);
    const int32_t upgradedVersion = VERSIONBITS_TOP_BITS | Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW;

    VersionBitsTester chain;
    // Blocks 0..9 use base version, blocks 10..(period*3 - 1) set expected bit 24.
    chain.Mine(10, 1000, VERSIONBITS_TOP_BITS);
    CBlockIndex *tip = chain.Mine(params.nMinerConfirmationWindow * 3, 2000, upgradedVersion).Tip();
    BOOST_REQUIRE(tip != nullptr);

    ThresholdConditionCache cache;
    BOOST_CHECK(checker.GetStateFor(tip, params, cache) == ThresholdState::STARTED);
}


BOOST_AUTO_TEST_SUITE_END()
