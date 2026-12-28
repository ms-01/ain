// Copyright (c) 2020 The DeFi Foundation
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <dfi/poolpairs.h>

#include <core_io.h>
#include <dfi/govvariables/attributes.h>

#include <tuple>

struct PoolReservesValue {
    CAmount reserveA;
    CAmount reserveB;

    ADD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream &s, Operation ser_action) {
        READWRITE(reserveA);
        READWRITE(reserveB);
    }
};

std::string RewardToString(RewardType type) {
    if (type & RewardType::Rewards) {
        return "Rewards";
    } else if (type == RewardType::Commission) {
        return "Commission";
    }
    return "Unknown";
}

std::string RewardTypeToString(RewardType type) {
    switch (type) {
        case RewardType::Coinbase:
            return "Coinbase";
        case RewardType::Pool:
            return "Pool";
        case RewardType::LoanTokenDEXReward:
            return "LoanTokenDEXReward";
        default:
            return "Unknown";
    }
}

Res CPoolPairView::SetPoolPair(DCT_ID const &poolId, uint32_t height, const CPoolPair &pool) {
    if (pool.idTokenA == pool.idTokenB) {
        return Res::Err("Error: tokens IDs are the same.");
    }
    auto poolPairByID = GetPoolPair(poolId);
    auto poolIdByTokens = ReadBy<ByPair, DCT_ID>(ByPairKey{pool.idTokenA, pool.idTokenB});

    auto mismatch = (!poolPairByID && poolIdByTokens) || (poolPairByID && !poolIdByTokens);
    if (mismatch) {
        return Res::Err("Error, there is already a poolpair with same tokens, but different poolId");
    }

    // create new
    if (!poolPairByID && !poolIdByTokens) {
        WriteBy<ByID>(poolId, pool);
        WriteBy<ByPair>(ByPairKey{pool.idTokenA, pool.idTokenB}, poolId);
        WriteBy<ByPair>(ByPairKey{pool.idTokenB, pool.idTokenA}, poolId);
        WriteBy<ByIDPair>(poolId, ByPairKey{pool.idTokenA, pool.idTokenB});
        return Res::Ok();
    }

    if (poolId != *poolIdByTokens) {
        return Res::Err("Error, PoolID is incorrect");
    }

    auto poolPairByTokens = ReadBy<ByIDPair, ByPairKey>(poolId);
    assert(poolPairByTokens);

    // update
    if (poolPairByID->idTokenA == pool.idTokenA && poolPairByID->idTokenB == pool.idTokenB &&
        poolPairByTokens->idTokenA == pool.idTokenA && poolPairByTokens->idTokenB == pool.idTokenB) {
        if (poolPairByID->reserveA != pool.reserveA || poolPairByID->reserveB != pool.reserveB) {
            WriteBy<ByReserves>(poolId, PoolReservesValue{pool.reserveA, pool.reserveB});
        }
        PoolHeightKey poolKey = {poolId, height};
        if (pool.swapEvent) {
            WriteBy<ByPoolSwap>(poolKey, PoolSwapValue{true, pool.blockCommissionA, pool.blockCommissionB});
        }
        if (poolPairByID->totalLiquidity != pool.totalLiquidity) {
            WriteBy<ByTotalLiquidity>(poolKey, pool.totalLiquidity);
        }
        return Res::Ok();
    }

    return Res::Err("Error, idTokenA or idTokenB is incorrect.");
}

Res CPoolPairView::UpdatePoolPair(DCT_ID const &poolId,
                                  uint32_t height,
                                  bool status,
                                  const CAmount &commission,
                                  const CScript &ownerAddress,
                                  const CBalances &rewards) {
    auto poolPair = GetPoolPair(poolId);
    if (!poolPair) {
        return Res::Err("Pool with poolId %s does not exist", poolId.ToString());
    }

    CPoolPair &pool = poolPair.value();

    if (pool.status != status) {
        pool.status = status;
    }

    if (commission >= 0) {  // default/not set is -1
        if (commission > COIN) {
            return Res::Err("commission > 100%%");
        }
        pool.commission = commission;
    }

    if (!ownerAddress.empty()) {
        pool.ownerAddress = ownerAddress;
    }

    if (!rewards.balances.empty()) {
        auto customRewards = rewards;
        // Check for special case to wipe rewards
        if (rewards.balances.size() == 1 &&
            rewards.balances.cbegin()->first == DCT_ID{std::numeric_limits<uint32_t>::max()} &&
            rewards.balances.cbegin()->second == std::numeric_limits<CAmount>::max()) {
            customRewards.balances.clear();
        }
        if (pool.rewards != customRewards) {
            pool.rewards = customRewards;
            WriteBy<ByCustomReward>(PoolHeightKey{poolId, height}, customRewards);
        }
    }

    WriteBy<ByID>(poolId, pool);
    return Res::Ok();
}

std::optional<CPoolPair> CPoolPairView::GetPoolPair(const DCT_ID &poolId) const {
    auto pool = ReadBy<ByID, CPoolPair>(poolId);
    if (!pool) {
        return {};
    }
    if (auto reserves = ReadBy<ByReserves, PoolReservesValue>(poolId)) {
        pool->reserveA = reserves->reserveA;
        pool->reserveB = reserves->reserveB;
    }
    if (auto rewardPct = ReadBy<ByRewardPct, CAmount>(poolId)) {
        pool->rewardPct = *rewardPct;
    }
    if (auto rewardLoanPct = ReadBy<ByRewardLoanPct, CAmount>(poolId)) {
        pool->rewardLoanPct = *rewardLoanPct;
    }
    PoolHeightKey poolKey = {poolId, UINT_MAX};
    // it's safe needed by iterator creation
    auto view = const_cast<CPoolPairView *>(this);
    auto swapValue = ReadValueAt<ByPoolSwap, PoolSwapValue>(view, poolKey);
    /// @Note swapEvent isn't restored
    pool->blockCommissionA = swapValue.blockCommissionA;
    pool->blockCommissionB = swapValue.blockCommissionB;
    pool->totalLiquidity = ReadValueAt<ByTotalLiquidity, CAmount>(view, poolKey);
    return pool;
}

std::optional<std::pair<DCT_ID, CPoolPair>> CPoolPairView::GetPoolPair(const DCT_ID &tokenA,
                                                                       const DCT_ID &tokenB) const {
    DCT_ID poolId;
    ByPairKey key{tokenA, tokenB};
    if (ReadBy<ByPair, ByPairKey>(key, poolId)) {
        if (auto poolPair = GetPoolPair(poolId)) {
            return std::make_pair(poolId, std::move(*poolPair));
        }
    }
    return {};
}

inline CAmount liquidityReward(CAmount reward, CAmount liquidity, CAmount totalLiquidity) {
    return static_cast<CAmount>(
        (arith_uint256(reward) * arith_uint256(liquidity) / arith_uint256(totalLiquidity)).GetLow64());
}

inline CAmount legacyLiquidityReward(CAmount reward, CAmount liquidity, CAmount totalLiquidity) {
    if (reward <= 0 || liquidity <= 0 || totalLiquidity <= 0) {
        return 0;
    }
    constexpr uint32_t PRECISION = 10000;
    const arith_uint256 liqWeight = (arith_uint256(liquidity) * PRECISION) / arith_uint256(totalLiquidity);
    const arith_uint256 result = (arith_uint256(reward) * liqWeight) / PRECISION;
    if (result > arith_uint256(MAX_MONEY)) {
        return 0;
    }
    const auto amount = static_cast<CAmount>(result.GetLow64());
    return MoneyRange(amount) ? amount : 0;
}

template <typename TIterator>
bool MatchPoolId(TIterator &it, DCT_ID poolId) {
    return it.Valid() && it.Key().poolID == poolId;
}

template <typename TIterator, typename ValueType>
void ReadValueMoveToNext(TIterator &it, DCT_ID poolId, ValueType &value, uint32_t &height) {
    if (MatchPoolId(it, poolId)) {
        value = it.Value();
        /// @Note we store keys in desc order so Prev is actually go in forward
        it.Prev();
        height = MatchPoolId(it, poolId) ? it.Key().height : UINT_MAX;
    } else {
        height = UINT_MAX;
    }
}

/// The reward history of a pool starts at the grand central height at the earliest
static uint32_t PoolRewardsStartHeight() {
    static const uint32_t startHeight = Params().GetConsensus().DF20GrandCentralHeight;
    return startHeight;
}

template <typename By, typename Value>
auto InitPoolVars(CPoolPairView &view, PoolHeightKey poolKey, uint32_t end) {
    auto poolId = poolKey.poolID;
    auto it = view.LowerBound<By>(poolKey);

    auto height = poolKey.height;
    static const uint32_t startHeight = Params().GetConsensus().DF20GrandCentralHeight;
    poolKey.height = std::max(height, startHeight);

    while (!MatchPoolId(it, poolId) && poolKey.height < end) {
        height = poolKey.height;
        it.Seek(poolKey);
        poolKey.height++;
    }

    Value value = MatchPoolId(it, poolId) ? it.Value() : Value{};

    return std::make_tuple(std::move(value), std::move(it), height);
}

/// Same as InitPoolVars, but without searching the height range step by step.
/// The entries of a pool are stored in descending height order, so the entry
/// which is effective at a given height can be found with a single seek.
template <typename By, typename Value>
auto InitPoolVarsFast(CPoolPairView &view, PoolHeightKey poolKey, uint32_t end) {
    const auto poolId = poolKey.poolID;
    const auto begin = poolKey.height;
    const auto searchHeight = std::max(begin, PoolRewardsStartHeight());

    // the entry which is effective at the begin height
    auto itBegin = view.LowerBound<By>(PoolHeightKey{poolId, begin});
    if (MatchPoolId(itBegin, poolId)) {
        return std::make_tuple(Value{itBegin.Value()}, std::move(itBegin), begin);
    }

    // there is no entry at or below the begin height, the reward history starts
    // at the grand central height at the earliest
    auto it = view.LowerBound<By>(PoolHeightKey{poolId, searchHeight});
    if (MatchPoolId(it, poolId)) {
        // the entry which is effective at the search height
        return std::make_tuple(Value{it.Value()}, std::move(it), searchHeight);
    }

    // the smallest entry above the search height: the entries of a pool are
    // stored in descending height order, so it is the last entry of the pool
    auto itFirst = view.LowerBound<By>(PoolHeightKey{poolId, std::numeric_limits<uint32_t>::max()});
    if (!MatchPoolId(itFirst, poolId)) {
        // the pool has no entries at all
        return std::make_tuple(Value{}, std::move(itFirst), end - 1);
    }
    uint32_t foundHeight{0};
    while (MatchPoolId(itFirst, poolId) && itFirst.Key().height > searchHeight) {
        foundHeight = itFirst.Key().height;
        itFirst.Next();
    }
    if (foundHeight == 0) {
        // cannot happen, the pool has entries but none of them is above the search height
        return std::make_tuple(Value{}, std::move(itFirst), end - 1);
    }
    auto itFound = view.LowerBound<By>(PoolHeightKey{poolId, foundHeight});
    return std::make_tuple(Value{itFound.Value()}, std::move(itFound), foundHeight);
}

static auto GetRewardPerShares(const CPoolPairView &view, const TotalRewardPerShareKey &key) {
    return std::make_tuple(view.GetTotalRewardPerShare(key),
                           view.GetTotalLoanRewardPerShare(key),
                           view.GetTotalCommissionPerShare(key),
                           view.GetTotalCustomRewardPerShare(key));
}

void CPoolPairView::CalculateStaticPoolRewards(std::function<CAmount()> onLiquidity,
                                               std::function<void(RewardType, CTokenAmount, uint32_t)> onReward,
                                               const uint32_t poolID,
                                               const uint32_t beginHeight,
                                               const uint32_t endHeight) {
    if (beginHeight >= endHeight) {
        return;
    }

    // Get start and end reward per share
    TotalRewardPerShareKey key{beginHeight, poolID};
    auto [startCoinbase, startLoan, startCommission, startCustom] = GetRewardPerShares(*this, key);
    key.height = endHeight - 1;
    auto [endCoinbase, endLoan, endCommission, endCustom] = GetRewardPerShares(*this, key);

    // Get owner's liquidity
    const auto liquidity = onLiquidity();

    auto calcReward = [&](RewardType type, const arith_uint256 &start, const arith_uint256 &end, const uint32_t id) {
        if (const auto rewardPerShare = end - start; rewardPerShare > 0) {
            // Calculate reward
            const auto reward = (liquidity * rewardPerShare / HIGH_PRECISION_SCALER).GetLow64();
            // Pay reward to the owner
            onReward(type, {DCT_ID{id}, static_cast<CAmount>(reward)}, key.height);
        }
    };

    calcReward(RewardType::Coinbase, startCoinbase, endCoinbase, 0);
    calcReward(RewardType::LoanTokenDEXReward, startLoan, endLoan, 0);
    calcReward(RewardType::Commission, startCommission.commissionA, endCommission.commissionA, endCommission.tokenA);
    calcReward(RewardType::Commission, startCommission.commissionB, endCommission.commissionB, endCommission.tokenB);

    for (const auto &[id, end] : endCustom) {
        calcReward(RewardType::Pool, startCustom[id], end, id);
    }
}

void CPoolPairView::CalculatePoolRewards(DCT_ID const &poolId,
                                         std::function<CAmount()> onLiquidity,
                                         uint32_t begin,
                                         uint32_t end,
                                         std::function<void(RewardType, CTokenAmount, uint32_t)> onReward) {
    if (begin >= end) {
        return;
    }
    constexpr const uint32_t PRECISION = 10000;
    const auto &consensus = Params().GetConsensus();
    const auto newCalcHeight = uint32_t(consensus.DF4BayfrontGardensHeight);

    auto tokenIds = ReadBy<ByIDPair, ByPairKey>(poolId);
    assert(tokenIds);  // contract to verify pool data

    PoolHeightKey poolKey = {poolId, begin};

    auto [poolReward, itPoolReward, startPoolReward] = InitPoolVars<ByPoolReward, CAmount>(*this, poolKey, end);
    auto nextPoolReward = startPoolReward;

    auto [poolLoanReward, itPoolLoanReward, startPoolLoanReward] =
        InitPoolVars<ByPoolLoanReward, CAmount>(*this, poolKey, end);
    auto nextPoolLoanReward = startPoolLoanReward;

    auto [totalLiquidity, itTotalLiquidity, nextTotalLiquidity] =
        InitPoolVars<ByTotalLiquidity, CAmount>(*this, poolKey, end);

    auto [customRewards, itCustomRewards, startCustomRewards] =
        InitPoolVars<ByCustomReward, CBalances>(*this, poolKey, end);
    auto nextCustomRewards = startCustomRewards;

    auto poolSwapHeight = std::numeric_limits<uint32_t>::max();
    auto nextPoolSwap = std::numeric_limits<uint32_t>::max();
    auto [poolSwap, itPoolSwap, discard] = InitPoolVars<ByPoolSwap, PoolSwapValue>(*this, poolKey, end);
    if (itPoolSwap.Valid() && itPoolSwap.Key().poolID == poolId) {
        nextPoolSwap = itPoolSwap.Key().height;
    }

    for (auto height = begin; height < end;) {
        // find suitable pool liquidity
        if (height == nextTotalLiquidity || totalLiquidity == 0) {
            height = nextTotalLiquidity;
            ReadValueMoveToNext(itTotalLiquidity, poolId, totalLiquidity, nextTotalLiquidity);
            continue;
        }
        // adjust iterators to working height
        while (height >= nextPoolReward) {
            ReadValueMoveToNext(itPoolReward, poolId, poolReward, nextPoolReward);
        }
        while (height >= nextPoolLoanReward) {
            ReadValueMoveToNext(itPoolLoanReward, poolId, poolLoanReward, nextPoolLoanReward);
        }
        while (height >= nextPoolSwap) {
            poolSwapHeight = nextPoolSwap;
            ReadValueMoveToNext(itPoolSwap, poolId, poolSwap, nextPoolSwap);
        }
        while (height >= nextCustomRewards) {
            ReadValueMoveToNext(itCustomRewards, poolId, customRewards, nextCustomRewards);
        }
        const auto liquidity = onLiquidity();
        // daily rewards
        if (height >= startPoolReward && poolReward != 0) {
            CAmount providerReward = 0;
            if (height < newCalcHeight) {  // old calculation
                if (Consensus::IsDF25Active(static_cast<int>(height), consensus)) {
                    providerReward = legacyLiquidityReward(poolReward, liquidity, totalLiquidity);
                } else {
                    uint32_t liqWeight = liquidity * PRECISION / totalLiquidity;
                    providerReward = poolReward * liqWeight / PRECISION;
                }
            } else {  // new calculation
                providerReward = liquidityReward(poolReward, liquidity, totalLiquidity);
            }
            onReward(RewardType::Coinbase, {DCT_ID{0}, providerReward}, height);
        }
        if (height >= startPoolLoanReward && poolLoanReward != 0) {
            CAmount providerReward = liquidityReward(poolLoanReward, liquidity, totalLiquidity);
            onReward(RewardType::LoanTokenDEXReward, {DCT_ID{0}, providerReward}, height);
        }
        // commissions
        if (poolSwapHeight == height && poolSwap.swapEvent) {
            CAmount feeA{}, feeB{};
            if (height < newCalcHeight) {
                if (Consensus::IsDF25Active(static_cast<int>(height), consensus)) {
                    if (poolSwap.blockCommissionA) {
                        feeA = legacyLiquidityReward(poolSwap.blockCommissionA, liquidity, totalLiquidity);
                    }
                    if (poolSwap.blockCommissionB) {
                        feeB = legacyLiquidityReward(poolSwap.blockCommissionB, liquidity, totalLiquidity);
                    }
                } else {
                    uint32_t liqWeight = liquidity * PRECISION / totalLiquidity;
                    if (poolSwap.blockCommissionA) {
                        feeA = poolSwap.blockCommissionA * liqWeight / PRECISION;
                    }
                    if (poolSwap.blockCommissionB) {
                        feeB = poolSwap.blockCommissionB * liqWeight / PRECISION;
                    }
                }
            } else {
                if (poolSwap.blockCommissionA) {
                    feeA = liquidityReward(poolSwap.blockCommissionA, liquidity, totalLiquidity);
                }
                if (poolSwap.blockCommissionB) {
                    feeB = liquidityReward(poolSwap.blockCommissionB, liquidity, totalLiquidity);
                }
            }
            if (feeA) {
                onReward(RewardType::Commission, {tokenIds->idTokenA, feeA}, height);
            }
            if (feeB) {
                onReward(RewardType::Commission, {tokenIds->idTokenB, feeB}, height);
            }
        }
        // custom rewards
        if (height >= startCustomRewards) {
            for (const auto &[id, poolCustomReward] : customRewards.balances) {
                if (auto providerReward = liquidityReward(poolCustomReward, liquidity, totalLiquidity)) {
                    onReward(RewardType::Pool, {id, providerReward}, height);
                }
            }
        }
        ++height;
    }
}

void CPoolPairView::CalculatePoolRewardsSegmented(
    DCT_ID const &poolId,
    std::function<CAmount()> onLiquidity,
    uint32_t begin,
    uint32_t end,
    std::function<void(const std::vector<PoolRewardEntry> &, uint32_t, uint32_t)> onReward) {
    if (begin >= end) {
        return;
    }
    constexpr const uint32_t PRECISION = 10000;
    const auto &consensus = Params().GetConsensus();
    const auto newCalcHeight = uint32_t(consensus.DF4BayfrontGardensHeight);

    auto tokenIds = ReadBy<ByIDPair, ByPairKey>(poolId);
    assert(tokenIds);  // contract to verify pool data

    PoolHeightKey poolKey = {poolId, begin};

    auto [poolRewardInit, itPoolRewardInit, startPoolRewardInit] =
        InitPoolVarsFast<ByPoolReward, CAmount>(*this, poolKey, end);
    CAmount poolReward = poolRewardInit;
    auto itPoolReward = std::move(itPoolRewardInit);
    const auto startPoolReward = startPoolRewardInit;
    auto nextPoolReward = startPoolReward;

    auto [poolLoanRewardInit, itPoolLoanRewardInit, startPoolLoanRewardInit] =
        InitPoolVarsFast<ByPoolLoanReward, CAmount>(*this, poolKey, end);
    CAmount poolLoanReward = poolLoanRewardInit;
    auto itPoolLoanReward = std::move(itPoolLoanRewardInit);
    const auto startPoolLoanReward = startPoolLoanRewardInit;
    auto nextPoolLoanReward = startPoolLoanReward;

    auto [totalLiquidityInit, itTotalLiquidityInit, nextTotalLiquidityInit] =
        InitPoolVarsFast<ByTotalLiquidity, CAmount>(*this, poolKey, end);
    CAmount totalLiquidity = totalLiquidityInit;
    auto itTotalLiquidity = std::move(itTotalLiquidityInit);
    auto nextTotalLiquidity = nextTotalLiquidityInit;

    auto [customRewardsInit, itCustomRewardsInit, startCustomRewardsInit] =
        InitPoolVarsFast<ByCustomReward, CBalances>(*this, poolKey, end);
    CBalances customRewards = customRewardsInit;
    auto itCustomRewards = std::move(itCustomRewardsInit);
    const auto startCustomRewards = startCustomRewardsInit;
    auto nextCustomRewards = startCustomRewards;

    auto poolSwapHeight = std::numeric_limits<uint32_t>::max();
    auto nextPoolSwap = std::numeric_limits<uint32_t>::max();
    auto [poolSwapInit, itPoolSwapInit, discard] = InitPoolVarsFast<ByPoolSwap, PoolSwapValue>(*this, poolKey, end);
    PoolSwapValue poolSwap = poolSwapInit;
    auto itPoolSwap = std::move(itPoolSwapInit);
    if (itPoolSwap.Valid() && itPoolSwap.Key().poolID == poolId) {
        nextPoolSwap = itPoolSwap.Key().height;
    }

    // The rewards of a single height. The order is important as the balances
    // are updated in exactly this order.
    auto getRewards = [&](uint32_t height, CAmount liquidity) {
        std::vector<PoolRewardEntry> rewards;
        // daily rewards
        if (height >= startPoolReward && poolReward != 0) {
            CAmount providerReward = 0;
            if (height < newCalcHeight) {  // old calculation
                if (Consensus::IsDF25Active(static_cast<int>(height), consensus)) {
                    providerReward = legacyLiquidityReward(poolReward, liquidity, totalLiquidity);
                } else {
                    uint32_t liqWeight = liquidity * PRECISION / totalLiquidity;
                    providerReward = poolReward * liqWeight / PRECISION;
                }
            } else {  // new calculation
                providerReward = liquidityReward(poolReward, liquidity, totalLiquidity);
            }
            rewards.push_back({RewardType::Coinbase, {DCT_ID{0}, providerReward}});
        }
        if (height >= startPoolLoanReward && poolLoanReward != 0) {
            CAmount providerReward = liquidityReward(poolLoanReward, liquidity, totalLiquidity);
            rewards.push_back({RewardType::LoanTokenDEXReward, {DCT_ID{0}, providerReward}});
        }
        // commissions
        if (poolSwapHeight == height && poolSwap.swapEvent) {
            CAmount feeA{}, feeB{};
            if (height < newCalcHeight) {
                if (Consensus::IsDF25Active(static_cast<int>(height), consensus)) {
                    if (poolSwap.blockCommissionA) {
                        feeA = legacyLiquidityReward(poolSwap.blockCommissionA, liquidity, totalLiquidity);
                    }
                    if (poolSwap.blockCommissionB) {
                        feeB = legacyLiquidityReward(poolSwap.blockCommissionB, liquidity, totalLiquidity);
                    }
                } else {
                    uint32_t liqWeight = liquidity * PRECISION / totalLiquidity;
                    if (poolSwap.blockCommissionA) {
                        feeA = poolSwap.blockCommissionA * liqWeight / PRECISION;
                    }
                    if (poolSwap.blockCommissionB) {
                        feeB = poolSwap.blockCommissionB * liqWeight / PRECISION;
                    }
                }
            } else {
                if (poolSwap.blockCommissionA) {
                    feeA = liquidityReward(poolSwap.blockCommissionA, liquidity, totalLiquidity);
                }
                if (poolSwap.blockCommissionB) {
                    feeB = liquidityReward(poolSwap.blockCommissionB, liquidity, totalLiquidity);
                }
            }
            if (feeA) {
                rewards.push_back({RewardType::Commission, {tokenIds->idTokenA, feeA}});
            }
            if (feeB) {
                rewards.push_back({RewardType::Commission, {tokenIds->idTokenB, feeB}});
            }
        }
        // custom rewards
        if (height >= startCustomRewards) {
            for (const auto &[id, poolCustomReward] : customRewards.balances) {
                if (auto providerReward = liquidityReward(poolCustomReward, liquidity, totalLiquidity)) {
                    rewards.push_back({RewardType::Pool, {id, providerReward}});
                }
            }
        }
        return rewards;
    };

    auto height = begin;
    while (height < end) {
        // find suitable pool liquidity, the very same way as the per-height
        // implementation does. Heights without any total liquidity are skipped.
        if (height == nextTotalLiquidity || totalLiquidity == 0) {
            for (;;) {
                const auto newHeight = nextTotalLiquidity;
                ReadValueMoveToNext(itTotalLiquidity, poolId, totalLiquidity, nextTotalLiquidity);
                height = newHeight;
                if (height >= end) {
                    break;  // no more heights to process
                }
                if (!(height == nextTotalLiquidity || totalLiquidity == 0)) {
                    break;  // rewards can be credited at this height
                }
            }
            if (height >= end) {
                break;
            }
        }
        // adjust iterators to working height
        while (height >= nextPoolReward) {
            ReadValueMoveToNext(itPoolReward, poolId, poolReward, nextPoolReward);
        }
        while (height >= nextPoolLoanReward) {
            ReadValueMoveToNext(itPoolLoanReward, poolId, poolLoanReward, nextPoolLoanReward);
        }
        while (height >= nextPoolSwap) {
            poolSwapHeight = nextPoolSwap;
            ReadValueMoveToNext(itPoolSwap, poolId, poolSwap, nextPoolSwap);
        }
        while (height >= nextCustomRewards) {
            ReadValueMoveToNext(itCustomRewards, poolId, customRewards, nextCustomRewards);
        }
        // All the tracked values are constant until the next change, so the
        // rewards are identical for every height of the segment.
        auto segEnd = end;
        segEnd = std::min(segEnd, nextPoolReward);
        segEnd = std::min(segEnd, nextPoolLoanReward);
        segEnd = std::min(segEnd, nextCustomRewards);
        segEnd = std::min(segEnd, nextPoolSwap);
        segEnd = std::min(segEnd, nextTotalLiquidity);
        if (newCalcHeight > height) {
            // the calculation changes at the fork height
            segEnd = std::min(segEnd, newCalcHeight);
        }
        if (consensus.DF25Height != std::numeric_limits<int>::max() && consensus.DF25Height > 0 &&
            static_cast<uint32_t>(consensus.DF25Height) > height) {
            segEnd = std::min(segEnd, static_cast<uint32_t>(consensus.DF25Height));
        }
        if (segEnd <= height) {
            // should never happen, but never loop forever either
            segEnd = height + 1;
        }
        // A custom reward can be denominated in the pool's own LP token. The
        // owner's liquidity would then change with every credited reward and
        // the rewards of a segment would not be identical.
        bool liquidityChanges{false};
        if (height >= startCustomRewards) {
            for (const auto &[id, poolCustomReward] : customRewards.balances) {
                if (id.v == poolId.v) {
                    liquidityChanges = true;
                    break;
                }
            }
        }
        if (liquidityChanges) {
            // fall back to the per-height behaviour
            for (auto h = height; h < segEnd; ++h) {
                const auto liquidity = onLiquidity();
                onReward(getRewards(h, liquidity), h, 1);
            }
        } else if (poolSwapHeight == height && poolSwap.swapEvent) {
            // the commission is a one-off event and is credited at its exact height
            const auto liquidity = onLiquidity();
            onReward(getRewards(height, liquidity), height, 1);
            if (segEnd > height + 1) {
                const auto nextLiquidity = onLiquidity();
                onReward(getRewards(height + 1, nextLiquidity), height + 1, segEnd - height - 1);
            }
        } else {
            const auto liquidity = onLiquidity();
            onReward(getRewards(height, liquidity), height, segEnd - height);
        }
        height = segEnd;
    }
}

Res CPoolPair::AddLiquidity(CAmount amountA,
                            CAmount amountB,
                            std::function<Res(CAmount)> onMint,
                            bool slippageProtection,
                            int height) {
    // instead of assertion due to tests
    if (amountA <= 0 || amountB <= 0) {
        return Res::Err("amounts should be positive");
    }

    const bool df25Active =
        Consensus::IsDF25Active(static_cast<uint32_t>(std::max(0, height)), Params().GetConsensus());

    CAmount liquidity{0};
    if (totalLiquidity == 0) {
        liquidity = (arith_uint256(amountA) * amountB)
                        .sqrt()
                        .GetLow64();  // sure this is below std::numeric_limits<CAmount>::max() due to sqrt natue
        if (liquidity <= MINIMUM_LIQUIDITY) {
            return Res::Err("liquidity too low");
        }
        liquidity -= MINIMUM_LIQUIDITY;
        // MINIMUM_LIQUIDITY is a hack for non-zero division
        totalLiquidity = MINIMUM_LIQUIDITY;
    } else {
        const arith_uint256 liqA256 = arith_uint256(amountA) * arith_uint256(totalLiquidity) / arith_uint256(reserveA);
        const arith_uint256 liqB256 = arith_uint256(amountB) * arith_uint256(totalLiquidity) / arith_uint256(reserveB);
        if (df25Active) {
            const arith_uint256 maxCAmount(static_cast<uint64_t>(std::numeric_limits<CAmount>::max()));
            if (liqA256 > maxCAmount || liqB256 > maxCAmount) {
                return Res::Err("liquidity overflow");
            }
        }
        const CAmount liqA = liqA256.GetLow64();
        const CAmount liqB = liqB256.GetLow64();
        liquidity = std::min(liqA, liqB);

        if (liquidity <= 0) {
            return Res::Err("amounts too low, zero liquidity");
        }

        if (slippageProtection) {
            if (df25Active) {
                const arith_uint256 maxLiq256 = liqA256 > liqB256 ? liqA256 : liqB256;
                const arith_uint256 minLiq256(static_cast<uint64_t>(liquidity));
                if ((maxLiq256 - minLiq256) * 100 / minLiq256 >= 3) {
                    return Res::Err("Exceeds max ratio slippage protection of 3%%");
                }
            } else {
                if ((std::max(liqA, liqB) - liquidity) * 100 / liquidity >= 3) {
                    return Res::Err("Exceeds max ratio slippage protection of 3%%");
                }
            }
        }
    }

    // increasing totalLiquidity
    auto resTotal = SafeAdd(totalLiquidity, liquidity);
    if (!resTotal) {
        return Res::Err("can't add %d to totalLiquidity: %s", liquidity, resTotal.msg);
    }
    totalLiquidity = *resTotal;

    // increasing reserves
    auto resA = SafeAdd(reserveA, amountA);
    auto resB = SafeAdd(reserveB, amountB);
    if (!resA || !resB) {
        return Res::Err("overflow when adding to reserves");
    }

    reserveA = *resA;
    reserveB = *resB;

    return onMint(liquidity);
}

Res CPoolPair::RemoveLiquidity(CAmount liqAmount, std::function<Res(CAmount, CAmount)> onReclaim) {
    // instead of assertion due to tests
    // IRL it can't be more than "total-1000", and was checked indirectly by balances before. but for tests and
    // incapsulation:
    if (liqAmount <= 0 || liqAmount >= totalLiquidity) {
        return Res::Err("incorrect liquidity");
    }

    CAmount resAmountA, resAmountB;
    resAmountA = (arith_uint256(liqAmount) * arith_uint256(reserveA) / totalLiquidity).GetLow64();
    resAmountB = (arith_uint256(liqAmount) * arith_uint256(reserveB) / totalLiquidity).GetLow64();

    reserveA -= resAmountA;  // safe due to previous math
    reserveB -= resAmountB;
    totalLiquidity -= liqAmount;

    return onReclaim(resAmountA, resAmountB);
}

Res CPoolPair::Swap(CTokenAmount in,
                    CAmount dexfeeInPct,
                    const PoolPrice &maxPrice,
                    const std::pair<CFeeDir, CFeeDir> &asymmetricFee,
                    std::function<Res(const CTokenAmount &, const CTokenAmount &)> onTransfer,
                    int height) {
    if (in.nTokenId != idTokenA && in.nTokenId != idTokenB) {
        return Res::Err("Error, input token ID (%s) doesn't match pool tokens (%s,%s)",
                        in.nTokenId.ToString(),
                        idTokenA.ToString(),
                        idTokenB.ToString());
    }

    if (!status) {
        return Res::Err("Pool trading is turned off!");
    }

    const bool forward = in.nTokenId == idTokenA;
    auto &reserveF = forward ? reserveA : reserveB;
    auto &reserveT = forward ? reserveB : reserveA;

    // it is important that reserves are at least SLOPE_SWAP_RATE (1000) to be able to slide, otherwise it can lead to
    // underflow
    if (reserveA < SLOPE_SWAP_RATE || reserveB < SLOPE_SWAP_RATE) {
        return Res::Err("Lack of liquidity.");
    }

    const auto maxPrice256 = arith_uint256(maxPrice.integer) * PRECISION + maxPrice.fraction;
    // NOTE it has a bug prior Dakota hardfork
    const auto price = height < Params().GetConsensus().DF6DakotaHeight
                           ? arith_uint256(reserveT) * PRECISION / reserveF
                           : arith_uint256(reserveF) * PRECISION / reserveT;

    if (price > maxPrice256) {
        return Res::Err("Price is higher than indicated.");
    }
    // claim trading fee
    if (commission) {
        const bool df25Active =
            Consensus::IsDF25Active(static_cast<uint32_t>(std::max(0, height)), Params().GetConsensus());
        if (df25Active) {
            auto resTradeFee = SafeMultiplyAmounts(in.nValue, commission);
            if (!resTradeFee) {
                return Res::Err("invalid trade fee: %s", resTradeFee.msg);
            }
            const CAmount tradeFee = *resTradeFee;
            auto &blockCommission = forward ? blockCommissionA : blockCommissionB;
            auto resCommission = SafeAdd(blockCommission, tradeFee);
            if (!resCommission) {
                return Res::Err("overflow when adding trade fee to blockCommission: %s", resCommission.msg);
            }
            in.nValue -= tradeFee;
            blockCommission = *resCommission;
        } else {
            const CAmount tradeFee = MultiplyAmounts(in.nValue, commission);
            in.nValue -= tradeFee;
            if (forward) {
                blockCommissionA += tradeFee;
            } else {
                blockCommissionB += tradeFee;
            }
        }
    }

    CTokenAmount dexfeeInAmount{in.nTokenId, 0};

    if (dexfeeInPct > 0 && poolInFee(forward, asymmetricFee)) {
        if (dexfeeInPct > COIN) {
            return Res::Err("Dex fee input percentage over 100%%");
        }
        dexfeeInAmount.nValue = MultiplyAmounts(in.nValue, dexfeeInPct);
        in.nValue -= dexfeeInAmount.nValue;
    }

    if (!SafeAdd(reserveF, in.nValue)) {
        return Res::Err("Swapping will lead to pool's reserve overflow");
    }

    CAmount result = slopeSwap(in.nValue, reserveF, reserveT, height);

    swapEvent = true;  // (!!!)

    return onTransfer(dexfeeInAmount, {forward ? idTokenB : idTokenA, result});
}

CAmount CPoolPair::slopeSwap(CAmount unswapped, CAmount &poolFrom, CAmount &poolTo, int height) {
    assert(unswapped >= 0);
    assert(SafeAdd(unswapped, poolFrom).ok);

    arith_uint256 poolF = arith_uint256(poolFrom);
    arith_uint256 poolT = arith_uint256(poolTo);

    arith_uint256 swapped = 0;
    if (height < Params().GetConsensus().DF4BayfrontGardensHeight) {
        CAmount chunk = poolFrom / SLOPE_SWAP_RATE < unswapped ? poolFrom / SLOPE_SWAP_RATE : unswapped;
        while (unswapped > 0) {
            // arith_uint256 stepFrom = std::min(poolFrom/1000, unswapped); // 0.1%
            CAmount stepFrom = std::min(chunk, unswapped);
            arith_uint256 stepFrom256(stepFrom);
            arith_uint256 stepTo = poolT * stepFrom256 / poolF;
            poolF += stepFrom256;
            poolT -= stepTo;
            unswapped -= stepFrom;
            swapped += stepTo;
        }
    } else {
        arith_uint256 unswappedA = arith_uint256(unswapped);

        swapped = poolT - (poolT * poolF / (poolF + unswappedA));
        if (height >= Params().GetConsensus().DF14FortCanningHillHeight && swapped != 0) {
            // floor the result
            --swapped;
        }
        poolF += unswappedA;
        poolT -= swapped;
    }

    poolFrom = poolF.GetLow64();
    poolTo = poolT.GetLow64();
    return swapped.GetLow64();
}

std::pair<CAmount, CAmount> CPoolPairView::UpdatePoolRewards(
    std::function<CTokenAmount(const CScript &, DCT_ID)> onGetBalance,
    std::function<Res(const CScript &, const CScript &, CTokenAmount)> onTransfer,
    int nHeight) {
    const auto &consensus = Params().GetConsensus();
    const bool newRewardCalc = nHeight >= consensus.DF4BayfrontGardensHeight;
    const bool newRewardLogic = nHeight >= consensus.DF8EunosHeight;
    const bool newCustomRewards = nHeight >= consensus.DF5ClarkeQuayHeight;
    const bool newRewardCalculations = nHeight >= consensus.DF24Height;
    const bool df25Active = Consensus::IsDF25Active(nHeight, consensus);

    CAmount totalDistributed{};
    CAmount totalLoanDistributed{};

    ForEachPoolId([&](DCT_ID const &poolId) {
        CAmount distributedFeeA{};
        CAmount distributedFeeB{};
        CBalances poolCustomRewards;
        CScript ownerAddress;
        std::optional<CPoolPair> pool;

        PoolHeightKey poolKey = {poolId, uint32_t(nHeight)};

        if (newCustomRewards) {
            pool = ReadBy<ByID, CPoolPair>(poolId);
            assert(pool);
            poolCustomRewards = std::move(pool->rewards);
            ownerAddress = std::move(pool->ownerAddress);

            for (auto it = poolCustomRewards.balances.begin(); it != poolCustomRewards.balances.end();) {
                // Get token balance
                const auto balance = onGetBalance(ownerAddress, it->first).nValue;

                // Make there's enough to pay reward otherwise remove it
                if (balance < it->second) {
                    it = poolCustomRewards.balances.erase(it);
                } else {
                    ++it;
                }
            }

            if (poolCustomRewards != ReadValueAt<ByCustomReward, CBalances>(this, poolKey)) {
                WriteBy<ByCustomReward>(poolKey, poolCustomRewards);
            }
        }

        const auto totalLiquidity = ReadValueAt<ByTotalLiquidity, CAmount>(this, poolKey);
        if (!totalLiquidity) {
            return true;
        }

        auto swapValue = ReadBy<ByPoolSwap, PoolSwapValue>(poolKey);
        const auto swapEvent = swapValue && swapValue->swapEvent;
        const auto poolReward = ReadValueAt<ByPoolReward, CAmount>(this, poolKey);

        if (newRewardLogic) {
            if (swapEvent) {
                // it clears block commission
                distributedFeeA = swapValue->blockCommissionA;
                distributedFeeB = swapValue->blockCommissionB;
            }

            // Get LP loan rewards
            const auto poolLoanReward = ReadValueAt<ByPoolLoanReward, CAmount>(this, poolKey);

            // increase by pool block reward
            totalDistributed += poolReward;
            totalLoanDistributed += poolLoanReward;

            for (const auto &[id, poolCustomReward] : poolCustomRewards.balances) {
                // subtract pool's owner account by custom block reward
                onTransfer(ownerAddress, {}, {id, poolCustomReward});
            }

            if (newRewardCalculations) {
                auto calculateReward = [&](const CAmount reward) {
                    return (arith_uint256(reward) * HIGH_PRECISION_SCALER) / arith_uint256(totalLiquidity);
                };

                // Calculate the reward for each LP
                const auto sharePerLP = calculateReward(poolReward);
                const auto sharePerLoanLP = calculateReward(poolLoanReward);

                // Get total from last block
                TotalRewardPerShareKey key{static_cast<uint32_t>(nHeight - 1), poolId.v};
                auto [totalCoinbase, totalLoan, totalCommission, totalCustom] = GetRewardPerShares(*this, key);

                // Add the reward to the total
                totalCoinbase += sharePerLP;
                totalLoan += sharePerLoanLP;

                if (swapEvent) {
                    // Calculate commission per LP
                    arith_uint256 commissionA{}, commissionB{};
                    if (distributedFeeA) {
                        commissionA = calculateReward(distributedFeeA);
                    }
                    if (distributedFeeB) {
                        commissionB = calculateReward(distributedFeeB);
                    }
                    totalCommission.tokenA = pool->idTokenA.v;
                    totalCommission.tokenB = pool->idTokenB.v;
                    totalCommission.commissionA += commissionA;
                    totalCommission.commissionB += commissionB;
                }

                // Calculate custom rewards
                for (const auto &[id, poolCustomReward] : poolCustomRewards.balances) {
                    // Calculate the reward for each custom LP
                    const auto sharePerCustomLP =
                        (arith_uint256(poolCustomReward) * HIGH_PRECISION_SCALER) / arith_uint256(totalLiquidity);
                    // Add the reward to the total
                    totalCustom[id.v] += sharePerCustomLP;
                }

                // Store new total at current height
                key.height = nHeight;
                SetTotalRewardPerShare(key, totalCoinbase);
                SetTotalLoanRewardPerShare(key, totalLoan);
                SetTotalCustomRewardPerShare(key, totalCustom);
                SetTotalCommissionPerShare(key, totalCommission);
            }

        } else {
            if (!swapEvent && poolReward == 0 && poolCustomRewards.balances.empty()) {
                return true;  // no events, skip to the next pool
            }

            constexpr const uint32_t PRECISION = 10000;  // (== 100%) just searching the way to avoid arith256 inflating

            ForEachPoolShare(
                [&](DCT_ID const &currentId, CScript const &provider, uint32_t) {
                    if (currentId != poolId) {
                        return false;  // stop
                    }
                    CAmount const liquidity = onGetBalance(provider, poolId).nValue;

                    uint32_t liqWeight = 0;
                    if (!newRewardCalc && !df25Active) {
                        liqWeight = liquidity * PRECISION / totalLiquidity;
                        assert(liqWeight < PRECISION);
                    }

                    // distribute trading fees
                    if (swapEvent) {
                        CAmount feeA{}, feeB{};
                        if (newRewardCalc) {
                            if (swapValue->blockCommissionA) {
                                feeA = liquidityReward(swapValue->blockCommissionA, liquidity, totalLiquidity);
                            }
                            if (swapValue->blockCommissionB) {
                                feeB = liquidityReward(swapValue->blockCommissionB, liquidity, totalLiquidity);
                            }
                        } else if (df25Active) {
                            if (swapValue->blockCommissionA) {
                                feeA = legacyLiquidityReward(swapValue->blockCommissionA, liquidity, totalLiquidity);
                            }
                            if (swapValue->blockCommissionB) {
                                feeB = legacyLiquidityReward(swapValue->blockCommissionB, liquidity, totalLiquidity);
                            }
                        } else {
                            if (swapValue->blockCommissionA) {
                                feeA = swapValue->blockCommissionA * liqWeight / PRECISION;
                            }
                            if (swapValue->blockCommissionB) {
                                feeB = swapValue->blockCommissionB * liqWeight / PRECISION;
                            }
                        }
                        auto tokenIds = ReadBy<ByIDPair, ByPairKey>(poolId);
                        assert(tokenIds);
                        if (feeA) {
                            if (onTransfer({}, provider, {tokenIds->idTokenA, feeA})) {
                                distributedFeeA += feeA;
                            }
                        }
                        if (feeB) {
                            if (onTransfer({}, provider, {tokenIds->idTokenB, feeB})) {
                                distributedFeeB += feeB;
                            }
                        }
                    }

                    // distribute yield farming
                    if (poolReward) {
                        CAmount providerReward;
                        if (newRewardCalc) {
                            providerReward = liquidityReward(poolReward, liquidity, totalLiquidity);
                        } else if (df25Active) {
                            providerReward = legacyLiquidityReward(poolReward, liquidity, totalLiquidity);
                        } else {
                            providerReward = poolReward * liqWeight / PRECISION;
                        }
                        if (onTransfer({}, provider, {DCT_ID{0}, providerReward})) {
                            totalDistributed += providerReward;
                        }
                    }

                    for (const auto &[id, poolCustomReward] : poolCustomRewards.balances) {
                        if (auto providerReward = liquidityReward(poolCustomReward, liquidity, totalLiquidity)) {
                            onTransfer(ownerAddress, provider, {id, providerReward});
                        }
                    }

                    return true;
                },
                PoolShareKey{poolId, CScript{}});
        }

        if (swapEvent) {
            swapValue->blockCommissionA -= distributedFeeA;
            swapValue->blockCommissionB -= distributedFeeB;
            poolKey.height++;  // block commissions to next block
            WriteBy<ByPoolSwap>(poolKey,
                                PoolSwapValue{false, swapValue->blockCommissionA, swapValue->blockCommissionB});
        }
        return true;
    });
    return {totalDistributed, totalLoanDistributed};
}

Res CPoolPairView::SetShare(DCT_ID const &poolId, const CScript &provider, uint32_t height) {
    WriteBy<ByShare>(PoolShareKey{poolId, provider}, height);
    OnShareSet(poolId, provider, height);
    return Res::Ok();
}

bool CPoolPairView::SetLoanTokenLiquidityPerBlock(const LoanTokenLiquidityPerBlockKey &key,
                                                  const CAmount liquidityPerBlock) {
    return WriteBy<ByLoanTokenLiquidityPerBlock>(key, liquidityPerBlock);
}

bool CPoolPairView::EraseTokenLiquidityPerBlock(const LoanTokenLiquidityPerBlockKey &key) {
    return EraseBy<ByLoanTokenLiquidityPerBlock>(key);
}

void CPoolPairView::ForEachTokenLiquidityPerBlock(
    std::function<bool(const LoanTokenLiquidityPerBlockKey &key, const CAmount liquidityPerBlock)> callback,
    const LoanTokenLiquidityPerBlockKey &start) {
    ForEach<ByLoanTokenLiquidityPerBlock, LoanTokenLiquidityPerBlockKey, CAmount>(
        [&callback](const LoanTokenLiquidityPerBlockKey &key, const CAmount &liquidityPerBlock) {
            return callback(key, liquidityPerBlock);
        },
        start);
}

bool CPoolPairView::SetLoanTokenAverageLiquidity(const LoanTokenAverageLiquidityKey &key, const uint64_t liquidity) {
    return WriteBy<ByLoanTokenLiquidityAverage>(key, liquidity);
}

std::optional<uint64_t> CPoolPairView::GetLoanTokenAverageLiquidity(const LoanTokenAverageLiquidityKey &key) {
    return ReadBy<ByLoanTokenLiquidityAverage, CAmount>(key);
}

bool CPoolPairView::EraseTokenAverageLiquidity(const LoanTokenAverageLiquidityKey key) {
    return EraseBy<ByLoanTokenLiquidityAverage>(key);
}

void CPoolPairView::ForEachTokenAverageLiquidity(
    std::function<bool(const LoanTokenAverageLiquidityKey &key, const uint64_t liquidity)> callback,
    const LoanTokenAverageLiquidityKey start) {
    ForEach<ByLoanTokenLiquidityAverage, LoanTokenAverageLiquidityKey, uint64_t>(
        [&callback](const LoanTokenAverageLiquidityKey &key, const uint64_t &liquidity) {
            return callback(key, liquidity);
        },
        start);
}

bool CPoolPairView::SetTotalRewardPerShare(const TotalRewardPerShareKey &key, const arith_uint256 &totalReward) {
    return WriteBy<ByTotalRewardPerShare>(key, totalReward);
}

arith_uint256 CPoolPairView::GetTotalRewardPerShare(const TotalRewardPerShareKey &key) const {
    if (const auto value = ReadBy<ByTotalRewardPerShare, arith_uint256>(key); value) {
        return *value;
    }
    return {};
}

bool CPoolPairView::SetTotalLoanRewardPerShare(const TotalRewardPerShareKey &key, const arith_uint256 &totalReward) {
    return WriteBy<ByTotalLoanRewardPerShare>(key, totalReward);
}

arith_uint256 CPoolPairView::GetTotalLoanRewardPerShare(const TotalRewardPerShareKey &key) const {
    if (const auto value = ReadBy<ByTotalLoanRewardPerShare, arith_uint256>(key); value) {
        return *value;
    }
    return {};
}

bool CPoolPairView::SetTotalCustomRewardPerShare(const TotalRewardPerShareKey &key,
                                                 const std::map<uint32_t, arith_uint256> &customRewards) {
    return WriteBy<ByTotalCustomRewardPerShare>(key, customRewards);
}

std::map<uint32_t, arith_uint256> CPoolPairView::GetTotalCustomRewardPerShare(const TotalRewardPerShareKey &key) const {
    if (const auto value = ReadBy<ByTotalCustomRewardPerShare, std::map<uint32_t, arith_uint256>>(key); value) {
        return *value;
    }
    return {};
}

bool CPoolPairView::SetTotalCommissionPerShare(const TotalRewardPerShareKey &key,
                                               const TotalCommissionPerShareValue &totalCommission) {
    return WriteBy<ByTotalCommissionPerShare>(key, totalCommission);
}

TotalCommissionPerShareValue CPoolPairView::GetTotalCommissionPerShare(const TotalRewardPerShareKey &key) const {
    if (const auto value = ReadBy<ByTotalCommissionPerShare, TotalCommissionPerShareValue>(key); value) {
        return *value;
    }
    return {};
}

Res CPoolPairView::DelShare(DCT_ID const &poolId, const CScript &provider) {
    EraseBy<ByShare>(PoolShareKey{poolId, provider});
    OnShareDel(poolId, provider);
    return Res::Ok();
}

std::optional<uint32_t> CPoolPairView::GetShare(DCT_ID const &poolId, const CScript &provider) {
    if (const auto res = ReadBy<ByShare, uint32_t>(PoolShareKey{poolId, provider})) {
        return res;
    }
    return {};
}

inline CAmount PoolRewardPerBlock(CAmount dailyReward, CAmount rewardPct) {
    return dailyReward / Params().GetConsensus().blocksPerDay() * rewardPct / COIN;
}

Res CPoolPairView::SetRewardPct(DCT_ID const &poolId, uint32_t height, CAmount rewardPct) {
    if (!HasPoolPair(poolId)) {
        return Res::Err("No such pool pair");
    }
    WriteBy<ByRewardPct>(poolId, rewardPct);
    if (auto dailyReward = ReadBy<ByDailyReward, CAmount>(DCT_ID{})) {
        WriteBy<ByPoolReward>(PoolHeightKey{poolId, height}, PoolRewardPerBlock(*dailyReward, rewardPct));
    }
    return Res::Ok();
}

Res CPoolPairView::SetRewardLoanPct(DCT_ID const &poolId, uint32_t height, CAmount rewardLoanPct) {
    if (!HasPoolPair(poolId)) {
        return Res::Err("No such pool pair");
    }
    WriteBy<ByRewardLoanPct>(poolId, rewardLoanPct);
    if (auto dailyReward = ReadBy<ByDailyLoanReward, CAmount>(DCT_ID{})) {
        WriteBy<ByPoolLoanReward>(PoolHeightKey{poolId, height}, PoolRewardPerBlock(*dailyReward, rewardLoanPct));
    }
    return Res::Ok();
}

Res CPoolPairView::SetDailyReward(uint32_t height, CAmount reward) {
    ForEachPoolId([&](DCT_ID const &poolId) {
        if (auto rewardPct = ReadBy<ByRewardPct, CAmount>(poolId)) {
            WriteBy<ByPoolReward>(PoolHeightKey{poolId, height}, PoolRewardPerBlock(reward, *rewardPct));
        }
        return true;
    });
    WriteBy<ByDailyReward>(DCT_ID{}, reward);
    return Res::Ok();
}

Res CPoolPairView::SetLoanDailyReward(const uint32_t height, const CAmount reward) {
    ForEachPoolId([&](DCT_ID const &poolId) {
        if (auto rewardLoanPct = ReadBy<ByRewardLoanPct, CAmount>(poolId)) {
            WriteBy<ByPoolLoanReward>(PoolHeightKey{poolId, height}, PoolRewardPerBlock(reward, *rewardLoanPct));
        }
        return true;
    });
    WriteBy<ByDailyLoanReward>(DCT_ID{}, reward);
    return Res::Ok();
}

bool CPoolPairView::HasPoolPair(DCT_ID const &poolId) const {
    return ExistsBy<ByID>(poolId);
}

void CPoolPairView::ForEachPoolId(std::function<bool(const DCT_ID &)> callback, DCT_ID const &start) {
    ForEach<ByID, DCT_ID, CPoolPair>(
        [&callback](const DCT_ID &poolId, CLazySerialize<CPoolPair>) { return callback(poolId); }, start);
}

void CPoolPairView::ForEachPoolPair(std::function<bool(const DCT_ID &, CPoolPair)> callback, DCT_ID const &start) {
    ForEach<ByID, DCT_ID, CPoolPair>(
        [&](const DCT_ID &poolId, CLazySerialize<CPoolPair>) { return callback(poolId, *GetPoolPair(poolId)); }, start);
}

void CPoolPairView::ForEachPoolShare(std::function<bool(DCT_ID const &, const CScript &, uint32_t)> callback,
                                     const PoolShareKey &startKey) {
    ForEach<ByShare, PoolShareKey, uint32_t>(
        [&callback](const PoolShareKey &poolShareKey, uint32_t height) {
            return callback(poolShareKey.poolID, poolShareKey.owner, height);
        },
        startKey);
}

Res CPoolPairView::SetDexFeePct(DCT_ID poolId, DCT_ID tokenId, CAmount feePct) {
    if (feePct < 0 || feePct > COIN) {
        return Res::Err("Token dex fee should be in percentage");
    }
    WriteBy<ByTokenDexFeePct>(std::make_pair(poolId, tokenId), uint32_t(feePct));
    return Res::Ok();
}

Res CPoolPairView::EraseDexFeePct(DCT_ID poolId, DCT_ID tokenId) {
    EraseBy<ByTokenDexFeePct>(std::make_pair(poolId, tokenId));
    return Res::Ok();
}

CAmount CPoolPairView::GetDexFeeInPct(DCT_ID poolId, DCT_ID tokenId) const {
    uint32_t feePct;
    return ReadBy<ByTokenDexFeePct>(std::make_pair(poolId, tokenId), feePct) ||
                   ReadBy<ByTokenDexFeePct>(std::make_pair(tokenId, DCT_ID{~0u}), feePct)
               ? feePct
               : 0;
}

CAmount CPoolPairView::GetDexFeeOutPct(DCT_ID poolId, DCT_ID tokenId) const {
    uint32_t feePct;
    return ReadBy<ByTokenDexFeePct>(std::make_pair(poolId, tokenId), feePct) ||
                   ReadBy<ByTokenDexFeePct>(std::make_pair(DCT_ID{~0u}, tokenId), feePct)
               ? feePct
               : 0;
}

bool poolInFee(const bool forward, const std::pair<CFeeDir, CFeeDir> &asymmetricFee) {
    const auto &[dirA, dirB] = asymmetricFee;
    if ((forward && (dirA.feeDir == FeeDirValues::Both || dirA.feeDir == FeeDirValues::In)) ||
        (!forward && (dirB.feeDir == FeeDirValues::Both || dirB.feeDir == FeeDirValues::In))) {
        return true;
    }
    return false;
}

bool poolOutFee(const bool forward, const std::pair<CFeeDir, CFeeDir> &asymmetricFee) {
    const auto &[dirA, dirB] = asymmetricFee;
    if ((forward && (dirB.feeDir == FeeDirValues::Both || dirB.feeDir == FeeDirValues::Out)) ||
        (!forward && (dirA.feeDir == FeeDirValues::Both || dirA.feeDir == FeeDirValues::Out))) {
        return true;
    }
    return false;
}
