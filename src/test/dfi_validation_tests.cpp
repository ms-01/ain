// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <ain_rs_exports.h>
#include <chain.h>
#include <chainparams.h>
#include <coins.h>
#include <consensus/merkle.h>
#include <dfi/consensus/txvisitor.h>
#include <dfi/errors.h>
#include <dfi/evm.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/govvariables/loan_daily_reward.h>
#include <dfi/govvariables/lp_daily_dfi_reward.h>
#include <dfi/icxorder.h>
#include <dfi/loan.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/oracles.h>
#include <dfi/poolpairs.h>
#include <dfi/proposals.h>
#include <dfi/threadpool.h>
#include <dfi/validation.h>
#include <dfi/vault.h>
#include <ffi/ffiexports.h>
#include <key.h>
#include <key_io.h>
#include <primitives/block.h>
#include <script/standard.h>
#include <test/setup_common.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <chrono>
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

struct ScopedTaskPool {
    bool created{false};
    ScopedTaskPool() {
        if (!DfTxTaskPool) {
            DfTxTaskPool = std::make_unique<TaskPool>(2);
            created = true;
        }
    }
    ~ScopedTaskPool() {
        if (created && DfTxTaskPool) {
            DfTxTaskPool->Shutdown();
            DfTxTaskPool.reset();
        }
    }
};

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

BOOST_AUTO_TEST_CASE(collect_auction_batches_remainder_distribution) {
    const DCT_ID dfi{0};
    const DCT_ID usdt{1};
    const DCT_ID dusd{2};
    const DCT_ID tsla{3};

    // Case 1: rem < eligible.size() (3 equal loans, remainder = 2 -> +1 to first 2 batches)
    {
        CVaultAssets assets;
        assets.totalCollaterals = 3000 * COIN;
        assets.collaterals = {{dfi, 3000 * COIN}};
        assets.totalLoans = 3000 * COIN;
        assets.loans = {{dusd, 1000 * COIN}, {usdt, 1000 * COIN}, {tsla, 1000 * COIN}};

        const TAmounts coll{{dfi, 500}};
        const TAmounts loan{{dusd, 1000 * COIN}, {usdt, 1000 * COIN}, {tsla, 1000 * COIN}};
        auto batches = CollectAuctionBatches(assets, coll, loan);
        BOOST_REQUIRE_EQUAL(batches.size(), 3u);
        BOOST_CHECK_EQUAL(batches[0].collaterals.balances.at(dfi), 167);
        BOOST_CHECK_EQUAL(batches[1].collaterals.balances.at(dfi), 167);
        BOOST_CHECK_EQUAL(batches[2].collaterals.balances.at(dfi), 166);
    }

    // Case 2: rem >= eligible.size() (3 equal loans, remainder = 3005 -> +1002, +1002, +1001)
    {
        CVaultAssets assets;
        assets.totalCollaterals = 3000 * COIN;
        assets.collaterals = {{dfi, 3000 * COIN}};
        assets.totalLoans = 3000 * COIN;
        assets.loans = {{dusd, 1000 * COIN}, {usdt, 1000 * COIN}, {tsla, 1000 * COIN}};

        const CAmount totalColl = 3000 * COIN + 5;
        const TAmounts coll{{dfi, totalColl}};
        const TAmounts loan{{dusd, 1000 * COIN}, {usdt, 1000 * COIN}, {tsla, 1000 * COIN}};
        auto batches = CollectAuctionBatches(assets, coll, loan);
        BOOST_REQUIRE_EQUAL(batches.size(), 3u);
        BOOST_CHECK_EQUAL(batches[0].collaterals.balances.at(dfi), 1000 * COIN + 2);
        BOOST_CHECK_EQUAL(batches[1].collaterals.balances.at(dfi), 1000 * COIN + 2);
        BOOST_CHECK_EQUAL(batches[2].collaterals.balances.at(dfi), 1000 * COIN + 1);
    }

    // Case 3: eligible.empty() (all initial collValues truncate to 0 -> full remainder to batches[0])
    {
        CVaultAssets assets;
        assets.totalCollaterals = 3000 * COIN;
        assets.collaterals = {{dfi, 3000 * COIN}};
        assets.totalLoans = 3000 * COIN;
        assets.loans = {{dusd, 1000 * COIN}, {usdt, 1000 * COIN}, {tsla, 1000 * COIN}};

        const TAmounts coll{{dfi, 2}};
        const TAmounts loan{{dusd, 1000 * COIN}, {usdt, 1000 * COIN}, {tsla, 1000 * COIN}};
        auto batches = CollectAuctionBatches(assets, coll, loan);
        BOOST_REQUIRE_EQUAL(batches.size(), 3u);
        BOOST_CHECK_EQUAL(batches[0].collaterals.balances.at(dfi), 2);
        BOOST_CHECK_EQUAL(batches[1].collaterals.balances.count(dfi), 0u);
        BOOST_CHECK_EQUAL(batches[2].collaterals.balances.count(dfi), 0u);
    }

    // Case 4: Mixed eligible and non-eligible batches (remainder goes only to eligible batches)
    {
        CVaultAssets assets;
        assets.totalCollaterals = 3000 * COIN;
        assets.collaterals = {{usdt, 3000 * COIN}};
        assets.totalLoans = 3000 * COIN;
        assets.loans = {{dusd, 1 * COIN}, {tsla, 2999 * COIN}};

        const TAmounts coll{{usdt, 1000}};
        const TAmounts loan{{dusd, 1 * COIN}, {tsla, 2999 * COIN}};
        auto batches = CollectAuctionBatches(assets, coll, loan);
        BOOST_REQUIRE_EQUAL(batches.size(), 2u);
        BOOST_CHECK_EQUAL(batches[0].collaterals.balances.count(usdt), 0u);
        BOOST_CHECK_EQUAL(batches[1].collaterals.balances.at(usdt), 1000);
    }

    // Case 5: Empty loans (batches.empty() defensive guard)
    {
        CVaultAssets assets;
        assets.totalCollaterals = 1000 * COIN;
        assets.collaterals = {{dfi, 1000 * COIN}};
        assets.totalLoans = 0;
        assets.loans = {};

        const TAmounts coll{{dfi, 1000}};
        const TAmounts loan{};
        auto batches = CollectAuctionBatches(assets, coll, loan);
        BOOST_CHECK(batches.empty());
    }

    // Case 6: Large multi-loan collateral (7,500,000 DFI, 3 equal loans -> 12 batches, 30,000,000 sat remainder)
    // Must conserve exactly, distribute uniformly, and finish well under 10 ms.
    {
        CVaultAssets assets;
        assets.totalCollaterals = 120000 * COIN;
        assets.collaterals = {{dfi, 120000 * COIN}};
        assets.totalLoans = 120000 * COIN;
        assets.loans = {{dusd, 40000 * COIN}, {usdt, 40000 * COIN}, {tsla, 40000 * COIN}};

        const CAmount totalColl = 7500000 * COIN;
        const TAmounts coll{{dfi, totalColl}};
        const TAmounts loan{{dusd, 40000 * COIN}, {usdt, 40000 * COIN}, {tsla, 40000 * COIN}};

        const auto start = std::chrono::steady_clock::now();
        auto batches = CollectAuctionBatches(assets, coll, loan);
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

        BOOST_REQUIRE_EQUAL(batches.size(), 12u);
        CAmount sumDfi = 0;
        for (const auto &batch : batches) {
            BOOST_CHECK_EQUAL(batch.collaterals.balances.at(dfi), totalColl / 12);
            sumDfi += batch.collaterals.balances.at(dfi);
        }
        BOOST_CHECK_EQUAL(sumDfi, totalColl);
        BOOST_CHECK_LT(elapsedMs, 10);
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

BOOST_AUTO_TEST_CASE(process_reward_eunos_and_null_pool_swap_events) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF8EunosHeight = 1000;
    consensus.DF11FortCanningHeight = 1100;
    consensus.DF23Height = 1200;

    // 1. ProcessEunosEvents at DF8EunosHeight: retired burn migration + accountDestruction zeroing
    const CScript destroyScript = MakeOwnerScript(0x21);
    consensus.accountDestruction.insert(destroyScript);
    const DCT_ID tokDfi{0};
    BOOST_REQUIRE(mnview.AddBalance(consensus.retiredBurnAddress, {tokDfi, 50 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(destroyScript, {tokDfi, 25 * COIN}).ok);

    const CAmount burnBefore = mnview.GetBalance(consensus.burnAddress, tokDfi).nValue;
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = consensus.DF8EunosHeight;
        idx.nTime = 1700010000;
        const CreationTxs creationTxs;
        BlockContext blockCtx{static_cast<uint32_t>(idx.nHeight),
                              static_cast<uint64_t>(idx.nTime),
                              consensus,
                              &mnview,
                              /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }
    BOOST_CHECK_EQUAL(mnview.GetBalance(consensus.retiredBurnAddress, tokDfi).nValue, 0);
    BOOST_CHECK_EQUAL(mnview.GetBalance(consensus.burnAddress, tokDfi).nValue, burnBefore + 50 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(destroyScript, tokDfi).nValue, 0);

    // 2. ProcessRewardEvents at DF11FortCanningHeight: updates daily DFI & loan token reward gov vars
    {
        auto lpDaily = GovVariable::Create("LP_DAILY_DFI_REWARD");
        BOOST_REQUIRE(lpDaily);
        BOOST_REQUIRE(mnview.SetVariable(*lpDaily).ok);

        auto loanDaily = GovVariable::Create("LP_DAILY_LOAN_TOKEN_REWARD");
        BOOST_REQUIRE(loanDaily);
        BOOST_REQUIRE(mnview.SetVariable(*loanDaily).ok);

        BOOST_REQUIRE(mnview.AddCommunityBalance(CommunityAccountType::IncentiveFunding, 1000 * COIN).ok);
        BOOST_REQUIRE(mnview.AddCommunityBalance(CommunityAccountType::Loan, 1000 * COIN).ok);

        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = consensus.DF11FortCanningHeight;
        idx.nTime = 1700011000;
        const CreationTxs creationTxs;
        BlockContext blockCtx{static_cast<uint32_t>(idx.nHeight),
                              static_cast<uint64_t>(idx.nTime),
                              consensus,
                              &mnview,
                              /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);

        auto updatedLp = std::dynamic_pointer_cast<LP_DAILY_DFI_REWARD>(mnview.GetVariable("LP_DAILY_DFI_REWARD"));
        BOOST_REQUIRE(updatedLp);
        BOOST_CHECK_GT(updatedLp->dailyReward.value_or(0), 0);

        auto updatedLoan =
            std::dynamic_pointer_cast<LP_DAILY_LOAN_TOKEN_REWARD>(mnview.GetVariable("LP_DAILY_LOAN_TOKEN_REWARD"));
        BOOST_REQUIRE(updatedLoan);
        BOOST_CHECK_GT(updatedLoan->dailyReward.value_or(0), 0);
    }

    // 3. ProcessNullPoolSwapRefund at DF23Height: refunds null-script balance to target address
    {
        const CScript nullSource{};
        const CAmount refundAmt = 17746031907;
        BOOST_REQUIRE(mnview.AddBalance(nullSource, {DCT_ID{0}, refundAmt}).ok);

        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = consensus.DF23Height;
        idx.nTime = 1700012000;
        const CreationTxs creationTxs;
        BlockContext blockCtx{static_cast<uint32_t>(idx.nHeight),
                              static_cast<uint64_t>(idx.nTime),
                              consensus,
                              &mnview,
                              /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);

        const auto dest = DecodeDestination("dYBEB3q9sd7e7wi4JKsPdtaWCcrAitQd3K");
        if (IsValidDestination(dest)) {
            BOOST_CHECK_EQUAL(mnview.GetBalance(nullSource, DCT_ID{0}).nValue, 0);
            BOOST_CHECK_EQUAL(mnview.GetBalance(GetScriptForDestination(dest), DCT_ID{0}).nValue, refundAmt);
        }
    }
}

BOOST_AUTO_TEST_CASE(process_icx_events_order_offer_and_htlc_expirations) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF8EunosHeight = 100;
    consensus.DF10EunosPayaHeight = 150;

    const DCT_ID btcId = CreateValToken(mnview, "BTC");
    const CScript maker = MakeOwnerScript(0x31);
    const CScript taker = MakeOwnerScript(0x32);
    const uint32_t expiryHeight = 5000;

    // 1. Expired TYPE_INTERNAL order -> refunds amountToFill from txidaddr back to maker & closes order
    CICXOrderView::CICXOrderImpl internalOrder;
    internalOrder.orderType = CICXOrder::TYPE_INTERNAL;
    internalOrder.idToken = btcId;
    internalOrder.ownerAddress = maker;
    internalOrder.amountFrom = 10 * COIN;
    internalOrder.amountToFill = 10 * COIN;
    internalOrder.orderPrice = COIN;
    internalOrder.expiry = CICXOrder::DEFAULT_EXPIRY;
    internalOrder.creationHeight = expiryHeight - internalOrder.expiry;
    internalOrder.creationTx = NextValTestTx();
    auto orderRes = mnview.ICXCreateOrder(internalOrder);
    BOOST_REQUIRE_MESSAGE(orderRes.ok, orderRes.msg);
    const CScript orderTxAddr(internalOrder.creationTx.begin(), internalOrder.creationTx.end());
    BOOST_REQUIRE(mnview.AddBalance(orderTxAddr, {btcId, 10 * COIN}).ok);

    // 2. Expired make offer on internalOrder (no DFC HTLC) -> refunds takerFee to taker & closes offer
    CICXOrderView::CICXMakeOfferImpl expiredOffer;
    expiredOffer.orderTx = internalOrder.creationTx;
    expiredOffer.amount = 2 * COIN;
    expiredOffer.ownerAddress = taker;
    expiredOffer.takerFee = COIN / 10;
    expiredOffer.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;
    expiredOffer.creationHeight = expiryHeight - expiredOffer.expiry;
    expiredOffer.creationTx = NextValTestTx();
    auto offerRes = mnview.ICXMakeOffer(expiredOffer);
    BOOST_REQUIRE_MESSAGE(offerRes.ok, offerRes.msg);
    const CScript offerTxAddr(expiredOffer.creationTx.begin(), expiredOffer.creationTx.end());
    BOOST_REQUIRE(mnview.AddBalance(offerTxAddr, {DCT_ID{0}, expiredOffer.takerFee}).ok);

    // 3. Expired DFC HTLC on a second TYPE_INTERNAL order (no EXT HTLC) -> credits makerDeposit & refunds HTLC amount
    CICXOrderView::CICXOrderImpl internalOrder2;
    internalOrder2.orderType = CICXOrder::TYPE_INTERNAL;
    internalOrder2.idToken = btcId;
    internalOrder2.ownerAddress = maker;
    internalOrder2.amountFrom = 5 * COIN;
    internalOrder2.amountToFill = 5 * COIN;
    internalOrder2.orderPrice = COIN;
    internalOrder2.creationHeight = 4000;
    internalOrder2.expiry = CICXOrder::DEFAULT_EXPIRY;
    internalOrder2.creationTx = NextValTestTx();
    BOOST_REQUIRE(mnview.ICXCreateOrder(internalOrder2).ok);

    CICXOrderView::CICXMakeOfferImpl offer2;
    offer2.orderTx = internalOrder2.creationTx;
    offer2.amount = 3 * COIN;
    offer2.ownerAddress = taker;
    offer2.takerFee = COIN / 5;
    offer2.creationHeight = 4100;
    offer2.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY + 2000;
    offer2.creationTx = NextValTestTx();
    BOOST_REQUIRE(mnview.ICXMakeOffer(offer2).ok);

    CICXOrderView::CICXSubmitDFCHTLCImpl dfcHtlc;
    dfcHtlc.offerTx = offer2.creationTx;
    dfcHtlc.amount = 3 * COIN;
    dfcHtlc.hash = NextValTestTx();
    dfcHtlc.timeout = 200;
    dfcHtlc.creationHeight = expiryHeight - CICXMakeOffer::MAKER_DEPOSIT_REFUND_TIMEOUT;
    dfcHtlc.creationTx = NextValTestTx();
    BOOST_REQUIRE(mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);
    const CScript dfcHtlcAddr(dfcHtlc.creationTx.begin(), dfcHtlc.creationTx.end());
    BOOST_REQUIRE(mnview.AddBalance(dfcHtlcAddr, {btcId, dfcHtlc.amount}).ok);

    // 4. Expired EXT HTLC on TYPE_EXTERNAL order (no DFC HTLC) -> credits makerDeposit to order owner & closes HTLC
    CICXOrderView::CICXOrderImpl extOrder;
    extOrder.orderType = CICXOrder::TYPE_EXTERNAL;
    extOrder.idToken = btcId;
    extOrder.ownerAddress = maker;
    extOrder.amountFrom = 4 * COIN;
    extOrder.amountToFill = 4 * COIN;
    extOrder.orderPrice = COIN;
    extOrder.creationHeight = 4000;
    extOrder.expiry = CICXOrder::DEFAULT_EXPIRY;
    extOrder.creationTx = NextValTestTx();
    BOOST_REQUIRE(mnview.ICXCreateOrder(extOrder).ok);

    CICXOrderView::CICXMakeOfferImpl extOffer;
    extOffer.orderTx = extOrder.creationTx;
    extOffer.amount = 4 * COIN;
    extOffer.ownerAddress = taker;
    extOffer.takerFee = COIN / 4;
    extOffer.creationHeight = 4100;
    extOffer.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY + 2000;
    extOffer.creationTx = NextValTestTx();
    BOOST_REQUIRE(mnview.ICXMakeOffer(extOffer).ok);

    CKey extOwnerKey;
    std::vector<unsigned char> extSecret(32, 0x39);
    extOwnerKey.Set(extSecret.begin(), extSecret.end(), true);

    CICXOrderView::CICXSubmitEXTHTLCImpl extHtlc;
    extHtlc.offerTx = extOffer.creationTx;
    extHtlc.amount = 4 * COIN;
    extHtlc.hash = NextValTestTx();
    extHtlc.htlcscriptAddress = "bc1qtest";
    extHtlc.ownerPubkey = extOwnerKey.GetPubKey();
    extHtlc.timeout = 200;
    extHtlc.creationHeight = expiryHeight - CICXMakeOffer::MAKER_DEPOSIT_REFUND_TIMEOUT;
    extHtlc.creationTx = NextValTestTx();
    BOOST_REQUIRE(mnview.ICXSubmitEXTHTLC(extHtlc).ok);

    // Execute ProcessDeFiEvent at expiryHeight
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(expiryHeight);
        idx.nTime = 1700020000;
        const CreationTxs creationTxs;
        BlockContext blockCtx{expiryHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    // Verify order 1 refunded & closed
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, btcId).nValue, 10 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(orderTxAddr, btcId).nValue, 0);
    BOOST_CHECK(mnview.GetICXOrderStatus({internalOrder.idToken, internalOrder.creationTx}) ==
                CICXOrder::STATUS_EXPIRED);

    // Verify offer 1 takerFee refunded & closed
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, DCT_ID{0}).nValue, expiredOffer.takerFee);
    BOOST_CHECK_EQUAL(mnview.GetBalance(offerTxAddr, DCT_ID{0}).nValue, 0);

    // Verify DFC HTLC refunded to internalOrder2 txidaddr & maker received deposits from both HTLCs
    const CScript order2TxAddr(internalOrder2.creationTx.begin(), internalOrder2.creationTx.end());
    BOOST_CHECK_EQUAL(mnview.GetBalance(order2TxAddr, btcId).nValue, 3 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(dfcHtlcAddr, btcId).nValue, 0);
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, DCT_ID{0}).nValue, offer2.takerFee + extOffer.takerFee);
}

BOOST_AUTO_TEST_CASE(process_oracle_events_fixed_interval_price_rollover) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF11FortCanningHeight = 100;

    // Appoint two oracles feeding TSLA/USD
    const COracleId oracle1 = NextValTestTx();
    const COracleId oracle2 = NextValTestTx();
    COracle o1;
    o1.oracleAddress = MakeOwnerScript(0x41);
    o1.weightage = 10;
    o1.availablePairs.insert({"TSLA", "USD"});
    BOOST_REQUIRE(mnview.AppointOracle(oracle1, o1).ok);

    COracle o2;
    o2.oracleAddress = MakeOwnerScript(0x42);
    o2.weightage = 10;
    o2.availablePairs.insert({"TSLA", "USD"});
    BOOST_REQUIRE(mnview.AppointOracle(oracle2, o2).ok);

    const int64_t t0 = 1700030000;
    CTokenPrices prices1{{"TSLA", {{"USD", 200 * COIN}}}};
    CTokenPrices prices2{{"TSLA", {{"USD", 220 * COIN}}}};
    BOOST_REQUIRE(mnview.SetOracleData(oracle1, t0, prices1).ok);
    BOOST_REQUIRE(mnview.SetOracleData(oracle2, t0, prices2).ok);

    CFixedIntervalPrice fip;
    fip.priceFeedId = {"TSLA", "USD"};
    fip.priceRecord[0] = 90 * COIN;
    fip.priceRecord[1] = 100 * COIN;
    fip.timestamp = t0 - 60;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fip).ok);

    const uint32_t interval = mnview.GetIntervalBlock();
    const uint32_t h1 = ((100 / interval) + 1) * interval;

    // 1. Live oracle prices available -> active becomes old next (100), next becomes aggregate (210)
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(h1);
        idx.nTime = t0 + 10;
        const CreationTxs creationTxs;
        BlockContext blockCtx{h1, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }
    auto res1 = mnview.GetFixedIntervalPrice({"TSLA", "USD"});
    BOOST_REQUIRE_MESSAGE(res1.ok, res1.msg);
    BOOST_CHECK_EQUAL(res1.val->priceRecord[0], 100 * COIN);
    BOOST_CHECK_EQUAL(res1.val->priceRecord[1], 210 * COIN);

    // 2. Stale oracle prices -> active becomes 210, next becomes -1
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(h1 + interval);
        idx.nTime = t0 + 7200;  // beyond oracle staleness window
        const CreationTxs creationTxs;
        BlockContext blockCtx{h1 + interval, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }
    auto res2 = mnview.GetFixedIntervalPrice({"TSLA", "USD"});
    BOOST_REQUIRE_MESSAGE(res2.ok, res2.msg);
    BOOST_CHECK_EQUAL(res2.val->priceRecord[0], 210 * COIN);
    BOOST_CHECK_EQUAL(res2.val->priceRecord[1], -1);
}

BOOST_AUTO_TEST_CASE(process_gov_events_and_token_to_govvar_migration) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    // ATTRIBUTES::Validate checks view.GetLastHeight() against global Params().GetConsensus() heights
    mnview.SetLastHeight(consensus.DF24Height);

    // 1. ProcessTokenToGovVar at DF16FortCanningCrunchHeight + 1
    const DCT_ID loanTokId = CreateValToken(mnview, "AMZN", /*isDAT=*/true, /*isLoan=*/true);
    const DCT_ID collTokId = CreateValToken(mnview, "ETH", /*isDAT=*/true, /*isLoan=*/false);

    // Seed fixed interval prices so ATTRIBUTES::Validate passes for FixedIntervalPriceId
    CFixedIntervalPrice fipLoan;
    fipLoan.priceFeedId = {"AMZN", "USD"};
    fipLoan.priceRecord[0] = 100 * COIN;
    fipLoan.priceRecord[1] = 100 * COIN;
    fipLoan.timestamp = 1700040000;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipLoan).ok);

    CFixedIntervalPrice fipColl;
    fipColl.priceFeedId = {"ETH", "USD"};
    fipColl.priceRecord[0] = 2000 * COIN;
    fipColl.priceRecord[1] = 2000 * COIN;
    fipColl.timestamp = 1700040000;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipColl).ok);

    // Appoint oracle with both pairs so Validate() accepts FixedIntervalPriceId
    COracle oracle;
    oracle.oracleAddress = MakeOwnerScript(0x45);
    oracle.weightage = 10;
    oracle.availablePairs.insert({"AMZN", "USD"});
    oracle.availablePairs.insert({"ETH", "USD"});
    BOOST_REQUIRE(mnview.AppointOracle(NextValTestTx(), oracle).ok);

    CLoanSetLoanTokenImplementation loanTok;
    loanTok.symbol = "AMZN";
    loanTok.name = "AMZN";
    loanTok.fixedIntervalPriceId = {"AMZN", "USD"};
    loanTok.mintable = true;
    loanTok.interest = 2 * COIN;
    loanTok.creationTx = NextValTestTx();
    loanTok.creationHeight = 150;
    BOOST_REQUIRE(mnview.SetLoanToken(loanTok, loanTokId).ok);

    CLoanSetCollateralTokenImplementation collTok;
    collTok.idToken = collTokId;
    collTok.factor = COIN;
    collTok.fixedIntervalPriceId = {"ETH", "USD"};
    collTok.activateAfterBlock = 150;
    collTok.creationTx = NextValTestTx();
    collTok.creationHeight = 150;
    BOOST_REQUIRE(mnview.CreateLoanCollateralToken(collTok).ok);

    // Ensure ATTRIBUTES variable exists in DB before migration
    {
        auto attrs = mnview.GetAttributes();
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = consensus.DF16FortCanningCrunchHeight + 1;
        idx.nTime = 1700040010;
        const CreationTxs creationTxs;
        BlockContext blockCtx{static_cast<uint32_t>(idx.nHeight),
                              static_cast<uint64_t>(idx.nTime),
                              consensus,
                              &mnview,
                              /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    auto migratedAttrs = mnview.GetAttributes();
    BOOST_CHECK(migratedAttrs->GetValue(
        CDataStructureV0{AttributeTypes::Token, loanTokId.v, TokenKeys::LoanMintingEnabled}, false));
    BOOST_CHECK(migratedAttrs->GetValue(
        CDataStructureV0{AttributeTypes::Token, collTokId.v, TokenKeys::LoanCollateralEnabled}, false));
    int remainingLegacyLoanTokens = 0;
    mnview.ForEachLoanToken([&](const DCT_ID &id, const CLoanSetLoanToken &) {
        if (id == loanTokId) {
            ++remainingLegacyLoanTokens;
        }
        return true;
    });
    BOOST_CHECK_EQUAL(remainingLegacyLoanTokens, 0);

    // 2. ProcessGovEvents at DF24Height: stored ATTRIBUTES + non-ATTRIBUTES gov var + unset gov var
    const uint32_t govHeight = static_cast<uint32_t>(consensus.DF24Height);
    {
        auto pendingAttrs = std::make_shared<ATTRIBUTES>();
        pendingAttrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::CFPPayout}, true);

        auto pendingPenalty = GovVariable::Create("LP_DAILY_DFI_REWARD");
        BOOST_REQUIRE(pendingPenalty);
        auto *lpVar = dynamic_cast<LP_DAILY_DFI_REWARD *>(pendingPenalty.get());
        BOOST_REQUIRE(lpVar);
        lpVar->dailyReward = 12345 * COIN;

        BOOST_REQUIRE(mnview.SetStoredVariables({pendingAttrs, pendingPenalty}, govHeight).ok);

        // Also seed a key to be unset at govHeight
        auto curAttrs = mnview.GetAttributes();
        curAttrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovernanceEnabled},
                           true);
        BOOST_REQUIRE(mnview.SetVariable(*curAttrs).ok);

        CGovView::UnsetGovVars unsetVars;
        unsetVars["ATTRIBUTES"] = {"v0/params/feature/gov"};
        BOOST_REQUIRE(mnview.SetUnsetStoredVariables(unsetVars, govHeight).ok);
    }

    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(govHeight);
        idx.nTime = 1700040100;
        const CreationTxs creationTxs;
        BlockContext blockCtx{govHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    auto afterGov = mnview.GetAttributes();
    BOOST_CHECK(afterGov->GetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::CFPPayout},
                                   false));
    BOOST_CHECK(
        !afterGov->CheckKey(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovernanceEnabled}));
    BOOST_CHECK(mnview.GetStoredVariables(govHeight).empty());
    BOOST_CHECK(mnview.GetUnsetStoredVariables(govHeight).empty());
}

BOOST_AUTO_TEST_CASE(process_loan_events_null_task_pool_with_collateral_vault) {
    LOCK(cs_main);
    BOOST_REQUIRE(!DfTxTaskPool);

    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF11FortCanningHeight = 100;
    consensus.DF25Height = 1000;
    mnview.SetLastHeight(consensus.DF24Height);

    const DCT_ID dfiId{0};
    const DCT_ID dusdId = CreateValToken(mnview, "DUSD", /*isDAT=*/true, /*isLoan=*/true);

    const int64_t t0 = 1700050000;
    CFixedIntervalPrice fipDfi;
    fipDfi.priceFeedId = {"DFI", "USD"};
    fipDfi.priceRecord[0] = COIN;
    fipDfi.priceRecord[1] = COIN;
    fipDfi.timestamp = t0;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipDfi).ok);

    CFixedIntervalPrice fipDusd;
    fipDusd.priceFeedId = {"DUSD", "USD"};
    fipDusd.priceRecord[0] = COIN;
    fipDusd.priceRecord[1] = COIN;
    fipDusd.timestamp = t0;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipDusd).ok);

    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DFI", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::LoanCollateralFactor}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, COIN);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    CLoanSchemeMessage defaultScheme;
    defaultScheme.identifier = "MIN150";
    defaultScheme.ratio = 150;
    defaultScheme.rate = 5 * COIN;
    defaultScheme.updateHeight = 0;
    BOOST_REQUIRE(mnview.StoreLoanScheme(defaultScheme).ok);
    BOOST_REQUIRE(mnview.StoreDefaultLoanScheme("MIN150").ok);

    const uint32_t ratioStep = consensus.blocksCollateralizationRatioCalculation();
    const uint32_t liqHeight = ((static_cast<uint32_t>(consensus.DF25Height) / ratioStep) + 1) * ratioStep;

    // Undercollateralized vault: 100 DFI vs 90 DUSD -> 111% < 150%
    const CVaultId vaultId = NextValTestTx();
    CVaultData vault;
    vault.ownerAddress = MakeOwnerScript(0x62);
    vault.schemeId = "MIN150";
    vault.isUnderLiquidation = false;
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {dfiId, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 90 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddMintedTokens(dusdId, 90 * COIN).ok);
    BOOST_REQUIRE(mnview.IncreaseInterest(liqHeight - 10, vaultId, "MIN150", dusdId, COIN, 90 * COIN).ok);

    // Must complete synchronously without TaskGroup underflow, hang, or null DfTxTaskPool dereference
    CBlock block;
    CBlockIndex idx;
    uint256 bhash = NextValTestTx();
    idx.phashBlock = &bhash;
    idx.nHeight = static_cast<int>(liqHeight);
    idx.nTime = t0 + 10;
    const CreationTxs creationTxs;
    BlockContext blockCtx{liqHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
    ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);

    auto liqVault = mnview.GetVault(vaultId);
    BOOST_REQUIRE(liqVault.has_value());
    BOOST_CHECK(liqVault->isUnderLiquidation);

    auto auction = mnview.GetAuction(vaultId, liqHeight);
    BOOST_REQUIRE(auction.has_value());
    BOOST_CHECK_GE(auction->batchCount, 1u);
}

BOOST_AUTO_TEST_CASE(process_loan_events_schemes_liquidation_and_auctions) {
    LOCK(cs_main);
    ScopedTaskPool taskPool;
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF11FortCanningHeight = 100;
    consensus.DF25Height = 1000;
    mnview.SetLastHeight(consensus.DF24Height);

    const DCT_ID dfiId{0};
    const DCT_ID dusdId = CreateValToken(mnview, "DUSD", /*isDAT=*/true, /*isLoan=*/true);

    // Seed DFI/USD and DUSD/USD fixed interval prices (live)
    const int64_t t0 = 1700050000;
    CFixedIntervalPrice fipDfi;
    fipDfi.priceFeedId = {"DFI", "USD"};
    fipDfi.priceRecord[0] = COIN;
    fipDfi.priceRecord[1] = COIN;
    fipDfi.timestamp = t0;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipDfi).ok);

    CFixedIntervalPrice fipDusd;
    fipDusd.priceFeedId = {"DUSD", "USD"};
    fipDusd.priceRecord[0] = COIN;
    fipDusd.priceRecord[1] = COIN;
    fipDusd.timestamp = t0;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipDusd).ok);

    // Configure DFI as collateral token and DUSD as loan token in ATTRIBUTES
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DFI", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::LoanCollateralFactor}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, COIN);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    // Create default loan scheme MIN150 and temporary scheme TEMP200
    CLoanSchemeMessage defaultScheme;
    defaultScheme.identifier = "MIN150";
    defaultScheme.ratio = 150;
    defaultScheme.rate = 5 * COIN;
    defaultScheme.updateHeight = 0;
    BOOST_REQUIRE(mnview.StoreLoanScheme(defaultScheme).ok);
    BOOST_REQUIRE(mnview.StoreDefaultLoanScheme("MIN150").ok);

    CLoanSchemeMessage tempScheme;
    tempScheme.identifier = "TEMP200";
    tempScheme.ratio = 200;
    tempScheme.rate = 3 * COIN;
    tempScheme.updateHeight = 0;
    BOOST_REQUIRE(mnview.StoreLoanScheme(tempScheme).ok);

    // Pick height divisible by blocksCollateralizationRatioCalculation and >= DF25Height
    const uint32_t ratioStep = consensus.blocksCollateralizationRatioCalculation();
    const uint32_t liqHeight = ((static_cast<uint32_t>(consensus.DF25Height) / ratioStep) + 1) * ratioStep;

    // Schedule delayed update of MIN150 and delayed destruction of TEMP200 at liqHeight
    CLoanSchemeMessage updatedDefault = defaultScheme;
    updatedDefault.rate = 4 * COIN;
    updatedDefault.updateHeight = liqHeight;
    BOOST_REQUIRE(mnview.StoreDelayedLoanScheme(updatedDefault).ok);

    CDestroyLoanSchemeMessage destroyTemp;
    destroyTemp.identifier = "TEMP200";
    destroyTemp.destroyHeight = liqHeight;
    BOOST_REQUIRE(mnview.StoreDelayedDestroyScheme(destroyTemp).ok);

    // Vault 1: uses TEMP200 (migrated to MIN150 on destroy) and is undercollateralized (100 DFI vs 90 DUSD -> 111% < 150%)
    const CVaultId vaultId = NextValTestTx();
    CVaultData vault;
    BOOST_CHECK(!vault.isUnderLiquidation);
    vault.ownerAddress = MakeOwnerScript(0x61);
    vault.schemeId = "TEMP200";
    vault.isUnderLiquidation = false;
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {dfiId, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 90 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddMintedTokens(dusdId, 90 * COIN).ok);
    BOOST_REQUIRE(mnview.IncreaseInterest(liqHeight - 10, vaultId, "TEMP200", dusdId, COIN, 90 * COIN).ok);

    // 1. Run ProcessDeFiEvent at liqHeight -> updates scheme, destroys TEMP200, migrates vault, liquidates vault into auction
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(liqHeight);
        idx.nTime = t0 + 10;
        const CreationTxs creationTxs;
        BlockContext blockCtx{liqHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    BOOST_CHECK(!mnview.GetLoanScheme("TEMP200").has_value());
    auto updatedSchemeRes = mnview.GetLoanScheme("MIN150");
    BOOST_REQUIRE(updatedSchemeRes.has_value());
    BOOST_CHECK_EQUAL(updatedSchemeRes->rate, 4 * COIN);

    auto liqVault = mnview.GetVault(vaultId);
    BOOST_REQUIRE(liqVault.has_value());
    BOOST_CHECK_EQUAL(liqVault->schemeId, "MIN150");
    BOOST_CHECK(liqVault->isUnderLiquidation);

    auto auction = mnview.GetAuction(vaultId, liqHeight);
    BOOST_REQUIRE(auction.has_value());
    BOOST_REQUIRE_GE(auction->batchCount, 1u);
    const uint32_t auctionEndHeight = auction->liquidationHeight;

    // 2. Expire auction with NO bid -> loan & collateral returned to vault, auction erased
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(auctionEndHeight);
        idx.nTime = t0 + 20;
        const CreationTxs creationTxs;
        BlockContext blockCtx{auctionEndHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    auto restoredVault = mnview.GetVault(vaultId);
    BOOST_REQUIRE(restoredVault.has_value());
    BOOST_CHECK(!restoredVault->isUnderLiquidation);
    auto restoredColl = mnview.GetVaultCollaterals(vaultId);
    BOOST_REQUIRE(restoredColl.has_value());
    BOOST_CHECK_EQUAL(restoredColl->balances[dfiId], 100 * COIN);

    // 3. Expire auction WITH a winning bid (> penaltyAmount) -> collateral to bidder, penalty burned via DEX, excess to vault
    const DCT_ID lpId = CreateValToken(mnview, "DUSD-DFI", /*isDAT=*/true, /*isLoan=*/false, /*isLPS=*/true);
    CPoolPair pool;
    pool.idTokenA = dusdId;
    pool.idTokenB = dfiId;
    pool.commission = COIN / 500;
    pool.ownerAddress = MakeOwnerScript(0x62);
    pool.status = true;
    pool.creationTx = NextValTestTx();
    pool.creationHeight = 10;
    BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);
    // Update reserves & totalLiquidity via second SetPoolPair call (populates ByReserves / ByTotalLiquidity)
    pool.reserveA = 10000 * COIN;
    pool.reserveB = 10000 * COIN;
    pool.totalLiquidity = 10000 * COIN;
    BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);

    const CVaultId vault2Id = NextValTestTx();
    CVaultData vault2;
    vault2.ownerAddress = MakeOwnerScript(0x63);
    vault2.schemeId = "MIN150";
    vault2.isUnderLiquidation = true;
    BOOST_REQUIRE(mnview.StoreVault(vault2Id, vault2).ok);

    const uint32_t bidEndHeight = auctionEndHeight + 17;  // not divisible by ratioStep
    CAuctionBatch batch;
    batch.collaterals.balances[dfiId] = 200 * COIN;
    batch.loanAmount = {dusdId, 100 * COIN};
    batch.loanInterest = 2 * COIN;
    BOOST_REQUIRE(mnview.AddMintedTokens(dusdId, 100 * COIN).ok);
    BOOST_REQUIRE(mnview.StoreAuctionBatch({vault2Id, 0}, batch).ok);
    BOOST_REQUIRE(mnview.StoreAuction(vault2Id, CAuctionData{1, bidEndHeight, COIN / 20}).ok);  // 5% penalty

    const CScript bidder = MakeOwnerScript(0x64);
    BOOST_REQUIRE(mnview.StoreAuctionBid({vault2Id, 0}, {bidder, {dusdId, 120 * COIN}}).ok);

    const CAmount burnDfiBefore = mnview.GetBalance(consensus.burnAddress, dfiId).nValue;
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(bidEndHeight);
        idx.nTime = t0 + 30;
        const CreationTxs creationTxs;
        BlockContext blockCtx{bidEndHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    BOOST_CHECK_EQUAL(mnview.GetBalance(bidder, dfiId).nValue, 200 * COIN);
    BOOST_CHECK_GT(mnview.GetBalance(consensus.burnAddress, dfiId).nValue, burnDfiBefore);
    auto vault2After = mnview.GetVault(vault2Id);
    BOOST_REQUIRE(vault2After.has_value());
    BOOST_CHECK(!vault2After->isUnderLiquidation);
    auto vault2Coll = mnview.GetVaultCollaterals(vault2Id);
    BOOST_REQUIRE(vault2Coll.has_value());
    BOOST_CHECK_GT(vault2Coll->balances[dfiId], 0);
}

BOOST_AUTO_TEST_CASE(process_futures_liquidity_dusd_and_negative_interest) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF15FortCanningRoadHeight = 100;
    consensus.DF17FortCanningSpringHeight = 100;
    consensus.DF23Height = 200;

    const DCT_ID dfiId{0};
    const DCT_ID dusdId = CreateValToken(mnview, "DUSD", /*isDAT=*/true, /*isLoan=*/true);
    const DCT_ID tslaId = CreateValToken(mnview, "TSLA", /*isDAT=*/true, /*isLoan=*/true);
    const DCT_ID noPriceId = CreateValToken(mnview, "NOPRICE", /*isDAT=*/true, /*isLoan=*/true);

    // Live oracle prices for TSLA/USD and DFI/USD; none for NOPRICE/USD
    const int64_t t0 = 1700060000;
    CFixedIntervalPrice fipTsla;
    fipTsla.priceFeedId = {"TSLA", "USD"};
    fipTsla.priceRecord[0] = 200 * COIN;
    fipTsla.priceRecord[1] = 200 * COIN;
    fipTsla.timestamp = t0;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipTsla).ok);

    CFixedIntervalPrice fipDfi;
    fipDfi.priceFeedId = {"DFI", "USD"};
    fipDfi.priceRecord[0] = 2 * COIN;
    fipDfi.priceRecord[1] = 2 * COIN;
    fipDfi.timestamp = t0;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipDfi).ok);

    // Pool pair TSLA-DUSD for LiquidityForFuturesLimit sampling
    const DCT_ID lpId = CreateValToken(mnview, "TSLA-DUSD", /*isDAT=*/true, /*isLoan=*/false, /*isLPS=*/true);
    CPoolPair pool;
    pool.idTokenA = tslaId;
    pool.idTokenB = dusdId;
    pool.commission = COIN / 1000;
    pool.ownerAddress = MakeOwnerScript(0x71);
    pool.status = true;
    pool.creationTx = NextValTestTx();
    pool.creationHeight = 10;
    BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);
    pool.reserveA = 500 * COIN;
    pool.reserveB = 100000 * COIN;
    pool.totalLiquidity = 1000 * COIN;
    BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);

    // Configure attributes for loan tokens, DFIP2203, DFIP2211F, and DFIP2206F
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, CAmount{0});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"TSLA", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingInterest}, CAmount{0});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, noPriceId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"NOPRICE", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, noPriceId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, noPriceId.v, TokenKeys::LoanMintingInterest},
                        CAmount{0});

        // DFIP2203
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::Active}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::BlockPeriod}, CAmount{10});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::RewardPct},
                        CAmount{COIN / 20});  // 5%
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::StartBlock}, CAmount{200});

        // DFIP2211F (liquidity sampling)
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2211F, DFIPKeys::Active}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2211F, DFIPKeys::BlockPeriod}, CAmount{10});
        attrs->SetValue(
            CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2211F, DFIPKeys::LiquidityCalcSamplingPeriod},
            CAmount{10});

        // DFIP2206F (DFI -> DUSD futures)
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::Active}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::BlockPeriod}, CAmount{10});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::RewardPct},
                        CAmount{COIN / 20});  // 5%
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::StartBlock}, CAmount{200});

        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    const CScript user1 = MakeOwnerScript(0x72);
    const CScript user2 = MakeOwnerScript(0x73);
    const CScript user3 = MakeOwnerScript(0x74);
    const CScript user4 = MakeOwnerScript(0x75);

    const auto contract2203 = GetFutureSwapContractAddress(SMART_CONTRACT_DFIP_2203);
    BOOST_REQUIRE(contract2203);
    const auto contract2206 = GetFutureSwapContractAddress(SMART_CONTRACT_DFIP2206F);
    BOOST_REQUIRE(contract2206);

    // Also seed a vault with negative interest on DUSD (requires height >= DF18FortCanningGreatWorldHeight for V3 interest)
    const uint32_t negBaseH = static_cast<uint32_t>(Params().GetConsensus().DF18FortCanningGreatWorldHeight);
    const uint32_t settleH = ((negBaseH / 10) + 2) * 10;
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::StartBlock},
                        CAmount{static_cast<CAmount>(settleH - 10)});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::StartBlock},
                        CAmount{static_cast<CAmount>(settleH - 10)});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }
    consensus.DF23Height = static_cast<int>(settleH - 10);

    // 1. DUSD -> TSLA (settled), TSLA -> DUSD (settled), DUSD -> NOPRICE (refunded), DFI -> DUSD (settled)
    BOOST_REQUIRE(mnview.StoreFuturesUserValues({settleH, user1, 1}, {{dusdId, 420 * COIN}, tslaId.v}).ok);
    BOOST_REQUIRE(mnview.StoreFuturesUserValues({settleH, user2, 2}, {{tslaId, 2 * COIN}, dusdId.v}).ok);
    BOOST_REQUIRE(mnview.StoreFuturesUserValues({settleH, user3, 3}, {{dusdId, 50 * COIN}, noPriceId.v}).ok);
    BOOST_REQUIRE(mnview.AddBalance(*contract2203, {dusdId, 50 * COIN}).ok);
    BOOST_REQUIRE(mnview.StoreFuturesDUSD({settleH, user4, 4}, 10 * COIN).ok);

    const CVaultId negVaultId = NextValTestTx();
    CVaultData negVault;
    negVault.ownerAddress = MakeOwnerScript(0x76);
    negVault.schemeId = "NEG";
    CLoanSchemeMessage negScheme;
    negScheme.identifier = "NEG";
    negScheme.ratio = 150;
    negScheme.rate = 0;
    BOOST_REQUIRE(mnview.StoreLoanScheme(negScheme).ok);
    BOOST_REQUIRE(mnview.StoreVault(negVaultId, negVault).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(negVaultId, {dusdId, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.IncreaseInterest(settleH - 10, negVaultId, "NEG", dusdId, -5 * COIN, 100 * COIN).ok);

    const std::string prevNegInt = gArgs.GetArg("-negativeinterest", "0");
    gArgs.ForceSetArg("-negativeinterest", "1");

    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(settleH);
        idx.nTime = t0 + 10;
        const CreationTxs creationTxs;
        BlockContext blockCtx{settleH, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    gArgs.ForceSetArg("-negativeinterest", prevNegInt);

    // Verify DFIP2203 settlements & refund
    BOOST_CHECK_EQUAL(mnview.GetBalance(user1, tslaId).nValue, 2 * COIN);      // 420 / (200 * 1.05) = 2
    BOOST_CHECK_EQUAL(mnview.GetBalance(user2, dusdId).nValue, 380 * COIN);    // 2 * (200 * 0.95) = 380
    BOOST_CHECK_EQUAL(mnview.GetBalance(user3, dusdId).nValue, 50 * COIN);     // refunded

    // Verify DFIP2206F settlement: 10 * (2 * 0.95) = 19 DUSD
    BOOST_CHECK_EQUAL(mnview.GetBalance(user4, dusdId).nValue, 19 * COIN);

    // Verify ProcessNegativeInterest recorded NegativeIntCurrent
    {
        auto attrs = mnview.GetAttributes();
        CDataStructureV0 negKey{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::NegativeIntCurrent};
        auto negBal = attrs->GetValue(negKey, CBalances{});
        BOOST_CHECK_GT(negBal.balances[dusdId], 0);
    }

    // 2. DFIP2206F refund path when DFI/USD has no live price
    fipDfi.priceRecord[0] = -1;
    fipDfi.priceRecord[1] = -1;
    BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fipDfi).ok);

    const uint32_t refundH = settleH + 10;
    BOOST_REQUIRE(mnview.StoreFuturesDUSD({refundH, user4, 5}, 15 * COIN).ok);
    BOOST_REQUIRE(mnview.AddBalance(*contract2206, {dfiId, 15 * COIN}).ok);

    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(refundH);
        idx.nTime = t0 + 20;
        const CreationTxs creationTxs;
        BlockContext blockCtx{refundH, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }
    BOOST_CHECK_EQUAL(mnview.GetBalance(user4, dfiId).nValue, 15 * COIN);
}

BOOST_AUTO_TEST_CASE(futures_refund_failure_df25_retains_contract_and_balances) {
    LOCK(cs_main);
    auto &mutableConsensus = const_cast<Consensus::Params &>(Params().GetConsensus());
    struct RestoreConsensus {
        Consensus::Params &target;
        Consensus::Params saved;
        ~RestoreConsensus() { target = saved; }
    } restoreConsensus{mutableConsensus, mutableConsensus};
    mutableConsensus.DF15FortCanningRoadHeight = 100;
    mutableConsensus.DF17FortCanningSpringHeight = 100;
    mutableConsensus.DF23Height = 200;

    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    const int64_t t0 = 1700060000;
    const DCT_ID dfiId{0};
    const uint32_t settleH = static_cast<uint32_t>(mutableConsensus.DF24Height) + 50;

    const auto contract2206 = GetFutureSwapContractAddress(SMART_CONTRACT_DFIP2206F);
    BOOST_REQUIRE(contract2206);

    auto setup = [&](CCustomCSView &mnview, DCT_ID &dusdId, DCT_ID &noPriceId) {
        dusdId = CreateValToken(mnview, "DUSD", /*isDAT=*/true, /*isLoan=*/true);
        noPriceId = CreateValToken(mnview, "NOPRICE", /*isDAT=*/true, /*isLoan=*/true);
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, CAmount{0});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, noPriceId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"NOPRICE", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, noPriceId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, noPriceId.v, TokenKeys::LoanMintingInterest},
                        CAmount{0});

        // DFIP2203
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::Active}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::BlockPeriod}, CAmount{10});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::RewardPct}, CAmount{5000000});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2203, DFIPKeys::StartBlock},
                        CAmount{static_cast<CAmount>(settleH - 10)});
        // DFIP2206F (no live DFI/USD price forces refund path)
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::Active}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::BlockPeriod}, CAmount{10});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::RewardPct}, CAmount{5000000});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::DFIP2206F, DFIPKeys::StartBlock},
                        CAmount{static_cast<CAmount>(settleH - 10)});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
        BOOST_REQUIRE(mnview.GetLoanTokenByID(dusdId).has_value());
        BOOST_REQUIRE(mnview.GetLoanTokenByID(noPriceId).has_value());
    };

    auto hasFutures2203 = [](CCustomCSView &mnview, const CFuturesUserKey &target) {
        bool found = false;
        mnview.ForEachFuturesUserValues(
            [&](const CFuturesUserKey &k, const CFuturesUserValue &) {
                if (k.height == target.height && k.owner == target.owner && k.txn == target.txn) {
                    found = true;
                    return false;
                }
                return true;
            },
            {target.height, {}, std::numeric_limits<uint32_t>::max()});
        return found;
    };
    auto hasFutures2206 = [](CCustomCSView &mnview, const CFuturesUserKey &target) {
        bool found = false;
        mnview.ForEachFuturesDUSD(
            [&](const CFuturesUserKey &k, const CAmount &) {
                if (k.height == target.height && k.owner == target.owner && k.txn == target.txn) {
                    found = true;
                    return false;
                }
                return true;
            },
            {target.height, {}, std::numeric_limits<uint32_t>::max()});
        return found;
    };

    // 1. Below DF25Height: failed refund still erases contracts (legacy behavior preserved)
    {
        CCustomCSView mnview(*pcustomcsview);
        DCT_ID dusdId, noPriceId;
        setup(mnview, dusdId, noPriceId);

        mutableConsensus.DF25Height = static_cast<int>(settleH) + 1;
        const CFuturesUserKey k2203Pre{settleH, MakeOwnerScript(0x81), 1};
        const CFuturesUserKey k2206Pre{settleH, MakeOwnerScript(0x83), 2};
        // Intentionally leave contract2203 and contract2206 empty so SubBalance fails.
        BOOST_REQUIRE(mnview.StoreFuturesUserValues(k2203Pre, {{dusdId, 50 * COIN}, noPriceId.v}).ok);
        BOOST_REQUIRE(mnview.StoreFuturesDUSD(k2206Pre, 10 * COIN).ok);

        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(settleH);
        idx.nTime = t0;
        const CreationTxs creationTxs;
        BlockContext blockCtx{settleH, static_cast<uint64_t>(idx.nTime), mutableConsensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);

        BOOST_CHECK(!hasFutures2203(mnview, k2203Pre));
        BOOST_CHECK(!hasFutures2206(mnview, k2206Pre));
    }

    // 2. At/above DF25Height: failed refund retains contract and does NOT debit contract balance
    {
        CCustomCSView mnview(*pcustomcsview);
        DCT_ID dusdId, noPriceId;
        setup(mnview, dusdId, noPriceId);

        mutableConsensus.DF25Height = static_cast<int>(settleH);
        const CScript user2206Post = MakeOwnerScript(0x84);
        const CFuturesUserKey k2203Post{settleH, MakeOwnerScript(0x82), 3};
        const CFuturesUserKey k2206Post{settleH, user2206Post, 4};
        // Empty contract2203 -> SubBalance fails in ProcessFutures refund loop
        BOOST_REQUIRE(mnview.StoreFuturesUserValues(k2203Post, {{dusdId, 50 * COIN}, noPriceId.v}).ok);
        // Funded contract2206 + user2206Post at INT64_MAX -> AddBalance fails with overflow in ProcessFuturesDUSD
        const CAmount maxAmt = std::numeric_limits<CAmount>::max();
        BOOST_REQUIRE(mnview.StoreFuturesDUSD(k2206Post, 10 * COIN).ok);
        const CAmount contract2206Before = mnview.GetBalance(*contract2206, dfiId).nValue;
        BOOST_REQUIRE(mnview.AddBalance(*contract2206, {dfiId, 10 * COIN}).ok);
        mnview.WriteBy<CAccountsView::ByBalanceKey>(BalanceKey{user2206Post, dfiId}, maxAmt);
        const CAmount contract2206Seeded = contract2206Before + 10 * COIN;

        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(settleH);
        idx.nTime = t0 + 10;
        const CreationTxs creationTxs;
        BlockContext blockCtx{settleH, static_cast<uint64_t>(idx.nTime), mutableConsensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);

        BOOST_CHECK(hasFutures2203(mnview, k2203Post));
        BOOST_CHECK(hasFutures2206(mnview, k2206Post));
        // contract2206 was NOT debited because addView.AddBalance failed
        BOOST_CHECK_EQUAL(mnview.GetBalance(*contract2206, dfiId).nValue, contract2206Seeded);
        BOOST_CHECK_EQUAL(mnview.GetBalance(user2206Post, dfiId).nValue, maxAmt);
    }
}

BOOST_AUTO_TEST_CASE(process_proposal_events_voting_quorum_fee_redistribution_and_cfp_payout) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF20GrandCentralHeight = 100;
    consensus.DF22MetachainHeight = 200;

    // 1. Governance disabled: CommunityDevFunds transferred to foundationShareScript
    BOOST_REQUIRE(mnview.AddCommunityBalance(CommunityAccountType::CommunityDevFunds, 500 * COIN).ok);
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = 150;
        idx.nTime = 1700070000;
        const CreationTxs creationTxs;
        BlockContext blockCtx{150, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }
    BOOST_CHECK_EQUAL(mnview.GetCommunityBalance(CommunityAccountType::CommunityDevFunds), 0);
    BOOST_CHECK_GE(mnview.GetBalance(consensus.foundationShareScript, DCT_ID{0}).nValue, 500 * COIN);

    // 2. Enable governance, CFP payout, and fee redistribution
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::GovernanceEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::CFPPayout}, true);
        attrs->SetValue(
            CDataStructureV0{AttributeTypes::Governance, GovernanceIDs::Proposals, GovernanceKeys::FeeRedistribution},
            true);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    // Create 3 active masternodes with mintedBlocks > 0
    std::vector<uint256> mnIds;
    std::vector<CScript> mnOwners;
    for (int i = 0; i < 3; ++i) {
        CKey ownerKey, operKey;
        std::vector<unsigned char> s1(32, static_cast<unsigned char>(0x80 + i));
        std::vector<unsigned char> s2(32, static_cast<unsigned char>(0x90 + i));
        ownerKey.Set(s1.begin(), s1.end(), true);
        operKey.Set(s2.begin(), s2.end(), true);

        const uint256 mnId = NextValTestTx();
        CMasternode mn;
        mn.ownerType = 1;
        mn.ownerAuthAddress = ownerKey.GetPubKey().GetID();
        mn.operatorType = 1;
        mn.operatorAuthAddress = operKey.GetPubKey().GetID();
        mn.creationHeight = 10;
        mn.mintedBlocks = 5;
        mn.version = CMasternode::VERSION0;
        BOOST_REQUIRE(mnview.CreateMasternode(mnId, mn, 0).ok);

        mnIds.push_back(mnId);
        mnOwners.push_back(GetScriptForDestination(PKHash(mn.ownerAuthAddress)));
    }

    // Create 3 proposals and use their computed cycleEndHeight
    const uint32_t createH = 250;

    const CScript cfpRecipient = MakeOwnerScript(0x9a);

    // Proposal A: single-cycle CFP -> approved & paid out
    const CProposalId propA = NextValTestTx();
    {
        CCreateProposalMessage msg;
        msg.type = CProposalType::CommunityFundProposal;
        msg.address = cfpRecipient;
        msg.nAmount = 100 * COIN;
        msg.nCycles = 1;
        msg.title = "CFP Approved";
        msg.context = "https://example.org/cfp-a";
        BOOST_REQUIRE(mnview.CreateProposal(propA, createH, msg, 10 * COIN).ok);
        BOOST_REQUIRE(mnview.AddProposalVote(propA, mnIds[0], CProposalVoteType::VoteYes).ok);
        BOOST_REQUIRE(mnview.AddProposalVote(propA, mnIds[1], CProposalVoteType::VoteYes).ok);
    }

    // Proposal B: VOC with only Neutral votes -> rejected at DF22MetachainHeight
    const CProposalId propB = NextValTestTx();
    {
        CCreateProposalMessage msg;
        msg.type = CProposalType::VoteOfConfidence;
        msg.nCycles = 1;
        msg.title = "VOC Neutral";
        msg.context = "https://example.org/voc-b";
        BOOST_REQUIRE(mnview.CreateProposal(propB, createH, msg, 10 * COIN).ok);
        BOOST_REQUIRE(mnview.AddProposalVote(propB, mnIds[0], CProposalVoteType::VoteNeutral).ok);
        BOOST_REQUIRE(mnview.AddProposalVote(propB, mnIds[1], CProposalVoteType::VoteNeutral).ok);
    }

    // Proposal C: 2-cycle CFP with 3/3 Yes votes -> advances to cycle 2 & pays out cycle 1
    const CProposalId propC = NextValTestTx();
    {
        CCreateProposalMessage msg;
        msg.type = CProposalType::CommunityFundProposal;
        msg.address = cfpRecipient;
        msg.nAmount = 50 * COIN;
        msg.nCycles = 2;
        msg.title = "CFP MultiCycle";
        msg.context = "https://example.org/cfp-c";
        BOOST_REQUIRE(mnview.CreateProposal(propC, createH, msg, 10 * COIN).ok);
        BOOST_REQUIRE(mnview.AddProposalVote(propC, mnIds[0], CProposalVoteType::VoteYes).ok);
        BOOST_REQUIRE(mnview.AddProposalVote(propC, mnIds[1], CProposalVoteType::VoteYes).ok);
        BOOST_REQUIRE(mnview.AddProposalVote(propC, mnIds[2], CProposalVoteType::VoteYes).ok);
    }

    const auto propAInit = mnview.GetProposal(propA);
    BOOST_REQUIRE(propAInit.has_value());
    const uint32_t voteEndHeight = propAInit->cycleEndHeight;

    // Run ProcessDeFiEvent at voteEndHeight
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(voteEndHeight);
        idx.nTime = 1700071000;
        const CreationTxs creationTxs;
        BlockContext blockCtx{voteEndHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);
    }

    auto resA = mnview.GetProposal(propA);
    BOOST_REQUIRE(resA.has_value());
    BOOST_CHECK(resA->status == CProposalStatusType::Completed);

    auto resB = mnview.GetProposal(propB);
    BOOST_REQUIRE(resB.has_value());
    BOOST_CHECK(resB->status == CProposalStatusType::Rejected);

    auto resC = mnview.GetProposal(propC);
    BOOST_REQUIRE(resC.has_value());
    BOOST_CHECK(resC->status == CProposalStatusType::Voting);
    BOOST_CHECK_EQUAL(resC->cycle, 2);

    // Both CFP A (100) and CFP C cycle 1 (50) paid out to cfpRecipient
    BOOST_CHECK_EQUAL(mnview.GetBalance(cfpRecipient, DCT_ID{0}).nValue, 150 * COIN);
    // Voting masternodes received redistributed proposal fees
    BOOST_CHECK_GT(mnview.GetBalance(mnOwners[0], DCT_ID{0}).nValue, 0);
}

BOOST_AUTO_TEST_CASE(process_token_splits_positive_and_reverse_with_pool_and_vault) {
    LOCK(cs_main);
    ScopedTaskPool taskPool;
    CCustomCSView mnview(*pcustomcsview);

    Consensus::Params consensus = Params().GetConsensus();
    const uint32_t splitHeight = static_cast<uint32_t>(consensus.DF24Height) + 50;
    mnview.SetLastHeight(splitHeight - 1);

    const DCT_ID dfiId{0};
    const DCT_ID dusdId = CreateValToken(mnview, "DUSD", /*isDAT=*/true, /*isLoan=*/true);
    const DCT_ID tslaId = CreateValToken(mnview, "TSLA", /*isDAT=*/true, /*isLoan=*/true);
    const DCT_ID lpId = CreateValToken(mnview, "TSLA-DUSD", /*isDAT=*/true, /*isLoan=*/false, /*isLPS=*/true);

    // Appoint an oracle for TSLA/USD so VaultSplits can validate the price feed
    {
        COracle oracle;
        oracle.oracleAddress = MakeOwnerScript(0xa0);
        oracle.weightage = 10;
        oracle.availablePairs.insert({"TSLA", "USD"});
        const COracleId oracleId = NextValTestTx();
        BOOST_REQUIRE(mnview.AppointOracle(oracleId, oracle).ok);
        BOOST_REQUIRE(mnview.SetOracleData(oracleId, 1700079990, {{"TSLA", {{"USD", 200 * COIN}}}}).ok);

        CFixedIntervalPrice fip;
        fip.priceFeedId = {"TSLA", "USD"};
        fip.priceRecord[0] = 200 * COIN;
        fip.priceRecord[1] = 200 * COIN;
        fip.timestamp = 1700079990;
        BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fip).ok);
    }

    // Configure DUSD, TSLA loan token attributes and lock TSLA for split
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, CAmount{0});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"TSLA", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingInterest}, COIN);

        attrs->SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, tslaId.v}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Oracles, OracleIDs::Splits, splitHeight},
                        OracleSplits{{tslaId.v, int32_t{2}}});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    // Create TSLA-DUSD pool with reserves & LP holder
    const CScript lpHolder = MakeOwnerScript(0xa1);
    CPoolPair pool;
    pool.idTokenA = tslaId;
    pool.idTokenB = dusdId;
    pool.commission = COIN / 500;
    pool.ownerAddress = lpHolder;
    pool.status = true;
    pool.creationTx = NextValTestTx();
    pool.creationHeight = 10;
    BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);
    pool.reserveA = 100 * COIN;
    pool.reserveB = 20000 * COIN;
    pool.totalLiquidity = 1000 * COIN + CPoolPair::MINIMUM_LIQUIDITY;
    BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);
    BOOST_REQUIRE(mnview.AddBalance(lpHolder, {lpId, 1000 * COIN}).ok);

    // User balance of TSLA
    const CScript holder = MakeOwnerScript(0xa2);
    BOOST_REQUIRE(mnview.AddBalance(holder, {tslaId, 5 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddMintedTokens(tslaId, 115 * COIN).ok);

    // Vault holding TSLA loan + DFI collateral + interest
    CLoanSchemeMessage scheme;
    scheme.identifier = "MIN150";
    scheme.ratio = 150;
    scheme.rate = 5 * COIN;
    BOOST_REQUIRE(mnview.StoreLoanScheme(scheme).ok);

    const CVaultId vaultId = NextValTestTx();
    CVaultData vault;
    vault.ownerAddress = MakeOwnerScript(0xa3);
    vault.schemeId = "MIN150";
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {dfiId, 500 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {tslaId, 10 * COIN}).ok);
    BOOST_REQUIRE(mnview.IncreaseInterest(splitHeight - 10, vaultId, "MIN150", tslaId, COIN, 10 * COIN).ok);

    // 1. Positive 2x split via ProcessDeFiEventFallible
    const uint256 newTslaTx = NextValTestTx();
    const uint256 newLpTx = NextValTestTx();
    CreationTxs creationTxs;
    creationTxs[tslaId.v] = {newTslaTx, {{lpId, newLpTx}}};

    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(splitHeight);
        idx.nTime = 1700080000;
        BlockContext blockCtx{splitHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        auto res = ProcessDeFiEventFallible(block, &idx, Params(), creationTxs, blockCtx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // Old TSLA was renamed to TSLA/v1 and finalized
    auto oldTok = mnview.GetToken(tslaId);
    BOOST_REQUIRE(oldTok.has_value());
    BOOST_CHECK_EQUAL(oldTok->symbol, "TSLA/v1");
    BOOST_CHECK(oldTok->IsFinalized());

    // New TSLA created with 2x user balance and 2x vault loan
    auto newTokPair = mnview.GetToken("TSLA");
    BOOST_REQUIRE(newTokPair.has_value());
    const DCT_ID newTslaId = newTokPair->first;
    BOOST_CHECK_NE(newTslaId.v, tslaId.v);
    BOOST_CHECK_EQUAL(mnview.GetBalance(holder, newTslaId).nValue, 10 * COIN);
    auto vaultLoansAfter = mnview.GetLoanTokens(vaultId);
    BOOST_REQUIRE(vaultLoansAfter.has_value());
    BOOST_CHECK_EQUAL(vaultLoansAfter->balances[newTslaId], 20 * COIN);

    // Find new LP token id for reverse split
    auto newPoolPair = mnview.GetPoolPair(newTslaId, dusdId);
    BOOST_REQUIRE(newPoolPair.has_value());
    const DCT_ID newLpId = newPoolPair->first;
    BOOST_CHECK_EQUAL(newPoolPair->second.reserveA, 200 * COIN);

    // 2. Reverse -2x split on newTslaId at splitHeight + 1
    const uint32_t revSplitHeight = splitHeight + 1;
    mnview.SetLastHeight(splitHeight);
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, newTslaId.v}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Oracles, OracleIDs::Splits, revSplitHeight},
                        OracleSplits{{newTslaId.v, int32_t{-2}}});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    CreationTxs revCreationTxs;
    revCreationTxs[newTslaId.v] = {NextValTestTx(), {{newLpId, NextValTestTx()}}};
    {
        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(revSplitHeight);
        idx.nTime = 1700080100;
        BlockContext blockCtx{revSplitHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        auto res = ProcessDeFiEventFallible(block, &idx, Params(), revCreationTxs, blockCtx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    auto revTokPair = mnview.GetToken("TSLA");
    BOOST_REQUIRE(revTokPair.has_value());
    const DCT_ID revTslaId = revTokPair->first;
    BOOST_CHECK_NE(revTslaId.v, newTslaId.v);
    BOOST_CHECK_EQUAL(mnview.GetBalance(holder, revTslaId).nValue, 5 * COIN);
}

BOOST_AUTO_TEST_CASE(process_token_lock_upgrade_closes_auctions_loans_and_locks_balances) {
    LOCK(cs_main);
    ScopedTaskPool taskPool;
    CCustomCSView mnview(*pcustomcsview);

    Consensus::Params consensus = Params().GetConsensus();
    const uint32_t lockHeight = static_cast<uint32_t>(consensus.DF24Height) + 100;
    mnview.SetLastHeight(lockHeight - 1);

    const DCT_ID dfiId{0};
    const DCT_ID dusdId = CreateValToken(mnview, "DUSD", /*isDAT=*/true, /*isLoan=*/true);
    const DCT_ID tslaId = CreateValToken(mnview, "TSLA", /*isDAT=*/true, /*isLoan=*/true);

    // Seed fixed interval prices
    const int64_t t0 = 1700090000;
    for (const auto &[sym, px] : std::vector<std::pair<std::string, CAmount>>{
             {"DFI", COIN}, {"DUSD", COIN}, {"TSLA", 100 * COIN}}) {
        CFixedIntervalPrice fip;
        fip.priceFeedId = {sym, "USD"};
        fip.priceRecord[0] = px;
        fip.priceRecord[1] = px;
        fip.timestamp = t0;
        BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fip).ok);
    }

    // Configure loan tokens & schedule dTokenRestart at lockHeight with 10% kept (90% locked)
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DFI", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dfiId.v, TokenKeys::LoanCollateralFactor}, COIN);

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"DUSD", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanCollateralEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanCollateralFactor}, COIN);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, CAmount{0});

        // Also appoint oracle for DFI/USD, DUSD/USD, TSLA/USD
        COracle oracle;
        oracle.oracleAddress = MakeOwnerScript(0xb0);
        oracle.weightage = 10;
        oracle.availablePairs.insert({"DFI", "USD"});
        oracle.availablePairs.insert({"DUSD", "USD"});
        oracle.availablePairs.insert({"TSLA", "USD"});
        const COracleId oracleId = NextValTestTx();
        BOOST_REQUIRE(mnview.AppointOracle(oracleId, oracle).ok);
        BOOST_REQUIRE(mnview.SetOracleData(oracleId, t0, {{"DFI", {{"USD", COIN}}}, {"DUSD", {{"USD", COIN}}}, {"TSLA", {{"USD", 100 * COIN}}}}).ok);

        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::FixedIntervalPriceId},
                        CTokenCurrencyPair{"TSLA", "USD"});
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingEnabled}, true);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingInterest}, CAmount{0});

        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::dTokenRestart, lockHeight},
                        CAmount{COIN / 10});  // 10% unlocked, 90% locked
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    // Create DUSD-DFI and TSLA-DUSD pools with liquidity
    const CScript lpOwner = MakeOwnerScript(0xb1);
    const DCT_ID dusdDfiLp = CreateValToken(mnview, "DUSD-DFI", /*isDAT=*/true, /*isLoan=*/false, /*isLPS=*/true);
    {
        CPoolPair pool;
        pool.idTokenA = dusdId;
        pool.idTokenB = dfiId;
        pool.commission = COIN / 500;
        pool.ownerAddress = lpOwner;
        pool.status = true;
        pool.creationTx = NextValTestTx();
        pool.creationHeight = 10;
        BOOST_REQUIRE(mnview.SetPoolPair(dusdDfiLp, 10, pool).ok);
        pool.reserveA = 10000 * COIN;
        pool.reserveB = 10000 * COIN;
        pool.totalLiquidity = 10000 * COIN + CPoolPair::MINIMUM_LIQUIDITY;
        BOOST_REQUIRE(mnview.SetPoolPair(dusdDfiLp, 10, pool).ok);
        BOOST_REQUIRE(mnview.AddBalance(lpOwner, {dusdDfiLp, 10000 * COIN}).ok);
    }

    const DCT_ID tslaDusdLp = CreateValToken(mnview, "TSLA-DUSD", /*isDAT=*/true, /*isLoan=*/false, /*isLPS=*/true);
    {
        CPoolPair pool;
        pool.idTokenA = tslaId;
        pool.idTokenB = dusdId;
        pool.commission = COIN / 500;
        pool.ownerAddress = lpOwner;
        pool.status = true;
        pool.creationTx = NextValTestTx();
        pool.creationHeight = 10;
        BOOST_REQUIRE(mnview.SetPoolPair(tslaDusdLp, 10, pool).ok);
        pool.reserveA = 100 * COIN;
        pool.reserveB = 10000 * COIN;
        pool.totalLiquidity = 1000 * COIN + CPoolPair::MINIMUM_LIQUIDITY;
        BOOST_REQUIRE(mnview.SetPoolPair(tslaDusdLp, 10, pool).ok);
        BOOST_REQUIRE(mnview.AddBalance(lpOwner, {tslaDusdLp, 1000 * COIN}).ok);
    }

    // User balances of DUSD and TSLA
    const CScript user = MakeOwnerScript(0xb2);
    BOOST_REQUIRE(mnview.AddBalance(user, {dusdId, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(user, {tslaId, 10 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddMintedTokens(dusdId, 20200 * COIN).ok);
    BOOST_REQUIRE(mnview.AddMintedTokens(tslaId, 110 * COIN).ok);

    // Vault with DFI collateral & DUSD loan
    CLoanSchemeMessage scheme;
    scheme.identifier = "MIN150";
    scheme.ratio = 150;
    scheme.rate = 5 * COIN;
    BOOST_REQUIRE(mnview.StoreLoanScheme(scheme).ok);

    const CVaultId vaultId = NextValTestTx();
    CVaultData vault;
    vault.ownerAddress = MakeOwnerScript(0xb3);
    vault.schemeId = "MIN150";
    BOOST_REQUIRE(mnview.StoreVault(vaultId, vault).ok);
    BOOST_REQUIRE(mnview.AddVaultCollateral(vaultId, {dfiId, 500 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddLoanToken(vaultId, {dusdId, 50 * COIN}).ok);
    BOOST_REQUIRE(mnview.IncreaseInterest(lockHeight - 10, vaultId, "MIN150", dusdId, 0, 50 * COIN).ok);

    // Active auction to exercise ForceCloseAllAuctions
    const CVaultId auctionVaultId = NextValTestTx();
    CVaultData auctionVault;
    auctionVault.ownerAddress = MakeOwnerScript(0xb4);
    auctionVault.schemeId = "MIN150";
    auctionVault.isUnderLiquidation = true;
    BOOST_REQUIRE(mnview.StoreVault(auctionVaultId, auctionVault).ok);
    CAuctionBatch aBatch;
    aBatch.collaterals.balances[dfiId] = 100 * COIN;
    aBatch.loanAmount = {dusdId, 20 * COIN};
    aBatch.loanInterest = 0;
    BOOST_REQUIRE(mnview.StoreAuctionBatch({auctionVaultId, 0}, aBatch).ok);
    BOOST_REQUIRE(mnview.StoreAuction(auctionVaultId, CAuctionData{1, lockHeight + 50, COIN / 20}).ok);

    // Execute ProcessDeFiEventFallible at lockHeight with required DfTokenSplitMarker creation TXs in block.vtx
    {
        CBlock block;
        auto addLockSplitTx = [&](const uint32_t id, const bool isToken) {
            CDataStream metadata(DfTokenSplitMarker, SER_NETWORK, PROTOCOL_VERSION);
            const int64_t multiplier = COIN;
            metadata << (isToken ? uint32_t{0} : uint32_t{1}) << id << multiplier;

            CMutableTransaction mTx(CTransaction::CURRENT_VERSION);
            mTx.vin.resize(1);
            mTx.vin[0].prevout.SetNull();
            mTx.vin[0].scriptSig = CScript() << static_cast<int64_t>(lockHeight) << OP_0;
            mTx.vout.resize(1);
            mTx.vout[0].scriptPubKey = CScript() << OP_RETURN << ToByteVector(metadata);
            mTx.vout[0].nValue = 0;
            block.vtx.push_back(MakeTransactionRef(std::move(mTx)));
        };
        addLockSplitTx(dusdId.v, true);
        addLockSplitTx(tslaId.v, true);
        addLockSplitTx(dusdDfiLp.v, false);
        addLockSplitTx(tslaDusdLp.v, false);

        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(lockHeight);
        idx.nTime = t0 + 10;
        const CreationTxs creationTxs;
        BlockContext blockCtx{lockHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        auto res = ProcessDeFiEventFallible(block, &idx, Params(), creationTxs, blockCtx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // Verify token lock attributes were populated and SMART_CONTRACT_TOKENLOCK holds locked tokens
    auto afterAttrs = mnview.GetAttributes();
    const auto lockedTokens = afterAttrs->GetValue(
        CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::LockedTokens}, CBalances{});
    BOOST_CHECK(!lockedTokens.balances.empty());
    BOOST_CHECK_EQUAL(
        afterAttrs->GetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::TokenLockRatio},
                             CAmount{0}),
        COIN / 10);

    // Auction was force-closed and loan vault cleared
    auto closedAuctionVault = mnview.GetVault(auctionVaultId);
    BOOST_REQUIRE(closedAuctionVault.has_value());
    BOOST_CHECK(!closedAuctionVault->isUnderLiquidation);

    const CScript lockContract = consensus.smartContracts.at(SMART_CONTRACT_TOKENLOCK);
    auto newDusd = mnview.GetToken("DUSD");
    BOOST_REQUIRE(newDusd.has_value());
    BOOST_CHECK_GT(mnview.GetBalance(lockContract, newDusd->first).nValue, 0);
}

BOOST_AUTO_TEST_CASE(process_evm_queue_and_coinbase_xvm_validation) {
    LOCK(cs_main);
    ScopedTaskPool taskPool;
    CCustomCSView mnview(*pcustomcsview);

    Consensus::Params consensus = Params().GetConsensus();
    const uint32_t height = static_cast<uint32_t>(consensus.DF22MetachainHeight) + 5;
    const uint64_t timestamp = 1700100000;
    mnview.SetLastHeight(height - 1);

    // Enable EVM via ATTRIBUTES
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EVMEnabled}, true);
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
    }

    auto probeTmpl = CScopedTemplate::Create(height, "", 0u, timestamp, reinterpret_cast<std::size_t>(&mnview));
    if (!probeTmpl) {
        return;
    }

    // Construct a signed block header so ExtractMinterKey succeeds.
    CKey minterKey;
    std::vector<unsigned char> secret(32, 0x55);
    minterKey.Set(secret.begin(), secret.end(), /*fCompressedIn=*/true);

    auto makeSignedBlock = [&](const std::vector<CTxOut> &coinbaseOuts) {
        CBlock block;
        block.nVersion = 1;
        block.hashPrevBlock = NextValTestTx();
        block.nTime = static_cast<uint32_t>(timestamp);
        block.nBits = 0x207fffff;
        block.mintedBlocks = 1;

        CMutableTransaction cb(CTransaction::CURRENT_VERSION);
        cb.vin.resize(1);
        cb.vin[0].prevout.SetNull();
        cb.vin[0].scriptSig = CScript() << static_cast<int64_t>(height) << OP_0;
        cb.vout = coinbaseOuts;
        block.vtx.push_back(MakeTransactionRef(std::move(cb)));
        block.hashMerkleRoot = BlockMerkleRoot(block);

        BOOST_REQUIRE(minterKey.SignCompact(block.GetHashToSign(), block.sig));
        CKeyID extracted;
        BOOST_REQUIRE(block.ExtractMinterKey(extracted));
        return block;
    };

    const CScript minerScript = GetScriptForDestination(PKHash(minterKey.GetPubKey()));
    const bool prevMock = fMockNetwork;
    fMockNetwork = true;
    struct MockReset {
        bool prev;
        ~MockReset() { fMockNetwork = prev; }
    } mockReset{prevMock};

    // Helper to invoke ProcessDeFiEventFallible with a fresh EVM template
    auto runWithBlock = [&](CCustomCSView &view, const CBlock &block) -> Res {
        auto tmpl = CScopedTemplate::Create(height, "", 0u, timestamp, reinterpret_cast<std::size_t>(&view));
        BOOST_REQUIRE(tmpl != nullptr);
        CBlockIndex idx;
        uint256 bhash = block.GetHash();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(height);
        idx.nTime = static_cast<uint32_t>(timestamp);
        const CreationTxs creationTxs;
        BlockContext blockCtx{height, timestamp, consensus, &view, /*enabled=*/true, tmpl};
        return ProcessDeFiEventFallible(block, &idx, Params(), creationTxs, blockCtx);
    };

    // 1. Coinbase with < 2 outputs -> rejected by ProcessEVMQueue
    {
        CCustomCSView v(mnview);
        CBlock blk = makeSignedBlock({CTxOut(COIN, minerScript)});
        auto res = runWithBlock(v, blk);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Not enough outputs") != std::string::npos);
    }

    // 2. Coinbase with non-XVM second output -> XVM::TryFrom error
    {
        CCustomCSView v(mnview);
        CBlock blk = makeSignedBlock({CTxOut(COIN, minerScript), CTxOut(0, CScript() << OP_RETURN << std::vector<unsigned char>{0x01, 0x02})});
        auto res = runWithBlock(v, blk);
        BOOST_CHECK(!res.ok);
    }

    // Obtain expected EVM block hash & fees from probe template
    CrossBoundaryResult probeRes;
    const auto expectedBlock = evm_try_unsafe_construct_block_in_template(probeRes, probeTmpl->GetTemplate(), false);
    BOOST_REQUIRE_MESSAGE(probeRes.ok, probeRes.reason.c_str());
    const std::string expectedHash = uint256::FromByteArray(expectedBlock.block_hash).GetHex();

    // 3. ValidateCoinbaseXVMOutput mismatch: wrong blockHash, wrong burntFee, wrong priorityFee
    {
        CCustomCSView v(mnview);
        XVM badHash{0, EVM{0, uint256S("deadbeef").GetHex(), expectedBlock.total_burnt_fees, expectedBlock.total_priority_fees, ""}};
        CBlock blk = makeSignedBlock({CTxOut(COIN, minerScript), CTxOut(0, badHash.ToScript())});
        auto res = runWithBlock(v, blk);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Incorrect EVM block hash") != std::string::npos);
    }
    {
        CCustomCSView v(mnview);
        XVM badBurnt{0, EVM{0, expectedHash, expectedBlock.total_burnt_fees + 1, expectedBlock.total_priority_fees, ""}};
        CBlock blk = makeSignedBlock({CTxOut(COIN, minerScript), CTxOut(0, badBurnt.ToScript())});
        auto res = runWithBlock(v, blk);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Incorrect EVM burnt fee") != std::string::npos);
    }
    {
        CCustomCSView v(mnview);
        XVM badPrio{0, EVM{0, expectedHash, expectedBlock.total_burnt_fees, expectedBlock.total_priority_fees + 1, ""}};
        CBlock blk = makeSignedBlock({CTxOut(COIN, minerScript), CTxOut(0, badPrio.ToScript())});
        auto res = runWithBlock(v, blk);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("Incorrect EVM priority fee") != std::string::npos);
    }

    // 4. Matching XVM output succeeds, records DVM<->EVM block edges and CEvmBlockStatsLive
    {
        CCustomCSView v(mnview);
        XVM goodXvm{0, EVM{0, expectedHash, expectedBlock.total_burnt_fees, expectedBlock.total_priority_fees, ""}};
        CBlock blk = makeSignedBlock({CTxOut(COIN, minerScript), CTxOut(0, goodXvm.ToScript())});
        auto res = runWithBlock(v, blk);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        BOOST_CHECK(v.GetVMDomainBlockEdge(VMDomainEdge::DVMToEVM, blk.GetHash().GetHex()).ok);
        BOOST_CHECK(v.GetVMDomainBlockEdge(VMDomainEdge::EVMToDVM, expectedHash).ok);
    }

    // 5. DVM->EVM conservation invariant violation triggers error
    {
        CCustomCSView v(mnview);
        auto attrs = v.GetAttributes();
        CTransferDomainStatsLive tdStats;
        tdStats.dvmCurrent.Add({DCT_ID{0}, 10 * COIN});
        attrs->SetValue(CTransferDomainStatsLive::Key, tdStats);
        BOOST_REQUIRE(v.SetVariable(*attrs).ok);

        XVM goodXvm{0, EVM{0, expectedHash, expectedBlock.total_burnt_fees, expectedBlock.total_priority_fees, ""}};
        CBlock blk = makeSignedBlock({CTxOut(COIN, minerScript), CTxOut(0, goodXvm.ToScript())});
        auto res = runWithBlock(v, blk);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("More DFI moved from DVM to EVM") != std::string::npos);
    }
}

BOOST_AUTO_TEST_CASE(process_reward_events_distributes_custom_pool_rewards) {
    LOCK(cs_main);
    ScopedTaskPool taskPool;
    CCustomCSView mnview(*pcustomcsview);

    Consensus::Params consensus = Params().GetConsensus();
    const uint32_t height = static_cast<uint32_t>(consensus.DF11FortCanningHeight) + 20;
    mnview.SetLastHeight(height - 1);

    const DCT_ID dfiId{0};
    const DCT_ID tokA = CreateValToken(mnview, "RWD_A", /*isDAT=*/true, /*isLoan=*/false);
    const DCT_ID lpId = CreateValToken(mnview, "RWD_A-DFI", /*isDAT=*/true, /*isLoan=*/false, /*isLPS=*/true);

    const CScript poolOwner = MakeOwnerScript(0xc1);
    const CScript lpHolder = MakeOwnerScript(0xc2);

    CPoolPair pool;
    pool.idTokenA = tokA;
    pool.idTokenB = dfiId;
    pool.commission = COIN / 500;
    pool.ownerAddress = poolOwner;
    pool.status = true;
    pool.creationTx = NextValTestTx();
    pool.creationHeight = 10;
    BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);
    auto poolPtr = mnview.GetPoolPair(lpId);
    BOOST_REQUIRE(poolPtr.has_value());
    BOOST_REQUIRE(poolPtr->AddLiquidity(1000 * COIN, 1000 * COIN, [&](CAmount liq) {
        return mnview.AddBalance(lpHolder, {lpId, liq});
    }, /*slippageProtection=*/false).ok);
    BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, *poolPtr).ok);
    CBalances customRewards;
    customRewards.balances[tokA] = 5 * COIN;
    BOOST_REQUIRE(mnview.UpdatePoolPair(lpId, 10, true, COIN / 500, poolOwner, customRewards).ok);

    // Fund poolOwner for custom rewards and register lpHolder share
    BOOST_REQUIRE(mnview.AddBalance(poolOwner, {tokA, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.SetShare(lpId, lpHolder, 10).ok);
    BOOST_REQUIRE(mnview.AddCommunityBalance(CommunityAccountType::IncentiveFunding, 1000 * COIN).ok);

    CBlock block;
    CBlockIndex idx;
    uint256 bhash = NextValTestTx();
    idx.phashBlock = &bhash;
    idx.nHeight = static_cast<int>(height);
    idx.nTime = 1700105000;
    const CreationTxs creationTxs;
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    BlockContext blockCtx{height, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
    ProcessDeFiEvent(block, &idx, coins, creationTxs, blockCtx);

    // Custom pool reward was transferred out of poolOwner
    BOOST_CHECK_LT(mnview.GetBalance(poolOwner, tokA).nValue, 100 * COIN);
}

BOOST_AUTO_TEST_CASE(transferdomain_mapped_auth_parsing_bounds_checks) {
    // Generate a deterministic keypair.
    CKey key;
    std::vector<unsigned char> secret(32, 0x42);
    key.Set(secret.begin(), secret.end(), /*fCompressedIn=*/true);
    const CPubKey compressedPubKey = key.GetPubKey();
    BOOST_REQUIRE(compressedPubKey.IsValid());

    CPubKey uncompressedPubKey = compressedPubKey;
    BOOST_REQUIRE(uncompressedPubKey.Decompress());

    const CScript expectedEthScript = GetScriptForDestination(WitnessV16EthHash(uncompressedPubKey));
    // Note: HasAuth computes PKHash(pubkey) after Decompress() for P2PKH,
    // and WitnessV0KeyHash(pubkey) before Decompress() for P2WPKH.
    const CScript p2pkhScriptPubKey = GetScriptForDestination(PKHash(uncompressedPubKey));
    const CScript p2wpkhScriptPubKey = GetScriptForDestination(WitnessV0KeyHash(compressedPubKey));

    CCoinsView coinsDummy;
    CCoinsViewCache coins(&coinsDummy);

    auto addCoin = [&](const CScript &scriptPubKey) -> COutPoint {
        COutPoint outpoint(NextValTestTx(), 0);
        coins.AddCoin(outpoint, Coin(CTxOut(COIN, scriptPubKey), /*nHeightIn=*/100, /*fCoinBaseIn=*/false), false);
        return outpoint;
    };

    const COutPoint p2pkhOut = addCoin(p2pkhScriptPubKey);
    const COutPoint p2wpkhOut = addCoin(p2wpkhScriptPubKey);

    const std::vector<unsigned char> dummySig(71, 0x30);
    const std::vector<unsigned char> pubKeyBytes(compressedPubKey.begin(), compressedPubKey.end());
    const CScript validP2pkhScriptSig = CScript() << dummySig << pubKeyBytes;

    const auto allMappedFlags =
        static_cast<AuthFlags::Type>(AuthFlags::PKHashInSource | AuthFlags::Bech32InSource);

    const std::string expectedErr = DeFiErrors::InvalidAuth().msg;

    auto checkRejected = [&](const CMutableTransaction &mtx, const std::string &label) {
        const CTransaction tx(mtx);
        auto resAuth = HasAuth(tx, coins, expectedEthScript, AuthStrategy::Mapped, allMappedFlags);
        BOOST_CHECK_MESSAGE(!resAuth.ok, label + ": HasAuth should fail");
        BOOST_CHECK_EQUAL(resAuth.msg, expectedErr);

        CScript outScript;
        auto resErc = GetERC55AddressFromAuth(tx, coins, outScript);
        BOOST_CHECK_MESSAGE(!resErc.ok, label + ": GetERC55AddressFromAuth should fail");
        BOOST_CHECK_EQUAL(resErc.msg, expectedErr);
    };

    // 1. P2PKH with empty scriptSig
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2pkhOut);
        checkRejected(mtx, "empty P2PKH scriptSig");
    }

    // 2. P2PKH with malformed / truncated / oversized / trailing scriptSig
    auto makeRawScript = [](std::initializer_list<unsigned char> bytes) {
        return CScript(bytes.begin(), bytes.end());
    };
    const std::vector<std::pair<std::string, CScript>> malformedP2pkhScripts = {
        {"single oversized byte 0xff", makeRawScript({0xff})},
        {"truncated push length", makeRawScript({0x47, 0x01, 0x02})},
        {"single push only", CScript() << dummySig},
        {"trailing bytes after pubkey", CScript() << dummySig << pubKeyBytes << OP_NOP},
        {"non-push opcode first", CScript() << OP_1 << pubKeyBytes},
        {"invalid pubkey bytes", CScript() << dummySig << std::vector<unsigned char>(33, 0x00)},
    };
    for (const auto &[label, badScriptSig] : malformedP2pkhScripts) {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2pkhOut, badScriptSig);
        checkRejected(mtx, label);
    }

    // 3. P2WPKH with empty witness stack
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2wpkhOut);
        checkRejected(mtx, "empty P2WPKH witness stack");
    }

    // 4. P2WPKH with single-element witness stack
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2wpkhOut);
        mtx.vin[0].scriptWitness.stack.push_back(dummySig);
        checkRejected(mtx, "single-element P2WPKH witness stack");
    }

    // 5. P2WPKH with invalid pubkey in stack[1]
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2wpkhOut);
        mtx.vin[0].scriptWitness.stack.push_back(dummySig);
        mtx.vin[0].scriptWitness.stack.emplace_back(33, 0x00);
        checkRejected(mtx, "invalid pubkey in P2WPKH witness");
    }

    // 6. Valid P2PKH input (regression check)
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2pkhOut, validP2pkhScriptSig);
        const CTransaction tx(mtx);

        auto resAuth = HasAuth(tx, coins, expectedEthScript, AuthStrategy::Mapped, AuthFlags::PKHashInSource);
        BOOST_CHECK_MESSAGE(resAuth.ok, resAuth.msg);

        CScript outScript;
        auto resErc = GetERC55AddressFromAuth(tx, coins, outScript);
        BOOST_CHECK_MESSAGE(resErc.ok, resErc.msg);
        BOOST_CHECK(outScript == expectedEthScript);
    }

    // 7. Valid P2WPKH input (regression check)
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2wpkhOut);
        mtx.vin[0].scriptWitness.stack.push_back(dummySig);
        mtx.vin[0].scriptWitness.stack.push_back(pubKeyBytes);
        const CTransaction tx(mtx);

        auto resAuth = HasAuth(tx, coins, expectedEthScript, AuthStrategy::Mapped, AuthFlags::Bech32InSource);
        BOOST_CHECK_MESSAGE(resAuth.ok, resAuth.msg);

        CScript outScript;
        auto resErc = GetERC55AddressFromAuth(tx, coins, outScript);
        BOOST_CHECK_MESSAGE(resErc.ok, resErc.msg);
        BOOST_CHECK(outScript == expectedEthScript);
    }

    // 8. Multi-input fallback: malformed input 0 + valid input 1 (P2PKH -> P2WPKH and P2WPKH -> P2PKH)
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2pkhOut);  // empty scriptSig
        mtx.vin.emplace_back(p2wpkhOut);
        mtx.vin[1].scriptWitness.stack.push_back(dummySig);
        mtx.vin[1].scriptWitness.stack.push_back(pubKeyBytes);
        const CTransaction tx(mtx);

        auto resAuth = HasAuth(tx, coins, expectedEthScript, AuthStrategy::Mapped, allMappedFlags);
        BOOST_CHECK_MESSAGE(resAuth.ok, resAuth.msg);

        CScript outScript;
        auto resErc = GetERC55AddressFromAuth(tx, coins, outScript);
        BOOST_CHECK_MESSAGE(resErc.ok, resErc.msg);
        BOOST_CHECK(outScript == expectedEthScript);
    }
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(p2wpkhOut);  // empty witness stack
        mtx.vin.emplace_back(p2pkhOut, validP2pkhScriptSig);
        const CTransaction tx(mtx);

        auto resAuth = HasAuth(tx, coins, expectedEthScript, AuthStrategy::Mapped, allMappedFlags);
        BOOST_CHECK_MESSAGE(resAuth.ok, resAuth.msg);

        CScript outScript;
        auto resErc = GetERC55AddressFromAuth(tx, coins, outScript);
        BOOST_CHECK_MESSAGE(resErc.ok, resErc.msg);
        BOOST_CHECK(outScript == expectedEthScript);
    }
}

BOOST_AUTO_TEST_CASE(tokensplit_lp_migration_dust_first_lp_df25) {
    LOCK(cs_main);
    ScopedTaskPool taskPool;

    auto runSplit = [](const CAmount firstLpBalance,
                       const CAmount secondLpBalance,
                       const CAmount initReserveA,
                       const CAmount initReserveB,
                       const uint32_t splitHeight,
                       const bool expectSuccess,
                       const CAmount expectedDustRefundA,
                       const CAmount expectedDustRefundB,
                       const CAmount expectedNewTotalLiq,
                       const CAmount expectedNewReserveA,
                       const CAmount expectedNewReserveB,
                       const CAmount expectedSecondLpBalance) {
        CCustomCSView mnview(*pcustomcsview);
        const Consensus::Params &consensus = Params().GetConsensus();
        mnview.SetLastHeight(splitHeight - 1);

        const DCT_ID dusdId = CreateValToken(mnview, "DUSD", /*isDAT=*/true, /*isLoan=*/true);
        const DCT_ID tslaId = CreateValToken(mnview, "TSLA", /*isDAT=*/true, /*isLoan=*/true);
        const DCT_ID lpId = CreateValToken(mnview, "TSLA-DUSD", /*isDAT=*/true, /*isLoan=*/false, /*isLPS=*/true);

        // Configure oracle and loan token attributes required by TokenSplits/VaultSplits
        {
            COracle oracle;
            oracle.oracleAddress = MakeOwnerScript(0xd0);
            oracle.weightage = 10;
            oracle.availablePairs.insert({"TSLA", "USD"});
            const COracleId oracleId = NextValTestTx();
            BOOST_REQUIRE(mnview.AppointOracle(oracleId, oracle).ok);
            BOOST_REQUIRE(mnview.SetOracleData(oracleId, 1700079990, {{"TSLA", {{"USD", 200 * COIN}}}}).ok);

            CFixedIntervalPrice fip;
            fip.priceFeedId = {"TSLA", "USD"};
            fip.priceRecord[0] = 200 * COIN;
            fip.priceRecord[1] = 200 * COIN;
            fip.timestamp = 1700079990;
            BOOST_REQUIRE(mnview.SetFixedIntervalPrice(fip).ok);
        }

        {
            auto attrs = mnview.GetAttributes();
            attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::FixedIntervalPriceId},
                            CTokenCurrencyPair{"DUSD", "USD"});
            attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingEnabled}, true);
            attrs->SetValue(CDataStructureV0{AttributeTypes::Token, dusdId.v, TokenKeys::LoanMintingInterest}, CAmount{0});

            attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::FixedIntervalPriceId},
                            CTokenCurrencyPair{"TSLA", "USD"});
            attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingEnabled}, true);
            attrs->SetValue(CDataStructureV0{AttributeTypes::Token, tslaId.v, TokenKeys::LoanMintingInterest}, COIN);

            attrs->SetValue(CDataStructureV0{AttributeTypes::Locks, ParamIDs::TokenID, tslaId.v}, true);
            attrs->SetValue(CDataStructureV0{AttributeTypes::Oracles, OracleIDs::Splits, splitHeight},
                            OracleSplits{{tslaId.v, int32_t{2}}});
            BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
        }

        const CScript dustHolder = MakeOwnerScript(0xd1);
        const CScript normalHolder = MakeOwnerScript(0xd2);

        CPoolPair pool;
        pool.idTokenA = tslaId;
        pool.idTokenB = dusdId;
        pool.commission = COIN / 500;
        pool.ownerAddress = normalHolder;
        pool.status = true;
        pool.creationTx = NextValTestTx();
        pool.creationHeight = 10;
        BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);
        pool.reserveA = initReserveA;
        pool.reserveB = initReserveB;
        pool.totalLiquidity = firstLpBalance + secondLpBalance + CPoolPair::MINIMUM_LIQUIDITY;
        BOOST_REQUIRE(mnview.SetPoolPair(lpId, 10, pool).ok);
        BOOST_REQUIRE(mnview.AddBalance(dustHolder, {lpId, firstLpBalance}).ok);
        BOOST_REQUIRE(mnview.AddBalance(normalHolder, {lpId, secondLpBalance}).ok);

        const uint256 newTslaTx = NextValTestTx();
        const uint256 newLpTx = NextValTestTx();
        CreationTxs creationTxs;
        creationTxs[tslaId.v] = {newTslaTx, {{lpId, newLpTx}}};

        CBlock block;
        CBlockIndex idx;
        uint256 bhash = NextValTestTx();
        idx.phashBlock = &bhash;
        idx.nHeight = static_cast<int>(splitHeight);
        idx.nTime = 1700080000;

        BlockContext blockCtx{splitHeight, static_cast<uint64_t>(idx.nTime), consensus, &mnview, /*enabled=*/false};
        auto res = ProcessDeFiEventFallible(block, &idx, Params(), creationTxs, blockCtx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);

        const auto oldTok = mnview.GetToken(tslaId);
        BOOST_REQUIRE(oldTok.has_value());
        if (expectSuccess) {
            BOOST_CHECK_EQUAL(oldTok->symbol, "TSLA/v1");
            BOOST_CHECK(oldTok->IsFinalized());

            const auto newTslaId = mnview.GetToken("TSLA");
            BOOST_REQUIRE(newTslaId.has_value());
            BOOST_CHECK_NE(newTslaId->first.v, tslaId.v);

            const auto newPool = mnview.GetPoolPair(newTslaId->first, dusdId);
            BOOST_REQUIRE(newPool.has_value());
            const DCT_ID newLpId = newPool->first;
            BOOST_CHECK_EQUAL(newPool->second.totalLiquidity, expectedNewTotalLiq);
            BOOST_CHECK_EQUAL(newPool->second.reserveA, expectedNewReserveA);
            BOOST_CHECK_EQUAL(newPool->second.reserveB, expectedNewReserveB);

            // Dust holder gets refunded underlying tokens and 0 new LP tokens
            BOOST_CHECK_EQUAL(mnview.GetBalance(dustHolder, newLpId).nValue, 0);
            BOOST_CHECK_EQUAL(mnview.GetBalance(dustHolder, newTslaId->first).nValue, expectedDustRefundA);
            BOOST_CHECK_EQUAL(mnview.GetBalance(dustHolder, dusdId).nValue, expectedDustRefundB);

            // Normal holder cleanly initializes the new pool
            BOOST_CHECK_EQUAL(mnview.GetBalance(normalHolder, newLpId).nValue, expectedSecondLpBalance);
        } else {
            // Pre-DF25: PoolSplits catches uint_error (derived from std::runtime_error) and returns Err,
            // so ExecuteTokenSplits aborts the split without renaming or finalizing the old token.
            BOOST_CHECK_EQUAL(oldTok->symbol, "TSLA");
            BOOST_CHECK(!oldTok->IsFinalized());
            BOOST_CHECK_EQUAL(mnview.GetBalance(dustHolder, lpId).nValue, firstLpBalance);
            BOOST_CHECK_EQUAL(mnview.GetBalance(normalHolder, lpId).nValue, secondLpBalance);
        }
    };

    const uint32_t df25Height = static_cast<uint32_t>(Params().GetConsensus().DF25Height);
    BOOST_REQUIRE(df25Height > 0);
    // In regtest DF25Height defaults to 1; temporarily raise it so we can test pre-DF25 behavior
    const uint32_t testSplitHeight = static_cast<uint32_t>(Params().GetConsensus().DF24Height) + 50;
    auto &mutableConsensus = const_cast<Consensus::Params &>(Params().GetConsensus());
    struct RestoreDF25 {
        int &height;
        int saved;
        ~RestoreDF25() { height = saved; }
    } restoreDf25{mutableConsensus.DF25Height, mutableConsensus.DF25Height};

    // 1. Pre-DF25: dust first LP (500 > 400 sorted first, sqrt(1000 * 500) = 707 < 1000)
    // leaves totalLiquidity=1000 with reserveA=0, causing division by zero on second LP.
    mutableConsensus.DF25Height = static_cast<int>(testSplitHeight) + 1;
    runSplit(/*firstLpBalance=*/500,
             /*secondLpBalance=*/400,
             /*initReserveA=*/1900,
             /*initReserveB=*/1900,
             testSplitHeight,
             /*expectSuccess=*/false,
             0, 0, 0, 0, 0, 0);

    // 2. Post-DF25: same dust first LP is refunded without mutating totalLiquidity;
    // second LP inherits MINIMUM_LIQUIDITY (400 + 1000 = 1400) and initializes pool with 2x split on A.
    // sqrt(2800 * 1400) = 1979 -> minted LP = 1979 - 1000 = 979, totalLiquidity = 1979.
    mutableConsensus.DF25Height = static_cast<int>(testSplitHeight);
    runSplit(/*firstLpBalance=*/500,
             /*secondLpBalance=*/400,
             /*initReserveA=*/1900,
             /*initReserveB=*/1900,
             testSplitHeight,
             /*expectSuccess=*/true,
             /*expectedDustRefundA=*/1000,
             /*expectedDustRefundB=*/500,
             /*expectedNewTotalLiq=*/1979,
             /*expectedNewReserveA=*/2800,
             /*expectedNewReserveB=*/1400,
             /*expectedSecondLpBalance=*/979);

    // 3. Post-DF25 exact MINIMUM_LIQUIDITY boundary:
    // First LP (1000 > 900): resA=500 -> split 2x -> 1000, resB=1000 -> sqrt(1000 * 1000) = 1000 == MINIMUM_LIQUIDITY.
    // Refunded with totalLiquidity left at 0; second LP gets 900 + 1000 = 1900 -> resA=950 (2x=1900), resB=1900.
    // sqrt(1900 * 1900) = 1900 -> minted LP = 900, totalLiquidity = 1900.
    runSplit(/*firstLpBalance=*/1000,
             /*secondLpBalance=*/900,
             /*initReserveA=*/1450,
             /*initReserveB=*/2900,
             testSplitHeight,
             /*expectSuccess=*/true,
             /*expectedDustRefundA=*/1000,
             /*expectedDustRefundB=*/1000,
             /*expectedNewTotalLiq=*/1900,
             /*expectedNewReserveA=*/1900,
             /*expectedNewReserveB=*/1900,
             /*expectedSecondLpBalance=*/900);
}

BOOST_AUTO_TEST_SUITE_END()
