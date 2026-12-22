// Copyright (c) 2026 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <crypto/sha256.h>
#include <dfi/accounts.h>
#include <dfi/consensus/icxorders.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/icxorder.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <dfi/poolpairs.h>
#include <dfi/tokens.h>
#include <key.h>
#include <logging.h>
#include <script/standard.h>
#include <test/setup_common.h>
#include <util/strencodings.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <sstream>
#include <string>
#include <vector>

namespace {

    uint256 NextICXTestTx() {
        static int counter = 41000;
        std::stringstream ss;
        ss << std::hex << counter++;
        return uint256S(ss.str());
    }

    CPubKey MakeICXPubKey(unsigned char seed) {
        CKey key;
        std::vector<unsigned char> secret(32, seed);
        key.Set(secret.begin(), secret.end(), true);
        return key.GetPubKey();
    }

    CScript MakeICXKeyScript(unsigned char seed) {
        return GetScriptForDestination(PKHash(MakeICXPubKey(seed)));
    }

    CTransaction MakeICXAuthTx(CCoinsViewCache &coins, const CScript &authScript, const uint256 &prevHash) {
        COutPoint out(prevHash, 0);
        coins.AddCoin(out, Coin(CTxOut(COIN, authScript, DCT_ID{0}), 1, false), false);
        CMutableTransaction mtx;
        mtx.vin.emplace_back(out);
        mtx.vout.emplace_back(0, CScript() << OP_RETURN);
        mtx.vout.emplace_back(COIN / 2, authScript);
        return CTransaction(mtx);
    }

    uint256 MakeHTLCHash(const std::vector<unsigned char> &seed) {
        uint8_t digest[32];
        CSHA256().Write(seed.data(), seed.size()).Finalize(digest);
        uint256 hash;
        hash.SetHex(HexStr(digest, digest + 32));
        return hash;
    }

    Consensus::Params MakeICXConsensus() {
        Consensus::Params consensus = Params().GetConsensus();
        consensus.DF10EunosPayaHeight = 50;
        consensus.DF13FortCanningParkHeight = 100;
        consensus.DF22MetachainHeight = 200;
        consensus.DF23Height = 210;
        consensus.DF24Height = 220;
        consensus.DF25Height = 250;
        return consensus;
    }

    DCT_ID CreateICXToken(CCustomCSView &mnview,
                          const Consensus::Params &consensus,
                          const std::string &symbol,
                          const std::string &name) {
        CTokenImplementation tok;
        tok.flags = static_cast<uint8_t>(CToken::TokenFlags::Default) | static_cast<uint8_t>(CToken::TokenFlags::DAT);
        tok.symbol = symbol;
        tok.name = name;
        tok.creationTx = NextICXTestTx();
        BlockContext ctx{10, 10000, consensus, &mnview};
        auto res = mnview.CreateToken(tok, ctx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
        return *res.val;
    }

    void SetupBTCAndPool(CCustomCSView &mnview,
                         const Consensus::Params &consensus,
                         DCT_ID &btcId,
                         bool dfiFirst = true,
                         CAmount dfiReserve = 10000 * COIN,
                         CAmount btcReserve = 10 * COIN) {
        btcId = CreateICXToken(mnview, consensus, "BTC", "Bitcoin");
        const DCT_ID poolTokenId = CreateICXToken(mnview, consensus, "BTC-DFI", "BTC-DFI LP");

        CPoolPair pool;
        if (dfiFirst) {
            pool.idTokenA = DCT_ID{0};
            pool.idTokenB = btcId;
        } else {
            pool.idTokenA = btcId;
            pool.idTokenB = DCT_ID{0};
        }
        pool.commission = COIN / 500;
        pool.ownerAddress = MakeICXKeyScript(0x01);
        pool.status = true;
        pool.totalLiquidity = COIN;
        BOOST_REQUIRE(mnview.SetPoolPair(poolTokenId, 10, pool).ok);

        // Second SetPoolPair call persists ByReserves in CPoolPairView
        if (dfiFirst) {
            pool.reserveA = dfiReserve;
            pool.reserveB = btcReserve;
        } else {
            pool.reserveA = btcReserve;
            pool.reserveB = dfiReserve;
        }
        BOOST_REQUIRE(mnview.SetPoolPair(poolTokenId, 10, pool).ok);
    }

    void SetICXEnabledAttribute(CCustomCSView &mnview, bool enabled) {
        auto attrs = mnview.GetAttributes();
        const CDataStructureV0 enabledKey{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::ICXEnabled};
        attrs->SetValue(enabledKey, enabled);
        mnview.SetVariable(*attrs);
    }

}  // namespace

BOOST_FIXTURE_TEST_SUITE(icxorders_consensus_tests, TestingSetup)

// ---------------------------------------------------------------------------
// CICXOrderView storage, validation, lookup, iteration, and status tests
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(icx_view_orders_offers_htlcs_claims_and_fees) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    const DCT_ID tokenId{1};
    const CScript makerAddr = MakeICXKeyScript(0x11);
    const CScript takerAddr = MakeICXKeyScript(0x12);
    const CPubKey makerPub = MakeICXPubKey(0x11);
    const CPubKey takerPub = MakeICXPubKey(0x12);

    // 1. TakerFeePerBTC default, set, and erase
    BOOST_CHECK_EQUAL(mnview.ICXGetTakerFeePerBTC(), CICXMakeOffer::DEFAULT_TAKER_FEE_PER_BTC);
    BOOST_REQUIRE(mnview.ICXSetTakerFeePerBTC(500000).ok);
    BOOST_CHECK_EQUAL(mnview.ICXGetTakerFeePerBTC(), 500000);
    BOOST_REQUIRE(mnview.ICXEraseTakerFeePerBTC().ok);
    BOOST_CHECK_EQUAL(mnview.ICXGetTakerFeePerBTC(), CICXMakeOffer::DEFAULT_TAKER_FEE_PER_BTC);

    // 2. Order creation validation errors & happy path
    const uint256 orderTx = NextICXTestTx();
    BOOST_CHECK(!mnview.GetICXOrderByCreationTx(orderTx));
    BOOST_CHECK_EQUAL(mnview.GetICXOrderStatus({tokenId, orderTx}), 0);
    BOOST_CHECK(!mnview.HasICXOrderOpen(tokenId, orderTx));

    CICXOrderView::CICXOrderImpl order;
    order.creationTx = orderTx;
    order.creationHeight = 100;
    order.idToken = tokenId;
    order.ownerAddress = makerAddr;
    order.receivePubkey = makerPub;
    order.orderType = 0;  // invalid
    order.amountFrom = 10 * COIN;
    order.amountToFill = 10 * COIN;
    order.orderPrice = COIN;
    order.expiry = CICXOrder::DEFAULT_EXPIRY;

    BOOST_CHECK(!mnview.ICXCreateOrder(order).ok);  // invalid orderType

    order.orderType = CICXOrder::TYPE_INTERNAL;
    order.amountFrom = 0;
    order.amountToFill = 0;
    BOOST_CHECK(!mnview.ICXCreateOrder(order).ok);  // amountFrom == 0

    order.amountFrom = 10 * COIN;
    order.amountToFill = 5 * COIN;
    BOOST_CHECK(!mnview.ICXCreateOrder(order).ok);  // amountToFill != amountFrom

    order.amountToFill = 10 * COIN;
    order.orderPrice = 0;
    BOOST_CHECK(!mnview.ICXCreateOrder(order).ok);  // orderPrice == 0

    order.orderPrice = COIN;
    order.expiry = CICXOrder::DEFAULT_EXPIRY - 1;
    BOOST_CHECK(!mnview.ICXCreateOrder(order).ok);  // expiry too small

    order.expiry = CICXOrder::DEFAULT_EXPIRY;
    BOOST_REQUIRE(mnview.ICXCreateOrder(order).ok);
    BOOST_CHECK(!mnview.ICXCreateOrder(order).ok);  // duplicate

    auto fetchedOrder = mnview.GetICXOrderByCreationTx(orderTx);
    BOOST_REQUIRE(fetchedOrder);
    BOOST_CHECK_EQUAL(fetchedOrder->amountFrom, 10 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetICXOrderStatus({tokenId, orderTx}), CICXOrder::STATUS_OPEN);
    BOOST_CHECK(mnview.HasICXOrderOpen(tokenId, orderTx) != nullptr);

    // Update missing vs existing order
    CICXOrderView::CICXOrderImpl missingOrder = order;
    missingOrder.creationTx = NextICXTestTx();
    BOOST_CHECK(!mnview.ICXUpdateOrder(missingOrder).ok);

    order.amountToFill = 7 * COIN;
    BOOST_REQUIRE(mnview.ICXUpdateOrder(order).ok);
    BOOST_CHECK_EQUAL(mnview.GetICXOrderByCreationTx(orderTx)->amountToFill, 7 * COIN);

    // Iterate open & expire indexes
    int openOrders = 0;
    mnview.ForEachICXOrderOpen(
        [&](const CICXOrderView::OrderKey &k, uint8_t status) {
            if (k.second == orderTx) {
                BOOST_CHECK_EQUAL(status, CICXOrder::STATUS_OPEN);
                ++openOrders;
            }
            return true;
        },
        tokenId);
    BOOST_CHECK_EQUAL(openOrders, 1);

    int expOrders = 0;
    mnview.ForEachICXOrderExpire(
        [&](const CICXOrderView::StatusKey &k, uint8_t status) {
            if (k.second == orderTx) {
                BOOST_CHECK_EQUAL(k.first, static_cast<uint32_t>(order.creationHeight + order.expiry));
                BOOST_CHECK_EQUAL(status, CICXOrder::STATUS_EXPIRED);
                ++expOrders;
            }
            return true;
        },
        0);
    BOOST_CHECK_EQUAL(expOrders, 1);

    // Close order & verify status/open/close/expire indexes
    order.closeTx = NextICXTestTx();
    order.closeHeight = 120;
    BOOST_REQUIRE(mnview.ICXCloseOrderTx(order, CICXOrder::STATUS_CLOSED).ok);
    BOOST_CHECK(!mnview.HasICXOrderOpen(tokenId, orderTx));
    BOOST_CHECK_EQUAL(mnview.GetICXOrderStatus({tokenId, orderTx}), CICXOrder::STATUS_CLOSED);

    int closedOrders = 0;
    mnview.ForEachICXOrderClose(
        [&](const CICXOrderView::OrderKey &k, uint8_t status) {
            if (k.second == orderTx) {
                BOOST_CHECK_EQUAL(status, CICXOrder::STATUS_CLOSED);
                ++closedOrders;
            }
            return true;
        },
        tokenId);
    BOOST_CHECK_EQUAL(closedOrders, 1);

    // CloseOrder record lookup (missing) & write
    const uint256 closeOrderTx = NextICXTestTx();
    BOOST_CHECK(!mnview.GetICXCloseOrderByCreationTx(closeOrderTx));
    CICXOrderView::CICXCloseOrderImpl closeOrderRec;
    closeOrderRec.creationTx = closeOrderTx;
    closeOrderRec.creationHeight = 120;
    closeOrderRec.orderTx = orderTx;
    BOOST_REQUIRE(mnview.ICXCloseOrder(closeOrderRec).ok);

    // 3. MakeOffer validation, update, iteration, and close
    const uint256 offerTx = NextICXTestTx();
    BOOST_CHECK(!mnview.GetICXMakeOfferByCreationTx(offerTx));
    BOOST_CHECK_EQUAL(mnview.GetICXMakeOfferStatus({orderTx, offerTx}), 0);
    BOOST_CHECK(!mnview.HasICXMakeOfferOpen(orderTx, offerTx));

    CICXOrderView::CICXMakeOfferImpl offer;
    offer.creationTx = offerTx;
    offer.creationHeight = 105;
    offer.orderTx = orderTx;
    offer.ownerAddress = takerAddr;
    offer.receivePubkey = takerPub;
    offer.amount = 0;
    offer.expiry = CICXMakeOffer::DEFAULT_EXPIRY;
    offer.takerFee = COIN / 10;

    BOOST_CHECK(!mnview.ICXMakeOffer(offer).ok);  // amount == 0

    offer.amount = 3 * COIN;
    BOOST_REQUIRE(mnview.ICXMakeOffer(offer).ok);
    BOOST_CHECK(!mnview.ICXMakeOffer(offer).ok);  // duplicate

    BOOST_CHECK(mnview.GetICXMakeOfferByCreationTx(offerTx) != nullptr);
    BOOST_CHECK(mnview.HasICXMakeOfferOpen(orderTx, offerTx) != nullptr);
    BOOST_CHECK_EQUAL(mnview.GetICXMakeOfferStatus({orderTx, offerTx}), CICXMakeOffer::STATUS_OPEN);

    offer.takerFee = COIN / 20;
    BOOST_REQUIRE(mnview.ICXUpdateMakeOffer(offer).ok);
    BOOST_CHECK_EQUAL(mnview.GetICXMakeOfferByCreationTx(offerTx)->takerFee, COIN / 20);

    int openOffers = 0;
    mnview.ForEachICXMakeOfferOpen(
        [&](const CICXOrderView::TxidPairKey &k, uint8_t status) {
            if (k.second == offerTx) {
                BOOST_CHECK_EQUAL(status, CICXMakeOffer::STATUS_OPEN);
                ++openOffers;
            }
            return true;
        },
        orderTx);
    BOOST_CHECK_EQUAL(openOffers, 1);

    int expOffers = 0;
    mnview.ForEachICXMakeOfferExpire(
        [&](const CICXOrderView::StatusKey &k, uint8_t status) {
            if (k.second == offerTx) {
                BOOST_CHECK_EQUAL(status, CICXMakeOffer::STATUS_EXPIRED);
                ++expOffers;
            }
            return true;
        },
        0);
    BOOST_CHECK_EQUAL(expOffers, 1);

    BOOST_REQUIRE(mnview.ICXCloseMakeOfferTx(offer, CICXMakeOffer::STATUS_CLOSED).ok);
    BOOST_CHECK(!mnview.HasICXMakeOfferOpen(orderTx, offerTx));
    BOOST_CHECK_EQUAL(mnview.GetICXMakeOfferStatus({orderTx, offerTx}), CICXMakeOffer::STATUS_CLOSED);

    int closedOffers = 0;
    mnview.ForEachICXMakeOfferClose(
        [&](const CICXOrderView::TxidPairKey &k, uint8_t status) {
            if (k.second == offerTx) {
                BOOST_CHECK_EQUAL(status, CICXMakeOffer::STATUS_CLOSED);
                ++closedOffers;
            }
            return true;
        },
        orderTx);
    BOOST_CHECK_EQUAL(closedOffers, 1);

    // CloseOffer record lookup (missing) & write
    const uint256 closeOfferTx = NextICXTestTx();
    BOOST_CHECK(!mnview.GetICXCloseOfferByCreationTx(closeOfferTx));
    CICXOrderView::CICXCloseOfferImpl closeOfferRec;
    closeOfferRec.creationTx = closeOfferTx;
    closeOfferRec.creationHeight = 121;
    closeOfferRec.offerTx = offerTx;
    BOOST_REQUIRE(mnview.ICXCloseOffer(closeOfferRec).ok);

    // 4. SubmitDFCHTLC validation, open/close/expire iteration, and ExistedICXSubmitDFCHTLC
    const uint256 dfcHtlcTx = NextICXTestTx();
    const uint256 htlcHash = MakeHTLCHash({'s', 'e', 'c', 'r', 'e', 't'});
    BOOST_CHECK(!mnview.GetICXSubmitDFCHTLCByCreationTx(dfcHtlcTx));
    BOOST_CHECK(!mnview.HasICXSubmitDFCHTLCOpen(offerTx));
    BOOST_CHECK(!mnview.ExistedICXSubmitDFCHTLC(offerTx, true));
    BOOST_CHECK(!mnview.ExistedICXSubmitDFCHTLC(offerTx, false));

    CICXOrderView::CICXSubmitDFCHTLCImpl dfcHtlc;
    dfcHtlc.creationTx = dfcHtlcTx;
    dfcHtlc.creationHeight = 110;
    dfcHtlc.offerTx = offerTx;
    dfcHtlc.amount = 0;
    dfcHtlc.hash = htlcHash;
    dfcHtlc.timeout = CICXSubmitDFCHTLC::MINIMUM_TIMEOUT;

    BOOST_CHECK(!mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);  // amount == 0

    dfcHtlc.amount = 3 * COIN;
    dfcHtlc.hash = uint256();
    BOOST_CHECK(!mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);  // null hash

    dfcHtlc.hash = htlcHash;
    dfcHtlc.timeout = 0;
    BOOST_CHECK(!mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);  // timeout == 0

    dfcHtlc.timeout = CICXSubmitDFCHTLC::MINIMUM_TIMEOUT;
    BOOST_REQUIRE(mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);
    BOOST_CHECK(!mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);  // duplicate

    BOOST_CHECK(mnview.GetICXSubmitDFCHTLCByCreationTx(dfcHtlcTx) != nullptr);
    BOOST_CHECK(mnview.HasICXSubmitDFCHTLCOpen(offerTx) != nullptr);
    BOOST_CHECK(mnview.ExistedICXSubmitDFCHTLC(offerTx, true));
    BOOST_CHECK(mnview.ExistedICXSubmitDFCHTLC(offerTx, false));

    int openDfc = 0;
    mnview.ForEachICXSubmitDFCHTLCOpen(
        [&](const CICXOrderView::TxidPairKey &k, uint8_t status) {
            if (k.second == dfcHtlcTx) {
                BOOST_CHECK_EQUAL(status, CICXSubmitDFCHTLC::STATUS_OPEN);
                ++openDfc;
            }
            return true;
        },
        offerTx);
    BOOST_CHECK_EQUAL(openDfc, 1);

    int expDfc = 0;
    mnview.ForEachICXSubmitDFCHTLCExpire(
        [&](const CICXOrderView::StatusKey &k, uint8_t) {
            if (k.second == dfcHtlcTx) {
                ++expDfc;
            }
            return true;
        },
        0);
    BOOST_CHECK_EQUAL(expDfc, 2);  // MAKER_DEPOSIT_REFUND_TIMEOUT + timeout

    BOOST_REQUIRE(mnview.ICXCloseDFCHTLC(dfcHtlc, CICXSubmitDFCHTLC::STATUS_CLAIMED).ok);
    BOOST_CHECK(!mnview.HasICXSubmitDFCHTLCOpen(offerTx));
    BOOST_CHECK(!mnview.ExistedICXSubmitDFCHTLC(offerTx, true));   // pre-EunosPaya only checks open
    BOOST_CHECK(mnview.ExistedICXSubmitDFCHTLC(offerTx, false));   // post-EunosPaya checks closed too

    int closedDfc = 0;
    mnview.ForEachICXSubmitDFCHTLCClose(
        [&](const CICXOrderView::TxidPairKey &k, uint8_t status) {
            if (k.second == dfcHtlcTx) {
                BOOST_CHECK_EQUAL(status, CICXSubmitDFCHTLC::STATUS_CLAIMED);
                ++closedDfc;
            }
            return true;
        },
        offerTx);
    BOOST_CHECK_EQUAL(closedDfc, 1);

    // 5. SubmitEXTHTLC validation, open/close/expire iteration, and ExistedICXSubmitEXTHTLC
    const uint256 extHtlcTx = NextICXTestTx();
    BOOST_CHECK(!mnview.GetICXSubmitEXTHTLCByCreationTx(extHtlcTx));
    BOOST_CHECK(!mnview.GetICXSubmitEXTHTLCTXID(offerTx).has_value());
    BOOST_CHECK(!mnview.HasICXSubmitEXTHTLCOpen(offerTx));
    BOOST_CHECK(!mnview.ExistedICXSubmitEXTHTLC(offerTx, true));
    BOOST_CHECK(!mnview.ExistedICXSubmitEXTHTLC(offerTx, false));

    CICXOrderView::CICXSubmitEXTHTLCImpl extHtlc;
    extHtlc.creationTx = extHtlcTx;
    extHtlc.creationHeight = 112;
    extHtlc.offerTx = offerTx;
    extHtlc.amount = 0;
    extHtlc.hash = htlcHash;
    extHtlc.htlcscriptAddress = "bc1qexamplehtlcaddress";
    extHtlc.ownerPubkey = takerPub;
    extHtlc.timeout = CICXSubmitEXTHTLC::MINIMUM_TIMEOUT;

    BOOST_CHECK(!mnview.ICXSubmitEXTHTLC(extHtlc).ok);  // amount == 0

    extHtlc.amount = 3 * COIN;
    extHtlc.htlcscriptAddress.clear();
    BOOST_CHECK(!mnview.ICXSubmitEXTHTLC(extHtlc).ok);  // empty script address

    extHtlc.htlcscriptAddress = "bc1qexamplehtlcaddress";
    extHtlc.hash = uint256();
    BOOST_CHECK(!mnview.ICXSubmitEXTHTLC(extHtlc).ok);  // null hash

    extHtlc.hash = htlcHash;
    extHtlc.ownerPubkey = CPubKey();
    BOOST_CHECK(!mnview.ICXSubmitEXTHTLC(extHtlc).ok);  // invalid pubkey

    extHtlc.ownerPubkey = takerPub;
    extHtlc.timeout = 0;
    BOOST_CHECK(!mnview.ICXSubmitEXTHTLC(extHtlc).ok);  // timeout == 0

    extHtlc.timeout = CICXSubmitEXTHTLC::MINIMUM_TIMEOUT;
    BOOST_REQUIRE(mnview.ICXSubmitEXTHTLC(extHtlc).ok);
    BOOST_CHECK(!mnview.ICXSubmitEXTHTLC(extHtlc).ok);  // duplicate

    BOOST_CHECK(mnview.GetICXSubmitEXTHTLCByCreationTx(extHtlcTx) != nullptr);
    BOOST_CHECK_EQUAL(*mnview.GetICXSubmitEXTHTLCTXID(offerTx), extHtlcTx);
    BOOST_CHECK(mnview.HasICXSubmitEXTHTLCOpen(offerTx) != nullptr);
    BOOST_CHECK(mnview.ExistedICXSubmitEXTHTLC(offerTx, true));
    BOOST_CHECK(mnview.ExistedICXSubmitEXTHTLC(offerTx, false));

    int openExt = 0;
    mnview.ForEachICXSubmitEXTHTLCOpen(
        [&](const CICXOrderView::TxidPairKey &k, uint8_t status) {
            if (k.second == extHtlcTx) {
                BOOST_CHECK_EQUAL(status, CICXSubmitEXTHTLC::STATUS_OPEN);
                ++openExt;
            }
            return true;
        },
        offerTx);
    BOOST_CHECK_EQUAL(openExt, 1);

    int expExt = 0;
    mnview.ForEachICXSubmitEXTHTLCExpire(
        [&](const CICXOrderView::StatusKey &k, uint8_t status) {
            if (k.second == extHtlcTx) {
                BOOST_CHECK_EQUAL(status, CICXSubmitEXTHTLC::STATUS_EXPIRED);
                ++expExt;
            }
            return true;
        },
        0);
    BOOST_CHECK_EQUAL(expExt, 1);

    BOOST_REQUIRE(mnview.ICXCloseEXTHTLC(extHtlc, CICXSubmitEXTHTLC::STATUS_CLOSED).ok);
    BOOST_CHECK(!mnview.HasICXSubmitEXTHTLCOpen(offerTx));
    BOOST_CHECK(!mnview.ExistedICXSubmitEXTHTLC(offerTx, true));
    BOOST_CHECK(mnview.ExistedICXSubmitEXTHTLC(offerTx, false));

    int closedExt = 0;
    mnview.ForEachICXSubmitEXTHTLCClose(
        [&](const CICXOrderView::TxidPairKey &k, uint8_t status) {
            if (k.second == extHtlcTx) {
                BOOST_CHECK_EQUAL(status, CICXSubmitEXTHTLC::STATUS_CLOSED);
                ++closedExt;
            }
            return true;
        },
        offerTx);
    BOOST_CHECK_EQUAL(closedExt, 1);

    // 6. ClaimDFCHTLC storage, duplicate check, order update when amountToFill != 0, and iteration
    const uint256 claimTx = NextICXTestTx();
    BOOST_CHECK(!mnview.GetICXClaimDFCHTLCByCreationTx(claimTx));

    CICXOrderView::CICXClaimDFCHTLCImpl claim;
    claim.creationTx = claimTx;
    claim.creationHeight = 115;
    claim.dfchtlcTx = dfcHtlcTx;
    claim.seed = {'s', 'e', 'c', 'r', 'e', 't'};

    order.amountToFill = 4 * COIN;
    BOOST_REQUIRE(mnview.ICXClaimDFCHTLC(claim, offerTx, order).ok);
    BOOST_CHECK(!mnview.ICXClaimDFCHTLC(claim, offerTx, order).ok);  // duplicate
    BOOST_CHECK(mnview.GetICXClaimDFCHTLCByCreationTx(claimTx) != nullptr);
    BOOST_CHECK_EQUAL(mnview.GetICXOrderByCreationTx(orderTx)->amountToFill, 4 * COIN);

    int claims = 0;
    mnview.ForEachICXClaimDFCHTLC(
        [&](const CICXOrderView::TxidPairKey &k, uint8_t status) {
            if (k.second == claimTx) {
                BOOST_CHECK_EQUAL(status, CICXSubmitDFCHTLC::STATUS_CLAIMED);
                ++claims;
            }
            return true;
        },
        offerTx);
    BOOST_CHECK_EQUAL(claims, 1);
}

// ---------------------------------------------------------------------------
// IsICXEnabled gating across FortCanningPark & Metachain attribute heights
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(icx_consensus_enabled_gating_across_heights) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeICXConsensus();
    DCT_ID btcId;
    SetupBTCAndPool(mnview, consensus, btcId, /*dfiFirst=*/true);

    const CScript maker = MakeICXKeyScript(0x21);
    const CPubKey makerPub = MakeICXPubKey(0x21);
    BOOST_REQUIRE(mnview.AddBalance(maker, {btcId, 20 * COIN}).ok);

    CICXCreateOrderMessage createMsg;
    createMsg.orderType = CICXOrder::TYPE_INTERNAL;
    createMsg.idToken = btcId;
    createMsg.ownerAddress = maker;
    createMsg.receivePubkey = makerPub;
    createMsg.amountFrom = 1 * COIN;
    createMsg.amountToFill = 1 * COIN;
    createMsg.orderPrice = COIN;
    createMsg.expiry = CICXOrder::DEFAULT_EXPIRY;

    auto runAtHeight = [&](int height, const auto &msg, const CTransaction &tx) {
        BlockContext blockCtx{static_cast<uint32_t>(height), 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        return CICXOrdersConsensus{blockCtx, txCtx}(msg);
    };

    // 1. Disabled between DF13FortCanningParkHeight (100) and DF22MetachainHeight (200) on MainNet
    {
        const CTransaction tx = MakeICXAuthTx(coins, maker, NextICXTestTx());
        auto res = runAtHeight(150, createMsg, tx);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("ICX") != std::string::npos);

        // Also check disabled guard in MakeOffer, SubmitDFCHTLC, SubmitEXTHTLC, ClaimDFCHTLC
        BOOST_CHECK(!runAtHeight(150, CICXMakeOfferMessage{}, tx).ok);
        BOOST_CHECK(!runAtHeight(150, CICXSubmitDFCHTLCMessage{}, tx).ok);
        BOOST_CHECK(!runAtHeight(150, CICXSubmitEXTHTLCMessage{}, tx).ok);
        BOOST_CHECK(!runAtHeight(150, CICXClaimDFCHTLCMessage{}, tx).ok);
    }

    // 2. Disabled at/after DF22MetachainHeight (200) when ICXEnabled attribute is unset/false
    {
        const CTransaction tx = MakeICXAuthTx(coins, maker, NextICXTestTx());
        BOOST_CHECK(!runAtHeight(210, createMsg, tx).ok);
    }

    // 3. Enabled at/after DF22MetachainHeight when ICXEnabled attribute is true
    SetICXEnabledAttribute(mnview, true);
    {
        const CTransaction tx = MakeICXAuthTx(coins, maker, NextICXTestTx());
        auto res = runAtHeight(210, createMsg, tx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }

    // 4. Enabled before DF13FortCanningParkHeight (100) without attribute
    SetICXEnabledAttribute(mnview, false);
    {
        const CTransaction tx = MakeICXAuthTx(coins, maker, NextICXTestTx());
        auto res = runAtHeight(60, createMsg, tx);
        BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    }
}

// ---------------------------------------------------------------------------
// Full TYPE_INTERNAL lifecycle: CreateOrder -> MakeOffer -> SubmitDFCHTLC
// -> SubmitEXTHTLC -> ClaimDFCHTLC (post-DF22 fixed makerBonus & pre-DF22 bug path)
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(icx_consensus_internal_order_full_lifecycle_and_errors) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeICXConsensus();
    DCT_ID btcId;
    // Pool: 10000 DFI / 10 BTC => 1000 DFI per BTC (dfiFirst = true)
    SetupBTCAndPool(mnview, consensus, btcId, /*dfiFirst=*/true, 10000 * COIN, 10 * COIN);
    SetICXEnabledAttribute(mnview, true);

    const CScript maker = MakeICXKeyScript(0x31);
    const CScript taker = MakeICXKeyScript(0x32);
    const CScript other = MakeICXKeyScript(0x33);
    const CPubKey makerPub = MakeICXPubKey(0x31);
    const CPubKey takerPub = MakeICXPubKey(0x32);

    BOOST_REQUIRE(mnview.AddBalance(maker, {btcId, 10 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(maker, {DCT_ID{0}, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(taker, {DCT_ID{0}, 100 * COIN}).ok);

    auto run = [&](int height, const auto &msg, const CTransaction &tx) {
        BlockContext blockCtx{static_cast<uint32_t>(height), 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        return CICXOrdersConsensus{blockCtx, txCtx}(msg);
    };

    // --- 1. CICXCreateOrderMessage error paths ---
    CICXCreateOrderMessage orderMsg;
    orderMsg.orderType = CICXOrder::TYPE_INTERNAL;
    orderMsg.idToken = btcId;
    orderMsg.ownerAddress = maker;
    orderMsg.receivePubkey = makerPub;
    orderMsg.amountFrom = 2 * COIN;
    orderMsg.amountToFill = 2 * COIN;
    orderMsg.orderPrice = COIN;  // 1:1 dBTC/BTC for makerBonus path
    orderMsg.expiry = CICXOrder::DEFAULT_EXPIRY;

    // Missing auth
    {
        const CTransaction tx = MakeICXAuthTx(coins, other, NextICXTestTx());
        BOOST_CHECK(!run(210, orderMsg, tx).ok);
    }
    // Missing token
    {
        auto bad = orderMsg;
        bad.idToken = DCT_ID{999};
        const CTransaction tx = MakeICXAuthTx(coins, maker, NextICXTestTx());
        BOOST_CHECK(!run(210, bad, tx).ok);
    }
    // Invalid receivePubkey
    {
        auto bad = orderMsg;
        bad.receivePubkey = CPubKey();
        const CTransaction tx = MakeICXAuthTx(coins, maker, NextICXTestTx());
        BOOST_CHECK(!run(210, bad, tx).ok);
    }
    // Insufficient balance
    {
        auto bad = orderMsg;
        bad.amountFrom = 500 * COIN;
        bad.amountToFill = 500 * COIN;
        const CTransaction tx = MakeICXAuthTx(coins, maker, NextICXTestTx());
        BOOST_CHECK(!run(210, bad, tx).ok);
    }

    // Valid CreateOrder
    const CTransaction orderTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(210, orderMsg, orderTx).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, btcId).nValue, 8 * COIN);

    // --- 2. CICXMakeOfferMessage error paths & valid offer ---
    CICXMakeOfferMessage offerMsg;
    offerMsg.orderTx = orderTx.GetHash();
    offerMsg.amount = 2 * COIN;
    offerMsg.ownerAddress = taker;
    offerMsg.receivePubkey = takerPub;
    offerMsg.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;

    // Missing auth
    BOOST_CHECK(!run(211, offerMsg, MakeICXAuthTx(coins, other, NextICXTestTx())).ok);
    // Missing order
    {
        auto bad = offerMsg;
        bad.orderTx = NextICXTestTx();
        BOOST_CHECK(!run(211, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Expiry too small post-EunosPaya
    {
        auto bad = offerMsg;
        bad.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY - 1;
        BOOST_CHECK(!run(211, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }

    // Valid MakeOffer (takerFee = 2 BTC * 0.003 * 1000 DFI/BTC = 6 DFI)
    const CTransaction offerTx = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(211, offerMsg, offerTx).ok);
    auto storedOffer = mnview.GetICXMakeOfferByCreationTx(offerTx.GetHash());
    BOOST_REQUIRE(storedOffer);
    BOOST_CHECK_EQUAL(storedOffer->takerFee, 6 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, DCT_ID{0}).nValue, 94 * COIN);

    // --- 3. CICXSubmitDFCHTLCMessage (1st HTLC, partial fill 1 BTC < 2 BTC offer) ---
    const std::vector<unsigned char> secret{'i', 'c', 'x', '-', 's', 'e', 'e', 'd', '1'};
    const uint256 secretHash = MakeHTLCHash(secret);

    CICXSubmitDFCHTLCMessage dfcHtlcMsg;
    dfcHtlcMsg.offerTx = offerTx.GetHash();
    dfcHtlcMsg.amount = 1 * COIN;
    dfcHtlcMsg.hash = secretHash;
    dfcHtlcMsg.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;  // 1440

    // Missing offer
    {
        auto bad = dfcHtlcMsg;
        bad.offerTx = NextICXTestTx();
        BOOST_CHECK(!run(212, bad, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    }
    // Order expires before HTLC
    {
        auto bad = dfcHtlcMsg;
        bad.timeout = CICXOrder::DEFAULT_EXPIRY + 100;
        BOOST_CHECK(!run(212, bad, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    }
    // Missing maker auth
    BOOST_CHECK(!run(212, dfcHtlcMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    // Timeout too small post-EunosPaya
    {
        auto bad = dfcHtlcMsg;
        bad.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_TIMEOUT - 1;
        BOOST_CHECK(!run(212, bad, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    }
    // Amount exceeds offer
    {
        auto bad = dfcHtlcMsg;
        bad.amount = 3 * COIN;
        BOOST_CHECK(!run(212, bad, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    }

    // Valid partial-fill SubmitDFCHTLC: adjusts takerFee from 6 DFI to 3 DFI, refunds 3 DFI to taker,
    // burns 3 DFI takerFee and 3 DFI makerDeposit
    const CTransaction dfcHtlcTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(212, dfcHtlcMsg, dfcHtlcTx).ok);
    BOOST_CHECK_EQUAL(mnview.GetICXMakeOfferByCreationTx(offerTx.GetHash())->takerFee, 3 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, DCT_ID{0}).nValue, 97 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, DCT_ID{0}).nValue, 97 * COIN);

    // Duplicate DFCHTLC rejected
    BOOST_CHECK(!run(213, dfcHtlcMsg, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);

    // --- 4. CICXSubmitEXTHTLCMessage (2nd HTLC for TYPE_INTERNAL) ---
    CICXSubmitEXTHTLCMessage extHtlcMsg;
    extHtlcMsg.offerTx = offerTx.GetHash();
    extHtlcMsg.amount = 1 * COIN;
    extHtlcMsg.hash = secretHash;
    extHtlcMsg.htlcscriptAddress = "bc1qinternalexthtlc";
    extHtlcMsg.ownerPubkey = takerPub;
    extHtlcMsg.timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_2ND_TIMEOUT;  // 24

    // Missing offer
    {
        auto bad = extHtlcMsg;
        bad.offerTx = NextICXTestTx();
        BOOST_CHECK(!run(213, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Order expires before EXT HTLC
    {
        auto bad = extHtlcMsg;
        bad.timeout = 500;  // 500 * 16 = 8000 > 2880
        BOOST_CHECK(!run(213, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Missing offer owner auth
    BOOST_CHECK(!run(213, extHtlcMsg, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    // Amount mismatch
    {
        auto bad = extHtlcMsg;
        bad.amount = 2 * COIN;
        BOOST_CHECK(!run(213, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Hash mismatch
    {
        auto bad = extHtlcMsg;
        bad.hash = MakeHTLCHash({'w', 'r', 'o', 'n', 'g'});
        BOOST_CHECK(!run(213, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Timeout too small post-EunosPaya
    {
        auto bad = extHtlcMsg;
        bad.timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_2ND_TIMEOUT - 1;
        BOOST_CHECK(!run(213, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Timeout >= remaining 1st HTLC expiry in DFC blocks (24*20=480 ok; 80*20=1600 >= 1439)
    {
        auto bad = extHtlcMsg;
        bad.timeout = 80;
        BOOST_CHECK(!run(213, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }

    // Valid SubmitEXTHTLC
    const CTransaction extHtlcTx = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(213, extHtlcMsg, extHtlcTx).ok);
    // Duplicate EXTHTLC rejected
    BOOST_CHECK(!run(214, extHtlcMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);

    // --- 5. CICXClaimDFCHTLCMessage error paths & valid claim (post-DF22 fixed makerBonus in DFI) ---
    CICXClaimDFCHTLCMessage claimMsg;
    claimMsg.dfchtlcTx = dfcHtlcTx.GetHash();
    claimMsg.seed = secret;

    // Missing DFCHTLC
    {
        auto bad = claimMsg;
        bad.dfchtlcTx = NextICXTestTx();
        BOOST_CHECK(!run(214, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Wrong seed
    {
        auto bad = claimMsg;
        bad.seed = {'b', 'a', 'd'};
        BOOST_CHECK(!run(214, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }

    // Valid ClaimDFCHTLC at height 214 (>= DF22MetachainHeight => ICXBugPath false => bonus in DFI)
    const CAmount makerDFIBefore = mnview.GetBalance(maker, DCT_ID{0}).nValue;
    const CAmount makerBTCBefore = mnview.GetBalance(maker, btcId).nValue;
    const CTransaction claimTx = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(214, claimMsg, claimTx).ok);

    // Taker received 1 BTC from DFCHTLC
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, btcId).nValue, 1 * COIN);
    // Maker received refund (3 DFI) + incentive (25% = 0.75 DFI) + fixed makerBonus (50% = 1.5 DFI) = 5.25 DFI
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, DCT_ID{0}).nValue, makerDFIBefore + (3 * COIN) + (3 * COIN * 25 / 100) + (3 * COIN * 50 / 100));
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, btcId).nValue, makerBTCBefore);

    // Order has 1 BTC remaining to fill (still open)
    auto updatedOrder = mnview.GetICXOrderByCreationTx(orderTx.GetHash());
    BOOST_REQUIRE(updatedOrder);
    BOOST_CHECK_EQUAL(updatedOrder->amountToFill, 1 * COIN);
    BOOST_CHECK(mnview.HasICXOrderOpen(btcId, orderTx.GetHash()) != nullptr);

    // Claiming an already-claimed DFCHTLC fails
    BOOST_CHECK(!run(215, claimMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);

    // --- 6. Second offer + DFCHTLC (without EXTHTLC post-EunosPaya) -> Claim fills order completely ---
    const CTransaction offerTx2 = MakeICXAuthTx(coins, taker, NextICXTestTx());
    offerMsg.amount = 1 * COIN;
    BOOST_REQUIRE(run(215, offerMsg, offerTx2).ok);

    dfcHtlcMsg.offerTx = offerTx2.GetHash();
    dfcHtlcMsg.amount = 1 * COIN;
    const CTransaction dfcHtlcTx2 = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(216, dfcHtlcMsg, dfcHtlcTx2).ok);

    // Post-EunosPaya claim succeeds even without EXTHTLC, and fills remaining 1 BTC -> STATUS_FILLED
    claimMsg.dfchtlcTx = dfcHtlcTx2.GetHash();
    const CTransaction claimTx2 = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(217, claimMsg, claimTx2).ok);

    BOOST_CHECK(!mnview.HasICXOrderOpen(btcId, orderTx.GetHash()));
    BOOST_CHECK_EQUAL(mnview.GetICXOrderStatus({btcId, orderTx.GetHash()}), CICXOrder::STATUS_FILLED);
    BOOST_CHECK_EQUAL(mnview.GetICXOrderByCreationTx(orderTx.GetHash())->amountToFill, 0);
}

// ---------------------------------------------------------------------------
// TYPE_EXTERNAL lifecycle (BTC-first pool ordering, pre-EunosPaya & post-EunosPaya,
// ICXBugPath true pre-DF22 with BCLog::ICXBUG enabled)
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(icx_consensus_external_order_pre_eunospaya_and_bugpath) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeICXConsensus();
    DCT_ID btcId;
    // Pool with BTC as idTokenA (dfiFirst = false) to cover the else branch of GetDFIperBTC
    SetupBTCAndPool(mnview, consensus, btcId, /*dfiFirst=*/false, 10000 * COIN, 10 * COIN);

    const CScript maker = MakeICXKeyScript(0x41);
    const CScript taker = MakeICXKeyScript(0x42);
    const CScript other = MakeICXKeyScript(0x43);
    const CPubKey makerPub = MakeICXPubKey(0x41);
    const CPubKey takerPub = MakeICXPubKey(0x42);

    BOOST_REQUIRE(mnview.AddBalance(maker, {DCT_ID{0}, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(taker, {DCT_ID{0}, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(taker, {btcId, 10 * COIN}).ok);

    auto run = [&](int height, const auto &msg, const CTransaction &tx) {
        BlockContext blockCtx{static_cast<uint32_t>(height), 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        return CICXOrdersConsensus{blockCtx, txCtx}(msg);
    };

    // Enable BCLog::ICXBUG temporarily to cover ICXCalc and ICX bug logging paths
    const bool prevICXBugLog = LogAcceptCategory(BCLog::ICXBUG);
    LogInstance().EnableCategory(BCLog::ICXBUG);

    // Heights 20..30 are < DF10EunosPayaHeight (50) and < DF13FortCanningParkHeight (100)
    // 1. Create TYPE_EXTERNAL order (selling BTC externally for dBTC at 1:1)
    CICXCreateOrderMessage orderMsg;
    orderMsg.orderType = CICXOrder::TYPE_EXTERNAL;
    orderMsg.idToken = btcId;
    orderMsg.ownerAddress = maker;
    orderMsg.amountFrom = 2 * COIN;
    orderMsg.amountToFill = 2 * COIN;
    orderMsg.orderPrice = COIN;
    orderMsg.expiry = CICXOrder::DEFAULT_EXPIRY;

    const CTransaction orderTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(20, orderMsg, orderTx).ok);

    // 2. MakeOffer for TYPE_EXTERNAL: invalid pubkey & pre-EunosPaya expiry check
    CICXMakeOfferMessage offerMsg;
    offerMsg.orderTx = orderTx.GetHash();
    offerMsg.amount = 2 * COIN;
    offerMsg.ownerAddress = taker;
    offerMsg.receivePubkey = CPubKey();
    offerMsg.expiry = CICXMakeOffer::DEFAULT_EXPIRY;

    BOOST_CHECK(!run(21, offerMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);  // invalid pubkey

    offerMsg.receivePubkey = takerPub;
    offerMsg.expiry = CICXMakeOffer::DEFAULT_EXPIRY - 1;
    BOOST_CHECK(!run(21, offerMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);  // pre-EunosPaya expiry < 10

    offerMsg.expiry = CICXMakeOffer::DEFAULT_EXPIRY;
    const CTransaction offerTx = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(21, offerMsg, offerTx).ok);

    // 3. SubmitDFCHTLC before EXTHTLC on TYPE_EXTERNAL must fail
    const std::vector<unsigned char> secret{'e', 'x', 't', '-', 's', 'e', 'e', 'd'};
    const uint256 secretHash = MakeHTLCHash(secret);
    {
        CICXSubmitDFCHTLCMessage earlyDfc;
        earlyDfc.offerTx = offerTx.GetHash();
        earlyDfc.amount = 1 * COIN;
        earlyDfc.hash = secretHash;
        earlyDfc.timeout = CICXSubmitDFCHTLC::MINIMUM_2ND_TIMEOUT;
        BOOST_CHECK(!run(22, earlyDfc, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);  // wrong auth
        BOOST_CHECK(!run(22, earlyDfc, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);  // no EXTHTLC yet
    }

    // 4. SubmitEXTHTLC (1st HTLC for TYPE_EXTERNAL, pre-EunosPaya, partial fill 1 BTC < 2 BTC offer)
    CICXSubmitEXTHTLCMessage extMsg;
    extMsg.offerTx = offerTx.GetHash();
    extMsg.amount = 1 * COIN;
    extMsg.hash = secretHash;
    extMsg.htlcscriptAddress = "bc1qexternal1sthtlc";
    extMsg.ownerPubkey = makerPub;
    extMsg.timeout = CICXSubmitEXTHTLC::MINIMUM_TIMEOUT;  // 30

    BOOST_CHECK(!run(22, extMsg, MakeICXAuthTx(coins, other, NextICXTestTx())).ok);  // wrong auth
    {
        auto bad = extMsg;
        bad.timeout = CICXSubmitEXTHTLC::MINIMUM_TIMEOUT - 1;
        BOOST_CHECK(!run(22, bad, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    }
    {
        auto bad = extMsg;
        bad.amount = 3 * COIN;
        BOOST_CHECK(!run(22, bad, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);  // exceeds offer
    }

    const CTransaction extTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(22, extMsg, extTx).ok);

    // 5. SubmitDFCHTLC (2nd HTLC for TYPE_EXTERNAL, pre-EunosPaya)
    CICXSubmitDFCHTLCMessage dfcMsg;
    dfcMsg.offerTx = offerTx.GetHash();
    dfcMsg.amount = 1 * COIN;
    dfcMsg.hash = secretHash;
    dfcMsg.timeout = CICXSubmitDFCHTLC::MINIMUM_2ND_TIMEOUT;  // 250

    // Amount mismatch
    {
        auto bad = dfcMsg;
        bad.amount = 2 * COIN;
        BOOST_CHECK(!run(23, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Hash mismatch
    {
        auto bad = dfcMsg;
        bad.hash = MakeHTLCHash({'o', 't', 'h', 'e', 'r'});
        BOOST_CHECK(!run(23, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Timeout too small pre-EunosPaya
    {
        auto bad = dfcMsg;
        bad.timeout = CICXSubmitDFCHTLC::MINIMUM_2ND_TIMEOUT - 1;
        BOOST_CHECK(!run(23, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }
    // Timeout >= remaining 1st HTLC expiry in DFI blocks (22 + 30*16 - 23 = 479)
    {
        auto bad = dfcMsg;
        bad.timeout = 480;
        BOOST_CHECK(!run(23, bad, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }

    const CTransaction dfcTx = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(23, dfcMsg, dfcTx).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, btcId).nValue, 9 * COIN);

    // 6. ClaimDFCHTLC at height 24 (< DF22MetachainHeight => ICXBugPath true => 50% makerBonus minted in BTC!)
    CICXClaimDFCHTLCMessage claimMsg;
    claimMsg.dfchtlcTx = dfcTx.GetHash();
    claimMsg.seed = secret;

    const CAmount makerBTCBefore = mnview.GetBalance(maker, btcId).nValue;
    const CAmount offerFee = mnview.GetICXMakeOfferByCreationTx(offerTx.GetHash())->takerFee;
    const CTransaction claimTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(24, claimMsg, claimTx).ok);

    // Maker received 1 BTC from DFCHTLC + 50% of offerFee in BTC (legacy ICXBugPath)
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, btcId).nValue, makerBTCBefore + 1 * COIN + (offerFee * 50 / 100));
    BOOST_CHECK_EQUAL(mnview.GetICXOrderByCreationTx(orderTx.GetHash())->amountToFill, 1 * COIN);

    // 7. Post-EunosPaya TYPE_EXTERNAL partial fill (height 60: >= 50, < 100) to cover post-EunosPaya external branches
    const CTransaction offerTx2 = MakeICXAuthTx(coins, taker, NextICXTestTx());
    offerMsg.amount = 1 * COIN;
    offerMsg.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;
    BOOST_REQUIRE(run(60, offerMsg, offerTx2).ok);

    CICXSubmitEXTHTLCMessage extMsg2;
    extMsg2.offerTx = offerTx2.GetHash();
    extMsg2.amount = COIN / 2;  // partial fill < offer amount -> post-EunosPaya takerFee adjustment
    extMsg2.hash = secretHash;
    extMsg2.htlcscriptAddress = "bc1qexternalpostep";
    extMsg2.ownerPubkey = makerPub;
    extMsg2.timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_TIMEOUT - 1;
    BOOST_CHECK(!run(61, extMsg2, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);

    extMsg2.timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;  // 72
    const CTransaction extTx2 = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(61, extMsg2, extTx2).ok);

    CICXSubmitDFCHTLCMessage dfcMsg2;
    dfcMsg2.offerTx = offerTx2.GetHash();
    dfcMsg2.amount = COIN / 2;
    dfcMsg2.hash = secretHash;
    dfcMsg2.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_2ND_TIMEOUT - 1;
    BOOST_CHECK(!run(62, dfcMsg2, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);

    dfcMsg2.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_2ND_TIMEOUT;  // 480
    const CTransaction dfcTx2 = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(62, dfcMsg2, dfcTx2).ok);

    if (!prevICXBugLog) {
        LogInstance().DisableCategory(BCLog::ICXBUG);
    }
}

// ---------------------------------------------------------------------------
// Pre-EunosPaya TYPE_INTERNAL SubmitDFCHTLC/SubmitEXTHTLC & ClaimDFCHTLC without EXTHTLC
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(icx_consensus_pre_eunospaya_internal_htlc_and_claim_guard) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeICXConsensus();
    DCT_ID btcId;
    SetupBTCAndPool(mnview, consensus, btcId, /*dfiFirst=*/true, 10000 * COIN, 10 * COIN);

    const CScript maker = MakeICXKeyScript(0x51);
    const CScript taker = MakeICXKeyScript(0x52);
    const CPubKey makerPub = MakeICXPubKey(0x51);
    const CPubKey takerPub = MakeICXPubKey(0x52);

    BOOST_REQUIRE(mnview.AddBalance(maker, {btcId, 5 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(maker, {DCT_ID{0}, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(taker, {DCT_ID{0}, 100 * COIN}).ok);

    auto run = [&](int height, const auto &msg, const CTransaction &tx) {
        BlockContext blockCtx{static_cast<uint32_t>(height), 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        return CICXOrdersConsensus{blockCtx, txCtx}(msg);
    };

    CICXCreateOrderMessage orderMsg;
    orderMsg.orderType = CICXOrder::TYPE_INTERNAL;
    orderMsg.idToken = btcId;
    orderMsg.ownerAddress = maker;
    orderMsg.receivePubkey = makerPub;
    orderMsg.amountFrom = 2 * COIN;
    orderMsg.amountToFill = 2 * COIN;
    orderMsg.orderPrice = COIN;
    orderMsg.expiry = CICXOrder::DEFAULT_EXPIRY;
    const CTransaction orderTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(20, orderMsg, orderTx).ok);

    CICXMakeOfferMessage offerMsg;
    offerMsg.orderTx = orderTx.GetHash();
    offerMsg.amount = 2 * COIN;
    offerMsg.ownerAddress = taker;
    offerMsg.receivePubkey = takerPub;
    offerMsg.expiry = CICXMakeOffer::DEFAULT_EXPIRY;
    const CTransaction offerTx = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(21, offerMsg, offerTx).ok);

    // SubmitEXTHTLC before DFCHTLC on TYPE_INTERNAL fails
    const std::vector<unsigned char> secret{'p', 'r', 'e', '-', 'e', 'p'};
    const uint256 secretHash = MakeHTLCHash(secret);
    {
        CICXSubmitEXTHTLCMessage earlyExt;
        earlyExt.offerTx = offerTx.GetHash();
        earlyExt.amount = 1 * COIN;
        earlyExt.hash = secretHash;
        earlyExt.htlcscriptAddress = "bc1qearlyext";
        earlyExt.ownerPubkey = takerPub;
        earlyExt.timeout = CICXSubmitEXTHTLC::MINIMUM_2ND_TIMEOUT;
        BOOST_CHECK(!run(22, earlyExt, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    }

    // SubmitDFCHTLC pre-EunosPaya: timeout < 500 fails, timeout == 500 succeeds
    CICXSubmitDFCHTLCMessage dfcMsg;
    dfcMsg.offerTx = offerTx.GetHash();
    dfcMsg.amount = 1 * COIN;
    dfcMsg.hash = secretHash;
    dfcMsg.timeout = CICXSubmitDFCHTLC::MINIMUM_TIMEOUT - 1;
    BOOST_CHECK(!run(22, dfcMsg, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);

    dfcMsg.timeout = CICXSubmitDFCHTLC::MINIMUM_TIMEOUT;
    const CTransaction dfcTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(22, dfcMsg, dfcTx).ok);

    // Pre-EunosPaya ClaimDFCHTLC without EXTHTLC must fail
    CICXClaimDFCHTLCMessage claimMsg;
    claimMsg.dfchtlcTx = dfcTx.GetHash();
    claimMsg.seed = secret;
    BOOST_CHECK(!run(23, claimMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);

    // SubmitEXTHTLC pre-EunosPaya: timeout < 15 fails, timeout == 15 succeeds
    CICXSubmitEXTHTLCMessage extMsg;
    extMsg.offerTx = offerTx.GetHash();
    extMsg.amount = 1 * COIN;
    extMsg.hash = secretHash;
    extMsg.htlcscriptAddress = "bc1qpreepext";
    extMsg.ownerPubkey = takerPub;
    extMsg.timeout = CICXSubmitEXTHTLC::MINIMUM_2ND_TIMEOUT - 1;
    BOOST_CHECK(!run(23, extMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);

    extMsg.timeout = CICXSubmitEXTHTLC::MINIMUM_2ND_TIMEOUT;
    const CTransaction extTx = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(23, extMsg, extTx).ok);

    // Now ClaimDFCHTLC succeeds pre-EunosPaya and closes EXTHTLC
    BOOST_REQUIRE(run(24, claimMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    BOOST_CHECK(!mnview.HasICXSubmitEXTHTLCOpen(offerTx.GetHash()));
}

// ---------------------------------------------------------------------------
// CICXCloseOrderMessage & CICXCloseOfferMessage (all branches & refunds)
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(icx_consensus_close_order_and_close_offer) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const Consensus::Params consensus = MakeICXConsensus();
    DCT_ID btcId;
    SetupBTCAndPool(mnview, consensus, btcId, /*dfiFirst=*/true, 10000 * COIN, 10 * COIN);
    SetICXEnabledAttribute(mnview, true);

    const CScript maker = MakeICXKeyScript(0x61);
    const CScript taker = MakeICXKeyScript(0x62);
    const CScript other = MakeICXKeyScript(0x63);
    const CPubKey makerPub = MakeICXPubKey(0x61);
    const CPubKey takerPub = MakeICXPubKey(0x62);

    BOOST_REQUIRE(mnview.AddBalance(maker, {btcId, 10 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(maker, {DCT_ID{0}, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(taker, {DCT_ID{0}, 100 * COIN}).ok);

    auto run = [&](int height, const auto &msg, const CTransaction &tx) {
        BlockContext blockCtx{static_cast<uint32_t>(height), 10000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        return CICXOrdersConsensus{blockCtx, txCtx}(msg);
    };

    // 1. CloseOrder error paths & TYPE_INTERNAL refund
    CICXCloseOrderMessage closeOrderMissing;
    closeOrderMissing.orderTx = NextICXTestTx();
    BOOST_CHECK(!run(210, closeOrderMissing, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);

    CICXCreateOrderMessage intOrderMsg;
    intOrderMsg.orderType = CICXOrder::TYPE_INTERNAL;
    intOrderMsg.idToken = btcId;
    intOrderMsg.ownerAddress = maker;
    intOrderMsg.receivePubkey = makerPub;
    intOrderMsg.amountFrom = 3 * COIN;
    intOrderMsg.amountToFill = 3 * COIN;
    intOrderMsg.orderPrice = COIN;
    intOrderMsg.expiry = CICXOrder::DEFAULT_EXPIRY;
    const CTransaction intOrderTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(210, intOrderMsg, intOrderTx).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, btcId).nValue, 7 * COIN);

    // Make two offers on intOrderTx: one closed before HTLC (refunds takerFee), one closed after DFCHTLC (no refund)
    CICXMakeOfferMessage offerMsg;
    offerMsg.orderTx = intOrderTx.GetHash();
    offerMsg.amount = 1 * COIN;
    offerMsg.ownerAddress = taker;
    offerMsg.receivePubkey = takerPub;
    offerMsg.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;

    const CTransaction offerTx1 = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(211, offerMsg, offerTx1).ok);
    const CAmount takerDFIAfterOffer1 = mnview.GetBalance(taker, DCT_ID{0}).nValue;

    // CloseOffer error paths
    CICXCloseOfferMessage closeOfferMsg;
    closeOfferMsg.offerTx = NextICXTestTx();
    BOOST_CHECK(!run(212, closeOfferMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);  // missing offer

    closeOfferMsg.offerTx = offerTx1.GetHash();
    BOOST_CHECK(!run(212, closeOfferMsg, MakeICXAuthTx(coins, other, NextICXTestTx())).ok);  // wrong auth

    // Valid CloseOffer on TYPE_INTERNAL without DFCHTLC -> refunds 3 DFI takerFee
    BOOST_REQUIRE(run(212, closeOfferMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, DCT_ID{0}).nValue, takerDFIAfterOffer1 + 3 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetICXMakeOfferStatus({intOrderTx.GetHash(), offerTx1.GetHash()}), CICXMakeOffer::STATUS_CLOSED);

    // Closing already-closed offer fails
    BOOST_CHECK(!run(213, closeOfferMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);

    // Submitting DFCHTLC against closed/expired offer fails
    {
        CICXSubmitDFCHTLCMessage dfcExpired;
        dfcExpired.offerTx = offerTx1.GetHash();
        dfcExpired.amount = 1 * COIN;
        dfcExpired.hash = MakeHTLCHash({'e', 'x', 'p'});
        dfcExpired.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;
        BOOST_CHECK(!run(213, dfcExpired, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    }

    // Second offer on intOrderTx with DFCHTLC submitted -> CloseOffer does NOT refund takerFee
    const CTransaction offerTx2 = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(213, offerMsg, offerTx2).ok);
    {
        CICXSubmitDFCHTLCMessage dfcMsg;
        dfcMsg.offerTx = offerTx2.GetHash();
        dfcMsg.amount = 1 * COIN;
        dfcMsg.hash = MakeHTLCHash({'h', '2'});
        dfcMsg.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;
        BOOST_REQUIRE(run(214, dfcMsg, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    }
    const CAmount takerDFIBeforeClose2 = mnview.GetBalance(taker, DCT_ID{0}).nValue;
    closeOfferMsg.offerTx = offerTx2.GetHash();
    BOOST_REQUIRE(run(215, closeOfferMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, DCT_ID{0}).nValue, takerDFIBeforeClose2);

    // CloseOrder on TYPE_INTERNAL: wrong auth fails; closing while 1 BTC is locked in active DFCHTLC fails (insufficient order escrow)
    CICXCloseOrderMessage closeOrderMsg;
    closeOrderMsg.orderTx = intOrderTx.GetHash();
    BOOST_CHECK(!run(216, closeOrderMsg, MakeICXAuthTx(coins, other, NextICXTestTx())).ok);
    BOOST_CHECK(!run(216, closeOrderMsg, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);

    // Fresh TYPE_INTERNAL order with no locked DFCHTLC: CloseOrder refunds full amountToFill and closes order
    const CAmount makerBTCBeforeClose = mnview.GetBalance(maker, btcId).nValue;
    const CTransaction intOrderTx2 = MakeICXAuthTx(coins, maker, NextICXTestTx());
    intOrderMsg.amountFrom = 2 * COIN;
    intOrderMsg.amountToFill = 2 * COIN;
    BOOST_REQUIRE(run(216, intOrderMsg, intOrderTx2).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, btcId).nValue, makerBTCBeforeClose - 2 * COIN);

    closeOrderMsg.orderTx = intOrderTx2.GetHash();
    BOOST_REQUIRE(run(216, closeOrderMsg, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(maker, btcId).nValue, makerBTCBeforeClose);
    BOOST_CHECK_EQUAL(mnview.GetICXOrderStatus({btcId, intOrderTx2.GetHash()}), CICXOrder::STATUS_CLOSED);

    // Closing already-closed order fails
    BOOST_CHECK(!run(217, closeOrderMsg, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);

    // 2. TYPE_EXTERNAL CloseOffer (post-EunosPaya refund, pre-EunosPaya refund) & CloseOrder
    CICXCreateOrderMessage extOrderMsg;
    extOrderMsg.orderType = CICXOrder::TYPE_EXTERNAL;
    extOrderMsg.idToken = btcId;
    extOrderMsg.ownerAddress = maker;
    extOrderMsg.amountFrom = 2 * COIN;
    extOrderMsg.amountToFill = 2 * COIN;
    extOrderMsg.orderPrice = COIN;
    extOrderMsg.expiry = CICXOrder::DEFAULT_EXPIRY;
    const CTransaction extOrderTx = MakeICXAuthTx(coins, maker, NextICXTestTx());
    BOOST_REQUIRE(run(20, extOrderMsg, extOrderTx).ok);

    // Pre-EunosPaya offer on TYPE_EXTERNAL: fund offerTxidAddr with btcId so pre-EunosPaya CloseOffer refunds both token and takerFee
    offerMsg.orderTx = extOrderTx.GetHash();
    offerMsg.amount = 1 * COIN;
    offerMsg.expiry = CICXMakeOffer::DEFAULT_EXPIRY;
    const CTransaction extOfferPreEP = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(21, offerMsg, extOfferPreEP).ok);
    CScript preEpOfferAddr(extOfferPreEP.GetHash().begin(), extOfferPreEP.GetHash().end());
    BOOST_REQUIRE(mnview.AddBalance(preEpOfferAddr, {btcId, 1 * COIN}).ok);

    const CAmount takerDFIPreClose = mnview.GetBalance(taker, DCT_ID{0}).nValue;
    const CAmount takerBTCPreClose = mnview.GetBalance(taker, btcId).nValue;
    closeOfferMsg.offerTx = extOfferPreEP.GetHash();
    BOOST_REQUIRE(run(22, closeOfferMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, btcId).nValue, takerBTCPreClose + 1 * COIN);
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, DCT_ID{0}).nValue, takerDFIPreClose + 3 * COIN);

    // Submitting EXTHTLC against closed/expired offer on TYPE_EXTERNAL fails
    {
        CICXSubmitEXTHTLCMessage extExpired;
        extExpired.offerTx = extOfferPreEP.GetHash();
        extExpired.amount = 1 * COIN;
        extExpired.hash = MakeHTLCHash({'x'});
        extExpired.htlcscriptAddress = "bc1qexpired";
        extExpired.ownerPubkey = makerPub;
        extExpired.timeout = CICXSubmitEXTHTLC::MINIMUM_TIMEOUT;
        BOOST_CHECK(!run(23, extExpired, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    }

    // Post-EunosPaya offer on TYPE_EXTERNAL without EXTHTLC -> refunds takerFee
    offerMsg.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;
    const CTransaction extOfferPostEP = MakeICXAuthTx(coins, taker, NextICXTestTx());
    BOOST_REQUIRE(run(218, offerMsg, extOfferPostEP).ok);
    const CAmount takerDFIPostClose = mnview.GetBalance(taker, DCT_ID{0}).nValue;
    closeOfferMsg.offerTx = extOfferPostEP.GetHash();
    BOOST_REQUIRE(run(219, closeOfferMsg, MakeICXAuthTx(coins, taker, NextICXTestTx())).ok);
    BOOST_CHECK_EQUAL(mnview.GetBalance(taker, DCT_ID{0}).nValue, takerDFIPostClose + 3 * COIN);

    // CloseOrder on TYPE_EXTERNAL
    closeOrderMsg.orderTx = extOrderTx.GetHash();
    BOOST_REQUIRE(run(220, closeOrderMsg, MakeICXAuthTx(coins, maker, NextICXTestTx())).ok);
    BOOST_CHECK_EQUAL(mnview.GetICXOrderStatus({btcId, extOrderTx.GetHash()}), CICXOrder::STATUS_CLOSED);
}

BOOST_AUTO_TEST_CASE(icx_consensus_df25_missing_btc_token_and_pool_and_zero_reserves) {
    LOCK(cs_main);
    const Consensus::Params consensus = MakeICXConsensus();
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    CCustomCSView mnview(*pcustomcsview);
    SetICXEnabledAttribute(mnview, true);
    BOOST_REQUIRE(mnview.ICXSetTakerFeePerBTC(COIN / 100).ok);

    const CScript maker = MakeICXKeyScript(0x41);
    const CScript taker = MakeICXKeyScript(0x42);
    const CPubKey makerPub = MakeICXPubKey(0x41);
    const CPubKey takerPub = MakeICXPubKey(0x42);
    const uint32_t df25Height = static_cast<uint32_t>(consensus.DF25Height);

    auto run = [&](uint32_t height, const auto &msg, const CTransaction &tx) -> Res {
        BlockContext blockCtx{height, 100000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        return CICXOrdersConsensus{blockCtx, txCtx}(msg);
    };

    // Case 1: Missing BTC token -> DF25 returns error instead of assert(tokenBTC)
    {
        const DCT_ID otherTok = CreateICXToken(mnview, consensus, "OTH", "Other");
        BOOST_REQUIRE(mnview.AddBalance(maker, {otherTok, 10 * COIN}).ok);
        BOOST_REQUIRE(mnview.AddBalance(taker, {DCT_ID{0}, 10 * COIN}).ok);

        CICXOrderView::CICXOrderImpl order;
        order.orderType = CICXOrder::TYPE_INTERNAL;
        order.idToken = otherTok;
        order.ownerAddress = maker;
        order.receivePubkey = makerPub;
        order.amountFrom = 10 * COIN;
        order.amountToFill = 10 * COIN;
        order.orderPrice = COIN;
        order.expiry = CICXOrder::DEFAULT_EXPIRY;
        order.creationTx = NextICXTestTx();
        order.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXCreateOrder(order).ok);

        CICXMakeOfferMessage offerMsg;
        offerMsg.orderTx = order.creationTx;
        offerMsg.amount = 1 * COIN;
        offerMsg.ownerAddress = taker;
        offerMsg.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;

        const Res resInternal = run(df25Height, offerMsg, MakeICXAuthTx(coins, taker, NextICXTestTx()));
        BOOST_CHECK(!resInternal.ok);
        BOOST_CHECK(resInternal.msg.find("BTC token not found") != std::string::npos);

        // External order path also uses SafeCalculateTakerFee
        CICXOrderView::CICXOrderImpl extOrder = order;
        extOrder.orderType = CICXOrder::TYPE_EXTERNAL;
        extOrder.creationTx = NextICXTestTx();
        BOOST_REQUIRE(mnview.ICXCreateOrder(extOrder).ok);

        offerMsg.orderTx = extOrder.creationTx;
        offerMsg.receivePubkey = takerPub;
        const Res resExternal = run(df25Height, offerMsg, MakeICXAuthTx(coins, taker, NextICXTestTx()));
        BOOST_CHECK(!resExternal.ok);
        BOOST_CHECK(resExternal.msg.find("BTC token not found") != std::string::npos);

        // CICXClaimDFCHTLCMessage with missing BTC token returns error instead of assert(res.v != 0)
        CICXOrderView::CICXMakeOfferImpl extOffer;
        extOffer.orderTx = extOrder.creationTx;
        extOffer.amount = 1 * COIN;
        extOffer.takerFee = COIN / 10;
        extOffer.ownerAddress = taker;
        extOffer.receivePubkey = takerPub;
        extOffer.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;
        extOffer.creationTx = NextICXTestTx();
        extOffer.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXMakeOffer(extOffer).ok);

        CICXOrderView::CICXSubmitDFCHTLCImpl dfcHtlc;
        dfcHtlc.offerTx = extOffer.creationTx;
        dfcHtlc.amount = 1 * COIN;
        dfcHtlc.hash = MakeHTLCHash({'m'});
        dfcHtlc.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;
        dfcHtlc.creationTx = NextICXTestTx();
        dfcHtlc.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);
        const CScript htlcTxidAddr(dfcHtlc.creationTx.begin(), dfcHtlc.creationTx.end());
        BOOST_REQUIRE(mnview.AddBalance(htlcTxidAddr, {extOrder.idToken, dfcHtlc.amount}).ok);

        CICXClaimDFCHTLCMessage claimMsg;
        claimMsg.dfchtlcTx = dfcHtlc.creationTx;
        claimMsg.seed = {'m'};
        const Res resClaim = run(df25Height, claimMsg, MakeICXAuthTx(coins, maker, NextICXTestTx()));
        BOOST_CHECK(!resClaim.ok);
        BOOST_CHECK(resClaim.msg.find("BTC token not found") != std::string::npos);
    }

    // Case 2: BTC token exists, BTC-DFI pool pair missing -> DF25 returns error instead of assert(pair)
    const DCT_ID btcId = CreateICXToken(mnview, consensus, "BTC", "Bitcoin");
    BOOST_REQUIRE(mnview.AddBalance(maker, {btcId, 10 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(taker, {DCT_ID{0}, 10 * COIN}).ok);

    CICXOrderView::CICXOrderImpl btcOrder;
    btcOrder.orderType = CICXOrder::TYPE_INTERNAL;
    btcOrder.idToken = btcId;
    btcOrder.ownerAddress = maker;
    btcOrder.receivePubkey = makerPub;
    btcOrder.amountFrom = 10 * COIN;
    btcOrder.amountToFill = 10 * COIN;
    btcOrder.orderPrice = COIN;
    btcOrder.expiry = CICXOrder::DEFAULT_EXPIRY;
    btcOrder.creationTx = NextICXTestTx();
    btcOrder.creationHeight = df25Height;
    BOOST_REQUIRE(mnview.ICXCreateOrder(btcOrder).ok);

    CICXMakeOfferMessage offerMsg;
    offerMsg.orderTx = btcOrder.creationTx;
    offerMsg.amount = 1 * COIN;
    offerMsg.ownerAddress = taker;
    offerMsg.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;

    const Res resNoPool = run(df25Height, offerMsg, MakeICXAuthTx(coins, taker, NextICXTestTx()));
    BOOST_CHECK(!resNoPool.ok);
    BOOST_CHECK(resNoPool.msg.find("BTC-DFI pool pair not found") != std::string::npos);

    // Case 3: Pool pair exists with zero reserveB (and then zero reserveA) -> DF25 returns division by zero error
    const DCT_ID poolTokenId = CreateICXToken(mnview, consensus, "BTC-DFI", "BTC-DFI LP");
    CPoolPair pool;
    pool.idTokenA = DCT_ID{0};
    pool.idTokenB = btcId;
    pool.commission = COIN / 500;
    pool.ownerAddress = MakeICXKeyScript(0x01);
    pool.status = true;
    pool.totalLiquidity = COIN;
    BOOST_REQUIRE(mnview.SetPoolPair(poolTokenId, 10, pool).ok);

    pool.reserveA = 10000 * COIN;
    pool.reserveB = 0;
    BOOST_REQUIRE(mnview.SetPoolPair(poolTokenId, 10, pool).ok);
    const Res resZeroB = run(df25Height, offerMsg, MakeICXAuthTx(coins, taker, NextICXTestTx()));
    BOOST_CHECK(!resZeroB.ok);
    BOOST_CHECK(resZeroB.msg.find("division by zero") != std::string::npos);

    // Reversed pair ordering (idTokenA == BTC, idTokenB == DFI) with zero reserveA
    {
        CCustomCSView mnviewRev(*pcustomcsview);
        SetICXEnabledAttribute(mnviewRev, true);
        BOOST_REQUIRE(mnviewRev.ICXSetTakerFeePerBTC(COIN / 100).ok);
        DCT_ID btcIdRev;
        SetupBTCAndPool(mnviewRev, consensus, btcIdRev, /*dfiFirst=*/false, 10000 * COIN, /*btcReserve=*/0);
        BOOST_REQUIRE(mnviewRev.AddBalance(maker, {btcIdRev, 10 * COIN}).ok);
        BOOST_REQUIRE(mnviewRev.AddBalance(taker, {DCT_ID{0}, 10 * COIN}).ok);

        CICXOrderView::CICXOrderImpl revOrder = btcOrder;
        revOrder.idToken = btcIdRev;
        revOrder.creationTx = NextICXTestTx();
        BOOST_REQUIRE(mnviewRev.ICXCreateOrder(revOrder).ok);

        CICXMakeOfferMessage revOfferMsg = offerMsg;
        revOfferMsg.orderTx = revOrder.creationTx;

        const CTransaction revOfferTx = MakeICXAuthTx(coins, taker, NextICXTestTx());
        BlockContext blockCtx{df25Height, 100000, consensus, &mnviewRev};
        TransactionContext txCtx{coins, revOfferTx, blockCtx, 1};
        const Res resZeroA = CICXOrdersConsensus{blockCtx, txCtx}(revOfferMsg);
        BOOST_CHECK(!resZeroA.ok);
        BOOST_CHECK_MESSAGE(resZeroA.msg.find("division by zero") != std::string::npos, "resZeroA.msg=" + resZeroA.msg);
    }
}

BOOST_AUTO_TEST_CASE(icx_consensus_df25_overflow_dust_and_timeout_guards) {
    LOCK(cs_main);
    const Consensus::Params consensus = MakeICXConsensus();
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    CCustomCSView mnview(*pcustomcsview);
    SetICXEnabledAttribute(mnview, true);
    BOOST_REQUIRE(mnview.ICXSetTakerFeePerBTC(COIN / 100).ok);

    DCT_ID btcId;
    SetupBTCAndPool(mnview, consensus, btcId);

    const CScript maker = MakeICXKeyScript(0x51);
    const CScript taker = MakeICXKeyScript(0x52);
    const CPubKey makerPub = MakeICXPubKey(0x51);
    const CPubKey takerPub = MakeICXPubKey(0x52);
    const uint32_t preDf25Height = static_cast<uint32_t>(consensus.DF25Height - 1);
    const uint32_t df25Height = static_cast<uint32_t>(consensus.DF25Height);

    BOOST_REQUIRE(mnview.AddBalance(maker, {btcId, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(maker, {DCT_ID{0}, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(taker, {btcId, 100 * COIN}).ok);
    BOOST_REQUIRE(mnview.AddBalance(taker, {DCT_ID{0}, 100 * COIN}).ok);

    auto run = [&](uint32_t height, const auto &msg, const CTransaction &tx) -> Res {
        BlockContext blockCtx{height, 100000, consensus, &mnview};
        TransactionContext txCtx{coins, tx, blockCtx, 1};
        return CICXOrdersConsensus{blockCtx, txCtx}(msg);
    };

    // 1. Dust BTCAmount == 0 in CICXSubmitEXTHTLCMessage (TYPE_EXTERNAL)
    {
        CICXOrderView::CICXOrderImpl extOrder;
        extOrder.orderType = CICXOrder::TYPE_EXTERNAL;
        extOrder.idToken = btcId;
        extOrder.ownerAddress = maker;
        extOrder.receivePubkey = makerPub;
        extOrder.amountFrom = 10 * COIN;
        extOrder.amountToFill = 10 * COIN;
        extOrder.orderPrice = 10 * COIN;  // DivideAmounts(offer->amount=1, orderPrice=10*COIN) == 0
        extOrder.expiry = CICXOrder::DEFAULT_EXPIRY;
        extOrder.creationTx = NextICXTestTx();
        extOrder.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXCreateOrder(extOrder).ok);

        CICXOrderView::CICXMakeOfferImpl offer;
        offer.orderTx = extOrder.creationTx;
        offer.amount = 1;  // dust DFC amount -> BTCAmount == 0
        offer.takerFee = COIN / 100;
        offer.ownerAddress = taker;
        offer.receivePubkey = takerPub;
        offer.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;
        offer.creationTx = NextICXTestTx();
        offer.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXMakeOffer(offer).ok);

        CICXSubmitEXTHTLCMessage extMsg;
        extMsg.offerTx = offer.creationTx;
        extMsg.amount = 0;  // calcAmount = MultiplyAmounts(0, orderPrice) = 0 < offer->amount (1)
        extMsg.hash = MakeHTLCHash({'d'});
        extMsg.htlcscriptAddress = "bc1qdust";
        extMsg.ownerPubkey = makerPub;
        extMsg.timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;

        const Res res = run(df25Height, extMsg, MakeICXAuthTx(coins, maker, NextICXTestTx()));
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("calculated BTC amount is zero") != std::string::npos);
    }

    // 2. MultiplyAmounts overflow in CICXSubmitDFCHTLCMessage (TYPE_INTERNAL) and CICXSubmitEXTHTLCMessage (TYPE_EXTERNAL)
    {
        CICXOrderView::CICXOrderImpl intOrder;
        intOrder.orderType = CICXOrder::TYPE_INTERNAL;
        intOrder.idToken = btcId;
        intOrder.ownerAddress = maker;
        intOrder.receivePubkey = makerPub;
        intOrder.amountFrom = 10 * COIN;
        intOrder.amountToFill = 10 * COIN;
        intOrder.orderPrice = std::numeric_limits<CAmount>::max() / 2;
        intOrder.expiry = CICXOrder::DEFAULT_EXPIRY;
        intOrder.creationTx = NextICXTestTx();
        intOrder.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXCreateOrder(intOrder).ok);

        CICXOrderView::CICXMakeOfferImpl offer;
        offer.orderTx = intOrder.creationTx;
        offer.amount = 10 * COIN;
        offer.takerFee = COIN / 100;
        offer.ownerAddress = taker;
        offer.receivePubkey = takerPub;
        offer.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;
        offer.creationTx = NextICXTestTx();
        offer.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXMakeOffer(offer).ok);

        CICXSubmitDFCHTLCMessage dfcMsg;
        dfcMsg.offerTx = offer.creationTx;
        dfcMsg.amount = 10 * COIN;  // amount * orderPrice overflows CAmount
        dfcMsg.hash = MakeHTLCHash({'o'});
        dfcMsg.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;

        const Res resDfc = run(df25Height, dfcMsg, MakeICXAuthTx(coins, maker, NextICXTestTx()));
        BOOST_CHECK(!resDfc.ok);
        BOOST_CHECK(resDfc.msg.find("overflow") != std::string::npos);

        CICXOrderView::CICXOrderImpl extOrder = intOrder;
        extOrder.orderType = CICXOrder::TYPE_EXTERNAL;
        extOrder.creationTx = NextICXTestTx();
        BOOST_REQUIRE(mnview.ICXCreateOrder(extOrder).ok);

        CICXOrderView::CICXMakeOfferImpl extOffer = offer;
        extOffer.orderTx = extOrder.creationTx;
        extOffer.creationTx = NextICXTestTx();
        BOOST_REQUIRE(mnview.ICXMakeOffer(extOffer).ok);

        CICXSubmitEXTHTLCMessage extMsg;
        extMsg.offerTx = extOffer.creationTx;
        extMsg.amount = 10 * COIN;  // amount * orderPrice overflows CAmount
        extMsg.hash = MakeHTLCHash({'o'});
        extMsg.htlcscriptAddress = "bc1qoverflow";
        extMsg.ownerPubkey = makerPub;
        extMsg.timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;

        const Res resExt = run(df25Height, extMsg, MakeICXAuthTx(coins, maker, NextICXTestTx()));
        BOOST_CHECK(!resExt.ok);
        BOOST_CHECK(resExt.msg.find("overflow") != std::string::npos);
    }

    // 3. uint32_t timeout overflow & underflow in CICXSubmitEXTHTLCMessage (TYPE_INTERNAL)
    //    and CICXSubmitDFCHTLCMessage (TYPE_EXTERNAL)
    {
        CICXOrderView::CICXOrderImpl intOrder;
        intOrder.orderType = CICXOrder::TYPE_INTERNAL;
        intOrder.idToken = btcId;
        intOrder.ownerAddress = maker;
        intOrder.receivePubkey = makerPub;
        intOrder.amountFrom = 10 * COIN;
        intOrder.amountToFill = 10 * COIN;
        intOrder.orderPrice = COIN;
        intOrder.expiry = 100000000;
        intOrder.creationTx = NextICXTestTx();
        intOrder.creationHeight = preDf25Height;
        BOOST_REQUIRE(mnview.ICXCreateOrder(intOrder).ok);

        CICXOrderView::CICXMakeOfferImpl offer;
        offer.orderTx = intOrder.creationTx;
        offer.amount = 1 * COIN;
        offer.takerFee = COIN / 100;
        offer.ownerAddress = taker;
        offer.receivePubkey = takerPub;
        offer.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;
        offer.creationTx = NextICXTestTx();
        offer.creationHeight = preDf25Height;
        BOOST_REQUIRE(mnview.ICXMakeOffer(offer).ok);

        // DFCHTLC already expired at preDf25Height/df25Height (creationHeight=10, timeout=100 -> expiry=110 < 249)
        CICXOrderView::CICXSubmitDFCHTLCImpl dfcHtlc;
        dfcHtlc.offerTx = offer.creationTx;
        dfcHtlc.amount = 1 * COIN;
        dfcHtlc.hash = MakeHTLCHash({'t'});
        dfcHtlc.timeout = 100;
        dfcHtlc.creationTx = NextICXTestTx();
        dfcHtlc.creationHeight = 10;
        BOOST_REQUIRE(mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);

        CICXSubmitEXTHTLCMessage extMsg;
        extMsg.offerTx = offer.creationTx;
        extMsg.amount = 1 * COIN;
        extMsg.hash = dfcHtlc.hash;
        extMsg.htlcscriptAddress = "bc1qtimeout";
        extMsg.ownerPubkey = takerPub;
        extMsg.timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_2ND_TIMEOUT;

        // Below DF25Height: subtraction (110 - 249) underflows uint32_t and falsely passes
        const Res resPreDf25 = run(preDf25Height, extMsg, MakeICXAuthTx(coins, taker, NextICXTestTx()));
        BOOST_CHECK(resPreDf25.ok);

        // At DF25Height: properly rejected without underflow (on a fresh offer)
        CICXOrderView::CICXMakeOfferImpl offer2 = offer;
        offer2.creationTx = NextICXTestTx();
        offer2.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXMakeOffer(offer2).ok);
        CICXOrderView::CICXSubmitDFCHTLCImpl dfcHtlc2 = dfcHtlc;
        dfcHtlc2.offerTx = offer2.creationTx;
        dfcHtlc2.creationTx = NextICXTestTx();
        BOOST_REQUIRE(mnview.ICXSubmitDFCHTLC(dfcHtlc2).ok);
        extMsg.offerTx = offer2.creationTx;
        const Res resUnderflow = run(df25Height, extMsg, MakeICXAuthTx(coins, taker, NextICXTestTx()));
        BOOST_CHECK(!resUnderflow.ok);
        BOOST_CHECK(resUnderflow.msg.find("expiration period of 1st htlc") != std::string::npos);

        // Timeout multiplication overflow: timeout * EUNOSPAYA_BTC_BLOCKS_IN_DFI_BLOCKS overflows uint32_t
        CICXOrderView::CICXMakeOfferImpl offer3 = offer;
        offer3.creationTx = NextICXTestTx();
        offer3.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXMakeOffer(offer3).ok);
        CICXOrderView::CICXSubmitDFCHTLCImpl dfcHtlc3 = dfcHtlc;
        dfcHtlc3.offerTx = offer3.creationTx;
        dfcHtlc3.creationTx = NextICXTestTx();
        dfcHtlc3.creationHeight = df25Height;
        dfcHtlc3.timeout = 2000;
        BOOST_REQUIRE(mnview.ICXSubmitDFCHTLC(dfcHtlc3).ok);
        extMsg.offerTx = offer3.creationTx;
        extMsg.timeout = (std::numeric_limits<uint32_t>::max() / CICXSubmitEXTHTLC::EUNOSPAYA_BTC_BLOCKS_IN_DFI_BLOCKS) + 1;
        const Res resMulOverflow = run(df25Height, extMsg, MakeICXAuthTx(coins, taker, NextICXTestTx()));
        BOOST_CHECK(!resMulOverflow.ok);
        BOOST_CHECK(resMulOverflow.msg.find("order will expire before ext htlc expires") != std::string::npos);

        // CICXSubmitDFCHTLCMessage (TYPE_EXTERNAL) underflow when exthtlc is already expired
        CICXOrderView::CICXOrderImpl extOrder = intOrder;
        extOrder.orderType = CICXOrder::TYPE_EXTERNAL;
        extOrder.creationTx = NextICXTestTx();
        extOrder.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXCreateOrder(extOrder).ok);

        CICXOrderView::CICXMakeOfferImpl extOffer = offer;
        extOffer.orderTx = extOrder.creationTx;
        extOffer.creationTx = NextICXTestTx();
        extOffer.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXMakeOffer(extOffer).ok);

        CICXOrderView::CICXSubmitEXTHTLCImpl extHtlc;
        extHtlc.offerTx = extOffer.creationTx;
        extHtlc.amount = 1 * COIN;
        extHtlc.hash = MakeHTLCHash({'u'});
        extHtlc.htlcscriptAddress = "bc1qextexpired";
        extHtlc.ownerPubkey = makerPub;
        extHtlc.timeout = 10;
        extHtlc.creationTx = NextICXTestTx();
        extHtlc.creationHeight = 10;  // expiry = 10 + 10*10 = 110 < df25Height (250)
        BOOST_REQUIRE(mnview.ICXSubmitEXTHTLC(extHtlc).ok);

        CICXSubmitDFCHTLCMessage dfcMsg;
        dfcMsg.offerTx = extOffer.creationTx;
        dfcMsg.amount = 1 * COIN;
        dfcMsg.hash = extHtlc.hash;
        dfcMsg.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_2ND_TIMEOUT;
        const Res resExtUnderflow = run(df25Height, dfcMsg, MakeICXAuthTx(coins, taker, NextICXTestTx()));
        BOOST_CHECK(!resExtUnderflow.ok);
        BOOST_CHECK(resExtUnderflow.msg.find("expiration period of 1st htlc") != std::string::npos);
    }

    // 4. CICXClaimDFCHTLCMessage amountToFill underflow guard under DF25
    {
        CICXOrderView::CICXOrderImpl extOrder;
        extOrder.orderType = CICXOrder::TYPE_EXTERNAL;
        extOrder.idToken = btcId;
        extOrder.ownerAddress = maker;
        extOrder.receivePubkey = makerPub;
        extOrder.amountFrom = 1 * COIN / 2;
        extOrder.amountToFill = 1 * COIN / 2;  // smaller than filled amount (1 COIN)
        extOrder.orderPrice = COIN;
        extOrder.expiry = CICXOrder::DEFAULT_EXPIRY;
        extOrder.creationTx = NextICXTestTx();
        extOrder.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXCreateOrder(extOrder).ok);

        CICXOrderView::CICXMakeOfferImpl offer;
        offer.orderTx = extOrder.creationTx;
        offer.amount = 1 * COIN;
        offer.takerFee = COIN / 100;
        offer.ownerAddress = taker;
        offer.receivePubkey = takerPub;
        offer.expiry = CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;
        offer.creationTx = NextICXTestTx();
        offer.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXMakeOffer(offer).ok);

        CICXOrderView::CICXSubmitDFCHTLCImpl dfcHtlc;
        dfcHtlc.offerTx = offer.creationTx;
        dfcHtlc.amount = 1 * COIN;
        dfcHtlc.hash = MakeHTLCHash({'c'});
        dfcHtlc.timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;
        dfcHtlc.creationTx = NextICXTestTx();
        dfcHtlc.creationHeight = df25Height;
        BOOST_REQUIRE(mnview.ICXSubmitDFCHTLC(dfcHtlc).ok);
        const CScript htlcTxidAddr(dfcHtlc.creationTx.begin(), dfcHtlc.creationTx.end());
        BOOST_REQUIRE(mnview.AddBalance(htlcTxidAddr, {btcId, dfcHtlc.amount}).ok);

        CICXClaimDFCHTLCMessage claimMsg;
        claimMsg.dfchtlcTx = dfcHtlc.creationTx;
        claimMsg.seed = {'c'};
        const Res resClaim = run(df25Height, claimMsg, MakeICXAuthTx(coins, maker, NextICXTestTx()));
        BOOST_CHECK(!resClaim.ok);
        BOOST_CHECK(resClaim.msg.find("filled amount exceeds order remaining amount") != std::string::npos);
    }
}

BOOST_AUTO_TEST_SUITE_END()
