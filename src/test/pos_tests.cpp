#include <chainparams.h>
#include <consensus/merkle.h>
#include <dfi/masternodes.h>
#include <miner.h>
#include <net.h>
#include <pos.h>
#include <pos_kernel.h>
#include <script/signingprovider.h>
#include <validation.h>

#include <test/setup_common.h>

#include <boost/test/unit_test.hpp>

static const std::vector<unsigned char> V_OP_TRUE{OP_TRUE};

struct CConnmanTest : public CConnman {
    using CConnman::CConnman;
    void AddNode(CNode &node) {
        LOCK(cs_vNodes);
        vNodes.push_back(&node);
    }
    void ClearNodes() {
        LOCK(cs_vNodes);
        vNodes.clear();
    }
};

struct RegtestingSetup : public TestingSetup {
    RegtestingSetup() : TestingSetup(CBaseChainParams::REGTEST) {}
};
BOOST_FIXTURE_TEST_SUITE(pos_tests, RegtestingSetup)

std::shared_ptr<CBlock> Block( const uint256& prev_hash, const uint64_t& height, const uint64_t& mintedBlocks)
{
    CScript pubKey = CScript() << OP_TRUE;

    auto res = BlockAssembler(Params()).CreateNewBlock(pubKey);
    auto& ptemplate = *res;
    auto pblock = std::make_shared<CBlock>(ptemplate->block);
    pblock->hashPrevBlock = prev_hash;
    pblock->mintedBlocks = mintedBlocks;
    pblock->deprecatedHeight = height;

    return pblock;
}

std::shared_ptr<CBlock> FinalizeBlock(std::shared_ptr<CBlock> pblock, const uint256& masternodeID, const CKey& minterKey, const uint256& prevStakeModifier)
{
    static uint64_t time = Params().GenesisBlock().nTime;
    pblock->stakeModifier = pos::ComputeStakeModifier(prevStakeModifier, minterKey.GetPubKey().GetID());
    pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);
    pblock->nTime = time + 10;
    BOOST_CHECK(!pos::SignPosBlock(pblock, minterKey));
    return pblock;
}

BOOST_AUTO_TEST_CASE(calc_kernel)
{
    uint256 stakeModifier = uint256S("1234567890abcdef1234567890abcdef1234567890abcdef1234567890abcdef");
    uint256 mnID = uint256S("fedcba0987654321fedcba0987654321fedcba0987654321fedcba0987654321");
    int64_t coinstakeTime = 10000000;
    BOOST_CHECK(uint256S("2a30e655ae8018566092750052a01bdef3ad8e1951beb87a9d503e1bcfe4bd2a") ==
                pos::CalcKernelHash(stakeModifier, 1, coinstakeTime, mnID));

    uint32_t target = 0x1effffff;
    CheckContextState ctxState{0};
    BOOST_CHECK(pos::CheckKernelHash(stakeModifier, target, 1, coinstakeTime, 0, mnID, Params().GetConsensus(), 0, ctxState));

    uint32_t unattainableTarget = 0x00ffffff;
    BOOST_CHECK(!pos::CheckKernelHash(stakeModifier, unattainableTarget, 1, coinstakeTime, 0, mnID, Params().GetConsensus(), 0, ctxState));

//    CKey key;
//    key.MakeNewKey(true); // Need to use compressed keys in segwit or the signing will fail
//    FillableSigningProvider keystore;
//    BOOST_CHECK(keystore.AddKeyPair(key, key.GetPubKey()));
//    CKeyID keyID = key.GetPubKey().GetID();
//
//    uint256 prevStakeModifier = uint256S("fedcba0987654321fedcba0987654321fedcba0987654321fedcba0987654321");
//    CDataStream ss(SER_GETHASH, 0);
//    ss << prevStakeModifier << keyID;
//    uint256 targetStakeModifier = Hash(ss.begin(), ss.end());
//
//    BOOST_CHECK(pos::ComputeStakeModifier(prevStakeModifier, keyID) == targetStakeModifier);
}

BOOST_AUTO_TEST_CASE(check_stake_modifier)
{
    uint256 masternodeID = testMasternodeKeys.begin()->first;
    auto pos = testMasternodeKeys.find(masternodeID);
    BOOST_CHECK(pos != testMasternodeKeys.end());
    CKey minterKey = pos->second.operatorKey;

    uint256 prev_hash = uint256S("1234567890abcdef1234567890abcdef1234567890abcdef1234567890abcdef");
    uint64_t height = 1;
    uint64_t mintedBlocks = 1;
    std::shared_ptr<CBlock> block = Block(prev_hash, height, mintedBlocks);
    BOOST_CHECK(!pos::CheckStakeModifier(::ChainActive().Tip(), *(CBlockHeader*)block.get()));

    uint256 prevStakeModifier = Params().GenesisBlock().stakeModifier;
    block->stakeModifier = pos::ComputeStakeModifier(prevStakeModifier, minterKey.GetPubKey().GetID());
    BOOST_CHECK(!pos::CheckStakeModifier(::ChainActive().Tip(), *(CBlockHeader*)block.get()));

    std::shared_ptr<CBlock> correctBlock = FinalizeBlock(
        Block(Params().GenesisBlock().GetHash(), height, mintedBlocks),
        masternodeID,
        minterKey,
        prevStakeModifier);
    BOOST_CHECK(pos::CheckStakeModifier(::ChainActive().Tip(), *(CBlockHeader*)correctBlock.get()));

    correctBlock->SetNull();
    correctBlock->hashPrevBlock = prev_hash;
    BOOST_CHECK(!pos::CheckStakeModifier(::ChainActive().Tip(), *(CBlockHeader*)correctBlock.get()));
}

BOOST_AUTO_TEST_CASE(check_header_signature)
{
    uint256 masternodeID = testMasternodeKeys.begin()->first;
    auto pos = testMasternodeKeys.find(masternodeID);
    BOOST_CHECK(pos != testMasternodeKeys.end());
    CKey minterKey = pos->second.operatorKey;

    BOOST_CHECK(pos::CheckHeaderSignature((CBlockHeader)Params().GenesisBlock()));

    uint256 prev_hash = uint256S("1234567890abcdef1234567890abcdef1234567890abcdef1234567890abcdef");
    uint64_t height = 1;
    uint64_t mintedBlocks = 1;
    std::shared_ptr<CBlock> block = Block(prev_hash, height, mintedBlocks);

    BOOST_CHECK(!pos::CheckHeaderSignature(*(CBlockHeader*)block.get()));

    FinalizeBlock(
        block,
        masternodeID,
        minterKey,
        prev_hash);

    BOOST_CHECK(pos::CheckHeaderSignature(*(CBlockHeader*)block.get()));

//    block->sig[0] = 0xff;
//    block->sig[1] = 0xff;
//    BOOST_CHECK(!pos::CheckHeaderSignature(*(CBlockHeader*)block.get()));
}

BOOST_AUTO_TEST_CASE(contextual_check_pos)
{
    uint256 masternodeID = testMasternodeKeys.begin()->first;
    auto pos = testMasternodeKeys.find(masternodeID);
    BOOST_CHECK(pos != testMasternodeKeys.end());
    CKey minterKey = pos->second.operatorKey;
    CheckContextState ctxState;

    BOOST_CHECK(pos::ContextualCheckProofOfStake((CBlockHeader)Params().GenesisBlock(), Params().GetConsensus(), pcustomcsview.get(), ctxState, 0));

//    uint256 prev_hash = uint256S("1234567890abcdef1234567890abcdef1234567890abcdef1234567890abcdef");
    uint64_t height = 0;
    uint64_t mintedBlocks = 1;
    std::shared_ptr<CBlock> block = Block(Params().GenesisBlock().GetHash(), height, mintedBlocks);

    BOOST_CHECK(!pos::ContextualCheckProofOfStake(*(CBlockHeader*)block.get(), Params().GetConsensus(), pcustomcsview.get(), ctxState, 0));

    // Failure against a height of 1
    BOOST_CHECK(!pos::ContextualCheckProofOfStake(*(CBlockHeader*)block.get(), Params().GetConsensus(), pcustomcsview.get(), ctxState, 1));
}

BOOST_AUTO_TEST_CASE(sign_pos_block)
{
    uint256 masternodeID = testMasternodeKeys.begin()->first;
    auto pos = testMasternodeKeys.find(masternodeID);
    BOOST_CHECK(pos != testMasternodeKeys.end());
    CKey minterKey = pos->second.operatorKey;

    uint256 prev_hash = uint256S("1234567890abcdef1234567890abcdef1234567890abcdef1234567890abcdef");
    uint64_t height = 1;
    uint64_t mintedBlocks = 1;
    std::shared_ptr<CBlock> block = Block(prev_hash, height, mintedBlocks);

    block->stakeModifier = pos::ComputeStakeModifier(prev_hash, minterKey.GetPubKey().GetID());

    block->hashMerkleRoot = BlockMerkleRoot(*block);

    BOOST_CHECK(pos::SignPosBlock(block, CKey()) == std::string{"Block signing error"});
    BOOST_CHECK(!pos::SignPosBlock(block, minterKey));
    BOOST_CHECK_THROW(pos::SignPosBlock(block, minterKey), std::logic_error);

    BOOST_CHECK(!pos::CheckProofOfStake(*(CBlockHeader*)block.get(), ::ChainActive().Tip(), Params().GetConsensus(), pcustomcsview.get()));
}

BOOST_AUTO_TEST_CASE(staker_init_waits_when_headers_ahead_of_blocks)
{
    auto &consensus = const_cast<Consensus::Params &>(Params().GetConsensus());
    const bool origAllowWithoutPeers = consensus.pos.allowMintingWithoutPeers;
    const int64_t origMaxTipAge = nMaxTipAge;
    CBlockIndex *const origBestHeader = pindexBestHeader;
    std::unique_ptr<CConnman> origConnman = std::move(g_connman);

    auto testConnman = std::make_unique<CConnmanTest>(0x1337, 0x1337);
    in_addr loopbackAddr{};
    loopbackAddr.s_addr = 0x0100007f;
    CAddress dummyAddr(CService(loopbackAddr, 8555), NODE_NETWORK);
    CNode dummyNode(0, NODE_NETWORK, 0, INVALID_SOCKET, dummyAddr, 0, 0, CAddress(), 0, "");
    testConnman->AddNode(dummyNode);
    CConnmanTest *connmanPtr = testConnman.get();
    g_connman = std::move(testConnman);

    struct RestoreGuard {
        Consensus::Params &c;
        bool allowWithoutPeers;
        int64_t maxTipAge;
        CBlockIndex *bestHeader;
        CConnmanTest *testConn;
        std::unique_ptr<CConnman> savedConnman;
        ~RestoreGuard() {
            c.pos.allowMintingWithoutPeers = allowWithoutPeers;
            nMaxTipAge = maxTipAge;
            pindexBestHeader = bestHeader;
            testConn->ClearNodes();
            g_connman = std::move(savedConnman);
        }
    } guard{consensus, origAllowWithoutPeers, origMaxTipAge, origBestHeader, connmanPtr, std::move(origConnman)};

    consensus.pos.allowMintingWithoutPeers = false;
    // Ensure IsInitialBlockDownload() returns false for the test tip.
    nMaxTipAge = std::numeric_limits<int64_t>::max();
    BOOST_REQUIRE(!::ChainstateActive().IsInitialBlockDownload());

    CBlockIndex *tip = ::ChainActive().Tip();
    BOOST_REQUIRE(tip != nullptr);

    CBlockIndex aheadHeader;
    aheadHeader.nHeight = tip->nHeight + 5;

    pos::Staker staker;

    // 1. headers > blocks: staker must wait instead of staking on stale height.
    pindexBestHeader = &aheadHeader;
    BOOST_CHECK(staker.init(Params()) == pos::Staker::Status::initWaiting);

    // 2. headers == blocks: staker is ready.
    pindexBestHeader = tip;
    BOOST_CHECK(staker.init(Params()) == pos::Staker::Status::stakeReady);

    // 3. No best header recorded yet: staker is ready.
    pindexBestHeader = nullptr;
    BOOST_CHECK(staker.init(Params()) == pos::Staker::Status::stakeReady);
}

BOOST_AUTO_TEST_SUITE_END()
