// Copyright (c) 2023 The DeFi Blockchain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <dfi/consensus/icxorders.h>
#include <dfi/errors.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>

bool IsICXEnabled(const int height, const CCustomCSView &view, const Consensus::Params &consensus) {
    if (height >= consensus.DF22MetachainHeight) {
        const CDataStructureV0 enabledKey{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::ICXEnabled};
        const auto attributes = view.GetAttributesConst();
        return attributes->GetValue(enabledKey, false);
    }
    // ICX transactions allowed before NextNetwrokUpgrade and some of these conditions
    else if (height < consensus.DF13FortCanningParkHeight || IsRegtestNetwork() ||
             (IsTestNetwork() && static_cast<int>(height) >= 1250000)) {
        return true;
    }

    // ICX transactions disabled in all other cases
    return false;
}

static CAmount GetDFIperBTC(const CPoolPair &BTCDFIPoolPair) {
    if (BTCDFIPoolPair.idTokenA == DCT_ID({0})) {
        return DivideAmounts(BTCDFIPoolPair.reserveA, BTCDFIPoolPair.reserveB);
    }
    return DivideAmounts(BTCDFIPoolPair.reserveB, BTCDFIPoolPair.reserveA);
}

static ResVal<CAmount> SafeGetDFIperBTC(const CPoolPair &BTCDFIPoolPair) {
    if (BTCDFIPoolPair.idTokenA == DCT_ID({0})) {
        return SafeDivideAmounts(BTCDFIPoolPair.reserveA, BTCDFIPoolPair.reserveB);
    }
    return SafeDivideAmounts(BTCDFIPoolPair.reserveB, BTCDFIPoolPair.reserveA);
}

ResVal<CAmount> CICXOrdersConsensus::SafeCalculateTakerFee(const CAmount amount,
                                                           const std::string &txType,
                                                           const std::string &txid) const {
    auto &mnview = blockCtx.GetView();
    if (amount < 0) {
        return Res::Err("taker fee base amount cannot be negative");
    }
    const auto feePerBTC = mnview.ICXGetTakerFeePerBTC();
    if (feePerBTC < 0) {
        return Res::Err("taker fee per BTC cannot be negative");
    }
    auto tokenBTC = mnview.GetToken(CICXOrder::TOKEN_BTC);
    if (!tokenBTC) {
        return Res::Err("BTC token not found");
    }
    auto pair = mnview.GetPoolPair(tokenBTC->first, DCT_ID{0});
    if (!pair) {
        return Res::Err("BTC-DFI pool pair not found");
    }
    auto dfiPerBTC = SafeGetDFIperBTC(pair->second);
    if (!dfiPerBTC) {
        return dfiPerBTC;
    }
    auto feeInBTC = SafeMultiplyAmounts(amount, feePerBTC);
    if (!feeInBTC) {
        return feeInBTC;
    }
    auto takerFee = SafeMultiplyAmounts(*feeInBTC.val, *dfiPerBTC.val);
    if (!takerFee) {
        return takerFee;
    }
    if (LogAcceptCategory(BCLog::ICXBUG)) {
        UniValue result(UniValue::VOBJ);
        result.pushKV("calc_type", txType);
        result.pushKV("calc_tx", txid);
        result.pushKV("calc_start_amount", GetDecimalString(amount));
        result.pushKV("calc_fee_per_btc", GetDecimalString(feePerBTC));
        result.pushKV("calc_pool_dfi_per_btc", GetDecimalString(*dfiPerBTC.val));
        result.pushKV("calc_taker_fee_in_btc", GetDecimalString(*feeInBTC.val));
        result.pushKV("calc_taker_fee_in_dfi", GetDecimalString(*takerFee.val));
        LogPrint(BCLog::ICXBUG, "ICXCalc: %s\n", result.write(0));
    }
    return takerFee;
}

CAmount CICXOrdersConsensus::CalculateTakerFee(const CAmount amount,
                                               const std::string &txType,
                                               const std::string &txid) const {
    auto &mnview = blockCtx.GetView();
    auto tokenBTC = mnview.GetToken(CICXOrder::TOKEN_BTC);
    assert(tokenBTC);
    auto pair = mnview.GetPoolPair(tokenBTC->first, DCT_ID{0});
    assert(pair);
    auto takerFee =
        (arith_uint256(amount) * mnview.ICXGetTakerFeePerBTC() / COIN * GetDFIperBTC(pair->second) / COIN).GetLow64();
    if (LogAcceptCategory(BCLog::ICXBUG)) {
        UniValue result(UniValue::VOBJ);
        result.pushKV("calc_type", txType);
        result.pushKV("calc_tx", txid);
        result.pushKV("calc_start_amount", GetDecimalString(amount));
        result.pushKV("calc_fee_per_btc", GetDecimalString(mnview.ICXGetTakerFeePerBTC()));
        result.pushKV("calc_pool_dfi_per_btc", GetDecimalString(GetDFIperBTC(pair->second)));
        result.pushKV("calc_taker_fee_in_btc",
                      GetDecimalString(((arith_uint256(amount) * mnview.ICXGetTakerFeePerBTC() / COIN).GetLow64())));
        result.pushKV("calc_taker_fee_in_dfi", GetDecimalString(takerFee));
        LogPrint(BCLog::ICXBUG, "ICXCalc: %s\n", result.write(0));
    }
    return takerFee;
}

DCT_ID CICXOrdersConsensus::FindTokenByPartialSymbolName(const std::string &symbol) const {
    DCT_ID res{0};
    auto &mnview = blockCtx.GetView();
    mnview.ForEachToken(
        [&](DCT_ID id, CTokenImplementation token) {
            if (token.symbol.find(symbol) == 0) {
                res = id;
                return false;
            }
            return true;
        },
        DCT_ID{1});
    assert(res.v != 0);
    return res;
}

std::optional<DCT_ID> CICXOrdersConsensus::TryFindTokenByPartialSymbolName(const std::string &symbol) const {
    DCT_ID res{0};
    auto &mnview = blockCtx.GetView();
    mnview.ForEachToken(
        [&](DCT_ID id, CTokenImplementation token) {
            if (token.symbol.find(symbol) == 0) {
                res = id;
                return false;
            }
            return true;
        },
        DCT_ID{1});
    if (res.v == 0) {
        return std::nullopt;
    }
    return res;
}

Res CICXOrdersConsensus::operator()(const CICXCreateOrderMessage &obj) const {
    const auto &consensus = txCtx.GetConsensus();
    const auto height = txCtx.GetHeight();
    const auto &tx = txCtx.GetTransaction();
    auto &mnview = blockCtx.GetView();
    if (!IsICXEnabled(height, mnview, consensus)) {
        return DeFiErrors::ICXDisabled();
    }

    if (auto res = CheckCustomTx(); !res) {
        return res;
    }

    CICXOrderImplemetation order;
    static_cast<CICXOrder &>(order) = obj;

    order.creationTx = tx.GetHash();
    order.creationHeight = height;

    if (!HasAuth(order.ownerAddress)) {
        return Res::Err("tx must have at least one input from order owner");
    }

    if (!mnview.GetToken(order.idToken)) {
        return Res::Err("token %s does not exist!", order.idToken.ToString());
    }

    if (order.orderType == CICXOrder::TYPE_INTERNAL) {
        if (!order.receivePubkey.IsFullyValid()) {
            return Res::Err("receivePubkey must be valid pubkey");
        }

        // subtract the balance from tokenFrom to dedicate them for the order
        CScript txidAddr(order.creationTx.begin(), order.creationTx.end());
        CalculateOwnerRewards(order.ownerAddress);
        if (auto res = TransferTokenBalance(order.idToken, order.amountFrom, order.ownerAddress, txidAddr); !res) {
            return res;
        }
    }

    return mnview.ICXCreateOrder(order);
}

Res CICXOrdersConsensus::operator()(const CICXMakeOfferMessage &obj) const {
    const auto &consensus = txCtx.GetConsensus();
    const auto height = txCtx.GetHeight();
    const auto &tx = txCtx.GetTransaction();
    auto &mnview = blockCtx.GetView();

    if (!IsICXEnabled(height, mnview, consensus)) {
        return DeFiErrors::ICXDisabled();
    }

    if (auto res = CheckCustomTx(); !res) {
        return res;
    }

    CICXMakeOfferImplemetation makeoffer;
    static_cast<CICXMakeOffer &>(makeoffer) = obj;

    makeoffer.creationTx = tx.GetHash();
    makeoffer.creationHeight = height;

    if (!HasAuth(makeoffer.ownerAddress)) {
        return Res::Err("tx must have at least one input from order owner");
    }

    auto order = mnview.GetICXOrderByCreationTx(makeoffer.orderTx);
    if (!order) {
        return Res::Err("order with creation tx " + makeoffer.orderTx.GetHex() + " does not exists!");
    }

    auto expiry = static_cast<int>(height) < consensus.DF10EunosPayaHeight ? CICXMakeOffer::DEFAULT_EXPIRY
                                                                           : CICXMakeOffer::EUNOSPAYA_DEFAULT_EXPIRY;

    if (makeoffer.expiry < expiry) {
        return Res::Err("offer expiry must be greater than %d!", expiry - 1);
    }

    CScript txidAddr(makeoffer.creationTx.begin(), makeoffer.creationTx.end());

    const bool df25 = Consensus::IsDF25Active(height, consensus);
    if (order->orderType == CICXOrder::TYPE_INTERNAL) {
        // calculating takerFee
        if (df25) {
            auto safeFee = SafeCalculateTakerFee(makeoffer.amount, "CICXMakeOfferMessage", tx.GetHash().ToString());
            if (!safeFee) {
                return safeFee;
            }
            makeoffer.takerFee = *safeFee.val;
        } else {
            makeoffer.takerFee = CalculateTakerFee(makeoffer.amount, "CICXMakeOfferMessage", tx.GetHash().ToString());
        }
    } else if (order->orderType == CICXOrder::TYPE_EXTERNAL) {
        if (!makeoffer.receivePubkey.IsFullyValid()) {
            return Res::Err("receivePubkey must be valid pubkey");
        }

        // calculating takerFee
        if (df25) {
            auto safeBTCAmount = SafeDivideAmounts(makeoffer.amount, order->orderPrice);
            if (!safeBTCAmount) {
                return safeBTCAmount;
            }
            auto safeFee = SafeCalculateTakerFee(*safeBTCAmount.val, "CICXMakeOfferMessage", tx.GetHash().ToString());
            if (!safeFee) {
                return safeFee;
            }
            makeoffer.takerFee = *safeFee.val;
        } else {
            CAmount BTCAmount(static_cast<CAmount>(
                (arith_uint256(makeoffer.amount) * arith_uint256(COIN) / arith_uint256(order->orderPrice)).GetLow64()));
            makeoffer.takerFee = CalculateTakerFee(BTCAmount, "CICXMakeOfferMessage", tx.GetHash().ToString());
        }
    }

    // locking takerFee in offer txidaddr
    CalculateOwnerRewards(makeoffer.ownerAddress);
    if (auto res = TransferTokenBalance(DCT_ID{0}, makeoffer.takerFee, makeoffer.ownerAddress, txidAddr); !res) {
        return res;
    }

    return mnview.ICXMakeOffer(makeoffer);
}

Res CICXOrdersConsensus::operator()(const CICXSubmitDFCHTLCMessage &obj) const {
    const auto &consensus = txCtx.GetConsensus();
    const auto height = txCtx.GetHeight();
    const auto &tx = txCtx.GetTransaction();
    auto &mnview = blockCtx.GetView();

    if (!IsICXEnabled(height, mnview, consensus)) {
        return DeFiErrors::ICXDisabled();
    }

    if (auto res = CheckCustomTx(); !res) {
        return res;
    }

    CICXSubmitDFCHTLCImplemetation submitdfchtlc;
    static_cast<CICXSubmitDFCHTLC &>(submitdfchtlc) = obj;

    submitdfchtlc.creationTx = tx.GetHash();
    submitdfchtlc.creationHeight = height;

    auto offer = mnview.GetICXMakeOfferByCreationTx(submitdfchtlc.offerTx);
    if (!offer) {
        return Res::Err("offer with creation tx %s does not exists!", submitdfchtlc.offerTx.GetHex());
    }

    auto order = mnview.GetICXOrderByCreationTx(offer->orderTx);
    if (!order) {
        return Res::Err("order with creation tx %s does not exists!", offer->orderTx.GetHex());
    }

    const bool df25 = Consensus::IsDF25Active(height, consensus);
    if (df25) {
        if (static_cast<uint64_t>(order->creationHeight) + order->expiry <
            static_cast<uint64_t>(height) + submitdfchtlc.timeout) {
            return Res::Err("order will expire before dfc htlc expires!");
        }
    } else if (order->creationHeight + order->expiry < height + submitdfchtlc.timeout) {
        return Res::Err("order will expire before dfc htlc expires!");
    }
    if (mnview.HasICXSubmitDFCHTLCOpen(submitdfchtlc.offerTx)) {
        return Res::Err("dfc htlc already submitted!");
    }

    CScript srcAddr;
    if (order->orderType == CICXOrder::TYPE_INTERNAL) {
        // check auth
        if (!HasAuth(order->ownerAddress)) {
            return Res::Err("tx must have at least one input from order owner");
        }
        if (!mnview.HasICXMakeOfferOpen(offer->orderTx, submitdfchtlc.offerTx)) {
            return Res::Err("offerTx (%s) has expired", submitdfchtlc.offerTx.GetHex());
        }

        uint32_t timeout;
        if (static_cast<int>(height) < consensus.DF10EunosPayaHeight) {
            timeout = CICXSubmitDFCHTLC::MINIMUM_TIMEOUT;
        } else {
            timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;
        }

        if (submitdfchtlc.timeout < timeout) {
            return Res::Err("timeout must be greater than %d", timeout - 1);
        }

        srcAddr = CScript(order->creationTx.begin(), order->creationTx.end());

        CScript offerTxidAddr(offer->creationTx.begin(), offer->creationTx.end());

        CAmount calcAmount;
        if (df25) {
            auto safeCalcAmount = SafeMultiplyAmounts(submitdfchtlc.amount, order->orderPrice);
            if (!safeCalcAmount) {
                return safeCalcAmount;
            }
            calcAmount = *safeCalcAmount.val;
        } else {
            calcAmount = MultiplyAmounts(submitdfchtlc.amount, order->orderPrice);
        }
        if (calcAmount > offer->amount) {
            return Res::Err("amount must be lower or equal the offer one");
        }

        CAmount takerFee = offer->takerFee;
        // EunosPaya: calculating adjusted takerFee only if amount in htlc different than in offer
        if (static_cast<int>(height) >= consensus.DF10EunosPayaHeight) {
            if (calcAmount < offer->amount) {
                if (df25) {
                    auto safeTakerFee = SafeMultiplyDivideAmounts(calcAmount, offer->takerFee, offer->amount);
                    if (!safeTakerFee) {
                        return safeTakerFee;
                    }
                    takerFee = *safeTakerFee.val;
                } else {
                    auto BTCAmount = MultiplyAmounts(submitdfchtlc.amount, order->orderPrice);
                    takerFee = (arith_uint256(BTCAmount) * offer->takerFee / offer->amount).GetLow64();
                }
            }
        } else {
            if (df25) {
                auto safeFee =
                    SafeCalculateTakerFee(calcAmount, "CICXSubmitDFCHTLCMessage", tx.GetHash().ToString());
                if (!safeFee) {
                    return safeFee;
                }
                takerFee = *safeFee.val;
            } else {
                auto BTCAmount = MultiplyAmounts(submitdfchtlc.amount, order->orderPrice);
                takerFee = CalculateTakerFee(BTCAmount, "CICXSubmitDFCHTLCMessage", tx.GetHash().ToString());
            }
        }

        // refund the rest of locked takerFee if there is difference
        if (offer->takerFee - takerFee) {
            CalculateOwnerRewards(offer->ownerAddress);
            if (auto res =
                    TransferTokenBalance(DCT_ID{0}, offer->takerFee - takerFee, offerTxidAddr, offer->ownerAddress);
                !res) {
                return res;
            }

            // update the offer with adjusted takerFee
            offer->takerFee = takerFee;
            mnview.ICXUpdateMakeOffer(*offer);
        }

        // burn takerFee
        if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee, offerTxidAddr, consensus.burnAddress); !res) {
            return res;
        }

        // burn makerDeposit
        CalculateOwnerRewards(order->ownerAddress);
        if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee, order->ownerAddress, consensus.burnAddress);
            !res) {
            return res;
        }

    } else if (order->orderType == CICXOrder::TYPE_EXTERNAL) {
        // check auth
        if (!HasAuth(offer->ownerAddress)) {
            return Res::Err("tx must have at least one input from offer owner");
        }

        srcAddr = offer->ownerAddress;
        CalculateOwnerRewards(offer->ownerAddress);

        auto exthtlc = mnview.HasICXSubmitEXTHTLCOpen(submitdfchtlc.offerTx);
        if (!exthtlc) {
            return Res::Err("offer (%s) needs to have ext htlc submitted first, but no external htlc found!",
                            submitdfchtlc.offerTx.GetHex());
        }

        CAmount calcAmount;
        if (df25) {
            auto safeCalcAmount = SafeMultiplyAmounts(exthtlc->amount, order->orderPrice);
            if (!safeCalcAmount) {
                return safeCalcAmount;
            }
            calcAmount = *safeCalcAmount.val;
        } else {
            calcAmount = MultiplyAmounts(exthtlc->amount, order->orderPrice);
        }
        if (submitdfchtlc.amount != calcAmount) {
            return Res::Err("amount must be equal to calculated exthtlc amount");
        }

        if (submitdfchtlc.hash != exthtlc->hash) {
            return Res::Err("Invalid hash, dfc htlc hash is different than extarnal htlc hash - %s != %s",
                            submitdfchtlc.hash.GetHex(),
                            exthtlc->hash.GetHex());
        }

        uint32_t timeout, btcBlocksInDfi;
        if (static_cast<int>(height) < consensus.DF10EunosPayaHeight) {
            timeout = CICXSubmitDFCHTLC::MINIMUM_2ND_TIMEOUT;
            btcBlocksInDfi = CICXSubmitEXTHTLC::BTC_BLOCKS_IN_DFI_BLOCKS;
        } else {
            timeout = CICXSubmitDFCHTLC::EUNOSPAYA_MINIMUM_2ND_TIMEOUT;
            btcBlocksInDfi = CICXSubmitEXTHTLC::BTC_BLOCKS_IN_DFI_BLOCKS;
        }

        if (submitdfchtlc.timeout < timeout) {
            return Res::Err("timeout must be greater than %d", timeout - 1);
        }
        if (df25) {
            const uint64_t expiry = static_cast<uint64_t>(exthtlc->creationHeight) +
                                    static_cast<uint64_t>(exthtlc->timeout) * btcBlocksInDfi;
            if (expiry <= height || static_cast<uint64_t>(submitdfchtlc.timeout) >= expiry - height) {
                return Res::Err("timeout must be less than expiration period of 1st htlc in DFI blocks");
            }
        } else if (submitdfchtlc.timeout >= (exthtlc->creationHeight + (exthtlc->timeout * btcBlocksInDfi)) - height) {
            return Res::Err("timeout must be less than expiration period of 1st htlc in DFI blocks");
        }
    }

    // subtract the balance from order txidaddr or offer owner address and dedicate them for the dfc htlc
    CScript htlcTxidAddr(submitdfchtlc.creationTx.begin(), submitdfchtlc.creationTx.end());

    if (auto res = TransferTokenBalance(order->idToken, submitdfchtlc.amount, srcAddr, htlcTxidAddr); !res) {
        return res;
    }
    return mnview.ICXSubmitDFCHTLC(submitdfchtlc);
}

Res CICXOrdersConsensus::operator()(const CICXSubmitEXTHTLCMessage &obj) const {
    const auto &consensus = txCtx.GetConsensus();
    const auto height = txCtx.GetHeight();
    const auto &tx = txCtx.GetTransaction();
    auto &mnview = blockCtx.GetView();

    if (!IsICXEnabled(height, mnview, consensus)) {
        return DeFiErrors::ICXDisabled();
    }

    if (auto res = CheckCustomTx(); !res) {
        return res;
    }

    CICXSubmitEXTHTLCImplemetation submitexthtlc;
    static_cast<CICXSubmitEXTHTLC &>(submitexthtlc) = obj;

    submitexthtlc.creationTx = tx.GetHash();
    submitexthtlc.creationHeight = height;

    auto offer = mnview.GetICXMakeOfferByCreationTx(submitexthtlc.offerTx);
    if (!offer) {
        return Res::Err("order with creation tx %s does not exists!", submitexthtlc.offerTx.GetHex());
    }

    auto order = mnview.GetICXOrderByCreationTx(offer->orderTx);
    if (!order) {
        return Res::Err("order with creation tx %s does not exists!", offer->orderTx.GetHex());
    }

    const bool df25 = Consensus::IsDF25Active(height, consensus);
    if (df25) {
        if (static_cast<uint64_t>(order->creationHeight) + order->expiry <
            static_cast<uint64_t>(height) +
                static_cast<uint64_t>(submitexthtlc.timeout) * CICXSubmitEXTHTLC::BTC_BLOCKS_IN_DFI_BLOCKS) {
            return Res::Err("order will expire before ext htlc expires!");
        }
    } else if (order->creationHeight + order->expiry <
               height + (submitexthtlc.timeout * CICXSubmitEXTHTLC::BTC_BLOCKS_IN_DFI_BLOCKS)) {
        return Res::Err("order will expire before ext htlc expires!");
    }

    if (mnview.HasICXSubmitEXTHTLCOpen(submitexthtlc.offerTx)) {
        return Res::Err("ext htlc already submitted!");
    }

    if (order->orderType == CICXOrder::TYPE_INTERNAL) {
        if (!HasAuth(offer->ownerAddress)) {
            return Res::Err("tx must have at least one input from offer owner");
        }

        auto dfchtlc = mnview.HasICXSubmitDFCHTLCOpen(submitexthtlc.offerTx);
        if (!dfchtlc) {
            return Res::Err("offer (%s) needs to have dfc htlc submitted first, but no dfc htlc found!",
                            submitexthtlc.offerTx.GetHex());
        }

        CAmount calcAmount;
        if (df25) {
            auto safeCalcAmount = SafeMultiplyAmounts(dfchtlc->amount, order->orderPrice);
            if (!safeCalcAmount) {
                return safeCalcAmount;
            }
            calcAmount = *safeCalcAmount.val;
        } else {
            calcAmount = MultiplyAmounts(dfchtlc->amount, order->orderPrice);
        }
        if (submitexthtlc.amount != calcAmount) {
            return Res::Err("amount must be equal to calculated dfchtlc amount");
        }
        if (submitexthtlc.hash != dfchtlc->hash) {
            return Res::Err("Invalid hash, external htlc hash is different than dfc htlc hash");
        }

        uint32_t timeout, btcBlocksInDfi;
        if (static_cast<int>(height) < consensus.DF10EunosPayaHeight) {
            timeout = CICXSubmitEXTHTLC::MINIMUM_2ND_TIMEOUT;
            btcBlocksInDfi = CICXSubmitEXTHTLC::BTC_BLOCKS_IN_DFI_BLOCKS;
        } else {
            timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_2ND_TIMEOUT;
            btcBlocksInDfi = CICXSubmitEXTHTLC::EUNOSPAYA_BTC_BLOCKS_IN_DFI_BLOCKS;
        }

        if (submitexthtlc.timeout < timeout) {
            return Res::Err("timeout must be greater than %d", timeout - 1);
        }
        if (df25) {
            const uint64_t expiry = static_cast<uint64_t>(dfchtlc->creationHeight) + dfchtlc->timeout;
            if (expiry <= height || static_cast<uint64_t>(submitexthtlc.timeout) * btcBlocksInDfi >= expiry - height) {
                return Res::Err("timeout must be less than expiration period of 1st htlc in DFC blocks");
            }
        } else if (submitexthtlc.timeout * btcBlocksInDfi >= (dfchtlc->creationHeight + dfchtlc->timeout) - height) {
            return Res::Err("timeout must be less than expiration period of 1st htlc in DFC blocks");
        }

    } else if (order->orderType == CICXOrder::TYPE_EXTERNAL) {
        if (!HasAuth(order->ownerAddress)) {
            return Res::Err("tx must have at least one input from order owner");
        }
        if (!mnview.HasICXMakeOfferOpen(offer->orderTx, submitexthtlc.offerTx)) {
            return Res::Err("offerTx (%s) has expired", submitexthtlc.offerTx.GetHex());
        }

        uint32_t timeout;
        if (static_cast<int>(height) < consensus.DF10EunosPayaHeight) {
            timeout = CICXSubmitEXTHTLC::MINIMUM_TIMEOUT;
        } else {
            timeout = CICXSubmitEXTHTLC::EUNOSPAYA_MINIMUM_TIMEOUT;
        }

        if (submitexthtlc.timeout < timeout) {
            return Res::Err("timeout must be greater than %d", timeout - 1);
        }

        CScript offerTxidAddr(offer->creationTx.begin(), offer->creationTx.end());

        CAmount calcAmount;
        if (df25) {
            auto safeCalcAmount = SafeMultiplyAmounts(submitexthtlc.amount, order->orderPrice);
            if (!safeCalcAmount) {
                return safeCalcAmount;
            }
            calcAmount = *safeCalcAmount.val;
        } else {
            calcAmount = MultiplyAmounts(submitexthtlc.amount, order->orderPrice);
        }
        if (calcAmount > offer->amount) {
            return Res::Err("amount must be lower or equal the offer one");
        }

        CAmount takerFee = offer->takerFee;
        // EunosPaya: calculating adjusted takerFee only if amount in htlc different than in offer
        if (static_cast<int>(height) >= consensus.DF10EunosPayaHeight) {
            if (calcAmount < offer->amount) {
                if (df25) {
                    auto safeBTCAmount = SafeDivideAmounts(offer->amount, order->orderPrice);
                    if (!safeBTCAmount) {
                        return safeBTCAmount;
                    }
                    if (*safeBTCAmount.val == 0) {
                        return Res::Err("calculated BTC amount is zero");
                    }
                    auto safeTakerFee =
                        SafeMultiplyDivideAmounts(submitexthtlc.amount, offer->takerFee, *safeBTCAmount.val);
                    if (!safeTakerFee) {
                        return safeTakerFee;
                    }
                    takerFee = *safeTakerFee.val;
                } else {
                    auto BTCAmount = DivideAmounts(offer->amount, order->orderPrice);
                    takerFee = (arith_uint256(submitexthtlc.amount) * offer->takerFee / BTCAmount).GetLow64();
                }
            }
        } else {
            if (df25) {
                auto safeFee =
                    SafeCalculateTakerFee(submitexthtlc.amount, "CICXSubmitEXTHTLCMessage", tx.GetHash().ToString());
                if (!safeFee) {
                    return safeFee;
                }
                takerFee = *safeFee.val;
            } else {
                takerFee = CalculateTakerFee(submitexthtlc.amount, "CICXSubmitEXTHTLCMessage", tx.GetHash().ToString());
            }
        }

        // refund the rest of locked takerFee if there is difference
        if (offer->takerFee - takerFee) {
            CalculateOwnerRewards(offer->ownerAddress);
            if (auto res =
                    TransferTokenBalance(DCT_ID{0}, offer->takerFee - takerFee, offerTxidAddr, offer->ownerAddress);
                !res) {
                return res;
            }

            // update the offer with adjusted takerFee
            offer->takerFee = takerFee;
            mnview.ICXUpdateMakeOffer(*offer);
        }

        // burn takerFee
        if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee, offerTxidAddr, consensus.burnAddress); !res) {
            return res;
        }

        // burn makerDeposit
        CalculateOwnerRewards(order->ownerAddress);
        if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee, order->ownerAddress, consensus.burnAddress);
            !res) {
            return res;
        }
    }

    return mnview.ICXSubmitEXTHTLC(submitexthtlc);
}

Res CICXOrdersConsensus::operator()(const CICXClaimDFCHTLCMessage &obj) const {
    const auto &consensus = txCtx.GetConsensus();
    const auto height = txCtx.GetHeight();
    const auto &tx = txCtx.GetTransaction();
    auto &mnview = blockCtx.GetView();

    if (!IsICXEnabled(height, mnview, consensus)) {
        return DeFiErrors::ICXDisabled();
    }

    if (auto res = CheckCustomTx(); !res) {
        return res;
    }

    CICXClaimDFCHTLCImplemetation claimdfchtlc;
    static_cast<CICXClaimDFCHTLC &>(claimdfchtlc) = obj;

    claimdfchtlc.creationTx = tx.GetHash();
    claimdfchtlc.creationHeight = height;

    auto dfchtlc = mnview.GetICXSubmitDFCHTLCByCreationTx(claimdfchtlc.dfchtlcTx);
    if (!dfchtlc) {
        return Res::Err("dfc htlc with creation tx %s does not exists!", claimdfchtlc.dfchtlcTx.GetHex());
    }

    if (!mnview.HasICXSubmitDFCHTLCOpen(dfchtlc->offerTx)) {
        return Res::Err("dfc htlc not found or already claimed or refunded!");
    }

    uint256 calcHash;
    uint8_t calcSeedBytes[32];
    CSHA256().Write(claimdfchtlc.seed.data(), claimdfchtlc.seed.size()).Finalize(calcSeedBytes);
    calcHash.SetHex(HexStr(calcSeedBytes, calcSeedBytes + 32));

    if (dfchtlc->hash != calcHash) {
        return Res::Err("hash generated from given seed is different than in dfc htlc: %s - %s!",
                        calcHash.GetHex(),
                        dfchtlc->hash.GetHex());
    }

    auto offer = mnview.GetICXMakeOfferByCreationTx(dfchtlc->offerTx);
    if (!offer) {
        return Res::Err("offer with creation tx %s does not exists!", dfchtlc->offerTx.GetHex());
    }

    auto order = mnview.GetICXOrderByCreationTx(offer->orderTx);
    if (!order) {
        return Res::Err("order with creation tx %s does not exists!", offer->orderTx.GetHex());
    }

    auto exthtlc = mnview.HasICXSubmitEXTHTLCOpen(dfchtlc->offerTx);
    if (static_cast<int>(height) < consensus.DF10EunosPayaHeight) {
        if (!exthtlc) {
            return Res::Err("cannot claim, external htlc for this offer does not exists or expired!");
        }
    }

    // claim DFC HTLC to receiveAddress
    CalculateOwnerRewards(order->ownerAddress);
    CScript htlcTxidAddr(dfchtlc->creationTx.begin(), dfchtlc->creationTx.end());

    if (order->orderType == CICXOrder::TYPE_INTERNAL) {
        if (auto res = TransferTokenBalance(order->idToken, dfchtlc->amount, htlcTxidAddr, offer->ownerAddress); !res) {
            return res;
        }
    } else if (order->orderType == CICXOrder::TYPE_EXTERNAL) {
        if (auto res = TransferTokenBalance(order->idToken, dfchtlc->amount, htlcTxidAddr, order->ownerAddress); !res) {
            return res;
        }
    }

    // refund makerDeposit
    if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee, CScript(), order->ownerAddress); !res) {
        return res;
    }

    // makerIncentive
    if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee * 25 / 100, CScript(), order->ownerAddress); !res) {
        return res;
    }

    // maker bonus only on fair dBTC/BTC (1:1) trades for now
    const bool df25 = Consensus::IsDF25Active(height, consensus);
    DCT_ID BTC;
    if (df25) {
        auto maybeBTC = TryFindTokenByPartialSymbolName(CICXOrder::TOKEN_BTC);
        if (!maybeBTC) {
            return Res::Err("BTC token not found");
        }
        BTC = *maybeBTC;
    } else {
        BTC = FindTokenByPartialSymbolName(CICXOrder::TOKEN_BTC);
    }
    if (order->idToken == BTC && order->orderPrice == COIN) {
        // Check if ICX should work with bug for makerBonus to maintain complatibility with past netwrok behavior
        auto ICXBugPath = [&](uint32_t height) {
            if ((IsTestNetwork() && height >= 1250000) || IsRegtestNetwork() ||
                (IsMainNetwork() && height >= static_cast<uint32_t>(consensus.DF22MetachainHeight))) {
                return false;
            }
            return true;
        };

        if (ICXBugPath(height)) {
            // Proceed with bug behavoir
            if (auto res = TransferTokenBalance(BTC, offer->takerFee * 50 / 100, CScript(), order->ownerAddress);
                !res) {
                return res;
            }

            if (LogAcceptCategory(BCLog::ICXBUG)) {
                CTxDestination dest;
                if (ExtractDestination(order->ownerAddress, dest)) {
                    UniValue result(UniValue::VOBJ);
                    result.pushKV("order_tx", order->creationTx.ToString());
                    result.pushKV("order_pubkey", HexStr(order->receivePubkey));
                    result.pushKV("offer_tx", dfchtlc->offerTx.ToString());
                    result.pushKV("offer_pubkey", HexStr(offer->receivePubkey));
                    result.pushKV("dfchtlc_tx", dfchtlc->creationTx.ToString());
                    if (exthtlc) {
                        if (auto extTx = mnview.GetICXSubmitEXTHTLCTXID(dfchtlc->offerTx)) {
                            result.pushKV("ext_htlc_tx", extTx->ToString());
                        }
                        result.pushKV("ext_htlc_address", exthtlc->htlcscriptAddress);
                        result.pushKV("ext_htlc_pubkey", HexStr(exthtlc->ownerPubkey));
                    }
                    result.pushKV("claim_tx", tx.GetHash().ToString());
                    result.pushKV("address", EncodeDestination(dest));
                    result.pushKV("amount", GetDecimalString(offer->takerFee * 50 / 100));
                    LogPrint(BCLog::ICXBUG, "ICX: %s\n", result.write(0));
                }
            }
        } else {
            // Bug fixed
            if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee * 50 / 100, CScript(), order->ownerAddress);
                !res) {
                return res;
            }
        }
    }

    // Reduce amount to fill in order
    if (order->orderType == CICXOrder::TYPE_INTERNAL) {
        order->amountToFill -= dfchtlc->amount;
    } else if (order->orderType == CICXOrder::TYPE_EXTERNAL) {
        if (df25) {
            auto safeFilled = SafeDivideAmounts(dfchtlc->amount, order->orderPrice);
            if (!safeFilled) {
                return safeFilled;
            }
            if (*safeFilled.val > order->amountToFill) {
                return Res::Err("filled amount exceeds order remaining amount");
            }
            order->amountToFill -= *safeFilled.val;
        } else {
            order->amountToFill -= DivideAmounts(dfchtlc->amount, order->orderPrice);
        }
    }

    // Order fulfilled, close order.
    if (order->amountToFill == 0) {
        order->closeTx = claimdfchtlc.creationTx;
        order->closeHeight = height;
        if (auto res = mnview.ICXCloseOrderTx(*order, CICXOrder::STATUS_FILLED); !res) {
            return res;
        }
    }

    if (auto res = mnview.ICXClaimDFCHTLC(claimdfchtlc, offer->creationTx, *order); !res) {
        return res;
    }
    // Close offer
    if (auto res = mnview.ICXCloseMakeOfferTx(*offer, CICXMakeOffer::STATUS_CLOSED); !res) {
        return res;
    }

    if (auto res = mnview.ICXCloseDFCHTLC(*dfchtlc, CICXSubmitDFCHTLC::STATUS_CLAIMED); !res) {
        return res;
    }

    if (static_cast<int>(height) >= consensus.DF10EunosPayaHeight) {
        if (exthtlc) {
            return mnview.ICXCloseEXTHTLC(*exthtlc, CICXSubmitEXTHTLC::STATUS_CLOSED);
        } else {
            return (Res::Ok());
        }
    } else {
        return mnview.ICXCloseEXTHTLC(*exthtlc, CICXSubmitEXTHTLC::STATUS_CLOSED);
    }
}

Res CICXOrdersConsensus::operator()(const CICXCloseOrderMessage &obj) const {
    if (auto res = CheckCustomTx(); !res) {
        return res;
    }

    const auto height = txCtx.GetHeight();
    const auto &tx = txCtx.GetTransaction();
    auto &mnview = blockCtx.GetView();

    CICXCloseOrderImplemetation closeorder;
    static_cast<CICXCloseOrder &>(closeorder) = obj;

    closeorder.creationTx = tx.GetHash();
    closeorder.creationHeight = height;

    auto order = mnview.GetICXOrderByCreationTx(closeorder.orderTx);
    if (!order) {
        return Res::Err("order with creation tx %s does not exists!", closeorder.orderTx.GetHex());
    }

    if (!order->closeTx.IsNull()) {
        return Res::Err("order with creation tx %s is already closed!", closeorder.orderTx.GetHex());
    }
    if (!mnview.HasICXOrderOpen(order->idToken, order->creationTx)) {
        return Res::Err("order with creation tx %s is already closed!", closeorder.orderTx.GetHex());
    }

    // check auth
    if (!HasAuth(order->ownerAddress)) {
        return Res::Err("tx must have at least one input from order owner");
    }

    order->closeTx = closeorder.creationTx;
    order->closeHeight = closeorder.creationHeight;

    if (order->orderType == CICXOrder::TYPE_INTERNAL && order->amountToFill > 0) {
        // subtract the balance from txidAddr and return to owner
        CScript txidAddr(order->creationTx.begin(), order->creationTx.end());
        CalculateOwnerRewards(order->ownerAddress);
        if (auto res = TransferTokenBalance(order->idToken, order->amountToFill, txidAddr, order->ownerAddress); !res) {
            return res;
        }
    }

    if (auto res = mnview.ICXCloseOrder(closeorder); !res) {
        return res;
    }
    return mnview.ICXCloseOrderTx(*order, CICXOrder::STATUS_CLOSED);
}

Res CICXOrdersConsensus::operator()(const CICXCloseOfferMessage &obj) const {
    if (auto res = CheckCustomTx(); !res) {
        return res;
    }

    const auto &consensus = txCtx.GetConsensus();
    const auto height = txCtx.GetHeight();
    const auto &tx = txCtx.GetTransaction();
    auto &mnview = blockCtx.GetView();

    CICXCloseOfferImplemetation closeoffer;
    static_cast<CICXCloseOffer &>(closeoffer) = obj;

    closeoffer.creationTx = tx.GetHash();
    closeoffer.creationHeight = height;

    auto offer = mnview.GetICXMakeOfferByCreationTx(closeoffer.offerTx);
    if (!offer) {
        return Res::Err("offer with creation tx %s does not exists!", closeoffer.offerTx.GetHex());
    }

    if (!offer->closeTx.IsNull()) {
        return Res::Err("offer with creation tx %s is already closed!", closeoffer.offerTx.GetHex());
    }
    if (!mnview.HasICXMakeOfferOpen(offer->orderTx, offer->creationTx)) {
        return Res::Err("offer with creation tx %s does not exists!", closeoffer.offerTx.GetHex());
    }

    auto order = mnview.GetICXOrderByCreationTx(offer->orderTx);
    if (!order) {
        return Res::Err("order with creation tx %s does not exists!", offer->orderTx.GetHex());
    }

    // check auth
    if (!HasAuth(offer->ownerAddress)) {
        return Res::Err("tx must have at least one input from offer owner");
    }

    offer->closeTx = closeoffer.creationTx;
    offer->closeHeight = closeoffer.creationHeight;

    bool isPreEunosPaya = static_cast<int>(height) < consensus.DF10EunosPayaHeight;

    if (order->orderType == CICXOrder::TYPE_INTERNAL &&
        !mnview.ExistedICXSubmitDFCHTLC(offer->creationTx, isPreEunosPaya)) {
        // subtract takerFee from txidAddr and return to owner
        CScript txidAddr(offer->creationTx.begin(), offer->creationTx.end());
        CalculateOwnerRewards(offer->ownerAddress);
        if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee, txidAddr, offer->ownerAddress); !res) {
            return res;
        }
    } else if (order->orderType == CICXOrder::TYPE_EXTERNAL) {
        // subtract the balance from txidAddr and return to owner
        CScript txidAddr(offer->creationTx.begin(), offer->creationTx.end());
        CalculateOwnerRewards(offer->ownerAddress);
        if (isPreEunosPaya) {
            if (auto res = TransferTokenBalance(order->idToken, offer->amount, txidAddr, offer->ownerAddress); !res) {
                return res;
            }
        }

        if (!mnview.ExistedICXSubmitEXTHTLC(offer->creationTx, isPreEunosPaya)) {
            if (auto res = TransferTokenBalance(DCT_ID{0}, offer->takerFee, txidAddr, offer->ownerAddress); !res) {
                return res;
            }
        }
    }

    if (auto res = mnview.ICXCloseOffer(closeoffer); !res) {
        return res;
    }
    return mnview.ICXCloseMakeOfferTx(*offer, CICXMakeOffer::STATUS_CLOSED);
}
