// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <dfi/consensus/governance.h>
#include <dfi/consensus/proposals.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/govvariables/icx_takerfee_per_btc.h>
#include <dfi/govvariables/lp_splits.h>
#include <dfi/govvariables/oracle_block_interval.h>
#include <dfi/govvariables/oracle_deviation.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/proposals.h>
#include <key.h>
#include <key_io.h>
#include <script/standard.h>
#include <test/setup_common.h>
#include <univalue.h>

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

namespace {

uint256 NextGPTestTx() {
    static int counter = 51000;
    std::stringstream ss;
    ss << std::hex << counter++;
    return uint256S(ss.str());
}

CKey MakeGPKey(unsigned char seed) {
    CKey key;
    std::vector<unsigned char> secret(32, seed);
    key.Set(secret.begin(), secret.end(), true);
    return key;
}

CScript MakeGPKeyScript(unsigned char seed) {
    return GetScriptForDestination(PKHash(MakeGPKey(seed).GetPubKey()));
}

CScript GetGPFoundationScript() {
    const auto &members = Params().GetConsensus().foundationMembers;
    BOOST_REQUIRE(!members.empty());
    return *members.begin();
}

CTransaction MakeGPAuthTx(CCoinsViewCache &coins,
                          const CScript &authScript,
                          const uint256 &prevHash,
                          CAmount vout0Amount = 0,
                          DCT_ID vout0Token = DCT_ID{0}) {
    COutPoint out(prevHash, 0);
    coins.AddCoin(out, Coin(CTxOut(1000 * COIN, authScript, DCT_ID{0}), 1, false), false);
    CMutableTransaction mtx;
    mtx.vin.emplace_back(out);
    mtx.vout.emplace_back(vout0Amount, CScript() << OP_RETURN, vout0Token);
    return CTransaction(mtx);
}

Consensus::Params MakeGPConsensus() {
    return Params().GetConsensus();
}

uint32_t ActivePostForkHeight() {
    return static_cast<uint32_t>(Params().GetConsensus().DF24Height) + 1000;
}

std::shared_ptr<ATTRIBUTES> MakeAttributesVar(const std::string &key, const UniValue &val) {
    auto attr = std::make_shared<ATTRIBUTES>();
    UniValue obj(UniValue::VOBJ);
    obj.pushKV(key, val);
    auto res = attr->Import(obj);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return attr;
}

void EnableAttributeFlag(CCustomCSView &mnview, const CDataStructureV0 &key, bool enabled = true) {
    auto attrs = mnview.GetAttributes();
    attrs->SetValue(key, enabled);
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
}

void EnableOnChainGovernance(CCustomCSView &mnview) {
    EnableAttributeFlag(mnview, {AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovernanceEnabled}, true);
}

void EnableGovUnset(CCustomCSView &mnview) {
    EnableAttributeFlag(mnview, {AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovUnset}, true);
}

void SetGovHeightMinBlocks(CCustomCSView &mnview, uint64_t minBlocks) {
    auto attrs = mnview.GetAttributes();
    attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::GovernanceParam, DFIPKeys::GovHeightMinBlocks},
                    minBlocks);
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
}

void AddGovernanceMember(CCustomCSView &mnview, const CScript &member) {
    auto attrs = mnview.GetAttributes();
    CDataStructureV0 key{AttributeTypes::Param, ParamIDs::GovernanceParam, DFIPKeys::Members};
    auto members = attrs->GetValue(key, std::set<CScript>{});
    members.insert(member);
    attrs->SetValue(key, members);
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
}

uint256 CreateActiveMasternode(CCustomCSView &mnview,
                               const CKey &ownerKey,
                               int32_t creationHeight,
                               uint32_t mintedBlocks,
                               char ownerType = 1) {
    CMasternode mn;
    mn.ownerAuthAddress = ownerKey.GetPubKey().GetID();
    mn.ownerType = ownerType;
    mn.operatorAuthAddress = ownerKey.GetPubKey().GetID();
    mn.operatorType = ownerType;
    mn.creationHeight = creationHeight;
    mn.resignHeight = -1;
    mn.mintedBlocks = mintedBlocks;
    mn.version = CMasternode::VERSION0;
    uint256 mnId = NextGPTestTx();
    auto res = mnview.CreateMasternode(mnId, mn, CMasternode::ZEROYEAR);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return mnId;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(governance_proposals_consensus_tests, TestingSetup)

// =============================================================================
// CGovernanceConsensus: CGovernanceMessage
// =============================================================================

BOOST_AUTO_TEST_CASE(gov_message_auth_unregistered_and_basic_vars) {
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    auto consensus = MakeGPConsensus();
    const CScript foundation = GetGPFoundationScript();
    const CScript nonFoundation = MakeGPKeyScript(0x21);
    const uint32_t height = ActivePostForkHeight();
    mnview.SetLastHeight(height);

    // 1. Missing foundation auth
    {
        auto tx = MakeGPAuthTx(coins, nonFoundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceMessage msg;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 2. Null / unregistered variable
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceMessage msg;
        msg.govs["UNKNOWN_VAR"] = nullptr;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("does not registered") != std::string::npos);
    }

    // 3. Non-ATTRIBUTES Validate failure (ICX_TAKERFEE_PER_BTC <= 0)
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ICX_TAKERFEE_PER_BTC>();
        var->takerFeePerBTC = 0;
        CGovernanceMessage msg;
        msg.govs[var->GetName()] = var;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("ICX_TAKERFEE_PER_BTC") != std::string::npos);
    }

    // 4. Non-ATTRIBUTES valid apply & persistence
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ICX_TAKERFEE_PER_BTC>();
        var->takerFeePerBTC = 500000;
        CGovernanceMessage msg;
        msg.govs[var->GetName()] = var;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(mnview.ICXGetTakerFeePerBTC(), 500000);
        auto stored = mnview.GetVariable("ICX_TAKERFEE_PER_BTC");
        BOOST_REQUIRE(stored != nullptr);
    }
}

BOOST_AUTO_TEST_CASE(gov_message_oracle_block_interval_deferred_and_immediate) {
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    auto consensus = MakeGPConsensus();
    const CScript foundation = GetGPFoundationScript();

    // Set initial interval to 10
    BOOST_REQUIRE(mnview.SetIntervalBlock(10).ok);

    // Non-multiple height ((base + 3) % 10 != 0) -> stored as pending at next multiple
    const uint32_t baseHeight = (ActivePostForkHeight() / 10) * 10;
    {
        const uint32_t height = baseHeight + 3;
        mnview.SetLastHeight(height);
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ORACLE_BLOCK_INTERVAL>();
        var->blockInterval = 20;
        CGovernanceMessage msg;
        msg.govs[var->GetName()] = var;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        // Not applied immediately
        BOOST_CHECK_EQUAL(mnview.GetIntervalBlock(), 10u);
        auto stored = mnview.GetAllStoredVariables();
        BOOST_CHECK(!stored.empty());
    }

    // Exact multiple height ((base + 10) % 10 == 0) -> applied immediately
    {
        const uint32_t height = baseHeight + 10;
        mnview.SetLastHeight(height);
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ORACLE_BLOCK_INTERVAL>();
        var->blockInterval = 25;
        CGovernanceMessage msg;
        msg.govs[var->GetName()] = var;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(mnview.GetIntervalBlock(), 25u);
    }
}

BOOST_AUTO_TEST_CASE(gov_message_attributes_merge_and_error_paths) {
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    auto consensus = MakeGPConsensus();
    const CScript foundation = GetGPFoundationScript();
    const uint32_t height = ActivePostForkHeight();  // >= DF22MetachainHeight
    mnview.SetLastHeight(height);

    // 1. Empty ATTRIBUTES export after DF22 -> error
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto emptyAttr = std::make_shared<ATTRIBUTES>();
        CGovernanceMessage msg;
        msg.govs["ATTRIBUTES"] = emptyAttr;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Cannot export empty attribute map") != std::string::npos);
    }

    // 2. Invalid foundation member removal -> error
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto attr = std::make_shared<ATTRIBUTES>();
        CDataStructureV0 foundationMembers{AttributeTypes::Param, ParamIDs::Foundation, DFIPKeys::Members};
        attr->SetValue(foundationMembers, std::set<std::string>{"-not_a_valid_address"});
        CGovernanceMessage msg;
        msg.govs["ATTRIBUTES"] = attr;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 3. Invalid governance member removal -> error
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto attr = std::make_shared<ATTRIBUTES>();
        CDataStructureV0 governanceMembers{AttributeTypes::Param, ParamIDs::GovernanceParam, DFIPKeys::Members};
        attr->SetValue(governanceMembers, std::set<std::string>{"-not_a_valid_address"});
        CGovernanceMessage msg;
        msg.govs["ATTRIBUTES"] = attr;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 4. Valid ATTRIBUTES update merges into existing attributes
    {
        EnableGovUnset(mnview);
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto attr = MakeAttributesVar("v0/params/feature/gov", UniValue("true"));
        CGovernanceMessage msg;
        msg.govs["ATTRIBUTES"] = attr;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);

        auto stored = mnview.GetAttributes();
        CDataStructureV0 govKey{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovernanceEnabled};
        CDataStructureV0 unsetKey{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovUnset};
        BOOST_CHECK(stored->GetValue(govKey, false));
        BOOST_CHECK(stored->GetValue(unsetKey, false));
    }
}

// =============================================================================
// CGovernanceConsensus: CGovernanceUnsetMessage
// =============================================================================

BOOST_AUTO_TEST_CASE(gov_unset_message_paths) {
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    auto consensus = MakeGPConsensus();
    const CScript foundation = GetGPFoundationScript();
    const CScript nonFoundation = MakeGPKeyScript(0x22);
    const uint32_t height = ActivePostForkHeight();
    mnview.SetLastHeight(height);

    // 1. Non-foundation auth rejected
    {
        auto tx = MakeGPAuthTx(coins, nonFoundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetMessage msg;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("foundation member") != std::string::npos);
    }

    // 2. GovUnset disabled -> error
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetMessage msg;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("not currently enabled") != std::string::npos);
    }

    EnableGovUnset(mnview);

    // 3. Unregistered variable -> error
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetMessage msg;
        msg.govs["NON_EXISTENT_VAR"] = {};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("does not registered") != std::string::npos);
    }

    // 4. Erase error (LP_SPLITS with bad key)
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetMessage msg;
        msg.govs["LP_SPLITS"] = {"not_a_pool_id"};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("LP_SPLITS") != std::string::npos);
    }

    // 5. Valid unset of ICX_TAKERFEE_PER_BTC
    {
        ICX_TAKERFEE_PER_BTC feeVar;
        feeVar.takerFeePerBTC = 333333;
        BOOST_REQUIRE(feeVar.Apply(mnview, height).ok);
        BOOST_REQUIRE(mnview.SetVariable(feeVar).ok);
        BOOST_CHECK_EQUAL(mnview.ICXGetTakerFeePerBTC(), 333333);

        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetMessage msg;
        msg.govs["ICX_TAKERFEE_PER_BTC"] = {};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(mnview.ICXGetTakerFeePerBTC(), CICXMakeOffer::DEFAULT_TAKER_FEE_PER_BTC);
    }
}

// =============================================================================
// CGovernanceConsensus: CGovernanceHeightMessage, CGovernanceUnsetHeightMessage,
//                       CGovernanceClearHeightMessage
// =============================================================================

BOOST_AUTO_TEST_CASE(gov_height_unset_height_and_clear_height_paths) {
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    auto consensus = MakeGPConsensus();
    const CScript foundation = GetGPFoundationScript();
    const CScript nonAuth = MakeGPKeyScript(0x23);
    const CScript govMember = MakeGPKeyScript(0x24);
    const uint32_t height = ActivePostForkHeight();  // >= DF22MetachainHeight
    mnview.SetLastHeight(height);

    // --- CGovernanceHeightMessage ---
    // 1. Missing auth
    {
        auto tx = MakeGPAuthTx(coins, nonAuth, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ICX_TAKERFEE_PER_BTC>();
        var->takerFeePerBTC = 100000;
        CGovernanceHeightMessage msg{"ICX_TAKERFEE_PER_BTC", var, height + 20};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 2. startHeight <= height
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ICX_TAKERFEE_PER_BTC>();
        var->takerFeePerBTC = 100000;
        CGovernanceHeightMessage msg{"ICX_TAKERFEE_PER_BTC", var, height};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("startHeight must be above") != std::string::npos);
    }

    // 3. startHeight <= height + minBlocks
    SetGovHeightMinBlocks(mnview, 10);
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ICX_TAKERFEE_PER_BTC>();
        var->takerFeePerBTC = 100000;
        CGovernanceHeightMessage msg{"ICX_TAKERFEE_PER_BTC", var, height + 10};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("blocks above the current height") != std::string::npos);
    }

    // 4. ORACLE_BLOCK_INTERVAL rejected via setgovheight
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ORACLE_BLOCK_INTERVAL>();
        var->blockInterval = 15;
        CGovernanceHeightMessage msg{"ORACLE_BLOCK_INTERVAL", var, height + 20};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Cannot set via setgovheight") != std::string::npos);
    }

    // 5. Non-ATTRIBUTES validation failure
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ICX_TAKERFEE_PER_BTC>();
        var->takerFeePerBTC = 0;
        CGovernanceHeightMessage msg{"ICX_TAKERFEE_PER_BTC", var, height + 20};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 6. Non-ATTRIBUTES valid setgovheight
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto var = std::make_shared<ICX_TAKERFEE_PER_BTC>();
        var->takerFeePerBTC = 250000;
        CGovernanceHeightMessage msg{"ICX_TAKERFEE_PER_BTC", var, height + 20};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(!mnview.GetAllStoredVariables().empty());
    }

    // 7. ATTRIBUTES empty export rejected post-DF22
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto emptyAttr = std::make_shared<ATTRIBUTES>();
        CGovernanceHeightMessage msg{"ATTRIBUTES", emptyAttr, height + 20};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Cannot export empty attribute map") != std::string::npos);
    }

    // 8. ATTRIBUTES CanSetGov failure for governance member trying to set non-gov-delegated key
    AddGovernanceMember(mnview, govMember);
    {
        auto tx = MakeGPAuthTx(coins, govMember, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto attr = MakeAttributesVar("v0/params/feature/gov", UniValue("true"));
        CGovernanceHeightMessage msg{"ATTRIBUTES", attr, height + 20};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 9. ATTRIBUTES valid setgovheight (also exercises stored-vars cumulative import & TokenSplit pruning)
    {
        // Seed an earlier stored ATTRIBUTES entry and a past TokenSplit key (< startHeight)
        auto earlierAttr = MakeAttributesVar("v0/params/feature/gov", UniValue("true"));
        StoreGovVars({"ATTRIBUTES", earlierAttr, height + 15}, mnview);

        auto currentAttrs = mnview.GetAttributes();
        CDataStructureV0 pastSplit{AttributeTypes::Oracles, OracleIDs::Splits, height + 5};
        currentAttrs->SetValue(pastSplit, OracleSplits{{1, 2}});
        BOOST_REQUIRE(mnview.SetVariable(*currentAttrs).ok);

        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto nextAttr = MakeAttributesVar("v0/params/feature/gov-unset", UniValue("true"));
        CGovernanceHeightMessage msg{"ATTRIBUTES", nextAttr, height + 25};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
    }

    // --- CGovernanceUnsetHeightMessage ---
    // 1. Missing auth
    {
        auto tx = MakeGPAuthTx(coins, nonAuth, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetHeightMessage msg;
        msg.unsetHeight = height + 20;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 2. GovUnset disabled -> error
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetHeightMessage msg;
        msg.unsetHeight = height + 20;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("not currently enabled") != std::string::npos);
    }

    EnableGovUnset(mnview);

    // 3. unsetHeight <= height
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetHeightMessage msg;
        msg.unsetHeight = height;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("unsetHeight must be above") != std::string::npos);
    }

    // 4. unsetHeight <= height + minBlocks
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetHeightMessage msg;
        msg.unsetHeight = height + 10;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("blocks above the current height") != std::string::npos);
    }

    // 5. Governance member CanSetGov failure on ATTRIBUTES unset-height
    {
        auto tx = MakeGPAuthTx(coins, govMember, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetHeightMessage msg;
        msg.unsetHeight = height + 20;
        msg.govs["ATTRIBUTES"] = {"v0/params/feature/gov"};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 6. Unregistered variable -> error
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetHeightMessage msg;
        msg.unsetHeight = height + 20;
        msg.govs["NO_SUCH_VAR"] = {};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("does not registered") != std::string::npos);
    }

    // 7. Erase error on unset-height
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetHeightMessage msg;
        msg.unsetHeight = height + 20;
        msg.govs["LP_SPLITS"] = {"bad_id"};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 8. Valid unset-height stores pending unset vars
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceUnsetHeightMessage msg;
        msg.unsetHeight = height + 20;
        msg.govs["ICX_TAKERFEE_PER_BTC"] = {};
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(!mnview.GetAllUnsetStoredVariables().empty());
    }

    // --- CGovernanceClearHeightMessage ---
    // 1. Missing auth
    {
        auto tx = MakeGPAuthTx(coins, nonAuth, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceClearHeightMessage msg;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 2. Valid clear clears both stored and unset stored variables
    BOOST_REQUIRE(!mnview.GetAllStoredVariables().empty());
    BOOST_REQUIRE(!mnview.GetAllUnsetStoredVariables().empty());
    {
        auto tx = MakeGPAuthTx(coins, foundation, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CGovernanceClearHeightMessage msg;
        auto res = CGovernanceConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(mnview.GetAllStoredVariables().empty());
        BOOST_CHECK(mnview.GetAllUnsetStoredVariables().empty());
    }
}

// =============================================================================
// CProposalsConsensus: CCreateProposalMessage
// =============================================================================

BOOST_AUTO_TEST_CASE(proposals_create_validation_and_success_paths) {
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    auto consensus = MakeGPConsensus();
    const CScript proposer = MakeGPKeyScript(0x31);
    const CScript other = MakeGPKeyScript(0x32);
    const uint32_t height = ActivePostForkHeight();
    mnview.SetLastHeight(height);

    auto makeValidCFP = [&]() {
        CCreateProposalMessage msg;
        msg.type = static_cast<uint8_t>(CProposalType::CommunityFundProposal);
        msg.address = proposer;
        msg.nAmount = 100 * COIN;
        msg.nCycles = 2;
        msg.title = "Community Fund Proposal";
        msg.context = "https://example.org/cfp";
        msg.contextHash = "abcdef123456";
        msg.options = 0;
        return msg;
    };

    // 1. On-chain governance disabled -> error
    {
        auto msg = makeValidCFP();
        CAmount fee = GetProposalCreationFee(height, mnview, msg);
        auto tx = MakeGPAuthTx(coins, proposer, NextGPTestTx(), fee);
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("not enabled") != std::string::npos);
    }

    EnableOnChainGovernance(mnview);

    // 2. Unsupported proposal type
    {
        auto msg = makeValidCFP();
        msg.type = 0x7f;
        auto tx = MakeGPAuthTx(coins, proposer, NextGPTestTx(), COIN);
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("unsupported proposal type") != std::string::npos);
    }

    // 3. CFP without auth from proposal address
    {
        auto msg = makeValidCFP();
        CAmount fee = GetProposalCreationFee(height, mnview, msg);
        auto tx = MakeGPAuthTx(coins, other, NextGPTestTx(), fee);
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("proposal account") != std::string::npos);
    }

    // 4. Wrong creation fee & wrong token id
    {
        auto msg = makeValidCFP();
        CAmount fee = GetProposalCreationFee(height, mnview, msg);
        auto txBadFee = MakeGPAuthTx(coins, proposer, NextGPTestTx(), fee - 1);
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx1{coins, txBadFee, blockCtx, 1};
        auto res = CProposalsConsensus{blockCtx, txCtx1}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("wrong creation fee") != std::string::npos);

        auto txBadTok = MakeGPAuthTx(coins, proposer, NextGPTestTx(), fee, DCT_ID{1});
        TransactionContext txCtx2{coins, txBadTok, blockCtx, 1};
        res = CProposalsConsensus{blockCtx, txCtx2}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("wrong creation fee") != std::string::npos);
    }

    // 5. CFP field boundary checks (amount, title, context, contextHash, cycles, emergency)
    {
        auto runCFP = [&](CCreateProposalMessage msg) {
            CAmount fee = GetProposalCreationFee(height, mnview, msg);
            auto tx = MakeGPAuthTx(coins, proposer, NextGPTestTx(), fee);
            BlockContext blockCtx{height, 10000, consensus, &mnview};
            TransactionContext txCtx{coins, tx, blockCtx, 1};
            return CProposalsConsensus{blockCtx, txCtx}(msg);
        };

        auto mAmount = makeValidCFP();
        mAmount.nAmount = MAX_MONEY;
        BOOST_CHECK(runCFP(mAmount).msg.find("gain all money") != std::string::npos);

        auto mEmptyTitle = makeValidCFP();
        mEmptyTitle.title.clear();
        BOOST_CHECK(runCFP(mEmptyTitle).msg.find("title must not be empty") != std::string::npos);

        auto mLongTitle = makeValidCFP();
        mLongTitle.title.assign(MAX_PROPOSAL_TITLE_SIZE + 1, 'a');
        BOOST_CHECK(runCFP(mLongTitle).msg.find("title cannot be more") != std::string::npos);

        auto mEmptyCtx = makeValidCFP();
        mEmptyCtx.context.clear();
        BOOST_CHECK(runCFP(mEmptyCtx).msg.find("context must not be empty") != std::string::npos);

        auto mLongCtx = makeValidCFP();
        mLongCtx.context.assign(MAX_PROPOSAL_CONTEXT_SIZE + 1, 'b');
        BOOST_CHECK(runCFP(mLongCtx).msg.find("context cannot be more") != std::string::npos);

        auto mLongHash = makeValidCFP();
        mLongHash.contextHash.assign(MAX_PROPOSAL_CONTEXT_SIZE + 1, 'c');
        BOOST_CHECK(runCFP(mLongHash).msg.find("context hash cannot be more") != std::string::npos);

        auto mZeroCycles = makeValidCFP();
        mZeroCycles.nCycles = 0;
        BOOST_CHECK(runCFP(mZeroCycles).msg.find("proposal cycles can be between") != std::string::npos);

        auto mTooManyCycles = makeValidCFP();
        mTooManyCycles.nCycles = MAX_CYCLES + 1;
        BOOST_CHECK(runCFP(mTooManyCycles).msg.find("proposal cycles can be between") != std::string::npos);

        auto mEmergencyCFP = makeValidCFP();
        mEmergencyCFP.nCycles = 1;
        mEmergencyCFP.options = static_cast<uint8_t>(CProposalOption::Emergency);
        BOOST_CHECK(runCFP(mEmergencyCFP).msg.find("only vote of confidence") != std::string::npos);
    }

    // 6. Valid CFP creation succeeds
    {
        auto msg = makeValidCFP();
        CAmount fee = GetProposalCreationFee(height, mnview, msg);
        auto tx = MakeGPAuthTx(coins, proposer, NextGPTestTx(), fee);
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        auto prop = mnview.GetProposal(tx.GetHash());
        BOOST_REQUIRE(prop.has_value());
        BOOST_CHECK_EQUAL(prop->title, msg.title);
        BOOST_CHECK_EQUAL(prop->nAmount, msg.nAmount);
    }

    // 7. VoteOfConfidence error paths & valid standard/emergency VOC
    {
        auto makeVOC = [&](bool emergency) {
            CCreateProposalMessage msg;
            msg.type = static_cast<uint8_t>(CProposalType::VoteOfConfidence);
            msg.nAmount = 0;
            msg.nCycles = emergency ? 1 : VOC_CYCLES;
            msg.title = "Vote of Confidence";
            msg.context = "https://example.org/voc";
            msg.options = emergency ? static_cast<uint8_t>(CProposalOption::Emergency) : 0;
            return msg;
        };

        auto runVOC = [&](const CCreateProposalMessage &msg) {
            CAmount fee = GetProposalCreationFee(height, mnview, msg);
            auto tx = MakeGPAuthTx(coins, proposer, NextGPTestTx(), fee);
            BlockContext blockCtx{height, 10000, consensus, &mnview};
            TransactionContext txCtx{coins, tx, blockCtx, 1};
            return std::make_pair(CProposalsConsensus{blockCtx, txCtx}(msg), tx.GetHash());
        };

        auto vocAmount = makeVOC(false);
        vocAmount.nAmount = COIN;
        BOOST_CHECK(runVOC(vocAmount).first.msg.find("amount in vote of confidence") != std::string::npos);

        auto vocAddr = makeVOC(false);
        vocAddr.address = proposer;
        BOOST_CHECK(runVOC(vocAddr).first.msg.find("address should be empty") != std::string::npos);

        auto vocBadCycles = makeVOC(false);
        vocBadCycles.nCycles = VOC_CYCLES + 1;
        BOOST_CHECK(runVOC(vocBadCycles).first.msg.find("proposal cycles should be") != std::string::npos);

        auto vocBadEmergencyCycles = makeVOC(true);
        vocBadEmergencyCycles.nCycles = 2;
        BOOST_CHECK(runVOC(vocBadEmergencyCycles).first.msg.find("emergency proposal cycles must be 1") !=
                    std::string::npos);

        // Valid standard VOC
        auto [resStd, stdId] = runVOC(makeVOC(false));
        BOOST_CHECK_MESSAGE(resStd.ok, resStd.msg);
        BOOST_CHECK(mnview.GetProposal(stdId).has_value());

        // Valid emergency VOC
        auto [resEmg, emgId] = runVOC(makeVOC(true));
        BOOST_CHECK_MESSAGE(resEmg.ok, resEmg.msg);
        BOOST_CHECK(mnview.GetProposal(emgId).has_value());
    }

    // 8. DF25 guard: negative CFP amount rejected at/above DF25Height before fee check; legacy behavior pre-DF25
    {
        auto df25Consensus = consensus;
        df25Consensus.DF25Height = static_cast<int>(height);

        for (const CAmount negAmount : {CAmount{-1}, CAmount{-100 * COIN}}) {
            auto msg = makeValidCFP();
            msg.nAmount = negAmount;

            // Even with a matching legacy fee tx, post-DF25 must reject before CheckProposalTx/MultiplyAmounts.
            const CAmount legacyFee = GetProposalCreationFee(height, mnview, msg);
            auto postTx = MakeGPAuthTx(coins, proposer, NextGPTestTx(), legacyFee);
            BlockContext postBlockCtx{height, 10000, df25Consensus, &mnview};
            TransactionContext postTxCtx{coins, postTx, postBlockCtx, 1};
            auto postRes = CProposalsConsensus{postBlockCtx, postTxCtx}(msg);
            BOOST_CHECK(!postRes.ok);
            BOOST_CHECK(postRes.msg.find("proposal amount cannot be negative") != std::string::npos);
            BOOST_CHECK(!mnview.GetProposal(postTx.GetHash()).has_value());

            // Pre-DF25 (DF25Height - 1): negative amount is not rejected by the new DF25 check.
            auto preTx = MakeGPAuthTx(coins, proposer, NextGPTestTx(), legacyFee);
            BlockContext preBlockCtx{height - 1, 10000, df25Consensus, &mnview};
            TransactionContext preTxCtx{coins, preTx, preBlockCtx, 1};
            auto preRes = CProposalsConsensus{preBlockCtx, preTxCtx}(msg);
            BOOST_CHECK_MESSAGE(preRes.ok, preRes.msg);
            BOOST_CHECK(mnview.GetProposal(preTx.GetHash()).has_value());
        }
    }
}

// =============================================================================
// CProposalsConsensus: CProposalVoteMessage
// =============================================================================

BOOST_AUTO_TEST_CASE(proposals_vote_validation_and_success_paths) {
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    auto consensus = MakeGPConsensus();
    const CKey ownerKey = MakeGPKey(0x41);
    const CScript ownerScript = GetScriptForDestination(PKHash(ownerKey.GetPubKey()));
    const CScript otherScript = MakeGPKeyScript(0x42);
    const uint32_t height = ActivePostForkHeight();
    mnview.SetLastHeight(height);

    // 1. On-chain governance disabled -> error
    {
        auto tx = MakeGPAuthTx(coins, ownerScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{NextGPTestTx(), NextGPTestTx(), static_cast<uint8_t>(CProposalVoteType::VoteYes)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("not enabled") != std::string::npos);
    }

    EnableOnChainGovernance(mnview);

    // 2. Non-existent proposal -> error
    {
        auto tx = MakeGPAuthTx(coins, ownerScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{NextGPTestTx(), NextGPTestTx(), static_cast<uint8_t>(CProposalVoteType::VoteYes)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("does not exist") != std::string::npos);
    }

    // Create a valid active proposal
    CCreateProposalMessage createMsg;
    createMsg.type = static_cast<uint8_t>(CProposalType::VoteOfConfidence);
    createMsg.nAmount = 0;
    createMsg.nCycles = VOC_CYCLES;
    createMsg.title = "Vote Target";
    createMsg.context = "https://example.org/target";
    createMsg.options = 0;
    const uint256 propId = NextGPTestTx();
    BOOST_REQUIRE(mnview.CreateProposal(propId, height - 10, createMsg, COIN).ok);

    // Create a second proposal and mark it non-voting
    const uint256 closedPropId = NextGPTestTx();
    BOOST_REQUIRE(mnview.CreateProposal(closedPropId, height - 10, createMsg, COIN).ok);
    BOOST_REQUIRE(mnview.UpdateProposalStatus(closedPropId, height - 5, CProposalStatusType::Rejected).ok);

    // 3. Proposal not in voting period
    {
        auto tx = MakeGPAuthTx(coins, ownerScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{closedPropId, NextGPTestTx(), static_cast<uint8_t>(CProposalVoteType::VoteYes)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("not in voting period") != std::string::npos);
    }

    // 4. Non-existent masternode
    {
        auto tx = MakeGPAuthTx(coins, ownerScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{propId, NextGPTestTx(), static_cast<uint8_t>(CProposalVoteType::VoteYes)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("masternode") != std::string::npos);
    }

    // 5. Invalid masternode owner address type (written directly to storage)
    {
        const CKey badOwnerKey = MakeGPKey(0x43);
        CMasternode badMn;
        badMn.ownerAuthAddress = badOwnerKey.GetPubKey().GetID();
        badMn.ownerType = 0;
        badMn.operatorAuthAddress = badOwnerKey.GetPubKey().GetID();
        badMn.operatorType = 0;
        badMn.creationHeight = 1;
        badMn.resignHeight = -1;
        badMn.mintedBlocks = 5;
        badMn.version = CMasternode::VERSION0;
        uint256 badOwnerMn = NextGPTestTx();
        BOOST_REQUIRE(mnview.WriteBy<CMasternodesView::ID>(badOwnerMn, badMn));

        auto tx = MakeGPAuthTx(coins, ownerScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{propId, badOwnerMn, static_cast<uint8_t>(CProposalVoteType::VoteYes)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("owner address") != std::string::npos);
    }

    // Create active masternode with minted blocks
    uint256 activeMn = CreateActiveMasternode(mnview, ownerKey, 1, 3, 1);

    // 6. Missing owner auth
    {
        auto tx = MakeGPAuthTx(coins, otherScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{propId, activeMn, static_cast<uint8_t>(CProposalVoteType::VoteYes)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("from the owner") != std::string::npos);
    }

    // 7. Inactive masternode (created at current height)
    {
        const CKey preEnabledKey = MakeGPKey(0x44);
        const CScript preEnabledScript = GetScriptForDestination(PKHash(preEnabledKey.GetPubKey()));
        uint256 preEnabledMn = CreateActiveMasternode(mnview, preEnabledKey, static_cast<int32_t>(height), 3, 1);
        auto tx = MakeGPAuthTx(coins, preEnabledScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{propId, preEnabledMn, static_cast<uint8_t>(CProposalVoteType::VoteYes)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("is not active") != std::string::npos);
    }

    // 8. Masternode with 0 minted blocks
    {
        const CKey unmintedKey = MakeGPKey(0x45);
        const CScript unmintedScript = GetScriptForDestination(PKHash(unmintedKey.GetPubKey()));
        uint256 unmintedMn = CreateActiveMasternode(mnview, unmintedKey, 1, 0, 1);
        auto tx = MakeGPAuthTx(coins, unmintedScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{propId, unmintedMn, static_cast<uint8_t>(CProposalVoteType::VoteYes)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("mine at least one block") != std::string::npos);
    }

    // 9. Unsupported vote type
    {
        auto tx = MakeGPAuthTx(coins, ownerScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{propId, activeMn, 0x7f};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("unsupported vote type") != std::string::npos);
    }

    // 10. Valid VoteYes, VoteNo, VoteNeutral
    for (auto voteType : {CProposalVoteType::VoteYes, CProposalVoteType::VoteNo, CProposalVoteType::VoteNeutral}) {
        auto tx = MakeGPAuthTx(coins, ownerScript, NextGPTestTx());
        BlockContext blockCtx{height, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CProposalVoteMessage msg{propId, activeMn, static_cast<uint8_t>(voteType)};
        auto res = CProposalsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
        auto storedVote = mnview.GetProposalVote(propId, 1, activeMn);
        BOOST_REQUIRE(storedVote.has_value());
        BOOST_CHECK_EQUAL(static_cast<int>(*storedVote), static_cast<int>(voteType));
    }
}

BOOST_AUTO_TEST_SUITE_END()
