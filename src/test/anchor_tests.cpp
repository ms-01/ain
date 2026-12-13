#include <chain.h>
#include <chainparams.h>
#include <dfi/anchors.h>
#include <dfi/masternodes.h>
#include <spv/bitcoin/BRTransaction.h>
#include <spv/spv_wrapper.h>
#include <spv/support/BRAddress.h>
#include <validation.h>

#include <test/setup_common.h>

#include <boost/test/unit_test.hpp>


struct SpvTestingSetup : public TestingSetup {
    SpvTestingSetup()
        : TestingSetup(CBaseChainParams::MAIN)
    {
        spv::pspv = std::make_unique<spv::CFakeSpvWrapper>();
    }
    ~SpvTestingSetup()
    {
        spv::pspv->Disconnect();
        spv::pspv.reset();
    }
};

// Generate keys and populate team
void createTeams(std::vector<CKey>& signers, CAnchorData::CTeam& team) {
    for (int i{0}; i < 5; ++i) {
        CKey key;
        key.MakeNewKey(true);
        signers.push_back(key);
        team.insert(key.GetPubKey().GetID());
    }
}

CKeyID MakeEmbeddedTeamKey(uint64_t creationHeight, const uint256& blockHash) {
    CKeyID keyData;
    const size_t markerSize = spv::BtcAnchorMarker.size();
    const size_t prefixLength = keyData.size() - markerSize - sizeof(uint64_t);
    auto* ptr = keyData.begin();
    std::memcpy(ptr, spv::BtcAnchorMarker.data(), markerSize);
    std::memcpy(ptr + markerSize, &creationHeight, sizeof(uint64_t));
    std::memcpy(ptr + markerSize + sizeof(uint64_t), blockHash.begin(), prefixLength);
    return keyData;
}

BOOST_FIXTURE_TEST_SUITE(anchor_tests, SpvTestingSetup)

BOOST_AUTO_TEST_CASE(anchor_order_logic)
{
    CAnchorIndex::AnchorRec anchorOne;
    CAnchorIndex::AnchorRec anchorTwo;

    anchorOne.btcHeight = 100;
    anchorTwo.btcHeight = 200;

    // Lowest Bitcoin height wins
    BOOST_CHECK(spv::PendingOrder(anchorOne, anchorTwo) == true);
    BOOST_CHECK(spv::PendingOrder(anchorTwo, anchorOne) == false);

    anchorOne.btcHeight = anchorTwo.btcHeight;
    anchorOne.anchor.height = 100;
    anchorTwo.anchor.height = 200;

    // Heighest DeFi height wins
    BOOST_CHECK(spv::PendingOrder(anchorOne, anchorTwo) == false);
    BOOST_CHECK(spv::PendingOrder(anchorTwo, anchorOne) == true);
    BOOST_CHECK(BestOfTwo(&anchorOne, &anchorTwo)->anchor.height == 200);
    BOOST_CHECK(BestOfTwo(&anchorTwo, &anchorOne)->anchor.height == 200);

    anchorOne.anchor.height = anchorTwo.anchor.height;
    anchorOne.txHash = uint256S("12ca5ac2b666478bbbdfc0e0b328552a8cd83aa1b3fbb822560ab8cbf72be893");
    anchorTwo.txHash = uint256S("852bb89808af5a5487d4afed23b4ec3c4186ec8101ff9e7c73a038c9a2c436d9");

    // Lowest hash wins
    BOOST_CHECK(spv::PendingOrder(anchorOne, anchorTwo) == true);
    BOOST_CHECK(spv::PendingOrder(anchorTwo, anchorOne) == false);
    BOOST_CHECK(BestOfTwo(&anchorOne, &anchorTwo)->txHash == uint256S("12ca5ac2b666478bbbdfc0e0b328552a8cd83aa1b3fbb822560ab8cbf72be893"));
    BOOST_CHECK(BestOfTwo(&anchorTwo, &anchorOne)->txHash == uint256S("12ca5ac2b666478bbbdfc0e0b328552a8cd83aa1b3fbb822560ab8cbf72be893"));

    // Test new anchor ordering logic with randomised hashes
    anchorOne.anchor.height = 10000000;
    anchorTwo.anchor.height = 10000000;

    anchorOne.txHash = uint256S("12ca5ac2b666478bbbdfc0e0b328552a8cd83aa1b3fbb822560ab8cbf72be893"); // 5cfe6594dad4efe238e5c7903ba5afa4c3f92ee81282a43e7ba5919f4cebd210
    anchorTwo.txHash = uint256S("852bb89808af5a5487d4afed23b4ec3c4186ec8101ff9e7c73a038c9a2c436d9"); // 1af2609c24bcbe59af8ffb921129454e12f7aef07da3c3c0fead97711469045a

    BOOST_CHECK(spv::PendingOrder(anchorOne, anchorTwo) == true);
    BOOST_CHECK(spv::PendingOrder(anchorTwo, anchorOne) == false);
    BOOST_CHECK(BestOfTwo(&anchorOne, &anchorTwo)->txHash == uint256S("12ca5ac2b666478bbbdfc0e0b328552a8cd83aa1b3fbb822560ab8cbf72be893"));
    BOOST_CHECK(BestOfTwo(&anchorTwo, &anchorOne)->txHash == uint256S("12ca5ac2b666478bbbdfc0e0b328552a8cd83aa1b3fbb822560ab8cbf72be893"));

    anchorOne.txHash = uint256S("e48106cf7254b73be5d550f2054495b32c4e98f2c2c251697c267ab0a6cb87cf"); // ff8c5aa31428aa787513d1e3451914ed7f8a1b6174e3a572dc5f2a449201240d
    anchorTwo.txHash = uint256S("a5c974e6eca14593bdfd53eaf49c777e4615342370e79705d96b5afd2a016278"); // a06399a5ed47c65452f71174174e9c2696dd3fae83a9d0e89796e195c01b670d

    BOOST_CHECK(spv::PendingOrder(anchorOne, anchorTwo) == true);
    BOOST_CHECK(spv::PendingOrder(anchorTwo, anchorOne) == false);
    BOOST_CHECK(BestOfTwo(&anchorOne, &anchorTwo)->txHash == uint256S("e48106cf7254b73be5d550f2054495b32c4e98f2c2c251697c267ab0a6cb87cf"));
    BOOST_CHECK(BestOfTwo(&anchorTwo, &anchorOne)->txHash == uint256S("e48106cf7254b73be5d550f2054495b32c4e98f2c2c251697c267ab0a6cb87cf"));

    anchorOne.txHash = uint256S("7398ddf9bdabb2c1271b918d3f516fd4573bbead448b4e8a611b7ffd5451777b"); // 9a15e4a213dcd75e035141012e3636c4a46f15ef2ba13ff52357f6121d46901b
    anchorTwo.txHash = uint256S("b2f2ed1fc0b6192b9398b0aef2e79e57d4a473c3e9b2be45e556f7c85e269cbc"); // 699b691491d27aad44fe58d897af97a0e631e6ad27f83408a0d64d933639fd03

    BOOST_CHECK(spv::PendingOrder(anchorOne, anchorTwo) == false);
    BOOST_CHECK(spv::PendingOrder(anchorTwo, anchorOne) == true);
    BOOST_CHECK(BestOfTwo(&anchorOne, &anchorTwo)->txHash == uint256S("b2f2ed1fc0b6192b9398b0aef2e79e57d4a473c3e9b2be45e556f7c85e269cbc"));
    BOOST_CHECK(BestOfTwo(&anchorTwo, &anchorOne)->txHash == uint256S("b2f2ed1fc0b6192b9398b0aef2e79e57d4a473c3e9b2be45e556f7c85e269cbc"));

    anchorOne.txHash = uint256S("3264bb76dc2cdff731733fa33dd530b0058da45606af9824b49b61e1f5ac9d9d"); // f4b83366e8d5650ec7714962b3c6619d737ae43f8b6641b35b4e39ab9605b88f
    anchorTwo.txHash = uint256S("851d8697118d6688b6552cb142a95f461b45e61b9accafa1ef3386b1be0cc2bb"); // c9f467a9e6233f9614d88111b333336a29be9f6d54ac7171fce0f5f58eed04e9

    BOOST_CHECK(spv::PendingOrder(anchorOne, anchorTwo) == true);
    BOOST_CHECK(spv::PendingOrder(anchorTwo, anchorOne) == false);
    BOOST_CHECK(BestOfTwo(&anchorOne, &anchorTwo)->txHash == uint256S("3264bb76dc2cdff731733fa33dd530b0058da45606af9824b49b61e1f5ac9d9d"));
    BOOST_CHECK(BestOfTwo(&anchorTwo, &anchorOne)->txHash == uint256S("3264bb76dc2cdff731733fa33dd530b0058da45606af9824b49b61e1f5ac9d9d"));

    anchorOne.txHash = uint256S("87c638cfe4efa94d8e259978c55a85de101cafaac68c9f6c03b3dc0335016b55"); // af431c6193434919a996fb87aba8790c65f49116f489a7a72e08af02276804ca
    anchorTwo.txHash = uint256S("390a8b3b581e75e13e8eec4fc7fe0b35a382e9fba29d9b42c547e1b6c6785a51"); // 1ecf49be7a49c081245b6df1ba9f7a0463f7da3a33c505145c963be8f741b086

    BOOST_CHECK(spv::PendingOrder(anchorOne, anchorTwo) == false);
    BOOST_CHECK(spv::PendingOrder(anchorTwo, anchorOne) == true);
    BOOST_CHECK(BestOfTwo(&anchorOne, &anchorTwo)->txHash == uint256S("390a8b3b581e75e13e8eec4fc7fe0b35a382e9fba29d9b42c547e1b6c6785a51"));
    BOOST_CHECK(BestOfTwo(&anchorTwo, &anchorOne)->txHash == uint256S("390a8b3b581e75e13e8eec4fc7fe0b35a382e9fba29d9b42c547e1b6c6785a51"));
}

BOOST_AUTO_TEST_CASE(best_anchor_activation_logic)
{
    spv::CFakeSpvWrapper * fspv = static_cast<spv::CFakeSpvWrapper *>(spv::pspv.get());

    LOCK(cs_main);

    auto top = panchors->GetActiveAnchor();
    BOOST_CHECK(top == nullptr);
    CAnchorData::CTeam team0;

    // Stage 1. Same btc height. The very first, no prevs (btc height = 1)
    // create first anchor
    {
        CAnchorAuthMessage auth({uint256(), 15, uint256S("def15"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bc1"), 1, false) == true);
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bc1"), 1, false) == false); // duplicate
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bc1"), 1, true) == true);   // duplicate, overwrite
    }

    // fail to activate - nonconfirmed
    BOOST_CHECK(fspv->GetLastBlockHeight() == 0);
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == false);
    BOOST_CHECK(panchors->GetActiveAnchor() == nullptr);

    fspv->lastBlockHeight = 6; panchors->UpdateLastHeight(fspv->GetLastBlockHeight());

    // confirmed, active
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->btcHeight == 1);
    BOOST_CHECK(top->txHash == uint256S("bc1"));
    BOOST_CHECK(top->anchor.height == 15);
    BOOST_CHECK(top->anchor.previousAnchor == uint256());

    // add at the same btc height, with worse tx hash, but with higher defi height - should be choosen
    {
        CAnchorAuthMessage auth({uint256(), 30, uint256S("def30a"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bd1"), 1) == true);
    }
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->btcHeight == 1);
    BOOST_CHECK(top->txHash == uint256S("bd1"));
    BOOST_CHECK(top->anchor.height == 30);
    BOOST_CHECK(top->anchor.previousAnchor == uint256());

    // add at the same btc height, with same defi height, but with lower txhash - should be choosen
    {
        CAnchorAuthMessage auth({uint256(), 30, uint256S("def30b"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bb1"), 1) == true);
    }
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->btcHeight == 1);
    BOOST_CHECK(top->txHash == uint256S("bb1"));
    BOOST_CHECK(top->anchor.height == 30);
    BOOST_CHECK(top->anchor.previousAnchor == uint256());

    // add at the same btc height, with same defi height, but with higher (worse) txhash - should stay untouched
    {
        CAnchorAuthMessage auth({uint256(), 30, uint256S("def30c"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("be1"), 1) == true);
    }
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == false);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->txHash == uint256S("bb1"));

    // decrease btc height, all anchors should be deactivated
    fspv->lastBlockHeight = 0; panchors->UpdateLastHeight(fspv->GetLastBlockHeight());
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top == nullptr);

    // revert to prev state, activate again
    fspv->lastBlockHeight = 6; panchors->UpdateLastHeight(fspv->GetLastBlockHeight());
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->txHash == uint256S("bb1"));


    // Stage 2. Next btc height (btc height = 2)
    // creating anc with old (wrong, empty) prev
    fspv->lastBlockHeight = 12; panchors->UpdateLastHeight(fspv->GetLastBlockHeight());
    {
        CAnchorAuthMessage auth({uint256(), 45, uint256S("def45a"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bc2"), 2) == true);
    }
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == false);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->txHash == uint256S("bb1"));

    // create anc with correct prev
    {
        CAnchorAuthMessage auth({top->txHash, 45, uint256S("def45b"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bd2"), 2) == true);
    }
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->btcHeight == 2);
    BOOST_CHECK(top->txHash == uint256S("bd2"));
    BOOST_CHECK(top->anchor.height == 45);
    BOOST_CHECK(top->anchor.previousAnchor == uint256S("bb1"));

    // decrease btc height, fall to prev state (we already did that, but with empty top)
    fspv->lastBlockHeight = 6; panchors->UpdateLastHeight(fspv->GetLastBlockHeight());
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->txHash == uint256S("bb1"));

    // advance to btc height = 2 again
    fspv->lastBlockHeight = 12; panchors->UpdateLastHeight(fspv->GetLastBlockHeight());
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->txHash == uint256S("bd2"));

    // and the last - delete (!) parent anc (simulate btc chain reorg, but in more wild way: not the very top block entirely, but one prev tx, bearing tx)
    BOOST_CHECK(panchors->DeleteAnchorByBtcTx(uint256S("bb1")) == true);
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->txHash == uint256S("bd1"));
}

// This test will check for the correct functionality of function CAnchorIndex::GetLatestAnchorUpToDeFiHeight()
BOOST_AUTO_TEST_CASE(Test_GetLatestAnchorUpToDeFiHeight)
{
    //create valid setup
    spv::CFakeSpvWrapper * fspv = static_cast<spv::CFakeSpvWrapper *>(spv::pspv.get());

    LOCK(cs_main);

    auto top = panchors->GetActiveAnchor();
    BOOST_CHECK(top == nullptr);
    CAnchorData::CTeam team0;

    // no anchors yet. call the GetMostLatestAtDeFiHeight() at DeFi height 20
    // should return nullptr
    auto falbackAnchor = panchors->GetLatestAnchorUpToDeFiHeight(20);
    BOOST_CHECK(falbackAnchor == nullptr);

    // add first anchor
    {
        CAnchorAuthMessage auth({uint256(), 15, uint256S("def15"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bc1"), 1, false) == true);
    }

    fspv->lastBlockHeight = 6; panchors->UpdateLastHeight(fspv->GetLastBlockHeight());

    //confirm the top
    BOOST_CHECK(panchors->ActivateBestAnchor(true) == true);
    top = panchors->GetActiveAnchor();
    BOOST_REQUIRE(top != nullptr);
    BOOST_CHECK(top->btcHeight == 1);
    BOOST_CHECK(top->txHash == uint256S("bc1"));
    BOOST_CHECK(top->anchor.height == 15);
    BOOST_CHECK(top->anchor.previousAnchor == uint256());

    //call the GetMostLatestAtDeFiHeight() at DeFi height 20
    falbackAnchor = nullptr;
    falbackAnchor = panchors->GetLatestAnchorUpToDeFiHeight(20);

    //check against the top anchor above.
    BOOST_REQUIRE(falbackAnchor != nullptr);
    BOOST_CHECK(falbackAnchor->btcHeight == top->btcHeight);
    BOOST_CHECK(falbackAnchor->txHash == top->txHash);
    BOOST_CHECK(falbackAnchor->anchor.height == top->anchor.height);
    BOOST_CHECK(falbackAnchor->anchor.previousAnchor == top->anchor.previousAnchor);
    BOOST_CHECK(falbackAnchor->anchor.height < 20);

    //add another anchor at DeFi height 30 and btcHeight 2
    {
        CAnchorAuthMessage auth({uint256(), 30, uint256S("def30"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bc2"), 2, false) == true);
    }
    
    //call the GetMostLatestAtDeFiHeight() at DeFi height 40
    falbackAnchor = nullptr;
    falbackAnchor = panchors->GetLatestAnchorUpToDeFiHeight(40);

    //check against the last inserted anchor which was at DeFi height 30
    BOOST_REQUIRE(falbackAnchor != nullptr);
    BOOST_CHECK(falbackAnchor->btcHeight == 2);
    BOOST_CHECK(falbackAnchor->txHash == uint256S("bc2"));
    BOOST_CHECK(falbackAnchor->anchor.height == 30);
    BOOST_CHECK(falbackAnchor->anchor.height < 40);

    //add another anchor at DeFi height 45 and btcHeight 2 but different btc hash
    {
        CAnchorAuthMessage auth({uint256(), 45, uint256S("def45"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bc3"), 2, false) == true);
    }

    //call the GetMostLatestAtDeFiHeight() at DeFi height 40
    falbackAnchor = nullptr;
    falbackAnchor = panchors->GetLatestAnchorUpToDeFiHeight(40);

    //check against the anchor at DeFi height 30 
    BOOST_REQUIRE(falbackAnchor != nullptr);
    BOOST_CHECK(falbackAnchor->btcHeight == 2);
    BOOST_CHECK(falbackAnchor->txHash == uint256S("bc2"));
    BOOST_CHECK(falbackAnchor->anchor.height == 30);
    BOOST_CHECK(falbackAnchor->anchor.height < 40);

    //add another anchor at DeFi height 45 and btcHeight 2 but different btc hash
    {
        CAnchorAuthMessage auth({uint256(), 45, uint256S("def45"), team0});
        CAnchor anc = CAnchor::Create({ auth }, CTxDestination(PKHash()));
        BOOST_CHECK(panchors->AddAnchor(anc, uint256S("bc4"), 2, false) == true);
    }

    //call the GetMostLatestAtDeFiHeight() at DeFi height 45
    falbackAnchor = nullptr;
    falbackAnchor = panchors->GetLatestAnchorUpToDeFiHeight(45);

    //check against the anchor at DeFi height 30 
    BOOST_REQUIRE(falbackAnchor != nullptr);
    BOOST_CHECK(falbackAnchor->btcHeight == 2);
    BOOST_CHECK(falbackAnchor->txHash == uint256S("bc2"));
    BOOST_CHECK(falbackAnchor->anchor.height == 30);
    BOOST_CHECK(falbackAnchor->anchor.height < 45);
}

// Check order of anchor payment
BOOST_AUTO_TEST_CASE(Test_AnchorConfirmationOrder)
{
    // Team and private keys
    std::vector<CKey> signers;
    CAnchorData::CTeam team;

    createTeams(signers, team);

    // Create confirm data
    CAnchorConfirmData confirm{uint256S(std::string(64, '9')), 0, 0, CKeyID(), 1};
    CAnchorConfirmDataPlus confirmPlus{confirm};

    // Create 16 signed confirms that meet quorum
    const std::string digits = "0123456789ABCDEF";
    for (std::string::size_type j{1}; j <= digits.size(); ++j) {
        // Previous system organised on TX hash. Set lowest hash to highest height for tests.
        confirmPlus.btcTxHash = uint256S(std::string(64, digits[digits.size() - j]));

        // New system organises by TX height, lowest first.
        confirmPlus.btcTxHeight = j * 1000;

        // Sign with every key to meet quorum
        for (const auto& signee : signers) {
            CAnchorConfirmMessage confirmMsg{confirmPlus};
            signee.SignCompact(confirmMsg.GetSignHash(), confirmMsg.signature);
            panchorAwaitingConfirms->Add(confirmMsg);
        }
    }

    // Get results
    auto result = panchorAwaitingConfirms->GetQuorumFor(team);

    // First result that meets quorum is return, no others.
    BOOST_CHECK_EQUAL(result.size(), 4);

    // Expect to get lowset BTC height first, not lowest TX hash which would be block 16,000.
    BOOST_CHECK_EQUAL(result[0].btcTxHeight, 1000);
}

/**
 * The "anchor too new" check uses the block time of the chain tip as reference, so the result is
 * deterministic and does not depend on the local wall clock or on the peer derived time offset.
 */
BOOST_AUTO_TEST_CASE(anchor_too_new_check_is_deterministic)
{
    const int64_t depth{3 * 60 * 60};

    CBlockIndex tip;
    tip.nHeight = 10;
    tip.nTime = 1000000;

    // An anchor that is at least `depth` seconds older than the tip is not too new.
    CBlockIndex old;
    old.nHeight = 5;
    old.nTime = tip.nTime - depth;
    BOOST_CHECK(!IsAnchorTooNew(&old, &tip, depth));

    // One second less old is too new.
    CBlockIndex tooNew;
    tooNew.nHeight = 5;
    tooNew.nTime = tip.nTime - depth + 1;
    BOOST_CHECK(IsAnchorTooNew(&tooNew, &tip, depth));

    // The tip itself is too new (it is not old enough to be used as an anchor base).
    BOOST_CHECK(IsAnchorTooNew(&tip, &tip, depth));

    // Without a chain tip there is no deterministic reference, so the anchor is not too new.
    BOOST_CHECK(!IsAnchorTooNew(&old, nullptr, depth));

    // A missing anchor block is always too new.
    BOOST_CHECK(IsAnchorTooNew(nullptr, &tip, depth));
}

BOOST_AUTO_TEST_CASE(Test_AnchorFinalMsgCount)
{
    // Team and private keys
    std::vector<CKey> signers;
    CAnchorData::CTeam team;

    createTeams(signers, team);

    // Create confirm data
    CAnchorConfirmData confirm{uint256S(std::string(64, '9')), 0, 0, CKeyID(), 1};
    CAnchorConfirmDataPlus confirmPlus{confirm};
    CAnchorFinalizationMessagePlus finalMsg{confirmPlus};

    for (size_t i{0}; i < 4 && i < signers.size(); ++i) {
        CAnchorConfirmMessage confirmMsg{confirmPlus};
        signers[i < 3 ? i : i - 1].SignCompact(confirmMsg.GetSignHash(), confirmMsg.signature);
        finalMsg.sigs.push_back(confirmMsg.signature);
    }

    // Double sig should excluded
    BOOST_CHECK_EQUAL(CheckSigs(finalMsg.GetSignHash(), finalMsg.sigs, team), 3);
}


BOOST_AUTO_TEST_CASE(Test_AnchorMsgCount)
{
    // Team and private keys
    std::vector<CKey> signers;
    CAnchorData::CTeam team;

    createTeams(signers, team);

    // Create confirm data
    uint256 blockHash{uint256S(std::string(64, '9'))};
    CAnchorData data{blockHash, 0, blockHash, CAnchorData::CTeam{}};
    CAnchor anchor{data};

    for (size_t i{0}; i < 4 && i < signers.size(); ++i) {
        CAnchorAuthMessage authMsg{data};
        authMsg.SignWithKey(signers[i < 3 ? i : i - 1]);
        anchor.sigs.push_back(authMsg.GetSignature());
    }

    // Double sig should excluded
    BOOST_CHECK_EQUAL(anchor.CheckAuthSigs(team), false);

    // Add one more signature
    CAnchorAuthMessage authMsg{data};
    authMsg.SignWithKey(signers.back());
    anchor.sigs.push_back(authMsg.GetSignature());

    // Should now meet quorum of unique keys
    BOOST_CHECK_EQUAL(anchor.CheckAuthSigs(team), true);
}

BOOST_AUTO_TEST_CASE(is_anchor_tx_bounds_and_malformed_inputs)
{
    auto make_tx = [](const std::string& addr, const std::vector<CScript>& extra_outputs) {
        using TxPtr = std::unique_ptr<BRTransaction, decltype(&BRTransactionFree)>;
        TxPtr tx(BRTransactionNew(), &BRTransactionFree);
        BRTransactionAddOutput(tx.get(), 1000, nullptr, 0);
        std::strncpy(tx->outputs[0].address, addr.c_str(), sizeof(tx->outputs[0].address) - 1);
        for (const auto& s : extra_outputs) {
            BRTransactionAddOutput(tx.get(), 0, s.data(), s.size());
        }
        return tx;
    };

    const std::string& anchorAddr = Params().GetConsensus().spv.anchors_address;
    CAnchor parsed;

    // 1. nullptr transaction
    BOOST_CHECK(!spv::IsAnchorTx(nullptr, parsed));

    // 2. Fewer than 2 outputs
    {
        auto tx = make_tx(anchorAddr, {});
        BOOST_CHECK(!spv::IsAnchorTx(tx.get(), parsed));
    }

    // 3. Output 0 does not pay anchors_address
    {
        CScript opReturn = CScript() << OP_RETURN << std::vector<uint8_t>{'D', 'F', 'A', 0, 0, 0, 0};
        auto tx = make_tx("1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa", {opReturn});
        BOOST_CHECK(!spv::IsAnchorTx(tx.get(), parsed));
    }

    // 4. Output 1 is not OP_RETURN
    {
        CScript notOpReturn = CScript() << OP_NOP << std::vector<uint8_t>{'D', 'F', 'A', 0, 0, 0, 0};
        auto tx = make_tx(anchorAddr, {notOpReturn});
        BOOST_CHECK(!spv::IsAnchorTx(tx.get(), parsed));
    }

    // 5. OP_RETURN OP_0 (empty opReturnData -> previously nullptr dereference in memcmp)
    {
        CScript emptyPush = CScript() << OP_RETURN << OP_0;
        auto tx = make_tx(anchorAddr, {emptyPush});
        BOOST_CHECK(!spv::IsAnchorTx(tx.get(), parsed));
    }

    // 6. Short opReturnData (1 to BtcAnchorMarker.size() - 1 bytes -> previously heap OOB read)
    for (size_t len = 1; len < spv::BtcAnchorMarker.size(); ++len) {
        std::vector<uint8_t> shortData(spv::BtcAnchorMarker.begin(), spv::BtcAnchorMarker.begin() + len);
        CScript shortPush = CScript() << OP_RETURN << shortData;
        auto tx = make_tx(anchorAddr, {shortPush});
        BOOST_CHECK(!spv::IsAnchorTx(tx.get(), parsed));
    }

    // 7. BtcAnchorMarker + 0, 1, 2, 3 trailing bytes (previously uncaught std::ios_base::failure for +2/+3)
    for (size_t extra = 0; extra < sizeof(uint32_t); ++extra) {
        std::vector<uint8_t> data(spv::BtcAnchorMarker.begin(), spv::BtcAnchorMarker.end());
        data.insert(data.end(), extra, 0x01);
        CScript truncatedPush = CScript() << OP_RETURN << data;
        auto tx = make_tx(anchorAddr, {truncatedPush});
        BOOST_CHECK(!spv::IsAnchorTx(tx.get(), parsed));
    }

    // 8. Wrong marker of full length
    {
        std::vector<uint8_t> wrongMarker{'X', 'Y', 'Z', 0, 0, 0, 0};
        CScript wrongPush = CScript() << OP_RETURN << wrongMarker;
        auto tx = make_tx(anchorAddr, {wrongPush});
        BOOST_CHECK(!spv::IsAnchorTx(tx.get(), parsed));
    }

    // 9. Positive regression: valid anchor transaction
    {
        uint256 blockHash{uint256S("0000000000000000000000000000000000000000000000000000000000000042")};
        uint256 prevAnchor{uint256S("0000000000000000000000000000000000000000000000000000000000000001")};
        CAnchorData data{prevAnchor, 12345, blockHash, CAnchorData::CTeam{}};
        CAnchor expected{data};
        expected.rewardKeyType = 1;
        expected.rewardKeyID = CKeyID(uint160(std::vector<unsigned char>(20, 0x42)));

        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << expected;
        spv::TBytes meta(ss.begin(), ss.end());
        auto metaScripts = spv::EncapsulateMeta(meta);

        auto tx = make_tx(anchorAddr, metaScripts);
        CAnchor decoded;
        BOOST_CHECK(spv::IsAnchorTx(tx.get(), decoded));
        BOOST_CHECK_EQUAL(decoded.height, expected.height);
        BOOST_CHECK(decoded.blockHash == expected.blockHash);
        BOOST_CHECK(decoded.previousAnchor == expected.previousAnchor);
        BOOST_CHECK_EQUAL(decoded.rewardKeyType, expected.rewardKeyType);
        BOOST_CHECK(decoded.rewardKeyID == expected.rewardKeyID);
    }
}

BOOST_AUTO_TEST_CASE(anchor_embedded_data_subsidy_quorum_and_best_of_two)
{
    // GetAnchorEmbeddedData: invalid marker fails
    {
        CKeyID badKey;
        std::fill(badKey.begin(), badKey.end(), 0xAA);
        uint64_t extractedHeight = 0;
        std::shared_ptr<std::vector<unsigned char>> prefix;
        BOOST_CHECK(!GetAnchorEmbeddedData(badKey, extractedHeight, prefix));
    }

    // GetAnchorEmbeddedData: valid marker round-trips height and blockhash prefix
    {
        const uint64_t expectedHeight = 1234567ULL;
        const uint256 blockHash = uint256S("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        const CKeyID encoded = MakeEmbeddedTeamKey(expectedHeight, blockHash);

        uint64_t extractedHeight = 0;
        std::shared_ptr<std::vector<unsigned char>> prefix;
        BOOST_REQUIRE(GetAnchorEmbeddedData(encoded, extractedHeight, prefix));
        BOOST_CHECK_EQUAL(extractedHeight, expectedHeight);
        BOOST_REQUIRE(prefix != nullptr);
        const size_t expectedPrefixLen = CKeyID().size() - spv::BtcAnchorMarker.size() - sizeof(uint64_t);
        BOOST_REQUIRE_EQUAL(prefix->size(), expectedPrefixLen);
        BOOST_CHECK(std::equal(prefix->begin(), prefix->end(), blockHash.begin()));
    }

    // GetAnchorSubsidy
    {
        const auto& consensus = Params().GetConsensus();
        BOOST_CHECK_EQUAL(GetAnchorSubsidy(100, 200, consensus), 0);
        BOOST_CHECK_EQUAL(GetAnchorSubsidy(100, 100, consensus), consensus.spv.anchorSubsidy);
        const int threePeriods = 3 * consensus.spv.subsidyIncreasePeriod;
        BOOST_CHECK_EQUAL(
            GetAnchorSubsidy(100 + threePeriods + 5, 100, consensus),
            consensus.spv.anchorSubsidy + 3 * consensus.spv.subsidyIncreaseValue);
    }

    // GetMinAnchorQuorum (mainnet: 1 + (size * 2) / 3)
    {
        std::vector<CKey> signers;
        CAnchorData::CTeam team;
        createTeams(signers, team);  // 5 members
        BOOST_CHECK_EQUAL(GetMinAnchorQuorum(team), 4u);

        CAnchorData::CTeam team3;
        for (int i = 0; i < 3; ++i) team3.insert(signers[i].GetPubKey().GetID());
        BOOST_CHECK_EQUAL(GetMinAnchorQuorum(team3), 3u);

        CAnchorData::CTeam team1;
        team1.insert(signers[0].GetPubKey().GetID());
        BOOST_CHECK_EQUAL(GetMinAnchorQuorum(team1), 1u);
    }

    // BestOfTwo nullptr handling
    {
        CAnchorIndex::AnchorRec rec;
        rec.btcHeight = 10;
        BOOST_CHECK(BestOfTwo(nullptr, &rec) == &rec);
        BOOST_CHECK(BestOfTwo(&rec, nullptr) == &rec);
        BOOST_CHECK(BestOfTwo(nullptr, nullptr) == nullptr);
    }
}

BOOST_AUTO_TEST_CASE(anchor_auth_message_signing_and_create_anchor)
{
    std::vector<CKey> signers;
    CAnchorData::CTeam team;
    createTeams(signers, team);

    CAnchorData data;
    data.previousAnchor = uint256S("0000000000000000000000000000000000000000000000000000000000000001");
    data.height = 150;
    data.blockHash = uint256S("0000000000000000000000000000000000000000000000000000000000000099");
    data.nextTeam = team;

    const uint256 signHash1 = data.GetSignHash();
    BOOST_CHECK(!signHash1.IsNull());
    data.height = 151;
    BOOST_CHECK(data.GetSignHash() != signHash1);
    data.height = 150;
    BOOST_CHECK(data.GetSignHash() == signHash1);

    // Unsigned auth message
    CAnchorAuthMessage unsignedMsg(data);
    BOOST_CHECK(unsignedMsg.GetSignature().empty());
    CPubKey recovered;
    BOOST_CHECK(!unsignedMsg.GetPubKey(recovered));
    BOOST_CHECK(unsignedMsg.GetSigner().IsNull());

    // Invalid key fails SignWithKey
    CKey invalidKey;
    BOOST_CHECK(!unsignedMsg.SignWithKey(invalidKey));
    BOOST_CHECK(unsignedMsg.GetSignature().empty());

    // Valid signing & key recovery
    std::vector<CAnchorAuthMessage> auths;
    for (int i = 0; i < 4; ++i) {
        CAnchorAuthMessage msg(data);
        BOOST_REQUIRE(msg.SignWithKey(signers[i]));
        BOOST_CHECK(!msg.GetSignature().empty());
        BOOST_CHECK(!msg.GetHash().IsNull());
        CPubKey pk;
        BOOST_REQUIRE(msg.GetPubKey(pk));
        BOOST_CHECK(pk == signers[i].GetPubKey());
        BOOST_CHECK(msg.GetSigner() == signers[i].GetPubKey().GetID());
        auths.push_back(msg);
    }
    BOOST_CHECK(auths[0].GetHash() != auths[1].GetHash());

    // CAnchor::Create with empty auths returns default anchor
    const CTxDestination pkDest = PKHash(signers[0].GetPubKey());
    CAnchor emptyAnchor = CAnchor::Create({}, pkDest);
    BOOST_CHECK_EQUAL(emptyAnchor.height, 0u);
    BOOST_CHECK(emptyAnchor.sigs.empty());

    // CAnchor::Create with PKHash, WitV0KeyHash, ScriptHash
    CAnchor anchorPk = CAnchor::Create(auths, pkDest);
    BOOST_CHECK_EQUAL(anchorPk.height, 150u);
    BOOST_CHECK_EQUAL(anchorPk.sigs.size(), 4u);
    BOOST_CHECK_EQUAL(anchorPk.rewardKeyType, PKHashType);
    BOOST_CHECK(anchorPk.rewardKeyID == signers[0].GetPubKey().GetID());
    BOOST_CHECK(anchorPk.CheckAuthSigs(team));

    const CTxDestination witDest = WitnessV0KeyHash(signers[1].GetPubKey());
    CAnchor anchorWit = CAnchor::Create(auths, witDest);
    BOOST_CHECK_EQUAL(anchorWit.rewardKeyType, WitV0KeyHashType);
    BOOST_CHECK(anchorWit.rewardKeyID == signers[1].GetPubKey().GetID());

    const CTxDestination scriptDest = ScriptHash(CScript() << OP_TRUE);
    CAnchor anchorScript = CAnchor::Create(auths, scriptDest);
    BOOST_CHECK_EQUAL(anchorScript.rewardKeyType, ScriptHashType);

    // CheckAuthSigs fails with fewer than quorum sigs
    CAnchor shortAnchor = anchorPk;
    shortAnchor.sigs.resize(2);
    BOOST_CHECK(!shortAnchor.CheckAuthSigs(team));

    // CheckAuthSigs fails with duplicate sigs (unique keys < quorum)
    CAnchor dupAnchor = anchorPk;
    for (auto& sig : dupAnchor.sigs) {
        sig = auths[0].GetSignature();
    }
    BOOST_CHECK(!dupAnchor.CheckAuthSigs(team));
}

BOOST_AUTO_TEST_CASE(anchor_index_crud_pending_unrewarded_and_load)
{
    LOCK(cs_main);
    spv::CFakeSpvWrapper* fspv = static_cast<spv::CFakeSpvWrapper*>(spv::pspv.get());

    // WriteBlock / ReadBlockHash
    const uint256 missingBlock = panchors->ReadBlockHash(999);
    BOOST_CHECK(missingBlock.IsNull());
    const uint256 btcHash1 = uint256S("000000000000000000000000000000000000000000000000000000000000b001");
    BOOST_CHECK(panchors->WriteBlock(10, btcHash1));
    BOOST_CHECK(panchors->ReadBlockHash(10) == btcHash1);

    // GetNextTeam with null hash returns genesis team; missing hash returns empty
    BOOST_CHECK(panchors->GetNextTeam(uint256{}) == Params().GetGenesisTeam());
    BOOST_CHECK(panchors->GetNextTeam(uint256S("deadbeef")).empty());

    // GetAnchorConfirmations for nullptr / unknown tx
    BOOST_CHECK_EQUAL(panchors->GetAnchorConfirmations(static_cast<const CAnchorIndex::AnchorRec*>(nullptr)), -1);
    BOOST_CHECK_EQUAL(panchors->GetAnchorConfirmations(uint256S("deadbeef")), -1);

    // Build chain of 3 anchors: tx1 (btcHeight 10) -> tx2 (btcHeight 12) -> tx3 (btcHeight 19)
    std::vector<CKey> signers;
    CAnchorData::CTeam team1;
    createTeams(signers, team1);

    const uint256 tx1 = uint256S("a100000000000000000000000000000000000000000000000000000000000001");
    const uint256 tx2 = uint256S("a200000000000000000000000000000000000000000000000000000000000002");
    const uint256 tx3 = uint256S("a300000000000000000000000000000000000000000000000000000000000003");

    CAnchor a1;
    a1.height = 15;
    a1.nextTeam = team1;
    BOOST_REQUIRE(panchors->AddAnchor(a1, tx1, 10));

    CAnchor a2;
    a2.height = 30;
    a2.previousAnchor = tx1;
    BOOST_REQUIRE(panchors->AddAnchor(a2, tx2, 12));

    CAnchor a3;
    a3.height = 45;
    a3.previousAnchor = tx2;
    BOOST_REQUIRE(panchors->AddAnchor(a3, tx3, 19));

    BOOST_CHECK(panchors->GetNextTeam(tx1) == team1);
    BOOST_REQUIRE(panchors->GetAnchorByBtcTx(tx2) != nullptr);
    BOOST_CHECK_EQUAL(panchors->GetAnchorByBtcTx(tx2)->anchor.height, 30u);

    // ForEachAnchorByBtcHeight: full traversal (descending) and early stop
    std::vector<uint32_t> visitedHeights;
    panchors->ForEachAnchorByBtcHeight([&](const CAnchorIndex::AnchorRec& rec) {
        visitedHeights.push_back(rec.btcHeight);
        return true;
    });
    BOOST_REQUIRE_EQUAL(visitedHeights.size(), 3u);
    BOOST_CHECK_EQUAL(visitedHeights[0], 19u);
    BOOST_CHECK_EQUAL(visitedHeights[1], 12u);
    BOOST_CHECK_EQUAL(visitedHeights[2], 10u);

    size_t earlyCount = 0;
    panchors->ForEachAnchorByBtcHeight([&](const CAnchorIndex::AnchorRec&) {
        ++earlyCount;
        return false;
    });
    BOOST_CHECK_EQUAL(earlyCount, 1u);

    // Set SPV height to 20:
    // tx3 (btcHeight 19) has 2 confs (< 6, skipped by GetUnrewarded, >= minConfirmations=1? mainnet minConfirmations=6!)
    // Let's check with spvLastHeight = 24:
    // tx3 (19): 6 confs, tx2 (12): 13 confs, tx1 (10): 15 confs.
    // With spvLastHeight = 20: tx1 has 11 confs, tx2 has 9 confs, tx3 has 2 confs.
    fspv->lastBlockHeight = 20;
    panchors->UpdateLastHeight(20);
    BOOST_CHECK_EQUAL(panchors->GetAnchorConfirmations(tx1), 11);
    BOOST_CHECK_EQUAL(panchors->GetAnchorConfirmations(tx2), 9);
    BOOST_CHECK_EQUAL(panchors->GetAnchorConfirmations(tx3), 2);

    // When spvLastHeight < btcHeight -> 0 confirmations
    panchors->UpdateLastHeight(5);
    BOOST_CHECK_EQUAL(panchors->GetAnchorConfirmations(tx1), 0);

    // Activate at height 24 so tx3 is active (6 confs), mark tx1 as rewarded, verify GetUnrewarded returns {tx2, tx3}
    fspv->lastBlockHeight = 24;
    panchors->UpdateLastHeight(24);
    BOOST_CHECK(panchors->ActivateBestAnchor(true));
    BOOST_REQUIRE(panchors->GetActiveAnchor() != nullptr);
    BOOST_CHECK(panchors->GetActiveAnchor()->txHash == tx3);

    pcustomcsview->AddRewardForAnchor(tx1, uint256S("9999"));
    auto unrewarded = panchors->GetUnrewarded();
    BOOST_CHECK_EQUAL(unrewarded.count(tx1), 0u);
    BOOST_CHECK_EQUAL(unrewarded.count(tx2), 1u);
    BOOST_CHECK_EQUAL(unrewarded.count(tx3), 1u);

    // Pending DB operations
    CAnchorIndex::AnchorRec pendingRec{a3, uint256S("b1"), 25};
    BOOST_CHECK(panchors->AddToAnchorPending(pendingRec));
    CAnchorIndex::AnchorRec fetchedPending;
    BOOST_CHECK(panchors->GetPendingByBtcTx(pendingRec.txHash, fetchedPending));
    BOOST_CHECK_EQUAL(fetchedPending.btcHeight, 25u);

    size_t pendingCount = 0;
    panchors->ForEachPending([&](const uint256&, CAnchorIndex::AnchorRec&) { ++pendingCount; });
    BOOST_CHECK_EQUAL(pendingCount, 1u);

    panchors->DeletePendingByBtcTx(pendingRec.txHash);
    BOOST_CHECK(!panchors->GetPendingByBtcTx(pendingRec.txHash, fetchedPending));
    // Deleting non-existent pending is a safe no-op
    panchors->DeletePendingByBtcTx(pendingRec.txHash);

    // DeleteAnchorByBtcTx on active chain parent reverts top to previousAnchor
    BOOST_CHECK(!panchors->DeleteAnchorByBtcTx(uint256S("deadbeef")));
    BOOST_CHECK(panchors->DeleteAnchorByBtcTx(tx2));
    BOOST_REQUIRE(panchors->GetActiveAnchor() != nullptr);
    BOOST_CHECK(panchors->GetActiveAnchor()->txHash == tx1);

    // Load reloads persisted anchors from LevelDB and re-activates
    BOOST_CHECK(panchors->Load());
    BOOST_REQUIRE(panchors->GetActiveAnchor() != nullptr);
    BOOST_CHECK(panchors->GetActiveAnchor()->txHash == tx1);

    // CheckActiveAnchor prunes auths older than confirmed anchor height + 1
    CAnchorAuthMessage oldAuth;
    oldAuth.height = 10;
    CAnchorAuthMessage newAuth;
    newAuth.height = 50;
    panchorauths->AddAuth(oldAuth);
    panchorauths->AddAuth(newAuth);
    panchors->CheckActiveAnchor(24, true);
    BOOST_CHECK(panchorauths->GetAuth(oldAuth.GetHash()) == nullptr);
    BOOST_CHECK(panchorauths->GetAuth(newAuth.GetHash()) != nullptr);
}

BOOST_AUTO_TEST_CASE(validate_anchor_and_confirm_messages)
{
    LOCK(cs_main);

    const uint64_t dakotaHeight = static_cast<uint64_t>(Params().GetConsensus().DF6DakotaHeight);
    const uint256 blockHash = uint256S("1111111111111111111111111111111111111111111111111111111111111111");

    // ValidateAnchor: nextTeam size != 1 fails
    {
        CAnchor anc;
        BOOST_CHECK(!ValidateAnchor(anc));
        std::vector<CKey> signers;
        createTeams(signers, anc.nextTeam);
        BOOST_CHECK(!ValidateAnchor(anc));
    }

    // ValidateAnchor: sigs.size() > anchoringTeamSize fails
    {
        CAnchor anc;
        anc.nextTeam.insert(MakeEmbeddedTeamKey(dakotaHeight, blockHash));
        anc.sigs.resize(Params().GetConsensus().mn.anchoringTeamSize + 1);
        BOOST_CHECK(!ValidateAnchor(anc));
    }

    // ValidateAnchor: bad marker fails
    {
        CAnchor anc;
        CKeyID badKey;
        std::fill(badKey.begin(), badKey.end(), 0x55);
        anc.nextTeam.insert(badKey);
        BOOST_CHECK(!ValidateAnchor(anc));
    }

    // ValidateAnchor: creation height < DF6DakotaHeight fails
    {
        CAnchor anc;
        anc.nextTeam.insert(MakeEmbeddedTeamKey(dakotaHeight - 1, blockHash));
        BOOST_CHECK(!ValidateAnchor(anc));
    }

    // ValidateAnchor: creation height >= DF6DakotaHeight with valid marker passes
    {
        CAnchor anc;
        anc.nextTeam.insert(MakeEmbeddedTeamKey(dakotaHeight, blockHash));
        BOOST_CHECK(ValidateAnchor(anc));
    }

    // CAnchorConfirmData & CAnchorConfirmDataPlus sign hashes
    std::vector<CKey> signers;
    CAnchorData::CTeam team;
    createTeams(signers, team);

    const uint256 btcTxHash = uint256S("cc00000000000000000000000000000000000000000000000000000000000001");
    CAnchorConfirmData cdata{btcTxHash, 100, 50, signers[0].GetPubKey().GetID(), PKHashType};
    CAnchorConfirmDataPlus cdataPlus{btcTxHash, 100, 50, signers[0].GetPubKey().GetID(), PKHashType, blockHash, 700000};
    BOOST_CHECK(!cdata.GetSignHash().IsNull());
    BOOST_CHECK(!cdataPlus.GetSignHash().IsNull());
    BOOST_CHECK(cdata.GetSignHash() != cdataPlus.GetSignHash());

    // CAnchorConfirmMessage::CreateSigned with valid & invalid keys
    CAnchor anchor;
    anchor.height = 100;
    anchor.blockHash = blockHash;
    anchor.rewardKeyID = signers[0].GetPubKey().GetID();
    anchor.rewardKeyType = PKHashType;
    anchor.nextTeam.insert(MakeEmbeddedTeamKey(dakotaHeight, blockHash));

    auto signedOpt = CAnchorConfirmMessage::CreateSigned(anchor, 50, btcTxHash, signers[0], 700000);
    BOOST_REQUIRE(signedOpt.has_value());
    BOOST_CHECK(!signedOpt->GetHash().IsNull());
    BOOST_CHECK(signedOpt->GetSigner() == signers[0].GetPubKey().GetID());

    CKey invalidKey;
    auto badSignedOpt = CAnchorConfirmMessage::CreateSigned(anchor, 50, btcTxHash, invalidKey, 700000);
    BOOST_REQUIRE(badSignedOpt.has_value());
    BOOST_CHECK(badSignedOpt->GetSigner().IsNull());

    // CAnchorFinalizationMessage::CheckConfirmSigs & CAnchorFinalizationMessagePlus::CheckConfirmSigs
    CAnchorFinalizationMessage finMsg(cdata);
    finMsg.currentTeam = team;
    BOOST_CHECK(!finMsg.CheckConfirmSigs());
    std::vector<unsigned char> finSig;
    BOOST_REQUIRE(signers[0].SignCompact(finMsg.GetSignHash(), finSig));
    finMsg.sigs.push_back(finSig);
    BOOST_CHECK(finMsg.CheckConfirmSigs());

    CAnchorFinalizationMessagePlus finPlus(cdataPlus);
    const int teamInterval = Params().GetConsensus().mn.anchoringTeamChange;
    const int confirmTeamHeight = ((Params().GetConsensus().DF6DakotaHeight / teamInterval) + 1) * teamInterval;
    // No confirm team set at confirmTeamHeight -> returns 0
    BOOST_CHECK_EQUAL(finPlus.CheckConfirmSigs(confirmTeamHeight), 0u);
    pcustomcsview->SetAnchorTeams(team, team, confirmTeamHeight);
    for (int i = 0; i < 3; ++i) {
        std::vector<unsigned char> sig;
        BOOST_REQUIRE(signers[i].SignCompact(finPlus.GetSignHash(), sig));
        finPlus.sigs.push_back(sig);
    }
    BOOST_CHECK_EQUAL(finPlus.CheckConfirmSigs(confirmTeamHeight), 3u);
}

BOOST_AUTO_TEST_CASE(anchor_auth_index_and_awaiting_confirms_containers)
{
    LOCK(cs_main);

    std::vector<CKey> signers;
    CAnchorData::CTeam team;
    createTeams(signers, team);

    // CAnchorAuthIndex: AddAuth, GetAuth, GetVote, ForEachAnchorAuthByHeight, PruneOlderThan
    CAnchorAuthMessage m1;
    m1.height = 100;
    m1.blockHash = uint256S("01");
    BOOST_REQUIRE(m1.SignWithKey(signers[0]));

    CAnchorAuthMessage m2;
    m2.height = 200;
    m2.blockHash = uint256S("02");
    BOOST_REQUIRE(m2.SignWithKey(signers[1]));

    BOOST_CHECK(panchorauths->AddAuth(m1));
    BOOST_CHECK(!panchorauths->AddAuth(m1));  // duplicate
    BOOST_CHECK(panchorauths->AddAuth(m2));

    BOOST_REQUIRE(panchorauths->GetAuth(m1.GetHash()) != nullptr);
    BOOST_CHECK(panchorauths->GetAuth(uint256S("9999")) == nullptr);
    BOOST_REQUIRE(panchorauths->GetVote(m1.GetSignHash(), signers[0].GetPubKey().GetID()) != nullptr);
    BOOST_CHECK(panchorauths->GetVote(m1.GetSignHash(), signers[2].GetPubKey().GetID()) == nullptr);

    std::vector<uint32_t> heights;
    panchorauths->ForEachAnchorAuthByHeight([&](const CAnchorAuthIndex::Auth& a) {
        heights.push_back(a.height);
        return true;
    });
    BOOST_REQUIRE_EQUAL(heights.size(), 2u);
    BOOST_CHECK_EQUAL(heights[0], 200u);
    BOOST_CHECK_EQUAL(heights[1], 100u);

    size_t stopped = 0;
    panchorauths->ForEachAnchorAuthByHeight([&](const CAnchorAuthIndex::Auth&) {
        ++stopped;
        return false;
    });
    BOOST_CHECK_EQUAL(stopped, 1u);

    panchorauths->PruneOlderThan(150);
    BOOST_CHECK(panchorauths->GetAuth(m1.GetHash()) == nullptr);
    BOOST_CHECK(panchorauths->GetAuth(m2.GetHash()) != nullptr);

    // CAnchorAwaitingConfirms: Add, GetConfirm, ForEachConfirm, GetQuorumFor, EraseAnchor, Clear
    panchorAwaitingConfirms->Clear();
    const uint256 btcTx = uint256S("dd00000000000000000000000000000000000000000000000000000000000001");
    CAnchor anchor;
    anchor.height = 100;
    anchor.blockHash = uint256S("aa");
    anchor.rewardKeyID = signers[0].GetPubKey().GetID();
    anchor.rewardKeyType = PKHashType;

    // Add 3 valid team confirms + 1 outsider confirm (quorum for 5-member team is 4)
    CKey outsider;
    outsider.MakeNewKey(true);
    auto outsiderMsg = CAnchorConfirmMessage::CreateSigned(anchor, 50, btcTx, outsider, 700100);
    BOOST_REQUIRE(outsiderMsg.has_value());
    BOOST_CHECK(panchorAwaitingConfirms->Add(*outsiderMsg));
    BOOST_CHECK(!panchorAwaitingConfirms->Add(*outsiderMsg));  // duplicate

    for (int i = 0; i < 3; ++i) {
        auto cm = CAnchorConfirmMessage::CreateSigned(anchor, 50, btcTx, signers[i], 700100);
        BOOST_REQUIRE(cm.has_value());
        BOOST_CHECK(panchorAwaitingConfirms->Add(*cm));
        BOOST_CHECK(panchorAwaitingConfirms->GetConfirm(cm->GetHash()) != nullptr);
    }
    BOOST_CHECK(panchorAwaitingConfirms->GetConfirm(uint256S("9999")) == nullptr);

    // 4 total confirms, but only 3 from team -> quorum (4) not met
    BOOST_CHECK(panchorAwaitingConfirms->GetQuorumFor(team).empty());

    // Add 4th team signer -> quorum met
    auto cm4 = CAnchorConfirmMessage::CreateSigned(anchor, 50, btcTx, signers[3], 700100);
    BOOST_REQUIRE(cm4.has_value());
    BOOST_CHECK(panchorAwaitingConfirms->Add(*cm4));
    auto quorumRes = panchorAwaitingConfirms->GetQuorumFor(team);
    BOOST_CHECK_EQUAL(quorumRes.size(), 4u);

    size_t confirmCount = 0;
    panchorAwaitingConfirms->ForEachConfirm([&](const CAnchorConfirmMessage&) { ++confirmCount; });
    BOOST_CHECK_EQUAL(confirmCount, 5u);

    BOOST_CHECK(panchorAwaitingConfirms->EraseAnchor(btcTx));
    BOOST_CHECK(!panchorAwaitingConfirms->EraseAnchor(btcTx));
    panchorAwaitingConfirms->Clear();
}

BOOST_AUTO_TEST_SUITE_END()

struct RegtestSpvChainSetup : public TestChain100Setup {
    int origDakotaHeight;
    RegtestSpvChainSetup() {
        origDakotaHeight = Params().GetConsensus().DF6DakotaHeight;
        const_cast<Consensus::Params&>(Params().GetConsensus()).DF6DakotaHeight = 1;
        spv::pspv = std::make_unique<spv::CFakeSpvWrapper>();
    }
    ~RegtestSpvChainSetup() {
        spv::pspv->Disconnect();
        spv::pspv.reset();
        const_cast<Consensus::Params&>(Params().GetConsensus()).DF6DakotaHeight = origDakotaHeight;
    }
};

BOOST_FIXTURE_TEST_SUITE(anchor_chain_context_tests, RegtestSpvChainSetup)

BOOST_AUTO_TEST_CASE(contextual_validate_anchor_validate_auth_and_create_best_anchor)
{
    LOCK(cs_main);

    const auto& consensus = Params().GetConsensus();
    const int freq = consensus.mn.anchoringFrequency;          // 15 on regtest
    const int64_t timeDepth = consensus.mn.anchoringTimeDepth; // 3h on regtest

    // Space block timestamps so that at creationHeight = 60, block 30 is > 3h older than block 60
    // and block 31 is within 3h of block 60.
    const uint64_t creationHeight = 60;
    const uint32_t expectedAnchorHeight = 30;
    const uint32_t baseTime = ::ChainActive()[0]->nTime;
    for (int h = 0; h <= ::ChainActive().Height(); ++h) {
        if (h <= static_cast<int>(expectedAnchorHeight)) {
            ::ChainActive()[h]->nTime = baseTime + h * 10;
        } else {
            ::ChainActive()[h]->nTime = baseTime + expectedAnchorHeight * 10 + static_cast<uint32_t>(timeDepth) + 600 + h * 10;
        }
    }

    const CBlockIndex* creationBlock = ::ChainActive()[creationHeight];
    const CBlockIndex* anchorBlockIdx = ::ChainActive()[expectedAnchorHeight];
    BOOST_REQUIRE(creationBlock != nullptr);
    BOOST_REQUIRE(anchorBlockIdx != nullptr);

    CAnchorData validData;
    validData.height = expectedAnchorHeight;
    validData.blockHash = anchorBlockIdx->GetBlockHash();
    validData.nextTeam.insert(MakeEmbeddedTeamKey(creationHeight, creationBlock->GetBlockHash()));

    CBlockIndex outBlock;
    uint64_t outCreationHeight = 0;

    // 1. Valid ContextualValidateAnchor
    BOOST_CHECK(ContextualValidateAnchor(validData, outBlock, outCreationHeight));
    BOOST_CHECK_EQUAL(outCreationHeight, creationHeight);
    BOOST_CHECK(outBlock.GetBlockHash() == anchorBlockIdx->GetBlockHash());

    // 2. Missing previousAnchor fails
    {
        CAnchorData d = validData;
        d.previousAnchor = uint256S("000000000000000000000000000000000000000000000000000000000000dead");
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
    }

    // 3. previousAnchor height >= anchor.height fails
    {
        CAnchor prevAnc;
        prevAnc.height = expectedAnchorHeight;
        const uint256 prevTx = uint256S("aa11");
        BOOST_REQUIRE(panchors->AddAnchor(prevAnc, prevTx, 10));
        CAnchorData d = validData;
        d.previousAnchor = prevTx;
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
        BOOST_REQUIRE(panchors->DeleteAnchorByBtcTx(prevTx));
    }

    // 4. anchor.height not in active chain sets outCreationHeight = max
    {
        CAnchorData d = validData;
        d.height = static_cast<uint32_t>(::ChainActive().Height() + 50);
        outCreationHeight = 0;
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
        BOOST_CHECK_EQUAL(outCreationHeight, std::numeric_limits<uint64_t>::max());
    }

    // 5. blockHash mismatch fails
    {
        CAnchorData d = validData;
        d.blockHash = uint256S("ffffffff");
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
    }

    // 6. nextTeam empty fails
    {
        CAnchorData d = validData;
        d.nextTeam.clear();
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
    }

    // 7. bad embedded marker fails
    {
        CAnchorData d = validData;
        d.nextTeam.clear();
        CKeyID bad;
        std::fill(bad.begin(), bad.end(), 0x11);
        d.nextTeam.insert(bad);
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
    }

    // 8. creationHeight not divisible by anchoringFrequency fails
    {
        CAnchorData d = validData;
        d.nextTeam.clear();
        d.nextTeam.insert(MakeEmbeddedTeamKey(creationHeight + 1, creationBlock->GetBlockHash()));
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
    }

    // 9. creationHeight not in active chain sets outCreationHeight = max
    {
        const uint64_t futureCreation = static_cast<uint64_t>(((::ChainActive().Height() / freq) + 2) * freq);
        CAnchorData d = validData;
        d.nextTeam.clear();
        d.nextTeam.insert(MakeEmbeddedTeamKey(futureCreation, creationBlock->GetBlockHash()));
        outCreationHeight = 0;
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
        BOOST_CHECK_EQUAL(outCreationHeight, std::numeric_limits<uint64_t>::max());
    }

    // 10. hashPrefix mismatch fails
    {
        CAnchorData d = validData;
        d.nextTeam.clear();
        d.nextTeam.insert(MakeEmbeddedTeamKey(creationHeight, uint256S("9999999999999999")));
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
    }

    // 11. anchor.height mismatch vs computed height fails
    {
        CAnchorData d = validData;
        d.height = expectedAnchorHeight - freq;
        d.blockHash = ::ChainActive()[d.height]->GetBlockHash();
        BOOST_CHECK(!ContextualValidateAnchor(d, outBlock, outCreationHeight));
    }

    // ValidateAuth & CreateBestAnchor
    std::vector<CKey> signers;
    CAnchorData::CTeam team;
    createTeams(signers, team);

    CAnchorAuthMessage auth(validData);

    // No auth team at creationHeight -> ValidateAuth fails
    BOOST_REQUIRE(auth.SignWithKey(signers[0]));
    BOOST_CHECK(!panchorauths->ValidateAuth(auth));

    // Register auth team
    pcustomcsview->SetAnchorTeams(team, team, static_cast<int>(creationHeight));

    // Unsigned auth -> cannot recover pubkey -> fails
    CAnchorAuthMessage unsignedAuth(validData);
    BOOST_CHECK(!panchorauths->ValidateAuth(unsignedAuth));

    // Outsider signer -> not in team -> fails
    CKey outsider;
    outsider.MakeNewKey(true);
    CAnchorAuthMessage outsiderAuth(validData);
    BOOST_REQUIRE(outsiderAuth.SignWithKey(outsider));
    BOOST_CHECK(!panchorauths->ValidateAuth(outsiderAuth));

    // Out-of-range height -> fails
    CAnchorAuthMessage futureAuth(validData);
    futureAuth.height = static_cast<uint32_t>(::ChainActive().Height() + 10);
    BOOST_REQUIRE(futureAuth.SignWithKey(signers[0]));
    BOOST_CHECK(!panchorauths->ValidateAuth(futureAuth));

    // Valid auth passes ValidateAuth
    BOOST_CHECK(panchorauths->ValidateAuth(auth));

    // CreateBestAnchor picks valid auth when regtest quorum (1) is met
    BOOST_CHECK(panchorauths->AddAuth(auth));
    const CTxDestination rewardDest = PKHash(signers[0].GetPubKey());
    CAnchor best = panchorauths->CreateBestAnchor(rewardDest);
    BOOST_CHECK_EQUAL(best.height, expectedAnchorHeight);
    BOOST_CHECK(best.blockHash == anchorBlockIdx->GetBlockHash());
    BOOST_CHECK_EQUAL(best.sigs.size(), 1u);

    // Active top anchor checks in ValidateAuth:
    // Add an active top anchor at height 15, then verify null previousAnchor and wrong previousAnchor fail
    const uint256 topTx = uint256S("000000000000000000000000000000000000000000000000000000000000c001");
    CAnchor topAnc;
    topAnc.height = 15;
    BOOST_REQUIRE(panchors->AddAnchor(topAnc, topTx, 10));
    panchors->UpdateLastHeight(20);
    BOOST_REQUIRE(panchors->ActivateBestAnchor(true));

    // auth has null previousAnchor while topAnchor exists -> fails
    BOOST_CHECK(!panchorauths->ValidateAuth(auth));

    // auth has wrong previousAnchor -> fails
    CAnchorAuthMessage wrongPrevAuth(validData);
    wrongPrevAuth.previousAnchor = uint256S("000000000000000000000000000000000000000000000000000000000000c002");
    BOOST_REQUIRE(wrongPrevAuth.SignWithKey(signers[0]));
    BOOST_CHECK(!panchorauths->ValidateAuth(wrongPrevAuth));

    // auth chains from topTx -> passes
    CAnchorAuthMessage chainedAuth(validData);
    chainedAuth.previousAnchor = topTx;
    BOOST_REQUIRE(chainedAuth.SignWithKey(signers[0]));
    BOOST_CHECK(panchorauths->ValidateAuth(chainedAuth));
}

BOOST_AUTO_TEST_CASE(awaiting_confirms_validate_and_revote)
{
    LOCK(cs_main);

    std::vector<CKey> signers;
    CAnchorData::CTeam team;
    createTeams(signers, team);

    const int tipHeight = ::ChainActive().Height();
    const uint32_t anchorHeight = 30;
    const uint256 anchorBlockHash = ::ChainActive()[anchorHeight]->GetBlockHash();
    const uint256 btcTx = uint256S("ee00000000000000000000000000000000000000000000000000000000000001");

    CAnchor anchor;
    anchor.height = anchorHeight;
    anchor.blockHash = anchorBlockHash;
    anchor.rewardKeyID = signers[0].GetPubKey().GetID();
    anchor.rewardKeyType = PKHashType;

    // 1. Unsigned confirm -> false
    CAnchorConfirmMessage unsignedMsg;
    BOOST_CHECK(!panchorAwaitingConfirms->Validate(unsignedMsg));

    // 2. Signed confirm, no confirm team at tipHeight -> false
    auto validMsgOpt = CAnchorConfirmMessage::CreateSigned(anchor, 15, btcTx, signers[0], 500);
    BOOST_REQUIRE(validMsgOpt.has_value());
    BOOST_CHECK(!panchorAwaitingConfirms->Validate(*validMsgOpt));

    // ReVote with no confirm team is a safe no-op
    panchorAwaitingConfirms->ReVote();

    // 3. Set confirm team (aligned to anchoringTeamChange), outsider signer -> false
    const int teamChange = Params().GetConsensus().mn.anchoringTeamChange;
    const int alignedTeamHeight = tipHeight - (tipHeight % teamChange);
    pcustomcsview->SetAnchorTeams(team, team, alignedTeamHeight);
    CKey outsider;
    outsider.MakeNewKey(true);
    auto outsiderMsg = CAnchorConfirmMessage::CreateSigned(anchor, 15, btcTx, outsider, 500);
    BOOST_REQUIRE(outsiderMsg.has_value());
    BOOST_CHECK(!panchorAwaitingConfirms->Validate(*outsiderMsg));

    // 4. Signer in confirm team, but no masternode registered -> false
    BOOST_CHECK(!panchorAwaitingConfirms->Validate(*validMsgOpt));

    // 5. Register active masternode for signers[0]
    CMasternode mn;
    mn.ownerType = 1;
    mn.ownerAuthAddress = signers[0].GetPubKey().GetID();
    mn.operatorType = 1;
    mn.operatorAuthAddress = signers[0].GetPubKey().GetID();
    mn.creationHeight = 1;
    mn.resignHeight = -1;
    mn.mintedBlocks = 1;
    const uint256 mnId = uint256S("000000000000000000000000000000000000000000000000000000000000f001");
    BOOST_REQUIRE(pcustomcsview->CreateMasternode(mnId, mn, 0).ok);

    // 6. Anchor height out of range -> false
    {
        CAnchor badHeightAnc = anchor;
        badHeightAnc.height = static_cast<uint32_t>(tipHeight + 50);
        auto badHeightMsg = CAnchorConfirmMessage::CreateSigned(badHeightAnc, 15, btcTx, signers[0], 500);
        BOOST_REQUIRE(badHeightMsg.has_value());
        BOOST_CHECK(!panchorAwaitingConfirms->Validate(*badHeightMsg));
    }

    // 7. Block hash mismatch -> false
    {
        CAnchor badHashAnc = anchor;
        badHashAnc.blockHash = uint256S("ffffffff");
        auto badHashMsg = CAnchorConfirmMessage::CreateSigned(badHashAnc, 15, btcTx, signers[0], 500);
        BOOST_REQUIRE(badHashMsg.has_value());
        BOOST_CHECK(!panchorAwaitingConfirms->Validate(*badHashMsg));
    }

    // 8. Valid confirm passes Validate
    BOOST_CHECK(panchorAwaitingConfirms->Validate(*validMsgOpt));

    // 9. Already paid anchor -> false
    pcustomcsview->AddRewardForAnchor(btcTx, uint256S("1234"));
    BOOST_CHECK(!panchorAwaitingConfirms->Validate(*validMsgOpt));

    // ReVote with confirm team set executes cleanly
    panchorAwaitingConfirms->ReVote();
}

BOOST_AUTO_TEST_SUITE_END()
