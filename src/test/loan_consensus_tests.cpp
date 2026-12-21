// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <dfi/consensus/loans.h>
#include <dfi/errors.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/loan.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/oracles.h>
#include <dfi/vault.h>
#include <key.h>
#include <script/standard.h>
#include <test/setup_common.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <limits>
#include <string>
#include <vector>

namespace {

uint256 NextLoanTestTx() {
    static int counter = 5000;
    std::stringstream ss;
    ss << std::hex << counter++;
    return uint256S(ss.str());
}

CScript MakeKeyScript(unsigned char seed) {
    CKey key;
    std::vector<unsigned char> secret(32, seed);
    key.Set(secret.begin(), secret.end(), true);
    return GetScriptForDestination(PKHash(key.GetPubKey()));
}

CTransaction MakeAuthTx(CCoinsViewCache &coins, const CScript &authScript, const uint256 &prevHash) {
    COutPoint out(prevHash, 0);
    coins.AddCoin(out, Coin(CTxOut(COIN, authScript, DCT_ID{0}), 1, false), false);
    CMutableTransaction mtx;
    mtx.vin.emplace_back(out);
    mtx.vout.emplace_back(0, CScript() << OP_RETURN);
    return CTransaction(mtx);
}

CScript GetFoundationScript() {
    const auto &members = Params().GetConsensus().foundationMembers;
    BOOST_REQUIRE(!members.empty());
    return *members.begin();
}

Consensus::Params MakeTestConsensus() {
    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF10EunosPayaHeight = 5;
    consensus.DF11FortCanningHeight = 10;
    consensus.DF12FortCanningMuseumHeight = 15;
    consensus.DF14FortCanningHillHeight = 20;
    consensus.DF15FortCanningRoadHeight = 25;
    consensus.DF16FortCanningCrunchHeight = 30;
    consensus.DF17FortCanningSpringHeight = 35;
    consensus.DF18FortCanningGreatWorldHeight = 40;
    consensus.DF19FortCanningEpilogueHeight = 45;
    consensus.DF20GrandCentralHeight = 50;
    consensus.DF21GrandCentralEpilogueHeight = 55;
    consensus.DF22MetachainHeight = 60;
    consensus.DF23Height = 65;
    consensus.DF24Height = 70;
    consensus.DF25Height = 100;
    return consensus;
}

void SetupOracleAndFixedPrices(CCustomCSView &mnview,
                               const std::vector<std::pair<std::string, CAmount>> &usdPrices,
                               uint64_t timestamp) {
    // Appoint 2 oracles so GetAggregatePrice satisfies mainnet quorum (>= 2 live oracles)
    for (unsigned char seed : {0x98, 0x99}) {
        COracle oracle;
        oracle.weightage = 10;
        oracle.oracleAddress = MakeKeyScript(seed);
        for (const auto &[sym, price] : usdPrices) {
            oracle.availablePairs.insert({sym, "USD"});
            oracle.tokenPrices[sym]["USD"] = {price, static_cast<int64_t>(timestamp)};
        }
        BOOST_REQUIRE(mnview.AppointOracle(NextLoanTestTx(), oracle).ok);
    }

    for (const auto &[sym, price] : usdPrices) {
        CFixedIntervalPrice fip;
        fip.priceFeedId = {sym, "USD"};
        fip.priceRecord[0] = price;
        fip.priceRecord[1] = price;
        fip.timestamp = static_cast<int64_t>(timestamp);
        BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fip).ok);
    }
}

DCT_ID CreateBaseToken(CCustomCSView &mnview,
                       const Consensus::Params &consensus,
                       const std::string &symbol,
                       bool isDAT = true,
                       bool isLoan = false) {
    CTokenImplementation tok;
    tok.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
    if (isDAT) {
        tok.flags |= static_cast<uint8_t>(CToken::TokenFlags::DAT);
    }
    if (isLoan) {
        tok.flags |= static_cast<uint8_t>(CToken::TokenFlags::LoanToken);
    }
    tok.symbol = symbol;
    tok.name = symbol;
    tok.creationTx = NextLoanTestTx();
    BlockContext ctx{200, 1000, consensus, &mnview};
    auto res = mnview.CreateToken(tok, ctx);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return *res.val;
}

CLoanSchemeMessage MakeSchemeMsg(const std::string &id, uint32_t ratio, CAmount rate, uint64_t updateHeight = 0) {
    CLoanSchemeMessage msg;
    msg.identifier = id;
    msg.ratio = ratio;
    msg.rate = rate;
    msg.updateHeight = updateHeight;
    return msg;
}

CDestroyLoanSchemeMessage MakeDestroySchemeMsg(const std::string &id, uint64_t destroyHeight = 0) {
    CDestroyLoanSchemeMessage msg;
    msg.identifier = id;
    msg.destroyHeight = destroyHeight;
    return msg;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(loan_consensus_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(loan_scheme_create_update_default_destroy) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const CScript foundation = GetFoundationScript();
    const CScript nonFoundation = MakeKeyScript(0x02);
    const Consensus::Params consensus = MakeTestConsensus();
    const CTransaction authTx = MakeAuthTx(coins, foundation, NextLoanTestTx());
    const CTransaction unauthTx = MakeAuthTx(coins, nonFoundation, NextLoanTestTx());

    auto runScheme = [&](const auto &msg, const CTransaction &tx, uint32_t height) -> Res {
        mnview.SetLastHeight(height - 1);
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{height, 1000, consensus, &tmp};
        TransactionContext txCtx{coins, tx, blockCtx};
        auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        if (res.ok) {
            tmp.Flush();
        }
        return res;
    };

    // 1. CLoanSchemeMessage validation errors
    {
        auto msg = MakeSchemeMsg("MIN150", 150, 2 * COIN);
        BOOST_CHECK(!runScheme(msg, unauthTx, 80).ok);  // missing foundation auth

        auto badRatio = MakeSchemeMsg("BAD1", 99, 2 * COIN);
        BOOST_CHECK_EQUAL(runScheme(badRatio, authTx, 80).msg, "minimum collateral ratio cannot be less than 100");

        auto badRate = MakeSchemeMsg("BAD2", 150, 999999);
        BOOST_CHECK_EQUAL(runScheme(badRate, authTx, 80).msg, "interest rate cannot be less than 0.01");

        auto emptyId = MakeSchemeMsg("", 150, 2 * COIN);
        BOOST_CHECK_EQUAL(runScheme(emptyId, authTx, 80).msg, "id cannot be empty or more than 8 chars long");

        auto longId = MakeSchemeMsg("TOO_LONG_ID", 150, 2 * COIN);
        BOOST_CHECK_EQUAL(runScheme(longId, authTx, 80).msg, "id cannot be empty or more than 8 chars long");

        // Update on non-existent scheme rejected
        auto missingUpdate = MakeSchemeMsg("NOPE", 150, 2 * COIN, 90);
        BOOST_CHECK(!runScheme(missingUpdate, authTx, 80).ok);
    }

    // 2. Create first scheme -> auto-set as default
    {
        auto s1 = MakeSchemeMsg("MIN150", 150, 2 * COIN);
        auto res = runScheme(s1, authTx, 80);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        auto def = mnview.GetDefaultLoanScheme();
        BOOST_REQUIRE(def.has_value());
        BOOST_CHECK_EQUAL(*def, "MIN150");

        // Duplicate (ratio, rate) rejected
        auto dupVals = MakeSchemeMsg("MIN150B", 150, 2 * COIN);
        BOOST_CHECK(!runScheme(dupVals, authTx, 80).ok);

        // Duplicate id without updateHeight rejected
        auto dupId = MakeSchemeMsg("MIN150", 175, 3 * COIN);
        BOOST_CHECK(!runScheme(dupId, authTx, 80).ok);

        // Past updateHeight rejected
        auto pastUpdate = MakeSchemeMsg("MIN150", 160, 2 * COIN, 79);
        BOOST_CHECK(!runScheme(pastUpdate, authTx, 80).ok);

        // Delayed update stored; duplicate delayed (ratio, rate) rejected
        auto delayedUpdate = MakeSchemeMsg("MIN150", 160, 2 * COIN, 120);
        BOOST_REQUIRE(runScheme(delayedUpdate, authTx, 80).ok);
        auto dupDelayed = MakeSchemeMsg("OTHER", 160, 2 * COIN);
        BOOST_CHECK(!runScheme(dupDelayed, authTx, 80).ok);

        // Create second scheme
        auto s2 = MakeSchemeMsg("MIN200", 200, 1 * COIN);
        BOOST_REQUIRE(runScheme(s2, authTx, 80).ok);
    }

    // 3. CDefaultLoanSchemeMessage checks
    {
        BOOST_CHECK(!runScheme(CDefaultLoanSchemeMessage{""}, authTx, 80).ok);
        BOOST_CHECK(!runScheme(CDefaultLoanSchemeMessage{"MISSING"}, authTx, 80).ok);
        BOOST_CHECK(!runScheme(CDefaultLoanSchemeMessage{"MIN150"}, authTx, 80).ok);  // already default

        // Schedule MIN200 for delayed destroy -> cannot set as default
        BOOST_REQUIRE(runScheme(MakeDestroySchemeMsg("MIN200", 150), authTx, 80).ok);
        BOOST_CHECK(!runScheme(CDefaultLoanSchemeMessage{"MIN200"}, authTx, 80).ok);

        // Create MIN300 and switch default to it
        BOOST_REQUIRE(runScheme(MakeSchemeMsg("MIN300", 300, 1 * COIN), authTx, 80).ok);
        BOOST_REQUIRE(runScheme(CDefaultLoanSchemeMessage{"MIN300"}, authTx, 80).ok);
        BOOST_CHECK_EQUAL(*mnview.GetDefaultLoanScheme(), "MIN300");
    }

    // 4. CDestroyLoanSchemeMessage: cannot destroy default or past height; immediate destroy migrates vaults
    {
        BOOST_CHECK(!runScheme(MakeDestroySchemeMsg(""), authTx, 80).ok);
        BOOST_CHECK(!runScheme(MakeDestroySchemeMsg("UNKNOWN"), authTx, 80).ok);
        BOOST_CHECK(!runScheme(MakeDestroySchemeMsg("MIN300"), authTx, 80).ok);  // default
        BOOST_CHECK(!runScheme(MakeDestroySchemeMsg("MIN150", 79), authTx, 80).ok);  // past

        // Attach a vault with an active loan to MIN150 and destroy MIN150 post-DF25 (height 105)
        const CVaultId vaultId = NextLoanTestTx();
        CVaultData vault;
        vault.ownerAddress = MakeKeyScript(0x05);
        vault.schemeId = "MIN150";
        BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);

        const DCT_ID dusdId = CreateBaseToken(mnview, consensus, "DUSD", true, true);
        CLoanSetLoanTokenImplementation lt;
        lt.symbol = "DUSD";
        lt.name = "DUSD";
        lt.interest = 5 * COIN;
        lt.fixedIntervalPriceId = {"DUSD", "USD"};
        lt.creationTx = NextLoanTestTx();
        BOOST_REQUIRE(mnview.SetLoanToken(lt, dusdId).ok);
        BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 10 * COIN}).ok);
        BOOST_REQUIRE(mnview.IncreaseInterest(80, vaultId, "MIN150", dusdId, 5 * COIN, 10 * COIN).ok);

        auto res = runScheme(MakeDestroySchemeMsg("MIN150"), authTx, 105);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(!mnview.GetLoanScheme("MIN150").has_value());
        auto migratedVault = mnview.GetVault(vaultId);
        BOOST_REQUIRE(migratedVault.has_value());
        BOOST_CHECK_EQUAL(migratedVault->schemeId, "MIN300");
    }
}

BOOST_AUTO_TEST_CASE(loan_and_collateral_token_setup_and_update) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const CScript foundation = GetFoundationScript();
    const Consensus::Params consensus = MakeTestConsensus();
    const CTransaction authTx = MakeAuthTx(coins, foundation, NextLoanTestTx());

    SetupOracleAndFixedPrices(mnview, {{"DFI", 2 * COIN}, {"DUSD", COIN}, {"TSLA", 100 * COIN}}, 1000);
    const DCT_ID usdtId = CreateBaseToken(mnview, consensus, "USDT", true, false);
    SetupOracleAndFixedPrices(mnview, {{"USDT", COIN}}, 1000);

    // 1. Pre-DF16 CLoanSetCollateralTokenMessage checks
    {
        const uint32_t preHeight = 20;
        mnview.SetLastHeight(preHeight - 1);
        BlockContext blockCtx{preHeight, 1000, consensus, &mnview};
        TransactionContext txCtx{coins, authTx, blockCtx};

        CLoanSetCollateralTokenMessage missingTok;
        missingTok.idToken = DCT_ID{9999};
        missingTok.factor = COIN;
        missingTok.fixedIntervalPriceId = {"USDT", "USD"};
        BOOST_CHECK(!CLoansConsensus(blockCtx, txCtx)(missingTok).ok);

        CLoanSetCollateralTokenMessage pastActivate;
        pastActivate.idToken = usdtId;
        pastActivate.factor = COIN;
        pastActivate.fixedIntervalPriceId = {"USDT", "USD"};
        pastActivate.activateAfterBlock = 10;
        BOOST_CHECK(!CLoansConsensus(blockCtx, txCtx)(pastActivate).ok);

        CLoanSetCollateralTokenMessage noOracle;
        noOracle.idToken = usdtId;
        noOracle.factor = COIN;
        noOracle.fixedIntervalPriceId = {"NO_FEED", "USD"};
        BOOST_CHECK(!CLoansConsensus(blockCtx, txCtx)(noOracle).ok);

        CLoanSetCollateralTokenMessage validPre;
        validPre.idToken = usdtId;
        validPre.factor = COIN;
        validPre.fixedIntervalPriceId = {"USDT", "USD"};
        BOOST_REQUIRE(CLoansConsensus(blockCtx, txCtx)(validPre).ok);
    }

    // 2. Post-DF16 CLoanSetCollateralTokenMessage migrates into ATTRIBUTES
    const uint32_t postHeight = static_cast<uint32_t>(
        std::max({Params().GetConsensus().DF16FortCanningCrunchHeight,
                  Params().GetConsensus().DF22MetachainHeight,
                  Params().GetConsensus().DF24Height}) +
        100);
    {
        mnview.SetLastHeight(postHeight - 1);
        BlockContext blockCtx{postHeight, 1000, consensus, &mnview};
        TransactionContext txCtx{coins, authTx, blockCtx};

        CLoanSetCollateralTokenMessage msg;
        msg.idToken = DCT_ID{0};  // DFI
        msg.factor = COIN;
        msg.fixedIntervalPriceId = {"DFI", "USD"};
        auto res = CLoansConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        auto attrs = mnview.GetAttributes();
        BOOST_CHECK_EQUAL(
            attrs->GetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralEnabled}, false),
            true);
    }

    // 3. CLoanSetLoanTokenMessage & CLoanUpdateLoanTokenMessage
    {
        // Pre-DF18 rejects negative interest
        mnview.SetLastHeight(34);
        BlockContext pre18Ctx{35, 1000, consensus, &mnview};
        TransactionContext pre18Tx{coins, authTx, pre18Ctx};
        CLoanSetLoanTokenMessage negMsg;
        negMsg.symbol = "TSLA";
        negMsg.name = "Tesla";
        negMsg.fixedIntervalPriceId = {"TSLA", "USD"};
        negMsg.mintable = true;
        negMsg.interest = -COIN;
        BOOST_CHECK_EQUAL(CLoansConsensus(pre18Ctx, pre18Tx)(negMsg).msg, "interest rate cannot be less than 0!");

        // Post-DF16/DF24 creates loan token via ATTRIBUTES
        mnview.SetLastHeight(postHeight - 1);
        BlockContext postCtx{postHeight, 1000, consensus, &mnview};
        TransactionContext postTx{coins, authTx, postCtx};

        CLoanSetLoanTokenMessage createMsg;
        createMsg.symbol = "TSLA";
        createMsg.name = "Tesla";
        createMsg.fixedIntervalPriceId = {"TSLA", "USD"};
        createMsg.mintable = true;
        createMsg.interest = 3 * COIN;
        auto createRes = CLoansConsensus{postCtx, postTx}(createMsg);
        BOOST_REQUIRE_MESSAGE(createRes.ok, createRes.msg);

        auto createdTok = mnview.GetToken("TSLA");
        BOOST_REQUIRE(createdTok.has_value());

        // Update unknown token fails
        CLoanUpdateLoanTokenMessage badUpd;
        badUpd.tokenTx = NextLoanTestTx();
        BOOST_CHECK(!CLoansConsensus(postCtx, postTx)(badUpd).ok);

        // Update existing loan token (disable minting, adjust interest)
        CLoanUpdateLoanTokenMessage updMsg;
        updMsg.tokenTx = createdTok->second->creationTx;
        updMsg.symbol = "TSLA";
        updMsg.name = "Tesla Updated";
        updMsg.fixedIntervalPriceId = {"TSLA", "USD"};
        updMsg.mintable = false;
        updMsg.interest = 2 * COIN;
        auto updRes = CLoansConsensus{postCtx, postTx}(updMsg);
        BOOST_REQUIRE_MESSAGE(updRes.ok, updRes.msg);

        auto attrs = mnview.GetAttributes();
        BOOST_CHECK_EQUAL(
            attrs->GetValue(CDataStructureV0{AttributeTypes::Token, createdTok->first.v, TokenKeys::LoanMintingEnabled},
                            true),
            false);
        BOOST_CHECK_EQUAL(
            attrs->GetValue(
                CDataStructureV0{AttributeTypes::Token, createdTok->first.v, TokenKeys::LoanMintingInterest}, CAmount{0}),
            2 * COIN);
    }
}

BOOST_AUTO_TEST_CASE(take_loan_and_payback_loan_invariants) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const CScript vaultOwner = MakeKeyScript(0x22);
    const CScript otherUser = MakeKeyScript(0x23);
    const Consensus::Params consensus = MakeTestConsensus();

    const CTransaction ownerTx = MakeAuthTx(coins, vaultOwner, NextLoanTestTx());
    const CTransaction otherTx = MakeAuthTx(coins, otherUser, NextLoanTestTx());

    const uint32_t h = 80;
    mnview.SetLastHeight(h - 1);
    SetupOracleAndFixedPrices(mnview, {{"DFI", 2 * COIN}, {"DUSD", COIN}, {"TSLA", 10 * COIN}}, 1000);

    // Setup scheme, collateral (DFI), and loan tokens (DUSD, TSLA)
    auto scheme = MakeSchemeMsg("MIN150", 150, 2 * COIN);
    BOOST_REQUIRE(mnview.StoreLoanScheme(scheme).ok);
    BOOST_REQUIRE(mnview.StoreDefaultLoanScheme("MIN150").ok);

    const DCT_ID dusdId = CreateBaseToken(mnview, consensus, "DUSD", true, true);
    const DCT_ID tslaId = CreateBaseToken(mnview, consensus, "TSLA", true, true);

    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralFactor}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DFI", "USD"});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, 0LL);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingEnabled}, false);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingInterest}, 5 * COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"TSLA", "USD"});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    const CVaultId vaultId = NextLoanTestTx();
    CVaultData vault;
    vault.ownerAddress = vaultOwner;
    vault.schemeId = "MIN150";
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);

    auto runTake = [&](const CLoanTakeLoanMessage &msg, const CTransaction &tx, uint32_t height) -> Res {
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{height, 1000, consensus, &tmp};
        TransactionContext txCtx{coins, tx, blockCtx};
        auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        if (res.ok) {
            tmp.Flush();
        }
        return res;
    };

    // 1. TakeLoan error paths
    {
        CLoanTakeLoanMessage msg{NextLoanTestTx(), {}, {{{dusdId, 10 * COIN}}}};
        BOOST_CHECK(!runTake(msg, ownerTx, h).ok);  // missing vault

        msg.vaultId = vaultId;
        BOOST_CHECK(!runTake(msg, otherTx, h).ok);  // wrong owner auth
        BOOST_CHECK(!runTake(msg, ownerTx, h).ok);  // no collateral

        // Deposit 100 DFI ($200 at $2/DFI)
        BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {DCT_ID{0}, 100 * COIN}).ok);

        // Zero amount rejected post-DF18
        CLoanTakeLoanMessage zeroMsg{vaultId, {}, {{{dusdId, 0}}}};
        BOOST_CHECK(!runTake(zeroMsg, ownerTx, h).ok);

        // Unknown loan token rejected
        CLoanTakeLoanMessage unknownTok{vaultId, {}, {{{DCT_ID{999}, 10 * COIN}}}};
        BOOST_CHECK(!runTake(unknownTok, ownerTx, h).ok);

        // Non-mintable loan token rejected
        CLoanTakeLoanMessage nonMintable{vaultId, {}, {{{tslaId, 1 * COIN}}}};
        BOOST_CHECK(!runTake(nonMintable, ownerTx, h).ok);

        // Exceeds collateralization ratio ($200 / $150 = 133% < 150%) rejected
        CLoanTakeLoanMessage overBorrow{vaultId, {}, {{{dusdId, 150 * COIN}}}};
        BOOST_CHECK(!runTake(overBorrow, ownerTx, h).ok);

        // Under liquidation rejected
        vault.isUnderLiquidation = true;
        BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
        BOOST_CHECK(!runTake(CLoanTakeLoanMessage{vaultId, {}, {{{dusdId, 10 * COIN}}}}, ownerTx, h).ok);
        vault.isUnderLiquidation = false;
        BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    }

    // 2. Valid TakeLoan: borrow 100 DUSD ($200 / $100 = 200% >= 150%)
    {
        CLoanTakeLoanMessage msg{vaultId, {}, {{{dusdId, 100 * COIN}}}};
        auto res = runTake(msg, ownerTx, h);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(vaultOwner, dusdId).nValue, 100 * COIN);
        auto loans = mnview.GetLoanTokens(vaultId);
        BOOST_REQUIRE(loans.has_value());
        BOOST_CHECK_EQUAL(loans->balances.at(dusdId), 100 * COIN);
    }

    auto runPaybackV1 = [&](const CLoanPaybackLoanMessage &msg, const CTransaction &tx, uint32_t height) -> Res {
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{height, 1000, consensus, &tmp};
        TransactionContext txCtx{coins, tx, blockCtx};
        auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        if (res.ok) {
            tmp.Flush();
        }
        return res;
    };

    // 3. PaybackLoan error paths
    {
        // Missing auth
        BOOST_CHECK(!runPaybackV1(CLoanPaybackLoanMessage{vaultId, vaultOwner, {{{dusdId, 10 * COIN}}}}, otherTx, h).ok);
        // Zero amount rejected post-DF18 in CLoanPaybackLoanV2Message
        {
            CLoanPaybackLoanV2Message zeroV2{vaultId, vaultOwner, {{dusdId, CBalances{{{dusdId, 0}}}}}};
            CCustomCSView tmp(mnview);
            BlockContext blockCtx{h, 1000, consensus, &tmp};
            TransactionContext txCtx{coins, ownerTx, blockCtx};
            BOOST_CHECK(!CLoansConsensus(blockCtx, txCtx)(zeroV2).ok);
        }
        // Payback with DFI disabled by default
        BOOST_REQUIRE(mnview.AddBalance(vaultOwner, {DCT_ID{0}, 50 * COIN}).ok);
        BOOST_CHECK(!runPaybackV1(CLoanPaybackLoanMessage{vaultId, vaultOwner, {{{DCT_ID{0}, 5 * COIN}}}}, ownerTx, h).ok);
    }

    // 4. Same-token partial payback at same height (zero accrued interest)
    {
        auto res = runPaybackV1(CLoanPaybackLoanMessage{vaultId, vaultOwner, {{{dusdId, 40 * COIN}}}}, ownerTx, h);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(vaultOwner, dusdId).nValue, 60 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetLoanTokens(vaultId)->balances.at(dusdId), 60 * COIN);
    }

    // 5. Enable DFI payback for DUSD and pay back remaining 60 DUSD with DFI (with overpayment)
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::PaybackDFI}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::PaybackDFIFeePCT}, COIN / 100);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

        const CAmount dfiBefore = mnview.GetBalance(vaultOwner, DCT_ID{0}).nValue;
        const CAmount burnBefore = mnview.GetBalance(consensus.burnAddress, DCT_ID{0}).nValue;
        // Overpay with 40 DFI (worth ~$79.20 after 1% fee, > 60 DUSD) -> only needed DFI should be burned
        auto res = runPaybackV1(CLoanPaybackLoanMessage{vaultId, vaultOwner, {{{DCT_ID{0}, 40 * COIN}}}}, ownerTx, h);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        BOOST_CHECK(!mnview.GetLoanTokens(vaultId).has_value());
        const CAmount dfiSpent = dfiBefore - mnview.GetBalance(vaultOwner, DCT_ID{0}).nValue;
        BOOST_CHECK(dfiSpent > 30 * COIN && dfiSpent < 31 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(consensus.burnAddress, DCT_ID{0}).nValue - burnBefore, dfiSpent);
    }
}

BOOST_AUTO_TEST_CASE(payback_with_collateral_paths) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const CScript vaultOwner = MakeKeyScript(0x32);
    const CScript nonOwner = MakeKeyScript(0x33);
    const Consensus::Params consensus = MakeTestConsensus();

    const CTransaction ownerTx = MakeAuthTx(coins, vaultOwner, NextLoanTestTx());
    const CTransaction nonOwnerTx = MakeAuthTx(coins, nonOwner, NextLoanTestTx());

    const uint32_t h = 105;  // post-DF25
    mnview.SetLastHeight(h - 1);
    SetupOracleAndFixedPrices(mnview, {{"DFI", 2 * COIN}, {"DUSD", COIN}}, 1000);

    auto scheme = MakeSchemeMsg("MIN150", 150, 2 * COIN);
    BOOST_REQUIRE(mnview.StoreLoanScheme(scheme).ok);
    BOOST_REQUIRE(mnview.StoreDefaultLoanScheme("MIN150").ok);

    const DCT_ID dusdId = CreateBaseToken(mnview, consensus, "DUSD", true, true);

    auto setAttrs = [&](bool paybackCollateralEnabled) {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralFactor}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DFI", "USD"});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanCollateralFactor}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, 5 * COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanPaybackCollateral},
                        paybackCollateralEnabled);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    };

    setAttrs(/*paybackCollateralEnabled=*/false);

    const CVaultId vaultId = NextLoanTestTx();
    CVaultData vault;
    vault.ownerAddress = vaultOwner;
    vault.schemeId = "MIN150";
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {DCT_ID{0}, 200 * COIN}).ok);  // $400 DFI collateral
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {dusdId, 50 * COIN}).ok);     // $50 DUSD collateral
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 30 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddMintedTokens(dusdId, 100 * COIN).ok);
    BOOST_REQUIRE(mnview.IncreaseInterest(h, vaultId, "MIN150", dusdId, 5 * COIN, 30 * COIN).ok);

    auto runPWC = [&](const CPaybackWithCollateralMessage &msg, const CTransaction &tx, uint32_t height) -> Res {
        BlockContext blockCtx{height, 1000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx};
        return CLoansConsensus{blockCtx, txCtx}(msg);
    };

    // 1. Disabled attribute rejected
    BOOST_CHECK_EQUAL(runPWC(CPaybackWithCollateralMessage{vaultId}, ownerTx, h).msg,
                      DeFiErrors::LoanPaybackWithCollateralDisable().msg);

    // 2. Non-owner rejected via CPaybackWithCollateralMessage and post-DF25 PaybackLoanV2 sentinel
    setAttrs(/*paybackCollateralEnabled=*/true);
    BOOST_CHECK(!runPWC(CPaybackWithCollateralMessage{vaultId}, nonOwnerTx, h).ok);
    {
        CLoanPaybackLoanV2Message sentinel{vaultId, nonOwner, {{dusdId, CBalances{{{dusdId, 999999999999999999LL}}}}}};
        BlockContext blockCtx{h, 1000, consensus, &mnview};
        TransactionContext txCtx{coins, nonOwnerTx, blockCtx};
        BOOST_CHECK_EQUAL(CLoansConsensus(blockCtx, txCtx)(sentinel).msg, DeFiErrors::TXMissingInput().msg);
    }

    // 3. Common case: DUSD collateral (50) > DUSD loan (30) + accrued interest (at h+10)
    {
        const uint32_t payHeight = h + 10;
        const auto rate = mnview.GetInterestRate(vaultId, dusdId, payHeight);
        BOOST_REQUIRE(rate.has_value());
        const CAmount expectedInterest = TotalInterest(*rate, payHeight);
        BOOST_CHECK(expectedInterest > 0);

        const CAmount burnBefore = mnview.GetBalance(consensus.burnAddress, dusdId).nValue;
        auto res = runPWC(CPaybackWithCollateralMessage{vaultId}, ownerTx, payHeight);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        // Loan cleared; remaining DUSD collateral = 50 - (30 + expectedInterest)
        BOOST_CHECK(!mnview.GetLoanTokens(vaultId).has_value());
        const auto coll = mnview.GetVaultCollaterals(vaultId);
        BOOST_REQUIRE(coll.has_value());
        BOOST_CHECK_EQUAL(coll->balances.at(dusdId), 50 * COIN - (30 * COIN + expectedInterest));
        BOOST_CHECK_EQUAL(mnview.GetBalance(consensus.burnAddress, dusdId).nValue - burnBefore, expectedInterest);
    }

    // 4. Case where loan + interest > collateralDUSD: wipes all DUSD collateral and partially reduces loan
    {
        const CVaultId vault2 = NextLoanTestTx();
        CVaultData v2;
        v2.ownerAddress = vaultOwner;
        v2.schemeId = "MIN150";
        BOOST_REQUIRE(mnview.StoreVault(vault2, v2).ok);
        BOOST_REQUIRE(mnview.AddVaultCollateral(vault2, {DCT_ID{0}, 200 * COIN}).ok);  // $400 DFI
        BOOST_REQUIRE(mnview.AddVaultCollateral(vault2, {dusdId, 20 * COIN}).ok);      // $20 DUSD
        BOOST_REQUIRE(mnview.AddLoanToken(vault2, {dusdId, 100 * COIN}).ok);
        BOOST_REQUIRE(mnview.AddMintedTokens(dusdId, 100 * COIN).ok);
        BOOST_REQUIRE(mnview.IncreaseInterest(h, vault2, "MIN150", dusdId, 5 * COIN, 100 * COIN).ok);

        const uint32_t payHeight = h + 5;
        const CAmount expectedInterest = TotalInterest(*mnview.GetInterestRate(vault2, dusdId, payHeight), payHeight);
        auto res = runPWC(CPaybackWithCollateralMessage{vault2}, ownerTx, payHeight);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        const auto coll2 = mnview.GetVaultCollaterals(vault2);
        BOOST_REQUIRE(coll2.has_value());
        BOOST_CHECK_EQUAL(coll2->balances.count(dusdId), 0u);  // DUSD collateral fully consumed
        const auto loans2 = mnview.GetLoanTokens(vault2);
        BOOST_REQUIRE(loans2.has_value());
        BOOST_CHECK_EQUAL(loans2->balances.at(dusdId), 100 * COIN - (20 * COIN - expectedInterest));
    }
}

BOOST_AUTO_TEST_CASE(payback_with_collateral_null_optional_and_overflow_df25) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeTestConsensus();  // DF25Height = 100
    const CScript vaultOwner = MakeKeyScript(0x41);
    const CTransaction ownerTx = MakeAuthTx(coins, vaultOwner, NextLoanTestTx());

    const uint32_t h = 105;  // post-DF25
    mnview.SetLastHeight(h - 1);
    SetupOracleAndFixedPrices(mnview, {{"DFI", 2 * COIN}, {"DUSD", COIN}}, 1000);

    auto scheme = MakeSchemeMsg("MIN150", 150, 2 * COIN);
    BOOST_REQUIRE(mnview.StoreLoanScheme(scheme).ok);
    BOOST_REQUIRE(mnview.StoreDefaultLoanScheme("MIN150").ok);

    const DCT_ID dusdId = CreateBaseToken(mnview, consensus, "DUSD", true, true);

    auto attrs = mnview.GetAttributes();
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralEnabled}, true);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralFactor}, COIN);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::FixedIntervalPriceId},
                    CTokenCurrencyPair{"DFI", "USD"});
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanCollateralEnabled}, true);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanCollateralFactor}, COIN);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, 5 * COIN);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                    CTokenCurrencyPair{"DUSD", "USD"});
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanPaybackCollateral}, true);
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

    auto runPWC = [&](const CVaultId &vaultId, uint32_t height, const Consensus::Params &cParams) -> Res {
        BlockContext blockCtx{height, 1000, cParams, &mnview};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        return CLoansConsensus{blockCtx, txCtx}(CPaybackWithCollateralMessage{vaultId});
    };

    // 1. Exact full DUSD PaybackWithCollateral (only DUSD collateral and only DUSD loan):
    //    both collaterals and loans become std::nullopt. Must not dereference *collaterals.
    auto checkExactFullPayback = [&](const Consensus::Params &cParams) {
        const CVaultId vaultId = NextLoanTestTx();
        CVaultData vault;
        vault.ownerAddress = vaultOwner;
        vault.schemeId = "MIN150";
        BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
        BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 30 * COIN}).ok);
        BOOST_REQUIRE(mnview.IncreaseInterest(h, vaultId, "MIN150", dusdId, 5 * COIN, 30 * COIN).ok);

        const uint32_t payHeight = h + 10;
        const auto rate = mnview.GetInterestRate(vaultId, dusdId, payHeight);
        BOOST_REQUIRE(rate.has_value());
        const CAmount expectedInterest = TotalInterest(*rate, payHeight);
        BOOST_REQUIRE(expectedInterest > 0);
        const CAmount exactCollateral = 30 * COIN + expectedInterest;
        BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {dusdId, exactCollateral}).ok);
        BOOST_REQUIRE(mnview.AddMintedTokens(dusdId, exactCollateral).ok);

        const CAmount burnBefore = mnview.GetBalance(consensus.burnAddress, dusdId).nValue;
        const CAmount mintedBefore = mnview.GetToken(dusdId)->minted;

        const auto res = runPWC(vaultId, payHeight, cParams);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        BOOST_CHECK(!mnview.GetLoanTokens(vaultId).has_value());
        BOOST_CHECK(!mnview.GetVaultCollaterals(vaultId).has_value());
        BOOST_CHECK_EQUAL(mnview.GetBalance(consensus.burnAddress, dusdId).nValue - burnBefore, expectedInterest);
        BOOST_CHECK_EQUAL(mintedBefore - mnview.GetToken(dusdId)->minted, exactCollateral);
    };

    // Post-DF25
    checkExactFullPayback(consensus);
    // Pre-DF25 (unconditional null-optional dereference guard prevents crash/UB)
    Consensus::Params preDf25Consensus = consensus;
    preDf25Consensus.DF25Height = 500;
    checkExactFullPayback(preDf25Consensus);

    const uint64_t interestScaler =
        (h + 10) >= static_cast<uint32_t>(Params().GetConsensus().DF14FortCanningHillHeight)
            ? static_cast<uint64_t>(HIGH_PRECISION_SCALER)
            : 1;

    // 2. Positive overflow: loanDUSD + subInterest > INT64_MAX under DF25.
    //    Must take loanPlusInterest > collateralDUSD branch instead of wrapping negative.
    {
        const CVaultId vaultId = NextLoanTestTx();
        CVaultData vault;
        vault.ownerAddress = vaultOwner;
        vault.schemeId = "MIN150";
        const CAmount maxAmt = std::numeric_limits<CAmount>::max();
        const CAmount collateralDUSD = maxAmt - 10;
        const CAmount loanDUSD = maxAmt - 20;
        const uint32_t payHeight = h + 10;

        BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
        BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {DCT_ID{0}, 200 * COIN}).ok);
        BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {dusdId, collateralDUSD}).ok);
        BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, loanDUSD}).ok);

        const CAmount curMinted = mnview.GetToken(dusdId)->minted;
        if (curMinted < collateralDUSD) {
            BOOST_REQUIRE(mnview.AddMintedTokens(dusdId, collateralDUSD - curMinted).ok);
        }

        CInterestRateV3 rate{};
        rate.height = payHeight;
        rate.interestPerBlock = {false, base_uint<128>(0)};
        rate.interestToHeight = {false, base_uint<128>(100) * interestScaler};
        mnview.WriteInterestRate(std::make_pair(vaultId, dusdId), rate, payHeight);
        BOOST_REQUIRE_EQUAL(TotalInterest(*mnview.GetInterestRate(vaultId, dusdId, payHeight), payHeight), 100);

        const auto res = runPWC(vaultId, payHeight, consensus);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        const auto coll = mnview.GetVaultCollaterals(vaultId);
        BOOST_REQUIRE(coll.has_value());
        BOOST_CHECK_EQUAL(coll->balances.count(dusdId), 0u);  // DUSD collateral wiped
        const auto loans = mnview.GetLoanTokens(vaultId);
        BOOST_REQUIRE(loans.has_value());
        BOOST_CHECK_EQUAL(loans->balances.at(dusdId), loanDUSD - (collateralDUSD - 100));
    }

    // 3. INT64_MIN burnAmount under DF25: rejected cleanly without std::abs(INT64_MIN) UB.
    {
        const CVaultId vaultId = NextLoanTestTx();
        CVaultData vault;
        vault.ownerAddress = vaultOwner;
        vault.schemeId = "MIN150";
        const uint32_t payHeight = h + 10;

        BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
        BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {DCT_ID{0}, 200 * COIN}).ok);
        BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {dusdId, 100 * COIN}).ok);
        BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);

        CInterestRateV3 rate{};
        rate.height = payHeight;
        rate.interestPerBlock = {false, base_uint<128>(0)};
        const uint64_t absMin = static_cast<uint64_t>(std::numeric_limits<CAmount>::max()) + 1;
        rate.interestToHeight = {true, base_uint<128>(absMin) * interestScaler};
        mnview.WriteInterestRate(std::make_pair(vaultId, dusdId), rate, payHeight);
        BOOST_REQUIRE_EQUAL(TotalInterest(*mnview.GetInterestRate(vaultId, dusdId, payHeight), payHeight),
                            std::numeric_limits<CAmount>::min());

        const auto res = runPWC(vaultId, payHeight, consensus);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, "Payback with collateral interest overflow");
    }
}

BOOST_AUTO_TEST_CASE(safe_amount_math_df25_get_amount_take_loan_and_payback_v2) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeTestConsensus();  // DF25Height = 100
    const CScript owner = MakeKeyScript(0x31);
    const CTransaction ownerTx = MakeAuthTx(coins, owner, NextLoanTestTx());

    // Create loan scheme and tokens
    const CLoanSchemeMessage scheme = MakeSchemeMsg("MIN150", 150, 5 * COIN);
    BOOST_REQUIRE(mnview.StoreLoanScheme(scheme).ok);

    const DCT_ID dusdId = CreateBaseToken(mnview, consensus, "DUSD", true, true);
    const DCT_ID tslaId = CreateBaseToken(mnview, consensus, "TSLA", true, true);
    const DCT_ID bigId = CreateBaseToken(mnview, consensus, "BIG", true, true);
    const DCT_ID big2Id = CreateBaseToken(mnview, consensus, "BIG2", true, true);

    CLoanSetLoanTokenImplementation dusdLoan;
    dusdLoan.symbol = "DUSD";
    dusdLoan.fixedIntervalPriceId = {"DUSD", "USD"};
    dusdLoan.interest = 0;
    dusdLoan.mintable = true;
    dusdLoan.creationTx = NextLoanTestTx();
    BOOST_REQUIRE(mnview.SetLoanToken(dusdLoan, dusdId).ok);

    CLoanSetLoanTokenImplementation tslaLoan;
    tslaLoan.symbol = "TSLA";
    tslaLoan.fixedIntervalPriceId = {"TSLA", "USD"};
    tslaLoan.interest = 0;
    tslaLoan.mintable = true;
    tslaLoan.creationTx = NextLoanTestTx();
    BOOST_REQUIRE(mnview.SetLoanToken(tslaLoan, tslaId).ok);

    CLoanSetLoanTokenImplementation bigLoan;
    bigLoan.symbol = "BIG";
    bigLoan.fixedIntervalPriceId = {"BIG", "USD"};
    bigLoan.interest = 0;
    bigLoan.mintable = true;
    bigLoan.creationTx = NextLoanTestTx();
    BOOST_REQUIRE(mnview.SetLoanToken(bigLoan, bigId).ok);

    CLoanSetLoanTokenImplementation big2Loan;
    big2Loan.symbol = "BIG2";
    big2Loan.fixedIntervalPriceId = {"BIG2", "USD"};
    big2Loan.interest = 0;
    big2Loan.mintable = true;
    big2Loan.creationTx = NextLoanTestTx();
    BOOST_REQUIRE(mnview.SetLoanToken(big2Loan, big2Id).ok);

    const uint64_t ts = 1000;
    const CAmount wrapPrice = 200000000LL * COIN;   // 2e16
    const CAmount wrapAmount = 1000LL * COIN;       // 1e11; floor(p*a/COIN) = 2e19 = 2^64 + 1.553e18
    const CAmount halfMaxPrice = COIN;
    const CAmount halfMaxAmount = 50000000000LL * COIN;  // 5e18 <= INT64_MAX; sum of two = 1e19 > INT64_MAX

    // Register DFI as collateral token and set live prices including DFI
    CLoanSetCollateralTokenImplementation dfiCol;
    dfiCol.idToken = DCT_ID{0};
    dfiCol.factor = COIN;
    dfiCol.fixedIntervalPriceId = {"DFI", "USD"};
    dfiCol.creationTx = NextLoanTestTx();
    BOOST_REQUIRE(mnview.CreateLoanCollateralToken(dfiCol).ok);

    SetupOracleAndFixedPrices(mnview,
                              {
                                  {"DFI", COIN},
                                  {"DUSD", COIN},
                                  {"TSLA", wrapPrice},
                                  {"BIG", halfMaxPrice},
                                  {"BIG2", halfMaxPrice},
                              },
                              ts);

    // 1. GetAmountInCurrency: pre-DF25 (useSafeMath=false) bypasses overflow check via 2^64 truncation;
    //    post-DF25 (useSafeMath=true) rejects with AmountOverflowAsValuePrice.
    {
        const auto legacyRes = mnview.GetAmountInCurrency(wrapAmount, {"TSLA", "USD"}, false, true, false);
        BOOST_REQUIRE_MESSAGE(legacyRes.ok, legacyRes.msg);
        BOOST_CHECK_GE(*legacyRes.val, wrapAmount);  // Truncated delta >= amount bypassed legacy check

        const auto safeRes = mnview.GetAmountInCurrency(wrapAmount, {"TSLA", "USD"}, false, true, true);
        BOOST_CHECK(!safeRes.ok);
        BOOST_CHECK_EQUAL(safeRes.msg, DeFiErrors::AmountOverflowAsValuePrice(wrapAmount, wrapPrice).msg);
    }

    // Create vault with DFI collateral
    const CVaultId vaultId = NextLoanTestTx();
    CVaultData vault;
    vault.ownerAddress = owner;
    vault.schemeId = "MIN150";
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {DCT_ID{0}, 100000 * COIN}).ok);

    auto runTakeLoan = [&](const CLoanTakeLoanMessage &msg, uint32_t height) {
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{height, ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        return CLoansConsensus(blockCtx, txCtx)(msg);
    };

    // 2. TakeLoan: wraparound amount rejected post-DF25 with "Value/price too high"
    {
        CLoanTakeLoanMessage msg;
        msg.vaultId = vaultId;
        msg.amounts.balances[tslaId] = wrapAmount;

        const auto postRes = runTakeLoan(msg, consensus.DF25Height);
        BOOST_CHECK(!postRes.ok);
        BOOST_CHECK(postRes.msg.find("Value/price too high") != std::string::npos);

        // Pre-DF25 does NOT fail at the MultiplyAmounts overflow check (passes to vault valuation / truncation)
        const auto preRes = runTakeLoan(msg, consensus.DF25Height - 1);
        BOOST_CHECK(preRes.msg.find("Value/price too high") == std::string::npos);
    }

    // 3. TakeLoan: totalLoans accumulation overflow across two valid loan amounts rejected post-DF25
    {
        CLoanTakeLoanMessage msg;
        msg.vaultId = vaultId;
        msg.amounts.balances[bigId] = halfMaxAmount;
        msg.amounts.balances[big2Id] = halfMaxAmount;

        const auto postRes = runTakeLoan(msg, consensus.DF25Height);
        BOOST_CHECK(!postRes.ok);
        BOOST_CHECK_EQUAL(postRes.msg, "Exceed maximum loans");
    }

    // 4. PaybackLoanV2: enable DFI payback for DUSD and TSLA, give owner DFI balance and vault loans
    BOOST_REQUIRE(mnview.AddBalance(owner, {DCT_ID{0}, wrapAmount * 2}).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {tslaId, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.IncreaseInterest(90, vaultId, "MIN150", dusdId, 0, 100 * COIN).ok);
    BOOST_REQUIRE(mnview.IncreaseInterest(90, vaultId, "MIN150", tslaId, 0, 100 * COIN).ok);

    // Enable PaybackDFI for DUSD and TSLA with 0% fee (penaltyPct = COIN)
    auto attrs = mnview.GetAttributes();
    BOOST_REQUIRE(attrs != nullptr);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::PaybackDFI}, true);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::PaybackDFIFeePCT}, CAmount{0});
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::PaybackDFI}, true);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::PaybackDFIFeePCT}, CAmount{0});
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

    // Set DFI price to wrapPrice so paybackUsdPrice * wrapAmount wraps 2^64
    SetupOracleAndFixedPrices(mnview,
                              {
                                  {"DFI", wrapPrice},
                                  {"DUSD", COIN},
                                  {"TSLA", COIN},
                              },
                              ts);

    auto runPaybackV2 = [&](const CLoanPaybackLoanV2Message &msg, uint32_t height) {
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{height, ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        return CLoansConsensus(blockCtx, txCtx)(msg);
    };

    // 4a. DUSD branch wraparound rejected post-DF25
    {
        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[dusdId].balances[DCT_ID{0}] = wrapAmount;

        const auto postRes = runPaybackV2(msg, consensus.DF25Height);
        BOOST_CHECK(!postRes.ok);
        BOOST_CHECK_EQUAL(postRes.msg, DeFiErrors::AmountOverflowAsValuePrice(wrapAmount, wrapPrice).msg);
    }

    // 4b. Non-DUSD branch wraparound rejected post-DF25
    {
        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[tslaId].balances[DCT_ID{0}] = wrapAmount;

        const auto postRes = runPaybackV2(msg, consensus.DF25Height);
        BOOST_CHECK(!postRes.ok);
        BOOST_CHECK_EQUAL(postRes.msg, DeFiErrors::AmountOverflowAsValuePrice(wrapAmount, wrapPrice).msg);
    }

    // 4c. Invalid penaltyPct (fee > 100% -> negative penaltyPct) rejected post-DF25
    {
        CCustomCSView tmp(mnview);
        auto tmpAttrs = tmp.GetAttributes();
        tmpAttrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::PaybackDFIFeePCT}, 2 * COIN);
        BOOST_REQUIRE(tmp.SetVariable(*tmpAttrs).ok);

        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[dusdId].balances[DCT_ID{0}] = 1 * COIN;

        BlockContext blockCtx{static_cast<uint32_t>(consensus.DF25Height), ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        const auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, "negative amount");
    }

    // 4d. loanUsdPrice == 0 rejected post-DF25 with "division by zero"
    {
        CCustomCSView tmp(mnview);
        SetupOracleAndFixedPrices(tmp,
                                  {
                                      {"DFI", COIN},
                                      {"TSLA", 0},
                                  },
                                  ts);

        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[tslaId].balances[DCT_ID{0}] = 1 * COIN;

        BlockContext blockCtx{static_cast<uint32_t>(consensus.DF25Height), ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        const auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        BOOST_CHECK(!res.ok);
    }
}

BOOST_AUTO_TEST_CASE(sub_minted_tokens_reject_negative_df25) {
    Consensus::Params consensus = MakeTestConsensus();
    CCustomCSView mnview(*pcustomcsview);
    const DCT_ID tokenId = CreateBaseToken(mnview, consensus, "NEGT", /*isDAT=*/true, /*isLoan=*/false);
    BOOST_REQUIRE(mnview.AddMintedTokens(tokenId, 50 * COIN).ok);

    // Default (pre-DF25 compatible) allows negative amount without rejecting
    {
        CCustomCSView tmp(mnview);
        const auto res = tmp.SubMintedTokens(tokenId, -10 * COIN);
        BOOST_CHECK(res.ok);
        auto after = tmp.GetToken(tokenId);
        BOOST_REQUIRE(after.has_value());
        BOOST_CHECK_EQUAL(after->minted, 60 * COIN);
    }

    // Opt-in DF25 mode rejects negative amounts and leaves minted unchanged
    {
        CCustomCSView tmp(mnview);
        const auto res = tmp.SubMintedTokens(tokenId, -10 * COIN, /*rejectNegative=*/true);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, "cannot subtract negative amount from minted tokens");
        auto after = tmp.GetToken(tokenId);
        BOOST_REQUIRE(after.has_value());
        BOOST_CHECK_EQUAL(after->minted, 50 * COIN);
    }

    // Opt-in DF25 mode accepts zero and rejects amounts > minted
    {
        CCustomCSView tmp(mnview);
        BOOST_CHECK(tmp.SubMintedTokens(tokenId, 0, /*rejectNegative=*/true).ok);
        auto afterZero = tmp.GetToken(tokenId);
        BOOST_REQUIRE(afterZero.has_value());
        BOOST_CHECK_EQUAL(afterZero->minted, 50 * COIN);

        const auto tooMuch = tmp.SubMintedTokens(tokenId, 51 * COIN, /*rejectNegative=*/true);
        BOOST_CHECK(!tooMuch.ok);
        BOOST_CHECK_EQUAL(tooMuch.msg, "not enough tokens exist to subtract this amount");
    }
}

BOOST_AUTO_TEST_CASE(payback_loan_v2_negative_interest_df25) {
    Consensus::Params consensus = MakeTestConsensus();
    // Use heights above REGTEST Params().GetConsensus().DF18FortCanningGreatWorldHeight (10000000)
    // so WriteInterestRate/GetInterestRate use LoanInterestV3ByVault (which supports negative interest).
    consensus.DF25Height = 10000100;
    const uint64_t ts = 2000;
    const CScript owner = MakeKeyScript(0x61);

    CCoinsViewEmpty baseCoins;
    CCoinsViewCache coins(&baseCoins);
    const CTransaction ownerTx = MakeAuthTx(coins, owner, NextLoanTestTx());

    CCustomCSView mnview(*pcustomcsview);
    mnview.SetLastHeight(consensus.DF25Height - 1);

    // Ensure DFI token exists
    if (!mnview.GetToken(DCT_ID{0})) {
        BOOST_REQUIRE(mnview.CreateDFIToken().ok);
    }

    // Store loan scheme
    BOOST_REQUIRE(mnview.StoreLoanScheme(MakeSchemeMsg("MIN150", 150, 0)).ok);

    // Helper to create a loan token
    auto createLoanToken = [&](const std::string &sym, CAmount initialMinted) -> DCT_ID {
        const DCT_ID id = CreateBaseToken(mnview, consensus, sym, /*isDAT=*/true, /*isLoan=*/true);
        BOOST_REQUIRE(mnview.AddMintedTokens(id, initialMinted).ok);

        CLoanSetLoanTokenImplementation lt;
        lt.symbol = sym;
        lt.name = sym;
        lt.interest = 0;
        lt.fixedIntervalPriceId = {sym, "USD"};
        lt.creationTx = NextLoanTestTx();
        BOOST_REQUIRE(mnview.SetLoanToken(lt, id).ok);
        return id;
    };

    const DCT_ID dusdId = createLoanToken("DUSD", 1000 * COIN);
    const DCT_ID tslaId = createLoanToken("TSLA", 1000 * COIN);

    // Enable DFI payback for DUSD and TSLA with 0% fee
    auto attrs = mnview.GetAttributes();
    BOOST_REQUIRE(attrs != nullptr);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::PaybackDFI}, true);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::PaybackDFIFeePCT}, CAmount{0});
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::PaybackDFI}, true);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::PaybackDFIFeePCT}, CAmount{0});
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

    // Register DFI as collateral token so IsVaultPriceValid passes
    CLoanSetCollateralTokenImplementation dfiCol;
    dfiCol.idToken = DCT_ID{0};
    dfiCol.factor = COIN;
    dfiCol.fixedIntervalPriceId = {"DFI", "USD"};
    dfiCol.creationTx = NextLoanTestTx();
    BOOST_REQUIRE(mnview.CreateLoanCollateralToken(dfiCol).ok);

    SetupOracleAndFixedPrices(mnview,
                              {
                                  {"DFI", COIN},
                                  {"DUSD", COIN},
                                  {"TSLA", 2 * COIN},
                              },
                              ts);

    const CVaultId vaultId = NextLoanTestTx();
    CVaultData vault;
    vault.ownerAddress = owner;
    vault.schemeId = "MIN150";
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {DCT_ID{0}, 10000 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 10 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {tslaId, 10 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(owner, {DCT_ID{0}, 1000 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(owner, {dusdId, 1000 * COIN}).ok);

    auto setNegativeInterest = [&](CCustomCSView &view, DCT_ID tokenId, CAmount negAmount, uint32_t height) {
        CInterestRateV3 rate{};
        rate.height = height;
        rate.interestPerBlock = {true, 0};
        rate.interestToHeight = {true, base_uint<128>(static_cast<uint64_t>(negAmount)) * HIGH_PRECISION_SCALER};
        view.WriteInterestRate(std::make_pair(vaultId, tokenId), rate, height);
    };

    // Temporarily enable -negativeinterest to verify TrackNegativeInterest fix
    const bool prevNegInt = gArgs.GetBoolArg("-negativeinterest", DEFAULT_NEGATIVE_INTEREST);
    gArgs.ForceSetArg("-negativeinterest", "1");
    struct RestoreNegInt {
        bool prev;
        ~RestoreNegInt() { gArgs.ForceSetArg("-negativeinterest", prev ? "1" : "0"); }
    } restoreNegInt{prevNegInt};

    // 1. Same-token payback with |subInterest| > currentLoanAmount:
    //    - Post-DF25: minted is NOT inflated, and NegativeInt tracks +currentLoanAmount (10 COIN).
    //    - Pre-DF25: minted IS inflated (legacy behavior), and NegativeInt tracks negative subInterest (-25 COIN).
    {
        CCustomCSView tmp(mnview);
        setNegativeInterest(tmp, dusdId, 25 * COIN, consensus.DF25Height);

        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[dusdId].balances[dusdId] = 5 * COIN;

        BlockContext blockCtx{static_cast<uint32_t>(consensus.DF25Height), ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        const auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        auto tokAfter = tmp.GetToken(dusdId);
        BOOST_REQUIRE(tokAfter.has_value());
        BOOST_CHECK_EQUAL(tokAfter->minted, 1000 * COIN);

        auto tmpAttrs = tmp.GetAttributes();
        BOOST_REQUIRE(tmpAttrs != nullptr);
        const CDataStructureV0 negKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::NegativeInt};
        const auto negBalances = tmpAttrs->GetValue(negKey, CBalances{});
        BOOST_CHECK_EQUAL(negBalances.balances.count(dusdId) ? negBalances.balances.at(dusdId) : 0, 10 * COIN);
    }
    {
        CCustomCSView tmp(mnview);
        setNegativeInterest(tmp, dusdId, 25 * COIN, consensus.DF25Height - 1);

        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[dusdId].balances[dusdId] = 5 * COIN;

        BlockContext blockCtx{static_cast<uint32_t>(consensus.DF25Height - 1), ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        const auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        auto tokAfter = tmp.GetToken(dusdId);
        BOOST_REQUIRE(tokAfter.has_value());
        BOOST_CHECK_EQUAL(tokAfter->minted, 1015 * COIN);

        // Pre-DF25 TrackLiveBalance calls CBalances::Add with negative subInterest (-25 COIN), which fails silently
        auto tmpAttrs = tmp.GetAttributes();
        BOOST_REQUIRE(tmpAttrs != nullptr);
        const CDataStructureV0 negKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::NegativeInt};
        const auto negBalances = tmpAttrs->GetValue(negKey, CBalances{});
        BOOST_CHECK_EQUAL(negBalances.balances.count(dusdId) ? negBalances.balances.at(dusdId) : 0, 0);
    }

    // 2. Cross-token payback with |subInterest| > currentLoanAmount (DUSD & non-DUSD TSLA):
    //    Post-DF25 clamps subAmount >= 0 so DivideAmounts/MultiplyAmounts never wrap negative values.
    for (const auto loanId : {dusdId, tslaId}) {
        CCustomCSView tmp(mnview);
        setNegativeInterest(tmp, loanId, 25 * COIN, consensus.DF25Height);

        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[loanId].balances[DCT_ID{0}] = 5 * COIN;

        BlockContext blockCtx{static_cast<uint32_t>(consensus.DF25Height), ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        const auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // 3. Cross-token payback with paybackUsdPrice == 0 rejected cleanly post-DF25 (DUSD & TSLA)
    // 3a. 100% fee (penaltyPct == 0)
    for (const auto loanId : {dusdId, tslaId}) {
        CCustomCSView tmp(mnview);
        auto tmpAttrs = tmp.GetAttributes();
        tmpAttrs->SetValue(CDataStructureV0{AttributeTypes::Token, loanId.v, TokenKeys::PaybackDFIFeePCT}, COIN);
        BOOST_REQUIRE(tmp.SetVariable(*tmpAttrs).ok);

        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[loanId].balances[DCT_ID{0}] = 1 * COIN;

        BlockContext blockCtx{static_cast<uint32_t>(consensus.DF25Height), ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        const auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::LoanAssetPriceInvalid().msg);
    }
    // 3b. Zero oracle price for payback token (DFI/USD == 0)
    for (const auto loanId : {dusdId, tslaId}) {
        CCustomCSView tmp(mnview);
        SetupOracleAndFixedPrices(tmp,
                                  {
                                      {"DFI", 0},
                                      {"DUSD", COIN},
                                      {"TSLA", 2 * COIN},
                                  },
                                  ts);

        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[loanId].balances[DCT_ID{0}] = 1 * COIN;

        BlockContext blockCtx{static_cast<uint32_t>(consensus.DF25Height), ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        const auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::LoanAssetPriceInvalid().msg);
    }

    // 4. Same-token payback with paybackAmount near INT64_MAX and negative subInterest (no signed overflow / UB)
    {
        CCustomCSView tmp(mnview);
        setNegativeInterest(tmp, dusdId, 100 * COIN, consensus.DF25Height);

        CLoanPaybackLoanV2Message msg;
        msg.vaultId = vaultId;
        msg.from = owner;
        msg.loans[dusdId].balances[dusdId] = std::numeric_limits<CAmount>::max() - 10;

        BlockContext blockCtx{static_cast<uint32_t>(consensus.DF25Height), ts, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        const auto res = CLoansConsensus(blockCtx, txCtx)(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        auto tokAfter = tmp.GetToken(dusdId);
        BOOST_REQUIRE(tokAfter.has_value());
        BOOST_CHECK_EQUAL(tokAfter->minted, 1000 * COIN);
    }
}

BOOST_AUTO_TEST_SUITE_END()
