// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <dfi/accounts.h>
#include <dfi/consensus/smartcontracts.h>
#include <dfi/consensus/tokenlock.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/loan.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/oracles.h>
#include <dfi/poolpairs.h>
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

    uint256 NextSTTestTx() {
        static int counter = 32000;
        std::stringstream ss;
        ss << std::hex << counter++;
        return uint256S(ss.str());
    }

    CScript MakeSTKeyScript(unsigned char seed) {
        CKey key;
        std::vector<unsigned char> secret(32, seed);
        key.Set(secret.begin(), secret.end(), true);
        return GetScriptForDestination(PKHash(key.GetPubKey()));
    }

    CScript GetSTFoundationScript() {
        const auto &members = Params().GetConsensus().foundationMembers;
        BOOST_REQUIRE(!members.empty());
        return *members.begin();
    }

    CTransaction MakeSTAuthTx(CCoinsViewCache &coins, const CScript &authScript, const uint256 &prevHash) {
        COutPoint out(prevHash, 0);
        coins.AddCoin(out, Coin(CTxOut(COIN, authScript, DCT_ID{0}), 1, false), false);
        CMutableTransaction mtx;
        mtx.vin.emplace_back(out);
        mtx.vout.emplace_back(0, CScript() << OP_RETURN);
        return CTransaction(mtx);
    }

    Consensus::Params MakeSTConsensus() {
        Consensus::Params consensus = Params().GetConsensus();
        consensus.DF16FortCanningCrunchHeight = 30;
        consensus.DF22MetachainHeight = 60;
        consensus.DF23Height = 65;
        consensus.DF24Height = 70;
        consensus.DF25Height = 100;
        return consensus;
    }

    DCT_ID CreateSTToken(CCustomCSView &mnview,
                         const Consensus::Params &consensus,
                         const std::string &symbol,
                         const std::string &name,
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
        tok.name = name;
        tok.creationTx = NextSTTestTx();
        BlockContext ctx{50, 10000, consensus, &mnview};
        auto res = mnview.CreateToken(tok, ctx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        if (isLoan) {
            CLoanSetLoanTokenImplementation lt;
            lt.symbol = tok.symbol;
            lt.name = tok.name;
            lt.fixedIntervalPriceId = {symbol, "USD"};
            lt.mintable = true;
            lt.interest = 0;
            lt.creationTx = tok.creationTx;
            lt.creationHeight = 50;
            BOOST_REQUIRE(mnview.SetLoanToken(lt, *res.val).ok);
        }
        return *res.val;
    }

    void SetupSTPrices(CCustomCSView &mnview,
                       const std::vector<std::pair<std::string, CAmount>> &usdPrices,
                       uint64_t timestamp) {
        for (unsigned char seed : {0x91, 0x92}) {
            COracle oracle;
            oracle.weightage = 10;
            oracle.oracleAddress = MakeSTKeyScript(seed);
            for (const auto &[sym, price] : usdPrices) {
                oracle.availablePairs.insert({sym, "USD"});
                oracle.tokenPrices[sym]["USD"] = {price, static_cast<int64_t>(timestamp)};
            }
            BOOST_REQUIRE(mnview.AppointOracle(NextSTTestTx(), oracle).ok);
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

}  // namespace

BOOST_FIXTURE_TEST_SUITE(smartcontracts_tokenlock_consensus_tests, TestingSetup)

// ---------------------------------------------------------------------------
// CTokenLockConsensus tests
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(tokenlock_release_validation_partial_full_and_df25) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeSTConsensus();
    const CScript foundation = GetSTFoundationScript();
    const CScript user1 = MakeSTKeyScript(0x51);
    const CScript user2 = MakeSTKeyScript(0x52);
    const CScript lockContract = consensus.smartContracts.at(SMART_CONTRACT_TOKENLOCK);

    const CTransaction fndTx = MakeSTAuthTx(coins, foundation, NextSTTestTx());
    const CTransaction nonFndTx = MakeSTAuthTx(coins, user1, NextSTTestTx());

    const DCT_ID tokId = CreateSTToken(mnview, consensus, "LOCKT", "Lock Token", true, false);
    const CDataStructureV0 ratioKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::TokenLockRatio};

    // Seed locked balances for two users and fund the tokenlock contract
    {
        CTokenLockUserValue v1;
        v1.balances[tokId] = 100 * COIN;
        v1.balances[DCT_ID{0}] = 40 * COIN;
        BOOST_REQUIRE(mnview.StoreTokenLockUserValues({user1}, v1).ok);

        CTokenLockUserValue v2;
        v2.balances[tokId] = 200 * COIN;
        BOOST_REQUIRE(mnview.StoreTokenLockUserValues({user2}, v2).ok);

        BOOST_REQUIRE(mnview.AddBalance(lockContract, {tokId, 300 * COIN}).ok);
        BOOST_REQUIRE(mnview.AddBalance(lockContract, {DCT_ID{0}, 40 * COIN}).ok);

        auto attrs = mnview.GetAttributes();
        attrs->SetValue(ratioKey, COIN);  // 1.0 locked ratio
        mnview.SetVariable(*attrs);
    }

    // 1. Reject without foundation auth
    {
        BlockContext blockCtx{80, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, nonFndTx, blockCtx, 1};
        CReleaseLockMessage msg{COIN / 2};
        auto res = CTokenLockConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("tx not from foundation member") != std::string::npos);
    }

    // 2. Reject releasePart == 0
    {
        BlockContext blockCtx{80, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, fndTx, blockCtx, 1};
        CReleaseLockMessage msg{0};
        auto res = CTokenLockConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("release ratio can not be 0") != std::string::npos);
    }

    // 3. Reject releasePart > currentRatio
    {
        BlockContext blockCtx{80, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, fndTx, blockCtx, 1};
        CReleaseLockMessage msg{COIN + 1};
        auto res = CTokenLockConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("can't release more than locked") != std::string::npos);
    }

    // 4. Partial release (25% = 0.25 * COIN out of 1.0 * COIN)
    {
        BlockContext blockCtx{80, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, fndTx, blockCtx, 1};
        CReleaseLockMessage msg{COIN / 4};
        auto res = CTokenLockConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        BOOST_CHECK_EQUAL(mnview.GetBalance(user1, tokId).nValue, 25 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(user1, DCT_ID{0}).nValue, 10 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(user2, tokId).nValue, 50 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(lockContract, tokId).nValue, 225 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(lockContract, DCT_ID{0}).nValue, 30 * COIN);

        auto attrs = mnview.GetAttributes();
        BOOST_CHECK_EQUAL(attrs->GetValue(ratioKey, CAmount{}), 3 * COIN / 4);
    }

    // 5. Full release of remaining 0.75 * COIN: deletes user entries and zeroes contract/ratio
    {
        BlockContext blockCtx{85, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, fndTx, blockCtx, 2};
        CReleaseLockMessage msg{3 * COIN / 4};
        auto res = CTokenLockConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        BOOST_CHECK_EQUAL(mnview.GetBalance(user1, tokId).nValue, 100 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(user1, DCT_ID{0}).nValue, 40 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(user2, tokId).nValue, 200 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(lockContract, tokId).nValue, 0);
        BOOST_CHECK_EQUAL(mnview.GetBalance(lockContract, DCT_ID{0}).nValue, 0);

        auto attrs = mnview.GetAttributes();
        BOOST_CHECK_EQUAL(attrs->GetValue(ratioKey, CAmount{-1}), 0);

        int remainingLocks = 0;
        mnview.ForEachTokenLockUserValues([&](const auto &, const auto &) {
            ++remainingLocks;
            return true;
        });
        BOOST_CHECK_EQUAL(remainingLocks, 0);
    }

    // 6. DF25 guard: underfunded contract fails at DF25Height (height >= 100)
    {
        CTokenLockUserValue v;
        v.balances[tokId] = 50 * COIN;
        BOOST_REQUIRE(mnview.StoreTokenLockUserValues({user1}, v).ok);
        // Deliberately do NOT fund lockContract with 50 COIN
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(ratioKey, COIN);
        mnview.SetVariable(*attrs);

        BlockContext blockCtx{100, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, fndTx, blockCtx, 1};
        CReleaseLockMessage msg{COIN};
        auto res = CTokenLockConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 7. DF25 guard: recipient AddBalance overflow fails at DF25Height
    {
        const CScript overflowUser = MakeSTKeyScript(0x53);
        BOOST_REQUIRE(mnview.AddBalance(overflowUser, {tokId, std::numeric_limits<CAmount>::max()}).ok);
        CTokenLockUserValue v;
        v.balances[tokId] = 10 * COIN;
        BOOST_REQUIRE(mnview.StoreTokenLockUserValues({overflowUser}, v).ok);
        BOOST_REQUIRE(mnview.AddBalance(lockContract, {tokId, 100 * COIN}).ok);

        auto attrs = mnview.GetAttributes();
        attrs->SetValue(ratioKey, COIN);
        mnview.SetVariable(*attrs);

        BlockContext blockCtx{100, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, fndTx, blockCtx, 2};
        CReleaseLockMessage msg{COIN};
        auto res = CTokenLockConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
    }

    // 8. DF25 guard: negative releasePart rejected at DF25Height without mutating ratio/balances; allowed pre-DF25
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(ratioKey, COIN);
        mnview.SetVariable(*attrs);

        for (const CAmount negRelease : {CAmount{-1}, CAmount{-COIN / 4}}) {
            BlockContext postBlockCtx{static_cast<uint32_t>(consensus.DF25Height), 10000, consensus, &mnview};
            TransactionContext postTxCtx{coins, fndTx, postBlockCtx, 3};
            CReleaseLockMessage msg{negRelease};
            auto res = CTokenLockConsensus{postBlockCtx, postTxCtx}(msg);
            BOOST_CHECK(!res.ok);
            BOOST_CHECK(res.msg.find("release ratio cannot be negative") != std::string::npos);
            BOOST_CHECK_EQUAL(mnview.GetAttributes()->GetValue(ratioKey, CAmount{}), COIN);
        }

        // Pre-DF25 (DF25Height - 1): negative releasePart is not rejected by the new DF25 check.
        {
            CCustomCSView preView(mnview);
            BlockContext preBlockCtx{static_cast<uint32_t>(consensus.DF25Height - 1), 10000, consensus, &preView};
            TransactionContext preTxCtx{coins, fndTx, preBlockCtx, 3};
            CReleaseLockMessage msg{-COIN / 4};
            auto res = CTokenLockConsensus{preBlockCtx, preTxCtx}(msg);
            BOOST_CHECK(res.msg.find("release ratio cannot be negative") == std::string::npos);
        }
    }
}

// ---------------------------------------------------------------------------
// CSmartContractsConsensus — DFIP2201 tests
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(smartcontracts_dfip2201_validation_and_swap) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeSTConsensus();
    const CScript user = MakeSTKeyScript(0x61);
    const CScript other = MakeSTKeyScript(0x62);
    const CTransaction userTx = MakeSTAuthTx(coins, user, NextSTTestTx());
    const CTransaction otherTx = MakeSTAuthTx(coins, other, NextSTTestTx());

    const DCT_ID btcId = CreateSTToken(mnview, consensus, "BTC", "Bitcoin", true, false);
    const DCT_ID ethId = CreateSTToken(mnview, consensus, "ETH", "Ethereum", true, false);
    const CScript contractAddr = consensus.smartContracts.begin()->second;

    const uint32_t h = 75;  // >= DF22MetachainHeight (60)
    BlockContext blockCtx{h, 10000, consensus, &mnview};

    // 1. Empty accounts rejected
    {
        TransactionContext txCtx{coins, userTx, blockCtx, 1};
        CSmartContractMessage msg;
        msg.name = SMART_CONTRACT_DFIP_2201;
        auto res = CSmartContractsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Contract account parameters missing") != std::string::npos);
    }

    // 2. Unknown contract name rejected
    {
        TransactionContext txCtx{coins, userTx, blockCtx, 1};
        CSmartContractMessage msg;
        msg.name = "UNKNOWN_CONTRACT";
        msg.accounts[user].balances[btcId] = COIN;
        auto res = CSmartContractsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Specified smart contract not found") != std::string::npos);
    }

    // 3. DFIP2201 inactive rejected
    {
        TransactionContext txCtx{coins, userTx, blockCtx, 1};
        CSmartContractMessage msg;
        msg.name = SMART_CONTRACT_DFIP_2201;
        msg.accounts[user].balances[btcId] = COIN;
        auto res = CSmartContractsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("DFIP2201 smart contract is not enabled") != std::string::npos);
    }

    // Enable DFIP2201 with minSwap = 1 COIN, premium = 5% (0.05 COIN)
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2201, DFIPKeys::Active}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2201, DFIPKeys::MinSwap}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2201, DFIPKeys::Premium},
                        CAmount{5000000});
        mnview.SetVariable(*attrs);
    }

    // 4. Multiple addresses, multiple balances, missing auth, amount <= 0, amount < minSwap, unknown token, non-BTC
    // token
    {
        TransactionContext txCtx{coins, userTx, blockCtx, 1};
        CSmartContractsConsensus handler{blockCtx, txCtx};

        // Multiple accounts
        CSmartContractMessage multiAcc;
        multiAcc.name = SMART_CONTRACT_DFIP_2201;
        multiAcc.accounts[user].balances[btcId] = COIN;
        multiAcc.accounts[other].balances[btcId] = COIN;
        BOOST_CHECK(handler(multiAcc).msg.find("Only one address entry expected") != std::string::npos);

        // Multiple balances
        CSmartContractMessage multiBal;
        multiBal.name = SMART_CONTRACT_DFIP_2201;
        multiBal.accounts[user].balances[btcId] = COIN;
        multiBal.accounts[user].balances[ethId] = COIN;
        BOOST_CHECK(handler(multiBal).msg.find("Only one amount entry expected") != std::string::npos);

        // Missing auth
        TransactionContext otherTxCtx{coins, otherTx, blockCtx, 1};
        CSmartContractMessage validShape;
        validShape.name = SMART_CONTRACT_DFIP_2201;
        validShape.accounts[user].balances[btcId] = COIN;
        auto resNoAuth = CSmartContractsConsensus{blockCtx, otherTxCtx}(validShape);
        BOOST_CHECK(!resNoAuth.ok);
        BOOST_CHECK(resNoAuth.msg.find("Must have at least one input") != std::string::npos);

        // Amount <= 0
        CSmartContractMessage zeroAmt;
        zeroAmt.name = SMART_CONTRACT_DFIP_2201;
        zeroAmt.accounts[user].balances[btcId] = 0;
        BOOST_CHECK(handler(zeroAmt).msg.find("Amount out of range") != std::string::npos);

        // Below minSwap
        CSmartContractMessage belowMin;
        belowMin.name = SMART_CONTRACT_DFIP_2201;
        belowMin.accounts[user].balances[btcId] = COIN / 2;
        BOOST_CHECK(!handler(belowMin).ok);

        // Unknown token
        CSmartContractMessage unknownTok;
        unknownTok.name = SMART_CONTRACT_DFIP_2201;
        unknownTok.accounts[user].balances[DCT_ID{9999}] = COIN;
        BOOST_CHECK(handler(unknownTok).msg.find("Specified token not found") != std::string::npos);

        // Non-BTC token
        CSmartContractMessage ethMsg;
        ethMsg.name = SMART_CONTRACT_DFIP_2201;
        ethMsg.accounts[user].balances[ethId] = COIN;
        BOOST_CHECK(handler(ethMsg).msg.find("Only Bitcoin can be swapped") != std::string::npos);

        // Insufficient user BTC balance
        BOOST_CHECK(!handler(validShape).ok);
    }

    // 5. Missing oracle prices -> rejected; then setup prices + contract DFI -> happy path swap
    BOOST_REQUIRE(mnview.AddBalance(user, {btcId, 2 * COIN}).ok);
    {
        CSmartContractMessage msg;
        msg.name = SMART_CONTRACT_DFIP_2201;
        msg.accounts[user].balances[btcId] = COIN;

        auto runIsolatedFail = [&]() {
            CCustomCSView tmpView(mnview);
            BlockContext tmpBlockCtx{h, 10000, consensus, &tmpView};
            TransactionContext tmpTxCtx{coins, userTx, tmpBlockCtx, 1};
            return CSmartContractsConsensus{tmpBlockCtx, tmpTxCtx}(msg);
        };

        // No BTC/USD price yet
        BOOST_CHECK(!runIsolatedFail().ok);

        // Setup BTC/USD only (missing DFI/USD)
        SetupSTPrices(mnview,
                      {
                          {"BTC", 20000 * COIN}
        },
                      10000);
        BOOST_CHECK(!runIsolatedFail().ok);

        // Setup DFI/USD = 2 USD; BTC with 5% premium = 21000 USD -> 10500 DFI per 1 BTC
        SetupSTPrices(mnview,
                      {
                          {"DFI", 2 * COIN}
        },
                      10000);
        // Contract not funded yet -> SubBalance fails
        BOOST_CHECK(!runIsolatedFail().ok);

        // Fund contract with 20000 DFI
        BOOST_REQUIRE(mnview.AddBalance(contractAddr, {DCT_ID{0}, 20000 * COIN}).ok);
        TransactionContext txCtx{coins, userTx, blockCtx, 1};
        auto res = CSmartContractsConsensus{blockCtx, txCtx}(msg);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        BOOST_CHECK_EQUAL(mnview.GetBalance(user, btcId).nValue, COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(user, DCT_ID{0}).nValue, 10500 * COIN);
        BOOST_CHECK_EQUAL(mnview.GetBalance(contractAddr, DCT_ID{0}).nValue, 9500 * COIN);
    }
}

// ---------------------------------------------------------------------------
// CSmartContractsConsensus — CFutureSwapMessage (DFIP2203, DFIP2206F, DFIP2211F)
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(smartcontracts_futureswap_dfip2203_dfip2206f_and_limits) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeSTConsensus();
    const CScript owner = MakeSTKeyScript(0x71);
    const CScript other = MakeSTKeyScript(0x72);
    const CTransaction ownerTx = MakeSTAuthTx(coins, owner, NextSTTestTx());
    const CTransaction otherTx = MakeSTAuthTx(coins, other, NextSTTestTx());

    const DCT_ID dusdId = CreateSTToken(mnview, consensus, "DUSD", "Decentralized USD", true, true);
    const DCT_ID tslaId = CreateSTToken(mnview, consensus, "TSLA", "Tesla", true, true);
    const DCT_ID nonLoanId = CreateSTToken(mnview, consensus, "PLAIN", "Plain Token", true, false);

    BOOST_REQUIRE(mnview.AddBalance(owner, {dusdId, 1000 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(owner, {tslaId, 500 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(owner, {DCT_ID{0}, 1000 * COIN}).ok);

    const uint32_t h = 70;  // >= DF23Height (65)
    BlockContext blockCtx{h, 10000, consensus, &mnview};

    // 1. Missing owner auth
    {
        TransactionContext txCtx{coins, otherTx, blockCtx, 1};
        CFutureSwapMessage msg{
            owner, {dusdId, 10 * COIN},
             tslaId.v, false
        };
        auto res = CSmartContractsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("at least one input from owner") != std::string::npos);
    }

    // 2. Inactive DFIP2203 and DFIP2206F
    {
        TransactionContext txCtx{coins, ownerTx, blockCtx, 1};
        CSmartContractsConsensus handler{blockCtx, txCtx};

        CFutureSwapMessage msg2203{
            owner, {dusdId, 10 * COIN},
             tslaId.v, false
        };
        BOOST_CHECK(handler(msg2203).msg.find("DFIP2203 not currently active") != std::string::npos);

        CFutureSwapMessage msg2206{
            owner, {DCT_ID{0}, 10 * COIN},
             dusdId.v, false
        };
        BOOST_CHECK(handler(msg2206).msg.find("DFIP2206F not currently active") != std::string::npos);
    }

    // Configure DFIP2203 and DFIP2206F attributes
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::Active}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::BlockPeriod},
                        CAmount{100});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::RewardPct},
                        CAmount{5000000});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::StartBlock}, CAmount{80});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::Active}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::BlockPeriod},
                        CAmount{100});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::RewardPct},
                        CAmount{5000000});
        mnview.SetVariable(*attrs);
    }

    // 3. Before StartBlock rejected
    {
        TransactionContext txCtx{coins, ownerTx, blockCtx, 1};
        CFutureSwapMessage msg{
            owner, {dusdId, 10 * COIN},
             tslaId.v, false
        };
        auto res = CSmartContractsConsensus{blockCtx, txCtx}(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("not active until block 80") != std::string::npos);
    }

    // Move to height 80 (>= StartBlock)
    const uint32_t h80 = 80;
    BlockContext blockCtx80{h80, 10000, consensus, &mnview};

    // 4. Validation errors for DFIP2203
    {
        TransactionContext txCtx{coins, ownerTx, blockCtx80, 1};
        CSmartContractsConsensus handler{blockCtx80, txCtx};

        // Source amount <= 0
        auto r0 = handler(CFutureSwapMessage{
            owner, {dusdId, 0},
             tslaId.v, false
        });
        BOOST_CHECK(r0.msg.find("Source amount must be more than zero") != std::string::npos);

        // Non-loan source token
        auto r1 = handler(CFutureSwapMessage{
            owner, {nonLoanId, COIN},
             0, false
        });
        BOOST_CHECK(r1.msg.find("Could not get source loan token") != std::string::npos);

        // DUSD -> non-loan destination
        auto r2 = handler(CFutureSwapMessage{
            owner, {dusdId, COIN},
             nonLoanId.v, false
        });
        BOOST_CHECK(r2.msg.find("Could not get destination loan token") != std::string::npos);

        // DUSD -> destination with DFIP2203Enabled = false
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::DFIP2203Enabled}, false);
        mnview.SetVariable(*attrs);
        auto r3 = handler(CFutureSwapMessage{
            owner, {dusdId, COIN},
             tslaId.v, false
        });
        BOOST_CHECK(r3.msg.find("DFIP2203 currently disabled for token") != std::string::npos);
        // Also dToken -> DUSD with DFIP2203Enabled = false
        auto r4 = handler(CFutureSwapMessage{
            owner, {tslaId, COIN},
             0, false
        });
        BOOST_CHECK(r4.msg.find("DFIP2203 currently disabled for token") != std::string::npos);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::DFIP2203Enabled}, true);
        mnview.SetVariable(*attrs);

        // Locked token (both as destination from DUSD and as source dToken)
        attrs->SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, tslaId.v}, true);
        mnview.SetVariable(*attrs);
        auto r5 = handler(CFutureSwapMessage{
            owner, {dusdId, COIN},
             tslaId.v, false
        });
        BOOST_CHECK(r5.msg.find("Cannot create future swap for locked token") != std::string::npos);
        auto r6 = handler(CFutureSwapMessage{
            owner, {tslaId, COIN},
             0, false
        });
        BOOST_CHECK(r6.msg.find("Cannot create future swap for locked token") != std::string::npos);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, tslaId.v}, false);
        mnview.SetVariable(*attrs);

        // dToken with non-zero destination
        auto r7 = handler(CFutureSwapMessage{
            owner, {tslaId, COIN},
             dusdId.v, false
        });
        BOOST_CHECK(r7.msg.find("Destination should not be set") != std::string::npos);
    }

    // 5. DFIP2211F average liquidity limit check (at height >= DF23Height)
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2211F, DFIPKeys::Active}, true);
        attrs->SetValue(
            CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2211F, DFIPKeys::AverageLiquidityPercentage},
            CAmount{10000000});  // 10%
        mnview.SetVariable(*attrs);

        // Average liquidity = 1000 COIN -> max swap = 100 COIN
        BOOST_REQUIRE(mnview.SetLoanTokenAverageLiquidity({dusdId.v, tslaId.v}, 1000 * COIN));

        TransactionContext txCtx{coins, ownerTx, blockCtx80, 1};
        CSmartContractsConsensus handler{blockCtx80, txCtx};

        // Exceeding 100 COIN limit rejected
        auto resOver = handler(CFutureSwapMessage{
            owner, {dusdId, 101 * COIN},
             tslaId.v, false
        });
        BOOST_CHECK(!resOver.ok);
        BOOST_CHECK(resOver.msg.find("average pool liquidity limit") != std::string::npos);

        // Deposit 60 COIN succeeds
        auto resOk = handler(CFutureSwapMessage{
            owner, {dusdId, 60 * COIN},
             tslaId.v, false
        });
        BOOST_REQUIRE_MESSAGE(resOk.ok, resOk.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner, dusdId).nValue, 940 * COIN);

        // Second deposit of 50 COIN (cumulative 110 > 100) rejected
        TransactionContext txCtx2{coins, ownerTx, blockCtx80, 2};
        auto resOver2 = CSmartContractsConsensus{
            blockCtx80, txCtx2
        }(CFutureSwapMessage{owner, {dusdId, 50 * COIN}, tslaId.v, false});
        BOOST_CHECK(!resOver2.ok);
        BOOST_CHECK(resOver2.msg.find("average pool liquidity limit") != std::string::npos);
    }

    // 6. DFIP2203 withdraw: over-withdraw rejected, partial withdraw, full withdraw
    {
        // Over-withdraw (isolated child view so failed tx does not leave erased futures state)
        {
            CCustomCSView tmpView(mnview);
            BlockContext tmpBlockCtx{h80, 10000, consensus, &tmpView};
            TransactionContext tmpTxCtx{coins, ownerTx, tmpBlockCtx, 3};
            auto resOverW = CSmartContractsConsensus{
                tmpBlockCtx, tmpTxCtx
            }(CFutureSwapMessage{owner, {dusdId, 61 * COIN}, tslaId.v, true});
            BOOST_CHECK(!resOverW.ok);
        }

        // Partial withdraw (20 COIN -> 40 COIN remains)
        TransactionContext txCtx{coins, ownerTx, blockCtx80, 3};
        auto resPart = CSmartContractsConsensus{
            blockCtx80, txCtx
        }(CFutureSwapMessage{owner, {dusdId, 20 * COIN}, tslaId.v, true});
        BOOST_REQUIRE_MESSAGE(resPart.ok, resPart.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner, dusdId).nValue, 960 * COIN);

        // Full withdraw of remaining 40 COIN
        TransactionContext txCtx2{coins, ownerTx, blockCtx80, 4};
        auto resFull = CSmartContractsConsensus{
            blockCtx80, txCtx2
        }(CFutureSwapMessage{owner, {dusdId, 40 * COIN}, tslaId.v, true});
        BOOST_REQUIRE_MESSAGE(resFull.ok, resFull.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner, dusdId).nValue, 1000 * COIN);
    }

    // 7. DFIP2206F (DFI -> DUSD): missing price, wrong destination, deposit, partial & full withdraw
    {
        TransactionContext txCtx{coins, ownerTx, blockCtx80, 5};
        CSmartContractsConsensus handler{blockCtx80, txCtx};

        // Missing DFI/USD fixed interval price
        auto rNoPrice = handler(CFutureSwapMessage{
            owner, {DCT_ID{0}, 10 * COIN},
             dusdId.v, false
        });
        BOOST_CHECK(rNoPrice.msg.find("DFI / DUSD fixed interval price not found") != std::string::npos);

        SetupSTPrices(mnview,
                      {
                          {"DFI", 2 * COIN}
        },
                      10000);

        // Wrong destination (not DUSD)
        auto rWrongDest = handler(CFutureSwapMessage{
            owner, {DCT_ID{0}, 10 * COIN},
             tslaId.v, false
        });
        BOOST_CHECK(rWrongDest.msg.find("Incorrect destination defined for DFI swap") != std::string::npos);

        // Deposit 50 DFI
        auto resDep = handler(CFutureSwapMessage{
            owner, {DCT_ID{0}, 50 * COIN},
             dusdId.v, false
        });
        BOOST_REQUIRE_MESSAGE(resDep.ok, resDep.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner, DCT_ID{0}).nValue, 950 * COIN);

        // Partial withdraw 20 DFI
        TransactionContext txCtx2{coins, ownerTx, blockCtx80, 6};
        auto resPart = CSmartContractsConsensus{
            blockCtx80, txCtx2
        }(CFutureSwapMessage{owner, {DCT_ID{0}, 20 * COIN}, dusdId.v, true});
        BOOST_REQUIRE_MESSAGE(resPart.ok, resPart.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner, DCT_ID{0}).nValue, 970 * COIN);

        // Full withdraw remaining 30 DFI
        TransactionContext txCtx3{coins, ownerTx, blockCtx80, 7};
        auto resFull = CSmartContractsConsensus{
            blockCtx80, txCtx3
        }(CFutureSwapMessage{owner, {DCT_ID{0}, 30 * COIN}, dusdId.v, true});
        BOOST_REQUIRE_MESSAGE(resFull.ok, resFull.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(owner, DCT_ID{0}).nValue, 1000 * COIN);
    }

    // 8. DF25 overflow guard on economy live balance accumulation during deposit
    {
        auto attrs = mnview.GetAttributes();
        CDataStructureV0 liveKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::DFIP2206FCurrent};
        CBalances maxBal;
        maxBal.balances[DCT_ID{0}] = std::numeric_limits<CAmount>::max();
        attrs->SetValue(liveKey, maxBal);
        mnview.SetVariable(*attrs);

        BlockContext blockCtx100{100, 10000, consensus, &mnview};
        TransactionContext txCtx{coins, ownerTx, blockCtx100, 1};
        auto res = CSmartContractsConsensus{
            blockCtx100, txCtx
        }(CFutureSwapMessage{owner, {DCT_ID{0}, 10 * COIN}, dusdId.v, false});
        BOOST_CHECK(!res.ok);
    }
}

BOOST_AUTO_TEST_SUITE_END()
