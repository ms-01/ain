// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <core_io.h>
#include <dfi/govvariables/icx_takerfee_per_btc.h>
#include <dfi/govvariables/loan_daily_reward.h>
#include <dfi/govvariables/loan_liquidation_penalty.h>
#include <dfi/govvariables/loan_splits.h>
#include <dfi/govvariables/lp_daily_dfi_reward.h>
#include <dfi/govvariables/lp_splits.h>
#include <dfi/govvariables/oracle_block_interval.h>
#include <dfi/govvariables/oracle_deviation.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/poolpairs.h>
#include <dfi/tokens.h>
#include <rpc/util.h>
#include <streams.h>
#include <test/setup_common.h>
#include <univalue.h>

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

namespace {

uint256 NextGovVarTestTx() {
    static int counter = 41000;
    std::stringstream ss;
    ss << std::hex << counter++;
    return uint256S(ss.str());
}

DCT_ID CreateGovVarToken(CCustomCSView &mnview, const std::string &symbol, bool isLPS = false) {
    CTokenImplementation tok;
    tok.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::DAT);
    if (isLPS) {
        tok.flags |= static_cast<uint8_t>(CToken::TokenFlags::LPS);
    }
    tok.symbol = symbol;
    tok.name = symbol;
    tok.creationTx = NextGovVarTestTx();
    BlockContext ctx{100, 10000, Params().GetConsensus(), &mnview};
    auto res = mnview.CreateToken(tok, ctx);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return *res.val;
}

DCT_ID CreateGovVarPool(CCustomCSView &mnview, DCT_ID tokenA, DCT_ID tokenB, const std::string &pairSymbol) {
    DCT_ID poolId = CreateGovVarToken(mnview, pairSymbol, true);
    CPoolPair pool;
    pool.idTokenA = tokenA;
    pool.idTokenB = tokenB;
    pool.commission = COIN / 500;
    pool.status = true;
    pool.creationTx = NextGovVarTestTx();
    pool.creationHeight = 100;
    auto res = mnview.SetPoolPair(poolId, 100, pool);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return poolId;
}

template <typename T>
T RoundTripSerialize(const T &var) {
    CDataStream ss(SER_DISK, CLIENT_VERSION);
    var.Serialize(ss);
    T out;
    out.Unserialize(ss);
    return out;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(govvariables_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(lp_loan_token_splits_lifecycle_and_validation) {
    CCustomCSView mnview(*pcustomcsview);
    const auto &consensus = Params().GetConsensus();
    const int fortCanning = consensus.DF11FortCanningHeight;

    DCT_ID tokA = CreateGovVarToken(mnview, "GVLA");
    DCT_ID tokB = CreateGovVarToken(mnview, "GVLB");
    DCT_ID pool1 = CreateGovVarPool(mnview, DCT_ID{0}, tokA, "DFI-GVLA");
    DCT_ID pool2 = CreateGovVarPool(mnview, DCT_ID{0}, tokB, "DFI-GVLB");

    auto created = GovVariable::Create("LP_LOAN_TOKEN_SPLITS");
    BOOST_REQUIRE(created != nullptr);
    BOOST_CHECK_EQUAL(created->GetName(), "LP_LOAN_TOKEN_SPLITS");

    LP_LOAN_TOKEN_SPLITS var;
    BOOST_CHECK(var.IsEmpty());

    // Import error: non-object
    BOOST_CHECK(!var.Import(UniValue(123)).ok);

    // Import error: invalid DCT_ID key
    UniValue badKeyObj(UniValue::VOBJ);
    badKeyObj.pushKV("not_a_num", UniValue("0.5"));
    BOOST_CHECK(!var.Import(badKeyObj).ok);

    // Valid import
    UniValue validObj(UniValue::VOBJ);
    validObj.pushKV(pool1.ToString(), UniValue("0.60000000"));
    validObj.pushKV(pool2.ToString(), UniValue("0.40000000"));
    BOOST_CHECK(var.Import(validObj).ok);
    BOOST_CHECK(!var.IsEmpty());

    // Export and serialization round-trip
    UniValue exported = var.Export();
    BOOST_REQUIRE(exported.isObject());
    BOOST_CHECK_EQUAL(exported.size(), 2u);
    auto deserialized = RoundTripSerialize(var);
    BOOST_CHECK_EQUAL(deserialized.splits.size(), 2u);
    BOOST_CHECK_EQUAL(deserialized.splits.at(pool1), 60000000);
    BOOST_CHECK_EQUAL(deserialized.splits.at(pool2), 40000000);

    // Validate: before FortCanning
    mnview.SetLastHeight(fortCanning - 1);
    auto res = var.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("FortCanning") != std::string::npos);

    // Validate: after FortCanning succeeds
    mnview.SetLastHeight(fortCanning);
    BOOST_CHECK_MESSAGE(var.Validate(mnview).ok, var.Validate(mnview).msg);

    // Validate: unknown pool
    LP_LOAN_TOKEN_SPLITS badPool;
    badPool.splits[DCT_ID{9999}] = COIN;
    res = badPool.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("not found") != std::string::npos);

    // Validate: negative percentage
    LP_LOAN_TOKEN_SPLITS negPct;
    negPct.splits[pool1] = -1;
    res = negPct.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("wrong percentage") != std::string::npos);

    // Validate: percentage > COIN
    LP_LOAN_TOKEN_SPLITS overPct;
    overPct.splits[pool1] = COIN + 1;
    res = overPct.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("wrong percentage") != std::string::npos);

    // Validate: total != COIN
    LP_LOAN_TOKEN_SPLITS badTotal;
    badTotal.splits[pool1] = COIN / 2;
    res = badTotal.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("total =") != std::string::npos);

    // Apply: sets reward loan pct for included pools and resets omitted pools
    BOOST_CHECK(var.Apply(mnview, fortCanning).ok);
    auto p1 = mnview.GetPoolPair(pool1);
    auto p2 = mnview.GetPoolPair(pool2);
    BOOST_REQUIRE(p1 && p2);
    BOOST_CHECK_EQUAL(p1->rewardLoanPct, 60000000);
    BOOST_CHECK_EQUAL(p2->rewardLoanPct, 40000000);

    // Re-apply with only pool1 resets pool2 to 0
    LP_LOAN_TOKEN_SPLITS onlyPool1;
    onlyPool1.splits[pool1] = COIN;
    BOOST_CHECK(onlyPool1.Apply(mnview, fortCanning + 1).ok);
    BOOST_CHECK_EQUAL(mnview.GetPoolPair(pool1)->rewardLoanPct, COIN);
    BOOST_CHECK_EQUAL(mnview.GetPoolPair(pool2)->rewardLoanPct, 0);

    // Erase error paths: invalid key, nonexistent id
    BOOST_CHECK(!var.Erase(mnview, fortCanning + 2, {"bad_id"}).ok);
    res = var.Erase(mnview, fortCanning + 2, {"9999"});
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("does not exists") != std::string::npos);

    // Erase valid key
    BOOST_CHECK(var.Erase(mnview, fortCanning + 2, {pool1.ToString()}).ok);
    BOOST_CHECK_EQUAL(var.splits.count(pool1), 0u);
    BOOST_CHECK_EQUAL(mnview.GetPoolPair(pool1)->rewardLoanPct, 0);
}

BOOST_AUTO_TEST_CASE(lp_splits_lifecycle_and_validation) {
    CCustomCSView mnview(*pcustomcsview);

    DCT_ID tokA = CreateGovVarToken(mnview, "GVPA");
    DCT_ID tokB = CreateGovVarToken(mnview, "GVPB");
    DCT_ID pool1 = CreateGovVarPool(mnview, DCT_ID{0}, tokA, "DFI-GVPA");
    DCT_ID pool2 = CreateGovVarPool(mnview, DCT_ID{0}, tokB, "DFI-GVPB");

    auto created = GovVariable::Create("LP_SPLITS");
    BOOST_REQUIRE(created != nullptr);
    BOOST_CHECK_EQUAL(created->GetName(), "LP_SPLITS");

    LP_SPLITS var;
    BOOST_CHECK(var.IsEmpty());

    // Import errors
    BOOST_CHECK(!var.Import(UniValue("not_an_object")).ok);
    UniValue badKeyObj(UniValue::VOBJ);
    badKeyObj.pushKV("xyz", UniValue("1.0"));
    BOOST_CHECK(!var.Import(badKeyObj).ok);

    // Valid import
    UniValue validObj(UniValue::VOBJ);
    validObj.pushKV(pool1.ToString(), UniValue("0.75000000"));
    validObj.pushKV(pool2.ToString(), UniValue("0.25000000"));
    BOOST_CHECK(var.Import(validObj).ok);
    BOOST_CHECK(!var.IsEmpty());

    // Export and serialization round-trip
    UniValue exported = var.Export();
    BOOST_REQUIRE(exported.isObject());
    BOOST_CHECK_EQUAL(exported.size(), 2u);
    auto deserialized = RoundTripSerialize(var);
    BOOST_CHECK_EQUAL(deserialized.splits.at(pool1), 75000000);
    BOOST_CHECK_EQUAL(deserialized.splits.at(pool2), 25000000);

    // Validate success
    BOOST_CHECK(var.Validate(mnview).ok);

    // Validate error paths
    LP_SPLITS unknownPool;
    unknownPool.splits[DCT_ID{8888}] = COIN;
    BOOST_CHECK(!unknownPool.Validate(mnview).ok);

    LP_SPLITS negSplit;
    negSplit.splits[pool1] = -10;
    BOOST_CHECK(!negSplit.Validate(mnview).ok);

    LP_SPLITS overSplit;
    overSplit.splits[pool1] = COIN + 10;
    BOOST_CHECK(!overSplit.Validate(mnview).ok);

    LP_SPLITS badTotal;
    badTotal.splits[pool1] = COIN / 4;
    BOOST_CHECK(!badTotal.Validate(mnview).ok);

    // Apply sets rewardPct and resets omitted pools
    BOOST_CHECK(var.Apply(mnview, 200).ok);
    BOOST_CHECK_EQUAL(mnview.GetPoolPair(pool1)->rewardPct, 75000000);
    BOOST_CHECK_EQUAL(mnview.GetPoolPair(pool2)->rewardPct, 25000000);

    LP_SPLITS onlyPool2;
    onlyPool2.splits[pool2] = COIN;
    BOOST_CHECK(onlyPool2.Apply(mnview, 201).ok);
    BOOST_CHECK_EQUAL(mnview.GetPoolPair(pool1)->rewardPct, 0);
    BOOST_CHECK_EQUAL(mnview.GetPoolPair(pool2)->rewardPct, COIN);

    // Erase errors and success
    BOOST_CHECK(!var.Erase(mnview, 202, {"invalid"}).ok);
    BOOST_CHECK(!var.Erase(mnview, 202, {"8888"}).ok);
    BOOST_CHECK(var.Erase(mnview, 202, {pool2.ToString()}).ok);
    BOOST_CHECK_EQUAL(var.splits.count(pool2), 0u);
    BOOST_CHECK_EQUAL(mnview.GetPoolPair(pool2)->rewardPct, 0);
}

BOOST_AUTO_TEST_CASE(oracle_block_interval_lifecycle_and_validation) {
    CCustomCSView mnview(*pcustomcsview);
    const int fortCanning = Params().GetConsensus().DF11FortCanningHeight;

    auto created = GovVariable::Create("ORACLE_BLOCK_INTERVAL");
    BOOST_REQUIRE(created != nullptr);
    BOOST_CHECK_EQUAL(created->GetName(), "ORACLE_BLOCK_INTERVAL");

    ORACLE_BLOCK_INTERVAL var;
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(var.Export().getInt<uint64_t>(), 0u);

    // Import non-number fails
    auto res = var.Import(UniValue("10"));
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("not a number") != std::string::npos);

    // Import valid number
    BOOST_CHECK(var.Import(UniValue(12)).ok);
    BOOST_CHECK(!var.IsEmpty());
    BOOST_CHECK_EQUAL(var.Export().getInt<uint64_t>(), 12u);

    auto deserialized = RoundTripSerialize(var);
    BOOST_CHECK(!deserialized.IsEmpty());
    BOOST_CHECK_EQUAL(*deserialized.blockInterval, 12u);

    // Validate before FortCanning fails
    mnview.SetLastHeight(fortCanning - 1);
    res = var.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("FortCanning") != std::string::npos);

    // Validate < 1 fails
    mnview.SetLastHeight(fortCanning);
    ORACLE_BLOCK_INTERVAL zeroVar;
    BOOST_CHECK(zeroVar.Import(UniValue(0)).ok);
    res = zeroVar.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("less than 1") != std::string::npos);

    // Validate >= 1 succeeds
    BOOST_CHECK(var.Validate(mnview).ok);

    // Apply and Erase
    BOOST_CHECK(var.Apply(mnview, fortCanning).ok);
    BOOST_CHECK_EQUAL(mnview.GetIntervalBlock(), 12u);

    BOOST_CHECK(var.Erase(mnview, fortCanning + 1, {}).ok);
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(mnview.GetIntervalBlock(),
                      static_cast<uint32_t>(60 * 60 / Params().GetConsensus().pos.nTargetSpacing));
}

BOOST_AUTO_TEST_CASE(loan_liquidation_penalty_lifecycle_and_validation) {
    CCustomCSView mnview(*pcustomcsview);
    const int fortCanning = Params().GetConsensus().DF11FortCanningHeight;

    auto created = GovVariable::Create("LOAN_LIQUIDATION_PENALTY");
    BOOST_REQUIRE(created != nullptr);
    BOOST_CHECK_EQUAL(created->GetName(), "LOAN_LIQUIDATION_PENALTY");

    LOAN_LIQUIDATION_PENALTY var;
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(var.Export().get_real(), 0.0);

    // Import and Export
    BOOST_CHECK(var.Import(UniValue("0.05000000")).ok);
    BOOST_CHECK(!var.IsEmpty());
    BOOST_CHECK_EQUAL(AmountFromValue(var.Export()), COIN / 20);

    auto deserialized = RoundTripSerialize(var);
    BOOST_CHECK(!deserialized.IsEmpty());
    BOOST_CHECK_EQUAL(*deserialized.penalty, COIN / 20);

    // Validate before FortCanning
    mnview.SetLastHeight(fortCanning - 1);
    auto res = var.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("FortCanning") != std::string::npos);

    // Validate below minimum (< 0.01 DFI)
    mnview.SetLastHeight(fortCanning);
    LOAN_LIQUIDATION_PENALTY tooSmall;
    BOOST_CHECK(tooSmall.Import(UniValue("0.00500000")).ok);
    res = tooSmall.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("less than 0.01 DFI") != std::string::npos);

    // Boundary == 0.01 DFI succeeds
    LOAN_LIQUIDATION_PENALTY exactMin;
    BOOST_CHECK(exactMin.Import(UniValue("0.01000000")).ok);
    BOOST_CHECK(exactMin.Validate(mnview).ok);

    // Validate >= 0.01 DFI succeeds
    BOOST_CHECK(var.Validate(mnview).ok);

    // Apply and Erase
    BOOST_CHECK(var.Apply(mnview, fortCanning).ok);
    BOOST_CHECK_EQUAL(mnview.GetLoanLiquidationPenalty(), COIN / 20);

    BOOST_CHECK(var.Erase(mnview, fortCanning + 1, {}).ok);
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(mnview.GetLoanLiquidationPenalty(), COIN / 20);  // default 5%
}

BOOST_AUTO_TEST_CASE(oracle_deviation_lifecycle_and_validation) {
    CCustomCSView mnview(*pcustomcsview);
    const int fortCanning = Params().GetConsensus().DF11FortCanningHeight;

    auto created = GovVariable::Create("ORACLE_DEVIATION");
    BOOST_REQUIRE(created != nullptr);
    BOOST_CHECK_EQUAL(created->GetName(), "ORACLE_DEVIATION");

    ORACLE_DEVIATION var;
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(var.Export().get_real(), 0.0);

    // Import and Export
    BOOST_CHECK(var.Import(UniValue("0.15000000")).ok);
    BOOST_CHECK(!var.IsEmpty());
    BOOST_CHECK_EQUAL(AmountFromValue(var.Export()), 15000000);

    auto deserialized = RoundTripSerialize(var);
    BOOST_CHECK(!deserialized.IsEmpty());
    BOOST_CHECK_EQUAL(*deserialized.deviation, 15000000);

    // Validate before FortCanning
    mnview.SetLastHeight(fortCanning - 1);
    auto res = var.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("FortCanning") != std::string::npos);

    // Validate below 1 percent (< COIN / 100)
    mnview.SetLastHeight(fortCanning);
    ORACLE_DEVIATION tooSmall;
    BOOST_CHECK(tooSmall.Import(UniValue("0.00999999")).ok);
    res = tooSmall.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("less than 1 percent") != std::string::npos);

    // Boundary == 1 percent succeeds
    ORACLE_DEVIATION exactMin;
    BOOST_CHECK(exactMin.Import(UniValue("0.01000000")).ok);
    BOOST_CHECK(exactMin.Validate(mnview).ok);

    // Apply and Erase
    BOOST_CHECK(var.Validate(mnview).ok);
    BOOST_CHECK(var.Apply(mnview, fortCanning).ok);
    BOOST_CHECK_EQUAL(mnview.GetPriceDeviation(), 15000000);

    BOOST_CHECK(var.Erase(mnview, fortCanning + 1, {}).ok);
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(mnview.GetPriceDeviation(), 3 * COIN / 10);  // default 30%
}

BOOST_AUTO_TEST_CASE(icx_takerfee_per_btc_lifecycle_and_validation) {
    CCustomCSView mnview(*pcustomcsview);

    auto created = GovVariable::Create("ICX_TAKERFEE_PER_BTC");
    BOOST_REQUIRE(created != nullptr);
    BOOST_CHECK_EQUAL(created->GetName(), "ICX_TAKERFEE_PER_BTC");

    ICX_TAKERFEE_PER_BTC var;
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(var.Export().get_real(), 0.0);

    // Validate zero or negative fails
    ICX_TAKERFEE_PER_BTC zeroVar;
    BOOST_CHECK(zeroVar.Import(UniValue("0")).ok);
    auto res = zeroVar.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("0 or less") != std::string::npos);

    ICX_TAKERFEE_PER_BTC negVar;
    negVar.takerFeePerBTC = -1;
    BOOST_CHECK(!negVar.Validate(mnview).ok);

    // Valid import, export, serialization
    BOOST_CHECK(var.Import(UniValue("0.00200000")).ok);
    BOOST_CHECK(!var.IsEmpty());
    BOOST_CHECK_EQUAL(AmountFromValue(var.Export()), 200000);
    auto deserialized = RoundTripSerialize(var);
    BOOST_CHECK_EQUAL(*deserialized.takerFeePerBTC, 200000);

    // Validate, Apply, Erase
    BOOST_CHECK(var.Validate(mnview).ok);
    BOOST_CHECK(var.Apply(mnview, 150).ok);
    BOOST_CHECK_EQUAL(mnview.ICXGetTakerFeePerBTC(), 200000);

    BOOST_CHECK(var.Erase(mnview, 151, {}).ok);
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(mnview.ICXGetTakerFeePerBTC(), CICXMakeOffer::DEFAULT_TAKER_FEE_PER_BTC);
}

BOOST_AUTO_TEST_CASE(lp_daily_loan_token_reward_lifecycle_and_validation) {
    CCustomCSView mnview(*pcustomcsview);
    const int fortCanning = Params().GetConsensus().DF11FortCanningHeight;

    auto created = GovVariable::Create("LP_DAILY_LOAN_TOKEN_REWARD");
    BOOST_REQUIRE(created != nullptr);
    BOOST_CHECK_EQUAL(created->GetName(), "LP_DAILY_LOAN_TOKEN_REWARD");

    LP_DAILY_LOAN_TOKEN_REWARD var;
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(var.Export().get_real(), 0.0);

    BOOST_CHECK(var.Import(UniValue("50.00000000")).ok);
    BOOST_CHECK(!var.IsEmpty());
    BOOST_CHECK_EQUAL(AmountFromValue(var.Export()), 50 * COIN);

    auto deserialized = RoundTripSerialize(var);
    BOOST_CHECK_EQUAL(*deserialized.dailyReward, 50 * COIN);

    // Validate before FortCanning
    mnview.SetLastHeight(fortCanning - 1);
    auto res = var.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("FortCanning") != std::string::npos);

    // Validate at/after FortCanning (always rejected manually)
    mnview.SetLastHeight(fortCanning);
    res = var.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("Cannot be set manually") != std::string::npos);

    // Apply and Erase
    BOOST_CHECK(var.Apply(mnview, fortCanning).ok);
    BOOST_CHECK(var.Erase(mnview, fortCanning + 1, {}).ok);
    BOOST_CHECK(var.IsEmpty());
}

BOOST_AUTO_TEST_CASE(lp_daily_dfi_reward_lifecycle_and_validation) {
    CCustomCSView mnview(*pcustomcsview);
    const int eunos = Params().GetConsensus().DF8EunosHeight;

    auto created = GovVariable::Create("LP_DAILY_DFI_REWARD");
    BOOST_REQUIRE(created != nullptr);
    BOOST_CHECK_EQUAL(created->GetName(), "LP_DAILY_DFI_REWARD");

    LP_DAILY_DFI_REWARD var;
    BOOST_CHECK(var.IsEmpty());
    BOOST_CHECK_EQUAL(var.Export().get_real(), 0.0);

    BOOST_CHECK(var.Import(UniValue("100.00000000")).ok);
    BOOST_CHECK(!var.IsEmpty());
    BOOST_CHECK_EQUAL(AmountFromValue(var.Export()), 100 * COIN);

    auto deserialized = RoundTripSerialize(var);
    BOOST_CHECK_EQUAL(*deserialized.dailyReward, 100 * COIN);

    // Validate before Eunos succeeds
    mnview.SetLastHeight(eunos - 1);
    BOOST_CHECK(var.Validate(mnview).ok);

    // Validate at/after Eunos fails
    mnview.SetLastHeight(eunos);
    auto res = var.Validate(mnview);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK(res.msg.find("Eunos") != std::string::npos);

    // Apply and Erase
    BOOST_CHECK(var.Apply(mnview, eunos - 1).ok);
    BOOST_CHECK(var.Erase(mnview, eunos, {}).ok);
    BOOST_CHECK(var.IsEmpty());
}

BOOST_AUTO_TEST_SUITE_END()
