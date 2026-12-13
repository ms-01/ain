// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <dfi/errors.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <key.h>
#include <key_io.h>
#include <script/standard.h>
#include <streams.h>
#include <test/setup_common.h>
#include <univalue.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <limits>
#include <string>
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

BOOST_AUTO_TEST_SUITE_END()
