// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <dfi/accountshistory.h>
#include <dfi/errors.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/undo.h>
#include <key.h>
#include <key_io.h>
#include <script/standard.h>
#include <streams.h>
#include <test/setup_common.h>
#include <univalue.h>
#include <util/time.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

uint256 NextAttrTestTx() {
    static int counter = 1000;
    std::stringstream ss;
    ss << std::hex << counter++;
    return uint256S(ss.str());
}

UniValue MakeObj(const std::string &key, const UniValue &value) {
    UniValue obj(UniValue::VOBJ);
    obj.pushKV(key, value);
    return obj;
}

UniValue MakeStrArr(const std::vector<std::string> &items) {
    UniValue arr(UniValue::VARR);
    for (const auto &item : items) {
        arr.push_back(item);
    }
    return arr;
}

std::string MakeP2PKHAddress(unsigned char seed) {
    CKey key;
    std::vector<unsigned char> secret(32, seed);
    key.Set(secret.begin(), secret.end(), true);
    return EncodeDestination(PKHash(key.GetPubKey()));
}

DCT_ID CreateTestToken(CCustomCSView &mnview,
                       const std::string &symbol,
                       bool isDAT = true,
                       bool isLoanToken = false,
                       bool isLPS = false) {
    CTokenImplementation token;
    token.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
    if (isDAT) {
        token.flags |= static_cast<uint8_t>(CToken::TokenFlags::DAT);
    }
    if (isLoanToken) {
        token.flags |= static_cast<uint8_t>(CToken::TokenFlags::LoanToken);
    }
    if (isLPS) {
        token.flags |= static_cast<uint8_t>(CToken::TokenFlags::LPS);
    }
    token.creationTx = NextAttrTestTx();
    token.symbol = symbol;
    token.name = symbol + " Token";

    BlockContext ctx{std::numeric_limits<uint32_t>::max(), 0, Params().GetConsensus(), &mnview};
    auto res = mnview.CreateToken(token, ctx);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return *res.val;
}

DCT_ID CreateTestLoanToken(CCustomCSView &mnview, const std::string &symbol, CAmount interest = 5 * COIN) {
    auto id = CreateTestToken(mnview, symbol, /*isDAT=*/true, /*isLoanToken=*/true);
    CLoanSetLoanTokenImplementation loanToken;
    loanToken.symbol = symbol;
    loanToken.name = symbol + " Loan";
    loanToken.interest = interest;
    loanToken.fixedIntervalPriceId = {symbol, "USD"};
    loanToken.creationTx = NextAttrTestTx();
    BOOST_REQUIRE(mnview.SetLoanToken(loanToken, id).ok);
    return id;
}

DCT_ID CreateTestPoolPair(CCustomCSView &mnview, DCT_ID idA, DCT_ID idB, const std::string &symbol) {
    auto poolTokenId = CreateTestToken(mnview, symbol, /*isDAT=*/true, /*isLoanToken=*/false, /*isLPS=*/true);
    CPoolPair pool;
    pool.idTokenA = idA;
    pool.idTokenB = idB;
    pool.commission = COIN / 500;
    pool.ownerAddress = CScript() << OP_TRUE;
    pool.status = true;
    pool.creationTx = NextAttrTestTx();
    pool.creationHeight = 1;
    BOOST_REQUIRE(mnview.SetPoolPair(poolTokenId, 1, pool).ok);
    return poolTokenId;
}

uint32_t HighValidHeight() {
    const auto &c = Params().GetConsensus();
    const int maxHeight = std::max({
        c.DF14FortCanningHillHeight,
        c.DF15FortCanningRoadHeight,
        c.DF16FortCanningCrunchHeight,
        c.DF17FortCanningSpringHeight,
        c.DF18FortCanningGreatWorldHeight,
        c.DF19FortCanningEpilogueHeight,
        c.DF20GrandCentralHeight,
        c.DF21GrandCentralEpilogueHeight,
        c.DF22MetachainHeight,
        c.DF23Height,
        c.DF24Height,
    });
    return static_cast<uint32_t>(std::max(maxHeight, 100) + 100);
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(gov_attributes_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(import_and_export_core_types_round_trip) {
    ATTRIBUTES attrs;
    BOOST_CHECK(attrs.IsEmpty());
    BOOST_CHECK_EQUAL(attrs.GetName(), "ATTRIBUTES");

    UniValue input(UniValue::VOBJ);
    // Params / Feature / DFIPs
    input.pushKV("v0/params/feature/evm", "true");
    input.pushKV("v0/params/feature/transferdomain", "false");
    input.pushKV("v0/params/feature/gov", "true");
    input.pushKV("v0/params/dfip2201/active", "true");
    input.pushKV("v0/params/dfip2201/premium", "2.5%");
    input.pushKV("v0/params/dfip2201/minswap", "0.01");
    input.pushKV("v0/params/dfip2203/active", "false");
    input.pushKV("v0/params/dfip2203/reward_pct", "0.05");
    input.pushKV("v0/params/dfip2203/fee_pct", "ignored_alias");
    input.pushKV("v0/params/dfip2203/block_period", "2880");
    input.pushKV("v0/params/dfip2203/start_block", "5000");
    input.pushKV("v0/params/dfip2206a/dusd_interest_burn", "true");
    input.pushKV("v0/params/dfip2211f/liquidity_calc_sampling_period", "120");
    input.pushKV("v0/params/dfip2211f/average_liquidity_percentage", "10%");
    input.pushKV("v0/params/governance/govheight_min_blocks", "10");
    input.pushKV("v0/params/dtoken_restart/500", "25%");

    // EVM block params
    input.pushKV("v0/evm/block/finality_count", "100");
    input.pushKV("v0/evm/block/gas_limit", "30000000");
    input.pushKV("v0/evm/block/gas_target_factor", "2");
    input.pushKV("v0/evm/block/rbf_increment_fee_pct", "10%");

    // Governance proposals
    input.pushKV("v0/gov/proposals/fee_redistribution", "true");
    input.pushKV("v0/gov/proposals/fee_burn_pct", "50%");
    input.pushKV("v0/gov/proposals/cfp_fee", "1%");
    input.pushKV("v0/gov/proposals/voc_fee", "5");
    input.pushKV("v0/gov/proposals/voting_period", "70000");
    input.pushKV("v0/gov/proposals/cfp_max_cycles", "100");

    // TransferDomain
    input.pushKV("v0/transferdomain/dvm-evm/enabled", "true");
    input.pushKV("v0/transferdomain/dvm-evm/native-enabled", "true");
    input.pushKV("v0/transferdomain/dvm-evm/dat-enabled", "true");
    input.pushKV("v0/transferdomain/dvm-evm/src-formats", MakeStrArr({"p2pkh", "bech32"}));
    input.pushKV("v0/transferdomain/dvm-evm/dest-formats", MakeStrArr({"erc55"}));
    input.pushKV("v0/transferdomain/dvm-evm/disallowed", MakeStrArr({"DUSD"}));
    input.pushKV("v0/transferdomain/evm-dvm/enabled", "true");
    input.pushKV("v0/transferdomain/evm-dvm/src-formats", MakeStrArr({"erc55"}));
    input.pushKV("v0/transferdomain/evm-dvm/dest-formats", MakeStrArr({"p2pkh", "bech32"}));
    input.pushKV("v0/transferdomain/evm-dvm/auth-formats", MakeStrArr({"bech32-erc55", "p2pkh-erc55"}));

    // Vaults & Rules & Locks & Oracles
    input.pushKV("v0/vaults/dusd-vault/enabled", "true");
    input.pushKV("v0/vaults/params/creation_fee", "1.5");
    input.pushKV("v0/rules/tx/core_op_return_max_size_bytes", "80");
    input.pushKV("v0/rules/tx/dvm_op_return_max_size_bytes", "1024");
    input.pushKV("v0/rules/tx/evm_op_return_max_size_bytes", "65536");
    input.pushKV("v0/locks/token/5", "true");
    input.pushKV("v0/oracles/splits/fractional_enabled", "true");
    input.pushKV("v0/oracles/splits/1000", "5/2");
    input.pushKV("v0/oracles/splits/1001", "6/1.5");

    // Token & Poolpair attributes (including extended keys and legacy keyId==0 mapping)
    input.pushKV("v0/token/5/payback_dfi", "true");
    input.pushKV("v0/token/5/payback_dfi_fee_pct", "0.01");
    input.pushKV("v0/token/6/loan_payback/0", "true");
    input.pushKV("v0/token/6/loan_payback_fee_pct/0", "2%");
    input.pushKV("v0/token/5/loan_payback/7", "true");
    input.pushKV("v0/token/5/loan_payback_fee_pct/7", "3%");
    input.pushKV("v0/token/5/dex_in_fee_pct", "0.005");
    input.pushKV("v0/token/5/dex_out_fee_pct", "0.01");
    input.pushKV("v0/token/5/fixed_interval_price_id", " TSLA / USD ");
    input.pushKV("v0/token/5/loan_collateral_enabled", "true");
    input.pushKV("v0/token/5/loan_collateral_factor", "0.5");
    input.pushKV("v0/token/5/loan_minting_enabled", "true");
    input.pushKV("v0/token/5/loan_minting_interest", "-1.25");
    input.pushKV("v0/poolpairs/9/token_a_fee_pct", "0.02");
    input.pushKV("v0/poolpairs/9/token_a_fee_direction", "IN");
    input.pushKV("v0/poolpairs/9/token_b_fee_pct", "0.03");
    input.pushKV("v0/poolpairs/9/token_b_fee_direction", "Out");

    auto res = attrs.Import(input);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    BOOST_CHECK(!attrs.IsEmpty());
    BOOST_CHECK(attrs.CheckKeys().ok);

    // Verify typed values
    BOOST_CHECK_EQUAL(
        attrs.GetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EVMEnabled}, false), true);
    BOOST_CHECK_EQUAL(
        attrs.GetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2201, DFIPKeys::Premium}, CAmount{0}),
        2500000);
    BOOST_CHECK_EQUAL(
        attrs.GetValue(CDataStructureV0{AttributeTypes::EVMType, EVMIDs::Block, EVMKeys::RbfIncrementMinPct}, CAmount{0}),
        10000000);
    BOOST_CHECK_EQUAL(
        attrs.GetValue(CDataStructureV0{AttributeTypes::Token, 5, TokenKeys::PaybackDFIFeePCT}, CAmount{0}),
        1000000);
    // Legacy keyId==0 mapping: v0/token/6/loan_payback_fee_pct/0 -> PaybackDFIFeePCT
    BOOST_CHECK_EQUAL(
        attrs.GetValue(CDataStructureV0{AttributeTypes::Token, 6, TokenKeys::PaybackDFI}, false), true);
    BOOST_CHECK_EQUAL(
        attrs.GetValue(CDataStructureV0{AttributeTypes::Token, 6, TokenKeys::PaybackDFIFeePCT}, CAmount{0}),
        2000000);
    BOOST_CHECK_EQUAL(
        attrs.GetValue(CDataStructureV0{AttributeTypes::Token, 5, TokenKeys::LoanPaybackFeePCT, 7}, CAmount{0}),
        3000000);
    BOOST_CHECK_EQUAL(
        attrs.GetValue(CDataStructureV0{AttributeTypes::Token, 5, TokenKeys::LoanMintingInterest}, CAmount{0}),
        -125000000);

    auto pair = attrs.GetValue(CDataStructureV0{AttributeTypes::Token, 5, TokenKeys::FixedIntervalPriceId},
                               CTokenCurrencyPair{});
    BOOST_CHECK_EQUAL(pair.first, "TSLA");
    BOOST_CHECK_EQUAL(pair.second, "USD");

    auto exported = attrs.Export();
    BOOST_CHECK(exported.isObject());
    BOOST_CHECK_EQUAL(exported["v0/params/feature/evm"].get_str(), "true");
    BOOST_CHECK_EQUAL(exported["v0/params/dfip2203/reward_pct"].get_str(), "0.05");
    BOOST_CHECK_EQUAL(exported["v0/params/dfip2203/fee_pct"].get_str(), "0.05");
    BOOST_CHECK_EQUAL(exported["v0/params/dfip2203/block_period"].get_str(), "2880");
    BOOST_CHECK_EQUAL(exported["v0/evm/block/gas_limit"].get_str(), "30000000");
    BOOST_CHECK_EQUAL(exported["v0/poolpairs/9/token_a_fee_direction"].get_str(), "in");
    BOOST_CHECK_EQUAL(exported["v0/poolpairs/9/token_b_fee_direction"].get_str(), "out");
    BOOST_CHECK_EQUAL(exported["v0/token/5/fixed_interval_price_id"].get_str(), "TSLA/USD");
    BOOST_CHECK_EQUAL(exported["v0/oracles/splits/1000"].get_str(), "5/2");
    BOOST_CHECK_EQUAL(exported["v0/oracles/splits/1001"].get_str(), "6/1.5");
    BOOST_CHECK_EQUAL(exported["v0/params/dtoken_restart/500"].get_str(), "0.25");

    // ExportFiltered: PrefixedAttributes
    auto evmFiltered = attrs.ExportFiltered(GovVarsFilter::PrefixedAttributes, "v0/evm/");
    BOOST_CHECK_EQUAL(evmFiltered.size(), 4u);
    BOOST_CHECK(evmFiltered.exists("v0/evm/block/gas_limit"));
    BOOST_CHECK(!evmFiltered.exists("v0/params/feature/evm"));

    // ExportFiltered: Version2Dot7 hides loan/oracle token keys
    auto v27 = attrs.ExportFiltered(GovVarsFilter::Version2Dot7, "");
    BOOST_CHECK(!v27.exists("v0/token/5/loan_collateral_enabled"));
    BOOST_CHECK(!v27.exists("v0/token/5/loan_collateral_factor"));
    BOOST_CHECK(!v27.exists("v0/token/5/loan_minting_enabled"));
    BOOST_CHECK(!v27.exists("v0/token/5/loan_minting_interest"));
    BOOST_CHECK(!v27.exists("v0/token/5/fixed_interval_price_id"));
    BOOST_CHECK(v27.exists("v0/token/5/payback_dfi"));

    // ExportFiltered: LiveAttributes returns empty when no live keys exist, and returns live keys when set
    BOOST_CHECK_EQUAL(attrs.ExportFiltered(GovVarsFilter::LiveAttributes, "").size(), 0u);
    CTransferDomainStatsLive tdStats{};
    tdStats.dvmEvmTotal.Add({DCT_ID{0}, 5 * COIN});
    attrs.SetValue(CTransferDomainStatsLive::Key, tdStats);
    auto liveOnly = attrs.ExportFiltered(GovVarsFilter::LiveAttributes, "");
    BOOST_CHECK(liveOnly.exists("v0/live/economy/transferdomain/dvm-evm/0/total"));
    BOOST_CHECK(!liveOnly.exists("v0/params/feature/evm"));

    // Serialization round-trip
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << attrs;
    ATTRIBUTES decoded;
    ss >> decoded;
    BOOST_CHECK_EQUAL(
        decoded.GetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EVMEnabled}, false),
        true);
    BOOST_CHECK_EQUAL(
        decoded.GetValue(CDataStructureV0{AttributeTypes::Token, 5, TokenKeys::LoanPaybackFeePCT, 7}, CAmount{0}),
        3000000);
    BOOST_CHECK_EQUAL(
        decoded.GetValue(CDataStructureV0{AttributeTypes::EVMType, EVMIDs::Block, EVMKeys::GasLimit}, uint64_t{0}),
        30000000u);
}

BOOST_AUTO_TEST_CASE(import_rejects_malformed_keys_and_values) {
    auto expectFail = [](const UniValue &val, const std::string &label) {
        ATTRIBUTES attrs;
        auto res = attrs.Import(val);
        BOOST_CHECK_MESSAGE(!res.ok, "Expected Import failure for: " + label);
    };

    // Non-object input
    expectFail(UniValue("not-an-object"), "non-object UniValue");
    expectFail(UniValue(UniValue::VARR), "array UniValue");

    // Key structure errors
    expectFail(MakeObj(std::string(129, 'a'), "true"), "key longer than 128 bytes");
    expectFail(MakeObj("", "true"), "empty key");
    expectFail(MakeObj("v1/params/feature/evm", "true"), "unsupported version v1");
    expectFail(MakeObj("v0/params/feature", "true"), "too few key segments");
    expectFail(MakeObj("v0/params/feature/evm/extra", "true"), "too many segments for non-extended key");
    expectFail(MakeObj("v0/token/5/loan_payback", "true"), "extended key missing 5th segment");
    expectFail(MakeObj("v0/token/5/loan_payback/notanint", "true"), "extended key non-int 5th segment");
    expectFail(MakeObj("v0/unknown/feature/evm", "true"), "unknown attribute type");
    expectFail(MakeObj("v0/params/unknown/active", "true"), "unknown param id");
    expectFail(MakeObj("v0/locks/unknown/5", "true"), "unknown locks id");
    expectFail(MakeObj("v0/locks/token/notint", "true"), "non-int lock token id");
    expectFail(MakeObj("v0/evm/unknown/gas_limit", "10"), "unknown evm id");
    expectFail(MakeObj("v0/oracles/unknown/100", "5/2"), "unknown oracle id");
    expectFail(MakeObj("v0/gov/unknown/quorum", "0.01"), "unknown governance id");
    expectFail(MakeObj("v0/transferdomain/unknown/enabled", "true"), "unknown transferdomain id");
    expectFail(MakeObj("v0/vaults/unknown/enabled", "true"), "unknown vaults id");
    expectFail(MakeObj("v0/rules/unknown/core_op_return_max_size_bytes", "80"), "unknown rules id");
    expectFail(MakeObj("v0/token/notint/payback_dfi", "true"), "non-int token id");
    expectFail(MakeObj("v0/params/feature/nonexistent_key", "true"), "unknown key");
    expectFail(MakeObj("v0/params/dfip2201/block_period", "100"), "mismatched key for dfip2201");
    expectFail(MakeObj("v0/transferdomain/dvm-evm/auth-formats", MakeStrArr({"p2pkh-erc55"})),
               "auth-formats disallowed for dvm-evm");
    expectFail(MakeObj("v0/live/economy/loans", "1"), "live attribute cannot be set externally");

    // Value parsing errors
    expectFail(MakeObj("v0/params/feature/evm", "yes"), "invalid bool");
    expectFail(MakeObj("v0/params/feature/evm", "1"), "numeric bool");
    expectFail(MakeObj("v0/params/dfip2201/premium", "1.01"), "pct > 100%");
    expectFail(MakeObj("v0/params/dfip2201/premium", "101%"), "pct > 100% with suffix");
    expectFail(MakeObj("v0/params/dfip2201/premium", "-0.05"), "negative pct");
    expectFail(MakeObj("v0/params/dfip2203/block_period", "0"), "block_period == 0");
    expectFail(MakeObj("v0/params/dfip2203/block_period", "-1"), "block_period < 0");
    expectFail(MakeObj("v0/evm/block/gas_target_factor", "0"), "gas_target_factor == 0");
    expectFail(MakeObj("v0/evm/block/gas_limit", "-5"), "negative uint64");
    expectFail(MakeObj("v0/gov/proposals/voting_period", "-1"), "negative uint32");
    expectFail(MakeObj("v0/vaults/params/creation_fee", "-1"), "negative positive float");
    expectFail(MakeObj("v0/token/5/loan_minting_interest", "abc"), "invalid float");
    expectFail(MakeObj("v0/token/5/fixed_interval_price_id", "BTCUSD"), "currency pair missing slash");
    expectFail(MakeObj("v0/token/5/fixed_interval_price_id", "/USD"), "currency pair empty token");
    expectFail(MakeObj("v0/poolpairs/1/token_a_fee_direction", "sideways"), "invalid fee direction");
    expectFail(MakeObj("v0/transferdomain/dvm-evm/src-formats", MakeStrArr({})), "empty address format array");
    expectFail(MakeObj("v0/transferdomain/dvm-evm/src-formats", MakeStrArr({"taproot"})), "unknown address format");
    expectFail(MakeObj("v0/transferdomain/evm-dvm/auth-formats", MakeStrArr({})), "empty auth format array");
    expectFail(MakeObj("v0/transferdomain/evm-dvm/auth-formats", MakeStrArr({"bech32"})), "unknown auth format");
    {
        UniValue badDisallowed(UniValue::VARR);
        badDisallowed.push_back(123);
        expectFail(MakeObj("v0/transferdomain/dvm-evm/disallowed", badDisallowed), "non-string in disallowed array");
    }
    expectFail(MakeObj("v0/oracles/splits/1000", "5"), "split missing multiplier");
    expectFail(MakeObj("v0/oracles/splits/1000", "5/0"), "split zero integer multiplier");
    expectFail(MakeObj("v0/oracles/splits/1000", "5/0.0"), "split zero float multiplier");
    expectFail(MakeObj("v0/oracles/splits/1000", "-1/2"), "split negative token id");
    expectFail(MakeObj("v0/params/dtoken_restart/500", "0"), "dtoken_restart 0%");
    expectFail(MakeObj("v0/params/dtoken_restart/500", "100%"), "dtoken_restart 100%");
}

BOOST_AUTO_TEST_CASE(check_keys_rejects_corrupted_entries) {
    {
        ATTRIBUTES attrs;
        attrs.SetValue(CDataStructureV1{}, true);
        BOOST_CHECK(!attrs.CheckKeys().ok);
    }
    {
        ATTRIBUTES attrs;
        attrs.SetValue(CDataStructureV0{0xFF, 0, 0}, true);
        BOOST_CHECK(!attrs.CheckKeys().ok);
    }
    {
        ATTRIBUTES attrs;
        attrs.SetValue(CDataStructureV0{AttributeTypes::Param, 0xFF, DFIPKeys::Active}, true);
        BOOST_CHECK(!attrs.CheckKeys().ok);
    }
    {
        ATTRIBUTES attrs;
        attrs.SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2201, DFIPKeys::BlockPeriod}, CAmount{10});
        BOOST_CHECK(!attrs.CheckKeys().ok);
    }
    {
        ATTRIBUTES attrs;
        attrs.SetValue(CDataStructureV0{AttributeTypes::EVMType, 0xFF, EVMKeys::GasLimit}, uint64_t{1});
        BOOST_CHECK(!attrs.CheckKeys().ok);
    }
    {
        ATTRIBUTES attrs;
        attrs.SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::AuthFormats},
                       XVmAddressFormatItems{});
        BOOST_CHECK(!attrs.CheckKeys().ok);
    }
}

BOOST_AUTO_TEST_CASE(validate_height_gates_and_state_invariants) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    const auto &consensus = Params().GetConsensus();

    auto datId = CreateTestToken(mnview, "USDT", /*isDAT=*/true, /*isLoanToken=*/false);
    auto nonDatId = CreateTestToken(mnview, "CUSTOM", /*isDAT=*/false, /*isLoanToken=*/false);
    auto loanId = CreateTestLoanToken(mnview, "TSLA", 5 * COIN);
    auto poolId = CreateTestPoolPair(mnview, DCT_ID{0}, datId, "DFI-USDT");

    // Pre-FortCanningHill fails for any attribute
    if (consensus.DF14FortCanningHillHeight > 0) {
        mnview.SetLastHeight(consensus.DF14FortCanningHillHeight - 1);
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/params/dfip2201/active", "true")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);
    }

    // Height gates when respective fork heights are > 0
    auto checkHeightGate = [&](int forkHeight, const std::string &key, const UniValue &val) {
        if (forkHeight <= consensus.DF14FortCanningHillHeight) {
            return;
        }
        mnview.SetLastHeight(forkHeight - 1);
        ATTRIBUTES attrs;
        BOOST_REQUIRE_MESSAGE(attrs.Import(MakeObj(key, val)).ok, "Import failed for " + key);
        BOOST_CHECK_MESSAGE(!attrs.Validate(mnview).ok, "Expected height gate failure for " + key);
    };

    checkHeightGate(consensus.DF15FortCanningRoadHeight, "v0/params/dfip2203/active", "true");
    checkHeightGate(consensus.DF16FortCanningCrunchHeight, "v0/locks/token/" + std::to_string(loanId.v), "true");
    checkHeightGate(consensus.DF17FortCanningSpringHeight, "v0/params/dfip2206a/dusd_interest_burn", "true");
    checkHeightGate(consensus.DF20GrandCentralHeight, "v0/params/feature/gov", "true");
    checkHeightGate(consensus.DF21GrandCentralEpilogueHeight, "v0/params/feature/mint-tokens-to-address", "true");
    checkHeightGate(consensus.DF22MetachainHeight, "v0/params/feature/evm", "true");
    checkHeightGate(consensus.DF22MetachainHeight, "v0/evm/block/gas_limit", "30000000");
    checkHeightGate(consensus.DF22MetachainHeight, "v0/transferdomain/dvm-evm/enabled", "true");
    checkHeightGate(consensus.DF22MetachainHeight, "v0/vaults/dusd-vault/enabled", "true");
    checkHeightGate(consensus.DF22MetachainHeight, "v0/rules/tx/core_op_return_max_size_bytes", "80");
    checkHeightGate(consensus.DF23Height, "v0/vaults/params/creation_fee", "1");
    checkHeightGate(consensus.DF23Height, "v0/oracles/splits/fractional_enabled", "true");
    checkHeightGate(consensus.DF24Height, "v0/params/feature/ascending_block_time", "true");
    checkHeightGate(consensus.DF24Height, "v0/params/governance/govheight_min_blocks", "5");

    // Set height past all forks for state-invariant tests
    const uint32_t validHeight = HighValidHeight();
    mnview.SetLastHeight(validHeight);

    // Missing token / loan token / pool rejected
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/token/99999/payback_dfi", "true")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/token/" + std::to_string(datId.v) + "/payback_dfi", "true")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // datId is not a loan token
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/token/" + std::to_string(loanId.v) + "/payback_dfi", "true")).ok);
        BOOST_CHECK(attrs.Validate(mnview).ok);
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/poolpairs/99999/token_a_fee_pct", "0.01")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/poolpairs/" + std::to_string(poolId.v) + "/token_a_fee_pct", "0.01")).ok);
        BOOST_CHECK(attrs.Validate(mnview).ok);
    }

    // Collateral enabled requires fixed_interval_price_id and DAT token post-DF22
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(
            attrs.Import(MakeObj("v0/token/" + std::to_string(datId.v) + "/loan_collateral_enabled", "true")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // missing fixed_interval_price_id
    }
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/token/" + std::to_string(nonDatId.v) + "/fixed_interval_price_id", "CUSTOM/USD");
        obj.pushKV("v0/token/" + std::to_string(nonDatId.v) + "/loan_collateral_enabled", "true");
        BOOST_REQUIRE(attrs.Import(obj).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // non-DAT token rejected post-DF22
    }
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/token/" + std::to_string(datId.v) + "/fixed_interval_price_id", "USDT/USD");
        obj.pushKV("v0/token/" + std::to_string(datId.v) + "/loan_collateral_enabled", "true");
        BOOST_REQUIRE(attrs.Import(obj).ok);
        BOOST_CHECK(attrs.Validate(mnview).ok);
    }

    // DFIP2211F block_period must be >= sampling_period
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/params/dfip2211f/liquidity_calc_sampling_period", "200");
        obj.pushKV("v0/params/dfip2211f/block_period", "100");
        BOOST_REQUIRE(attrs.Import(obj).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);
    }
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/params/dfip2211f/liquidity_calc_sampling_period", "100");
        obj.pushKV("v0/params/dfip2211f/block_period", "200");
        BOOST_REQUIRE(attrs.Import(obj).ok);
        BOOST_CHECK(attrs.Validate(mnview).ok);
    }

    // TransferDomain disallowed tokens must be existing DAT tokens
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/transferdomain/dvm-evm/disallowed", MakeStrArr({"NO_SUCH_TOK"}))).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/transferdomain/dvm-evm/disallowed", MakeStrArr({"CUSTOM"}))).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // non-DAT
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/transferdomain/dvm-evm/disallowed", MakeStrArr({"USDT"}))).ok);
        BOOST_CHECK(attrs.Validate(mnview).ok);
    }

    // Oracle splits validation: reject DFI, pool token, non-DAT, non-loan token, fractional when disabled
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/oracles/splits/1000", "0/2")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // DFI cannot split
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/oracles/splits/1000", std::to_string(poolId.v) + "/2")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // pool token cannot split
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/oracles/splits/1000", std::to_string(datId.v) + "/2")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // not a loan token
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/oracles/splits/1000", std::to_string(loanId.v) + "/1.5")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // fractional_enabled is false
    }
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/oracles/splits/fractional_enabled", "true");
        obj.pushKV("v0/oracles/splits/1000", std::to_string(loanId.v) + "/0.5");
        BOOST_REQUIRE(attrs.Import(obj).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // |multiplier| < 1 rejected
    }
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/oracles/splits/fractional_enabled", "true");
        obj.pushKV("v0/oracles/splits/1000", std::to_string(loanId.v) + "/1.5");
        BOOST_REQUIRE(attrs.Import(obj).ok);
        BOOST_CHECK(attrs.Validate(mnview).ok);
    }

    // Locks require existing loan token
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/locks/token/" + std::to_string(datId.v), "true")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/locks/token/" + std::to_string(loanId.v), "true")).ok);
        BOOST_CHECK(attrs.Validate(mnview).ok);
    }

    // dTokenRestart height must be in the future and cannot re-run once TokenLockRatio is present
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(attrs.Import(MakeObj("v0/params/dtoken_restart/" + std::to_string(validHeight), "50%")).ok);
        BOOST_CHECK(!attrs.Validate(mnview).ok);
    }
    {
        ATTRIBUTES attrs;
        BOOST_REQUIRE(
            attrs.Import(MakeObj("v0/params/dtoken_restart/" + std::to_string(validHeight + 50), "50%")).ok);
        BOOST_CHECK(attrs.Validate(mnview).ok);

        attrs.SetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::TokenLockRatio},
                       CAmount{COIN / 2});
        BOOST_CHECK(!attrs.Validate(mnview).ok);  // already executed
    }
}

BOOST_AUTO_TEST_CASE(apply_and_erase_dex_fees_dfip_and_splits) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    const uint32_t h = HighValidHeight();
    mnview.SetLastHeight(h);

    auto datId = CreateTestToken(mnview, "DUSD", /*isDAT=*/true, /*isLoanToken=*/false);
    auto loanId = CreateTestLoanToken(mnview, "AAPL", 3 * COIN);
    auto poolId = CreateTestPoolPair(mnview, DCT_ID{0}, datId, "DFI-DUSD");

    // 1. Apply & Erase pool and token DEX fees
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/poolpairs/" + std::to_string(poolId.v) + "/token_a_fee_pct", "0.02");
        obj.pushKV("v0/token/" + std::to_string(datId.v) + "/dex_in_fee_pct", "0.05");
        obj.pushKV("v0/token/" + std::to_string(datId.v) + "/dex_out_fee_pct", "0.03");
        BOOST_REQUIRE(attrs.Import(obj).ok);
        BOOST_REQUIRE(attrs.Validate(mnview).ok);
        BOOST_REQUIRE(attrs.Apply(mnview, h).ok);

        BOOST_CHECK_EQUAL(mnview.GetDexFeeInPct(poolId, DCT_ID{0}), 2000000);
        BOOST_CHECK_EQUAL(mnview.GetDexFeeInPct(poolId, datId), 5000000);
        BOOST_CHECK_EQUAL(mnview.GetDexFeeOutPct(poolId, datId), 3000000);

        // Erase live key fails; erase non-existent key fails
        BOOST_CHECK(!attrs.Erase(mnview, h, {"v0/params/feature/evm"}).ok);

        // Erase applied keys succeeds and clears stored DEX fees
        auto eraseRes = attrs.Erase(mnview,
                                    h,
                                    {
                                        "v0/poolpairs/" + std::to_string(poolId.v) + "/token_a_fee_pct",
                                        "v0/token/" + std::to_string(datId.v) + "/dex_in_fee_pct",
                                        "v0/token/" + std::to_string(datId.v) + "/dex_out_fee_pct",
                                    });
        BOOST_REQUIRE_MESSAGE(eraseRes.ok, eraseRes.msg);
        BOOST_CHECK_EQUAL(mnview.GetDexFeeInPct(poolId, DCT_ID{0}), 0);
        BOOST_CHECK_EQUAL(mnview.GetDexFeeInPct(poolId, datId), 0);
        BOOST_CHECK_EQUAL(mnview.GetDexFeeOutPct(poolId, datId), 0);
    }

    // 2. Apply DFIP2203 block_period while active == true must fail
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/params/dfip2203/active", "true");
        obj.pushKV("v0/params/dfip2203/block_period", "100");
        BOOST_REQUIRE(attrs.Import(obj).ok);
        BOOST_CHECK(!attrs.Apply(mnview, h).ok);
    }

    // 3. Apply loan_collateral_factor respects minimum loan scheme ratio
    {
        CLoanSchemeMessage scheme;
        scheme.identifier = "MIN150";
        scheme.ratio = 150;
        scheme.rate = 2 * COIN;
        BOOST_REQUIRE(mnview.StoreLoanScheme(scheme).ok);

        ATTRIBUTES tooHigh;
        BOOST_REQUIRE(tooHigh.Import(MakeObj("v0/token/" + std::to_string(datId.v) + "/loan_collateral_factor", "1.5")).ok);
        BOOST_CHECK(!tooHigh.Apply(mnview, h).ok);  // 1.5 >= 150% rejected

        ATTRIBUTES validFactor;
        BOOST_REQUIRE(
            validFactor.Import(MakeObj("v0/token/" + std::to_string(datId.v) + "/loan_collateral_factor", "1.49")).ok);
        BOOST_CHECK(validFactor.Apply(mnview, h).ok);
    }

    // 4. Apply oracle split schedules future lock or applies instant lock, and rejects height <= current
    {
        ATTRIBUTES pastSplit;
        BOOST_REQUIRE(pastSplit.Import(MakeObj("v0/oracles/splits/" + std::to_string(h),
                                               std::to_string(loanId.v) + "/2"))
                          .ok);
        BOOST_CHECK(!pastSplit.Apply(mnview, h).ok);

        // Near-term split (within blocksPerDay()/2) applies instant lock
        ATTRIBUTES nearSplit;
        const uint32_t nearHeight = h + 2;
        BOOST_REQUIRE(nearSplit.Import(MakeObj("v0/oracles/splits/" + std::to_string(nearHeight),
                                               std::to_string(loanId.v) + "/2"))
                          .ok);
        BOOST_REQUIRE(nearSplit.Apply(mnview, h).ok);
        BOOST_CHECK_EQUAL(
            nearSplit.GetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, loanId.v}, false), true);

        // Far-future split schedules lock via StoreGovVars at splitHeight - blocksPerDay()/2
        ATTRIBUTES farSplit;
        const uint32_t halfDay = Params().GetConsensus().blocksPerDay() / 2;
        const uint32_t farHeight = h + halfDay + 50;
        BOOST_REQUIRE(farSplit.Import(MakeObj("v0/oracles/splits/" + std::to_string(farHeight),
                                              std::to_string(loanId.v) + "/3"))
                          .ok);
        BOOST_REQUIRE(farSplit.Apply(mnview, h).ok);
        BOOST_CHECK_EQUAL(
            farSplit.GetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, loanId.v}, false), false);
        auto scheduled = mnview.GetStoredVariables(farHeight - halfDay);
        BOOST_REQUIRE_EQUAL(scheduled.size(), 1u);
        auto scheduledAttrs = std::dynamic_pointer_cast<ATTRIBUTES>(*scheduled.begin());
        BOOST_REQUIRE(scheduledAttrs != nullptr);
        BOOST_CHECK_EQUAL(
            scheduledAttrs->GetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, loanId.v}, false),
            true);
    }
}

BOOST_AUTO_TEST_CASE(governance_member_removal_and_live_helpers) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    const std::string addr1 = MakeP2PKHAddress(0x11);
    const std::string addr2 = MakeP2PKHAddress(0x22);
    const std::string addr3 = MakeP2PKHAddress(0x33);

    const CDataStructureV0 memberKey{AttributeTypes::Param, ParamIDs::Foundation, DFIPKeys::Members};

    // Add initial members
    ATTRIBUTES prevAttrs;
    BOOST_REQUIRE(prevAttrs.Import(MakeObj("v0/params/foundation/members", MakeStrArr({"+" + addr1, addr2}))).ok);
    auto initialSet = prevAttrs.GetValue(memberKey, std::set<CScript>{});
    BOOST_REQUIRE_EQUAL(initialSet.size(), 2u);

    // Duplicate add fails on Import
    {
        ATTRIBUTES dup = prevAttrs;
        BOOST_CHECK(!dup.Import(MakeObj("v0/params/foundation/members", MakeStrArr({addr1}))).ok);
    }

    // Remove addr1 and add addr3 via GovernanceMemberRemoval
    {
        ATTRIBUTES newAttrs;
        BOOST_REQUIRE(newAttrs.Import(MakeObj("v0/params/foundation/members", MakeStrArr({"-" + addr1, addr3}))).ok);
        auto res = GovernanceMemberRemoval(newAttrs, prevAttrs, memberKey, /*canFail=*/true);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(!newAttrs.CheckKey(memberKey));

        auto updated = prevAttrs.GetValue(memberKey, std::set<CScript>{});
        BOOST_CHECK_EQUAL(updated.size(), 2u);
        BOOST_CHECK_EQUAL(updated.count(GetScriptForDestination(DecodeDestination(addr1))), 0u);
        BOOST_CHECK_EQUAL(updated.count(GetScriptForDestination(DecodeDestination(addr2))), 1u);
        BOOST_CHECK_EQUAL(updated.count(GetScriptForDestination(DecodeDestination(addr3))), 1u);
    }

    // Removing non-existent member fails when canFail=true, succeeds when canFail=false
    {
        ATTRIBUTES newAttrs;
        newAttrs.SetValue(memberKey, std::set<std::string>{"-" + addr1});
        BOOST_CHECK(!GovernanceMemberRemoval(newAttrs, prevAttrs, memberKey, /*canFail=*/true).ok);
        BOOST_CHECK(GovernanceMemberRemoval(newAttrs, prevAttrs, memberKey, /*canFail=*/false).ok);
    }

    // Adding already-present member fails when canFail=true
    {
        ATTRIBUTES newAttrs;
        newAttrs.SetValue(memberKey, std::set<std::string>{addr2});
        BOOST_CHECK(!GovernanceMemberRemoval(newAttrs, prevAttrs, memberKey, /*canFail=*/true).ok);
    }

    // Invalid address fails when canFail=true, skipped when canFail=false
    {
        ATTRIBUTES newAttrs;
        newAttrs.SetValue(memberKey, std::set<std::string>{"not-a-valid-address", ""});
        BOOST_CHECK(!GovernanceMemberRemoval(newAttrs, prevAttrs, memberKey, /*canFail=*/true).ok);
        BOOST_CHECK(GovernanceMemberRemoval(newAttrs, prevAttrs, memberKey, /*canFail=*/false).ok);
    }

    // IsEVMEnabled + TrackLiveBalances + TrackDUSDAdd/Sub + StoreGovVars/StoreUnsetGovVars
    BOOST_CHECK(!IsEVMEnabled(mnview));
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EVMEnabled}, true);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
        BOOST_CHECK(IsEVMEnabled(mnview));
    }

    TrackDUSDAdd(mnview, CTokenAmount{DCT_ID{0}, 10 * COIN});
    TrackDUSDSub(mnview, CTokenAmount{DCT_ID{0}, 3 * COIN});
    {
        auto attrs = mnview.GetAttributes();
        auto loans = attrs->GetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::Loans},
                                     CBalances{});
        BOOST_CHECK_EQUAL(loans.balances[DCT_ID{0}], 7 * COIN);
    }

    TrackLiveBalances(mnview, CBalances{{{DCT_ID{0}, 4 * COIN}}}, EconomyKeys::BatchRoundingExcess);
    TrackLiveBalances(mnview, CBalances{{{DCT_ID{0}, 6 * COIN}}}, EconomyKeys::BatchRoundingExcess);
    {
        auto attrs = mnview.GetAttributes();
        auto excess = attrs->GetValue(
            CDataStructureV0{AttributeTypes::Live, ParamIDs::Auction, EconomyKeys::BatchRoundingExcess}, CBalances{});
        BOOST_CHECK_EQUAL(excess.balances[DCT_ID{0}], 10 * COIN);
    }

    // StoreUnsetGovVars round-trip
    CGovernanceUnsetHeightMessage unsetMsg;
    unsetMsg.unsetHeight = 999;
    unsetMsg.govs["ATTRIBUTES"] = {"v0/params/feature/evm"};
    BOOST_REQUIRE(StoreUnsetGovVars(unsetMsg, mnview).ok);
    auto storedUnsets = mnview.GetUnsetStoredVariables(999);
    BOOST_REQUIRE_EQUAL(storedUnsets.count("ATTRIBUTES"), 1u);
    BOOST_REQUIRE_EQUAL(storedUnsets.at("ATTRIBUTES").size(), 1u);
    BOOST_CHECK_EQUAL(storedUnsets.at("ATTRIBUTES")[0], "v0/params/feature/evm");
}

BOOST_AUTO_TEST_CASE(export_filtered_live_stats_and_all_value_types) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    const DCT_ID datId = CreateTestToken(mnview, "DATX", /*isDAT=*/true);

    ATTRIBUTES attrs;
    BOOST_CHECK(attrs.IsEmpty());

    // 1. Live CBalances
    const CDataStructureV0 liveLoansKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::Loans};
    attrs.SetValue(liveLoansKey, CBalances{{{DCT_ID{0}, 5 * COIN}}});

    // 2. Live CTokenPayback
    const CDataStructureV0 livePaybackKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::PaybackDFITokens};
    CTokenPayback payback;
    payback.tokensFee.balances[DCT_ID{0}] = 1 * COIN;
    payback.tokensPayback.balances[datId] = 2 * COIN;
    attrs.SetValue(livePaybackKey, payback);

    // 3. Live CDexBalances
    const CDataStructureV0 liveDexKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::DexTokens};
    CDexBalances dexBal;
    dexBal[DCT_ID{1}].totalTokenA = {10, 20, 30};
    dexBal[DCT_ID{1}].totalTokenB = {40, 50, 60};
    attrs.SetValue(liveDexKey, dexBal);

    // 4. Live CTransferDomainStatsLive
    const CDataStructureV0 liveTdKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::TransferDomainStatsLive};
    CTransferDomainStatsLive tdStats;
    tdStats.dvmEvmTotal.balances[DCT_ID{0}] = 100;
    tdStats.evmDvmTotal.balances[DCT_ID{0}] = 200;
    tdStats.dvmCurrent.balances[DCT_ID{0}] = 300;
    tdStats.dvmIn.balances[DCT_ID{0}] = 400;
    tdStats.dvmOut.balances[DCT_ID{0}] = 500;
    tdStats.evmCurrent.balances[DCT_ID{0}] = 600;
    tdStats.evmIn.balances[DCT_ID{0}] = 700;
    tdStats.evmOut.balances[DCT_ID{0}] = 800;
    attrs.SetValue(liveTdKey, tdStats);

    // 5. Live CEvmBlockStatsLive
    const CDataStructureV0 liveEvmKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::EVMBlockStatsLive};
    CEvmBlockStatsLive evmStats;
    evmStats.feeBurnt = 1000;
    evmStats.feeBurntMin = 100;
    evmStats.feeBurntMax = 500;
    evmStats.feeBurntMinHash = uint256S("01");
    evmStats.feeBurntMaxHash = uint256S("02");
    evmStats.feePriority = 2000;
    evmStats.feePriorityMin = 200;
    evmStats.feePriorityMax = 800;
    evmStats.feePriorityMinHash = uint256S("03");
    evmStats.feePriorityMaxHash = uint256S("04");
    attrs.SetValue(liveEvmKey, evmStats);

    // 6. OracleSplits (int32) & OracleSplits64 (fractional)
    attrs.SetValue(CDataStructureV0{AttributeTypes::Oracles, OracleIDs::Splits, 500}, OracleSplits{{datId.v, 2}});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Oracles, OracleIDs::Splits, OracleKeys::FractionalSplits},
                   OracleSplits64{{datId.v, COIN / 2}});

    // 7. DescendantValue, AscendantValue, CTokenCurrencyPair
    attrs.SetValue(CDataStructureV0{AttributeTypes::Token, datId.v, TokenKeys::Descendant},
                   DescendantValue{datId.v, 1000});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Token, datId.v, TokenKeys::Ascendant},
                   AscendantValue{datId.v, "split"});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Token, datId.v, TokenKeys::FixedIntervalPriceId},
                   CTokenCurrencyPair{"DATX", "USD"});

    // 8. CFeeDir: Both, In, Out
    attrs.SetValue(CDataStructureV0{AttributeTypes::Poolpairs, 1, PoolKeys::TokenAFeeDir}, CFeeDir{FeeDirValues::Both});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Poolpairs, 1, PoolKeys::TokenBFeeDir}, CFeeDir{FeeDirValues::In});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Poolpairs, 2, PoolKeys::TokenAFeeDir}, CFeeDir{FeeDirValues::Out});

    // 9. std::set<CScript>, std::set<std::string>, XVmAddressFormatItems
    const std::string addr1 = MakeP2PKHAddress(0x31);
    attrs.SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Foundation, DFIPKeys::Members},
                   std::set<CScript>{GetScriptForDestination(DecodeDestination(addr1))});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::GovernanceParam, DFIPKeys::Members},
                   std::set<std::string>{addr1});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::AuthFormats},
                   XVmAddressFormatItems{XVmAddressFormatTypes::Bech32,
                                         XVmAddressFormatTypes::Bech32ProxyErc55,
                                         XVmAddressFormatTypes::PkHash,
                                         XVmAddressFormatTypes::PkHashProxyErc55,
                                         XVmAddressFormatTypes::Erc55});

    // 10. CAmount: reward_pct (creates fee_pct alias) and BlockPeriod (integer export)
    attrs.SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::RewardPct}, CAmount{5000000});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::BlockPeriod}, CAmount{20160});
    // Numeric types (int32, uint32, uint64, bool)
    attrs.SetValue(CDataStructureV0{AttributeTypes::EVMType, EVMIDs::Block, EVMKeys::GasTargetFactor}, uint64_t{8});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EVMEnabled}, true);
    attrs.SetValue(CDataStructureV0{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::CoreOPReturn}, uint64_t{1024});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Vaults, VaultIDs::DUSDVault, VaultKeys::DUSDVaultEnabled}, true);
    attrs.SetValue(CDataStructureV0{AttributeTypes::Governance, GovernanceIDs::Proposals, GovernanceKeys::CFPFee},
                   CAmount{1000000});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, datId.v}, true);

    BOOST_CHECK(!attrs.IsEmpty());

    // Export All with view
    const UniValue exportedAll = attrs.ExportFiltered(GovVarsFilter::All, "", &mnview);
    BOOST_CHECK(exportedAll.exists("v0/live/economy/loans"));
    BOOST_CHECK(exportedAll.exists("v0/live/economy/dfi_payback_tokens"));
    BOOST_CHECK(exportedAll.exists("v0/live/economy/dex/1/total_commission_a"));
    BOOST_CHECK(exportedAll.exists("v0/live/economy/transferdomain/dvm-evm/0/total"));
    BOOST_CHECK(exportedAll.exists("v0/live/economy/evm/block/fee_burnt"));
    BOOST_CHECK(exportedAll.exists("v0/params/dfip2203/reward_pct"));
    BOOST_CHECK(exportedAll.exists("v0/params/dfip2203/fee_pct"));
    BOOST_CHECK_EQUAL(exportedAll["v0/params/dfip2203/block_period"].get_str(), "20160");
    BOOST_CHECK_EQUAL(exportedAll["v0/poolpairs/1/token_a_fee_direction"].get_str(), "both");
    BOOST_CHECK_EQUAL(exportedAll["v0/poolpairs/1/token_b_fee_direction"].get_str(), "in");
    BOOST_CHECK_EQUAL(exportedAll["v0/poolpairs/2/token_a_fee_direction"].get_str(), "out");
    BOOST_CHECK_EQUAL(exportedAll["v0/transferdomain/evm-dvm/auth-formats"].size(), 5u);

    // Export LiveAttributes excludes non-live entries
    const UniValue exportedLive = attrs.ExportFiltered(GovVarsFilter::LiveAttributes, "", &mnview);
    BOOST_CHECK(exportedLive.exists("v0/live/economy/loans"));
    BOOST_CHECK(!exportedLive.exists("v0/params/feature/evm"));

    // Export PrefixedAttributes filters by prefix
    const UniValue exportedPrefixed = attrs.ExportFiltered(GovVarsFilter::PrefixedAttributes, "v0/poolpairs/", &mnview);
    BOOST_CHECK(exportedPrefixed.exists("v0/poolpairs/1/token_a_fee_direction"));
    BOOST_CHECK(!exportedPrefixed.exists("v0/params/feature/evm"));

    // Export Version2Dot7 hides hidden token attributes
    const UniValue exportedV27 = attrs.ExportFiltered(GovVarsFilter::Version2Dot7, "", &mnview);
    BOOST_CHECK(!exportedV27.exists("v0/token/" + std::to_string(datId.v) + "/descendant"));
    BOOST_CHECK(!exportedV27.exists("v0/token/" + std::to_string(datId.v) + "/ascendant"));
    BOOST_CHECK(!exportedV27.exists("v0/token/" + std::to_string(datId.v) + "/fixed_interval_price_id"));
    BOOST_CHECK(exportedV27.exists("v0/params/feature/evm"));
}

BOOST_AUTO_TEST_CASE(refund_futures_contracts_and_dusd) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    // GetFutureSwapContractAddress: unknown fails; DFIP2203 & DFIP2206F succeed
    BOOST_CHECK(!GetFutureSwapContractAddress("NON_EXISTENT_CONTRACT").ok);
    const auto dfip2203Contract = GetFutureSwapContractAddress(SMART_CONTRACT_DFIP_2203);
    const auto dfip2206fContract = GetFutureSwapContractAddress(SMART_CONTRACT_DFIP2206F);
    BOOST_REQUIRE(dfip2203Contract.ok);
    BOOST_REQUIRE(dfip2206fContract.ok);

    const DCT_ID tokA = CreateTestToken(mnview, "FUTA");
    const DCT_ID tokB = CreateTestToken(mnview, "FUTB");
    const CScript user1 = GetScriptForDestination(DecodeDestination(MakeP2PKHAddress(0x41)));
    const CScript user2 = GetScriptForDestination(DecodeDestination(MakeP2PKHAddress(0x42)));

    ATTRIBUTES attrs;
    const uint32_t height = 100;

    // 1. blockPeriod == 0 -> early Res::Ok() no-op
    BOOST_CHECK(attrs.RefundFuturesContracts(mnview, height).ok);

    // 2. RefundFuturesContracts: single-token filter then wildcard refund
    const CDataStructureV0 dfip2203PeriodKey{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::BlockPeriod};
    const CDataStructureV0 dfip2203LiveKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::DFIP2203Current};
    attrs.SetValue(dfip2203PeriodKey, CAmount{100});
    attrs.SetValue(dfip2203LiveKey, CBalances{{{tokA, 10 * COIN}, {tokB, 20 * COIN}}});

    BOOST_REQUIRE(mnview.AddBalance(*dfip2203Contract.val, {tokA, 10 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(*dfip2203Contract.val, {tokB, 20 * COIN}).ok);

    const CFuturesUserKey key1{height, user1, 1};
    const CFuturesUserKey key2{height, user2, 2};
    BOOST_REQUIRE(mnview.StoreFuturesUserValues(key1, CFuturesUserValue{{tokA, 10 * COIN}, tokB.v}).ok);
    BOOST_REQUIRE(mnview.StoreFuturesUserValues(key2, CFuturesUserValue{{tokB, 20 * COIN}, 999}).ok);

    // Refund only tokA-related contracts (key1 has source tokA; key2 has source tokB, dest 999)
    auto resTokA = attrs.RefundFuturesContracts(mnview, height, tokA.v);
    BOOST_REQUIRE_MESSAGE(resTokA.ok, resTokA.msg);
    BOOST_CHECK_EQUAL(mnview.GetBalance(user1, tokA).nValue, 10 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(user2, tokB).nValue, 0);

    // Refund remaining contracts with wildcard tokenID
    auto resAll = attrs.RefundFuturesContracts(mnview, height);
    BOOST_REQUIRE_MESSAGE(resAll.ok, resAll.msg);
    BOOST_CHECK_EQUAL(mnview.GetBalance(user2, tokB).nValue, 20 * COIN);
    const auto remaining2203 = attrs.GetValue(dfip2203LiveKey, CBalances{});
    BOOST_CHECK(remaining2203.balances.empty());

    // 3. RefundFuturesDUSD triggered via Apply(mnview, height) when dfip2206f/active is set to false
    const CDataStructureV0 dfip2206fPeriodKey{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::BlockPeriod};
    const CDataStructureV0 dfip2206fActiveKey{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::Active};
    const CDataStructureV0 dfip2206fLiveKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::DFIP2206FCurrent};
    auto liveAttrs = mnview.GetAttributes();
    liveAttrs->SetValue(dfip2206fPeriodKey, CAmount{100});
    liveAttrs->SetValue(dfip2206fActiveKey, true);
    liveAttrs->SetValue(dfip2206fLiveKey, CBalances{{{DCT_ID{0}, 15 * COIN}}});
    BOOST_REQUIRE(mnview.SetVariable(*liveAttrs).ok);

    BOOST_REQUIRE(mnview.AddBalance(*dfip2206fContract.val, {DCT_ID{0}, 15 * COIN}).ok);
    const CFuturesUserKey dusdKey{height, user1, 3};
    BOOST_REQUIRE(mnview.StoreFuturesDUSD(dusdKey, 15 * COIN).ok);

    ATTRIBUTES deactivateAttrs = *mnview.GetAttributes();
    BOOST_REQUIRE(deactivateAttrs.Import(MakeObj("v0/params/dfip2206f/active", "false")).ok);
    auto resDusd = deactivateAttrs.Apply(mnview, height);
    BOOST_REQUIRE_MESSAGE(resDusd.ok, resDusd.msg);
    BOOST_REQUIRE(mnview.SetVariable(deactivateAttrs).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(user1, DCT_ID{0}).nValue, 15 * COIN);
    const auto remaining2206f = mnview.GetAttributes()->GetValue(dfip2206fLiveKey, CBalances{});
    BOOST_CHECK(remaining2206f.balances.empty());
}

BOOST_AUTO_TEST_CASE(store_gov_vars_negative_interest_and_import_edges) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    // IsEVMEnabled(nullptr) -> false
    BOOST_CHECK(!IsEVMEnabled(std::shared_ptr<ATTRIBUTES>{}));

    // StoreGovVars: store and overwrite existing entry at same height
    {
        auto var1 = GovVariable::Create("ATTRIBUTES");
        BOOST_REQUIRE(var1 != nullptr);
        BOOST_REQUIRE(var1->Import(MakeObj("v0/params/feature/evm", "true")).ok);
        CGovernanceHeightMessage msg1;
        msg1.govName = "ATTRIBUTES";
        msg1.govVar = var1;
        msg1.startHeight = 1234;
        BOOST_REQUIRE(StoreGovVars(msg1, mnview).ok);

        auto var2 = GovVariable::Create("ATTRIBUTES");
        BOOST_REQUIRE(var2 != nullptr);
        BOOST_REQUIRE(var2->Import(MakeObj("v0/params/feature/evm", "false")).ok);
        CGovernanceHeightMessage msg2;
        msg2.govName = "ATTRIBUTES";
        msg2.govVar = var2;
        msg2.startHeight = 1234;
        BOOST_REQUIRE(StoreGovVars(msg2, mnview).ok);

        const auto stored = mnview.GetStoredVariables(1234);
        BOOST_REQUIRE_EQUAL(stored.size(), 1u);
        auto storedAttrs = std::dynamic_pointer_cast<ATTRIBUTES>(*stored.begin());
        BOOST_REQUIRE(storedAttrs != nullptr);
        BOOST_CHECK(!IsEVMEnabled(storedAttrs));
    }

    // TrackNegativeInterest: disabled vs enabled
    {
        const bool prevVal = gArgs.GetBoolArg("-negativeinterest", DEFAULT_NEGATIVE_INTEREST);

        gArgs.ForceSetArg("-negativeinterest", "0");
        TrackNegativeInterest(mnview, {DCT_ID{0}, 5 * COIN});
        {
            auto attrs = mnview.GetAttributes();
            auto negInt = attrs->GetValue(
                CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::NegativeInt}, CBalances{});
            BOOST_CHECK_EQUAL(negInt.balances[DCT_ID{0}], 0);
        }

        gArgs.ForceSetArg("-negativeinterest", "1");
        TrackNegativeInterest(mnview, {DCT_ID{0}, 5 * COIN});
        {
            auto attrs = mnview.GetAttributes();
            auto negInt = attrs->GetValue(
                CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::NegativeInt}, CBalances{});
            BOOST_CHECK_EQUAL(negInt.balances[DCT_ID{0}], 5 * COIN);
        }

        gArgs.ForceSetArg("-negativeinterest", prevVal ? "1" : "0");
    }

    // Import & Validate across EVM, Transfer, Vaults, Rules, Governance, and DFIP2203/2206F attributes
    {
        ATTRIBUTES attrs;
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("v0/evm/block/gas_target_factor", "8");
        obj.pushKV("v0/evm/block/gas_limit", "30000000");
        obj.pushKV("v0/evm/block/finality_count", "64");
        obj.pushKV("v0/transferdomain/dvm-evm/enabled", "true");
        obj.pushKV("v0/transferdomain/dvm-evm/src-formats", MakeStrArr({"bech32", "p2pkh"}));
        obj.pushKV("v0/transferdomain/evm-dvm/auth-formats", MakeStrArr({"bech32-erc55", "p2pkh-erc55"}));
        obj.pushKV("v0/vaults/dusd-vault/enabled", "true");
        obj.pushKV("v0/rules/tx/core_op_return_max_size_bytes", "512");
        obj.pushKV("v0/gov/proposals/cfp_fee", "0.01");
        obj.pushKV("v0/gov/proposals/voc_approval_threshold", "0.5");
        obj.pushKV("v0/params/dfip2203/active", "false");
        obj.pushKV("v0/params/dfip2203/reward_pct", "0.05");
        obj.pushKV("v0/params/dfip2203/block_period", "20160");
        obj.pushKV("v0/params/dfip2206f/active", "false");
        obj.pushKV("v0/params/dfip2206f/reward_pct", "0.05");
        obj.pushKV("v0/params/dfip2206f/block_period", "20160");

        auto impRes = attrs.Import(obj);
        BOOST_REQUIRE_MESSAGE(impRes.ok, impRes.msg);
        mnview.SetLastHeight(static_cast<uint32_t>(Params().GetConsensus().DF22MetachainHeight + 100));
        attrs.time = 10000;
        attrs.evmTemplate = nullptr;
        auto valRes = attrs.Validate(mnview);
        BOOST_CHECK_MESSAGE(valRes.ok, valRes.msg);

        // Invalid XVM address format & invalid EVM auth format rejected at Import
        ATTRIBUTES badXvm;
        BOOST_CHECK(!badXvm.Import(MakeObj("v0/transferdomain/dvm-evm/src-formats", MakeStrArr({"invalid-fmt"}))).ok);
        ATTRIBUTES badAuth;
        BOOST_CHECK(!badAuth.Import(MakeObj("v0/transferdomain/evm-dvm/auth-formats", MakeStrArr({"erc55"}))).ok);
    }
}

BOOST_AUTO_TEST_CASE(attributes_cache_hit_mutation_isolation_and_child_views) {
    LOCK(cs_main);
    CCustomCSView root(*pcustomcsview);

    const CDataStructureV0 k1{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EVMEnabled};
    const CDataStructureV0 k2{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::CoreOPReturn};
    const CDataStructureV0 k3{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::ICXEnabled};

    auto verifyParity = [](const CCustomCSView &view) {
        ATTRIBUTES raw;
        view.ReadBy<CGovView::ByName>(std::string(ATTRIBUTES::TypeName()), raw);
        const auto cached = view.GetAttributesConst();
        BOOST_REQUIRE(cached != nullptr);
        BOOST_CHECK(DbTypeToBytes(*cached) == DbTypeToBytes(raw));
    };

    // 1. Cold load + pointer identity on root, child, CAccountsHistoryWriter, and grandchild
    {
        auto init = root.GetAttributes();
        init->SetValue(k1, true);
        init->SetValue(k2, CAmount{512});
        BOOST_REQUIRE(root.SetVariable(*init).ok);
        verifyParity(root);

        const auto pRoot1 = root.GetAttributesConst();
        const auto pRoot2 = root.GetAttributesConst();
        BOOST_CHECK_EQUAL(pRoot1.get(), pRoot2.get());
        BOOST_CHECK(pRoot1->GetValue(k1, false));
        BOOST_CHECK_EQUAL(pRoot1->GetValue(k2, CAmount{0}), 512);

        CCustomCSView child(root);
        const auto pChild = child.GetAttributesConst();
        BOOST_CHECK_EQUAL(pChild.get(), pRoot1.get());

        CAccountsHistoryWriter txWriter(child, 10, 1, NextAttrTestTx(), uint8_t(CustomTxType::None));
        const auto pTxWriter = txWriter.GetAttributesConst();
        BOOST_CHECK_EQUAL(pTxWriter.get(), pRoot1.get());

        CCustomCSView grandchild(child);
        const auto pGrandchild = grandchild.GetAttributesConst();
        BOOST_CHECK_EQUAL(pGrandchild.get(), pRoot1.get());
    }

    // 2. Mutation isolation: mutating GetAttributes() or GetVariable("ATTRIBUTES") without SetVariable()
    {
        const auto before = root.GetAttributesConst();
        auto mutableCopy = root.GetAttributes();
        BOOST_CHECK_NE(mutableCopy.get(), before.get());
        mutableCopy->SetValue(k1, false);
        mutableCopy->SetValue(k3, true);
        mutableCopy->EraseKey(k2);

        auto varCopy = std::dynamic_pointer_cast<ATTRIBUTES>(root.GetVariable("ATTRIBUTES"));
        BOOST_REQUIRE(varCopy != nullptr);
        varCopy->SetValue(k2, CAmount{9999});

        const auto after = root.GetAttributesConst();
        BOOST_CHECK_EQUAL(after.get(), before.get());
        BOOST_CHECK(after->GetValue(k1, false));
        BOOST_CHECK_EQUAL(after->GetValue(k2, CAmount{0}), 512);
        BOOST_CHECK(!after->GetValue(k3, false));
        verifyParity(root);
    }

    // 3. SetVariable() with empty changed set is a no-op (cache pointer preserved)
    {
        const auto before = root.GetAttributesConst();
        auto unchanged = root.GetAttributes();
        BOOST_REQUIRE(root.SetVariable(*unchanged).ok);
        BOOST_CHECK_EQUAL(root.GetAttributesConst().get(), before.get());
    }

    // 4. Unmodified child observes subsequent parent writes immediately
    {
        CCustomCSView child(root);
        const auto before = child.GetAttributesConst();
        auto upd = root.GetAttributes();
        upd->SetValue(k2, CAmount{1024});
        BOOST_REQUIRE(root.SetVariable(*upd).ok);

        const auto after = child.GetAttributesConst();
        BOOST_CHECK_NE(after.get(), before.get());
        BOOST_CHECK_EQUAL(after.get(), root.GetAttributesConst().get());
        BOOST_CHECK_EQUAL(after->GetValue(k2, CAmount{0}), 1024);
        verifyParity(child);
    }

    // 5. Speculative child write & discard never pollutes parent
    {
        const auto parentBefore = root.GetAttributesConst();
        {
            CCustomCSView speculative(root);
            auto upd = speculative.GetAttributes();
            upd->SetValue(k2, CAmount{2048});
            upd->SetValue(k3, true);
            BOOST_REQUIRE(speculative.SetVariable(*upd).ok);

            BOOST_CHECK_NE(speculative.GetAttributesConst().get(), parentBefore.get());
            BOOST_CHECK_EQUAL(speculative.GetAttributesConst()->GetValue(k2, CAmount{0}), 2048);
            BOOST_CHECK(speculative.GetAttributesConst()->GetValue(k3, false));
            verifyParity(speculative);

            // Grandchild inherits speculative child's modified cache
            CCustomCSView grandchild(speculative);
            BOOST_CHECK_EQUAL(grandchild.GetAttributesConst().get(), speculative.GetAttributesConst().get());
            BOOST_CHECK_EQUAL(grandchild.GetAttributesConst()->GetValue(k2, CAmount{0}), 2048);

            // Parent remains untouched
            BOOST_CHECK_EQUAL(root.GetAttributesConst().get(), parentBefore.get());
            BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k2, CAmount{0}), 1024);
            BOOST_CHECK(!root.GetAttributesConst()->GetValue(k3, false));
        }
        BOOST_CHECK_EQUAL(root.GetAttributesConst().get(), parentBefore.get());
        BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k2, CAmount{0}), 1024);
        verifyParity(root);
    }

    // 6. Multi-level flush propagation: grandchild -> child -> root
    {
        CCustomCSView child(root);
        {
            CCustomCSView grandchild(child);
            auto upd = grandchild.GetAttributes();
            upd->SetValue(k2, CAmount{4096});
            upd->SetValue(k3, true);
            BOOST_REQUIRE(grandchild.SetVariable(*upd).ok);
            BOOST_REQUIRE(grandchild.Flush());
        }
        // Child sees flushed value; root does not yet
        BOOST_CHECK_EQUAL(child.GetAttributesConst()->GetValue(k2, CAmount{0}), 4096);
        BOOST_CHECK(child.GetAttributesConst()->GetValue(k3, false));
        BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k2, CAmount{0}), 1024);
        BOOST_CHECK(!root.GetAttributesConst()->GetValue(k3, false));
        verifyParity(child);
        verifyParity(root);

        // Flush child -> root
        BOOST_REQUIRE(child.Flush());
        BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k2, CAmount{0}), 4096);
        BOOST_CHECK(root.GetAttributesConst()->GetValue(k3, false));
        // After flush, child delegates back to root
        BOOST_CHECK_EQUAL(child.GetAttributesConst().get(), root.GetAttributesConst().get());
        verifyParity(root);
    }

    // 7. Erasing all keys caches an empty ATTRIBUTES matching uncached storage
    {
        auto eraseAll = root.GetAttributes();
        std::vector<CAttributeType> keys;
        for (const auto &[k, _] : eraseAll->GetAttributesMap()) {
            keys.push_back(k);
        }
        for (const auto &k : keys) {
            eraseAll->EraseKey(k);
        }
        BOOST_REQUIRE(root.SetVariable(*eraseAll).ok);
        BOOST_CHECK(root.GetAttributesConst()->IsEmpty());
        verifyParity(root);
    }
}

BOOST_AUTO_TEST_CASE(attributes_cache_undo_invalidation_and_differential_parity) {
    LOCK(cs_main);
    CCustomCSView root(*pcustomcsview);

    const CDataStructureV0 k1{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::CoreOPReturn};
    const CDataStructureV0 k2{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EVMEnabled};

    auto verifyParity = [](const CCustomCSView &view) {
        ATTRIBUTES raw;
        view.ReadBy<CGovView::ByName>(std::string(ATTRIBUTES::TypeName()), raw);
        const auto cached = view.GetAttributesConst();
        BOOST_REQUIRE(cached != nullptr);
        BOOST_CHECK(DbTypeToBytes(*cached) == DbTypeToBytes(raw));
    };

    auto applyTxWithUndo = [&](CCustomCSView &base, uint32_t height, const uint256 &txid, auto &&fn) {
        CCustomCSView txView(base);
        fn(txView);
        auto undo = CUndo::Construct(base.GetStorage(), txView.GetStorage().GetRaw());
        BOOST_REQUIRE(txView.Flush());
        BOOST_REQUIRE(base.SetUndo(UndoKey{height, txid}, undo).ok);
    };

    // Start from empty ATTRIBUTES on root (isolate from any prior state)
    {
        auto clear = root.GetAttributes();
        std::vector<CAttributeType> keys;
        for (const auto &[k, _] : clear->GetAttributesMap()) {
            keys.push_back(k);
        }
        for (const auto &k : keys) {
            clear->EraseKey(k);
        }
        BOOST_REQUIRE(root.SetVariable(*clear).ok);
    }
    verifyParity(root);

    const uint256 tx1 = NextAttrTestTx();
    const uint256 tx2 = NextAttrTestTx();
    const uint256 tx3 = NextAttrTestTx();

    // tx1: empty -> k1=100
    applyTxWithUndo(root, 10, tx1, [&](CCustomCSView &v) {
        auto attrs = v.GetAttributes();
        attrs->SetValue(k1, CAmount{100});
        BOOST_REQUIRE(v.SetVariable(*attrs).ok);
    });
    BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k1, CAmount{0}), 100);
    verifyParity(root);

    // tx2: k1=100 -> k1=200, k2=true
    applyTxWithUndo(root, 11, tx2, [&](CCustomCSView &v) {
        auto attrs = v.GetAttributes();
        attrs->SetValue(k1, CAmount{200});
        attrs->SetValue(k2, true);
        BOOST_REQUIRE(v.SetVariable(*attrs).ok);
    });
    BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k1, CAmount{0}), 200);
    BOOST_CHECK(root.GetAttributesConst()->GetValue(k2, false));
    verifyParity(root);

    // tx3: k1=200 -> k1=300
    applyTxWithUndo(root, 12, tx3, [&](CCustomCSView &v) {
        auto attrs = v.GetAttributes();
        attrs->SetValue(k1, CAmount{300});
        BOOST_REQUIRE(v.SetVariable(*attrs).ok);
    });
    BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k1, CAmount{0}), 300);
    verifyParity(root);

    // Case A: Undo tx3 on child view, discard without Flush -> root unchanged
    {
        CCustomCSView undoView(root);
        undoView.OnUndoTx(tx3, 12);
        BOOST_CHECK_EQUAL(undoView.GetAttributesConst()->GetValue(k1, CAmount{0}), 200);
        verifyParity(undoView);
        BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k1, CAmount{0}), 300);
    }
    BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k1, CAmount{0}), 300);
    verifyParity(root);

    // Case B: Undo tx3 on child view, Flush WITHOUT reading child first (nullptr invalidation propagation)
    {
        CCustomCSView undoView(root);
        undoView.OnUndoTx(tx3, 12);
        BOOST_REQUIRE(undoView.Flush());
    }
    BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k1, CAmount{0}), 200);
    BOOST_CHECK(root.GetAttributesConst()->GetValue(k2, false));
    verifyParity(root);

    // Case C: Undo tx2 on child view, read before Flush, then Flush
    {
        CCustomCSView undoView(root);
        undoView.OnUndoTx(tx2, 11);
        BOOST_CHECK_EQUAL(undoView.GetAttributesConst()->GetValue(k1, CAmount{0}), 100);
        BOOST_CHECK(!undoView.GetAttributesConst()->GetValue(k2, false));
        verifyParity(undoView);
        BOOST_REQUIRE(undoView.Flush());
    }
    BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k1, CAmount{0}), 100);
    BOOST_CHECK(!root.GetAttributesConst()->GetValue(k2, false));
    verifyParity(root);

    // Case D: Undo tx1 directly on root -> reverts back to empty (erased key)
    root.OnUndoTx(tx1, 10);
    BOOST_CHECK(root.GetAttributesConst()->IsEmpty());
    BOOST_CHECK_EQUAL(root.GetAttributesConst()->GetValue(k1, CAmount{0}), 0);
    verifyParity(root);
}

BOOST_AUTO_TEST_CASE(attributes_cache_concurrent_const_reads) {
    LOCK(cs_main);
    CCustomCSView base(*pcustomcsview);
    const CDataStructureV0 k1{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::CoreOPReturn};
    {
        auto attrs = base.GetAttributes();
        attrs->SetValue(k1, CAmount{777});
        BOOST_REQUIRE(base.SetVariable(*attrs).ok);
    }

    // Create a fresh view with cold cache (backed by base's storage via child view with local flush)
    // Test concurrent cold-cache and warm-cache reads on a shared const CCustomCSView
    const CCustomCSView &constView = base;
    constexpr int numThreads = 8;
    constexpr int itersPerThread = 500;
    std::vector<std::thread> threads;
    std::vector<const ATTRIBUTES *> observedPtrs(numThreads, nullptr);
    std::atomic<int> mismatches{0};

    threads.reserve(numThreads);
    for (int t = 0; t < numThreads; ++t) {
        threads.emplace_back([&, t]() {
            const auto first = constView.GetAttributesConst();
            observedPtrs[t] = first.get();
            for (int i = 0; i < itersPerThread; ++i) {
                const auto c = constView.GetAttributesConst();
                if (c.get() != first.get() || c->GetValue(k1, CAmount{0}) != 777) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
                if ((i % 50) == 0) {
                    auto copy = constView.GetAttributes();
                    copy->SetValue(k1, CAmount{i});
                    if (copy->GetValue(k1, CAmount{0}) != i) {
                        mismatches.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto &th : threads) {
        th.join();
    }

    BOOST_CHECK_EQUAL(mismatches.load(), 0);
    for (int t = 1; t < numThreads; ++t) {
        BOOST_CHECK_EQUAL(observedPtrs[t], observedPtrs[0]);
    }
    BOOST_CHECK_EQUAL(constView.GetAttributesConst()->GetValue(k1, CAmount{0}), 777);
}

BOOST_AUTO_TEST_CASE(attributes_cache_microbenchmark) {
    LOCK(cs_main);
    CCustomCSView root(*pcustomcsview);

    // Populate ~500 keys resembling mainnet ATTRIBUTES size
    auto attrs = root.GetAttributes();
    for (uint32_t id = 1; id <= 500; ++id) {
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, id, TokenKeys::LoanMintingInterest},
                        CAmount{static_cast<int64_t>(id) * 1000});
    }
    BOOST_REQUIRE(root.SetVariable(*attrs).ok);
    const CDataStructureV0 probeKey{AttributeTypes::Token, 250, TokenKeys::LoanMintingInterest};

    constexpr int kIters = 2000;
    int64_t checksumUncached = 0;
    const int64_t t0 = GetTimeMicros();
    for (int i = 0; i < kIters; ++i) {
        ATTRIBUTES raw;
        root.ReadBy<CGovView::ByName>(std::string(ATTRIBUTES::TypeName()), raw);
        checksumUncached += raw.GetValue(probeKey, CAmount{0});
    }
    const int64_t uncachedUs = GetTimeMicros() - t0;

    int64_t checksumConst = 0;
    const int64_t t1 = GetTimeMicros();
    for (int i = 0; i < kIters; ++i) {
        CCustomCSView txChild(root);
        checksumConst += txChild.GetAttributesConst()->GetValue(probeKey, CAmount{0});
    }
    const int64_t cachedChildConstUs = GetTimeMicros() - t1;

    int64_t checksumClone = 0;
    const int64_t t2 = GetTimeMicros();
    for (int i = 0; i < kIters; ++i) {
        checksumClone += root.GetAttributes()->GetValue(probeKey, CAmount{0});
    }
    const int64_t cachedCloneUs = GetTimeMicros() - t2;

    BOOST_CHECK_EQUAL(checksumUncached, checksumConst);
    BOOST_CHECK_EQUAL(checksumUncached, checksumClone);
    BOOST_TEST_MESSAGE("ATTRIBUTES microbenchmark (" << kIters << " iters, 500 keys): uncached="
                       << uncachedUs << "us, cached_child_const=" << cachedChildConstUs
                       << "us, cached_clone=" << cachedCloneUs << "us");
}

BOOST_AUTO_TEST_SUITE_END()
