// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <dfi/anchors.h>
#include <dfi/consensus/masternodes.h>
#include <dfi/consensus/txvisitor.h>
#include <dfi/errors.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/proposals.h>
#include <key.h>
#include <script/standard.h>
#include <test/setup_common.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

uint256 NextMnTestTx() {
    static int counter = 0x10000;
    std::stringstream ss;
    ss << std::hex << counter++;
    return uint256S(ss.str());
}

CKey MakeMnKey(unsigned char seed) {
    CKey key;
    std::vector<unsigned char> secret(32, seed);
    key.Set(secret.begin(), secret.end(), true);
    return key;
}

CKeyID MakeMnKeyID(unsigned char seed) {
    return MakeMnKey(seed).GetPubKey().GetID();
}

CScript MakeP2PKH(const CKeyID &id) {
    return GetScriptForDestination(PKHash(id));
}

CScript MakeP2WPKH(const CKeyID &id) {
    return GetScriptForDestination(WitnessV0KeyHash(id));
}

std::vector<unsigned char> KeyIDToBytes(const CKeyID &id) {
    return std::vector<unsigned char>(id.begin(), id.end());
}

/// Add a spendable coin at (txid, vout) with the given scriptPubKey and value.
void AddCoinToCache(CCoinsViewCache &coins,
                    const uint256 &txid,
                    uint32_t vout,
                    const CScript &spk,
                    CAmount value = COIN,
                    int height = 1) {
    coins.AddCoin(COutPoint(txid, vout), Coin(CTxOut(value, spk, DCT_ID{0}), height, false), true);
}

/// Build a valid masternode creation tx with fee in vout[0], collateral in vout[1],
/// and an optional auth input spending a coin owned by `authScript`.
CMutableTransaction MakeCreateMnTx(CCoinsViewCache &coins,
                                   const CScript &ownerSpk,
                                   CAmount fee,
                                   CAmount collateral,
                                   bool addOwnerAuth = true,
                                   DCT_ID feeToken = DCT_ID{0},
                                   DCT_ID collateralToken = DCT_ID{0}) {
    CMutableTransaction mtx;
    if (addOwnerAuth) {
        const uint256 prevTx = NextMnTestTx();
        AddCoinToCache(coins, prevTx, 0, ownerSpk, COIN);
        mtx.vin.emplace_back(COutPoint(prevTx, 0));
    } else {
        const uint256 prevTx = NextMnTestTx();
        AddCoinToCache(coins, prevTx, 0, MakeP2PKH(MakeMnKeyID(0xEE)), COIN);
        mtx.vin.emplace_back(COutPoint(prevTx, 0));
    }
    mtx.vout.emplace_back(fee, CScript() << OP_RETURN, feeToken);
    mtx.vout.emplace_back(collateral, ownerSpk, collateralToken);
    return mtx;
}

/// Build a tx authorized by the collateral UTXO (collateralTx, vout=1).
CMutableTransaction MakeCollateralAuthTx(CCoinsViewCache &coins,
                                         const uint256 &collateralTx,
                                         const CScript &ownerSpk,
                                         bool spendCollateralInput = false) {
    CMutableTransaction mtx;
    // Ensure collateral coin exists in cache
    if (!coins.HaveCoin(COutPoint(collateralTx, 1))) {
        AddCoinToCache(coins, collateralTx, 1, ownerSpk, GetMnCollateralAmount(1000));
    }
    if (spendCollateralInput) {
        mtx.vin.emplace_back(COutPoint(collateralTx, 1));
    } else {
        const uint256 authPrev = NextMnTestTx();
        AddCoinToCache(coins, authPrev, 0, ownerSpk, COIN);
        mtx.vin.emplace_back(COutPoint(authPrev, 0));
    }
    mtx.vout.emplace_back(0, CScript() << OP_RETURN);
    return mtx;
}

void EnableMnUpdateAttributes(CCustomCSView &mnview, bool owner, bool oper, bool reward) {
    auto attrs = mnview.GetAttributes();
    attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::MNSetOwnerAddress}, owner);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::MNSetOperatorAddress}, oper);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::MNSetRewardAddress}, reward);
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
}

DCT_ID CreateMnTestToken(CCustomCSView &mnview, const std::string &symbol, bool isDAT = true) {
    CTokenImplementation tok;
    tok.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
    if (isDAT) {
        tok.flags |= static_cast<uint8_t>(CToken::TokenFlags::DAT);
    }
    tok.symbol = symbol;
    tok.name = symbol;
    tok.creationTx = NextMnTestTx();
    BlockContext ctx{std::numeric_limits<uint32_t>::max(), 0, Params().GetConsensus(), &mnview};
    auto res = mnview.CreateToken(tok, ctx);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return *res.val;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(masternodes_consensus_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(masternode_helpers_state_timelock_and_view_ops) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    const auto &consensus = Params().GetConsensus();

    // 1. Delay, collateral, fee, and timelock loop helpers
    BOOST_CHECK_EQUAL(GetMnActivationDelay(0), consensus.mn.activationDelay);
    BOOST_CHECK_EQUAL(GetMnActivationDelay(consensus.DF8EunosHeight), consensus.mn.newActivationDelay);
    BOOST_CHECK_EQUAL(GetMnResignDelay(0), consensus.mn.resignDelay);
    BOOST_CHECK_EQUAL(GetMnResignDelay(consensus.DF8EunosHeight), consensus.mn.newResignDelay);
    BOOST_CHECK_EQUAL(GetMnCollateralAmount(0), consensus.mn.collateralAmount);
    BOOST_CHECK_EQUAL(GetMnCollateralAmount(consensus.DF6DakotaHeight), consensus.mn.collateralAmountDakota);
    BOOST_CHECK_EQUAL(GetMnCreationFee(0), consensus.mn.creationFee);
    BOOST_CHECK_EQUAL(GetTokenCollateralAmount(), consensus.token.collateralAmount);
    BOOST_CHECK_EQUAL(GetTokenCreationFee(0), consensus.token.creationFee);

    BOOST_CHECK_EQUAL(GetTimelockLoops(CMasternode::ZEROYEAR, consensus.DF10EunosPayaHeight - 1), 1);
    BOOST_CHECK_EQUAL(GetTimelockLoops(CMasternode::TENYEAR, consensus.DF10EunosPayaHeight - 1), 1);
    BOOST_CHECK_EQUAL(GetTimelockLoops(CMasternode::ZEROYEAR, consensus.DF10EunosPayaHeight), 2);
    BOOST_CHECK_EQUAL(GetTimelockLoops(CMasternode::FIVEYEAR, consensus.DF10EunosPayaHeight), 3);
    BOOST_CHECK_EQUAL(GetTimelockLoops(CMasternode::TENYEAR, consensus.DF10EunosPayaHeight), 4);

    // 2. Human readable state & timelock strings
    BOOST_CHECK_EQUAL(CMasternode::GetHumanReadableState(CMasternode::PRE_ENABLED), "PRE_ENABLED");
    BOOST_CHECK_EQUAL(CMasternode::GetHumanReadableState(CMasternode::ENABLED), "ENABLED");
    BOOST_CHECK_EQUAL(CMasternode::GetHumanReadableState(CMasternode::PRE_RESIGNED), "PRE_RESIGNED");
    BOOST_CHECK_EQUAL(CMasternode::GetHumanReadableState(CMasternode::RESIGNED), "RESIGNED");
    BOOST_CHECK_EQUAL(CMasternode::GetHumanReadableState(CMasternode::TRANSFERRING), "TRANSFERRING");
    BOOST_CHECK_EQUAL(CMasternode::GetHumanReadableState(CMasternode::UNKNOWN), "UNKNOWN");

    BOOST_CHECK_EQUAL(CMasternode::GetTimelockToString(CMasternode::ZEROYEAR), "NONE");
    BOOST_CHECK_EQUAL(CMasternode::GetTimelockToString(CMasternode::FIVEYEAR), "FIVEYEARTIMELOCK");
    BOOST_CHECK_EQUAL(CMasternode::GetTimelockToString(CMasternode::TENYEAR), "TENYEARTIMELOCK");

    // 3. Equality / inequality operators
    CMasternode a, b;
    BOOST_CHECK(a == b);
    BOOST_CHECK(!(a != b));
    b.mintedBlocks = 5;
    BOOST_CHECK(a != b);
    BOOST_CHECK(!(a == b));

    // 4. CreateMasternode validation errors & success
    const CKeyID owner1 = MakeMnKeyID(0x01);
    const CKeyID oper1 = MakeMnKeyID(0x02);
    const CKeyID owner2 = MakeMnKeyID(0x03);
    const CKeyID oper2 = MakeMnKeyID(0x04);
    const uint256 mnId1 = NextMnTestTx();
    const uint256 mnId2 = NextMnTestTx();

    {
        CMasternode bad;
        bad.ownerType = 2;  // invalid (only 1 or 4 allowed)
        bad.operatorType = 1;
        bad.ownerAuthAddress = owner1;
        bad.operatorAuthAddress = oper1;
        BOOST_CHECK(!mnview.CreateMasternode(mnId1, bad, 0).ok);

        bad.ownerType = 1;
        bad.operatorType = 9;
        BOOST_CHECK(!mnview.CreateMasternode(mnId1, bad, 0).ok);

        bad.operatorType = 1;
        bad.ownerAuthAddress.SetNull();
        BOOST_CHECK(!mnview.CreateMasternode(mnId1, bad, 0).ok);
    }

    const int createHeight = consensus.DF10EunosPayaHeight + 10;
    CMasternode mn1;
    mn1.ownerType = 1;
    mn1.ownerAuthAddress = owner1;
    mn1.operatorType = 4;
    mn1.operatorAuthAddress = oper1;
    mn1.creationHeight = createHeight;
    mn1.version = CMasternode::VERSION0;
    BOOST_REQUIRE(mnview.CreateMasternode(mnId1, mn1, CMasternode::FIVEYEAR).ok);

    // Duplicate ID / owner / operator rejected
    BOOST_CHECK(!mnview.CreateMasternode(mnId1, mn1, 0).ok);
    {
        CMasternode dupOwner = mn1;
        dupOwner.operatorAuthAddress = oper2;
        BOOST_CHECK(!mnview.CreateMasternode(mnId2, dupOwner, 0).ok);

        CMasternode dupOper = mn1;
        dupOper.ownerAuthAddress = owner2;
        BOOST_CHECK(!mnview.CreateMasternode(mnId2, dupOper, 0).ok);
    }

    // Lookups & minted counters
    BOOST_REQUIRE(mnview.GetMasternode(mnId1).has_value());
    BOOST_CHECK(*mnview.GetMasternodeIdByOwner(owner1) == mnId1);
    BOOST_CHECK(*mnview.GetMasternodeIdByOperator(oper1) == mnId1);
    mnview.IncrementMintedBy(mnId1);
    BOOST_CHECK_EQUAL(mnview.GetMasternode(mnId1)->mintedBlocks, 1u);
    mnview.DecrementMintedBy(mnId1);
    BOOST_CHECK_EQUAL(mnview.GetMasternode(mnId1)->mintedBlocks, 0u);

    int mnCount = 0;
    mnview.ForEachMasternode([&](const uint256 &, CLazySerialize<CMasternode>) {
        ++mnCount;
        return true;
    });
    BOOST_CHECK_GE(mnCount, 1);

    // 5. State transitions & IsActive
    const int actDelay = GetMnActivationDelay(createHeight);
    BOOST_CHECK_EQUAL(mn1.GetState(createHeight - 1, mnview), CMasternode::UNKNOWN);
    BOOST_CHECK_EQUAL(mn1.GetState(createHeight, mnview), CMasternode::PRE_ENABLED);
    BOOST_CHECK(!mn1.IsActive(createHeight, mnview));
    BOOST_CHECK_EQUAL(mn1.GetState(createHeight + actDelay, mnview), CMasternode::ENABLED);
    BOOST_CHECK(mn1.IsActive(createHeight + actDelay, mnview));

    // Genesis special case (creationHeight == 0) is immediately ENABLED
    CMasternode genesisMn = mn1;
    genesisMn.creationHeight = 0;
    BOOST_CHECK_EQUAL(genesisMn.GetState(0, mnview), CMasternode::ENABLED);

    // PendingHeight forces TRANSFERRING
    mnview.SetForcedRewardAddress(mnId1, mn1, PKHashType, MakeMnKeyID(0x05), createHeight + actDelay);
    BOOST_CHECK_EQUAL(mn1.GetState(createHeight + actDelay, mnview), CMasternode::TRANSFERRING);
    BOOST_CHECK(mnview.GetPendingHeight(owner1).has_value());
    int pendingCount = 0;
    mnview.ForEachPendingHeight([&](const CKeyID &, const uint32_t &) {
        ++pendingCount;
        return true;
    });
    BOOST_CHECK_EQUAL(pendingCount, 1);
    mnview.ErasePendingHeight(owner1);
    BOOST_CHECK(!mnview.GetPendingHeight(owner1).has_value());

    // UpdateMasternodeOwner updates Owner index
    mnview.UpdateMasternodeOwner(mnId1, mn1, 4, owner2);
    BOOST_CHECK(!mnview.GetMasternodeIdByOwner(owner1).has_value());
    BOOST_CHECK(*mnview.GetMasternodeIdByOwner(owner2) == mnId1);

    // CanSpend checks
    BOOST_CHECK(mnview.CanSpend(NextMnTestTx(), createHeight + actDelay));           // non-MN txid
    BOOST_CHECK(!mnview.CanSpend(mnId1, createHeight + actDelay));                  // ENABLED -> cannot spend
    // Resigned node can be spent only after resignDelay
    CMasternode resignedMn;
    resignedMn.ownerType = 1;
    resignedMn.ownerAuthAddress = MakeMnKeyID(0x06);
    resignedMn.operatorType = 1;
    resignedMn.operatorAuthAddress = MakeMnKeyID(0x07);
    resignedMn.creationHeight = 10;
    resignedMn.resignHeight = 100;
    const uint256 resignedId = NextMnTestTx();
    BOOST_REQUIRE(mnview.CreateMasternode(resignedId, resignedMn, 0).ok);
    const int resignDelay = GetMnResignDelay(100);
    BOOST_CHECK(!mnview.CanSpend(resignedId, 100));                                 // PRE_RESIGNED
    BOOST_CHECK(mnview.CanSpend(resignedId, 100 + resignDelay + 1));                // RESIGNED

    // 6. Block times (non-subnode & subnode; queries look strictly below `height`)
    mnview.SetMasternodeLastBlockTime(oper1, 200, 123456);
    BOOST_CHECK_EQUAL(mnview.GetMasternodeLastBlockTime(oper1, 201).value_or(0), 123456);
    int minterEntries = 0;
    mnview.ForEachMinterNode([&](const MNBlockTimeKey &, CLazySerialize<int64_t>) {
        ++minterEntries;
        return true;
    });
    BOOST_CHECK_GE(minterEntries, 1);
    mnview.EraseMasternodeLastBlockTime(mnId1, 200);

    for (uint8_t s = 0; s < SUBNODE_COUNT; ++s) {
        mnview.SetSubNodesBlockTime(oper1, 300, s, 5000 + s);
    }
    auto subTimes = mnview.GetSubNodesBlockTime(oper1, 301);
    BOOST_REQUIRE_EQUAL(subTimes.size(), SUBNODE_COUNT);
    BOOST_CHECK_EQUAL(subTimes[0], 5000);
    BOOST_CHECK_EQUAL(subTimes[3], 5003);
    int subEntries = 0;
    mnview.ForEachSubNode([&](const SubNodeBlockTimeKey &, CLazySerialize<int64_t>) {
        ++subEntries;
        return true;
    });
    BOOST_CHECK_GE(subEntries, SUBNODE_COUNT);
    mnview.EraseSubNodesLastBlockTime(mnId1, 300);

    // 7. Auxiliary views: LastHeight, FoundationsDebt, TeamView, AnchorRewards, AnchorConfirms, Settings, DbVersion
    mnview.SetLastHeight(777);
    BOOST_CHECK_EQUAL(mnview.GetLastHeight(), 777);

    mnview.SetFoundationsDebt(42 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetFoundationsDebt(), 42 * COIN);

    mnview.SetDbVersion(3);
    BOOST_CHECK_EQUAL(mnview.GetDbVersion(), 3);

    CTeamView::CTeam teamA{owner1};
    CTeamView::CTeam teamB{owner2};
    mnview.SetTeam(teamA);
    // Below Dakota or non-interval height is ignored
    mnview.SetAnchorTeams(teamA, teamB, 0);
    const int teamInterval = consensus.mn.anchoringTeamChange;
    const int teamHeight = ((consensus.DF6DakotaHeight / teamInterval) + 2) * teamInterval;
    mnview.SetAnchorTeams(teamA, teamB, teamHeight + 1);
    mnview.SetAnchorTeams(teamA, teamB, teamHeight);
    BOOST_REQUIRE(mnview.GetAuthTeam(teamHeight).has_value());
    BOOST_REQUIRE(mnview.GetConfirmTeam(teamHeight).has_value());
    BOOST_CHECK(*mnview.GetAuthTeam(teamHeight) == teamA);
    BOOST_CHECK(*mnview.GetConfirmTeam(teamHeight) == teamB);

    const uint256 btcHash = NextMnTestTx();
    const uint256 rewardHash = NextMnTestTx();
    mnview.AddRewardForAnchor(btcHash, rewardHash);
    BOOST_CHECK(mnview.GetRewardForAnchor(btcHash).value_or(uint256()) == rewardHash);
    int anchorRewards = 0;
    mnview.ForEachAnchorReward([&](const uint256 &, CLazySerialize<uint256>) {
        ++anchorRewards;
        return true;
    });
    BOOST_CHECK_GE(anchorRewards, 1);
    mnview.RemoveRewardForAnchor(btcHash);
    BOOST_CHECK(!mnview.GetRewardForAnchor(btcHash).has_value());

    CAnchorConfirmDataPlus confirmData;
    confirmData.btcTxHash = NextMnTestTx();
    confirmData.anchorHeight = 100;
    mnview.AddAnchorConfirmData(confirmData);
    int confirmCount = 0;
    mnview.ForEachAnchorConfirmData([&](const uint256 &, CLazySerialize<CAnchorConfirmDataPlus>) {
        ++confirmCount;
        return true;
    });
    BOOST_CHECK_GE(confirmCount, 1);
    mnview.EraseAnchorConfirmData(confirmData.btcTxHash);

    mnview.SetDexStatsEnabled(true);
    BOOST_CHECK_EQUAL(mnview.GetDexStatsEnabled().value_or(false), true);
    mnview.SetDexStatsLastHeight(999);
    BOOST_CHECK_EQUAL(mnview.GetDexStatsLastHeight().value_or(0), 999);

    std::set<CScript> rewardAddrs{MakeP2PKH(owner1)};
    mnview.SettingsSetRewardAddresses(rewardAddrs);
    BOOST_REQUIRE(mnview.SettingsGetRewardAddresses().has_value());
    BOOST_CHECK_EQUAL(mnview.SettingsGetRewardAddresses()->count(MakeP2PKH(owner1)), 1u);

    // 8. GetTokenGuessId, AreTokensLocked, and Governance attribute helpers
    const DCT_ID tokId = CreateMnTestToken(mnview, "DTEST");
    DCT_ID guessedId{999};
    BOOST_CHECK(mnview.GetTokenGuessId("0", guessedId).has_value());
    BOOST_CHECK_EQUAL(guessedId.v, 0u);
    BOOST_CHECK(mnview.GetTokenGuessId("DTEST", guessedId).has_value());
    BOOST_CHECK_EQUAL(guessedId.v, tokId.v);
    BOOST_CHECK(mnview.GetTokenGuessId(std::to_string(tokId.v), guessedId).has_value());
    BOOST_CHECK_EQUAL(guessedId.v, tokId.v);
    BOOST_CHECK(!mnview.GetTokenGuessId("NONEXISTENT_SYMBOL", guessedId).has_value());

    BOOST_CHECK(!mnview.AreTokensLocked({tokId.v}));
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, tokId.v}, true);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
        BOOST_CHECK(mnview.AreTokensLocked({tokId.v}));
    }

    BOOST_CHECK_GT(mnview.GetVotingPeriodFromAttributes(), 0u);
    BOOST_CHECK_GT(mnview.GetEmergencyPeriodFromAttributes(CProposalType::VoteOfConfidence), 0u);
    BOOST_CHECK_GT(mnview.GetApprovalThresholdFromAttributes(CProposalType::CommunityFundProposal), 0);
    BOOST_CHECK_GT(mnview.GetApprovalThresholdFromAttributes(CProposalType::VoteOfConfidence), 0);
    BOOST_CHECK_GT(mnview.GetQuorumFromAttributes(CProposalType::CommunityFundProposal, false), 0);
    BOOST_CHECK_GT(mnview.GetQuorumFromAttributes(CProposalType::VoteOfConfidence, true), 0);
    BOOST_CHECK_GE(mnview.GetFeeBurnPctFromAttributes(), 0);

    // GetProposalCreationFee: CFP minimum vs percentage, VOC normal vs emergency, unknown type -> -1
    {
        CCreateProposalMessage cfpSmall;
        cfpSmall.type = static_cast<uint8_t>(CProposalType::CommunityFundProposal);
        cfpSmall.nAmount = 1 * COIN;
        BOOST_CHECK_EQUAL(GetProposalCreationFee(0, mnview, cfpSmall), consensus.props.cfp.minimumFee);

        CCreateProposalMessage cfpLarge;
        cfpLarge.type = static_cast<uint8_t>(CProposalType::CommunityFundProposal);
        cfpLarge.nAmount = 1000000 * COIN;
        BOOST_CHECK_GT(GetProposalCreationFee(0, mnview, cfpLarge), consensus.props.cfp.minimumFee);

        CCreateProposalMessage vocNorm;
        vocNorm.type = static_cast<uint8_t>(CProposalType::VoteOfConfidence);
        vocNorm.options = 0;
        BOOST_CHECK_EQUAL(GetProposalCreationFee(0, mnview, vocNorm), consensus.props.voc.fee);

        CCreateProposalMessage vocEmerg;
        vocEmerg.type = static_cast<uint8_t>(CProposalType::VoteOfConfidence);
        vocEmerg.options = static_cast<uint8_t>(CProposalOption::Emergency);
        BOOST_CHECK_EQUAL(GetProposalCreationFee(0, mnview, vocEmerg), consensus.props.voc.emergencyFee);

        CCreateProposalMessage badType;
        badType.type = 99;
        BOOST_CHECK_EQUAL(GetProposalCreationFee(0, mnview, badType), -1);
    }
}

BOOST_AUTO_TEST_CASE(masternode_consensus_create_validation_and_heights) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF7DakotaCrescentHeight = 100;
    consensus.DF8EunosHeight = 200;
    consensus.DF10EunosPayaHeight = 300;
    consensus.DF11FortCanningHeight = 400;

    auto runCreate = [&](const CCreateMasterNodeMessage &msg,
                         const CTransaction &tx,
                         uint32_t height,
                         uint64_t time = 10000) -> Res {
        BlockContext blockCtx{height, time, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx};
        return CMasternodesConsensus{blockCtx, txCtx}(msg);
    };

    const CKeyID owner1 = MakeMnKeyID(0x11);
    const CKeyID oper1 = MakeMnKeyID(0x12);
    const CScript owner1Spk = MakeP2PKH(owner1);

    CCreateMasterNodeMessage msg;
    msg.operatorType = 1;
    msg.operatorAuthAddress = oper1;
    msg.timelock = 0;

    const CAmount fee = GetMnCreationFee(300);
    const CAmount coll = GetMnCollateralAmount(300);

    // 1. CheckMasternodeCreationTx error branches
    {
        CMutableTransaction oneOut;
        oneOut.vout.emplace_back(fee, CScript() << OP_RETURN);
        BOOST_CHECK(!runCreate(msg, CTransaction(oneOut), 300).ok);

        auto lowFee = MakeCreateMnTx(coins, owner1Spk, fee - 1, coll);
        BOOST_CHECK(!runCreate(msg, CTransaction(lowFee), 300).ok);

        auto badFeeToken = MakeCreateMnTx(coins, owner1Spk, fee, coll, true, DCT_ID{1}, DCT_ID{0});
        BOOST_CHECK(!runCreate(msg, CTransaction(badFeeToken), 300).ok);

        auto badCollAmt = MakeCreateMnTx(coins, owner1Spk, fee, coll - 1);
        BOOST_CHECK(!runCreate(msg, CTransaction(badCollAmt), 300).ok);

        auto badCollToken = MakeCreateMnTx(coins, owner1Spk, fee, coll, true, DCT_ID{0}, DCT_ID{1});
        BOOST_CHECK(!runCreate(msg, CTransaction(badCollToken), 300).ok);
    }

    // 2. Owner auth required at/after DF8EunosHeight
    {
        auto noAuthTx = MakeCreateMnTx(coins, owner1Spk, fee, coll, /*addOwnerAuth=*/false);
        auto res = runCreate(msg, CTransaction(noAuthTx), 200);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, "masternode creation needs owner auth");
    }

    // 3. Timelock rules before and at/after DF10EunosPayaHeight
    {
        CCreateMasterNodeMessage tlMsg = msg;
        tlMsg.timelock = CMasternode::FIVEYEAR;
        auto tx = MakeCreateMnTx(coins, owner1Spk, fee, coll);
        auto res = runCreate(tlMsg, CTransaction(tx), 299);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, "collateral timelock cannot be set below EunosPaya");

        tlMsg.timelock = 123;  // invalid value
        res = runCreate(tlMsg, CTransaction(tx), 300);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, "Timelock must be set to either 0, 5 or 10 years");
    }

    // 4. Create at DF7DakotaCrescentHeight (sets non-subnode block time, version PRE_FORT_CANNING)
    {
        const CKeyID ownerD7 = MakeMnKeyID(0x13);
        const CKeyID operD7 = MakeMnKeyID(0x14);
        CCreateMasterNodeMessage m7{1, operD7, 0};
        const CTransaction tx7(MakeCreateMnTx(coins, MakeP2PKH(ownerD7), fee, GetMnCollateralAmount(150)));
        auto res = runCreate(m7, tx7, 150, 7777);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        auto mn = mnview.GetMasternode(tx7.GetHash());
        BOOST_REQUIRE(mn.has_value());
        BOOST_CHECK_EQUAL(mn->ownerType, 1);
        BOOST_CHECK_EQUAL(mn->version, CMasternode::PRE_FORT_CANNING);
        BOOST_CHECK_EQUAL(mnview.GetMasternodeLastBlockTime(operD7, 151).value_or(0), 7777);
    }

    // 5. Create at DF11FortCanningHeight with P2WPKH owner and TENYEAR timelock (sets subnode times + VERSION0)
    {
        const CKeyID ownerFc = MakeMnKeyID(0x15);
        const CKeyID operFc = MakeMnKeyID(0x16);
        CCreateMasterNodeMessage mFc{4, operFc, CMasternode::TENYEAR};
        const CTransaction txFc(MakeCreateMnTx(coins, MakeP2WPKH(ownerFc), fee, coll));
        auto res = runCreate(mFc, txFc, 400, 8888);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        auto mn = mnview.GetMasternode(txFc.GetHash());
        BOOST_REQUIRE(mn.has_value());
        BOOST_CHECK_EQUAL(mn->ownerType, 4);
        BOOST_CHECK_EQUAL(mn->version, CMasternode::VERSION0);
        auto subTimes = mnview.GetSubNodesBlockTime(operFc, 401);
        BOOST_REQUIRE_EQUAL(subTimes.size(), SUBNODE_COUNT);
        BOOST_CHECK_EQUAL(subTimes[0], 8888);
    }

    // 6. Pending new collateral duplicate check in ForEachNewCollateral -> CustomTxErrCodes::Fatal
    {
        const CKeyID existingOwner = MakeMnKeyID(0x17);
        const CKeyID existingOper = MakeMnKeyID(0x18);
        const CKeyID pendingOwner = MakeMnKeyID(0x19);
        const uint256 existingId = NextMnTestTx();
        CMasternode existing;
        existing.ownerType = 1;
        existing.ownerAuthAddress = existingOwner;
        existing.operatorType = 1;
        existing.operatorAuthAddress = existingOper;
        existing.creationHeight = 10;
        BOOST_REQUIRE(mnview.CreateMasternode(existingId, existing, 0).ok);

        const uint256 pendingCollTx = NextMnTestTx();
        AddCoinToCache(coins, pendingCollTx, 1, MakeP2PKH(pendingOwner), coll);
        mnview.UpdateMasternodeCollateral(existingId, existing, pendingCollTx, 410);

        // Attempt to create a new MN using `pendingOwner` while pending collateral is active
        CCreateMasterNodeMessage mDup{1, MakeMnKeyID(0x1A), 0};
        const CTransaction txDup(MakeCreateMnTx(coins, MakeP2PKH(pendingOwner), fee, coll));
        auto res = runCreate(mDup, txDup, 411);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.code, static_cast<uint32_t>(CustomTxErrCodes::Fatal));
        BOOST_CHECK_EQUAL(res.msg, "Masternode exist with that owner address pending");
    }
}

BOOST_AUTO_TEST_CASE(masternode_consensus_resign_paths) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    const Consensus::Params &consensus = Params().GetConsensus();

    auto runResign = [&](const CResignMasterNodeMessage &msg, const CTransaction &tx, uint32_t height) -> Res {
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx};
        return CMasternodesConsensus{blockCtx, txCtx}(msg);
    };

    const CKeyID owner1 = MakeMnKeyID(0x21);
    const CKeyID oper1 = MakeMnKeyID(0x22);
    const CScript owner1Spk = MakeP2PKH(owner1);
    const uint256 mnId = NextMnTestTx();

    auto makeResignMsg = [](const uint256 &id) {
        CResignMasterNodeMessage m;
        static_cast<uint256 &>(m) = id;
        return m;
    };

    // 1. Unknown masternode ID
    {
        const CTransaction tx(MakeCollateralAuthTx(coins, mnId, owner1Spk));
        auto res = runResign(makeResignMsg(mnId), tx, consensus.DF10EunosPayaHeight + 100);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::MNInvalid(mnId.ToString()).msg);
    }

    // Create zero-timelock MN after DF10
    const int createHeight = consensus.DF10EunosPayaHeight + 10;
    const int enabledHeight = createHeight + GetMnActivationDelay(createHeight) + 1;
    CMasternode mn;
    mn.ownerType = 1;
    mn.ownerAuthAddress = owner1;
    mn.operatorType = 1;
    mn.operatorAuthAddress = oper1;
    mn.creationHeight = createHeight;
    mn.version = CMasternode::VERSION0;
    BOOST_REQUIRE(mnview.CreateMasternode(mnId, mn, CMasternode::ZEROYEAR).ok);
    AddCoinToCache(coins, mnId, 1, owner1Spk, GetMnCollateralAmount(createHeight));

    // 2. Missing collateral auth
    {
        CMutableTransaction wrongAuth;
        const uint256 prev = NextMnTestTx();
        AddCoinToCache(coins, prev, 0, MakeP2PKH(MakeMnKeyID(0x2F)), COIN);
        wrongAuth.vin.emplace_back(COutPoint(prev, 0));
        wrongAuth.vout.emplace_back(0, CScript() << OP_RETURN);
        auto res = runResign(makeResignMsg(mnId), CTransaction(wrongAuth), enabledHeight);
        BOOST_CHECK(!res.ok);
    }

    // 3. Post-DF10: resigning PRE_ENABLED fails
    {
        const CTransaction tx(MakeCollateralAuthTx(coins, mnId, owner1Spk));
        auto res = runResign(makeResignMsg(mnId), tx, createHeight);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("ENABLED") != std::string::npos);
    }

    // 4. Post-DF10: resigning ENABLED zero-timelock succeeds
    {
        const CTransaction tx(MakeCollateralAuthTx(coins, mnId, owner1Spk));
        auto res = runResign(makeResignMsg(mnId), tx, enabledHeight);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        auto updated = mnview.GetMasternode(mnId);
        BOOST_REQUIRE(updated.has_value());
        BOOST_CHECK_EQUAL(updated->resignHeight, enabledHeight);
        BOOST_CHECK(updated->resignTx == tx.GetHash());
    }

    // 5. Resigning a timelocked MN before expiration fails (and missing chain history returns error)
    {
        const CKeyID ownerTL = MakeMnKeyID(0x23);
        const CKeyID operTL = MakeMnKeyID(0x24);
        const CScript ownerTLSpk = MakeP2PKH(ownerTL);
        const uint256 mnTLId = NextMnTestTx();
        CMasternode mnTL;
        mnTL.ownerType = 1;
        mnTL.ownerAuthAddress = ownerTL;
        mnTL.operatorType = 1;
        mnTL.operatorAuthAddress = operTL;
        // creationHeight = 0 ensures ::ChainActive()[0] exists and node is ENABLED at low heights
        mnTL.creationHeight = 0;
        mnTL.version = CMasternode::VERSION0;
        BOOST_REQUIRE(mnview.CreateMasternode(mnTLId, mnTL, CMasternode::FIVEYEAR).ok);
        AddCoinToCache(coins, mnTLId, 1, ownerTLSpk, GetMnCollateralAmount(createHeight));

        const CTransaction tx(MakeCollateralAuthTx(coins, mnTLId, ownerTLSpk));
        // Below resignDelay -> GetTimelock returns FIVEYEAR -> rejected as before expiration
        const int lowHeight = std::min(5, GetMnResignDelay(5) - 1);
        auto resEarly = runResign(makeResignMsg(mnTLId), tx, lowHeight);
        BOOST_CHECK(!resEarly.ok);
        BOOST_CHECK_EQUAL(resEarly.msg, "Trying to resign masternode before timelock expiration.");

        // Above resignDelay without chain blocks -> GetTimelock returns std::nullopt
        const int highHeight = GetMnResignDelay(enabledHeight) + 20;
        auto resMissing = runResign(makeResignMsg(mnTLId), tx, highHeight);
        BOOST_CHECK(!resMissing.ok);
        BOOST_CHECK_EQUAL(resMissing.msg, "Failed to get timelock for masternode");
    }
}

BOOST_AUTO_TEST_CASE(masternode_consensus_update_owner_operator_reward_paths) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    const int createHeight = consensus.DF10EunosPayaHeight + 10;
    const int enabledHeight = createHeight + GetMnActivationDelay(createHeight) + 10;
    consensus.DF22MetachainHeight = enabledHeight + 100;
    const uint32_t postDf22Height = static_cast<uint32_t>(consensus.DF22MetachainHeight);

    auto runUpdate = [&](const CUpdateMasterNodeMessage &msg, const CTransaction &tx, uint32_t height) -> Res {
        CCustomCSView tmpView(mnview);
        BlockContext blockCtx{height, 10000, consensus, &tmpView};
        TransactionContext txCtx{coins, tx, blockCtx};
        return CMasternodesConsensus{blockCtx, txCtx}(msg);
    };

    const CKeyID owner1 = MakeMnKeyID(0x31);
    const CKeyID oper1 = MakeMnKeyID(0x32);
    const CScript owner1Spk = MakeP2PKH(owner1);
    const uint256 mnId = NextMnTestTx();

    const CAmount coll = GetMnCollateralAmount(enabledHeight);

    CMasternode mn;
    mn.ownerType = 1;
    mn.ownerAuthAddress = owner1;
    mn.operatorType = 1;
    mn.operatorAuthAddress = oper1;
    mn.creationHeight = createHeight;
    mn.version = CMasternode::VERSION0;
    BOOST_REQUIRE(mnview.CreateMasternode(mnId, mn, 0).ok);
    AddCoinToCache(coins, mnId, 1, owner1Spk, coll);

    const CTransaction authTx(MakeCollateralAuthTx(coins, mnId, owner1Spk));

    // 1. Empty updates, too many updates (>3), unknown mnId, missing auth, non-ENABLED state
    {
        CUpdateMasterNodeMessage emptyMsg{mnId, {}};
        BOOST_CHECK_EQUAL(runUpdate(emptyMsg, authTx, enabledHeight).msg, "No update arguments provided");

        CUpdateMasterNodeMessage tooMany{mnId, {{1, {1, {}}}, {2, {1, {}}}, {3, {1, {}}}, {4, {1, {}}}}};
        BOOST_CHECK_EQUAL(runUpdate(tooMany, authTx, enabledHeight).msg, "Too many updates provided");

        const uint256 unknownId = NextMnTestTx();
        CUpdateMasterNodeMessage unknownMsg{unknownId, {{static_cast<uint8_t>(UpdateMasternodeType::RemRewardAddress), {0, {}}}}};
        BOOST_CHECK_EQUAL(runUpdate(unknownMsg, authTx, enabledHeight).msg,
                          DeFiErrors::MNInvalidAltMsg(unknownId.ToString()).msg);

        // Missing auth
        CMutableTransaction badAuth;
        const uint256 p = NextMnTestTx();
        AddCoinToCache(coins, p, 0, MakeP2PKH(MakeMnKeyID(0x3F)), COIN);
        badAuth.vin.emplace_back(COutPoint(p, 0));
        badAuth.vout.emplace_back(0, CScript() << OP_RETURN);
        CUpdateMasterNodeMessage remMsg{mnId, {{static_cast<uint8_t>(UpdateMasternodeType::RemRewardAddress), {0, {}}}}};
        BOOST_CHECK(!runUpdate(remMsg, CTransaction(badAuth), enabledHeight).ok);

        // PRE_ENABLED state rejected
        BOOST_CHECK_EQUAL(runUpdate(remMsg, authTx, createHeight).msg,
                          DeFiErrors::MNStateNotEnabled(mnId.ToString()).msg);

        // Unknown update type rejected
        CUpdateMasterNodeMessage unknownType{mnId, {{99, {0, {}}}}};
        BOOST_CHECK_EQUAL(runUpdate(unknownType, authTx, enabledHeight).msg, "Unknown update type provided");
    }

    // 2. Feature attributes disabled -> each update type rejected
    EnableMnUpdateAttributes(mnview, /*owner=*/false, /*oper=*/false, /*reward=*/false);
    {
        const CKeyID newOper = MakeMnKeyID(0x33);
        CUpdateMasterNodeMessage mOwner{mnId, {{static_cast<uint8_t>(UpdateMasternodeType::OwnerAddress), {1, {}}}}};
        BOOST_CHECK_EQUAL(runUpdate(mOwner, authTx, enabledHeight).msg,
                          "Updating masternode owner address not currently enabled in attributes.");

        CUpdateMasterNodeMessage mOper{
            mnId, {{static_cast<uint8_t>(UpdateMasternodeType::OperatorAddress), {PKHashType, KeyIDToBytes(newOper)}}}};
        BOOST_CHECK_EQUAL(runUpdate(mOper, authTx, enabledHeight).msg,
                          "Updating masternode operator address not currently enabled in attributes.");

        CUpdateMasterNodeMessage mSetRew{
            mnId, {{static_cast<uint8_t>(UpdateMasternodeType::SetRewardAddress), {PKHashType, KeyIDToBytes(newOper)}}}};
        BOOST_CHECK_EQUAL(runUpdate(mSetRew, authTx, enabledHeight).msg,
                          "Updating masternode reward address not currently enabled in attributes.");

        CUpdateMasterNodeMessage mRemRew{mnId, {{static_cast<uint8_t>(UpdateMasternodeType::RemRewardAddress), {0, {}}}}};
        BOOST_CHECK_EQUAL(runUpdate(mRemRew, authTx, enabledHeight).msg,
                          "Updating masternode reward address not currently enabled in attributes.");
    }

    // 3. OperatorAddress update error branches & success
    EnableMnUpdateAttributes(mnview, /*owner=*/true, /*oper=*/true, /*reward=*/true);
    {
        const CKeyID newOper = MakeMnKeyID(0x34);
        // Duplicate operator update
        CUpdateMasterNodeMessage dupOper{
            mnId,
            {{static_cast<uint8_t>(UpdateMasternodeType::OperatorAddress), {PKHashType, KeyIDToBytes(newOper)}},
             {static_cast<uint8_t>(UpdateMasternodeType::OperatorAddress), {PKHashType, KeyIDToBytes(MakeMnKeyID(0x35))}}}};
        BOOST_CHECK_EQUAL(runUpdate(dupOper, authTx, enabledHeight).msg, "Multiple operator updates provided");

        // Bad address type (ScriptHashType)
        CUpdateMasterNodeMessage badType{
            mnId, {{static_cast<uint8_t>(UpdateMasternodeType::OperatorAddress), {ScriptHashType, KeyIDToBytes(newOper)}}}};
        BOOST_CHECK_EQUAL(runUpdate(badType, authTx, enabledHeight).msg,
                          "Operator address must be P2PKH or P2WPKH type");

        // Collision with existing owner/operator
        CUpdateMasterNodeMessage collision{
            mnId, {{static_cast<uint8_t>(UpdateMasternodeType::OperatorAddress), {PKHashType, KeyIDToBytes(owner1)}}}};
        BOOST_CHECK_EQUAL(runUpdate(collision, authTx, enabledHeight).msg,
                          "Masternode with that operator address already exists");

        // Valid operator update (on a snapshot view so mn remains ENABLED for subsequent tests)
        CCustomCSView tmpView(mnview);
        BlockContext blockCtx{static_cast<uint32_t>(enabledHeight), 10000, consensus, &tmpView};
        TransactionContext txCtx{coins, authTx, blockCtx};
        CUpdateMasterNodeMessage validOper{
            mnId, {{static_cast<uint8_t>(UpdateMasternodeType::OperatorAddress), {WitV0KeyHashType, KeyIDToBytes(newOper)}}}};
        auto res = CMasternodesConsensus{blockCtx, txCtx}(validOper);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(tmpView.GetMasternode(mnId)->operatorAuthAddress == newOper);
        BOOST_CHECK(tmpView.GetPendingHeight(owner1).has_value());
    }

    // 4. SetRewardAddress & RemRewardAddress error branches & success (pre-DF22 and post-DF22)
    {
        const CKeyID rewKey = MakeMnKeyID(0x36);
        // Pre-DF22 rejects P2SH
        CUpdateMasterNodeMessage p2shRew{
            mnId, {{static_cast<uint8_t>(UpdateMasternodeType::SetRewardAddress), {ScriptHashType, KeyIDToBytes(rewKey)}}}};
        BOOST_CHECK_EQUAL(runUpdate(p2shRew, authTx, enabledHeight).msg,
                          "Reward address must be P2PKH or P2WPKH type");

        // Post-DF22 accepts P2SH, rejects unknown type
        CUpdateMasterNodeMessage badRewType{
            mnId, {{static_cast<uint8_t>(UpdateMasternodeType::SetRewardAddress), {99, KeyIDToBytes(rewKey)}}}};
        BOOST_CHECK_EQUAL(runUpdate(badRewType, authTx, postDf22Height).msg,
                          "Reward address must be P2SH, P2PKH or P2WPKH type");

        // Duplicate reward updates (Set + Rem in same tx)
        CUpdateMasterNodeMessage dupRew{
            mnId,
            {{static_cast<uint8_t>(UpdateMasternodeType::SetRewardAddress), {PKHashType, KeyIDToBytes(rewKey)}},
             {static_cast<uint8_t>(UpdateMasternodeType::RemRewardAddress), {0, {}}}}};
        BOOST_CHECK_EQUAL(runUpdate(dupRew, authTx, postDf22Height).msg, "Multiple reward address updates provided");

        // Valid SetRewardAddress with SettingsSetRewardAddresses initialized (hits history tracking branch)
        {
            CCustomCSView tmpView(mnview);
            tmpView.SettingsSetRewardAddresses({});
            BlockContext blockCtx{postDf22Height, 10000, consensus, &tmpView};
            TransactionContext txCtx{coins, authTx, blockCtx};
            auto res = CMasternodesConsensus{blockCtx, txCtx}(p2shRew);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            auto updated = tmpView.GetMasternode(mnId);
            BOOST_REQUIRE(updated.has_value());
            BOOST_CHECK(updated->rewardAddress == rewKey);
            BOOST_CHECK_EQUAL(updated->rewardAddressType, ScriptHashType);
            BOOST_CHECK_EQUAL(tmpView.SettingsGetRewardAddresses()->size(), 1u);
        }

        // Valid RemRewardAddress
        {
            CCustomCSView tmpView(mnview);
            BlockContext blockCtx{postDf22Height, 10000, consensus, &tmpView};
            TransactionContext txCtx{coins, authTx, blockCtx};
            CUpdateMasterNodeMessage remRew{
                mnId, {{static_cast<uint8_t>(UpdateMasternodeType::RemRewardAddress), {0, {}}}}};
            auto res = CMasternodesConsensus{blockCtx, txCtx}(remRew);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            auto updated = tmpView.GetMasternode(mnId);
            BOOST_REQUIRE(updated.has_value());
            BOOST_CHECK(updated->rewardAddress.IsNull());
            BOOST_CHECK_EQUAL(updated->rewardAddressType, 0);
        }
    }

    // 5. OwnerAddress update error branches & success
    {
        const CKeyID newOwner = MakeMnKeyID(0x37);
        CUpdateMasterNodeMessage ownerMsg{mnId, {{static_cast<uint8_t>(UpdateMasternodeType::OwnerAddress), {1, {}}}}};

        // Missing previous collateral in tx.vin
        BOOST_CHECK_EQUAL(runUpdate(ownerMsg, authTx, postDf22Height).msg,
                          "Missing previous collateral from transaction inputs");

        // Missing new collateral output (vout.size() == 1)
        const CTransaction collInOnly(MakeCollateralAuthTx(coins, mnId, owner1Spk, /*spendCollateralInput=*/true));
        BOOST_CHECK_EQUAL(runUpdate(ownerMsg, collInOnly, postDf22Height).msg, "Missing new collateral output");

        // Non-P2PKH/P2WPKH vout[1] (P2SH)
        {
            CMutableTransaction mtx = MakeCollateralAuthTx(coins, mnId, owner1Spk, true);
            mtx.vout.emplace_back(coll, GetScriptForDestination(ScriptHash(CScript() << OP_TRUE)));
            BOOST_CHECK_EQUAL(runUpdate(ownerMsg, CTransaction(mtx), postDf22Height).msg,
                              "Owner address must be P2PKH or P2WPKH type");
        }

        // Wrong collateral amount
        {
            CMutableTransaction mtx = MakeCollateralAuthTx(coins, mnId, owner1Spk, true);
            mtx.vout.emplace_back(coll - 1, MakeP2PKH(newOwner));
            auto res = runUpdate(ownerMsg, CTransaction(mtx), postDf22Height);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("Incorrect collateral amount") != std::string::npos);
        }

        // Collision with existing owner/operator
        {
            CMutableTransaction mtx = MakeCollateralAuthTx(coins, mnId, owner1Spk, true);
            mtx.vout.emplace_back(coll, MakeP2PKH(oper1));
            BOOST_CHECK_EQUAL(runUpdate(ownerMsg, CTransaction(mtx), postDf22Height).msg,
                              "Masternode with collateral address as operator or owner already exists");
        }

        // Duplicate owner update in same tx
        {
            CMutableTransaction mtx = MakeCollateralAuthTx(coins, mnId, owner1Spk, true);
            mtx.vout.emplace_back(coll, MakeP2PKH(newOwner));
            CUpdateMasterNodeMessage dupOwner{
                mnId,
                {{static_cast<uint8_t>(UpdateMasternodeType::OwnerAddress), {1, {}}},
                 {static_cast<uint8_t>(UpdateMasternodeType::OwnerAddress), {1, {}}}}};
            // On a fresh view so first update doesn't mutate mnview
            CCustomCSView tmpView(mnview);
            BlockContext blockCtx{postDf22Height, 10000, consensus, &tmpView};
            const CTransaction tx(mtx);
            TransactionContext txCtx{coins, tx, blockCtx};
            auto res = CMasternodesConsensus{blockCtx, txCtx}(dupOwner);
            BOOST_CHECK_EQUAL(res.msg, "Multiple owner updates provided");
        }

        // Valid OwnerAddress update -> sets collateralTx and GetNewCollateral
        {
            CCustomCSView tmpView(mnview);
            CMutableTransaction mtx = MakeCollateralAuthTx(coins, mnId, owner1Spk, true);
            mtx.vout.emplace_back(coll, MakeP2PKH(newOwner));
            const CTransaction tx(mtx);
            BlockContext blockCtx{postDf22Height, 10000, consensus, &tmpView};
            TransactionContext txCtx{coins, tx, blockCtx};
            auto res = CMasternodesConsensus{blockCtx, txCtx}(ownerMsg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

            auto updated = tmpView.GetMasternode(mnId);
            BOOST_REQUIRE(updated.has_value());
            BOOST_CHECK(updated->collateralTx == tx.GetHash());
            auto newColl = tmpView.GetNewCollateral(tx.GetHash());
            BOOST_REQUIRE(newColl.has_value());
            BOOST_CHECK(newColl->masternodeID == mnId);

            // State is TRANSFERRING before blockHeight, PRE_ENABLED during activation delay, ENABLED after
            BOOST_CHECK_EQUAL(updated->GetState(postDf22Height, tmpView), CMasternode::TRANSFERRING);
            BOOST_CHECK_EQUAL(updated->GetState(newColl->blockHeight, tmpView), CMasternode::PRE_ENABLED);
            BOOST_CHECK_EQUAL(
                updated->GetState(newColl->blockHeight + GetMnActivationDelay(newColl->blockHeight), tmpView),
                CMasternode::ENABLED);
        }
    }
}

BOOST_AUTO_TEST_SUITE_END()
