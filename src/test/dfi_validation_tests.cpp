// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <ain_rs_exports.h>
#include <chain.h>
#include <chainparams.h>
#include <coins.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/icxorder.h>
#include <dfi/loan.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/poolpairs.h>
#include <dfi/proposals.h>
#include <dfi/validation.h>
#include <ffi/ffiexports.h>
#include <key.h>
#include <primitives/block.h>
#include <script/standard.h>
#include <test/setup_common.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

uint256 NextValTestTx() {
    static int counter = 9000;
    std::stringstream ss;
    ss << std::hex << counter++;
    return uint256S(ss.str());
}

CScript MakeOwnerScript(unsigned char seed) {
    CKey key;
    std::vector<unsigned char> secret(32, seed);
    key.Set(secret.begin(), secret.end(), true);
    return GetScriptForDestination(PKHash(key.GetPubKey()));
}

DCT_ID CreateValToken(CCustomCSView &mnview,
                      const std::string &symbol,
                      bool isDAT = true,
                      bool isLoan = false,
                      bool isLPS = false) {
    CTokenImplementation tok;
    tok.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
    if (isDAT) {
        tok.flags |= static_cast<uint8_t>(CToken::TokenFlags::DAT);
    }
    if (isLoan) {
        tok.flags |= static_cast<uint8_t>(CToken::TokenFlags::LoanToken);
    }
    if (isLPS) {
        tok.flags |= static_cast<uint8_t>(CToken::TokenFlags::LPS);
    }
    tok.symbol = symbol;
    tok.name = symbol;
    tok.creationTx = NextValTestTx();
    BlockContext ctx{std::numeric_limits<uint32_t>::max(), 0, Params().GetConsensus(), &mnview};
    auto res = mnview.CreateToken(tok, ctx);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return *res.val;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(dfi_validation_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(get_token_suffix_versioning_and_errors) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    ATTRIBUTES attrs;

    const DCT_ID v1Id = CreateValToken(mnview, "TSLA/v1");
    const DCT_ID v9Id = CreateValToken(mnview, "AAPL/v9");
    const DCT_ID badFormatId = CreateValToken(mnview, "BADNAME");
    const DCT_ID badNumId = CreateValToken(mnview, "BAD/vXYZ");
    const DCT_ID curId = CreateValToken(mnview, "TSLA");

    // 1. No ascendant key -> appends "1"
    {
        std::string suffix = "/v";
        auto res = GetTokenSuffix(mnview, attrs, curId.v, suffix);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(suffix, "/v1");
    }

    // 2. Ascendant points to TSLA/v1 -> increments to "/v2"
    {
        attrs.SetValue(CDataStructureV0{AttributeTypes::Token, curId.v, TokenKeys::Ascendant},
                       AscendantValue{v1Id.v, "split"});
        std::string suffix = "/v";
        auto res = GetTokenSuffix(mnview, attrs, curId.v, suffix);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(suffix, "/v2");
    }

    // 3. Ascendant points to AAPL/v9 -> increments to "/v10"
    {
        attrs.SetValue(CDataStructureV0{AttributeTypes::Token, curId.v, TokenKeys::Ascendant},
                       AscendantValue{v9Id.v, "split"});
        std::string suffix = "/v";
        auto res = GetTokenSuffix(mnview, attrs, curId.v, suffix);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(suffix, "/v10");
    }

    // 4. Error paths: missing previous token, missing suffix, non-numeric version
    {
        attrs.SetValue(CDataStructureV0{AttributeTypes::Token, curId.v, TokenKeys::Ascendant},
                       AscendantValue{99999u, "split"});
        std::string suffix = "/v";
        BOOST_CHECK(!GetTokenSuffix(mnview, attrs, curId.v, suffix).ok);
    }
    {
        attrs.SetValue(CDataStructureV0{AttributeTypes::Token, curId.v, TokenKeys::Ascendant},
                       AscendantValue{badFormatId.v, "split"});
        std::string suffix = "/v";
        BOOST_CHECK(!GetTokenSuffix(mnview, attrs, curId.v, suffix).ok);
    }
    {
        attrs.SetValue(CDataStructureV0{AttributeTypes::Token, curId.v, TokenKeys::Ascendant},
                       AscendantValue{badNumId.v, "split"});
        std::string suffix = "/v";
        BOOST_CHECK(!GetTokenSuffix(mnview, attrs, curId.v, suffix).ok);
    }
}

BOOST_AUTO_TEST_CASE(evm_token_migration_preview_execute_and_commit) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    const DCT_ID tokV1 = CreateValToken(mnview, "TSLA/v1");
    const DCT_ID tokV2 = CreateValToken(mnview, "TSLA/v2");
    const DCT_ID tokV3 = CreateValToken(mnview, "TSLA/v3");
    const DCT_ID unsplitTok = CreateValToken(mnview, "GOOG");

    const auto ptr = reinterpret_cast<std::size_t>(&mnview);

    // 1. Invalid inputs: zero amount & unknown token
    {
        TokenAmount out{};
        BOOST_CHECK(!PreviewTokenMigrationEVM(ptr, TokenAmount{tokV1.v, 0}, out));
        BOOST_CHECK(!ExecuteTokenMigrationEVM(ptr, TokenAmount{tokV1.v, 0}, out));
        BOOST_CHECK(!PreviewTokenMigrationEVM(ptr, TokenAmount{99999u, static_cast<uint64_t>(COIN)}, out));
        BOOST_CHECK(!ExecuteTokenMigrationEVM(ptr, TokenAmount{99999u, static_cast<uint64_t>(COIN)}, out));
    }

    // 2. Unsplit token passes through unchanged
    {
        TokenAmount out{};
        BOOST_REQUIRE(PreviewTokenMigrationEVM(ptr, TokenAmount{unsplitTok.v, static_cast<uint64_t>(5 * COIN)}, out));
        BOOST_CHECK_EQUAL(out.id, unsplitTok.v);
        BOOST_CHECK_EQUAL(out.amount, static_cast<uint64_t>(5 * COIN));
    }

    // 3. Configure single integer split tokV1 -> tokV2 (2x) and test preview (read-only) vs execute (mutating)
    {
        mnview.SetTokenSplitMultiplier(tokV1.v, tokV2.v, int32_t{2});

        const CAmount mintedBefore = mnview.GetToken(tokV2)->minted;
        TokenAmount previewOut{};
        BOOST_REQUIRE(PreviewTokenMigrationEVM(ptr, TokenAmount{tokV1.v, static_cast<uint64_t>(3 * COIN)}, previewOut));
        BOOST_CHECK_EQUAL(previewOut.id, tokV2.v);
        BOOST_CHECK_EQUAL(previewOut.amount, static_cast<uint64_t>(6 * COIN));
        // Preview must be strictly read-only
        BOOST_CHECK_EQUAL(mnview.GetToken(tokV2)->minted, mintedBefore);

        TokenAmount execOut{};
        BOOST_REQUIRE(ExecuteTokenMigrationEVM(ptr, TokenAmount{tokV1.v, static_cast<uint64_t>(3 * COIN)}, execOut));
        BOOST_CHECK_EQUAL(execOut.id, tokV2.v);
        BOOST_CHECK_EQUAL(execOut.amount, static_cast<uint64_t>(6 * COIN));
        BOOST_CHECK_EQUAL(mnview.GetToken(tokV2)->minted, mintedBefore + 6 * COIN);

        auto updatedStats = mnview.GetAttributes()->GetValue(CTransferDomainStatsLive::Key, CTransferDomainStatsLive{});
        BOOST_CHECK_EQUAL(updatedStats.evmOut.balances[tokV1], 3 * COIN);
        BOOST_CHECK_EQUAL(updatedStats.evmIn.balances[tokV2], 6 * COIN);
    }

    // 4. Locked token must be rejected by both Preview and Execute on EVM
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::TokenLockRatio},
                        CAmount{COIN / 2});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::LockedTokens},
                        CBalances{{{tokV1, COIN}}});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

        TokenAmount out{};
        BOOST_CHECK(!PreviewTokenMigrationEVM(ptr, TokenAmount{tokV1.v, static_cast<uint64_t>(COIN)}, out));
        BOOST_CHECK(!ExecuteTokenMigrationEVM(ptr, TokenAmount{tokV1.v, static_cast<uint64_t>(COIN)}, out));

        // Clear lock for remaining checks
        attrs->SetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::TokenLockRatio},
                        CAmount{0});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    // 5. CommitTokenMigrationEVM range guard and chained-split minted behavior
    {
        const uint64_t tooLarge = static_cast<uint64_t>(std::numeric_limits<CAmount>::max()) + 1;
        BOOST_CHECK(!CommitTokenMigrationEVM(mnview, TokenAmount{tokV1.v, tooLarge}, TokenAmount{tokV2.v, COIN}).ok);
        BOOST_CHECK(!CommitTokenMigrationEVM(mnview, TokenAmount{tokV1.v, COIN}, TokenAmount{tokV2.v, tooLarge}).ok);

        // Chain tokV2 -> tokV3 (reverse split -2): intermediate commit to tokV2 must NOT increment tokV2 minted
        mnview.SetTokenSplitMultiplier(tokV2.v, tokV3.v, int32_t{-2});

        const CAmount v2MintedBefore = mnview.GetToken(tokV2)->minted;
        const CAmount v3MintedBefore = mnview.GetToken(tokV3)->minted;
        BOOST_REQUIRE(CommitTokenMigrationEVM(mnview, TokenAmount{tokV1.v, COIN}, TokenAmount{tokV2.v, 2 * COIN}).ok);
        BOOST_CHECK_EQUAL(mnview.GetToken(tokV2)->minted, v2MintedBefore);

        BOOST_REQUIRE(CommitTokenMigrationEVM(mnview, TokenAmount{tokV2.v, 2 * COIN}, TokenAmount{tokV3.v, COIN}).ok);
        BOOST_CHECK_EQUAL(mnview.GetToken(tokV3)->minted, v3MintedBefore + COIN);
    }
}

BOOST_AUTO_TEST_CASE(transferdomain_token_migration_and_lock_execution) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    const DCT_ID tokA = CreateValToken(mnview, "NVDA/v1");
    const DCT_ID tokB = CreateValToken(mnview, "NVDA/v2");
    const DCT_ID tokC = CreateValToken(mnview, "NVDA/v3");

    // Multi-hop chain: tokA --(x4)--> tokB --(fractional 1.5x)--> tokC
    {
        mnview.SetTokenSplitMultiplier(tokA.v, tokB.v, int32_t{4});
        mnview.SetTokenSplitMultiplier(tokB.v, tokC.v, CAmount{150000000});
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::LockedTokens},
                        CBalances{{{tokB, COIN}}});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    // Zero amount is a no-op
    {
        CTokenAmount amt{tokA, 0};
        bool locked = false;
        BOOST_REQUIRE(ExecuteTokenMigrationTransferDomain(mnview, amt, locked).ok);
        BOOST_CHECK_EQUAL(amt.nTokenId.v, tokA.v);
        BOOST_CHECK(!locked);
    }

    // Multi-hop migration: 5 -> 20 -> 30, sets includedLock because tokB is in LockedTokens
    {
        CTokenAmount amt{tokA, 5 * COIN};
        bool locked = false;
        auto res = ExecuteTokenMigrationTransferDomain(mnview, amt, locked);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(amt.nTokenId.v, tokC.v);
        BOOST_CHECK_EQUAL(amt.nValue, 30 * COIN);
        BOOST_CHECK(locked);
    }

    // ExecuteLockTransferDomain: lockRatio == 0 -> no-op; lockRatio == 25% -> locks 25% to SMART_CONTRACT_TOKENLOCK
    const CScript owner = MakeOwnerScript(0x55);
    {
        CTokenAmount amt{tokC, 10 * COIN};
        BOOST_REQUIRE(ExecuteLockTransferDomain(mnview, 100, NextValTestTx(), owner, amt).ok);
        BOOST_CHECK_EQUAL(amt.nValue, 10 * COIN);
    }
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::TokenLockRatio},
                        CAmount{COIN / 4});  // 25%
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

        const CScript lockContract = Params().GetConsensus().smartContracts.at(SMART_CONTRACT_TOKENLOCK);
        const CAmount lockBalBefore = mnview.GetBalance(lockContract, tokC).nValue;

        CTokenAmount amt{tokC, 10 * COIN};
        auto res = ExecuteLockTransferDomain(mnview, 100, NextValTestTx(), owner, amt);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK_EQUAL(amt.nValue, 750000000);  // 7.5 remaining
        BOOST_CHECK_EQUAL(mnview.GetBalance(lockContract, tokC).nValue - lockBalBefore, 250000000);
    }
}

BOOST_AUTO_TEST_CASE(collect_auction_batches_splits_proportionally) {
    const DCT_ID dfi{0};
    const DCT_ID usdt{1};
    const DCT_ID dusd{2};

    // Single small batch (total collateral $5,000 <= $10,000)
    {
        CVaultAssets assets;
        assets.totalCollaterals = 5000 * COIN;
        assets.collaterals = {{dfi, 5000 * COIN}};
        assets.totalLoans = 3000 * COIN;
        assets.loans = {{dusd, 3000 * COIN}};

        const TAmounts coll{{dfi, 2500 * COIN}};
        const TAmounts loan{{dusd, 3000 * COIN}};
        auto batches = CollectAuctionBatches(assets, coll, loan);
        BOOST_REQUIRE_EQUAL(batches.size(), 1u);
        BOOST_CHECK_EQUAL(batches[0].collaterals.balances.at(dfi), 2500 * COIN);
        BOOST_CHECK_EQUAL(batches[0].loanAmount.nTokenId.v, dusd.v);
        BOOST_CHECK_EQUAL(batches[0].loanAmount.nValue, 3000 * COIN);
    }

    // Large multi-collateral vault ($25,000 > $10,000) -> splits into 3 batches conserving total collateral & loans
    {
        CVaultAssets assets;
        assets.totalCollaterals = 25000 * COIN;
        assets.collaterals = {{dfi, 15000 * COIN}, {usdt, 10000 * COIN}};
        assets.totalLoans = 15000 * COIN;
        assets.loans = {{dusd, 15000 * COIN}};

        const TAmounts coll{{dfi, 7500 * COIN}, {usdt, 10000 * COIN}};
        const TAmounts loan{{dusd, 15000 * COIN}};
        auto batches = CollectAuctionBatches(assets, coll, loan);
        BOOST_REQUIRE_EQUAL(batches.size(), 3u);

        CAmount sumDfi = 0;
        CAmount sumUsdt = 0;
        CAmount sumLoan = 0;
        for (const auto &batch : batches) {
            sumDfi += batch.collaterals.balances.at(dfi);
            sumUsdt += batch.collaterals.balances.at(usdt);
            sumLoan += batch.loanAmount.nValue;
        }
        BOOST_CHECK_EQUAL(sumDfi, 7500 * COIN);
        BOOST_CHECK_EQUAL(sumUsdt, 10000 * COIN);
        BOOST_CHECK_EQUAL(sumLoan, 15000 * COIN);
    }
}

BOOST_AUTO_TEST_CASE(process_defi_event_masternode_updates_grand_central_and_dex_stats) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF20GrandCentralHeight = 2000;
    consensus.DF21GrandCentralEpilogueHeight = 2100;

    // 1. Enable DexStats and call ProcessDeFiEvent at DF20GrandCentralHeight
    mnview.SetDexStatsEnabled(true);

    // Prepare a masternode with pending collateral/owner update and a pending height
    CKey oldKey, newKey, operKey;
    std::vector<unsigned char> s1(32, 0x71), s2(32, 0x72), s3(32, 0x73);
    oldKey.Set(s1.begin(), s1.end(), true);
    newKey.Set(s2.begin(), s2.end(), true);
    operKey.Set(s3.begin(), s3.end(), true);
    const CKeyID oldOwner = oldKey.GetPubKey().GetID();
    const CKeyID newOwner = newKey.GetPubKey().GetID();
    const CKeyID operId = operKey.GetPubKey().GetID();

    const uint256 mnId = NextValTestTx();
    CMasternode mn;
    mn.ownerType = 1;
    mn.ownerAuthAddress = oldOwner;
    mn.operatorType = 1;
    mn.operatorAuthAddress = operId;
    mn.creationHeight = 10;
    mn.version = CMasternode::VERSION0;
    BOOST_REQUIRE(mnview.CreateMasternode(mnId, mn, 0).ok);

    const uint256 newCollTx = NextValTestTx();
    coins.AddCoin(COutPoint(newCollTx, 1),
                  Coin(CTxOut(GetMnCollateralAmount(2000), GetScriptForDestination(PKHash(newOwner)), DCT_ID{0}), 1, false),
                  true);
    mnview.UpdateMasternodeCollateral(mnId, mn, newCollTx, 1990);
    const auto newColl = mnview.GetNewCollateral(newCollTx);
    BOOST_REQUIRE(newColl.has_value());

    // Add a pending height for oldOwner expiring at DF20GrandCentralHeight
    mnview.SetForcedRewardAddress(mnId, mn, PKHashType, newOwner, 2000 - GetMnResignDelay(2000));
    const auto pendingH = mnview.GetPendingHeight(oldOwner);
    BOOST_REQUIRE(pendingH.has_value());

    // Build block + block index at DF20GrandCentralHeight
    CBlock block;
    CBlockIndex idx;
    idx.nHeight = consensus.DF20GrandCentralHeight;
    idx.nTime = 1700000000;
    const CreationTxs creationTxs;

    {
        BlockContext blockCtx{static_cast<uint32_t>(idx.nHeight),
                              static_cast<uint64_t>(idx.nTime),
                              consensus,
                              &mnview,
                              /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    // GrandCentral migrated foundation members to attributes & updated DexStatsLastHeight
    BOOST_CHECK_EQUAL(mnview.GetDexStatsLastHeight().value_or(0), consensus.DF20GrandCentralHeight);
    {
        auto attrs = mnview.GetAttributes();
        CDataStructureV0 membersKey{AttributeTypes::Param, ParamIDs::Foundation, DFIPKeys::Members};
        BOOST_CHECK(attrs->CheckKey(membersKey));
    }
    // Block undo entry was created
    BOOST_CHECK(mnview.GetUndo(UndoKey{static_cast<uint32_t>(idx.nHeight), uint256()}).has_value());

    // Now run ProcessDeFiEvent at newColl->blockHeight -> applies UpdateMasternodeOwner
    {
        CBlockIndex idx2;
        idx2.nHeight = static_cast<int>(newColl->blockHeight);
        idx2.nTime = 1700001000;
        BlockContext blockCtx{static_cast<uint32_t>(idx2.nHeight),
                              static_cast<uint64_t>(idx2.nTime),
                              consensus,
                              &mnview,
                              /*enabled=*/false};
        ProcessDeFiEvent(block, &idx2, coins, creationTxs, blockCtx);
    }
    auto updatedMn = mnview.GetMasternode(mnId);
    BOOST_REQUIRE(updatedMn.has_value());
    BOOST_CHECK(updatedMn->ownerAuthAddress == newOwner);
    BOOST_CHECK(!mnview.GetMasternodeIdByOwner(oldOwner).has_value());
    BOOST_CHECK(mnview.GetMasternodeIdByOwner(newOwner).value_or(uint256()) == mnId);
}

BOOST_AUTO_TEST_CASE(process_defi_event_fallible_and_for_each_lock_token_and_pool) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    const Consensus::Params &consensus = Params().GetConsensus();

    // 1. ProcessDeFiEventFallible with EVM disabled runs ProcessTokenLock, ProcessTokenSplits, and FlushCacheCreateUndo
    {
        CBlock block;
        CBlockIndex idx;
        idx.nHeight = 500;
        idx.nTime = 1700002000;
        const CreationTxs creationTxs;
        BlockContext blockCtx{static_cast<uint32_t>(idx.nHeight),
                              static_cast<uint64_t>(idx.nTime),
                              consensus,
                              &mnview,
                              /*enabled=*/false};
        auto res = ProcessDeFiEventFallible(block, &idx, Params(), creationTxs, blockCtx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // 2. ForEachLockTokenAndPool iterates loan tokens and poolpairs
    {
        const DCT_ID dusdId = CreateValToken(mnview, "DUSD", /*isDAT=*/true, /*isLoan=*/true);
        const DCT_ID tslaId = CreateValToken(mnview, "TSLA", /*isDAT=*/true, /*isLoan=*/true);

        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"TSLA", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingInterest},
                        CAmount{COIN / 100});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

        const DCT_ID lpId = CreateValToken(mnview, "TSLA-DUSD", /*isDAT=*/true, /*isLoan=*/false, /*isLPS=*/true);
        CPoolPair pool;
        pool.idTokenA = tslaId;
        pool.idTokenB = dusdId;
        pool.commission = COIN / 1000;
        pool.ownerAddress = MakeOwnerScript(0x88);
        pool.status = true;
        pool.creationTx = NextValTestTx();
        pool.creationHeight = 10;
        BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);

        int tokenHits = 0;
        int poolHits = 0;
        ForEachLockTokenAndPool(
            [&](const DCT_ID &id, const CLoanSetLoanTokenImplementation &) {
                if (id == tslaId) {
                    ++tokenHits;
                }
                return true;
            },
            [&](const DCT_ID &id, const CPoolPair &) {
                if (id == lpId) {
                    ++poolHits;
                }
                return true;
            },
            mnview);
        BOOST_CHECK_EQUAL(tokenHits, 1);
        BOOST_CHECK_EQUAL(poolHits, 1);
    }
}

BOOST_AUTO_TEST_SUITE_END()
