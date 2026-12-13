// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <dfi/accounts.h>
#include <dfi/anchors.h>
#include <dfi/customtx.h>
#include <dfi/errors.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/loan.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/oracles.h>
#include <dfi/vault.h>
#include <key.h>
#include <script/standard.h>
#include <streams.h>
#include <test/setup_common.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

extern bool IsDisabledTx(uint32_t height, CustomTxType type, const Consensus::Params &consensus);
extern bool IsDisabledTx(uint32_t height, const CTransaction &tx, const Consensus::Params &consensus);
extern bool ShouldReturnNonFatalError(const CTransaction &tx, uint32_t height);

namespace {

uint256 NextCheckTx() {
    static int counter = 0x20000;
    std::stringstream ss;
    ss << std::hex << counter++;
    return uint256S(ss.str());
}

CScript MakeCheckScript(unsigned char seed) {
    CKey key;
    std::vector<unsigned char> secret(32, seed);
    key.Set(secret.begin(), secret.end(), true);
    return GetScriptForDestination(PKHash(key.GetPubKey()));
}

template <typename T>
CScript BuildDfTxScript(CustomTxType type, const T &msg) {
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << msg;
    std::vector<unsigned char> data(DfTxMarker.begin(), DfTxMarker.end());
    data.push_back(static_cast<unsigned char>(type));
    data.insert(data.end(), ss.begin(), ss.end());
    return CScript() << OP_RETURN << data;
}

CScript BuildDfTxRawScript(CustomTxType type, const std::vector<unsigned char> &payload = {}) {
    std::vector<unsigned char> data(DfTxMarker.begin(), DfTxMarker.end());
    data.push_back(static_cast<unsigned char>(type));
    data.insert(data.end(), payload.begin(), payload.end());
    return CScript() << OP_RETURN << data;
}

CMutableTransaction MakeAuthTxWithScript(CCoinsViewCache &coins,
                                         const CScript &authScript,
                                         const CScript &opReturnScript) {
    const uint256 prevTx = NextCheckTx();
    coins.AddCoin(COutPoint(prevTx, 0), Coin(CTxOut(COIN, authScript, DCT_ID{0}), 1, false), true);
    CMutableTransaction mtx;
    mtx.vin.emplace_back(COutPoint(prevTx, 0));
    mtx.vout.emplace_back(0, opReturnScript);
    return mtx;
}

DCT_ID CreateCheckToken(CCustomCSView &mnview, const std::string &symbol, bool isDAT = true) {
    CTokenImplementation tok;
    tok.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
    if (isDAT) {
        tok.flags |= static_cast<uint8_t>(CToken::TokenFlags::DAT);
    }
    tok.symbol = symbol;
    tok.name = symbol;
    tok.creationTx = NextCheckTx();
    BlockContext ctx{std::numeric_limits<uint32_t>::max(), 0, Params().GetConsensus(), &mnview};
    auto res = mnview.CreateToken(tok, ctx);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return *res.val;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(mn_checks_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(mn_checks_is_disabled_tx_network_and_xvm_univalue) {
    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF13FortCanningParkHeight = 500;
    consensus.DF14FortCanningHillHeight = 600;

    // Below FortCanningParkHeight -> never disabled
    BOOST_CHECK(!IsDisabledTx(499, CustomTxType::TakeLoan, consensus));
    BOOST_CHECK(!IsDisabledTx(550, CustomTxType::TakeLoan, consensus));

    // At FortCanningHillHeight - 1 and FortCanningHillHeight -> loan/vault txs disabled
    for (uint32_t h : {599u, 600u}) {
        BOOST_CHECK(IsDisabledTx(h, CustomTxType::TakeLoan, consensus));
        BOOST_CHECK(IsDisabledTx(h, CustomTxType::PaybackLoan, consensus));
        BOOST_CHECK(IsDisabledTx(h, CustomTxType::DepositToVault, consensus));
        BOOST_CHECK(IsDisabledTx(h, CustomTxType::WithdrawFromVault, consensus));
        BOOST_CHECK(IsDisabledTx(h, CustomTxType::UpdateVault, consensus));
        BOOST_CHECK(!IsDisabledTx(h, CustomTxType::CreateMasternode, consensus));
        BOOST_CHECK(!IsDisabledTx(h, CustomTxType::AccountToAccount, consensus));
        BOOST_CHECK(!IsDisabledTx(h, CustomTxType::None, consensus));
    }

    // Above FortCanningHillHeight -> enabled again
    BOOST_CHECK(!IsDisabledTx(601, CustomTxType::TakeLoan, consensus));

    // Overload taking CTransaction
    CMutableTransaction mtxLoan;
    mtxLoan.vout.emplace_back(0, BuildDfTxRawScript(CustomTxType::TakeLoan, {0x01}));
    BOOST_CHECK(IsDisabledTx(600, CTransaction(mtxLoan), consensus));
    BOOST_CHECK(!IsDisabledTx(601, CTransaction(mtxLoan), consensus));

    // ShouldReturnNonFatalError
    BOOST_CHECK(!ShouldReturnNonFatalError(CTransaction(mtxLoan), 100));
    BOOST_CHECK(!ShouldReturnNonFatalError(CTransaction(mtxLoan), 471222));

    // Network helpers (TestingSetup uses mainnet params by default)
    BOOST_CHECK(IsMainNetwork() || IsRegtestNetwork() || IsTestNetwork());

    // EVM::ToUniValue & XVM::ToUniValue
    XVM xvm;
    xvm.version = 1;
    xvm.evm.version = 2;
    xvm.evm.blockHash = "abcd";
    xvm.evm.burntFee = 100;
    xvm.evm.priorityFee = 50;
    xvm.evm.beneficiary = "1234";
    UniValue uv = xvm.ToUniValue();
    BOOST_CHECK_EQUAL(uv["version"].getValStr(), "1");
    BOOST_CHECK_EQUAL(uv["evm"]["blockHash"].get_str(), "0xabcd");
    BOOST_CHECK_EQUAL(uv["evm"]["beneficiary"].get_str(), "0x1234");
    BOOST_CHECK_EQUAL(uv["evm"]["burntFee"].getValStr(), "100");
    BOOST_CHECK_EQUAL(uv["evm"]["priorityFee"].getValStr(), "50");
}

BOOST_AUTO_TEST_CASE(mn_checks_op_return_limits_and_check_size) {
    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF22MetachainHeight = 1000;

    // CheckOPReturnSize
    const CScript nonOpRet = MakeCheckScript(0x01);
    BOOST_CHECK(CheckOPReturnSize(nonOpRet, 1));
    const CScript smallOpRet = CScript() << OP_RETURN << std::vector<unsigned char>(10, 0xAA);
    BOOST_CHECK(CheckOPReturnSize(smallOpRet, 100));
    BOOST_CHECK(!CheckOPReturnSize(smallOpRet, 5));

    // OpReturnLimits::Default, From, SetToAttributesIfNotExists
    ATTRIBUTES attrs;
    const auto defLimits = OpReturnLimits::Default();
    BOOST_CHECK(!defLimits.shouldEnforce);
    defLimits.SetToAttributesIfNotExists(attrs);

    // Override core size and verify SetToAttributesIfNotExists does not overwrite
    attrs.SetValue(CDataStructureV0{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::CoreOPReturn},
                   uint64_t{40});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::DVMOPReturn},
                   uint64_t{60});
    attrs.SetValue(CDataStructureV0{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::EVMOPReturn},
                   uint64_t{80});
    defLimits.SetToAttributesIfNotExists(attrs);

    const auto preLimits = OpReturnLimits::From(999, consensus, attrs);
    BOOST_CHECK(!preLimits.shouldEnforce);
    BOOST_CHECK_EQUAL(preLimits.coreSizeBytes, 40u);
    BOOST_CHECK_EQUAL(preLimits.dvmSizeBytes, 60u);
    BOOST_CHECK_EQUAL(preLimits.evmSizeBytes, 80u);

    const auto postLimits = OpReturnLimits::From(1000, consensus, attrs);
    BOOST_CHECK(postLimits.shouldEnforce);

    // Validate: EvmTx > evmSizeBytes
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(90, 0x01));
        auto res = postLimits.Validate(CTransaction(mtx), CustomTxType::EvmTx);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.code, static_cast<uint32_t>(CustomTxErrCodes::Fatal));
        BOOST_CHECK(res.msg.find("EVM") != std::string::npos);
    }

    // Validate: DVM tx > dvmSizeBytes
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(70, 0x01));
        auto res = postLimits.Validate(CTransaction(mtx), CustomTxType::AccountToAccount);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("DVM") != std::string::npos);
    }

    // Validate: Core tx (None) vout[0] > coreSizeBytes
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(50, 0x01));
        auto res = postLimits.Validate(CTransaction(mtx), CustomTxType::None);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("vout[0] Core") != std::string::npos);
    }

    // Validate: vout[1] > coreSizeBytes even when vout[0] is valid
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(10, 0x01));
        mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(50, 0x02));
        auto res = postLimits.Validate(CTransaction(mtx), CustomTxType::AccountToAccount);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("vout[1] Core") != std::string::npos);
    }

    // Validate: valid sizes pass
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(20, 0x01));
        mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(20, 0x02));
        BOOST_CHECK(postLimits.Validate(CTransaction(mtx), CustomTxType::AccountToAccount).ok);
    }
}

BOOST_AUTO_TEST_CASE(mn_checks_apply_custom_tx_dispatch_and_error_handling) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF1AMKHeight = 100;
    consensus.DF6DakotaHeight = 200;
    consensus.DF11FortCanningHeight = 400;
    consensus.DF13FortCanningParkHeight = 500;
    consensus.DF14FortCanningHillHeight = 600;
    consensus.DF22MetachainHeight = 1000;

    const CScript alice = MakeCheckScript(0x11);
    const CScript bob = MakeCheckScript(0x22);

    // 1. Coinbase tx at height > 0 returns Ok immediately
    {
        CMutableTransaction cb;
        cb.vin.emplace_back(COutPoint());  // null prevout => IsCoinBase()
        cb.vout.emplace_back(COIN, alice);
        const CTransaction cbTx(cb);
        BlockContext blockCtx{300, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, cbTx, blockCtx};
        BOOST_CHECK(ApplyCustomTx(blockCtx, txCtx).ok);
    }

    // 2. Non-custom tx (CustomTxType::None) returns Ok
    {
        CMutableTransaction regular;
        const uint256 prev = NextCheckTx();
        coins.AddCoin(COutPoint(prev, 0), Coin(CTxOut(COIN, alice, DCT_ID{0}), 1, false), true);
        regular.vin.emplace_back(COutPoint(prev, 0));
        regular.vout.emplace_back(COIN, bob);
        const CTransaction regularTx(regular);
        BlockContext blockCtx{300, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, regularTx, blockCtx};
        BOOST_CHECK(ApplyCustomTx(blockCtx, txCtx).ok);
    }

    // 3. EvmTx and TransferDomain when isEvmEnabledForBlock == false -> Fatal error
    for (CustomTxType evmType : {CustomTxType::EvmTx, CustomTxType::TransferDomain}) {
        const CTransaction evmTx(MakeAuthTxWithScript(coins, alice, BuildDfTxRawScript(evmType, {0x01})));
        BlockContext blockCtx{1100, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, evmTx, blockCtx};
        auto res = ApplyCustomTx(blockCtx, txCtx);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.code, static_cast<uint32_t>(CustomTxErrCodes::Fatal));
        BOOST_CHECK_EQUAL(res.msg, "EVM is not enabled on this block");
    }

    // 4. OpReturnLimits enforced in ApplyCustomTx at height >= DF22MetachainHeight
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::CoreOPReturn},
                        uint64_t{20});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

        CMutableTransaction bigOpRet;
        const uint256 prev = NextCheckTx();
        coins.AddCoin(COutPoint(prev, 0), Coin(CTxOut(COIN, alice, DCT_ID{0}), 1, false), true);
        bigOpRet.vin.emplace_back(COutPoint(prev, 0));
        bigOpRet.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(30, 0xFF));
        const CTransaction bigOpRetTx(bigOpRet);
        BlockContext blockCtx{1000, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, bigOpRetTx, blockCtx};
        auto res = ApplyCustomTx(blockCtx, txCtx);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.code, static_cast<uint32_t>(CustomTxErrCodes::Fatal));
    }

    // 5. Disabled tx (TakeLoan at DF14FortCanningHillHeight) rejected via CustomTxVisit
    {
        CLoanTakeLoanMessage loanMsg;
        loanMsg.vaultId = NextCheckTx();
        const CTransaction loanTx(MakeAuthTxWithScript(coins, alice, BuildDfTxScript(CustomTxType::TakeLoan, loanMsg)));
        BlockContext blockCtx{600, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, loanTx, blockCtx};
        auto res = ApplyCustomTx(blockCtx, txCtx);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.code & CustomTxErrCodes::Fatal, static_cast<uint32_t>(CustomTxErrCodes::Fatal));
        BOOST_CHECK(res.msg.find("Disabled custom transaction") != std::string::npos);
    }

    // 6. Failing AccountToAccount: non-fatal below DF6DakotaHeight, fatal at/above DF6DakotaHeight
    {
        CAccountToAccountMessage a2a;
        a2a.from = alice;
        a2a.to[bob] = CBalances{{{DCT_ID{0}, 5 * COIN}}};  // alice has 0 balance -> fails
        auto mtx = MakeAuthTxWithScript(coins, alice, BuildDfTxScript(CustomTxType::AccountToAccount, a2a));
        const CTransaction tx(mtx);

        // Below DF6 -> non-fatal
        {
            BlockContext blockCtx{150, 10000, consensus, &mnview, /*enabled=*/false};
            TransactionContext txCtx{coins, tx, blockCtx};
            auto res = ApplyCustomTx(blockCtx, txCtx);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK_EQUAL(res.code & CustomTxErrCodes::Fatal, 0u);
        }
        // At/above DF6 -> fatal
        {
            BlockContext blockCtx{200, 10000, consensus, &mnview, /*enabled=*/false};
            TransactionContext txCtx{coins, tx, blockCtx};
            auto res = ApplyCustomTx(blockCtx, txCtx);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK_EQUAL(res.code & CustomTxErrCodes::Fatal, static_cast<uint32_t>(CustomTxErrCodes::Fatal));
        }
    }

    // 7. Successful ApplyCustomTx (AccountToAccount) flushes view and writes Undo entry
    {
        BOOST_REQUIRE(mnview.AddBalance(alice, {DCT_ID{0}, 10 * COIN}).ok);
        CAccountToAccountMessage a2a;
        a2a.from = alice;
        a2a.to[bob] = CBalances{{{DCT_ID{0}, 4 * COIN}}};
        auto mtx = MakeAuthTxWithScript(coins, alice, BuildDfTxScript(CustomTxType::AccountToAccount, a2a));
        const CTransaction tx(mtx);

        BlockContext blockCtx{300, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, tx, blockCtx};
        auto res = ApplyCustomTx(blockCtx, txCtx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(alice, DCT_ID{0}).nValue, 6 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(bob, DCT_ID{0}).nValue, 4 * COIN);
        BOOST_CHECK(mnview.GetUndo(UndoKey{300, tx.GetHash()}).has_value());
    }
}

BOOST_AUTO_TEST_CASE(mn_checks_anchor_reward_tx_validation) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF6DakotaHeight = 500;

    CMutableTransaction mtx;
    mtx.vout.emplace_back(0, CScript() << OP_RETURN);
    mtx.vout.emplace_back(COIN, MakeCheckScript(0x31));
    const CTransaction tx(mtx);

    // 1. ApplyAnchorRewardTx rejected at/after DF6DakotaHeight
    {
        auto res = ApplyAnchorRewardTx(mnview, tx, 500, uint256(), {}, consensus);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Old anchor TX type after Dakota fork") != std::string::npos);
    }

    // 2. ApplyAnchorRewardTx duplicate reward & empty/bad sigs below DF6
    {
        CAnchorFinalizationMessage finMsg;
        finMsg.btcTxHash = NextCheckTx();
        finMsg.anchorHeight = 10;
        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << finMsg;
        const std::vector<unsigned char> meta(ss.begin(), ss.end());

        // Duplicate btcTxHash
        mnview.AddRewardForAnchor(finMsg.btcTxHash, NextCheckTx());
        auto resDup = ApplyAnchorRewardTx(mnview, tx, 400, uint256(), meta, consensus);
        BOOST_CHECK(!resDup.ok);
        BOOST_CHECK(resDup.msg.find("already exists") != std::string::npos);
        mnview.RemoveRewardForAnchor(finMsg.btcTxHash);

        // No sigs with non-empty team -> quorum failure
        finMsg.currentTeam.insert(CKeyID(uint160(std::vector<unsigned char>(20, 0x01))));
        CDataStream ss2(SER_NETWORK, PROTOCOL_VERSION);
        ss2 << finMsg;
        const std::vector<unsigned char> meta2(ss2.begin(), ss2.end());
        auto resQuorum = ApplyAnchorRewardTx(mnview, tx, 400, uint256(), meta2, consensus);
        BOOST_CHECK(!resQuorum.ok);
        BOOST_CHECK(resQuorum.msg.find("quorum") != std::string::npos ||
                    resQuorum.msg.find("signatures") != std::string::npos);
    }

    // 3. ApplyAnchorRewardTxPlus rejected below DF6DakotaHeight
    {
        auto res = ApplyAnchorRewardTxPlus(mnview, tx, 499, {}, consensus);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("New anchor TX type before Dakota fork") != std::string::npos);
    }

    // 4. ApplyAnchorRewardTxPlus duplicate & bad sigs at/after DF6
    {
        CAnchorFinalizationMessagePlus finMsg;
        finMsg.btcTxHash = NextCheckTx();
        finMsg.anchorHeight = 10;
        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << finMsg;
        const std::vector<unsigned char> meta(ss.begin(), ss.end());

        mnview.AddRewardForAnchor(finMsg.btcTxHash, NextCheckTx());
        auto resDup = ApplyAnchorRewardTxPlus(mnview, tx, 500, meta, consensus);
        BOOST_CHECK(!resDup.ok);
        BOOST_CHECK(resDup.msg.find("already exists") != std::string::npos);
        mnview.RemoveRewardForAnchor(finMsg.btcTxHash);

        // No sigs -> uniqueKeys == 0 -> "anchor signatures are incorrect"
        auto resSigs = ApplyAnchorRewardTxPlus(mnview, tx, 500, meta, consensus);
        BOOST_CHECK(!resSigs.ok);
        BOOST_CHECK(resSigs.msg.find("signatures") != std::string::npos);
    }
}

BOOST_AUTO_TEST_CASE(mn_checks_oracle_price_feed_and_vault_price_valid) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    // 1. OraclePriceFeed: DUSD/USD hardcoded true; unknown pair false; appointed oracle true
    BOOST_CHECK(OraclePriceFeed(mnview, {"DUSD", "USD"}));
    BOOST_CHECK(!OraclePriceFeed(mnview, {"BTC", "USD"}));

    COracle oracle;
    oracle.oracleAddress = MakeCheckScript(0x41);
    oracle.availablePairs.insert({"BTC", "USD"});
    oracle.weightage = 1;
    BOOST_REQUIRE(mnview.AppointOracle(NextCheckTx(), oracle).ok);
    BOOST_CHECK(OraclePriceFeed(mnview, {"BTC", "USD"}));

    // 2. IsVaultPriceValid
    const CVaultId vaultId = NextCheckTx();
    const DCT_ID btcTok = CreateCheckToken(mnview, "BTC");
    const uint32_t height = 100;

    // Empty vault (no collaterals/loans) -> valid
    BOOST_CHECK(IsVaultPriceValid(mnview, vaultId, height));

    // Add collateral to vault without registering collateral token -> false
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {btcTok, 2 * COIN}).ok);
    BOOST_CHECK(!IsVaultPriceValid(mnview, vaultId, height));

    // Register collateral token without FixedIntervalPrice -> false
    CLoanSetCollateralTokenImplementation collTok;
    collTok.idToken = btcTok;
    collTok.factor = COIN;
    collTok.fixedIntervalPriceId = {"BTC", "USD"};
    collTok.activateAfterBlock = 0;
    collTok.creationTx = NextCheckTx();
    collTok.creationHeight = 1;
    BOOST_REQUIRE(mnview.CreateLoanCollateralToken(collTok).ok);
    BOOST_CHECK(!IsVaultPriceValid(mnview, vaultId, height));

    // Set live FixedIntervalPrice -> true
    CFixedIntervalPrice fip;
    fip.priceFeedId = {"BTC", "USD"};
    fip.priceRecord[0] = 50000 * COIN;
    fip.priceRecord[1] = 50000 * COIN;
    fip.timestamp = 1000;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fip).ok);
    BOOST_CHECK(IsVaultPriceValid(mnview, vaultId, height));

    // Deviated price (invalid/not live) -> false
    fip.priceRecord[0] = 50000 * COIN;
    fip.priceRecord[1] = 100000 * COIN;  // 100% deviation > max deviation
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fip).ok);
    BOOST_CHECK(!IsVaultPriceValid(mnview, vaultId, height));
}

BOOST_AUTO_TEST_SUITE_END()
