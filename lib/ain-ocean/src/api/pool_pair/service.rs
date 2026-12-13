use std::{collections::HashMap, str::FromStr, sync::Arc};

use ain_dftx::{deserialize, pool::CompositeSwap, DfTx, Stack};
use bitcoin::Txid;
use cached::proc_macro::cached;
use defichain_rpc::{json::poolpair::PoolPairInfo, BlockchainRPC};
use rust_decimal::{prelude::FromPrimitive, Decimal};
use rust_decimal_macros::dec;
use serde::{Deserialize, Serialize};
use snafu::OptionExt;

use super::{AppContext, PoolPairAprResponse};
use crate::{
    api::{
        cache::{get_gov_cached, get_pool_pair_cached, get_token_cached},
        common::{from_script, parse_amount, parse_display_symbol, parse_pool_pair_symbol},
        pool_pair::path::{get_best_path, BestSwapPathResponse},
    },
    error::{
        ArithmeticOverflowSnafu, ArithmeticUnderflowSnafu, DecimalConversionSnafu, Error,
        NotFoundKind, OtherSnafu,
    },
    indexer::PoolSwapAggregatedInterval,
    model::{PoolSwap, PoolSwapAggregatedAggregated, PoolSwapKey},
    storage::{RepositoryOps, SecondaryIndex, SortOrder},
    Result,
};

#[allow(clippy::upper_case_acronyms)]
#[derive(Serialize, Deserialize, Debug, Clone)]
pub enum SwapType {
    BUY,
    SELL,
}

#[derive(Serialize, Debug, Clone, Default)]
pub struct PoolPairVolumeResponse {
    pub d30: Decimal,
    pub h24: Decimal,
}

#[derive(Serialize, Deserialize, Debug, Clone)]
#[serde(rename_all = "camelCase")]
pub struct PoolSwapFromToData {
    pub address: String,
    pub amount: String,
    pub symbol: String,
    pub display_symbol: String,
}

#[derive(Serialize, Deserialize, Debug, Clone)]
#[serde(rename_all = "camelCase")]
pub struct PoolSwapFromTo {
    pub from: Option<PoolSwapFromToData>,
    pub to: Option<PoolSwapFromToData>,
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    sync_writes = true,
    convert = r#"{ format!("getusdperdfi") }"#
)]
pub async fn get_usd_per_dfi(ctx: &Arc<AppContext>) -> Result<Decimal> {
    let mut usdt = get_pool_pair_cached(ctx, "USDT-DFI".to_string()).await?;
    if usdt.is_none() {
        usdt = get_pool_pair_cached(ctx, "DFI-USDT".to_string()).await?;
    }

    let mut usdc = get_pool_pair_cached(ctx, "USDC-DFI".to_string()).await?;
    if usdc.is_none() {
        usdc = get_pool_pair_cached(ctx, "DFI-USDC".to_string()).await?;
    }

    let mut total_usd = dec!(0);
    let mut total_dfi = dec!(0);

    fn add(
        p: PoolPairInfo,
        mut total_usd: Decimal,
        mut total_dfi: Decimal,
    ) -> Result<(Decimal, Decimal)> {
        let reserve_a = Decimal::from_f64(p.reserve_a).unwrap_or_default();
        let reserve_b = Decimal::from_f64(p.reserve_b).unwrap_or_default();
        if p.id_token_a == "0" {
            total_usd = total_usd
                .checked_add(reserve_b)
                .context(ArithmeticOverflowSnafu)?;
            total_dfi = total_dfi
                .checked_add(reserve_a)
                .context(ArithmeticOverflowSnafu)?;
        } else if p.id_token_b == "0" {
            total_usd = total_usd
                .checked_add(reserve_a)
                .context(ArithmeticOverflowSnafu)?;
            total_dfi = total_dfi
                .checked_add(reserve_b)
                .context(ArithmeticOverflowSnafu)?;
        }
        Ok((total_usd, total_dfi))
    }

    if let Some((_, usdt)) = usdt {
        (total_usd, total_dfi) = add(usdt, total_usd, total_dfi)?;
    };

    if let Some((_, usdc)) = usdc {
        (total_usd, total_dfi) = add(usdc, total_usd, total_dfi)?;
    };

    if !total_usd.is_zero() {
        let res = total_usd
            .checked_div(total_dfi)
            .context(ArithmeticUnderflowSnafu)?;
        return Ok(res);
    };

    Ok(dec!(0))
}

async fn get_total_liquidity_usd_by_best_path(
    ctx: &Arc<AppContext>,
    p: &PoolPairInfo,
) -> Result<Decimal> {
    let token = ain_cpp_imports::get_dst_token("USDT".to_string());
    if token.is_null() {
        return Ok(dec!(0));
    }
    let usdt_id = token.id.to_string();

    let mut a_token_rate = dec!(1);
    let mut b_token_rate = dec!(1);

    if p.id_token_a != usdt_id {
        let BestSwapPathResponse {
            estimated_return, ..
        } = get_best_path(ctx, &p.id_token_a, &usdt_id).await?;
        a_token_rate = estimated_return;
    }

    if p.id_token_a != usdt_id {
        let BestSwapPathResponse {
            estimated_return, ..
        } = get_best_path(ctx, &p.id_token_b, &usdt_id).await?;
        b_token_rate = estimated_return;
    }

    let reserve_a = Decimal::from_f64(p.reserve_a).unwrap_or_default();
    let reserve_b = Decimal::from_f64(p.reserve_b).unwrap_or_default();

    let a = a_token_rate
        .checked_mul(reserve_a)
        .context(ArithmeticOverflowSnafu)?;

    let b = b_token_rate
        .checked_mul(reserve_b)
        .context(ArithmeticOverflowSnafu)?;

    let res = a.checked_add(b).context(ArithmeticOverflowSnafu)?;

    Ok(res)
}

pub async fn get_total_liquidity_usd(ctx: &Arc<AppContext>, p: &PoolPairInfo) -> Result<Decimal> {
    let (a, b) = parse_pool_pair_symbol(&p.symbol)?;

    let reserve_a = Decimal::from_f64(p.reserve_a).unwrap_or_default();
    let reserve_b = Decimal::from_f64(p.reserve_b).unwrap_or_default();

    if ["DUSD", "USDT", "USDC"].contains(&a.as_str()) {
        return reserve_a
            .checked_mul(dec!(2))
            .context(ArithmeticOverflowSnafu);
    };

    if ["DUSD", "USDT", "USDC"].contains(&b.as_str()) {
        return reserve_b
            .checked_mul(dec!(2))
            .context(ArithmeticOverflowSnafu);
    };

    let usdt_per_dfi = get_usd_per_dfi(ctx).await?;
    if usdt_per_dfi.is_zero() {
        return Ok(usdt_per_dfi);
    };

    if a == "DFI" {
        return reserve_a
            .checked_mul(dec!(2))
            .context(ArithmeticOverflowSnafu)?
            .checked_mul(usdt_per_dfi)
            .context(ArithmeticOverflowSnafu);
    };

    if b == "DFI" {
        return reserve_b
            .checked_mul(dec!(2))
            .context(ArithmeticOverflowSnafu)?
            .checked_mul(usdt_per_dfi)
            .context(ArithmeticOverflowSnafu);
    };

    let res = get_total_liquidity_usd_by_best_path(ctx, p).await?;
    Ok(res)
}

fn calculate_rewards(accounts: &[String], dfi_price_usdt: Decimal) -> Result<Decimal> {
    let rewards = accounts.iter().try_fold(dec!(0), |accumulate, account| {
        let (amount, token) = parse_amount(account)?;

        if token != "0" && token != "DFI" {
            return Ok(accumulate);
        }

        let yearly = Decimal::from_str(&amount)?
            .checked_mul(dec!(2880))
            .and_then(|v| v.checked_mul(dec!(365)))
            .and_then(|v| v.checked_mul(dfi_price_usdt))
            .context(ArithmeticOverflowSnafu)?;
        accumulate
            .checked_add(yearly)
            .context(ArithmeticOverflowSnafu)
    })?;
    Ok(rewards)
}

async fn get_yearly_custom_reward_usd(ctx: &Arc<AppContext>, p: &PoolPairInfo) -> Result<Decimal> {
    if p.custom_rewards.is_none() {
        return Ok(dec!(0));
    };

    let dfi_price_usdt = get_usd_per_dfi(ctx).await?;
    if dfi_price_usdt.is_zero() {
        return Ok(dfi_price_usdt);
    };

    p.custom_rewards.as_ref().map_or(Ok(dec!(0)), |rewards| {
        calculate_rewards(rewards, dfi_price_usdt)
    })
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    convert = r#"{ format!("getdailydfireward") }"#
)]
async fn get_daily_dfi_reward(ctx: &Arc<AppContext>) -> Result<Decimal> {
    let gov = get_gov_cached(ctx, "LP_DAILY_DFI_REWARD".to_string()).await?;

    let reward = gov
        .get("LP_DAILY_DFI_REWARD")
        .and_then(serde_json::Value::as_f64) // eg: { "LP_DAILY_DFI_REWARD": 3664.80000000 }
        .unwrap_or_default();

    let daily_dfi_reward = Decimal::from_f64(reward).context(DecimalConversionSnafu)?;
    Ok(daily_dfi_reward)
}

async fn get_loan_token_splits(ctx: &Arc<AppContext>) -> Result<Option<serde_json::Value>> {
    let splits = get_gov_cached(ctx, "LP_LOAN_TOKEN_SPLITS".to_string())
        .await?
        .get("LP_LOAN_TOKEN_SPLITS")
        .cloned();
    Ok(splits)
}

async fn get_yearly_reward_pct_usd(ctx: &Arc<AppContext>, p: &PoolPairInfo) -> Result<Decimal> {
    let dfi_price_usd = get_usd_per_dfi(ctx).await?;
    let daily_dfi_reward = get_daily_dfi_reward(ctx).await?;

    let reward_pct = Decimal::from_f64(p.reward_pct).unwrap_or_default();
    reward_pct
        .checked_mul(daily_dfi_reward)
        .context(ArithmeticOverflowSnafu)?
        .checked_mul(dec!(365))
        .context(ArithmeticOverflowSnafu)?
        .checked_mul(dfi_price_usd)
        .context(ArithmeticOverflowSnafu)
}

async fn get_block_subsidy(eunos_height: u32, height: u32) -> Result<Decimal> {
    let eunos_height = Decimal::from_u32(eunos_height).context(DecimalConversionSnafu)?;
    let height = Decimal::from_u32(height).context(DecimalConversionSnafu)?;
    let mut block_subsidy = dec!(405.04);

    if height >= eunos_height {
        let reduction_amount = dec!(0.01658); // 1.658%
        let mut reductions = height
            .checked_sub(eunos_height)
            .context(ArithmeticUnderflowSnafu)?
            .checked_div(dec!(32690))
            .context(ArithmeticUnderflowSnafu)?
            .floor();

        while reductions >= dec!(0) {
            let amount = reduction_amount
                .checked_mul(block_subsidy)
                .context(ArithmeticOverflowSnafu)?;
            if amount <= dec!(0.00001) {
                return Ok(dec!(0));
            };
            block_subsidy = block_subsidy
                .checked_sub(amount)
                .context(ArithmeticUnderflowSnafu)?;
            reductions = reductions
                .checked_sub(dec!(1))
                .context(ArithmeticUnderflowSnafu)?;
        }
    };

    Ok(block_subsidy)
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    sync_writes = true,
    convert = r#"{ format!("getloanemission") }"#
)]
async fn get_loan_emission(ctx: &Arc<AppContext>) -> Result<Decimal> {
    let info = ctx.client.get_blockchain_info().await?;
    let eunos_height = info
        .softforks
        .get("eunos")
        .and_then(|eunos| eunos.height)
        .context(OtherSnafu {
            msg: "BlockchainInfo eunos height field is missing",
        })?;

    get_block_subsidy(eunos_height, info.blocks).await
}

async fn get_yearly_reward_loan_usd(ctx: &Arc<AppContext>, id: &String) -> Result<Decimal> {
    let splits = get_loan_token_splits(ctx).await?;
    let Some(value) = splits else {
        return Ok(dec!(0));
    };
    let split = value
        .as_object()
        .and_then(|obj| obj.get(id))
        .and_then(serde_json::Value::as_f64)
        .unwrap_or_default();
    if split == 0.0 {
        return Ok(dec!(0));
    }
    let split = Decimal::from_f64(split).context(DecimalConversionSnafu)?;

    let dfi_price_usd = get_usd_per_dfi(ctx).await?;

    let loan_emission = get_loan_emission(ctx).await?;

    loan_emission
        .checked_mul(split) // 60 * 60 * 24 / 30, 30 seconds = 1 block
        .context(ArithmeticOverflowSnafu)?
        .checked_mul(dec!(2880)) // 60 * 60 * 24 / 30, 30 seconds = 1 block
        .context(ArithmeticOverflowSnafu)?
        .checked_mul(dec!(365)) // 60 * 60 * 24 / 30, 30 seconds = 1 block
        .context(ArithmeticOverflowSnafu)?
        .checked_mul(dfi_price_usd) // 60 * 60 * 24 / 30, 30 seconds = 1 block
        .context(ArithmeticOverflowSnafu)
}

async fn gather_amount(
    ctx: &Arc<AppContext>,
    pool_id: u32,
    interval: u32,
    count: usize,
) -> Result<Decimal> {
    let repository = &ctx.services.pool_swap_aggregated;

    let swaps = repository
        .by_key
        .list(Some((pool_id, interval, i64::MAX)), SortOrder::Descending)?
        .take(count)
        .take_while(|item| match item {
            Ok((k, _)) => k.0 == pool_id && k.1 == interval,
            _ => true,
        })
        .map(|e| repository.by_key.retrieve_primary_value(e))
        .collect::<Result<Vec<_>>>()?;

    let mut aggregated = HashMap::<u64, Decimal>::new();

    for swap in swaps {
        let token_ids = swap.aggregated.amounts.keys();
        for token_id in token_ids {
            let from_amount = swap
                .aggregated
                .amounts
                .get(token_id)
                .map(|amt| Decimal::from_str(amt))
                .transpose()?
                .unwrap_or(dec!(0));

            let amount = if let Some(amount) = aggregated.get(token_id) {
                amount
                    .checked_add(from_amount)
                    .context(ArithmeticOverflowSnafu)?
            } else {
                from_amount
            };

            aggregated.insert(*token_id, amount);
        }
    }

    let mut volume = dec!(0);

    for token_id in aggregated.keys() {
        let token_price = get_token_usd_value(ctx, token_id).await?;
        let amount = aggregated.get(token_id).copied().unwrap_or(dec!(0));
        volume = volume
            .checked_add(
                token_price
                    .checked_mul(amount)
                    .context(ArithmeticOverflowSnafu)?,
            )
            .context(ArithmeticOverflowSnafu)?;
    }

    Ok(volume)
}

#[cached(
    result = true,
    time = 900, // 15 mins
    key = "String",
    convert = r#"{ format!("getusdvolume{id}") }"#
)]
pub async fn get_usd_volume(ctx: &Arc<AppContext>, id: &str) -> Result<PoolPairVolumeResponse> {
    let pool_id = id.parse::<u32>()?;
    Ok(PoolPairVolumeResponse {
        h24: gather_amount(ctx, pool_id, PoolSwapAggregatedInterval::OneHour as u32, 24).await?,
        d30: gather_amount(ctx, pool_id, PoolSwapAggregatedInterval::OneDay as u32, 30).await?,
    })
}

/// Estimate yearly commission rate by taking 24 hour commission x 365 days
async fn get_yearly_commission_estimate(
    ctx: &Arc<AppContext>,
    id: &str,
    p: &PoolPairInfo,
) -> Result<Decimal> {
    let volume = get_usd_volume(ctx, id).await?;
    let commission = Decimal::from_f64(p.commission).unwrap_or_default();
    commission
        .checked_mul(volume.h24)
        .context(ArithmeticOverflowSnafu)?
        .checked_mul(dec!(365))
        .context(ArithmeticOverflowSnafu)
}

pub async fn get_apr(
    ctx: &Arc<AppContext>,
    id: &String,
    p: &PoolPairInfo,
) -> Result<PoolPairAprResponse> {
    let custom_usd = get_yearly_custom_reward_usd(ctx, p).await?;
    let pct_usd = get_yearly_reward_pct_usd(ctx, p).await?;
    let loan_usd = get_yearly_reward_loan_usd(ctx, id).await?;
    let total_liquidity_usd = get_total_liquidity_usd(ctx, p).await?;

    if total_liquidity_usd.is_zero() {
        return Ok(PoolPairAprResponse::default());
    }

    let yearly_usd = custom_usd
        .checked_add(pct_usd)
        .context(ArithmeticOverflowSnafu)?
        .checked_add(loan_usd)
        .context(ArithmeticOverflowSnafu)?;

    if yearly_usd.is_zero() {
        return Ok(PoolPairAprResponse::default());
    };

    // 1 == 100%, 0.1 = 10%
    let reward = yearly_usd
        .checked_div(total_liquidity_usd)
        .context(ArithmeticUnderflowSnafu)?;

    let yearly_commission = get_yearly_commission_estimate(ctx, id, p).await?;
    let commission = yearly_commission
        .checked_div(total_liquidity_usd)
        .context(ArithmeticUnderflowSnafu)?;

    let total = reward
        .checked_add(commission)
        .context(ArithmeticOverflowSnafu)?;

    Ok(PoolPairAprResponse {
        total,
        reward,
        commission,
    })
}

async fn get_pool_pair(ctx: &Arc<AppContext>, a: &str, b: &str) -> Result<Option<PoolPairInfo>> {
    let ab = get_pool_pair_cached(ctx, format!("{a}-{b}")).await?;
    if let Some((_, info)) = ab {
        Ok(Some(info))
    } else {
        let ba = get_pool_pair_cached(ctx, format!("{b}-{a}")).await?;
        if let Some((_, info)) = ba {
            Ok(Some(info))
        } else {
            Ok(None)
        }
    }
}

#[cached(
    result = true,
    time = 300, // 5 mins
    key = "String",
    convert = r#"{ format!("gettokenusdvalue{token_id}") }"#
)]
async fn get_token_usd_value(ctx: &Arc<AppContext>, token_id: &u64) -> Result<Decimal> {
    let info = ain_cpp_imports::get_dst_token(token_id.to_string());
    if info.is_null() {
        return Err(Error::NotFound {
            kind: NotFoundKind::Token {
                id: token_id.to_string(),
            },
        });
    }

    if ["DUSD", "USDT", "USDC"].contains(&info.symbol.as_str()) {
        return Ok(dec!(1));
    };

    let dusd_pool = get_pool_pair(ctx, &info.symbol, "DUSD").await?;
    if let Some(p) = dusd_pool {
        let (a, _) = parse_pool_pair_symbol(&p.symbol)?;
        let reserve_a = Decimal::from_f64(p.reserve_a).context(DecimalConversionSnafu)?;
        let reserve_b = Decimal::from_f64(p.reserve_b).context(DecimalConversionSnafu)?;
        if a == "DUSD" {
            return reserve_a
                .checked_div(reserve_b)
                .context(ArithmeticUnderflowSnafu);
        };
        return reserve_b
            .checked_div(reserve_a)
            .context(ArithmeticUnderflowSnafu);
    }

    let dfi_pool = get_pool_pair(ctx, &info.symbol, "DFI").await?;
    if let Some(p) = dfi_pool {
        let usd_per_dfi = get_usd_per_dfi(ctx).await?;
        let reserve_a = Decimal::from_f64(p.reserve_a).context(DecimalConversionSnafu)?;
        let reserve_b = Decimal::from_f64(p.reserve_b).context(DecimalConversionSnafu)?;
        if p.id_token_a == *"0" {
            return reserve_a
                .checked_div(reserve_b)
                .context(ArithmeticUnderflowSnafu)?
                .checked_mul(usd_per_dfi)
                .context(ArithmeticOverflowSnafu);
        }
        return reserve_b
            .checked_div(reserve_a)
            .context(ArithmeticUnderflowSnafu)?
            .checked_mul(usd_per_dfi)
            .context(ArithmeticOverflowSnafu);
    }

    Ok(dec!(0))
}

pub async fn get_aggregated_in_usd(
    ctx: &Arc<AppContext>,
    aggregated: &PoolSwapAggregatedAggregated,
) -> Result<Decimal> {
    let mut value = dec!(0);

    for (token_id, amount) in &aggregated.amounts {
        let token_price = get_token_usd_value(ctx, token_id).await?;
        let amount = Decimal::from_str(amount)?;
        value = value
            .checked_add(token_price)
            .context(ArithmeticOverflowSnafu)?
            .checked_mul(amount)
            .context(ArithmeticOverflowSnafu)?;
    }

    Ok(value)
}

fn call_dftx(ctx: &Arc<AppContext>, txid: Txid) -> Result<Option<DfTx>> {
    let vout = ctx
        .services
        .transaction
        .vout_by_id
        .list(Some((txid, 0)), SortOrder::Ascending)?
        .take_while(|item| match item {
            Ok((_, vout)) => vout.txid == txid,
            _ => true,
        })
        .next()
        .transpose()?
        .map(|item| {
            let (_, v) = item;
            v
        });

    let Some(vout) = vout else {
        return Ok(None);
    };

    let bytes = &vout.script.hex;
    if bytes.len() > 6 && bytes[0] == 0x6a && bytes[1] <= 0x4e {
        let offset = 1 + match bytes[1] {
            0x4c => 2,
            0x4d => 3,
            0x4e => 4,
            _ => 1,
        };

        let raw_tx = &bytes[offset..];
        let dftx = match deserialize::<Stack>(raw_tx) {
            Ok(stack) => stack.dftx,
            Err(e) => return Err(e.into()),
        };
        return Ok(Some(dftx));
    };

    Ok(None)
}

fn find_composite_swap_dftx(ctx: &Arc<AppContext>, txid: Txid) -> Result<Option<CompositeSwap>> {
    let Some(dftx) = call_dftx(ctx, txid)? else {
        return Ok(None);
    };

    let composite_swap_dftx = match dftx {
        DfTx::CompositeSwap(data) => Some(data),
        _ => None,
    };
    // let pool_swap_dftx = match dftx {
    //     DfTx::PoolSwap(data) => Some(data),
    //     DfTx::CompositeSwap(data) => Some(data.pool_swap),
    //     _ => None,
    // };;

    Ok(composite_swap_dftx)
}

pub async fn find_swap_from(
    ctx: &Arc<AppContext>,
    swap: &PoolSwap,
) -> Result<Option<PoolSwapFromToData>> {
    let PoolSwap {
        from,
        from_amount,
        from_token_id,
        ..
    } = swap;
    let from_address = from_script(from, ctx.network)?;

    let Some((_, from_token)) = get_token_cached(ctx, &from_token_id.to_string()).await? else {
        return Ok(None);
    };

    Ok(Some(PoolSwapFromToData {
        address: from_address,
        amount: Decimal::new(from_amount.to_owned(), 8).to_string(),
        display_symbol: parse_display_symbol(&from_token),
        symbol: from_token.symbol,
    }))
}

pub async fn find_swap_to(
    ctx: &Arc<AppContext>,
    swap_key: &PoolSwapKey,
    swap: &PoolSwap,
) -> Result<Option<PoolSwapFromToData>> {
    let PoolSwap {
        to,
        to_token_id,
        to_amount,
        ..
    } = swap;
    let to_address = from_script(to, ctx.network)?;

    let Some((_, to_token)) = get_token_cached(ctx, &to_token_id.to_string()).await? else {
        return Ok(None);
    };

    let display_symbol = parse_display_symbol(&to_token);

    // TODO Index to_amount if missing
    if to_amount.is_none() {
        let amount = 0;
        let swap = PoolSwap {
            to_amount: Some(amount),
            ..swap.clone()
        };
        ctx.services.pool.by_id.put(swap_key, &swap)?;
    }

    Ok(Some(PoolSwapFromToData {
        address: to_address,
        // amount: Decimal::new(to_amount.to_owned(), 8).to_string(), // Need fallback
        amount: Decimal::new(to_amount.to_owned().unwrap_or_default(), 8).to_string(),
        symbol: to_token.symbol,
        display_symbol,
    }))
}

async fn get_pool_swap_type(ctx: &Arc<AppContext>, swap: &PoolSwap) -> Result<Option<SwapType>> {
    let Some((_, pool_pair_info)) = get_pool_pair_cached(ctx, swap.pool_id.to_string()).await?
    else {
        return Ok(None);
    };

    let id_token_a = pool_pair_info.id_token_a.parse::<u64>()?;
    let swap_type = if id_token_a == swap.from_token_id {
        SwapType::SELL
    } else {
        SwapType::BUY
    };
    Ok(Some(swap_type))
}

pub async fn check_swap_type(ctx: &Arc<AppContext>, swap: &PoolSwap) -> Result<Option<SwapType>> {
    let Some(dftx) = find_composite_swap_dftx(ctx, swap.txid)? else {
        return get_pool_swap_type(ctx, swap).await;
    };

    if dftx.pools.iter().count() <= 1 {
        return get_pool_swap_type(ctx, swap).await;
    }

    let mut prev = swap.from_token_id.to_string();
    for pool in dftx.pools.iter() {
        let pool_id = pool.id.0.to_string();
        let Some((_, pool_pair_info)) = get_pool_pair_cached(ctx, pool_id.clone()).await? else {
            break;
        };

        // if this is current pool pair, if previous token is primary token, indicator = sell
        if pool_id == swap.pool_id.to_string() {
            let swap_type = if pool_pair_info.id_token_a == prev {
                SwapType::SELL
            } else {
                SwapType::BUY
            };
            return Ok(Some(swap_type));
        }
        // set previous token as pair swapped out token
        prev = if prev == pool_pair_info.id_token_a {
            pool_pair_info.id_token_b
        } else {
            pool_pair_info.id_token_a
        }
    }

    Ok(None)
}

#[cfg(test)]
mod tests {
    use ain_dftx::{
        common::{CompactVec, VarInt},
        pool::{CompositeSwap, MaxPrice, PoolId, PoolSwap as DfTxPoolSwap},
        COIN,
    };
    use bitcoin::{consensus::Encodable, hashes::Hash, ScriptBuf, Txid};
    use defichain_rpc::json::poolpair::PoolPairInfo;
    use rust_decimal_macros::dec;
    use serde_json::json;

    use super::{
        calculate_rewards, call_dftx, check_swap_type, find_composite_swap_dftx, find_swap_from,
        find_swap_to, get_block_subsidy, get_daily_dfi_reward, get_loan_emission,
        get_loan_token_splits, get_pool_pair, get_pool_swap_type, get_usd_per_dfi,
        get_yearly_custom_reward_usd, get_yearly_reward_loan_usd, get_yearly_reward_pct_usd,
        SwapType,
    };
    use crate::{
        api::test_helpers::{sample_pool_pair_json, sample_token_json, MockApp},
        indexer::test_helpers::make_block_ctx,
        model::{PoolSwap, TransactionVout, TransactionVoutScript},
        network::Network,
        storage::RepositoryOps,
    };

    #[test]
    fn test_calculate_rewards() {
        let accounts = vec![
            "1.5@DFI".to_string(),
            "0.5@0".to_string(),
            "10.0@BTC".to_string(), // ignored non-DFI
        ];
        // (1.5 + 0.5) * 2880 * 365 * 2.0 = 4,204,800
        let res = calculate_rewards(&accounts, dec!(2)).unwrap();
        assert_eq!(res, dec!(4204800));
    }

    #[tokio::test]
    async fn test_get_block_subsidy_pre_and_post_eunos() {
        let pre = get_block_subsidy(894_000, 100_000).await.unwrap();
        assert_eq!(pre, dec!(405.04));

        let at_eunos = get_block_subsidy(894_000, 894_000).await.unwrap();
        assert!(at_eunos < dec!(405.04));
        assert!(at_eunos > dec!(390));

        // Very high height reduces subsidy all the way to 0
        let far_future = get_block_subsidy(0, 50_000_000).await.unwrap();
        assert_eq!(far_future, dec!(0));
    }

    #[tokio::test]
    async fn test_pool_pair_service_rewards_emissions_and_swap_helpers() {
        use cached::Cached;

        let _cache_guard = crate::api::cache::test_cache::lock_and_clear().await;
        super::GET_USD_PER_DFI.lock().await.cache_clear();
        super::GET_DAILY_DFI_REWARD.lock().await.cache_clear();
        super::GET_LOAN_EMISSION.lock().await.cache_clear();

        let app = MockApp::new("pp-service", Network::Mainnet, |method, params| {
            let arg0 = params.get(0).and_then(|v| v.as_str()).unwrap_or_default();
            match method {
                "getpoolpair" => match arg0 {
                    "USDT-DFI" => Ok(json!({
                        "5": sample_pool_pair_json("USDT-DFI", "3", "0", 2000.0, 1000.0)
                    })),
                    "USDC-DFI" => Err((-5, "Pool not found".to_string())),
                    "DFI-USDC" => Ok(json!({
                        "6": sample_pool_pair_json("DFI-USDC", "0", "13", 1000.0, 2000.0)
                    })),
                    "501" => Ok(json!({
                        "501": sample_pool_pair_json("SVA-SVB", "501", "502", 100.0, 200.0)
                    })),
                    "502" => Ok(json!({
                        "502": sample_pool_pair_json("SVB-SVC", "502", "503", 100.0, 300.0)
                    })),
                    "SVB-SVA" => Ok(json!({
                        "501": sample_pool_pair_json("SVA-SVB", "501", "502", 100.0, 200.0)
                    })),
                    _ => Err((-5, "Pool not found".to_string())),
                },
                "gettoken" => match arg0 {
                    "501" => Ok(json!({ "501": sample_token_json("SVA", true, false) })),
                    "502" => Ok(json!({ "502": sample_token_json("SVB", true, false) })),
                    _ => Err((-5, "Token not found".to_string())),
                },
                "getgov" => match arg0 {
                    "LP_DAILY_DFI_REWARD" => Ok(json!({ "LP_DAILY_DFI_REWARD": 100.0 })),
                    "LP_LOAN_TOKEN_SPLITS" => Ok(json!({ "LP_LOAN_TOKEN_SPLITS": { "501": 0.25 } })),
                    _ => Ok(json!({})),
                },
                "getblockchaininfo" => Ok(json!({
                    "chain": "main",
                    "blocks": 894000,
                    "headers": 894000,
                    "bestblockhash": "0000000000000000000000000000000000000000000000000000000000000000",
                    "difficulty": 1.0,
                    "mediantime": 1700000000,
                    "verificationprogress": 1.0,
                    "initialblockdownload": false,
                    "chainwork": "00",
                    "size_on_disk": 1000,
                    "pruned": false,
                    "softforks": {
                        "eunos": {
                            "type": "buried",
                            "active": true,
                            "height": 894000
                        }
                    },
                    "warnings": ""
                })),
                _ => Ok(json!({})),
            }
        })
        .await;

        // get_usd_per_dfi: (2000 + 2000) / (1000 + 1000) = 2.0
        let dfi_price = get_usd_per_dfi(&app.ctx).await.unwrap();
        assert_eq!(dfi_price, dec!(2));

        // get_daily_dfi_reward
        assert_eq!(get_daily_dfi_reward(&app.ctx).await.unwrap(), dec!(100));

        // get_loan_token_splits & get_loan_emission
        assert!(get_loan_token_splits(&app.ctx).await.unwrap().is_some());
        let emission = get_loan_emission(&app.ctx).await.unwrap();
        assert!(emission > dec!(390));

        // get_yearly_reward_pct_usd & get_yearly_custom_reward_usd & get_yearly_reward_loan_usd
        let mut pp: PoolPairInfo = serde_json::from_value(sample_pool_pair_json(
            "SVA-SVB", "501", "502", 100.0, 200.0,
        ))
        .unwrap();
        // reward_pct=0.1 * daily=100 * 365 * dfi_price=2 = 7300
        assert_eq!(
            get_yearly_reward_pct_usd(&app.ctx, &pp).await.unwrap(),
            dec!(7300)
        );
        assert_eq!(
            get_yearly_custom_reward_usd(&app.ctx, &pp).await.unwrap(),
            dec!(0)
        );
        pp.custom_rewards = Some(vec!["1@DFI".to_string()]);
        assert_eq!(
            get_yearly_custom_reward_usd(&app.ctx, &pp).await.unwrap(),
            dec!(2102400)
        );

        assert!(
            get_yearly_reward_loan_usd(&app.ctx, &"501".to_string())
                .await
                .unwrap()
                > dec!(0)
        );
        assert_eq!(
            get_yearly_reward_loan_usd(&app.ctx, &"999".to_string())
                .await
                .unwrap(),
            dec!(0)
        );

        // get_pool_pair finds reverse order SVB-SVA
        assert!(get_pool_pair(&app.ctx, "SVA", "SVB").await.unwrap().is_some());
        assert!(get_pool_pair(&app.ctx, "NOPE1", "NOPE2")
            .await
            .unwrap()
            .is_none());

        // find_swap_from, find_swap_to, get_pool_swap_type, check_swap_type
        let p2wpkh = ScriptBuf::from_bytes(vec![
            0x00, 0x14, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
        ]);
        let txid = Txid::from_byte_array([77u8; 32]);
        let swap = PoolSwap {
            txid,
            txno: 0,
            from_amount: 2 * COIN,
            from_token_id: 501,
            to_token_id: 502,
            to_amount: None,
            pool_id: 501,
            from: p2wpkh.clone(),
            to: p2wpkh.clone(),
            block: make_block_ctx(10, 1, 1000),
        };
        let from_data = find_swap_from(&app.ctx, &swap).await.unwrap().unwrap();
        assert_eq!(from_data.symbol, "SVA");
        assert_eq!(from_data.amount, "2.00000000");

        let to_data = find_swap_to(&app.ctx, &(501, 10, 0), &swap)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(to_data.symbol, "SVB");
        assert_eq!(to_data.amount, "0.00000000");

        // No vout stored -> call_dftx returns None -> check_swap_type falls back to get_pool_swap_type
        assert!(call_dftx(&app.ctx, txid).unwrap().is_none());
        assert!(matches!(
            get_pool_swap_type(&app.ctx, &swap).await.unwrap(),
            Some(SwapType::SELL)
        ));
        assert!(matches!(
            check_swap_type(&app.ctx, &swap).await.unwrap(),
            Some(SwapType::SELL)
        ));

        // Store a CompositeSwap DfTx in vout_by_id and verify call_dftx + find_composite_swap_dftx + check_swap_type
        let max_price: MaxPrice = ain_dftx::deserialize(&[0u8; 16]).unwrap();
        let comp = CompositeSwap {
            pool_swap: DfTxPoolSwap {
                from_script: p2wpkh.clone(),
                from_token_id: VarInt(501),
                from_amount: 2 * COIN,
                to_script: p2wpkh,
                to_token_id: VarInt(503),
                max_price,
            },
            pools: CompactVec::from(vec![
                PoolId { id: VarInt(501) },
                PoolId { id: VarInt(502) },
            ]),
        };
        let mut payload = b"DfTx".to_vec();
        payload.push(ain_dftx::custom_tx::CustomTxType::PoolSwapV2 as u8);
        comp.consensus_encode(&mut payload).unwrap();
        let mut op_ret = vec![0x6a, 0x4c, payload.len() as u8];
        op_ret.extend_from_slice(&payload);

        app.ctx
            .services
            .transaction
            .vout_by_id
            .put(
                &(txid, 0),
                &TransactionVout {
                    vout: 0,
                    txid,
                    n: 0,
                    value: 0.0,
                    token_id: Some(0),
                    script: TransactionVoutScript {
                        r#type: "nulldata".to_string(),
                        hex: op_ret,
                    },
                },
            )
            .unwrap();

        assert!(find_composite_swap_dftx(&app.ctx, txid).unwrap().is_some());
        // Swap on second pool (502: SVB-SVC) where prev becomes 502 == id_token_a -> SELL
        let swap_hop2 = PoolSwap {
            pool_id: 502,
            ..swap
        };
        assert!(matches!(
            check_swap_type(&app.ctx, &swap_hop2).await.unwrap(),
            Some(SwapType::SELL)
        ));
    }
}
