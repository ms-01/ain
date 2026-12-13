// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <dfi/consensus/oracles.h>
#include <dfi/consensus/tokens.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/loan.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/oracles.h>
#include <dfi/tokens.h>
#include <key.h>
#include <script/standard.h>
#include <test/setup_common.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <limits>
#include <string>
#include <vector>

namespace {

    uint256 NextTOTestTx() {
        static int counter = 22000;
        std::stringstream ss;
        ss << std::hex << counter++;
        return uint256S(ss.str());
    }

    CScript MakeTOKeyScript(unsigned char seed) {
        CKey key;
        std::vector<unsigned char> secret(32, seed);
        key.Set(secret.begin(), secret.end(), true);
        return GetScriptForDestination(PKHash(key.GetPubKey()));
    }

    CScript GetTOFoundationScript() {
        const auto &members = Params().GetConsensus().foundationMembers;
        BOOST_REQUIRE(!members.empty());
        return *members.begin();
    }

    CTransaction MakeTOAuthTx(CCoinsViewCache &coins,
                              const CScript &authScript,
                              const uint256 &prevHash,
                              uint32_t prevN = 0,
                              const std::vector<CTxOut> &vouts = {}) {
        COutPoint out(prevHash, prevN);
        coins.AddCoin(out, Coin(CTxOut(COIN, authScript, DCT_ID{0}), 1, false), false);
        CMutableTransaction mtx;
        mtx.vin.emplace_back(out);
        if (vouts.empty()) {
            mtx.vout.emplace_back(0, CScript() << OP_RETURN);
        } else {
            mtx.vout = vouts;
        }
        return CTransaction(mtx);
    }

    CTransaction MakeTOTokenCreationTx(CCoinsViewCache &coins,
                                       const CScript &authScript,
                                       const CScript &collateralScript,
                                       CAmount fee,
                                       CAmount collateral,
                                       DCT_ID feeTokenId = DCT_ID{0},
                                       DCT_ID collateralTokenId = DCT_ID{0}) {
        std::vector<CTxOut> vouts;
        vouts.emplace_back(fee, CScript() << OP_RETURN, feeTokenId);
        vouts.emplace_back(collateral, collateralScript, collateralTokenId);
        CTransaction tx = MakeTOAuthTx(coins, authScript, NextTOTestTx(), 0, vouts);
        // Add the collateral output (vout[1]) into the UTXO set so subsequent collateral auth checks can access it.
        coins.AddCoin(COutPoint(tx.GetHash(), 1), Coin(tx.vout[1], 1, false), false);
        return tx;
    }

    Consensus::Params MakeTOConsensus() {
        Consensus::Params consensus = Params().GetConsensus();
        consensus.DF2BayfrontHeight = 10;
        consensus.DF3BayfrontMarinaHeight = 20;
        consensus.DF11FortCanningHeight = 30;
        consensus.DF23Height = 60;
        consensus.DF24Height = 70;
        consensus.DF25Height = 100;
        return consensus;
    }

    CLoanSetLoanTokenImplementation MakeTOLoanTokenImpl(const CTokenImplementation &tok) {
        CLoanSetLoanTokenImplementation lt;
        lt.symbol = tok.symbol;
        lt.name = tok.name;
        lt.fixedIntervalPriceId = {tok.symbol, "USD"};
        lt.mintable = true;
        lt.interest = 0;
        lt.creationTx = tok.creationTx;
        lt.creationHeight = 50;
        return lt;
    }

}  // namespace

BOOST_FIXTURE_TEST_SUITE(tokens_oracles_consensus_tests, TestingSetup)

// ---------------------------------------------------------------------------
// COraclesConsensus tests
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(oracles_appoint_update_remove_and_normalization) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeTOConsensus();
    const CScript foundation = GetTOFoundationScript();
    const CScript nonFoundation = MakeTOKeyScript(0x11);
    const CScript oracleAddr1 = MakeTOKeyScript(0x12);
    const CScript oracleAddr2 = MakeTOKeyScript(0x13);

    const CTransaction nonAuthTx = MakeTOAuthTx(coins, nonFoundation, NextTOTestTx());
    const CTransaction authTx = MakeTOAuthTx(coins, foundation, NextTOTestTx());

    BlockContext blockCtx{50, 10000, consensus, &mnview};

    // 1. AppointOracle: reject without gov/foundation auth
    CAppointOracleMessage appointMsg;
    appointMsg.oracleAddress = oracleAddr1;
    appointMsg.weightage = 10;
    appointMsg.availablePairs = {
        {"  BTC  ", " USD "}
    };
    {
        TransactionContext txCtx{coins, nonAuthTx, blockCtx, 1};
        COraclesConsensus handler{blockCtx, txCtx};
        auto res = handler(appointMsg);
        BOOST_CHECK(!res.ok);
    }

    // 2. AppointOracle: reject empty token or currency
    {
        CAppointOracleMessage badMsg = appointMsg;
        badMsg.availablePairs = {
            {"", "USD"}
        };
        TransactionContext txCtx{coins, authTx, blockCtx, 1};
        COraclesConsensus handler{blockCtx, txCtx};
        auto res = handler(badMsg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("empty token / currency") != std::string::npos);

        badMsg.availablePairs = {
            {"BTC", ""}
        };
        res = handler(badMsg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("empty token / currency") != std::string::npos);
    }

    // 3. AppointOracle: happy path with whitespace trimming and truncation
    const COracleId oracleId = authTx.GetHash();
    {
        CAppointOracleMessage trimMsg = appointMsg;
        trimMsg.availablePairs = {
            {"  BTC  ",             " USD "              },
            {"  LONGTOKENSYMBOL  ", "  LONGCURRENCYSYM  "}
        };
        TransactionContext txCtx{coins, authTx, blockCtx, 1};
        COraclesConsensus handler{blockCtx, txCtx};
        auto res = handler(trimMsg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        auto stored = mnview.GetOracleData(oracleId);
        BOOST_REQUIRE(stored.ok);
        BOOST_CHECK_EQUAL(stored.val->weightage, 10);
        BOOST_CHECK(stored.val->oracleAddress == oracleAddr1);
        const CTokenCurrencyPair btcUsd{"BTC", "USD"};
        const CTokenCurrencyPair truncPair{std::string("LONGTOKENSYMBOL").substr(0, CToken::MAX_TOKEN_SYMBOL_LENGTH),
                                           std::string("LONGCURRENCYSYM").substr(0, CToken::MAX_TOKEN_SYMBOL_LENGTH)};
        BOOST_CHECK_EQUAL(stored.val->availablePairs.count(btcUsd), 1U);
        BOOST_CHECK_EQUAL(stored.val->availablePairs.count(truncPair), 1U);
    }

    // 4. UpdateOracleAppoint: auth check, invalid pair, nonexistent oracle, happy path
    CUpdateOracleAppointMessage updateMsg;
    updateMsg.oracleId = oracleId;
    updateMsg.newOracleAppoint.oracleAddress = oracleAddr2;
    updateMsg.newOracleAppoint.weightage = 20;
    updateMsg.newOracleAppoint.availablePairs = {
        {" ETH ", " USD "}
    };
    {
        TransactionContext txCtx{coins, nonAuthTx, blockCtx, 2};
        COraclesConsensus handler{blockCtx, txCtx};
        BOOST_CHECK(!handler(updateMsg).ok);
    }
    {
        CUpdateOracleAppointMessage badPair = updateMsg;
        badPair.newOracleAppoint.availablePairs = {
            {"", "USD"}
        };
        TransactionContext txCtx{coins, authTx, blockCtx, 2};
        COraclesConsensus handler{blockCtx, txCtx};
        auto res = handler(badPair);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("empty token / currency") != std::string::npos);
    }
    {
        CUpdateOracleAppointMessage missing = updateMsg;
        missing.oracleId = NextTOTestTx();
        TransactionContext txCtx{coins, authTx, blockCtx, 2};
        COraclesConsensus handler{blockCtx, txCtx};
        BOOST_CHECK(!handler(missing).ok);
    }
    {
        TransactionContext txCtx{coins, authTx, blockCtx, 2};
        COraclesConsensus handler{blockCtx, txCtx};
        auto res = handler(updateMsg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        auto stored = mnview.GetOracleData(oracleId);
        BOOST_REQUIRE(stored.ok);
        BOOST_CHECK_EQUAL(stored.val->weightage, 20);
        BOOST_CHECK(stored.val->oracleAddress == oracleAddr2);
        const CTokenCurrencyPair ethUsd{"ETH", "USD"};
        BOOST_CHECK_EQUAL(stored.val->availablePairs.count(ethUsd), 1U);
    }

    // 5. RemoveOracleAppoint: auth check, nonexistent oracle, happy path
    CRemoveOracleAppointMessage removeMsg;
    removeMsg.oracleId = oracleId;
    {
        TransactionContext txCtx{coins, nonAuthTx, blockCtx, 3};
        COraclesConsensus handler{blockCtx, txCtx};
        BOOST_CHECK(!handler(removeMsg).ok);
    }
    {
        CRemoveOracleAppointMessage missing{NextTOTestTx()};
        TransactionContext txCtx{coins, authTx, blockCtx, 3};
        COraclesConsensus handler{blockCtx, txCtx};
        BOOST_CHECK(!handler(missing).ok);
    }
    {
        TransactionContext txCtx{coins, authTx, blockCtx, 3};
        COraclesConsensus handler{blockCtx, txCtx};
        auto res = handler(removeMsg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(!mnview.GetOracleData(oracleId).ok);
    }
}

BOOST_AUTO_TEST_CASE(oracles_set_data_auth_and_fortcanning_boundaries) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeTOConsensus();
    const CScript foundation = GetTOFoundationScript();
    const CScript oracleAddr = MakeTOKeyScript(0x15);
    const CScript otherAddr = MakeTOKeyScript(0x16);

    const CTransaction appointTx = MakeTOAuthTx(coins, foundation, NextTOTestTx());
    const CTransaction oracleAuthTx = MakeTOAuthTx(coins, oracleAddr, NextTOTestTx());
    const CTransaction otherAuthTx = MakeTOAuthTx(coins, otherAddr, NextTOTestTx());

    const uint64_t blockTime = 100000;
    const COracleId oracleId = appointTx.GetHash();
    {
        BlockContext blockCtx{20, blockTime, consensus, &mnview};
        TransactionContext txCtx{coins, appointTx, blockCtx, 1};
        CAppointOracleMessage appointMsg{oracleAddr, 10, {{"BTC", "USD"}}};
        auto res = COraclesConsensus{blockCtx, txCtx}(appointMsg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // 1. Unknown oracleId
    {
        BlockContext blockCtx{40, blockTime, consensus, &mnview};
        TransactionContext txCtx{coins, oracleAuthTx, blockCtx, 1};
        CSetOracleDataMessage msg{NextTOTestTx(), static_cast<int64_t>(blockTime), {{"BTC", {{"USD", 50000 * COIN}}}}};
        auto res = COraclesConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("failed to retrieve oracle") != std::string::npos);
    }

    // 2. Wrong auth (not oracle owner)
    {
        BlockContext blockCtx{40, blockTime, consensus, &mnview};
        TransactionContext txCtx{coins, otherAuthTx, blockCtx, 1};
        CSetOracleDataMessage msg{oracleId, static_cast<int64_t>(blockTime), {{"BTC", {{"USD", 50000 * COIN}}}}};
        auto res = COraclesConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("account owner") != std::string::npos);
    }

    // 3. Pre-FortCanning (height < 30): out-of-window timestamp is accepted
    {
        const uint32_t preFC = static_cast<uint32_t>(consensus.DF11FortCanningHeight - 1);
        BlockContext blockCtx{preFC, blockTime, consensus, &mnview};
        TransactionContext txCtx{coins, oracleAuthTx, blockCtx, 1};
        CSetOracleDataMessage msg{oracleId, static_cast<int64_t>(blockTime - 7200), {{"BTC", {{"USD", 45000 * COIN}}}}};
        auto res = COraclesConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // 4. At/above FortCanning (height >= 30): non-positive price rejected
    {
        const uint32_t atFC = static_cast<uint32_t>(consensus.DF11FortCanningHeight);
        BlockContext blockCtx{atFC, blockTime, consensus, &mnview};
        TransactionContext txCtx{coins, oracleAuthTx, blockCtx, 1};
        CSetOracleDataMessage zeroPrice{oracleId, static_cast<int64_t>(blockTime), {{"BTC", {{"USD", 0}}}}};
        auto res = COraclesConsensus{blockCtx, txCtx}(zeroPrice);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Amount out of range") != std::string::npos);

        CSetOracleDataMessage negPrice{oracleId, static_cast<int64_t>(blockTime), {{"BTC", {{"USD", -1}}}}};
        res = COraclesConsensus{blockCtx, txCtx}(negPrice);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Amount out of range") != std::string::npos);
    }

    // 5. At/above FortCanning: timestamp outside 1-hour window rejected
    {
        const uint32_t atFC = static_cast<uint32_t>(consensus.DF11FortCanningHeight);
        BlockContext blockCtx{atFC, blockTime, consensus, &mnview};
        TransactionContext txCtx{coins, oracleAuthTx, blockCtx, 1};
        CSetOracleDataMessage staleTs{
            oracleId, static_cast<int64_t>(blockTime - 4000), {{"BTC", {{"USD", 50000 * COIN}}}}};
        auto res = COraclesConsensus{blockCtx, txCtx}(staleTs);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("out of price update window") != std::string::npos);
    }

    // 6. At/above FortCanning: valid price and timestamp succeeds
    {
        const uint32_t atFC = static_cast<uint32_t>(consensus.DF11FortCanningHeight);
        BlockContext blockCtx{atFC, blockTime, consensus, &mnview};
        TransactionContext txCtx{coins, oracleAuthTx, blockCtx, 1};
        CSetOracleDataMessage validMsg{
            oracleId, static_cast<int64_t>(blockTime + 60), {{"BTC", {{"USD", 52000 * COIN}}}}};
        auto res = COraclesConsensus{blockCtx, txCtx}(validMsg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        auto stored = mnview.GetOracleData(oracleId);
        BOOST_REQUIRE(stored.ok);
        BOOST_CHECK_EQUAL(stored.val->tokenPrices["BTC"]["USD"].first, 52000 * COIN);
    }
}

// ---------------------------------------------------------------------------
// CTokensConsensus tests
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(tokens_create_and_pre_amk_update) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeTOConsensus();
    const CScript foundation = GetTOFoundationScript();
    const CScript owner = MakeTOKeyScript(0x21);

    const CAmount fee = GetTokenCreationFee(50);
    const CAmount collateral = GetTokenCollateralAmount();

    // 1. CheckTokenCreationTx failures: <2 vouts, low fee, non-DFI fee token, wrong collateral, non-DFI collateral
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        CCreateTokenMessage msg;
        msg.symbol = "TKN";
        msg.name = "Token";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);

        // Only 1 vout
        CTransaction tx1 = MakeTOAuthTx(coins, owner, NextTOTestTx());
        TransactionContext txCtx1{coins, tx1, blockCtx, 1};
        auto res = CTokensConsensus{blockCtx, txCtx1}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("malformed tx vouts") != std::string::npos);

        // Fee too low
        CTransaction tx2 = MakeTOTokenCreationTx(coins, owner, owner, fee - 1, collateral);
        TransactionContext txCtx2{coins, tx2, blockCtx, 1};
        res = CTokensConsensus{blockCtx, txCtx2}(msg);
        BOOST_CHECK(!res.ok);

        // Fee token != DFI
        CTransaction tx3 = MakeTOTokenCreationTx(coins, owner, owner, fee, collateral, DCT_ID{1}, DCT_ID{0});
        TransactionContext txCtx3{coins, tx3, blockCtx, 1};
        res = CTokensConsensus{blockCtx, txCtx3}(msg);
        BOOST_CHECK(!res.ok);

        // Wrong collateral amount
        CTransaction tx4 = MakeTOTokenCreationTx(coins, owner, owner, fee, collateral - 1);
        TransactionContext txCtx4{coins, tx4, blockCtx, 1};
        res = CTokensConsensus{blockCtx, txCtx4}(msg);
        BOOST_CHECK(!res.ok);

        // Collateral token != DFI
        CTransaction tx5 = MakeTOTokenCreationTx(coins, owner, owner, fee, collateral, DCT_ID{0}, DCT_ID{1});
        TransactionContext txCtx5{coins, tx5, blockCtx, 1};
        res = CTokensConsensus{blockCtx, txCtx5}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 2. DAT creation requires foundation/gov auth
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        CTransaction tx = MakeTOTokenCreationTx(coins, owner, owner, fee, collateral);
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CCreateTokenMessage msg;
        msg.symbol = "DAT1";
        msg.name = "DAT Token";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::DAT);
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("tx not from foundation member") != std::string::npos);
    }

    // 3. Post-Bayfront manual LPS token creation rejected
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        CTransaction tx = MakeTOTokenCreationTx(coins, owner, owner, fee, collateral);
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        CCreateTokenMessage msg;
        msg.symbol = "LPS1";
        msg.name = "LPS Token";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::LPS);
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Liquidity Pool Share") != std::string::npos);
    }

    // 4. Happy path: create non-DAT token pre-Bayfront (with whitespace trimming) and DAT token post-Bayfront
    CTransaction preBayfrontTx = MakeTOTokenCreationTx(coins, owner, owner, fee, collateral);
    {
        BlockContext blockCtx{5, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, preBayfrontTx, blockCtx, 1};
        CCreateTokenMessage msg;
        msg.symbol = "  MYTKN  ";
        msg.name = "  My Token  ";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        auto pair = mnview.GetTokenByCreationTx(preBayfrontTx.GetHash());
        BOOST_REQUIRE(pair.has_value());
        BOOST_CHECK_EQUAL(pair->second.symbol, "MYTKN");
        BOOST_CHECK_EQUAL(pair->second.name, "My Token");
    }

    CTransaction datTx = MakeTOTokenCreationTx(coins, foundation, foundation, fee, collateral);
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, datTx, blockCtx, 1};
        CCreateTokenMessage msg;
        msg.symbol = "GOLD";
        msg.name = "Gold Token";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::DAT);
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // 5. CUpdateTokenPreAMKMessage: missing token, missing foundation auth, toggle isDAT, no-op
    {
        BlockContext blockCtx{5, 10000, consensus, &mnview};
        CTransaction fndTx = MakeTOAuthTx(coins, foundation, NextTOTestTx());
        CTransaction nonFndTx = MakeTOAuthTx(coins, owner, NextTOTestTx());

        // Missing token
        {
            TransactionContext txCtx{coins, fndTx, blockCtx, 1};
            CUpdateTokenPreAMKMessage msg{NextTOTestTx(), true};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("does not exist") != std::string::npos);
        }

        // Missing foundation auth
        {
            TransactionContext txCtx{coins, nonFndTx, blockCtx, 1};
            CUpdateTokenPreAMKMessage msg{preBayfrontTx.GetHash(), true};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
        }

        // Toggle isDAT true with foundation auth
        {
            TransactionContext txCtx{coins, fndTx, blockCtx, 1};
            CUpdateTokenPreAMKMessage msg{preBayfrontTx.GetHash(), true};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            auto pair = mnview.GetTokenByCreationTx(preBayfrontTx.GetHash());
            BOOST_REQUIRE(pair.has_value());
            BOOST_CHECK(pair->second.IsDAT());
        }

        // No-op when isDAT already matches
        {
            TransactionContext txCtx{coins, fndTx, blockCtx, 2};
            CUpdateTokenPreAMKMessage msg{preBayfrontTx.GetHash(), true};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        }
    }
}

BOOST_AUTO_TEST_CASE(tokens_update_pre_and_post_df24) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeTOConsensus();
    const uint32_t df24MainHeight = static_cast<uint32_t>(Params().GetConsensus().DF24Height);
    const CScript foundation = GetTOFoundationScript();
    const CScript owner = MakeTOKeyScript(0x31);
    const CScript other = MakeTOKeyScript(0x32);
    const CScript newCollateralOwner = MakeTOKeyScript(0x33);

    const CAmount fee = GetTokenCreationFee(50);
    const CAmount collateral = GetTokenCollateralAmount();

    // Create an owner token and a founders token
    CTransaction ownerCreateTx = MakeTOTokenCreationTx(coins, owner, owner, fee, collateral);
    {
        BlockContext blockCtx{15, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, ownerCreateTx, blockCtx, 1};
        CCreateTokenMessage msg;
        msg.symbol = "OWN";
        msg.name = "Owner Token";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }
    const auto ownerPair = mnview.GetTokenByCreationTx(ownerCreateTx.GetHash());
    BOOST_REQUIRE(ownerPair.has_value());
    const DCT_ID ownerTokenId = ownerPair->first;

    CTransaction fndCreateTx = MakeTOTokenCreationTx(coins, foundation, foundation, fee, collateral);
    {
        BlockContext blockCtx{15, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, fndCreateTx, blockCtx, 2};
        CCreateTokenMessage msg;
        msg.symbol = "FND";
        msg.name = "Founders Token";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::DAT);
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // Create an LPS token directly in view to test LPS rejection
    CTokenImplementation lpsTok;
    lpsTok.symbol = "A-B";
    lpsTok.name = "Pool";
    lpsTok.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::LPS);
    lpsTok.creationTx = NextTOTestTx();
    {
        BlockContext blockCtx{15, 10000, consensus, &mnview};
        BOOST_REQUIRE(mnview.CreateToken(lpsTok, blockCtx, true).ok);
    }

    // Create a loan token directly in view to test post-DF24 gov update on loan token
    CTokenImplementation loanTok;
    loanTok.symbol = "DLOAN";
    loanTok.name = "Loan Token";
    loanTok.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::DAT) |
                    static_cast<uint8_t>(CToken::TokenFlags::LoanToken);
    loanTok.creationTx = NextTOTestTx();
    DCT_ID loanTokenId{};
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        auto res = mnview.CreateToken(loanTok, blockCtx);
        BOOST_REQUIRE(res.ok);
        loanTokenId = *res.val;
        BOOST_REQUIRE(mnview.SetLoanToken(MakeTOLoanTokenImpl(loanTok), loanTokenId).ok);
    }

    const CTransaction ownerAuthTx = MakeTOAuthTx(coins, owner, NextTOTestTx());
    const CTransaction otherAuthTx = MakeTOAuthTx(coins, other, NextTOTestTx());
    const CTransaction fndAuthTx = MakeTOAuthTx(coins, foundation, NextTOTestTx());

    // Common early rejections
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
        CTokensConsensus handler{blockCtx, txCtx};

        // Nonexistent token
        CUpdateTokenMessage missing{NextTOTestTx(), ownerPair->second, false};
        BOOST_CHECK(handler(missing).msg.find("does not exist") != std::string::npos);

        // DFI token (creationTx is uint256{})
        CUpdateTokenMessage dfiMsg{uint256{}, ownerPair->second, false};
        BOOST_CHECK(handler(dfiMsg).msg.find("Can't alter DFI token!") != std::string::npos);

        // LPS token
        CUpdateTokenMessage lpsMsg{lpsTok.creationTx, lpsTok, false};
        BOOST_CHECK(handler(lpsMsg).msg.find("LPS token") != std::string::npos);

        // Locked token
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, ownerTokenId.v}, true);
        mnview.SetVariable(*attrs);
        CUpdateTokenMessage lockedMsg{ownerCreateTx.GetHash(), ownerPair->second, false};
        BOOST_CHECK(handler(lockedMsg).msg.find("Cannot update token during lock") != std::string::npos);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, ownerTokenId.v}, false);
        mnview.SetVariable(*attrs);
    }

    // --- Pre-DF24 path (height < Params().GetConsensus().DF24Height) ---
    {
        const uint32_t h = 50;  // >= DF11 (30), < DF23 (60), < DF24Main
        BlockContext blockCtx{h, 10000, consensus, &mnview};

        // Reject newCollateralAddress before DF24
        {
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            CUpdateTokenMessage msg{ownerCreateTx.GetHash(), ownerPair->second, true};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("not allowed before DF24Height") != std::string::npos);
        }

        // Reject Deprecated flag before DF24
        {
            CToken depTok = ownerPair->second;
            depTok.flags |= static_cast<uint8_t>(CToken::TokenFlags::Deprecated);
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            CUpdateTokenMessage msg{ownerCreateTx.GetHash(), depTok, false};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("cannot be deprecated below DF24Height") != std::string::npos);
        }

        // Founders token: reject without foundation auth, accept with foundation auth
        {
            const auto fndPair = mnview.GetTokenByCreationTx(fndCreateTx.GetHash());
            BOOST_REQUIRE(fndPair.has_value());
            CToken upd = fndPair->second;
            upd.name = "Founders Token V2";
            CUpdateTokenMessage msg{fndCreateTx.GetHash(), upd, false};

            TransactionContext txCtxFail{coins, ownerAuthTx, blockCtx, 1};
            auto resFail = CTokensConsensus{blockCtx, txCtxFail}(msg);
            BOOST_CHECK(!resFail.ok);

            TransactionContext txCtxOk{coins, fndAuthTx, blockCtx, 1};
            auto res = CTokensConsensus{blockCtx, txCtxOk}(msg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        }

        // Non-founders token: reject without collateral auth
        {
            CToken upd = ownerPair->second;
            upd.name = "Owner Token V2";
            CUpdateTokenMessage msg{ownerCreateTx.GetHash(), upd, false};
            TransactionContext txCtxFail{coins, otherAuthTx, blockCtx, 1};
            auto resFail = CTokensConsensus{blockCtx, txCtxFail}(msg);
            BOOST_CHECK(!resFail.ok);
        }

        // isDAT change between DF3BayfrontMarina (20) and DF23 (60): reject without foundation auth
        {
            CToken upd = ownerPair->second;
            upd.flags |= static_cast<uint8_t>(CToken::TokenFlags::DAT);
            CUpdateTokenMessage msg{ownerCreateTx.GetHash(), upd, false};
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("Foundation auth required to change isDAT flag") != std::string::npos);
        }

        // isDAT change at/above DF23 (60) but below DF24Main: rejected even for foundation
        {
            const uint32_t hDF23 = 65;
            BlockContext bCtx23{hDF23, 10000, consensus, &mnview};
            const auto fndPair = mnview.GetTokenByCreationTx(fndCreateTx.GetHash());
            CToken upd = fndPair->second;
            upd.flags &= ~static_cast<uint8_t>(CToken::TokenFlags::DAT);
            CUpdateTokenMessage msg{fndCreateTx.GetHash(), upd, false};
            TransactionContext txCtx{coins, fndAuthTx, bCtx23, 1};
            auto res = CTokensConsensus{bCtx23, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("Cannot change isDAT flag after DF23Height") != std::string::npos);
        }

        // Pre-DF24 happy path for owner token with symbol whitespace trimming (>= DF11)
        {
            CToken upd = ownerPair->second;
            upd.symbol = "  OWN2  ";
            upd.name = "Owner Token V2";
            CUpdateTokenMessage msg{ownerCreateTx.GetHash(), upd, false};
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            auto updated = mnview.GetToken(ownerTokenId);
            BOOST_REQUIRE(updated.has_value());
            BOOST_CHECK_EQUAL(updated->symbol, "OWN2");
        }
    }

    // --- Post-DF24 path (height >= Params().GetConsensus().DF24Height) ---
    {
        const uint32_t h = df24MainHeight;
        BlockContext blockCtx{h, 20000, consensus, &mnview};
        const auto curOwnerTok = *mnview.GetToken(ownerTokenId);

        // 1. Reject isDAT change
        {
            CToken upd = curOwnerTok;
            upd.flags |= static_cast<uint8_t>(CToken::TokenFlags::DAT);
            CUpdateTokenMessage msg{ownerCreateTx.GetHash(), upd, false};
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("Cannot change isDAT flag after DF23Height") != std::string::npos);
        }

        // 2. Reject when neither owner nor gov/foundation auth
        {
            CToken upd = curOwnerTok;
            upd.name = "Unauthorized";
            CUpdateTokenMessage msg{ownerCreateTx.GetHash(), upd, false};
            TransactionContext txCtx{coins, otherAuthTx, blockCtx, 1};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("Authentication failed for token owner") != std::string::npos);
        }

        // 3. Foundation auth on non-loan token: disallow name/symbol/other-flag changes, allow deprecation toggle
        {
            CToken badUpd = curOwnerTok;
            badUpd.name = "Gov Renamed";
            CUpdateTokenMessage badMsg{ownerCreateTx.GetHash(), badUpd, false};
            TransactionContext txCtx{coins, fndAuthTx, blockCtx, 1};
            auto res = CTokensConsensus{blockCtx, txCtx}(badMsg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("Only token deprecation toggle is allowed by governance") != std::string::npos);

            CToken depUpd = curOwnerTok;
            depUpd.flags |= static_cast<uint8_t>(CToken::TokenFlags::Deprecated);
            CUpdateTokenMessage depMsg{ownerCreateTx.GetHash(), depUpd, false};
            res = CTokensConsensus{blockCtx, txCtx}(depMsg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            BOOST_CHECK(mnview.GetToken(ownerTokenId)->IsDeprecated());
        }

        // 4. Foundation auth on loan token: allowed to update name
        {
            CToken updLoan = *mnview.GetToken(loanTokenId);
            updLoan.name = "Loan Token Updated";
            CUpdateTokenMessage msg{loanTok.creationTx, updLoan, false};
            TransactionContext txCtx{coins, fndAuthTx, blockCtx, 2};
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            BOOST_CHECK_EQUAL(mnview.GetToken(loanTokenId)->name, "Loan Token Updated");
        }

        // 5. Owner auth with newCollateralAddress: malformed vout fails, valid vout succeeds and transfers auth
        {
            CToken upd = *mnview.GetToken(ownerTokenId);
            CUpdateTokenMessage msg{ownerCreateTx.GetHash(), upd, true};

            // Malformed (only 1 vout)
            TransactionContext txCtxBad{coins, ownerAuthTx, blockCtx, 3};
            auto resBad = CTokensConsensus{blockCtx, txCtxBad}(msg);
            BOOST_CHECK(!resBad.ok);
            BOOST_CHECK(resBad.msg.find("malformed tx vouts") != std::string::npos);

            // Valid new collateral tx (fee=0 is allowed when creation=false, vout[1]=collateral)
            CTransaction newCollatTx = MakeTOTokenCreationTx(coins, owner, newCollateralOwner, 0, collateral);
            TransactionContext txCtxOk{coins, newCollatTx, blockCtx, 4};
            auto resOk = CTokensConsensus{blockCtx, txCtxOk}(msg);
            BOOST_REQUIRE_MESSAGE(resOk.ok, resOk.msg);
            BOOST_CHECK(mnview.GetNewTokenCollateralTXID(ownerTokenId.v) == newCollatTx.GetHash());

            // Subsequent update now authenticates against newCollateralOwner
            CTransaction newOwnerAuthTx = MakeTOAuthTx(coins, newCollateralOwner, NextTOTestTx());
            upd.name = "Transferred Owner Name";
            CUpdateTokenMessage msg2{ownerCreateTx.GetHash(), upd, false};
            TransactionContext txCtxNewOwner{coins, newOwnerAuthTx, blockCtx, 5};
            auto res2 = CTokensConsensus{blockCtx, txCtxNewOwner}(msg2);
            BOOST_REQUIRE_MESSAGE(res2.ok, res2.msg);
            BOOST_CHECK_EQUAL(mnview.GetToken(ownerTokenId)->name, "Transferred Owner Name");
        }
    }
}

BOOST_AUTO_TEST_CASE(tokens_mint_and_burn_consensus) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeTOConsensus();
    const CScript foundation = GetTOFoundationScript();
    const CScript owner = MakeTOKeyScript(0x41);
    const CScript recipient = MakeTOKeyScript(0x42);
    const CScript other = MakeTOKeyScript(0x43);

    const CAmount fee = GetTokenCreationFee(50);
    const CAmount collateral = GetTokenCollateralAmount();

    // Create a mintable non-DAT token (DCT_ID >= 128)
    CTransaction dctTx = MakeTOTokenCreationTx(coins, owner, owner, fee, collateral);
    {
        BlockContext blockCtx{5, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, dctTx, blockCtx, 1};
        CCreateTokenMessage msg;
        msg.symbol = "MINT";
        msg.name = "Mintable";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }
    const DCT_ID dctId = mnview.GetTokenByCreationTx(dctTx.GetHash())->first;

    // Create a mintable DAT token (owned by `owner`, created with foundation auth)
    CTransaction datTx = MakeTOTokenCreationTx(coins, foundation, owner, fee, collateral);
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, datTx, blockCtx, 1};
        CCreateTokenMessage msg;
        msg.symbol = "MDAT";
        msg.name = "Mintable DAT";
        msg.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::DAT);
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }
    const DCT_ID datId = mnview.GetTokenByCreationTx(datTx.GetHash())->first;

    // Create non-mintable, LPS, destroyed, and loan tokens directly
    auto createDirect = [&](const std::string &sym, uint8_t flags, bool destroyed = false, bool isLoan = false) {
        CTokenImplementation tok;
        tok.symbol = sym;
        tok.name = sym;
        tok.flags = flags;
        tok.creationTx = NextTOTestTx();
        if (destroyed) {
            tok.destructionTx = NextTOTestTx();
            tok.destructionHeight = 10;
        }
        BlockContext bCtx{50, 10000, consensus, &mnview};
        auto res = mnview.CreateToken(tok, bCtx, true);
        BOOST_REQUIRE(res.ok);
        if (isLoan) {
            BOOST_REQUIRE(mnview.SetLoanToken(MakeTOLoanTokenImpl(tok), *res.val).ok);
        }
        return *res.val;
    };

    const DCT_ID nonMintableId = createDirect("NOMINT", static_cast<uint8_t>(CToken::TokenFlags::Tradeable));
    const DCT_ID lpsId = createDirect(
        "LPSM", static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::LPS));
    const DCT_ID destroyedId = createDirect("DEAD", static_cast<uint8_t>(CToken::TokenFlags::Default), true);
    const DCT_ID loanId =
        createDirect("LOANM",
                     static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::DAT) |
                         static_cast<uint8_t>(CToken::TokenFlags::LoanToken),
                     false,
                     true);

    const CTransaction ownerAuthTx = MakeTOAuthTx(coins, owner, NextTOTestTx());
    const CTransaction otherAuthTx = MakeTOAuthTx(coins, other, NextTOTestTx());
    const CTransaction fndAuthTx = MakeTOAuthTx(coins, foundation, NextTOTestTx());

    // 1. Mint to address rejected when feature attribute is disabled (default on MAIN)
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
        CMintTokensMessage msg;
        msg.balances[dctId] = 10 * COIN;
        msg.to = recipient;
        auto res = CTokensConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Mint tokens to address is not enabled") != std::string::npos);
    }

    // 2. Non-existent, destroyed, DFI, LPS, non-mintable, and loan token rejections
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
        CTokensConsensus handler{blockCtx, txCtx};

        CMintTokensMessage msg;
        msg.balances[DCT_ID{9999}] = COIN;
        BOOST_CHECK(handler(msg).msg.find("does not exist") != std::string::npos);

        msg.balances = {
            {destroyedId, COIN}
        };
        BOOST_CHECK(handler(msg).msg.find("already destroyed") != std::string::npos);

        msg.balances = {
            {DCT_ID{0}, COIN}
        };
        BOOST_CHECK(handler(msg).msg.find("can't mint default DFI coin") != std::string::npos);

        msg.balances = {
            {lpsId, COIN}
        };
        BOOST_CHECK(handler(msg).msg.find("can't mint LPS token") != std::string::npos);

        msg.balances = {
            {nonMintableId, COIN}
        };
        BOOST_CHECK(handler(msg).msg.find("is not mintable") != std::string::npos);

        msg.balances = {
            {loanId, COIN}
        };
        BOOST_CHECK(handler(msg).msg.find("is not mintable") != std::string::npos);
    }

    // 3. Pre-Bayfront minting: stable coin (< DCT_ID_START) rejected, missing owner auth rejected, owner auth succeeds
    {
        BlockContext blockCtx{5, 10000, consensus, &mnview};
        {
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            CMintTokensMessage msg;
            msg.balances[datId] = COIN;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("can't mint stable coin") != std::string::npos);
        }
        {
            TransactionContext txCtx{coins, otherAuthTx, blockCtx, 1};
            CMintTokensMessage msg;
            msg.balances[dctId] = COIN;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("token owner") != std::string::npos);
        }
        {
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            CMintTokensMessage msg;
            msg.balances[dctId] = 5 * COIN;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            BOOST_CHECK_EQUAL(mnview.GetBalance(owner, dctId).nValue, 5 * COIN);
        }
    }

    // 4. Post-Bayfront auth rules: non-DAT without owner auth, DAT pre-DF24 foundation auth, DAT post-DF24 rejected
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};

        // Non-DAT without owner auth
        {
            TransactionContext txCtx{coins, otherAuthTx, blockCtx, 1};
            CMintTokensMessage msg;
            msg.balances[dctId] = COIN;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("token owner") != std::string::npos);
        }

        // DAT pre-DF24: non-owner & non-foundation rejected
        {
            TransactionContext txCtx{coins, otherAuthTx, blockCtx, 1};
            CMintTokensMessage msg;
            msg.balances[datId] = COIN;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("not from foundation member") != std::string::npos);
        }

        // DAT pre-DF24: foundation auth succeeds
        {
            TransactionContext txCtx{coins, fndAuthTx, blockCtx, 1};
            CMintTokensMessage msg;
            msg.balances[datId] = 3 * COIN;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            BOOST_CHECK_EQUAL(mnview.GetBalance(owner, datId).nValue, 3 * COIN);
        }

        // DAT post-DF24 (height >= 70): foundation auth no longer accepted without owner auth
        {
            BlockContext bCtx24{70, 10000, consensus, &mnview};
            TransactionContext txCtx{coins, fndAuthTx, bCtx24, 1};
            CMintTokensMessage msg;
            msg.balances[datId] = COIN;
            auto res = CTokensConsensus{bCtx24, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("token owner") != std::string::npos);
        }
    }

    // 5. Enable MintTokens to-address attribute: invalid script fails, valid script credits recipient
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::MintTokens}, true);
        mnview.SetVariable(*attrs);

        BlockContext blockCtx{50, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
        CTokensConsensus handler{blockCtx, txCtx};

        CMintTokensMessage badTo;
        badTo.balances[dctId] = COIN;
        badTo.to = CScript() << OP_RETURN << std::vector<unsigned char>{0x01};
        auto resBad = handler(badTo);
        BOOST_CHECK(!resBad.ok);
        BOOST_CHECK(resBad.msg.find("Invalid 'to' address provided") != std::string::npos);

        CMintTokensMessage goodTo;
        goodTo.balances[dctId] = 7 * COIN;
        goodTo.to = recipient;
        auto resGood = handler(goodTo);
        BOOST_REQUIRE_MESSAGE(resGood.ok, resGood.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(recipient, dctId).nValue, 7 * COIN);
    }

    // 6. CBurnTokensMessage: empty balances, missing auth, invalid burnType, insufficient balance, happy path
    {
        BlockContext blockCtx{50, 10000, consensus, &mnview};

        // Empty balances
        {
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            CBurnTokensMessage msg;
            msg.from = owner;
            msg.burnType = CBurnTokensMessage::BurnType::TokenBurn;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("tx must have balances to burn") != std::string::npos);
        }

        // Missing auth
        {
            TransactionContext txCtx{coins, otherAuthTx, blockCtx, 1};
            CBurnTokensMessage msg;
            msg.from = owner;
            msg.amounts.balances[dctId] = COIN;
            msg.burnType = CBurnTokensMessage::BurnType::TokenBurn;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("account owner") != std::string::npos);
        }

        // Invalid burnType
        {
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            CBurnTokensMessage msg;
            msg.from = owner;
            msg.amounts.balances[dctId] = COIN;
            msg.burnType = static_cast<CBurnTokensMessage::BurnType>(1);
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("Currently only burn type 0") != std::string::npos);
        }

        // Insufficient balance
        {
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            CBurnTokensMessage msg;
            msg.from = owner;
            msg.amounts.balances[dctId] = 100 * COIN;
            msg.burnType = CBurnTokensMessage::BurnType::TokenBurn;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_CHECK(!res.ok);
        }

        // Happy path
        {
            const CAmount burnBefore = mnview.GetBalance(consensus.burnAddress, dctId).nValue;
            TransactionContext txCtx{coins, ownerAuthTx, blockCtx, 1};
            CBurnTokensMessage msg;
            msg.from = owner;
            msg.amounts.balances[dctId] = 2 * COIN;
            msg.burnType = CBurnTokensMessage::BurnType::TokenBurn;
            auto res = CTokensConsensus{blockCtx, txCtx}(msg);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            BOOST_CHECK_EQUAL(mnview.GetBalance(owner, dctId).nValue, 3 * COIN);
            BOOST_CHECK_EQUAL(mnview.GetBalance(consensus.burnAddress, dctId).nValue, burnBefore + 2 * COIN);
        }
    }
}

BOOST_AUTO_TEST_SUITE_END()
