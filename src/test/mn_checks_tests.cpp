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
#include <txmempool.h>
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

    // 5. Malformed/empty/truncated/oversized metadata rejected cleanly without throwing
    {
        // Empty payload
        auto resEmptyOld = ApplyAnchorRewardTx(mnview, tx, 400, uint256(), {}, consensus);
        BOOST_CHECK(!resEmptyOld.ok);
        BOOST_CHECK_EQUAL(resEmptyOld.dbgMsg, "bad-ar-decode");

        auto resEmptyPlus = ApplyAnchorRewardTxPlus(mnview, tx, 500, {}, consensus);
        BOOST_CHECK(!resEmptyPlus.ok);
        BOOST_CHECK_EQUAL(resEmptyPlus.dbgMsg, "bad-ar-decode");

        // Truncated payload
        CAnchorFinalizationMessage finMsgOld;
        finMsgOld.btcTxHash = NextCheckTx();
        finMsgOld.anchorHeight = 10;
        CDataStream ssOld(SER_NETWORK, PROTOCOL_VERSION);
        ssOld << finMsgOld;
        const std::vector<unsigned char> truncOld(ssOld.begin(), ssOld.begin() + 5);
        auto resTruncOld = ApplyAnchorRewardTx(mnview, tx, 400, uint256(), truncOld, consensus);
        BOOST_CHECK(!resTruncOld.ok);
        BOOST_CHECK_EQUAL(resTruncOld.dbgMsg, "bad-ar-decode");

        CAnchorFinalizationMessagePlus finMsgPlus;
        finMsgPlus.btcTxHash = NextCheckTx();
        finMsgPlus.anchorHeight = 10;
        CDataStream ssPlus(SER_NETWORK, PROTOCOL_VERSION);
        ssPlus << finMsgPlus;
        const std::vector<unsigned char> truncPlus(ssPlus.begin(), ssPlus.begin() + 5);
        auto resTruncPlus = ApplyAnchorRewardTxPlus(mnview, tx, 500, truncPlus, consensus);
        BOOST_CHECK(!resTruncPlus.ok);
        BOOST_CHECK_EQUAL(resTruncPlus.dbgMsg, "bad-ar-decode");

        // Oversized compact-size vector count (exceeds MAX_SIZE)
        std::vector<unsigned char> oversizedPlus(ssPlus.begin(), ssPlus.end());
        BOOST_REQUIRE(!oversizedPlus.empty());
        oversizedPlus.pop_back();  // drop trailing 0-length sigs count
        oversizedPlus.insert(oversizedPlus.end(), {0xfe, 0x00, 0x00, 0x00, 0x03});
        auto resOversizedPlus = ApplyAnchorRewardTxPlus(mnview, tx, 500, oversizedPlus, consensus);
        BOOST_CHECK(!resOversizedPlus.ok);
        BOOST_CHECK_EQUAL(resOversizedPlus.dbgMsg, "bad-ar-decode");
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

BOOST_AUTO_TEST_CASE(mn_checks_transfer_domain_config_and_members) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    // 1. TransferDomainConfig::Default / SetToAttributesIfNotExists / From
    const auto defCfg = TransferDomainConfig::Default();
    BOOST_CHECK(defCfg.dvmToEvmEnabled);
    BOOST_CHECK(defCfg.evmToDvmEnabled);
    BOOST_CHECK(defCfg.dvmToEvmNativeTokenEnabled);
    BOOST_CHECK(defCfg.evmToDvmNativeTokenEnabled);
    BOOST_CHECK(!defCfg.dvmToEvmDatEnabled);
    BOOST_CHECK(!defCfg.evmToDvmDatEnabled);

    auto attrs = mnview.GetAttributes();
    // Pre-set one key to ensure SetToAttributesIfNotExists preserves existing entries
    const CDataStructureV0 dvmEnabledKey{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::TransferEnabled};
    attrs->SetValue(dvmEnabledKey, false);
    defCfg.SetToAttributesIfNotExists(*attrs);
    BOOST_CHECK(!attrs->GetValue(dvmEnabledKey, true));

    // Flip DAT enabled and persist to mnview
    const CDataStructureV0 dvmDatKey{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::DATEnabled};
    const CDataStructureV0 evmDatKey{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::DATEnabled};
    attrs->SetValue(dvmDatKey, true);
    attrs->SetValue(evmDatKey, true);
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

    const auto loadedCfg = TransferDomainConfig::From(mnview);
    BOOST_CHECK(!loadedCfg.dvmToEvmEnabled);
    BOOST_CHECK(loadedCfg.evmToDvmEnabled);
    BOOST_CHECK(loadedCfg.dvmToEvmDatEnabled);
    BOOST_CHECK(loadedCfg.evmToDvmDatEnabled);

    // 2. GetFoundationMembers: default -> consensus.foundationMembers
    const auto defaultFoundation = GetFoundationMembers(mnview);
    BOOST_CHECK(defaultFoundation == Params().GetConsensus().foundationMembers);

    // Enable GovFoundation with empty db members -> still returns consensus members
    const CDataStructureV0 govFoundFeature{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovFoundation};
    const CDataStructureV0 foundMembersKey{AttributeTypes::Param, ParamIDs::Foundation, DFIPKeys::Members};
    attrs->SetValue(govFoundFeature, true);
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    BOOST_CHECK(GetFoundationMembers(mnview) == Params().GetConsensus().foundationMembers);

    // Set non-empty db foundation members -> overrides consensus list
    const CScript memberA = MakeCheckScript(0x51);
    const CScript memberB = MakeCheckScript(0x52);
    attrs->SetValue(foundMembersKey, std::set<CScript>{memberA, memberB});
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    const auto customFoundation = GetFoundationMembers(mnview);
    BOOST_CHECK_EQUAL(customFoundation.size(), 2u);
    BOOST_CHECK_EQUAL(customFoundation.count(memberA), 1u);
    BOOST_CHECK_EQUAL(customFoundation.count(memberB), 1u);

    // 3. GetGovernanceMembers: default empty, populated when CommunityGovernance enabled
    BOOST_CHECK(GetGovernanceMembers(mnview).empty());
    const CDataStructureV0 commGovFeature{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::CommunityGovernance};
    const CDataStructureV0 govMembersKey{AttributeTypes::Param, ParamIDs::GovernanceParam, DFIPKeys::Members};
    attrs->SetValue(commGovFeature, true);
    attrs->SetValue(govMembersKey, std::set<CScript>{memberA});
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    const auto govMembers = GetGovernanceMembers(mnview);
    BOOST_CHECK_EQUAL(govMembers.size(), 1u);
    BOOST_CHECK_EQUAL(govMembers.count(memberA), 1u);
}

BOOST_AUTO_TEST_CASE(mn_checks_mempool_custom_tx_create_and_metadata_parse) {
    LOCK(cs_main);
    const Consensus::Params& consensus = Params().GetConsensus();

    // 1. customTypeToMessage + CustomMetadataParse across types & malformed inputs
    {
        Consensus::Params localConsensus = consensus;
        localConsensus.DF1AMKHeight = 1;

        CCustomTxMessage noneMsg = customTypeToMessage(CustomTxType::None);
        BOOST_CHECK(CustomMetadataParse(100, localConsensus, {}, noneMsg).ok);

        // Truncated metadata for CreateMasternode -> parse error
        CCustomTxMessage mnMsg = customTypeToMessage(CustomTxType::CreateMasternode);
        BOOST_CHECK(!CustomMetadataParse(100, localConsensus, {0x01}, mnMsg).ok);

        // Trailing garbage bytes after valid payload -> parse error
        CAccountToAccountMessage a2a;
        a2a.from = MakeCheckScript(0x61);
        a2a.to[MakeCheckScript(0x62)] = CBalances{{{DCT_ID{0}, COIN}}};
        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << a2a;
        std::vector<unsigned char> validMeta(ss.begin(), ss.end());
        CCustomTxMessage a2aMsg = customTypeToMessage(CustomTxType::AccountToAccount);
        BOOST_CHECK(CustomMetadataParse(100, localConsensus, validMeta, a2aMsg).ok);

        validMeta.push_back(0xDE);
        BOOST_CHECK(!CustomMetadataParse(100, localConsensus, validMeta, a2aMsg).ok);

        // Exercise customTypeToMessage dispatch for diverse CustomTxType values
        for (CustomTxType t : {CustomTxType::ResignMasternode,
                               CustomTxType::UpdateMasternode,
                               CustomTxType::CreateToken,
                               CustomTxType::MintToken,
                               CustomTxType::BurnToken,
                               CustomTxType::CreatePoolPair,
                               CustomTxType::PoolSwap,
                               CustomTxType::PoolSwapV2,
                               CustomTxType::SetGovVariable,
                               CustomTxType::SetGovVariableHeight,
                               CustomTxType::AppointOracle,
                               CustomTxType::UpdateVault,
                               CustomTxType::TakeLoan,
                               CustomTxType::PaybackLoan,
                               CustomTxType::ICXCreateOrder,
                               CustomTxType::CreateCfp,
                               CustomTxType::Vote,
                               CustomTxType::EvmTx,
                               CustomTxType::TransferDomain}) {
            CCustomTxMessage msg = customTypeToMessage(t);
            // Empty buffer should fail deserialization for all structured messages
            BOOST_CHECK(!CustomMetadataParse(1000, consensus, {}, msg).ok);
        }
    }

    // 2. IsMempooledCustomTxCreate
    CTxMemPool pool;
    const auto addToPool = [&](const CMutableTransaction& mtx) {
        const CTransactionRef txRef = MakeTransactionRef(mtx);
        LockPoints lp;
        CTxMemPoolEntry entry(txRef, 0, 0, 1, false, 1, lp);
        LOCK(pool.cs);
        pool.addUnchecked(entry);
        return txRef->GetHash();
    };

    // Missing txid -> false
    BOOST_CHECK(!IsMempooledCustomTxCreate(pool, NextCheckTx(), 100));

    // CreateMasternode -> true
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(0, BuildDfTxRawScript(CustomTxType::CreateMasternode, {0x01}));
        const uint256 txid = addToPool(mtx);
        BOOST_CHECK(IsMempooledCustomTxCreate(pool, txid, 100));
    }

    // CreateToken -> true
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(0, BuildDfTxRawScript(CustomTxType::CreateToken, {0x01}));
        const uint256 txid = addToPool(mtx);
        BOOST_CHECK(IsMempooledCustomTxCreate(pool, txid, 100));
    }

    // AccountToAccount -> false
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(0, BuildDfTxRawScript(CustomTxType::AccountToAccount, {0x01}));
        const uint256 txid = addToPool(mtx);
        BOOST_CHECK(!IsMempooledCustomTxCreate(pool, txid, 100));
    }

    // UpdateTokenAny with newCollateralAddress -> true; without -> false; malformed -> false
    {
        CUpdateTokenMessage updWithColl;
        updWithColl.tokenTx = NextCheckTx();
        updWithColl.newCollateralAddress = true;
        CMutableTransaction mtx1;
        mtx1.vout.emplace_back(0, BuildDfTxScript(CustomTxType::UpdateTokenAny, updWithColl));
        BOOST_CHECK(IsMempooledCustomTxCreate(pool, addToPool(mtx1), consensus.DF22MetachainHeight + 10));

        CUpdateTokenMessage updNoColl;
        updNoColl.tokenTx = NextCheckTx();
        updNoColl.newCollateralAddress = false;
        CMutableTransaction mtx2;
        mtx2.vout.emplace_back(0, BuildDfTxScript(CustomTxType::UpdateTokenAny, updNoColl));
        BOOST_CHECK(!IsMempooledCustomTxCreate(pool, addToPool(mtx2), consensus.DF22MetachainHeight + 10));

        CMutableTransaction mtxBad;
        mtxBad.vout.emplace_back(0, BuildDfTxRawScript(CustomTxType::UpdateTokenAny, {0x01}));
        BOOST_CHECK(!IsMempooledCustomTxCreate(pool, addToPool(mtxBad), consensus.DF22MetachainHeight + 10));
    }

    // 3. ShouldReturnNonFatalError: returns false for regular tx at height 0
    {
        CMutableTransaction mtx;
        mtx.vout.emplace_back(COIN, MakeCheckScript(0x64));
        const CTransaction tx(mtx);
        BOOST_CHECK(!ShouldReturnNonFatalError(tx, 0));
    }
}

BOOST_AUTO_TEST_CASE(mn_checks_anchor_reward_full_paths) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF1AMKHeight = 100;
    consensus.DF6DakotaHeight = 500;
    consensus.DF22MetachainHeight = 1000;

    CKey signerKey;
    signerKey.MakeNewKey(true);
    const CKeyID signerId = signerKey.GetPubKey().GetID();
    const CAnchorData::CTeam team{signerId};
    const CScript rewardScript = GetScriptForDestination(PKHash(signerId));

    // 1. ApplyAnchorRewardTx pre-AMK (height 50)
    {
        CAnchorFinalizationMessage finMsg;
        finMsg.btcTxHash = NextCheckTx();
        finMsg.anchorHeight = 100;
        finMsg.prevAnchorHeight = 40;
        finMsg.rewardKeyID = signerId;
        finMsg.rewardKeyType = PKHashType;
        finMsg.currentTeam = team;
        finMsg.nextTeam = mnview.CalcNextTeam(50, uint256());

        std::vector<unsigned char> sig;
        BOOST_REQUIRE(signerKey.SignCompact(finMsg.GetSignHash(), sig));
        finMsg.sigs.push_back(sig);

        mnview.SetTeam(team);

        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << finMsg;
        const std::vector<unsigned char> meta(ss.begin(), ss.end());

        const CAmount maxSub = GetAnchorSubsidy(100, 40, consensus);

        // Overpaying fails
        CMutableTransaction overpayMtx;
        overpayMtx.vout.emplace_back(0, CScript() << OP_RETURN);
        overpayMtx.vout.emplace_back(maxSub + 1, rewardScript);
        auto resOver = ApplyAnchorRewardTx(mnview, CTransaction(overpayMtx), 50, uint256(), meta, consensus);
        BOOST_CHECK(!resOver.ok);
        BOOST_CHECK(resOver.msg.find("pays too much") != std::string::npos);

        // Wrong destination fails
        CMutableTransaction wrongDestMtx;
        wrongDestMtx.vout.emplace_back(0, CScript() << OP_RETURN);
        wrongDestMtx.vout.emplace_back(maxSub, MakeCheckScript(0x71));
        auto resDest = ApplyAnchorRewardTx(mnview, CTransaction(wrongDestMtx), 50, uint256(), meta, consensus);
        BOOST_CHECK(!resDest.ok);
        BOOST_CHECK(resDest.msg.find("destination") != std::string::npos);

        // Valid pre-AMK succeeds and updates FoundationsDebt
        CMutableTransaction okMtx;
        okMtx.vout.emplace_back(0, CScript() << OP_RETURN);
        okMtx.vout.emplace_back(maxSub, rewardScript);
        const CAmount prevDebt = mnview.GetFoundationsDebt();
        auto resOk = ApplyAnchorRewardTx(mnview, CTransaction(okMtx), 50, uint256(), meta, consensus);
        BOOST_REQUIRE_MESSAGE(resOk.ok, resOk.msg);
        BOOST_CHECK(*resOk.val == finMsg.btcTxHash);
        BOOST_CHECK_EQUAL(mnview.GetFoundationsDebt(), prevDebt + maxSub);
    }

    // 2. ApplyAnchorRewardTx post-AMK (height 200 < DF6)
    {
        CAnchorFinalizationMessage finMsg;
        finMsg.btcTxHash = NextCheckTx();
        finMsg.anchorHeight = 150;
        finMsg.prevAnchorHeight = 100;
        finMsg.rewardKeyID = signerId;
        finMsg.rewardKeyType = PKHashType;
        finMsg.currentTeam = team;
        finMsg.nextTeam = mnview.CalcNextTeam(200, uint256());

        std::vector<unsigned char> sig;
        BOOST_REQUIRE(signerKey.SignCompact(finMsg.GetSignHash(), sig));
        finMsg.sigs.push_back(sig);

        mnview.SetTeam(team);
        mnview.SetCommunityBalance(CommunityAccountType::AnchorReward, 25 * COIN);

        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << finMsg;
        const std::vector<unsigned char> meta(ss.begin(), ss.end());

        // Wrong token fails
        CMutableTransaction wrongTokMtx;
        wrongTokMtx.vout.emplace_back(0, CScript() << OP_RETURN);
        wrongTokMtx.vout.emplace_back(25 * COIN, rewardScript, DCT_ID{1});
        auto resTok = ApplyAnchorRewardTx(mnview, CTransaction(wrongTokMtx), 200, uint256(), meta, consensus);
        BOOST_CHECK(!resTok.ok);
        BOOST_CHECK(resTok.msg.find("Defi coins") != std::string::npos);

        // Wrong amount fails
        CMutableTransaction wrongAmtMtx;
        wrongAmtMtx.vout.emplace_back(0, CScript() << OP_RETURN);
        wrongAmtMtx.vout.emplace_back(10 * COIN, rewardScript);
        auto resAmt = ApplyAnchorRewardTx(mnview, CTransaction(wrongAmtMtx), 200, uint256(), meta, consensus);
        BOOST_CHECK(!resAmt.ok);
        BOOST_CHECK(resAmt.msg.find("wrong amount") != std::string::npos);

        // Wrong currentTeam fails
        mnview.SetTeam({});
        CMutableTransaction okMtx;
        okMtx.vout.emplace_back(0, CScript() << OP_RETURN);
        okMtx.vout.emplace_back(25 * COIN, rewardScript);
        auto resCurTeam = ApplyAnchorRewardTx(mnview, CTransaction(okMtx), 200, uint256(), meta, consensus);
        BOOST_CHECK(!resCurTeam.ok);
        BOOST_CHECK(resCurTeam.msg.find("current team") != std::string::npos);

        // Valid post-AMK succeeds and resets AnchorReward balance
        mnview.SetTeam(team);
        auto resOk = ApplyAnchorRewardTx(mnview, CTransaction(okMtx), 200, uint256(), meta, consensus);
        BOOST_REQUIRE_MESSAGE(resOk.ok, resOk.msg);
        BOOST_CHECK_EQUAL(mnview.GetCommunityBalance(CommunityAccountType::AnchorReward), 0);
    }

    // 3. ApplyAnchorRewardTxPlus (height >= DF6): chain mismatch, amount mismatch, dest mismatch, and valid paths
    {
        const int teamInterval = Params().GetConsensus().mn.anchoringTeamChange;
        const int confirmTeamHeight = ((Params().GetConsensus().DF6DakotaHeight / teamInterval) + 1) * teamInterval;
        const int rewardHeight = confirmTeamHeight + 1;
        consensus.DF6DakotaHeight = confirmTeamHeight;
        consensus.DF22MetachainHeight = rewardHeight + 100;

        pcustomcsview->SetAnchorTeams(team, team, confirmTeamHeight);
        mnview.SetAnchorTeams(team, team, confirmTeamHeight);
        mnview.SetCommunityBalance(CommunityAccountType::AnchorReward, 12 * COIN);

        const auto makeSignedPlus = [&](uint32_t anchorH, const uint256& blockHash) {
            CAnchorFinalizationMessagePlus fm;
            fm.btcTxHash = NextCheckTx();
            fm.anchorHeight = anchorH;
            fm.prevAnchorHeight = 0;
            fm.rewardKeyID = signerId;
            fm.rewardKeyType = PKHashType;
            fm.dfiBlockHash = blockHash;
            fm.btcTxHeight = 700000;
            std::vector<unsigned char> sig;
            BOOST_REQUIRE(signerKey.SignCompact(fm.GetSignHash(), sig));
            fm.sigs.push_back(sig);
            CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
            ss << fm;
            return std::make_pair(fm, std::vector<unsigned char>(ss.begin(), ss.end()));
        };

        CMutableTransaction okMtx;
        okMtx.vout.emplace_back(0, CScript() << OP_RETURN);
        okMtx.vout.emplace_back(12 * COIN, rewardScript);

        // anchorHeight beyond active chain tip fails
        {
            auto [fm, meta] = makeSignedPlus(static_cast<uint32_t>(::ChainActive().Height() + 50), uint256S("01"));
            auto res = ApplyAnchorRewardTxPlus(mnview, CTransaction(okMtx), rewardHeight, meta, consensus);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("does not contain block height") != std::string::npos);
        }

        // dfiBlockHash mismatch at height 0 fails
        {
            auto [fm, meta] = makeSignedPlus(0, uint256S("deadbeef"));
            auto res = ApplyAnchorRewardTxPlus(mnview, CTransaction(okMtx), rewardHeight, meta, consensus);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("blockchain mismatch") != std::string::npos);
        }

        // Valid height 0 & genesis hash, wrong amount fails
        const uint256 genesisHash = ::ChainActive()[0]->GetBlockHash();
        {
            auto [fm, meta] = makeSignedPlus(0, genesisHash);
            CMutableTransaction badAmtMtx;
            badAmtMtx.vout.emplace_back(0, CScript() << OP_RETURN);
            badAmtMtx.vout.emplace_back(5 * COIN, rewardScript);
            auto res = ApplyAnchorRewardTxPlus(mnview, CTransaction(badAmtMtx), rewardHeight, meta, consensus);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("wrong amount") != std::string::npos);
        }

        // Valid height 0 & genesis hash, wrong destination fails
        {
            auto [fm, meta] = makeSignedPlus(0, genesisHash);
            CMutableTransaction badDestMtx;
            badDestMtx.vout.emplace_back(0, CScript() << OP_RETURN);
            badDestMtx.vout.emplace_back(12 * COIN, MakeCheckScript(0x72));
            auto res = ApplyAnchorRewardTxPlus(mnview, CTransaction(badDestMtx), rewardHeight, meta, consensus);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("destination") != std::string::npos);
        }

        // Valid ApplyAnchorRewardTxPlus succeeds, resets AnchorReward and records reward
        {
            auto [fm, meta] = makeSignedPlus(0, genesisHash);
            const CTransaction okTx(okMtx);
            auto res = ApplyAnchorRewardTxPlus(mnview, okTx, rewardHeight, meta, consensus);
            BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
            BOOST_CHECK(*res.val == fm.btcTxHash);
            BOOST_CHECK_EQUAL(mnview.GetCommunityBalance(CommunityAccountType::AnchorReward), 0);
            BOOST_CHECK(mnview.GetRewardForAnchor(fm.btcTxHash).has_value());
        }
    }
}

BOOST_AUTO_TEST_CASE(mn_checks_pool_swap_paths_execute_and_swap_to_dfi_dusd) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF11FortCanningHeight = 100;
    consensus.DF14FortCanningHillHeight = 200;
    consensus.DF20GrandCentralHeight = 300;

    const CScript alice = MakeCheckScript(0x81);
    const CScript bob = MakeCheckScript(0x82);

    const DCT_ID dfiId{0};
    const DCT_ID dusdId = CreateCheckToken(mnview, "DUSD");
    const DCT_ID btcId = CreateCheckToken(mnview, "BTC");
    const DCT_ID ethId = CreateCheckToken(mnview, "ETH");
    const DCT_ID orphanId = CreateCheckToken(mnview, "ORPH");

    const auto makePool = [&](DCT_ID tokA, DCT_ID tokB, const std::string& sym, CAmount resA, CAmount resB) {
        const DCT_ID poolTokId = CreateCheckToken(mnview, sym);
        CPoolPair pool;
        pool.idTokenA = tokA;
        pool.idTokenB = tokB;
        pool.commission = 200000;  // 0.2%
        pool.ownerAddress = alice;
        pool.status = true;
        pool.creationTx = NextCheckTx();
        pool.creationHeight = 1;
        BOOST_REQUIRE(mnview.SetPoolPair(poolTokId, 1, pool).ok);
        pool.reserveA = resA;
        pool.reserveB = resB;
        pool.totalLiquidity = 1000 * COIN;
        BOOST_REQUIRE(mnview.SetPoolPair(poolTokId, 1, pool).ok);
        return poolTokId;
    };

    const DCT_ID poolDfiDusd = makePool(dfiId, dusdId, "DFI-DUSD", 10000 * COIN, 10000 * COIN);
    const DCT_ID poolDusdBtc = makePool(dusdId, btcId, "DUSD-BTC", 10000 * COIN, 10000 * COIN);
    const DCT_ID poolBtcEth = makePool(btcId, ethId, "BTC-ETH", 10000 * COIN, 10000 * COIN);

    // 1. CalculatePoolPaths: orphan -> empty; direct 1-hop; 2-hop common pair; 3-hop bridge
    {
        CPoolSwapMessage msg;
        msg.from = alice;
        msg.to = bob;
        msg.amountFrom = 10 * COIN;
        msg.maxPrice = PoolPrice::getMaxValid();

        msg.idTokenFrom = dfiId;
        msg.idTokenTo = orphanId;
        BOOST_CHECK(CPoolSwap(msg, 400).CalculatePoolPaths(mnview).empty());

        msg.idTokenTo = dusdId;
        auto directPaths = CPoolSwap(msg, 400).CalculatePoolPaths(mnview);
        BOOST_CHECK(std::find(directPaths.begin(), directPaths.end(), std::vector<DCT_ID>{poolDfiDusd}) !=
                    directPaths.end());

        msg.idTokenTo = btcId;
        auto twoHop = CPoolSwap(msg, 400).CalculatePoolPaths(mnview);
        BOOST_CHECK(std::find(twoHop.begin(), twoHop.end(), std::vector<DCT_ID>{poolDfiDusd, poolDusdBtc}) !=
                    twoHop.end());

        msg.idTokenTo = ethId;
        auto threeHop = CPoolSwap(msg, 400).CalculatePoolPaths(mnview);
        BOOST_CHECK(std::find(threeHop.begin(),
                              threeHop.end(),
                              std::vector<DCT_ID>{poolDfiDusd, poolDusdBtc, poolBtcEth}) != threeHop.end());
    }

    // 2. ExecuteSwap error branches & testOnly / real execution with DEX fees & stats
    {
        CPoolSwapMessage msg;
        msg.from = alice;
        msg.to = bob;
        msg.idTokenFrom = dfiId;
        msg.idTokenTo = btcId;
        msg.amountFrom = 0;
        msg.maxPrice = PoolPrice::getMaxValid();

        // amountFrom <= 0
        BOOST_CHECK(!CPoolSwap(msg, 400).ExecuteSwap(mnview, {poolDfiDusd, poolDusdBtc}, consensus).ok);

        // Too many pool IDs (> MAX_POOL_SWAPS) post-DF14
        msg.amountFrom = 10 * COIN;
        std::vector<DCT_ID> tooMany(MAX_POOL_SWAPS + 1, poolDfiDusd);
        BOOST_CHECK(!CPoolSwap(msg, 400).ExecuteSwap(mnview, tooMany, consensus).ok);

        // Missing pool ID
        BOOST_CHECK(!CPoolSwap(msg, 400).ExecuteSwap(mnview, {DCT_ID{9999}}, consensus).ok);

        // Final swap pool does not contain idTokenTo
        BOOST_CHECK(!CPoolSwap(msg, 400).ExecuteSwap(mnview, {poolDfiDusd}, consensus).ok);

        // Locked token blocks swap
        auto attrs = mnview.GetAttributes();
        const CDataStructureV0 lockDusd{AttributeTypes::Locks, ParamIDs::TokenID, dusdId.v};
        attrs->SetValue(lockDusd, true);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
        BOOST_CHECK(!CPoolSwap(msg, 400).ExecuteSwap(mnview, {poolDfiDusd, poolDusdBtc}, consensus).ok);
        attrs->SetValue(lockDusd, false);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

        // testOnly=true succeeds without requiring alice balance
        CPoolSwap testSwap(msg, 400);
        auto resTest = testSwap.ExecuteSwap(mnview, {poolDfiDusd, poolDusdBtc}, consensus, /*testOnly=*/true);
        BOOST_REQUIRE_MESSAGE(resTest.ok, resTest.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(bob, btcId).nValue, 0);

        // maxPrice violated post-DF11
        CPoolSwapMessage tightMsg = msg;
        tightMsg.maxPrice = PoolPrice{0, 1};
        BOOST_CHECK(!CPoolSwap(tightMsg, 400).ExecuteSwap(mnview, {poolDfiDusd, poolDusdBtc}, consensus, true).ok);

        // CalculateSwaps picks the best valid 2-hop path
        CPoolSwap calcSwap(msg, 400);
        auto bestPath = calcSwap.CalculateSwaps(mnview, consensus, true);
        BOOST_REQUIRE_EQUAL(bestPath.size(), 2u);

        // Real 2-hop swap with DEX stats enabled and DEX in/out fees
        BOOST_REQUIRE(mnview.AddBalance(alice, {dfiId, 100 * COIN}).ok);
        BOOST_REQUIRE(mnview.SetDexFeePct(poolDfiDusd, dfiId, 1000000).ok);
        BOOST_REQUIRE(mnview.SetDexFeePct(poolDusdBtc, btcId, 1000000).ok);
        mnview.SetDexStatsEnabled(true);

        CPoolSwap realSwap(msg, 400);
        auto resReal = realSwap.ExecuteSwap(mnview, {poolDfiDusd, poolDusdBtc}, consensus, /*testOnly=*/false);
        BOOST_REQUIRE_MESSAGE(resReal.ok, resReal.msg);
        BOOST_CHECK_GT(mnview.GetBalance(bob, btcId).nValue, 0);
        BOOST_CHECK_GT(mnview.GetBalance(consensus.burnAddress, dfiId).nValue, 0);
        BOOST_CHECK_GT(mnview.GetBalance(consensus.burnAddress, btcId).nValue, 0);
    }

    // 3. SwapToDFIorDUSD: unknown token, DUSD direct burn, DUSD->DFI swap, BTC->DUSD direct burn, BTC->DUSD->DFI
    {
        // Unknown token
        BOOST_CHECK(!SwapToDFIorDUSD(mnview, DCT_ID{8888}, COIN, alice, consensus.burnAddress, 400, consensus).ok);

        // Enable DUSDInterestBurn
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206A, DFIPKeys::DUSDInterestBurn}, true);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

        // DUSD direct burn (to == burnAddress && !forceLoanSwap)
        BOOST_REQUIRE(mnview.AddBalance(alice, {dusdId, 20 * COIN}).ok);
        const CAmount burnDusdBefore = mnview.GetBalance(consensus.burnAddress, dusdId).nValue;
        auto resDirectDusd = SwapToDFIorDUSD(mnview, dusdId, 5 * COIN, alice, consensus.burnAddress, 400, consensus, false);
        BOOST_REQUIRE_MESSAGE(resDirectDusd.ok, resDirectDusd.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(consensus.burnAddress, dusdId).nValue, burnDusdBefore + 5 * COIN);

        // DUSD swap to DFI when forceLoanSwap=true
        const CAmount burnDfiBefore = mnview.GetBalance(consensus.burnAddress, dfiId).nValue;
        auto resForceDusd = SwapToDFIorDUSD(mnview, dusdId, 5 * COIN, alice, consensus.burnAddress, 400, consensus, true);
        BOOST_REQUIRE_MESSAGE(resForceDusd.ok, resForceDusd.msg);
        BOOST_CHECK_GT(mnview.GetBalance(consensus.burnAddress, dfiId).nValue, burnDfiBefore);

        // BTC -> DUSD direct burn (DUSDInterestBurn=true, !forceLoanSwap)
        BOOST_REQUIRE(mnview.AddBalance(alice, {btcId, 20 * COIN}).ok);
        const CAmount burnDusdBeforeBtc = mnview.GetBalance(consensus.burnAddress, dusdId).nValue;
        auto resBtcToDusd = SwapToDFIorDUSD(mnview, btcId, 5 * COIN, alice, consensus.burnAddress, 400, consensus, false);
        BOOST_REQUIRE_MESSAGE(resBtcToDusd.ok, resBtcToDusd.msg);
        BOOST_CHECK_GT(mnview.GetBalance(consensus.burnAddress, dusdId).nValue, burnDusdBeforeBtc);

        // BTC -> DUSD -> DFI (forceLoanSwap=true)
        const CAmount burnDfiBeforeBtc = mnview.GetBalance(consensus.burnAddress, dfiId).nValue;
        auto resBtcToDfi = SwapToDFIorDUSD(mnview, btcId, 5 * COIN, alice, consensus.burnAddress, 400, consensus, true);
        BOOST_REQUIRE_MESSAGE(resBtcToDfi.ok, resBtcToDfi.msg);
        BOOST_CHECK_GT(mnview.GetBalance(consensus.burnAddress, dfiId).nValue, burnDfiBeforeBtc);

        // Missing token-DUSD pool (ETH has no ETH-DUSD pool)
        BOOST_CHECK(!SwapToDFIorDUSD(mnview, ethId, COIN, alice, consensus.burnAddress, 400, consensus).ok);
    }
}

BOOST_AUTO_TEST_CASE(mn_checks_apply_custom_tx_pre_post_df22_opreturn_guard) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF22MetachainHeight = 1000;

    // Populate ATTRIBUTES with 500 keys + a tight CoreOPReturn limit (20 bytes)
    auto attrs = mnview.GetAttributes();
    for (uint32_t id = 1; id <= 500; ++id) {
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, id, TokenKeys::LoanMintingInterest},
                        CAmount{static_cast<int64_t>(id) * 1000});
    }
    attrs->SetValue(CDataStructureV0{AttributeTypes::Rules, RulesIDs::TXRules, RulesKeys::CoreOPReturn}, uint64_t{20});
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

    // Plain UTXO tx (CustomTxType::None) with a 100-byte OP_RETURN payload (exceeds 20-byte limit)
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    CMutableTransaction mtx;
    mtx.vin.emplace_back(COutPoint(NextCheckTx(), 0));
    mtx.vout.emplace_back(0, CScript() << OP_RETURN << std::vector<unsigned char>(100, 0x42));
    mtx.vout.emplace_back(COIN, MakeCheckScript(0x77));
    const CTransaction oversizedTx(mtx);

    // Below DF22MetachainHeight: OP_RETURN limits are not enforced and lookup is skipped
    {
        BlockContext blockCtx{999, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, oversizedTx, blockCtx};
        const auto res = ApplyCustomTx(blockCtx, txCtx);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
    }

    // At DF22MetachainHeight: OP_RETURN limits are enforced identically
    {
        BlockContext blockCtx{1000, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, oversizedTx, blockCtx};
        const auto res = ApplyCustomTx(blockCtx, txCtx);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.code, CustomTxErrCodes::Fatal);
        BOOST_CHECK(res.msg.find("OP_RETURN size check: vout[0] Core failure") != std::string::npos);
    }

    // Plain UTXO tx within limit passes at DF22MetachainHeight
    CMutableTransaction smallMtx;
    smallMtx.vin.emplace_back(COutPoint(NextCheckTx(), 0));
    smallMtx.vout.emplace_back(COIN, MakeCheckScript(0x78));
    const CTransaction plainTx(smallMtx);
    {
        BlockContext blockCtx{1000, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, plainTx, blockCtx};
        const auto res = ApplyCustomTx(blockCtx, txCtx);
        BOOST_CHECK_MESSAGE(res.ok, res.msg);
    }

    // Microbenchmark: ApplyCustomTx on plain UTXO tx pre-DF22 vs post-DF22 (cached)
    constexpr int kIters = 10000;
    const int64_t tPre = GetTimeMicros();
    for (int i = 0; i < kIters; ++i) {
        BlockContext blockCtx{999, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, plainTx, blockCtx};
        BOOST_REQUIRE(ApplyCustomTx(blockCtx, txCtx).ok);
    }
    const int64_t preDf22Us = GetTimeMicros() - tPre;

    const int64_t tPost = GetTimeMicros();
    for (int i = 0; i < kIters; ++i) {
        BlockContext blockCtx{1000, 10000, consensus, &mnview, /*enabled=*/false};
        TransactionContext txCtx{coins, plainTx, blockCtx};
        BOOST_REQUIRE(ApplyCustomTx(blockCtx, txCtx).ok);
    }
    const int64_t postDf22Us = GetTimeMicros() - tPost;

    BOOST_TEST_MESSAGE("ApplyCustomTx plain-UTXO microbenchmark (" << kIters << " iters, 500-key ATTRIBUTES): pre_df22="
                       << preDf22Us << "us, post_df22_cached=" << postDf22Us << "us");
}

BOOST_AUTO_TEST_SUITE_END()
