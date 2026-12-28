// Copyright (c) 2018-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <boost/test/unit_test.hpp>

#include <chain.h>
#include <chainparams.h>
#include <consensus/merkle.h>
#include <consensus/validation.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/masternodes.h>
#include <miner.h>
#include <policy/policy.h>
#include <pos.h>
#include <pos_kernel.h>
#include <random.h>
#include <script/sign.h>
#include <script/standard.h>
#include <streams.h>
#include <test/setup_common.h>
#include <txmempool.h>
#include <undo.h>
#include <util/time.h>
#include <validation.h>
#include <validationinterface.h>

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>

struct RegtestingSetup : public TestingSetup {
    RegtestingSetup() : TestingSetup(CBaseChainParams::REGTEST) {}
};

static const std::vector<unsigned char> V_OP_TRUE{OP_TRUE};

BOOST_FIXTURE_TEST_SUITE(validation_block_tests, RegtestingSetup)

struct TestSubscriber : public CValidationInterface {
    uint256 m_expected_tip;

    explicit TestSubscriber(uint256 tip) : m_expected_tip(tip) {}

    void UpdatedBlockTip(const CBlockIndex* pindexNew, const CBlockIndex* pindexFork, bool fInitialDownload) override
    {
        BOOST_CHECK_EQUAL(m_expected_tip, pindexNew->GetBlockHash());
    }

    void BlockConnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex* pindex, const std::vector<CTransactionRef>& txnConflicted) override
    {
        BOOST_CHECK_EQUAL(m_expected_tip, block->hashPrevBlock);
        BOOST_CHECK_EQUAL(m_expected_tip, pindex->pprev->GetBlockHash());

        m_expected_tip = block->GetHash();
    }

    void BlockDisconnected(const std::shared_ptr<const CBlock>& block) override
    {
        BOOST_CHECK_EQUAL(m_expected_tip, block->GetHash());

        m_expected_tip = block->hashPrevBlock;
    }
};

std::shared_ptr<CBlock> Block(const uint256& prev_hash)
{
    static int i = 0;
    static uint64_t time = Params().GenesisBlock().nTime;

    CScript pubKey;
    pubKey << i++ << OP_TRUE;

    auto res = BlockAssembler(Params()).CreateNewBlock(pubKey);
    auto& ptemplate = *res;
    auto pblock = std::make_shared<CBlock>(ptemplate->block);
    pblock->hashPrevBlock = prev_hash;
    pblock->nTime = ++time;

    pubKey.clear();
    {
        WitnessV0ScriptHash witness_program;
        CSHA256().Write(&V_OP_TRUE[0], V_OP_TRUE.size()).Finalize(witness_program.begin());
        pubKey << OP_0 << ToByteVector(witness_program);
    }

    // Make the coinbase transaction with two outputs:
    // One zero-value one that has a unique pubkey to make sure that blocks at the same height can have a different hash
    // Another one that has the coinbase reward in a P2WSH with OP_TRUE as witness program to make it easy to spend
    CMutableTransaction txCoinbase(*pblock->vtx[0]);
    txCoinbase.vout.resize(2);
    txCoinbase.vout[1].scriptPubKey = pubKey;
    txCoinbase.vout[1].nValue = txCoinbase.vout[0].nValue;
    txCoinbase.vout[0].nValue = 0;
    txCoinbase.vin[0].scriptWitness.SetNull();
    pblock->vtx[0] = MakeTransactionRef(std::move(txCoinbase));

    return pblock;
}

std::shared_ptr<CBlock> FinalizeBlock(std::shared_ptr<CBlock> pblock)
{
    LOCK(cs_main); // For LookupBlockIndex
    GenerateCoinbaseCommitment(*pblock, LookupBlockIndex(pblock->hashPrevBlock), Params().GetConsensus());

    pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);

//    while (!CheckProofOfWork(pblock->GetHash(), pblock->nBits, Params().GetConsensus())) {
//        ++(pblock->nNonce);
//    }

    return pblock;
}

// construct a valid block
std::shared_ptr<const CBlock> GoodBlock(const uint256& prev_hash)
{
    return FinalizeBlock(Block(prev_hash));
}

// construct an invalid block (but with a valid header)
std::shared_ptr<const CBlock> BadBlock(const uint256& prev_hash)
{
    auto pblock = Block(prev_hash);

    CMutableTransaction coinbase_spend;
    coinbase_spend.vin.push_back(CTxIn(COutPoint(pblock->vtx[0]->GetHash(), 0), CScript(), 0));
    coinbase_spend.vout.push_back(pblock->vtx[0]->vout[0]);

    CTransactionRef tx = MakeTransactionRef(coinbase_spend);
    pblock->vtx.push_back(tx);

    auto ret = FinalizeBlock(pblock);
    return ret;
}

void BuildChain(const uint256& root, int height, const unsigned int invalid_rate, const unsigned int branch_rate, const unsigned int max_size, std::vector<std::shared_ptr<const CBlock>>& blocks)
{
    if (height <= 0 || blocks.size() >= max_size) return;

    bool gen_invalid = InsecureRandRange(100) < invalid_rate;
    bool gen_fork = InsecureRandRange(100) < branch_rate;

    const std::shared_ptr<const CBlock> pblock = gen_invalid ? BadBlock(root) : GoodBlock(root);
    blocks.push_back(pblock);
    if (!gen_invalid) {
        BuildChain(pblock->GetHash(), height - 1, invalid_rate, branch_rate, max_size, blocks);
    }

    if (gen_fork) {
        blocks.push_back(GoodBlock(root));
        BuildChain(blocks.back()->GetHash(), height - 1, invalid_rate, branch_rate, max_size, blocks);
    }
}

BOOST_AUTO_TEST_CASE(processnewblock_signals_ordering)
{
//    // build a large-ish chain that's likely to have some forks // TODO: (temp) !!!
//    std::vector<std::shared_ptr<const CBlock>> blocks;
//    while (blocks.size() < 50) {
//        blocks.clear();
//        BuildChain(Params().GenesisBlock().GetHash(), 100, 15, 10, 500, blocks);
//    }
//
//    bool ignored;
//    CValidationState state;
//    std::vector<CBlockHeader> headers;
//    std::transform(blocks.begin(), blocks.end(), std::back_inserter(headers), [](std::shared_ptr<const CBlock> b) { return b->GetBlockHeader(); });
//
//    // Process all the headers so we understand the toplogy of the chain
//    BOOST_CHECK(ProcessNewBlockHeaders(headers, state, Params()));
//
//    // Connect the genesis block and drain any outstanding events
//    BOOST_CHECK(ProcessNewBlock(Params(), std::make_shared<CBlock>(Params().GenesisBlock()), true, &ignored));
//    SyncWithValidationInterfaceQueue();
//
//    // subscribe to events (this subscriber will validate event ordering)
//    const CBlockIndex* initial_tip = nullptr;
//    {
//        LOCK(cs_main);
//        initial_tip = ::ChainActive().Tip();
//    }
//    TestSubscriber sub(initial_tip->GetBlockHash());
//    RegisterValidationInterface(&sub);
//
//    // create a bunch of threads that repeatedly process a block generated above at random
//    // this will create parallelism and randomness inside validation - the ValidationInterface
//    // will subscribe to events generated during block validation and assert on ordering invariance
//    std::vector<std::thread> threads;
//    for (int i = 0; i < 10; i++) {
//        threads.emplace_back([&blocks]() {
//            bool ignored;
//            FastRandomContext insecure;
//            for (int i = 0; i < 1000; i++) {
//                auto block = blocks[insecure.randrange(blocks.size() - 1)];
//                ProcessNewBlock(Params(), block, true, &ignored);
//            }
//
//            // to make sure that eventually we process the full chain - do it here
//            for (auto block : blocks) {
//                if (block->vtx.size() == 1) {
//                    bool processed = ProcessNewBlock(Params(), block, true, &ignored);
//                    assert(processed);
//                }
//            }
//        });
//    }
//
//    for (auto& t : threads) {
//        t.join();
//    }
//    while (GetMainSignals().CallbacksPending() > 0) {
//        MilliSleep(100);
//    }
//
//    UnregisterValidationInterface(&sub);
//
//    LOCK(cs_main);
//    BOOST_CHECK_EQUAL(sub.m_expected_tip, ::ChainActive().Tip()->GetBlockHash());
}

/**
 * Test that mempool updates happen atomically with reorgs.
 *
 * This prevents RPC clients, among others, from retrieving immediately-out-of-date mempool data
 * during large reorgs.
 *
 * The test verifies this by creating a chain of `num_txs` blocks, matures their coinbases, and then
 * submits txns spending from their coinbase to the mempool. A fork chain is then processed,
 * invalidating the txns and evicting them from the mempool.
 *
 * We verify that the mempool updates atomically by polling it continuously
 * from another thread during the reorg and checking that its size only changes
 * once. The size changing exactly once indicates that the polling thread's
 * view of the mempool is either consistent with the chain state before reorg,
 * or consistent with the chain state after the reorg, and not just consistent
 * with some intermediate state during the reorg.
 */
BOOST_AUTO_TEST_CASE(mempool_locks_reorg)
{
//    bool ignored; // TODO: (temp) !!!
//    auto ProcessBlock = [&ignored](std::shared_ptr<const CBlock> block) -> bool {
//        return ProcessNewBlock(Params(), block, /* fForceProcessing */ true, /* fNewBlock */ &ignored);
//    };
//
//    // Process all mined blocks
//    BOOST_REQUIRE(ProcessBlock(std::make_shared<CBlock>(Params().GenesisBlock())));
//    auto last_mined = GoodBlock(Params().GenesisBlock().GetHash());
//    BOOST_REQUIRE(ProcessBlock(last_mined));
//
//    // Run the test multiple times
//    for (int test_runs = 3; test_runs > 0; --test_runs) {
//        BOOST_CHECK_EQUAL(last_mined->GetHash(), ::ChainActive().Tip()->GetBlockHash());
//
//        // Later on split from here
//        const uint256 split_hash{last_mined->hashPrevBlock};
//
//        // Create a bunch of transactions to spend the miner rewards of the
//        // most recent blocks
//        std::vector<CTransactionRef> txs;
//        for (int num_txs = 22; num_txs > 0; --num_txs) {
//            CMutableTransaction mtx;
//            mtx.vin.push_back(CTxIn{COutPoint{last_mined->vtx[0]->GetHash(), 1}, CScript{}});
//            mtx.vin[0].scriptWitness.stack.push_back(V_OP_TRUE);
//            mtx.vout.push_back(last_mined->vtx[0]->vout[1]);
//            mtx.vout[0].nValue -= 1000;
//            txs.push_back(MakeTransactionRef(mtx));
//
//            last_mined = GoodBlock(last_mined->GetHash());
//            BOOST_REQUIRE(ProcessBlock(last_mined));
//        }
//
//        // Mature the inputs of the txs
//        for (int j = COINBASE_MATURITY; j > 0; --j) {
//            last_mined = GoodBlock(last_mined->GetHash());
//            BOOST_REQUIRE(ProcessBlock(last_mined));
//        }
//
//        // Mine a reorg (and hold it back) before adding the txs to the mempool
//        const uint256 tip_init{last_mined->GetHash()};
//
//        std::vector<std::shared_ptr<const CBlock>> reorg;
//        last_mined = GoodBlock(split_hash);
//        reorg.push_back(last_mined);
//        for (size_t j = COINBASE_MATURITY + txs.size() + 1; j > 0; --j) {
//            last_mined = GoodBlock(last_mined->GetHash());
//            reorg.push_back(last_mined);
//        }
//
//        // Add the txs to the tx pool
//        {
//            LOCK(cs_main);
//            CValidationState state;
//            std::list<CTransactionRef> plTxnReplaced;
//            for (const auto& tx : txs) {
//                BOOST_REQUIRE(AcceptToMemoryPool(
//                    ::mempool,
//                    state,
//                    tx,
//                    /* pfMissingInputs */ &ignored,
//                    &plTxnReplaced,
//                    /* bypass_limits */ false,
//                    /* nAbsurdFee */ 0));
//            }
//        }
//
//        // Check that all txs are in the pool
//        {
//            LOCK(::mempool.cs);
//            BOOST_CHECK_EQUAL(::mempool.mapTx.size(), txs.size());
//        }
//
//        // Run a thread that simulates an RPC caller that is polling while
//        // validation is doing a reorg
//        std::thread rpc_thread{[&]() {
//            // This thread is checking that the mempool either contains all of
//            // the transactions invalidated by the reorg, or none of them, and
//            // not some intermediate amount.
//            while (true) {
//                LOCK(::mempool.cs);
//                if (::mempool.mapTx.size() == 0) {
//                    // We are done with the reorg
//                    break;
//                }
//                // Internally, we might be in the middle of the reorg, but
//                // externally the reorg to the most-proof-of-work chain should
//                // be atomic. So the caller assumes that the returned mempool
//                // is consistent. That is, it has all txs that were there
//                // before the reorg.
//                assert(::mempool.mapTx.size() == txs.size());
//                continue;
//            }
//            LOCK(cs_main);
//            // We are done with the reorg, so the tip must have changed
//            assert(tip_init != ::ChainActive().Tip()->GetBlockHash());
//        }};
//
//        // Submit the reorg in this thread to invalidate and remove the txs from the tx pool
//        for (const auto& b : reorg) {
//            ProcessBlock(b);
//        }
//        // Check that the reorg was eventually successful
//        BOOST_CHECK_EQUAL(last_mined->GetHash(), ::ChainActive().Tip()->GetBlockHash());
//
//        // We can join the other thread, which returns when the reorg was successful
//        rpc_thread.join();
//    }
}

/**
 * The 2 hour future time rule (the only consensus relevant change of the DF25 time hardening)
 * uses the legacy peer adjusted clock below the DF25 activation height and the unadjusted clock
 * from the activation height on. Below the activation height the acceptance window has to stay
 * byte identical to the behaviour before the upgrade.
 */
BOOST_AUTO_TEST_CASE(future_block_time_limit_df25_gate)
{
    Consensus::Params consensus = Params().GetConsensus();
    const int64_t legacyOffset{3600};
    const int height{100};

    // Below the activation height the legacy applied offset is part of the acceptance window.
    consensus.DF25Height = std::numeric_limits<int>::max();
    const int64_t preGate{GetFutureBlockTimeLimit(height, consensus, legacyOffset)};
    const int64_t preGateNoOffset{GetFutureBlockTimeLimit(height, consensus, 0)};
    BOOST_CHECK(preGate - preGateNoOffset >= legacyOffset - 2);
    BOOST_CHECK(preGate - preGateNoOffset <= legacyOffset + 2);
    BOOST_CHECK(preGate >= GetTime() + MAX_FUTURE_BLOCK_TIME + legacyOffset - 2);
    BOOST_CHECK(preGate <= GetTime() + MAX_FUTURE_BLOCK_TIME + legacyOffset + 2);

    // From the activation height on the unadjusted clock is used and the peer derived offset can
    // no longer influence block acceptance.
    consensus.DF25Height = 1;
    const int64_t postGate{GetFutureBlockTimeLimit(height, consensus, legacyOffset)};
    const int64_t postGateNoOffset{GetFutureBlockTimeLimit(height, consensus, 0)};
    BOOST_CHECK(std::abs(postGate - postGateNoOffset) <= 2);
    BOOST_CHECK(postGate >= GetTime() + MAX_FUTURE_BLOCK_TIME - 2);
    BOOST_CHECK(postGate <= GetTime() + MAX_FUTURE_BLOCK_TIME + 2);

    // The gate is height dependent.
    consensus.DF25Height = height;
    const int64_t belowGate{GetFutureBlockTimeLimit(height - 1, consensus, legacyOffset)};
    const int64_t atGate{GetFutureBlockTimeLimit(height, consensus, legacyOffset)};
    BOOST_CHECK(belowGate - atGate >= legacyOffset - 2);
    BOOST_CHECK(belowGate - atGate <= legacyOffset + 2);
}

BOOST_AUTO_TEST_CASE(mainnet_df25_height_alignment)
{
    const auto mainParams = CreateChainParams(CBaseChainParams::MAIN);
    const auto& consensus = mainParams->GetConsensus();
    BOOST_CHECK_EQUAL(consensus.DF25Height, 6564035);
    BOOST_CHECK_EQUAL(consensus.DF25Height, consensus.nBalanceOverflowHeight);
    BOOST_CHECK_EQUAL(consensus.DF25Height, consensus.nMNVersionGateHeight);
    BOOST_CHECK_EQUAL(consensus.nMNVersionGateMinTime, 1799755200);
    BOOST_CHECK(!Consensus::IsDF25Active(6564034, consensus));
    BOOST_CHECK(Consensus::IsDF25Active(6564035, consensus));

    const int32_t validVersion = 0x20000000 | Consensus::Params::VERSION_BIT_BALANCE_OVERFLOW;
    std::string rejectReason;
    std::string debugMessage;

    // Below gate height: timestamp before restart window is still accepted.
    BOOST_CHECK(CheckMNVersionGate(0x20000000, 1799755199, 6564034, consensus, &rejectReason, &debugMessage));

    // At gate height: timestamp strictly before 2027-01-12 12:00:00 UTC is rejected.
    rejectReason.clear();
    debugMessage.clear();
    BOOST_CHECK(!CheckMNVersionGate(validVersion, 1799755199, 6564035, consensus, &rejectReason, &debugMessage));
    BOOST_CHECK_EQUAL(rejectReason, "time-before-restart");

    // At gate height: timestamp at 2027-01-12 12:00:00 UTC is accepted.
    rejectReason.clear();
    debugMessage.clear();
    BOOST_CHECK(CheckMNVersionGate(validVersion, 1799755200, 6564035, consensus, &rejectReason, &debugMessage));
}

namespace {

// Build a valid PoS-signed regtest block on top of an arbitrary parent block index.
std::shared_ptr<CBlock> BuildSignedBlock(const CBlockIndex* pprev,
                                         const uint256& masternodeID,
                                         uint32_t mintedBlocks,
                                         const std::vector<CMutableTransaction>& txns = {},
                                         int64_t timeOverride = 0,
                                         uint32_t extraNonceSeed = 0)
{
    const auto it = testMasternodeKeys.find(masternodeID);
    BOOST_REQUIRE(it != testMasternodeKeys.end());
    const CKey& minterKey = it->second.operatorKey;
    const CScript scriptPubKey = CScript() << ToByteVector(minterKey.GetPubKey()) << OP_CHECKSIG;

    const int nHeight = pprev->nHeight + 1;
    const Consensus::Params& consensus = Params().GetConsensus();

    auto pblock = std::make_shared<CBlock>();
    pblock->nVersion = ComputeBlockVersion(pprev, consensus);
    pblock->hashPrevBlock = pprev->GetBlockHash();
    const int64_t minTime = std::max(pprev->GetMedianTimePast() + 1, pprev->GetBlockTime() + 1);
    pblock->nTime = (timeOverride > 0) ? timeOverride : static_cast<uint32_t>(std::max<int64_t>(minTime, GetTime()));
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
    for (const auto& tx : txns) {
        pblock->vtx.push_back(MakeTransactionRef(tx));
    }

    if (IsWitnessEnabled(pprev, consensus)) {
        GenerateCoinbaseCommitment(*pblock, pprev, consensus);
    }

    pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);
    BOOST_REQUIRE(minterKey.SignCompact(pblock->GetHashToSign(), pblock->sig));
    return pblock;
}

std::shared_ptr<CBlock> MineNextBlock(const uint256& masternodeID,
                                      uint32_t& mintedCounter,
                                      const std::vector<CMutableTransaction>& txns = {},
                                      uint32_t extraNonceSeed = 0)
{
    const CBlockIndex* tip = nullptr;
    {
        LOCK(cs_main);
        tip = ::ChainActive().Tip();
    }
    BOOST_REQUIRE(tip != nullptr);
    auto block = BuildSignedBlock(tip, masternodeID, ++mintedCounter, txns, 0, extraNonceSeed);
    bool newBlock = false;
    BOOST_REQUIRE(ProcessNewBlock(Params(), block, /*fForceProcessing=*/true, &newBlock));
    BOOST_CHECK(newBlock);
    return block;
}

} // namespace

BOOST_AUTO_TEST_CASE(reorg_and_fork_choice_paths)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    const uint256 mnB = std::next(testMasternodeKeys.begin())->first;
    uint32_t mintedA = 0;
    uint32_t mintedB = 0;

    // Mine 5 blocks on chain A (heights 1..5).
    std::vector<std::shared_ptr<CBlock>> chainA;
    for (int i = 0; i < 5; ++i) {
        chainA.push_back(MineNextBlock(mnA, mintedA, {}, static_cast<uint32_t>(i + 1)));
    }

    const CBlockIndex* forkPoint = nullptr;
    {
        LOCK(cs_main);
        BOOST_REQUIRE_EQUAL(::ChainActive().Height(), 5);
        forkPoint = ::ChainActive()[2];
    }
    BOOST_REQUIRE(forkPoint != nullptr);

    // Build a competing 3-block fork B from height 2 (heights 3..5, equal work -> no reorg yet).
    const CBlockIndex* prevB = forkPoint;
    std::vector<std::shared_ptr<CBlock>> forkB;
    for (int i = 0; i < 3; ++i) {
        auto blk = BuildSignedBlock(prevB, mnB, ++mintedB, {}, 0, static_cast<uint32_t>(100 + i));
        bool isNew = false;
        BOOST_REQUIRE(ProcessNewBlock(Params(), blk, /*fForceProcessing=*/true, &isNew));
        BOOST_CHECK(isNew);
        forkB.push_back(blk);
        LOCK(cs_main);
        prevB = LookupBlockIndex(blk->GetHash());
        BOOST_REQUIRE(prevB != nullptr);
    }

    // Active tip should still be chainA[4] (first-seen tie-break).
    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), 5);
        BOOST_CHECK_EQUAL(::ChainActive().Tip()->GetBlockHash(), chainA.back()->GetHash());
    }

    // Add 4th block to fork B (height 6) -> triggers full reorg (DisconnectTip x3, ConnectTip x4).
    auto reorgTip = BuildSignedBlock(prevB, mnB, ++mintedB, {}, 0, 200);
    bool isNew = false;
    BOOST_REQUIRE(ProcessNewBlock(Params(), reorgTip, /*fForceProcessing=*/true, &isNew));
    BOOST_CHECK(isNew);

    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), 6);
        BOOST_CHECK_EQUAL(::ChainActive().Tip()->GetBlockHash(), reorgTip->GetHash());
        ::ChainstateActive().CheckBlockIndex(Params().GetConsensus());
    }
}

BOOST_AUTO_TEST_CASE(invalidate_block_and_reset_failure_flags)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    uint32_t mintedA = 0;

    std::vector<std::shared_ptr<CBlock>> blocks;
    for (int i = 0; i < 6; ++i) {
        blocks.push_back(MineNextBlock(mnA, mintedA, {}, static_cast<uint32_t>(i + 1)));
    }

    CBlockIndex* block3 = nullptr;
    CBlockIndex* block6 = nullptr;
    {
        LOCK(cs_main);
        BOOST_REQUIRE_EQUAL(::ChainActive().Height(), 6);
        block3 = ::ChainActive()[3];
        block6 = ::ChainActive()[6];
    }
    BOOST_REQUIRE(block3 != nullptr);
    BOOST_REQUIRE(block6 != nullptr);

    // Invalidate block 3 -> disconnects heights 6, 5, 4, 3 and sets tip to height 2.
    {
        CValidationState state;
        BOOST_REQUIRE(InvalidateBlock(state, Params(), block3));
        BOOST_CHECK(state.IsValid());
    }

    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), 2);
        BOOST_CHECK(!block3->IsValid());
        BOOST_CHECK(!block6->IsValid());
        BOOST_CHECK((block3->nStatus & BLOCK_FAILED_VALID) != 0);
        BOOST_CHECK((block6->nStatus & BLOCK_FAILED_MASK) != 0);
    }

    // Submitting a header/block building on invalidated block 3 must be rejected as bad-prevblk.
    {
        auto badChild = BuildSignedBlock(block3, mnA, mintedA + 1, {}, 0, 999);
        CValidationState state;
        std::vector<CBlockHeader> hdrs{badChild->GetBlockHeader()};
        BOOST_CHECK(!ProcessNewBlockHeaders(hdrs, state, Params()));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-prevblk");
    }

    // Reset failure flags and reactivate best chain -> restores height 6.
    {
        LOCK(cs_main);
        ResetBlockFailureFlags(block3);
        BOOST_CHECK((block3->nStatus & BLOCK_FAILED_MASK) == 0);
        BOOST_CHECK((block6->nStatus & BLOCK_FAILED_MASK) == 0);
    }
    {
        CValidationState state;
        BOOST_REQUIRE(ActivateBestChain(state, Params()));
        BOOST_CHECK(state.IsValid());
    }
    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), 6);
        BOOST_CHECK_EQUAL(::ChainActive().Tip()->GetBlockHash(), blocks.back()->GetHash());
    }
}

BOOST_AUTO_TEST_CASE(precious_block_tie_break)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    const uint256 mnB = std::next(testMasternodeKeys.begin())->first;
    uint32_t mintedA = 0;
    uint32_t mintedB = 0;

    // Mine 3 blocks on chain A.
    for (int i = 0; i < 3; ++i) {
        MineNextBlock(mnA, mintedA, {}, static_cast<uint32_t>(i + 1));
    }

    CBlockIndex* tipA = nullptr;
    const CBlockIndex* forkBase = nullptr;
    {
        LOCK(cs_main);
        tipA = ::ChainActive().Tip();
        forkBase = ::ChainActive()[1];
    }

    // Build an equal-height fork B (heights 2..3).
    const CBlockIndex* prevB = forkBase;
    for (int i = 0; i < 2; ++i) {
        auto blk = BuildSignedBlock(prevB, mnB, ++mintedB, {}, 0, static_cast<uint32_t>(50 + i));
        BOOST_REQUIRE(ProcessNewBlock(Params(), blk, /*fForceProcessing=*/true, nullptr));
        LOCK(cs_main);
        prevB = LookupBlockIndex(blk->GetHash());
    }
    CBlockIndex* tipB = nullptr;
    {
        LOCK(cs_main);
        tipB = LookupBlockIndex(prevB->GetBlockHash());
        BOOST_REQUIRE_EQUAL(::ChainActive().Tip(), tipA);
    }

    // Marking tipB precious reorganizes to tipB; marking tipA precious reorganizes back.
    {
        CValidationState state;
        BOOST_REQUIRE(PreciousBlock(state, Params(), tipB));
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Tip(), tipB);
    }
    {
        CValidationState state;
        BOOST_REQUIRE(PreciousBlock(state, Params(), tipA));
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Tip(), tipA);
    }
}

BOOST_AUTO_TEST_CASE(contextual_header_and_block_rejection_paths)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    uint32_t mintedA = 0;

    // Mine 2 blocks so we have a non-genesis tip.
    MineNextBlock(mnA, mintedA, {}, 1);
    MineNextBlock(mnA, mintedA, {}, 2);

    CBlockIndex* tip = nullptr;
    {
        LOCK(cs_main);
        tip = ::ChainActive().Tip();
    }
    BOOST_REQUIRE(tip != nullptr);

    // 1. Header with nTime <= MTP -> time-too-old
    {
        auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, tip->GetMedianTimePast(), 10);
        CValidationState state;
        BOOST_CHECK(!ProcessNewBlockHeaders({blk->GetBlockHeader()}, state, Params()));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "time-too-old");
    }

    // 2. Header with nTime far in the future -> time-too-new
    {
        const int64_t tooFuture = GetTime() + MAX_FUTURE_BLOCK_TIME + 3600;
        auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, tooFuture, 11);
        CValidationState state;
        BOOST_CHECK(!ProcessNewBlockHeaders({blk->GetBlockHeader()}, state, Params()));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "time-too-new");
    }

    // 3. Header with wrong nBits -> bad-diffbits
    {
        auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, 0, 12);
        blk->nBits ^= 1;
        CValidationState state;
        BOOST_CHECK(!ProcessNewBlockHeaders({blk->GetBlockHeader()}, state, Params()));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-diffbits");
    }

    // 4. Header with incorrect deprecatedHeight when DF12FortCanningMuseumHeight is active -> incorrect-height
    {
        auto& consensus = const_cast<Consensus::Params&>(Params().GetConsensus());
        const int origH = consensus.DF12FortCanningMuseumHeight;
        consensus.DF12FortCanningMuseumHeight = 1;
        auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, 0, 13);
        blk->deprecatedHeight = 999;
        CValidationState state;
        BOOST_CHECK(!ProcessNewBlockHeaders({blk->GetBlockHeader()}, state, Params()));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "incorrect-height");
        consensus.DF12FortCanningMuseumHeight = origH;
    }

    // 5. Header with AscendingBlockTime enabled and nTime <= prev->GetBlockTime() -> time-before-prev
    {
        LOCK(cs_main);
        auto attrs = pcustomcsview->GetAttributes();
        CDataStructureV0 ascKey{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::AscendingBlockTime};
        attrs->SetValue(ascKey, true);
        BOOST_REQUIRE(pcustomcsview->SetVariable(*attrs));
    }
    {
        auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, tip->GetBlockTime(), 14);
        CValidationState state;
        BOOST_CHECK(!ProcessNewBlockHeaders({blk->GetBlockHeader()}, state, Params()));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "time-before-prev");
    }
    {
        LOCK(cs_main);
        auto attrs = pcustomcsview->GetAttributes();
        CDataStructureV0 ascKey{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::AscendingBlockTime};
        attrs->SetValue(ascKey, false);
        BOOST_REQUIRE(pcustomcsview->SetVariable(*attrs));
    }

    // 6. TestBlockValidity: valid block passes; bad BIP34 height, non-final tx, and witness commitment errors fail
    {
        auto validBlk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, 0, 15);
        LOCK(cs_main);
        CValidationState state;
        BOOST_CHECK(TestBlockValidity(state, Params(), *validBlk, tip, /*fCheckMerkleRoot=*/true));
    }

    // 6a. Bad BIP34 coinbase height -> bad-cb-height
    {
        auto& consensus = const_cast<Consensus::Params&>(Params().GetConsensus());
        const int origBip34 = consensus.BIP34Height;
        consensus.BIP34Height = 1;
        auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, 0, 16);
        CMutableTransaction cb(*blk->vtx[0]);
        cb.vin[0].scriptSig = CScript() << 9999 << OP_0;
        blk->vtx[0] = MakeTransactionRef(std::move(cb));
        blk->hashMerkleRoot = BlockMerkleRoot(*blk);
        {
            LOCK(cs_main);
            CValidationState state;
            BOOST_CHECK(!TestBlockValidity(state, Params(), *blk, tip, /*fCheckMerkleRoot=*/true));
            BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-cb-height");
        }
        consensus.BIP34Height = origBip34;
    }

    // 6b. Non-final transaction -> bad-txns-nonfinal
    {
        CMutableTransaction nonFinal;
        nonFinal.nLockTime = 500000;
        nonFinal.vin.emplace_back(COutPoint(uint256S("aa"), 0), CScript() << OP_TRUE, 0);
        nonFinal.vout.emplace_back(1000, CScript() << OP_TRUE);
        auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {nonFinal}, 0, 17);
        LOCK(cs_main);
        CValidationState state;
        BOOST_CHECK(!TestBlockValidity(state, Params(), *blk, tip, /*fCheckMerkleRoot=*/true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-nonfinal");
    }

    // 6c-6e. Witness commitment checks require Segwit active at tip->nHeight + 1
    // (earlier TestChain100Setup suites may have forced -segwitheight=432 in gArgs).
    {
        auto& consensus = const_cast<Consensus::Params&>(Params().GetConsensus());
        const int origSegwitHeight = consensus.SegwitHeight;
        struct SegwitGuard {
            Consensus::Params& c;
            int h;
            ~SegwitGuard() { c.SegwitHeight = h; }
        } segwitGuard{consensus, origSegwitHeight};
        consensus.SegwitHeight = 0;

        // Helper to locate witness commitment output index in coinbase
        auto findWitnessCommitmentIndex = [](const CBlock& blk) -> int {
            int commitPos = -1;
            if (!blk.vtx.empty()) {
                for (size_t o = 0; o < blk.vtx[0]->vout.size(); ++o) {
                    const auto& spk = blk.vtx[0]->vout[o].scriptPubKey;
                    if (spk.size() >= 38 && spk[0] == OP_RETURN && spk[1] == 0x24 && spk[2] == 0xaa &&
                        spk[3] == 0x21 && spk[4] == 0xa9 && spk[5] == 0xed) {
                        commitPos = static_cast<int>(o);
                    }
                }
            }
            return commitPos;
        };

        // 6c. Bad witness nonce size -> bad-witness-nonce-size
        {
            auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, 0, 18);
            CMutableTransaction cb(*blk->vtx[0]);
            cb.vin[0].scriptWitness.stack.clear();
            cb.vin[0].scriptWitness.stack.push_back(std::vector<unsigned char>(16, 0));
            blk->vtx[0] = MakeTransactionRef(std::move(cb));
            blk->hashMerkleRoot = BlockMerkleRoot(*blk);
            LOCK(cs_main);
            CValidationState state;
            BOOST_CHECK(!TestBlockValidity(state, Params(), *blk, tip, /*fCheckMerkleRoot=*/true));
            BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-witness-nonce-size");
        }

        // 6d. Bad witness merkle commitment -> bad-witness-merkle-match
        {
            auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, 0, 19);
            CMutableTransaction cb(*blk->vtx[0]);
            int commitPos = findWitnessCommitmentIndex(*blk);
            BOOST_REQUIRE(commitPos != -1);
            cb.vout[commitPos].scriptPubKey[6] ^= 0xff;
            blk->vtx[0] = MakeTransactionRef(std::move(cb));
            blk->hashMerkleRoot = BlockMerkleRoot(*blk);
            LOCK(cs_main);
            CValidationState state;
            BOOST_CHECK(!TestBlockValidity(state, Params(), *blk, tip, /*fCheckMerkleRoot=*/true));
            BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-witness-merkle-match");
        }

        // 6e. Unexpected witness data without commitment -> unexpected-witness
        {
            auto blk = BuildSignedBlock(tip, mnA, mintedA + 1, {}, 0, 20);
            CMutableTransaction cb(*blk->vtx[0]);
            int commitPos = findWitnessCommitmentIndex(*blk);
            if (commitPos != -1) {
                cb.vout.erase(cb.vout.begin() + commitPos);
            }
            // Keep witness stack on coinbase without commitment output
            cb.vin[0].scriptWitness.stack.assign(1, std::vector<unsigned char>(32, 0));
            blk->vtx[0] = MakeTransactionRef(std::move(cb));
            blk->hashMerkleRoot = BlockMerkleRoot(*blk);
            LOCK(cs_main);
            CValidationState state;
            BOOST_CHECK(!TestBlockValidity(state, Params(), *blk, tip, /*fCheckMerkleRoot=*/true));
            BOOST_CHECK_EQUAL(state.GetRejectReason(), "unexpected-witness");
        }
    }
}

BOOST_AUTO_TEST_CASE(verify_db_disk_io_and_erase_block_data)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    const uint256 mnB = std::next(testMasternodeKeys.begin())->first;
    uint32_t mintedA = 0;
    uint32_t mintedB = 0;

    std::vector<std::shared_ptr<CBlock>> mined;
    for (int i = 0; i < 5; ++i) {
        mined.push_back(MineNextBlock(mnA, mintedA, {}, static_cast<uint32_t>(i + 1)));
    }

    // 1. CVerifyDB across check levels 1..4
    CCoinsView* coinsView = nullptr;
    {
        LOCK(cs_main);
        coinsView = &::ChainstateActive().CoinsTip();
    }
    for (int level = 1; level <= 4; ++level) {
        BOOST_CHECK(CVerifyDB().VerifyDB(Params(), coinsView, level, 5));
    }

    // 2. ReadRawBlockFromDisk (valid position, wrong magic, null position)
    CBlockIndex* tip = nullptr;
    {
        LOCK(cs_main);
        tip = ::ChainActive().Tip();
    }
    BOOST_REQUIRE(tip != nullptr);

    {
        std::vector<uint8_t> raw;
        BOOST_CHECK(ReadRawBlockFromDisk(raw, tip->GetBlockPos(), Params().MessageStart()));
        BOOST_CHECK(!raw.empty());

        CMessageHeader::MessageStartChars badMagic = {0x00, 0x00, 0x00, 0x00};
        std::vector<uint8_t> rawBad;
        BOOST_CHECK(!ReadRawBlockFromDisk(rawBad, tip->GetBlockPos(), badMagic));
        BOOST_CHECK(!ReadRawBlockFromDisk(rawBad, FlatFilePos(), Params().MessageStart()));
    }

    // 3. UndoReadFromDisk on a mined block
    {
        CBlockUndo undo;
        BOOST_CHECK(UndoReadFromDisk(undo, tip));
    }

    // 4. GetTransaction (genesis tx, mined coinbase via block index, unknown tx)
    {
        CTransactionRef txOut;
        uint256 hashBlock;
        const uint256 genTxHash = Params().GenesisBlock().vtx[0]->GetHash();
        BOOST_CHECK(GetTransaction(genTxHash, txOut, Params().GetConsensus(), hashBlock, nullptr));
        BOOST_CHECK_EQUAL(hashBlock, Params().GenesisBlock().GetHash());

        const uint256 cbHash = mined.back()->vtx[0]->GetHash();
        BOOST_CHECK(GetTransaction(cbHash, txOut, Params().GetConsensus(), hashBlock, tip));
        BOOST_CHECK_EQUAL(hashBlock, tip->GetBlockHash());
        BOOST_CHECK_EQUAL(txOut->GetHash(), cbHash);

        BOOST_CHECK(!GetTransaction(uint256S("deadbeef"), txOut, Params().GetConsensus(), hashBlock, tip));
    }

    // 5. FlushStateToDisk across modes
    {
        LOCK(cs_main);
        CValidationState state;
        BOOST_CHECK(::ChainstateActive().FlushStateToDisk(Params(), state, FlushStateMode::IF_NEEDED));
        BOOST_CHECK(::ChainstateActive().FlushStateToDisk(Params(), state, FlushStateMode::PERIODIC));
        BOOST_CHECK(::ChainstateActive().FlushStateToDisk(Params(), state, FlushStateMode::ALWAYS));
    }

    // 6. RewindBlockIndex on a clean active chain + side-branch block
    const CBlockIndex* base = nullptr;
    {
        LOCK(cs_main);
        base = ::ChainActive()[2];
    }
    auto sideBlock = BuildSignedBlock(base, mnB, ++mintedB, {}, 0, 777);
    BOOST_REQUIRE(ProcessNewBlock(Params(), sideBlock, /*fForceProcessing=*/true, nullptr));
    BOOST_CHECK(RewindBlockIndex(Params()));
    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), 5);
    }
}

BOOST_AUTO_TEST_CASE(load_external_block_file_in_and_out_of_order)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    uint32_t mintedA = 0;

    // Mine 1 block to establish base tip.
    MineNextBlock(mnA, mintedA, {}, 1);

    // Build 3 blocks off-chain (b1 -> b2 -> b3) by chaining headers without submitting them yet.
    const CBlockIndex* tip = nullptr;
    {
        LOCK(cs_main);
        tip = ::ChainActive().Tip();
    }
    auto b1 = BuildSignedBlock(tip, mnA, ++mintedA, {}, 0, 101);
    CBlockIndex idx1(*b1);
    idx1.pprev = const_cast<CBlockIndex*>(tip);
    idx1.nHeight = tip->nHeight + 1;
    uint256 h1 = b1->GetHash();
    idx1.phashBlock = &h1;

    auto b2 = BuildSignedBlock(&idx1, mnA, ++mintedA, {}, 0, 102);
    CBlockIndex idx2(*b2);
    idx2.pprev = &idx1;
    idx2.nHeight = idx1.nHeight + 1;
    uint256 h2 = b2->GetHash();
    idx2.phashBlock = &h2;

    auto b3 = BuildSignedBlock(&idx2, mnA, ++mintedA, {}, 0, 103);

    // Serialize into a temporary FILE* with:
    // - garbage prefix bytes + bad-size header (exercises scanner skip branches)
    // - b2 before b1 (exercises out-of-order parent buffering), then b1, then b3
    FILE* fp = std::tmpfile();
    BOOST_REQUIRE(fp != nullptr);

    auto writeBlockRecord = [&](const CBlock& blk) {
        CDataStream ss(SER_DISK, CLIENT_VERSION);
        ss << blk;
        const unsigned int sz = static_cast<unsigned int>(ss.size());
        BOOST_REQUIRE_EQUAL(std::fwrite(Params().MessageStart(), 1, CMessageHeader::MESSAGE_START_SIZE, fp),
                            CMessageHeader::MESSAGE_START_SIZE);
        BOOST_REQUIRE_EQUAL(std::fwrite(&sz, sizeof(sz), 1, fp), 1u);
        BOOST_REQUIRE_EQUAL(std::fwrite(ss.data(), 1, ss.size(), fp), ss.size());
    };

    // Write garbage + invalid small size record
    const unsigned char junk[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    BOOST_REQUIRE_EQUAL(std::fwrite(junk, 1, sizeof(junk), fp), sizeof(junk));
    const unsigned int tinySize = 10;
    BOOST_REQUIRE_EQUAL(std::fwrite(Params().MessageStart(), 1, CMessageHeader::MESSAGE_START_SIZE, fp),
                        CMessageHeader::MESSAGE_START_SIZE);
    BOOST_REQUIRE_EQUAL(std::fwrite(&tinySize, sizeof(tinySize), 1, fp), 1u);

    // Write b2 (out of order -> skipped when dbp==nullptr), then b1, b2, b3 in order
    writeBlockRecord(*b2);
    writeBlockRecord(*b1);
    writeBlockRecord(*b2);
    writeBlockRecord(*b3);
    std::rewind(fp);

    // LoadExternalBlockFile takes ownership of fp and closes it.
    LoadExternalBlockFile(Params(), fp);

    {
        CValidationState state;
        BOOST_REQUIRE(ActivateBestChain(state, Params()));
        BOOST_CHECK(state.IsValid());
    }

    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), 4);
        BOOST_CHECK_EQUAL(::ChainActive().Tip()->GetBlockHash(), b3->GetHash());
    }
}

BOOST_AUTO_TEST_CASE(enforce_mn_version_gate_rewind_and_fork_invalidation)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    const uint256 mnB = std::next(testMasternodeKeys.begin())->first;
    uint32_t mintedA = 0;
    uint32_t mintedB = 0;

    // Mine 4 real blocks on regtest (with real block/undo data on disk).
    for (int i = 0; i < 4; ++i) {
        MineNextBlock(mnA, mintedA, {}, static_cast<uint32_t>(i + 1));
    }

    // Also mine a non-active side-branch block at height 3 off height 2.
    const CBlockIndex* block2 = nullptr;
    {
        LOCK(cs_main);
        block2 = ::ChainActive()[2];
    }
    auto sideBlk = BuildSignedBlock(block2, mnB, ++mintedB, {}, 0, 500);
    BOOST_REQUIRE(ProcessNewBlock(Params(), sideBlk, /*fForceProcessing=*/true, nullptr));

    auto& consensus = const_cast<Consensus::Params&>(Params().GetConsensus());
    const int origGateHeight = consensus.nMNVersionGateHeight;
    const int64_t origGateMinTime = consensus.nMNVersionGateMinTime;
    struct Guard {
        Consensus::Params& c;
        int h;
        int64_t t;
        ~Guard() {
            c.nMNVersionGateHeight = h;
            c.nMNVersionGateMinTime = t;
        }
    } guard{consensus, origGateHeight, origGateMinTime};

    // Activate version gate at height 3; all existing blocks lack VERSION_BIT_BALANCE_OVERFLOW.
    consensus.nMNVersionGateHeight = 3;
    consensus.nMNVersionGateMinTime = 0;

    CValidationState state;
    int nRewound = -1;
    BOOST_REQUIRE(EnforceMNVersionGate(state, Params(), /*fAllowRewind=*/true, nRewound));
    BOOST_CHECK(state.IsValid());
    BOOST_CHECK_EQUAL(nRewound, 2);

    {
        LOCK(cs_main);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), 2);
        const CBlockIndex* sideIdx = LookupBlockIndex(sideBlk->GetHash());
        BOOST_REQUIRE(sideIdx != nullptr);
        BOOST_CHECK(!sideIdx->IsValid());
    }

    // Running EnforceMNVersionGate again when active chain is clean should be a no-op (nRewound == 0).
    {
        CValidationState state2;
        int nRewound2 = -1;
        BOOST_REQUIRE(EnforceMNVersionGate(state2, Params(), /*fAllowRewind=*/true, nRewound2));
        BOOST_CHECK_EQUAL(nRewound2, 0);
    }
}

BOOST_FIXTURE_TEST_CASE(reorg_with_mempool_tx_and_input_checks, TestChain100Setup)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    const uint256 mnB = std::next(testMasternodeKeys.begin())->first;

    // Build a valid transaction spending matured coinbase #0.
    CMutableTransaction spendTx;
    spendTx.nVersion = 2;
    spendTx.vin.emplace_back(COutPoint(m_coinbase_txns[0]->GetHash(), 0), CScript(), 0);
    spendTx.vout.emplace_back(m_coinbase_txns[0]->vout[0].nValue - 10000,
                              CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG);

    const int nHashType = SIGHASH_ALL | SIGHASH_FORKID;
    std::vector<unsigned char> vchSig;
    uint256 sigHash = SignatureHash(m_coinbase_txns[0]->vout[0].scriptPubKey,
                                    spendTx,
                                    0,
                                    nHashType,
                                    m_coinbase_txns[0]->vout[0].nValue,
                                    SigVersion::BASE);
    BOOST_REQUIRE(coinbaseKey.Sign(sigHash, vchSig));
    vchSig.push_back(static_cast<unsigned char>(nHashType));
    spendTx.vin[0].scriptSig << vchSig;

    CTransactionRef txRef = MakeTransactionRef(spendTx);

    // 1. CheckFinalTx, CheckSequenceLocks, and CheckInputs on the valid tx
    {
        LOCK2(cs_main, ::mempool.cs);
        BOOST_CHECK(CheckFinalTx(*txRef));
        LockPoints lp;
        BOOST_CHECK(CheckSequenceLocks(::mempool, *txRef, STANDARD_LOCKTIME_VERIFY_FLAGS, &lp, false));

        const unsigned int verifyFlags = STANDARD_SCRIPT_VERIFY_FLAGS | SCRIPT_VERIFY_DF25_FORKID;
        CValidationState state;
        PrecomputedTransactionData txdata(*txRef);
        BOOST_CHECK(CheckInputs(*txRef, state, ::ChainstateActive().CoinsTip(), /*fScriptChecks=*/true,
                                verifyFlags, /*cacheSigStore=*/false, /*cacheFullScriptStore=*/false,
                                txdata));

        // Corrupt signature -> CheckInputs fails
        CMutableTransaction badSpend(spendTx);
        badSpend.vin[0].scriptSig = CScript() << OP_0;
        CTransaction badTx(badSpend);
        CValidationState badState;
        PrecomputedTransactionData badTxdata(badTx);
        BOOST_CHECK(!CheckInputs(badTx, badState, ::ChainstateActive().CoinsTip(), /*fScriptChecks=*/true,
                                 verifyFlags, false, false, badTxdata));
    }

    // 2. Accept tx into mempool
    {
        LOCK(cs_main);
        CValidationState state;
        bool missingInputs = false;
        BOOST_REQUIRE_MESSAGE(
            AcceptToMemoryPool(::mempool, state, txRef, &missingInputs, nullptr, /*bypass_limits=*/true, 0),
            state.GetRejectReason() + ": " + state.GetDebugMessage());
        BOOST_CHECK(!missingInputs);
        BOOST_CHECK(::mempool.exists(txRef->GetHash()));
    }

    const CBlockIndex* forkBase = nullptr;
    {
        LOCK(cs_main);
        forkBase = ::ChainActive().Tip();
    }

    // 3. Mine spendTx into block A1 -> tx is removed from mempool.
    CreateAndProcessBlock({spendTx}, CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG, mnA);
    {
        LOCK(::mempool.cs);
        BOOST_CHECK(!::mempool.exists(txRef->GetHash()));
    }

    // 4. Build a 2-block empty fork B1 -> B2 off forkBase -> reorgs away A1 and returns spendTx to mempool!
    uint32_t mintedB = 0;
    auto b1 = BuildSignedBlock(forkBase, mnB, ++mintedB, {}, 0, 301);
    BOOST_REQUIRE(ProcessNewBlock(Params(), b1, /*fForceProcessing=*/true, nullptr));
    const CBlockIndex* idxB1 = nullptr;
    {
        LOCK(cs_main);
        idxB1 = LookupBlockIndex(b1->GetHash());
    }
    auto b2 = BuildSignedBlock(idxB1, mnB, ++mintedB, {}, 0, 302);
    BOOST_REQUIRE(ProcessNewBlock(Params(), b2, /*fForceProcessing=*/true, nullptr));

    {
        LOCK2(cs_main, ::mempool.cs);
        BOOST_CHECK_EQUAL(::ChainActive().Tip()->GetBlockHash(), b2->GetHash());
        BOOST_CHECK(::mempool.exists(txRef->GetHash()));
    }
}

BOOST_FIXTURE_TEST_CASE(reload_block_index_prune_manual_and_replay_blocks, TestChain100Setup)
{
    const uint256 origTipHash = []() {
        LOCK(cs_main);
        return ::ChainActive().Tip()->GetBlockHash();
    }();
    const int origHeight = []() {
        LOCK(cs_main);
        return ::ChainActive().Height();
    }();
    BOOST_REQUIRE_GE(origHeight, 100);

    // 1. Exercise PruneBlockFilesManual (FindFilesToPruneManual + FlushStateToDisk).
    {
        const bool prevPruneMode = fPruneMode;
        fPruneMode = true;
        try {
            // Prune up to height 10; active tip and recent blocks remain intact.
            PruneBlockFilesManual(10);
            PruneBlockFilesManual(origHeight);
        } catch (...) {
            fPruneMode = prevPruneMode;
            throw;
        }
        fPruneMode = prevPruneMode;
    }

    // 2. Flush state, UnloadBlockIndex, reload via LoadBlockIndex + ReplayBlocks + LoadChainTip.
    {
        LOCK(cs_main);
        CValidationState flushState;
        BOOST_REQUIRE(::ChainstateActive().FlushStateToDisk(Params(), flushState, FlushStateMode::ALWAYS));
        UnloadBlockIndex();
        BOOST_REQUIRE(LoadBlockIndex(Params()));
        BOOST_CHECK(LookupBlockIndex(origTipHash) != nullptr);
        BOOST_REQUIRE(ReplayBlocks(Params(), &::ChainstateActive().CoinsDB(), pcustomcsview.get()));
        BOOST_REQUIRE(LoadChainTip(Params()));
    }

    CValidationState activateState;
    BOOST_REQUIRE(ActivateBestChain(activateState, Params()));
    {
        LOCK(cs_main);
        BOOST_REQUIRE(::ChainActive().Tip() != nullptr);
        BOOST_CHECK_EQUAL(::ChainActive().Tip()->GetBlockHash(), origTipHash);
        BOOST_CHECK_EQUAL(::ChainActive().Height(), origHeight);
    }
}

BOOST_FIXTURE_TEST_CASE(fork_warning_conditions_on_large_fork, TestChain100Setup)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    const uint256 mnB = std::next(testMasternodeKeys.begin())->first;

    // Ensure the chain tip is recent relative to mocktime so IsInitialBlockDownload() is false.
    const int64_t tipTime = []() {
        LOCK(cs_main);
        return ::ChainActive().Tip()->GetBlockTime();
    }();
    SetMockTime(tipTime + 60);

    // Mine 1 block on main chain to clear IBD latch.
    CreateAndProcessBlock({}, CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG, mnA);
    BOOST_REQUIRE(!::ChainstateActive().IsInitialBlockDownload());

    const CBlockIndex* forkBase = nullptr;
    {
        LOCK(cs_main);
        forkBase = ::ChainActive().Tip();
    }

    // Build a 10-block fork on mnA (main chain) and an 8-block competing fork on mnB
    // (exceeds the 6-block CheckForkWarningConditionsOnNewFork threshold).
    uint32_t mintedA = 0;
    uint32_t mintedB = 0;
    const CBlockIndex* tipA = forkBase;
    for (int i = 0; i < 10; ++i) {
        auto blk = BuildSignedBlock(tipA, mnA, ++mintedA, {}, 0, 500 + i);
        BOOST_REQUIRE(ProcessNewBlock(Params(), blk, /*fForceProcessing=*/true, nullptr));
        LOCK(cs_main);
        tipA = LookupBlockIndex(blk->GetHash());
        BOOST_REQUIRE(tipA != nullptr);
    }

    const CBlockIndex* tipB = forkBase;
    for (int i = 0; i < 8; ++i) {
        auto blk = BuildSignedBlock(tipB, mnB, ++mintedB, {}, 0, 700 + i);
        BOOST_REQUIRE(ProcessNewBlock(Params(), blk, /*fForceProcessing=*/true, nullptr));
        LOCK(cs_main);
        tipB = LookupBlockIndex(blk->GetHash());
        BOOST_REQUIRE(tipB != nullptr);
    }

    {
        LOCK(cs_main);
        // Active tip stays on the longer 10-block branch A.
        BOOST_CHECK_EQUAL(::ChainActive().Tip()->GetBlockHash(), tipA->GetBlockHash());
    }

    SetMockTime(0);
}

BOOST_FIXTURE_TEST_CASE(flush_state_to_disk_triggers_on_custom_payload_size, TestChain100Setup)
{
    const uint256 mnA = testMasternodeKeys.begin()->first;
    const size_t savedCustomMem = nCustomMemUsage;

    // Mine a fresh block so there is dirty block-index state and a non-null best block.
    CreateAndProcessBlock({}, CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG, mnA);

    const CBlockIndex* tip = nullptr;
    {
        LOCK(cs_main);
        tip = ::ChainActive().Tip();
    }
    BOOST_REQUIRE(tip != nullptr);

    // Lower nCustomMemUsage so a single 512 KiB payload exceeds memoryCacheSizeMax (even outside IBD, where cap is 2x).
    nCustomMemUsage = 128 * 1024;
    const TBytes bigKey = {'Z', 't', 'e', 's', 't', '_', 'u', 'n', 'd', 'o'};
    const TBytes bigVal(512 * 1024, 0x5A);

    {
        LOCK(cs_main);
        BOOST_REQUIRE(pcustomcsview != nullptr);
        BOOST_REQUIRE(pcustomcsDB != nullptr);
        BOOST_REQUIRE(pcustomcsview->GetStorage().Write(bigKey, bigVal));
        BOOST_CHECK_GT(pcustomcsview->SizeEstimate(), nCustomMemUsage << 1);

        CValidationState state;
        BOOST_REQUIRE(::ChainstateActive().FlushStateToDisk(Params(), state, FlushStateMode::IF_NEEDED));

        // Custom state and coinstate were both flushed, and the payload is persisted in pcustomcsDB.
        BOOST_CHECK_EQUAL(pcustomcsview->SizeEstimate(), 0U);
        BOOST_CHECK_EQUAL(pcustomcsDB->SizeEstimate(), 0U);
        BOOST_CHECK_EQUAL(::ChainstateActive().CoinsTip().GetCacheSize(), 0U);

        TBytes persisted;
        BOOST_CHECK(pcustomcsDB->Read(bigKey, persisted));
        BOOST_CHECK(persisted == bigVal);

        // Block index metadata for the mined tip was flushed to pblocktree before chainstate/custom state.
        CDiskBlockIndex diskIndex;
        BOOST_CHECK(pblocktree->Read(std::make_pair('b', tip->GetBlockHash()), diskIndex));
        BOOST_CHECK_EQUAL(diskIndex.GetBlockHash(), tip->GetBlockHash());
    }

    nCustomMemUsage = savedCustomMem;
}

BOOST_AUTO_TEST_SUITE_END()
