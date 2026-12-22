// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <dfi/accounts.h>
#include <dfi/consensus/poolpairs.h>
#include <dfi/consensus/vaults.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/loan.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/oracles.h>
#include <dfi/poolpairs.h>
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

uint256 NextVPTestTx() {
    static int counter = 12000;
    std::stringstream ss;
    ss << std::hex << counter++;
    return uint256S(ss.str());
}

CScript MakeVPKeyScript(unsigned char seed) {
    CKey key;
    std::vector<unsigned char> secret(32, seed);
    key.Set(secret.begin(), secret.end(), true);
    return GetScriptForDestination(PKHash(key.GetPubKey()));
}

CScript GetVPFoundationScript() {
    const auto &members = Params().GetConsensus().foundationMembers;
    BOOST_REQUIRE(!members.empty());
    return *members.begin();
}

CTransaction MakeVPAuthTx(CCoinsViewCache &coins,
                          const CScript &authScript,
                          const uint256 &prevHash,
                          CAmount vout0Value = 0) {
    COutPoint out(prevHash, 0);
    coins.AddCoin(out, Coin(CTxOut(COIN, authScript, DCT_ID{0}), 1, false), false);
    CMutableTransaction mtx;
    mtx.vin.emplace_back(out);
    mtx.vout.emplace_back(vout0Value, CScript() << OP_RETURN);
    return CTransaction(mtx);
}

Consensus::Params MakeVPConsensus() {
    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF3BayfrontMarinaHeight = 2;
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
    consensus.DF22MetachainHeight = 60;
    consensus.DF23Height = 65;
    consensus.DF24Height = 70;
    consensus.DF25Height = 100;
    return consensus;
}

DCT_ID CreateVPToken(CCustomCSView &mnview,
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
    tok.creationTx = NextVPTestTx();
    BlockContext ctx{200, 1000, consensus, &mnview};
    auto res = mnview.CreateToken(tok, ctx);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return *res.val;
}

void SetupVPPrices(CCustomCSView &mnview,
                   const std::vector<std::pair<std::string, CAmount>> &usdPrices,
                   uint64_t timestamp) {
    for (unsigned char seed : {0x88, 0x89}) {
        COracle oracle;
        oracle.weightage = 10;
        oracle.oracleAddress = MakeVPKeyScript(seed);
        for (const auto &[sym, price] : usdPrices) {
            oracle.availablePairs.insert({sym, "USD"});
            oracle.tokenPrices[sym]["USD"] = {price, static_cast<int64_t>(timestamp)};
        }
        BOOST_REQUIRE(mnview.AppointOracle(NextVPTestTx(), oracle).ok);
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

CLoanSchemeMessage MakeVPScheme(const std::string &id, uint32_t ratio, CAmount rate) {
    CLoanSchemeMessage msg;
    msg.identifier = id;
    msg.ratio = ratio;
    msg.rate = rate;
    return msg;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(vaults_poolpairs_consensus_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(vault_create_update_deposit_withdraw_close) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeVPConsensus();
    const CScript owner1 = MakeVPKeyScript(0x01);
    const CScript owner2 = MakeVPKeyScript(0x02);
    const CTransaction owner1Tx = MakeVPAuthTx(coins, owner1, NextVPTestTx());
    const CTransaction owner2Tx = MakeVPAuthTx(coins, owner2, NextVPTestTx());

    const uint32_t h = 80;
    mnview.SetLastHeight(h - 1);
    SetupVPPrices(mnview, {{"DFI", 2 * COIN}, {"DUSD", COIN}}, 1000);

    const DCT_ID dusdId = CreateVPToken(mnview, consensus, "DUSD", true, true);
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralFactor}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DFI", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, 5 * COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    auto runVault = [&](const auto &msg, const CTransaction &tx, uint32_t height) -> Res {
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{height, 1000, consensus, &tmp};
        TransactionContext txCtx{coins, tx, blockCtx};
        auto res = CVaultsConsensus(blockCtx, txCtx)(msg);
        if (res.ok) {
            tmp.Flush();
        }
        return res;
    };

    // 1. CVaultMessage error paths: wrong fee, missing default scheme, unknown scheme, destroying scheme
    {
        CVaultMessage msg{owner1, ""};
        BOOST_CHECK(!runVault(msg, owner1Tx, h).ok);  // vout[0] == 0 != vaultCreationFee

        const CTransaction createTx = MakeVPAuthTx(coins, owner1, NextVPTestTx(), consensus.vaultCreationFee);
        BOOST_CHECK_EQUAL(runVault(msg, createTx, h).msg, "There is no default loan scheme");

        BOOST_REQUIRE(mnview.StoreLoanScheme(MakeVPScheme("MIN150", 150, 2 * COIN)).ok);
        BOOST_REQUIRE(mnview.StoreDefaultLoanScheme("MIN150").ok);
        BOOST_REQUIRE(mnview.StoreLoanScheme(MakeVPScheme("MIN250", 250, 1 * COIN)).ok);
        BOOST_REQUIRE(mnview.StoreLoanScheme(MakeVPScheme("DEAD", 300, 1 * COIN)).ok);
        CDestroyLoanSchemeMessage dmsg;
        dmsg.identifier = "DEAD";
        dmsg.destroyHeight = 200;
        BOOST_REQUIRE(mnview.StoreDelayedDestroyScheme(dmsg).ok);

        BOOST_CHECK(!runVault(CVaultMessage{owner1, "NOPE"}, createTx, h).ok);
        BOOST_CHECK(!runVault(CVaultMessage{owner1, "DEAD"}, createTx, h).ok);

        // Valid creation with empty schemeId falls back to default ("MIN150") & records fee post-DF23
        auto res = runVault(CVaultMessage{owner1, ""}, createTx, h);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        const CVaultId vaultId = createTx.GetHash();
        auto stored = mnview.GetVault(vaultId);
        BOOST_REQUIRE(stored.has_value());
        BOOST_CHECK_EQUAL(stored->schemeId, "MIN150");
        auto storedFee = mnview.GetVaultCreationFee(vaultId);
        BOOST_REQUIRE(storedFee.has_value());
        BOOST_CHECK_EQUAL(*storedFee, consensus.vaultCreationFee);

        // 2. CDepositToVaultMessage error & success paths
        BOOST_CHECK(!runVault(CDepositToVaultMessage{vaultId, owner1, {DCT_ID{0}, 10 * COIN}}, owner2Tx, h).ok);
        BOOST_CHECK(!runVault(CDepositToVaultMessage{NextVPTestTx(), owner1, {DCT_ID{0}, 10 * COIN}}, owner1Tx, h).ok);
        // Insufficient balance
        BOOST_CHECK(!runVault(CDepositToVaultMessage{vaultId, owner1, {DCT_ID{0}, 10 * COIN}}, owner1Tx, h).ok);

        BOOST_REQUIRE(mnview.AddBalance(owner1, {DCT_ID{0}, 100 * COIN}).ok);
        BOOST_REQUIRE(runVault(CDepositToVaultMessage{vaultId, owner1, {DCT_ID{0}, 100 * COIN}}, owner1Tx, h).ok);
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner1, DCT_ID{0}).nValue, 0);
        BOOST_CHECK_EQUAL(mnview.GetVaultCollaterals(vaultId)->balances.at(DCT_ID{0}), 100 * COIN);

        // Attach active loan of 100 DUSD ($200 collateral / $100 loan = 200% ratio)
        BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        BOOST_REQUIRE(mnview.IncreaseInterest(h, vaultId, "MIN150", dusdId, 5 * COIN, 100 * COIN).ok);

        // 3. CUpdateVaultMessage: wrong owner, unknown/destroying scheme, ratio too low for MIN250 (200% < 250%)
        BOOST_CHECK(!runVault(CUpdateVaultMessage{vaultId, owner2, "MIN150"}, owner2Tx, h).ok);
        BOOST_CHECK(!runVault(CUpdateVaultMessage{NextVPTestTx(), owner1, "MIN150"}, owner1Tx, h).ok);
        BOOST_CHECK(!runVault(CUpdateVaultMessage{vaultId, owner1, "NOPE"}, owner1Tx, h).ok);
        BOOST_CHECK(!runVault(CUpdateVaultMessage{vaultId, owner1, "DEAD"}, owner1Tx, h).ok);
        BOOST_CHECK(!runVault(CUpdateVaultMessage{vaultId, owner1, "MIN250"}, owner1Tx, h).ok);

        // Deposit 50 more DFI ($300 / $100 = 300% >= 250%) -> scheme change to MIN250 + transfer to owner2 succeeds
        BOOST_REQUIRE(mnview.AddBalance(owner1, {DCT_ID{0}, 50 * COIN}).ok);
        BOOST_REQUIRE(runVault(CDepositToVaultMessage{vaultId, owner1, {DCT_ID{0}, 50 * COIN}}, owner1Tx, h).ok);
        auto updRes = runVault(CUpdateVaultMessage{vaultId, owner2, "MIN250"}, owner1Tx, h);
        BOOST_REQUIRE_MESSAGE(updRes.ok, updRes.msg);
        auto updated = mnview.GetVault(vaultId);
        BOOST_CHECK_EQUAL(updated->schemeId, "MIN250");
        BOOST_CHECK(updated->ownerAddress == owner2);

        // 4. CWithdrawFromVaultMessage: wrong owner, withdraw all with loan, ratio violation, valid partial
        BOOST_CHECK(!runVault(CWithdrawFromVaultMessage{vaultId, owner1, {DCT_ID{0}, 10 * COIN}}, owner1Tx, h).ok);
        BOOST_CHECK(!runVault(CWithdrawFromVaultMessage{vaultId, owner2, {DCT_ID{0}, 150 * COIN}}, owner2Tx, h).ok);
        BOOST_CHECK(!runVault(CWithdrawFromVaultMessage{vaultId, owner2, {DCT_ID{0}, 50 * COIN}}, owner2Tx, h).ok);
        auto wdRes = runVault(CWithdrawFromVaultMessage{vaultId, owner2, {DCT_ID{0}, 10 * COIN}}, owner2Tx, h);
        BOOST_REQUIRE_MESSAGE(wdRes.ok, wdRes.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner2, DCT_ID{0}).nValue, 10 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetVaultCollaterals(vaultId)->balances.at(DCT_ID{0}), 140 * COIN);

        // 5. CCloseVaultMessage: fails with wrong owner or active loan; succeeds after clearing loan & refunds coll + 50% fee
        BOOST_CHECK(!runVault(CCloseVaultMessage{vaultId, owner1}, owner1Tx, h).ok);
        BOOST_CHECK(!runVault(CCloseVaultMessage{vaultId, owner2}, owner2Tx, h).ok);  // active loan

        BOOST_REQUIRE(mnview.SubLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        const CAmount owner2DfiBefore = mnview.GetBalance(owner2, DCT_ID{0}).nValue;
        auto closeRes = runVault(CCloseVaultMessage{vaultId, owner2}, owner2Tx, h);
        BOOST_REQUIRE_MESSAGE(closeRes.ok, closeRes.msg);
        BOOST_CHECK(!mnview.GetVault(vaultId).has_value());
        BOOST_CHECK(!mnview.GetVaultCreationFee(vaultId).has_value());
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner2, DCT_ID{0}).nValue - owner2DfiBefore,
                          140 * COIN + consensus.vaultCreationFee / 2);
    }
}

BOOST_AUTO_TEST_CASE(vault_auction_bid_paths) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeVPConsensus();
    const CScript vaultOwner = MakeVPKeyScript(0x11);
    const CScript bidder1 = MakeVPKeyScript(0x12);
    const CScript bidder2 = MakeVPKeyScript(0x13);
    const CTransaction b1Tx = MakeVPAuthTx(coins, bidder1, NextVPTestTx());
    const CTransaction b2Tx = MakeVPAuthTx(coins, bidder2, NextVPTestTx());

    const uint32_t h = 105;  // post-DF25
    mnview.SetLastHeight(h - 1);
    const DCT_ID dusdId = CreateVPToken(mnview, consensus, "DUSD", true, true);

    const CVaultId vaultId = NextVPTestTx();
    CVaultData vault;
    vault.ownerAddress = vaultOwner;
    vault.schemeId = "MIN150";
    vault.isUnderLiquidation = false;
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);

    auto runBid = [&](const CAuctionBidMessage &msg, const CTransaction &tx) -> Res {
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{h, 1000, consensus, &tmp};
        TransactionContext txCtx{coins, tx, blockCtx};
        auto res = CVaultsConsensus(blockCtx, txCtx)(msg);
        if (res.ok) {
            tmp.Flush();
        }
        return res;
    };

    // Error paths before auction exists
    BOOST_CHECK(!runBid(CAuctionBidMessage{vaultId, 0, bidder1, {dusdId, 11 * COIN}}, b2Tx).ok);  // wrong auth
    BOOST_CHECK(!runBid(CAuctionBidMessage{NextVPTestTx(), 0, bidder1, {dusdId, 11 * COIN}}, b1Tx).ok);
    BOOST_CHECK(!runBid(CAuctionBidMessage{vaultId, 0, bidder1, {dusdId, 11 * COIN}}, b1Tx).ok);  // not liquidating

    // Mark vault under liquidation and store auction + batch 0 (10 DUSD loan, 5% liquidation penalty)
    vault.isUnderLiquidation = true;
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    CAuctionData auction;
    auction.batchCount = 1;
    auction.liquidationHeight = h;
    auction.liquidationPenalty = 5 * COIN / 100;  // 5%
    BOOST_REQUIRE(mnview.StoreAuction(vaultId, auction).ok);
    CAuctionBatch batch;
    batch.collaterals = CBalances{{{DCT_ID{0}, 20 * COIN}}};
    batch.loanAmount = CTokenAmount{dusdId, 10 * COIN};
    BOOST_REQUIRE(mnview.StoreAuctionBatch({vaultId, 0}, batch).ok);

    BOOST_REQUIRE(mnview.AddBalance(bidder1, {dusdId, 20 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(bidder2, {dusdId, 20 * COIN}).ok);

    // Wrong batch index & wrong token rejected
    BOOST_CHECK(!runBid(CAuctionBidMessage{vaultId, 1, bidder1, {dusdId, 11 * COIN}}, b1Tx).ok);
    BOOST_CHECK(!runBid(CAuctionBidMessage{vaultId, 0, bidder1, {DCT_ID{0}, 11 * COIN}}, b1Tx).ok);

    // First bid below 10 * 1.05 = 10.5 DUSD rejected
    BOOST_CHECK(!runBid(CAuctionBidMessage{vaultId, 0, bidder1, {dusdId, 1049999999}}, b1Tx).ok);

    // Valid first bid (10.5 DUSD)
    BOOST_REQUIRE(runBid(CAuctionBidMessage{vaultId, 0, bidder1, {dusdId, 1050000000}}, b1Tx).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(bidder1, dusdId).nValue, 20 * COIN - 1050000000);

    // Override bid below +1% (10.5 * 1.01 = 10.605) rejected
    BOOST_CHECK(!runBid(CAuctionBidMessage{vaultId, 0, bidder2, {dusdId, 1060000000}}, b2Tx).ok);

    // Valid override bid (11 DUSD) refunds bidder1 immediately and charges bidder2
    BOOST_REQUIRE(runBid(CAuctionBidMessage{vaultId, 0, bidder2, {dusdId, 11 * COIN}}, b2Tx).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(bidder1, dusdId).nValue, 20 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(bidder2, dusdId).nValue, 9 * COIN);
    auto winningBid = mnview.GetAuctionBid({vaultId, 0});
    BOOST_REQUIRE(winningBid.has_value());
    BOOST_CHECK(winningBid->first == bidder2);
    BOOST_CHECK_EQUAL(winningBid->second.nValue, 11 * COIN);
}

BOOST_AUTO_TEST_CASE(vault_auction_bid_overflow_df25) {
    LOCK(cs_main);
    const Consensus::Params consensus = MakeVPConsensus();
    const CScript vaultOwner = MakeVPKeyScript(0x31);
    const CScript bidder1 = MakeVPKeyScript(0x32);
    const CScript bidder2 = MakeVPKeyScript(0x33);
    const CAmount highAmount = std::numeric_limits<CAmount>::max() - 10;

    auto runAtHeight = [&](uint32_t h,
                           CAmount loanAmount,
                           CAmount penalty,
                           std::optional<CAmount> existingBid,
                           CAmount newBidAmount) -> std::tuple<Res, CAmount, CAmount, std::optional<std::pair<CScript, CTokenAmount>>> {
        CCustomCSView mnview(*pcustomcsview);
        CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
        const DCT_ID dusdId = CreateVPToken(mnview, consensus, "DUSD", true, false);
        const CTransaction b2Tx = MakeVPAuthTx(coins, bidder2, NextVPTestTx());

        const CVaultId vaultId = NextVPTestTx();
        CVaultData vault;
        vault.ownerAddress = vaultOwner;
        vault.schemeId = "MIN150";
        vault.isUnderLiquidation = true;
        BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);

        CAuctionData auction;
        auction.batchCount = 1;
        auction.liquidationHeight = h;
        auction.liquidationPenalty = penalty;
        BOOST_REQUIRE(mnview.StoreAuction(vaultId, auction).ok);

        CAuctionBatch batch;
        batch.collaterals = CBalances{{{DCT_ID{0}, 20 * COIN}}};
        batch.loanAmount = CTokenAmount{dusdId, loanAmount};
        BOOST_REQUIRE(mnview.StoreAuctionBatch({vaultId, 0}, batch).ok);

        if (existingBid.has_value()) {
            BOOST_REQUIRE(mnview.StoreAuctionBid({vaultId, 0}, {bidder1, {dusdId, *existingBid}}).ok);
        }
        BOOST_REQUIRE(mnview.AddBalance(bidder2, {dusdId, 10 * COIN}).ok);

        BlockContext blockCtx{h, 1000, consensus, &mnview};
        TransactionContext txCtx{coins, b2Tx, blockCtx};
        CVaultsConsensus visitor{blockCtx, txCtx};
        Res res = visitor(CAuctionBidMessage{vaultId, 0, bidder2, {dusdId, newBidAmount}});

        return {res,
                mnview.GetBalance(bidder1, dusdId).nValue,
                mnview.GetBalance(bidder2, dusdId).nValue,
                mnview.GetAuctionBid({vaultId, 0})};
    };

    // Override-bid overflow: existing bid * 1.01 > INT64_MAX
    {
        auto [preRes, preB1, preB2, preBid] =
            runAtHeight(static_cast<uint32_t>(consensus.DF25Height - 1), 10 * COIN, 5 * COIN / 100, highAmount, 1);
        BOOST_CHECK_MESSAGE(preRes.ok, preRes.msg);
        BOOST_CHECK_EQUAL(preB1, highAmount);
        BOOST_CHECK_EQUAL(preB2, 10 * COIN - 1);
        BOOST_REQUIRE(preBid.has_value());
        BOOST_CHECK_EQUAL(preBid->second.nValue, 1);

        auto [postRes, postB1, postB2, postBid] =
            runAtHeight(static_cast<uint32_t>(consensus.DF25Height), 10 * COIN, 5 * COIN / 100, highAmount, 1);
        BOOST_CHECK(!postRes.ok);
        BOOST_CHECK(postRes.msg.find("Bid override should be at least 1% higher than current one") !=
                    std::string::npos);
        BOOST_CHECK_EQUAL(postB1, 0);
        BOOST_CHECK_EQUAL(postB2, 10 * COIN);
        BOOST_REQUIRE(postBid.has_value());
        BOOST_CHECK(postBid->first == bidder1);
        BOOST_CHECK_EQUAL(postBid->second.nValue, highAmount);
    }

    // First-bid overflow: loanAmount * 1.05 > INT64_MAX
    {
        auto [preRes, preB1, preB2, preBid] =
            runAtHeight(static_cast<uint32_t>(consensus.DF25Height - 1), highAmount, 5 * COIN / 100, std::nullopt, 1);
        BOOST_CHECK_MESSAGE(preRes.ok, preRes.msg);
        BOOST_CHECK_EQUAL(preB2, 10 * COIN - 1);
        BOOST_REQUIRE(preBid.has_value());
        BOOST_CHECK_EQUAL(preBid->second.nValue, 1);

        auto [postRes, postB1, postB2, postBid] =
            runAtHeight(static_cast<uint32_t>(consensus.DF25Height), highAmount, 5 * COIN / 100, std::nullopt, 1);
        BOOST_CHECK(!postRes.ok);
        BOOST_CHECK(postRes.msg.find("First bid should include liquidation penalty of 5%") != std::string::npos);
        BOOST_CHECK_EQUAL(postB1, 0);
        BOOST_CHECK_EQUAL(postB2, 10 * COIN);
        BOOST_CHECK(!postBid.has_value());
    }

    // Non-positive bid rejection at DF25 (even when loanAmount == 0)
    {
        auto [zeroRes, zeroB1, zeroB2, zeroBid] =
            runAtHeight(static_cast<uint32_t>(consensus.DF25Height), 0, 0, std::nullopt, 0);
        BOOST_CHECK(!zeroRes.ok);
        BOOST_CHECK(zeroRes.msg.find("Bid amount must be greater than zero") != std::string::npos);
        BOOST_CHECK_EQUAL(zeroB2, 10 * COIN);
        BOOST_CHECK(!zeroBid.has_value());

        auto [negRes, negB1, negB2, negBid] =
            runAtHeight(static_cast<uint32_t>(consensus.DF25Height), 0, 0, std::nullopt, -1);
        BOOST_CHECK(!negRes.ok);
        BOOST_CHECK(negRes.msg.find("Bid amount must be greater than zero") != std::string::npos);
        BOOST_CHECK_EQUAL(negB2, 10 * COIN);
        BOOST_CHECK(!negBid.has_value());
    }
}

BOOST_AUTO_TEST_CASE(poolpair_create_update_liquidity_and_swap) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeVPConsensus();
    const CScript foundation = GetVPFoundationScript();
    const CScript lpUser = MakeVPKeyScript(0x21);
    const CScript trader = MakeVPKeyScript(0x22);

    const CTransaction foundTx = MakeVPAuthTx(coins, foundation, NextVPTestTx());
    const CTransaction lpTx = MakeVPAuthTx(coins, lpUser, NextVPTestTx());
    const CTransaction traderTx = MakeVPAuthTx(coins, trader, NextVPTestTx());

    const DCT_ID usdtId = CreateVPToken(mnview, consensus, "USDT", true, false);
    const DCT_ID dusdId = CreateVPToken(mnview, consensus, "DUSD", true, false);

    auto runPool = [&](const auto &msg, const CTransaction &tx, uint32_t height) -> Res {
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{height, 1000, consensus, &tmp};
        TransactionContext txCtx{coins, tx, blockCtx};
        auto res = CPoolPairsConsensus(blockCtx, txCtx)(msg);
        if (res.ok) {
            tmp.Flush();
        }
        return res;
    };

    // 1. CCreatePoolPairMessage error & success paths
    {
        CCreatePoolPairMessage msg;
        msg.idTokenA = DCT_ID{0};
        msg.idTokenB = usdtId;
        msg.commission = COIN / 500;
        msg.ownerAddress = foundation;
        msg.status = true;

        BOOST_CHECK(!runPool(msg, lpTx, 80).ok);  // non-foundation

        auto badComm = msg;
        badComm.commission = -1;
        BOOST_CHECK_EQUAL(runPool(badComm, foundTx, 80).msg, "wrong commission");
        badComm.commission = COIN + 1;
        BOOST_CHECK_EQUAL(runPool(badComm, foundTx, 80).msg, "wrong commission");

        auto slashSym = msg;
        slashSym.pairSymbol = "DFI/USDT";
        BOOST_CHECK_EQUAL(runPool(slashSym, foundTx, 80).msg, "token symbol should not contain '/'");

        auto badTokA = msg;
        badTokA.idTokenA = DCT_ID{999};
        BOOST_CHECK(!runPool(badTokA, foundTx, 80).ok);

        auto badTokB = msg;
        badTokB.idTokenB = DCT_ID{999};
        BOOST_CHECK(!runPool(badTokB, foundTx, 80).ok);

        auto badReward = msg;
        badReward.rewards.balances[DCT_ID{999}] = COIN;
        BOOST_CHECK(!runPool(badReward, foundTx, 80).ok);

        // Valid pool 1: DFI-USDT (with empty symbol -> auto-generated, and 0-value reward stripped)
        msg.rewards.balances[DCT_ID{0}] = 0;
        auto res1 = runPool(msg, foundTx, 80);
        BOOST_REQUIRE_MESSAGE(res1.ok, res1.msg);

        // Valid pool 2: USDT-DUSD (for multi-hop PoolSwapV2)
        CCreatePoolPairMessage msg2;
        msg2.idTokenA = usdtId;
        msg2.idTokenB = dusdId;
        msg2.commission = COIN / 500;
        msg2.ownerAddress = foundation;
        msg2.status = true;
        msg2.pairSymbol = "USDT-DUSD";
        const CTransaction foundTx2 = MakeVPAuthTx(coins, foundation, NextVPTestTx());
        BOOST_REQUIRE(runPool(msg2, foundTx2, 80).ok);
    }

    auto pool1 = mnview.GetPoolPair(DCT_ID{0}, usdtId);
    auto pool2 = mnview.GetPoolPair(usdtId, dusdId);
    BOOST_REQUIRE(pool1.has_value());
    BOOST_REQUIRE(pool2.has_value());
    const DCT_ID pool1Id = pool1->first;
    const DCT_ID pool2Id = pool2->first;

    // 2. CUpdatePoolPairMessage: non-foundation, missing pool, symbol rename pre/post-DF23, wipe rewards sentinel
    {
        CUpdatePoolPairMessage upd;
        upd.poolId = pool1Id;
        upd.status = true;
        upd.commission = COIN / 200;
        upd.ownerAddress = foundation;

        BOOST_CHECK(!runPool(upd, lpTx, 80).ok);

        auto missingPool = upd;
        missingPool.poolId = DCT_ID{999};
        BOOST_CHECK(!runPool(missingPool, foundTx, 80).ok);

        auto renamePre = upd;
        renamePre.pairSymbol = "DFI-USDT2";
        BOOST_CHECK_EQUAL(runPool(renamePre, foundTx, 60).msg, "Poolpair symbol cannot be changed below DF23 height");

        // Post-DF23 rename & wipe rewards sentinel
        auto renamePost = upd;
        renamePost.pairSymbol = "DFI-USDT-NEW";
        renamePost.pairName = "DFI USDT Pool";
        renamePost.rewards.balances[DCT_ID{std::numeric_limits<uint32_t>::max()}] =
            std::numeric_limits<CAmount>::max();
        auto updRes = runPool(renamePost, foundTx, 80);
        BOOST_REQUIRE_MESSAGE(updRes.ok, updRes.msg);
        BOOST_CHECK_EQUAL(mnview.GetToken(pool1Id)->symbol, "DFI-USDT-NEW");
    }

    // 3. CLiquidityMessage & CRemoveLiquidityMessage
    {
        BOOST_REQUIRE(mnview.AddBalance(lpUser, {DCT_ID{0}, 200 * COIN}).ok);
        BOOST_REQUIRE(mnview.AddBalance(lpUser, {usdtId, 400 * COIN}).ok);
        BOOST_REQUIRE(mnview.AddBalance(lpUser, {dusdId, 200 * COIN}).ok);

        // Wrong number of tokens (1) rejected
        CLiquidityMessage oneTok{{{lpUser, CBalances{{{DCT_ID{0}, 10 * COIN}}}}}, lpUser};
        BOOST_CHECK_EQUAL(runPool(oneTok, lpTx, 80).msg, "the pool pair requires two tokens");

        // Missing auth rejected
        CLiquidityMessage add1{
            {{lpUser, CBalances{{{DCT_ID{0}, 100 * COIN}, {usdtId, 100 * COIN}}}}},
            lpUser,
        };
        BOOST_CHECK(!runPool(add1, traderTx, 80).ok);

        // Valid AddLiquidity on both pools
        BOOST_REQUIRE(runPool(add1, lpTx, 80).ok);
        CLiquidityMessage add2{
            {{lpUser, CBalances{{{usdtId, 100 * COIN}, {dusdId, 100 * COIN}}}}},
            lpUser,
        };
        BOOST_REQUIRE(runPool(add2, lpTx, 80).ok);

        const CAmount lpShares = mnview.GetBalance(lpUser, pool1Id).nValue;
        BOOST_CHECK(lpShares > 0);

        // RemoveLiquidity errors: zero amount, missing pool, missing auth
        BOOST_CHECK(!runPool(CRemoveLiquidityMessage{lpUser, {pool1Id, 0}}, lpTx, 80).ok);
        BOOST_CHECK(!runPool(CRemoveLiquidityMessage{lpUser, {DCT_ID{999}, 10}}, lpTx, 80).ok);
        BOOST_CHECK(!runPool(CRemoveLiquidityMessage{lpUser, {pool1Id, lpShares / 2}}, traderTx, 80).ok);

        // Valid partial RemoveLiquidity (half of pool1 shares)
        const CAmount dfiBefore = mnview.GetBalance(lpUser, DCT_ID{0}).nValue;
        BOOST_REQUIRE(runPool(CRemoveLiquidityMessage{lpUser, {pool1Id, lpShares / 2}}, lpTx, 80).ok);
        BOOST_CHECK(mnview.GetBalance(lpUser, DCT_ID{0}).nValue > dfiBefore);
    }

    // 4. CPoolSwapMessage (single-hop) & CPoolSwapMessageV2 (2-hop DFI -> USDT -> DUSD)
    {
        BOOST_REQUIRE(mnview.AddBalance(trader, {DCT_ID{0}, 20 * COIN}).ok);

        CPoolSwapMessage swap1;
        swap1.from = trader;
        swap1.idTokenFrom = DCT_ID{0};
        swap1.amountFrom = 5 * COIN;
        swap1.to = trader;
        swap1.idTokenTo = usdtId;
        swap1.maxPrice = {std::numeric_limits<CAmount>::max(), COIN};

        BOOST_CHECK(!runPool(swap1, lpTx, 80).ok);  // wrong auth
        BOOST_REQUIRE(runPool(swap1, traderTx, 80).ok);
        BOOST_CHECK(mnview.GetBalance(trader, usdtId).nValue > 0);

        CPoolSwapMessageV2 swap2;
        swap2.swapInfo.from = trader;
        swap2.swapInfo.idTokenFrom = DCT_ID{0};
        swap2.swapInfo.amountFrom = 5 * COIN;
        swap2.swapInfo.to = trader;
        swap2.swapInfo.idTokenTo = dusdId;
        swap2.swapInfo.maxPrice = {std::numeric_limits<CAmount>::max(), COIN};
        swap2.poolIDs = {pool1Id, pool2Id};

        BOOST_CHECK(!runPool(swap2, lpTx, 80).ok);  // wrong auth
        BOOST_REQUIRE(runPool(swap2, traderTx, 80).ok);
        BOOST_CHECK(mnview.GetBalance(trader, dusdId).nValue > 0);
    }
}

BOOST_AUTO_TEST_CASE(loan_interest_overflow_and_close_vault_df25) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = MakeVPConsensus();
    consensus.DF25Height = 10000100;
    const uint32_t postH = static_cast<uint32_t>(consensus.DF25Height);
    const uint32_t preH = postH - 1;
    // PopulateLoansData checks Params().GetConsensus().DF25Height (1 in regtest).
    // Use a height >= Params().GetConsensus().DF18FortCanningGreatWorldHeight so V3 interest rates are used.
    const uint32_t df18H = static_cast<uint32_t>(Params().GetConsensus().DF18FortCanningGreatWorldHeight);
    const uint32_t paramDf25H = std::max(static_cast<uint32_t>(Params().GetConsensus().DF25Height), df18H + 10);
    BOOST_REQUIRE(Params().GetConsensus().DF25Height > 0);

    const CScript owner = MakeVPKeyScript(0x31);
    const CTransaction ownerTx = MakeVPAuthTx(coins, owner, NextVPTestTx());

    mnview.SetLastHeight(postH - 1);
    SetupVPPrices(mnview, {{"DFI", 2 * COIN}, {"DUSD", COIN}}, 1000);

    const DCT_ID dusdId = CreateVPToken(mnview, consensus, "DUSD", true, true);
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::LoanCollateralFactor}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, 0, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DFI", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, 5 * COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    BOOST_REQUIRE(mnview.StoreLoanScheme(MakeVPScheme("MIN150", 150, 2 * COIN)).ok);
    BOOST_REQUIRE(mnview.StoreDefaultLoanScheme("MIN150").ok);

    const CTransaction createTx = MakeVPAuthTx(coins, owner, NextVPTestTx(), consensus.vaultCreationFee);
    {
        CCustomCSView tmp(mnview);
        BlockContext blockCtx{postH, 1000, consensus, &tmp};
        TransactionContext txCtx{coins, createTx, blockCtx};
        auto res = CVaultsConsensus(blockCtx, txCtx)(CVaultMessage{owner, "MIN150"});
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        tmp.Flush();
    }
    const CVaultId vaultId = createTx.GetHash();
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {DCT_ID{0}, 100 * COIN}).ok);

    auto setRate = [&](CCustomCSView &view, DCT_ID tokenId, bool negative, uint64_t absAmount, uint32_t height) {
        CInterestRateV3 rate{};
        rate.height = height;
        rate.interestPerBlock = {negative, 0};
        rate.interestToHeight = {negative, base_uint<128>(absAmount) * HIGH_PRECISION_SCALER};
        view.WriteInterestRate(std::make_pair(vaultId, tokenId), rate, height);
    };

    const auto colls = mnview.GetVaultCollaterals(vaultId);
    BOOST_REQUIRE(colls.has_value());

    // 1. PopulateLoansData (via GetVaultAssets) post-DF25: positive overflow returns error instead of clamping debt to 0
    {
        CCustomCSView tmp(mnview);
        BOOST_REQUIRE(tmp.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        setRate(tmp, dusdId, false, static_cast<uint64_t>(std::numeric_limits<CAmount>::max()), paramDf25H);

        auto res = tmp.GetVaultAssets(vaultId, *colls, paramDf25H, 1000, false, false);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("overflow") != std::string::npos);
    }

    // 2. PopulateLoansData (via GetVaultAssets) post-DF25: negative interest subtracts cleanly and clamps to 0 without UB
    {
        CCustomCSView tmp(mnview);
        BOOST_REQUIRE(tmp.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        setRate(tmp, dusdId, true, static_cast<uint64_t>(25 * COIN), paramDf25H);

        auto res = tmp.GetVaultAssets(vaultId, *colls, paramDf25H, 1000, false, false);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(res.val->totalLoans, 75 * COIN);

        // Extreme negative interest clamps debt to 0
        setRate(tmp, dusdId, true, static_cast<uint64_t>(std::numeric_limits<CAmount>::max()), paramDf25H);
        auto clamped = tmp.GetVaultAssets(vaultId, *colls, paramDf25H, 1000, false, false);
        BOOST_REQUIRE_MESSAGE(clamped.ok, clamped.msg);
        BOOST_CHECK_EQUAL(clamped.val->totalLoans, 0);
    }

    // 3. PopulateLoansData (via GetVaultAssets) pre-DF25: non-overflowing boundary checks (avoid deliberate UB under UBSan)
    {
        const uint32_t paramPreDf25H = static_cast<uint32_t>(Params().GetConsensus().DF25Height) - 1;
        CCustomCSView tmp(mnview);
        BOOST_REQUIRE(tmp.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        setRate(tmp, dusdId, false, static_cast<uint64_t>(50 * COIN), paramPreDf25H);

        auto res = tmp.GetVaultAssets(vaultId, *colls, paramPreDf25H, 1000, false, false);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(res.val->totalLoans, 150 * COIN);

        setRate(tmp, dusdId, true, static_cast<uint64_t>(200 * COIN), paramPreDf25H);
        auto clamped = tmp.GetVaultAssets(vaultId, *colls, paramPreDf25H, 1000, false, false);
        BOOST_REQUIRE_MESSAGE(clamped.ok, clamped.msg);
        BOOST_CHECK_EQUAL(clamped.val->totalLoans, 0);
    }

    // Temporarily enable -negativeinterest to verify TrackNegativeInterest in CCloseVaultMessage
    const bool prevNegInt = gArgs.GetBoolArg("-negativeinterest", DEFAULT_NEGATIVE_INTEREST);
    gArgs.ForceSetArg("-negativeinterest", "1");
    struct RestoreNegInt {
        bool prev;
        ~RestoreNegInt() { gArgs.ForceSetArg("-negativeinterest", prev ? "1" : "0"); }
    } restoreNegInt{prevNegInt};

    auto runClose = [&](CCustomCSView &view, uint32_t height) -> Res {
        CCustomCSView tmp(view);
        BlockContext blockCtx{height, 1000, consensus, &tmp};
        TransactionContext txCtx{coins, ownerTx, blockCtx};
        auto res = CVaultsConsensus(blockCtx, txCtx)(CCloseVaultMessage{vaultId, owner});
        if (res.ok) {
            tmp.Flush();
        }
        return res;
    };

    // 4. CCloseVaultMessage post-DF25: positive overflow is rejected and vault/collateral remain intact
    {
        CCustomCSView tmp(mnview);
        BOOST_REQUIRE(tmp.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        setRate(tmp, dusdId, false, static_cast<uint64_t>(std::numeric_limits<CAmount>::max()), postH);

        auto res = runClose(tmp, postH);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("overflow") != std::string::npos);
        BOOST_CHECK(tmp.GetVault(vaultId).has_value());
        BOOST_CHECK_EQUAL(tmp.GetVaultCollaterals(vaultId)->balances.at(DCT_ID{0}), 100 * COIN);
    }

    // 5. CCloseVaultMessage post-DF25: negative interest partial debt rejected; full offset closes & tracks
    {
        CCustomCSView tmp(mnview);
        BOOST_REQUIRE(tmp.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        setRate(tmp, dusdId, true, static_cast<uint64_t>(25 * COIN), postH);
        auto res = runClose(tmp, postH);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("has loans") != std::string::npos);

        setRate(tmp, dusdId, true, static_cast<uint64_t>(200 * COIN), postH);
        res = runClose(tmp, postH);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(!tmp.GetVault(vaultId).has_value());
        BOOST_CHECK_EQUAL(tmp.GetBalance(owner, DCT_ID{0}).nValue, 100 * COIN + consensus.vaultCreationFee / 2);
        auto tmpAttrs = tmp.GetAttributes();
        BOOST_REQUIRE(tmpAttrs != nullptr);
        const CDataStructureV0 negKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::NegativeInt};
        const auto negBalances = tmpAttrs->GetValue(negKey, CBalances{});
        BOOST_CHECK_EQUAL(negBalances.balances.count(dusdId) ? negBalances.balances.at(dusdId) : 0, 100 * COIN);
    }

    // 6. CCloseVaultMessage post-DF25: extreme negative interest closes cleanly without UB
    {
        CCustomCSView tmp(mnview);
        BOOST_REQUIRE(tmp.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        setRate(tmp, dusdId, true, static_cast<uint64_t>(std::numeric_limits<CAmount>::max()), postH);
        auto res = runClose(tmp, postH);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(!tmp.GetVault(vaultId).has_value());
    }

    // 7. CCloseVaultMessage post-DF25: SubLoanToken failure aborts closure and preserves vault/collateral
    {
        CCustomCSView tmp(mnview);
        BOOST_REQUIRE(tmp.AddLoanToken(vaultId, {dusdId, 50 * COIN}).ok);
        setRate(tmp, dusdId, true, static_cast<uint64_t>(100 * COIN), postH);
        // Disable loan token metadata (both legacy key and attributes fallback) so SubLoanToken returns an error
        BOOST_REQUIRE(tmp.EraseLoanToken(dusdId).ok);
        auto attrs = tmp.GetAttributes();
        attrs->EraseKey(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled});
        BOOST_REQUIRE(tmp.SetVariable(*attrs).ok);
        auto res = runClose(tmp, postH);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(tmp.GetVault(vaultId).has_value());
        BOOST_CHECK_EQUAL(tmp.GetVaultCollaterals(vaultId)->balances.at(DCT_ID{0}), 100 * COIN);
    }

    // 8. CCloseVaultMessage pre-DF25: non-overflowing boundary check keeps pre-DF25 path working
    {
        CCustomCSView tmp(mnview);
        BOOST_REQUIRE(tmp.AddLoanToken(vaultId, {dusdId, 100 * COIN}).ok);
        setRate(tmp, dusdId, false, static_cast<uint64_t>(50 * COIN), preH);
        auto res = runClose(tmp, preH);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("has loans") != std::string::npos);
    }
}

BOOST_AUTO_TEST_SUITE_END()
