use std::{collections::HashSet, sync::Arc};

use ain_dftx::{oracles::*, Currency, Token};
use bitcoin::{hashes::Hash, Txid};
use log::trace;
use rust_decimal::{
    prelude::{ToPrimitive, Zero},
    Decimal,
};
use rust_decimal_macros::dec;
use snafu::OptionExt;

use crate::{
    error::{
        ArithmeticOverflowSnafu, ArithmeticUnderflowSnafu, Error, IndexAction, NotFoundIndexSnafu,
        ToPrimitiveSnafu,
    },
    indexer::{Context, Index, Result},
    model::{
        BlockContext, Oracle, OracleHistoryId, OracleIntervalSeconds, OraclePriceActiveNext,
        OraclePriceActiveNextOracles, OraclePriceAggregated, OraclePriceAggregatedInterval,
        OraclePriceAggregatedIntervalAggregated, OraclePriceAggregatedIntervalAggregatedOracles,
        OraclePriceAggregatedIntervalId, OraclePriceFeed, OraclePriceFeedId, OracleTokenCurrency,
        PriceFeed, PriceTicker,
    },
    storage::{RepositoryOps, SortOrder},
    Services,
};

pub const AGGREGATED_INTERVALS: [u32; 3] = [
    OracleIntervalSeconds::FifteenMinutes as u32,
    OracleIntervalSeconds::OneDay as u32,
    OracleIntervalSeconds::OneHour as u32,
];

impl Index for AppointOracle {
    fn index(self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        let oracle_id = ctx.tx.txid;
        let price_feeds = self
            .price_feeds
            .iter()
            .map(|pair| PriceFeed {
                token: pair.token.clone(),
                currency: pair.currency.clone(),
            })
            .collect::<Vec<_>>();

        let oracle = Oracle {
            owner_address: self.script.to_hex_string(),
            weightage: self.weightage,
            price_feeds: price_feeds.clone(),
            block: ctx.block.clone(),
        };
        services.oracle.by_id.put(&oracle_id, &oracle)?;

        let oracle_history_id = (oracle_id, ctx.block.height);
        services
            .oracle_history
            .by_id
            .put(&oracle_history_id, &oracle)?;

        for token_currency in price_feeds {
            let id = (
                token_currency.token.clone(),
                token_currency.currency.clone(),
                oracle_id,
            );

            let oracle_token_currency = OracleTokenCurrency {
                weightage: self.weightage,
                block: ctx.block.clone(),
            };

            services
                .oracle_token_currency
                .by_id
                .put(&id, &oracle_token_currency)?;
        }

        Ok(())
    }

    fn invalidate(&self, services: &Arc<Services>, context: &Context) -> Result<()> {
        trace!("[AppointOracle] Invalidating...");
        let oracle_id = context.tx.txid;
        services.oracle.by_id.delete(&oracle_id)?;

        services
            .oracle_history
            .by_id
            .delete(&(oracle_id, context.block.height))?;

        for currency_pair in self.price_feeds.iter().rev() {
            let token_currency_id = (
                currency_pair.token.clone(),
                currency_pair.currency.clone(),
                oracle_id,
            );
            services
                .oracle_token_currency
                .by_id
                .delete(&token_currency_id)?;
        }
        Ok(())
    }
}

impl Index for RemoveOracle {
    fn index(self, services: &Arc<Services>, _ctx: &Context) -> Result<()> {
        let oracle_id = self.oracle_id;
        services.oracle.by_id.delete(&oracle_id)?;

        let (_, mut previous) =
            get_previous_oracle(services, oracle_id)?.context(NotFoundIndexSnafu {
                action: IndexAction::Index,
                r#type: "RemoveOracle".to_string(),
                id: oracle_id.to_string(),
            })?;

        for PriceFeed { token, currency } in previous.price_feeds.drain(..) {
            services
                .oracle_token_currency
                .by_id
                .delete(&(token, currency, oracle_id))?;
        }

        Ok(())
    }

    fn invalidate(&self, services: &Arc<Services>, _ctx: &Context) -> Result<()> {
        trace!("[RemoveOracle] Invalidating...");
        let oracle_id = self.oracle_id;
        let (_, previous) =
            get_previous_oracle(services, oracle_id)?.context(NotFoundIndexSnafu {
                action: IndexAction::Invalidate,
                r#type: "RemoveOracle".to_string(),
                id: oracle_id.to_string(),
            })?;

        let oracle = Oracle {
            owner_address: previous.owner_address,
            weightage: previous.weightage,
            price_feeds: previous.price_feeds.clone(),
            block: previous.block,
        };

        services.oracle.by_id.put(&oracle_id, &oracle)?;

        for price_feed in previous.price_feeds.into_iter().rev() {
            let oracle_token_currency = OracleTokenCurrency {
                weightage: oracle.weightage,
                block: oracle.block.clone(),
            };

            services.oracle_token_currency.by_id.put(
                &(price_feed.token, price_feed.currency, oracle_id),
                &oracle_token_currency,
            )?;
        }

        Ok(())
    }
}

impl Index for UpdateOracle {
    fn index(self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        let oracle_id = self.oracle_id;
        let price_feeds = self
            .price_feeds
            .iter()
            .map(|pair| PriceFeed {
                token: pair.token.clone(),
                currency: pair.currency.clone(),
            })
            .collect::<Vec<_>>();

        let oracle = Oracle {
            owner_address: self.script.to_hex_string(),
            weightage: self.weightage,
            price_feeds: price_feeds.clone(),
            block: ctx.block.clone(),
        };
        services.oracle.by_id.put(&oracle_id, &oracle)?;
        services
            .oracle_history
            .by_id
            .put(&(oracle_id, ctx.block.height), &oracle)?;

        let (_, previous) =
            get_previous_oracle(services, oracle_id)?.context(NotFoundIndexSnafu {
                action: IndexAction::Index,
                r#type: "UpdateOracle".to_string(),
                id: oracle_id.to_string(),
            })?;
        for price_feed in &previous.price_feeds {
            services.oracle_token_currency.by_id.delete(&(
                price_feed.token.to_owned(),
                price_feed.currency.to_owned(),
                oracle_id,
            ))?;
        }

        for price_feed in price_feeds {
            let oracle_token_currency = OracleTokenCurrency {
                weightage: self.weightage,
                block: ctx.block.clone(),
            };
            services.oracle_token_currency.by_id.put(
                &(price_feed.token, price_feed.currency, oracle_id),
                &oracle_token_currency,
            )?;
        }

        Ok(())
    }

    fn invalidate(&self, services: &Arc<Services>, context: &Context) -> Result<()> {
        trace!("[UpdateOracle] Invalidating...");
        let oracle_id = self.oracle_id;
        services
            .oracle_history
            .by_id
            .delete(&(oracle_id, context.block.height))?;

        let price_feeds = self.price_feeds.as_ref();
        for pair in price_feeds.iter().rev() {
            services.oracle_token_currency.by_id.delete(&(
                pair.token.clone(),
                pair.currency.clone(),
                self.oracle_id,
            ))?;
        }
        let ((prev_oracle_id, _), previous) =
            get_previous_oracle(services, oracle_id)?.context(NotFoundIndexSnafu {
                action: IndexAction::Invalidate,
                r#type: "UpdateOracle".to_string(),
                id: oracle_id.to_string(),
            })?;

        let prev_oracle = Oracle {
            owner_address: previous.owner_address,
            weightage: previous.weightage,
            price_feeds: previous.price_feeds.clone(),
            block: previous.block.clone(),
        };
        services.oracle.by_id.put(&(prev_oracle_id), &prev_oracle)?;

        for price_feed in previous.price_feeds.iter().rev() {
            let oracle_token_currency = OracleTokenCurrency {
                weightage: previous.weightage,
                block: previous.block.clone(),
            };
            services.oracle_token_currency.by_id.put(
                &(
                    price_feed.token.to_owned(),
                    price_feed.currency.to_owned(),
                    prev_oracle_id,
                ),
                &oracle_token_currency,
            )?;
        }

        Ok(())
    }
}

fn map_price_aggregated(
    services: &Arc<Services>,
    context: &Context,
    pair: &(Token, Currency),
) -> Result<Option<OraclePriceAggregated>> {
    let (token, currency) = pair;
    let max_txid = Txid::from_byte_array([0xffu8; 32]);

    let oracles = services
        .oracle_token_currency
        .by_id
        .list(
            Some((token.clone(), currency.clone(), max_txid)),
            SortOrder::Descending,
        )?
        .take_while(|item| matches!(item, Ok((k, _)) if &k.0 == token && &k.1 == currency))
        .flatten()
        .collect::<Vec<_>>();

    let mut aggregated_total = Decimal::zero();
    let mut aggregated_count = Decimal::zero();
    let mut aggregated_weightage = Decimal::zero();

    let oracles_len = oracles.len();
    for (id, oracle) in oracles {
        if oracle.weightage == 0 {
            trace!("Skipping oracle with zero weightage: {:?}", oracle);
            continue;
        }

        let feed = services
            .oracle_price_feed
            .by_id
            .list(
                Some((id.0.clone(), id.1.clone(), id.2, [0xffu8; 4], max_txid)),
                SortOrder::Descending,
            )?
            .take_while(|item| match item {
                Ok((k, _)) => k.0 == id.0 && k.1 == id.1 && k.2 == id.2,
                _ => true,
            })
            .next()
            .transpose()?;

        let Some((_, feed)) = feed else { continue };

        let time_diff = Decimal::from(feed.time) - Decimal::from(context.block.time);
        if Decimal::abs(&time_diff) < dec!(3600) {
            aggregated_count = aggregated_count
                .checked_add(dec!(1))
                .context(ArithmeticOverflowSnafu)?;
            aggregated_weightage = aggregated_weightage
                .checked_add(Decimal::from(oracle.weightage))
                .context(ArithmeticOverflowSnafu)?;
            log::trace!(
                "SetOracleData weightage: {:?} * oracle_price.amount: {:?}",
                aggregated_weightage,
                feed.amount
            );
            let weighted_amount = Decimal::from(feed.amount)
                .checked_mul(Decimal::from(oracle.weightage))
                .context(ArithmeticOverflowSnafu)?;
            aggregated_total = aggregated_total
                .checked_add(weighted_amount)
                .context(ArithmeticOverflowSnafu)?;
        }
    }

    if aggregated_count == dec!(0) {
        return Ok(None);
    }

    // NOTE(canonbrother): default by zero since it has not executed within the bucket yet
    let aggregated_amount = aggregated_total
        .checked_div(aggregated_weightage)
        .unwrap_or_default();

    Ok(Some(OraclePriceAggregated {
        aggregated: OraclePriceActiveNext {
            amount: aggregated_amount,
            weightage: aggregated_weightage,
            oracles: OraclePriceActiveNextOracles {
                active: aggregated_count,
                total: oracles_len as i32,
            },
        },
        block: context.block.clone(),
    }))
}

fn index_set_oracle_data(
    services: &Arc<Services>,
    context: &Context,
    pairs: &HashSet<(Token, Currency)>,
) -> Result<()> {
    for pair in pairs {
        let price_aggregated = map_price_aggregated(services, context, pair)?;
        let Some(price_aggregated) = price_aggregated else {
            continue;
        };

        let token = pair.0.clone();
        let currency = pair.1.clone();

        let id = (
            token.clone(),
            currency.clone(),
            price_aggregated.block.median_time.to_be_bytes(),
            price_aggregated.block.height.to_be_bytes(),
        );
        services
            .oracle_price_aggregated
            .by_id
            .put(&id, &price_aggregated)?;

        let price_repo = &services.price_ticker;
        let sort_key = price_repo.by_key.get(&(token.clone(), currency.clone()))?;
        if let Some(sort_key) = sort_key {
            price_repo.by_id.delete(&sort_key)?;
        }

        let new_sort_key = (
            price_aggregated.aggregated.oracles.total.to_be_bytes(),
            price_aggregated.block.height.to_be_bytes(),
            token.clone(),
            currency.clone(),
        );
        price_repo.by_id.put(
            &new_sort_key,
            &PriceTicker {
                price: price_aggregated,
            },
        )?;
        price_repo.by_key.put(&(token, currency), &new_sort_key)?;
    }
    Ok(())
}

fn index_set_oracle_data_interval(
    services: &Arc<Services>,
    context: &Context,
    pairs: &HashSet<(String, String)>,
) -> Result<()> {
    for (token, currency) in pairs {
        let aggregated = services.oracle_price_aggregated.by_id.get(&(
            token.clone(),
            currency.clone(),
            context.block.median_time.to_be_bytes(),
            context.block.height.to_be_bytes(),
        ))?;

        let Some(aggregated) = aggregated else {
            continue;
        };

        for interval in AGGREGATED_INTERVALS {
            index_interval_mapper(
                services,
                &context.block,
                token.clone(),
                currency.clone(),
                &aggregated,
                interval,
            )?;
        }
    }

    Ok(())
}

impl Index for SetOracleData {
    fn index(self, services: &Arc<Services>, context: &Context) -> Result<()> {
        let mut pairs = HashSet::new();
        let feeds = map_price_feeds(&self, context);
        for (id, feed) in &feeds {
            let token = id.0.clone();
            let currency = id.1.clone();
            pairs.insert((token, currency));
            services.oracle_price_feed.by_id.put(id, feed)?;
        }

        index_set_oracle_data(services, context, &pairs)?;

        index_set_oracle_data_interval(services, context, &pairs)?;

        Ok(())
    }

    fn invalidate(&self, services: &Arc<Services>, context: &Context) -> Result<()> {
        let oracle_repo = &services.oracle_price_aggregated;

        let feeds = map_price_feeds(self, context);

        for ((token, currency, _, _, _), _) in feeds.iter().rev() {
            let id = (
                token.clone(),
                currency.clone(),
                context.block.median_time.to_be_bytes(),
                context.block.height.to_be_bytes(),
            );

            let aggregated = oracle_repo.by_id.get(&id)?;

            let Some(aggregated) = aggregated else {
                continue;
            };

            for interval in AGGREGATED_INTERVALS.into_iter().rev() {
                invalidate_oracle_interval(
                    services,
                    &context.block,
                    token,
                    currency,
                    &aggregated,
                    interval,
                )?;
            }

            oracle_repo.by_id.delete(&id)?;
        }
        Ok(())
    }
}

fn map_price_feeds(
    data: &SetOracleData,
    ctx: &Context,
) -> Vec<(OraclePriceFeedId, OraclePriceFeed)> {
    let mut feeds = Vec::new();
    let token_prices = data.token_prices.as_ref();
    for token_price in token_prices {
        for token_amount in token_price.prices.as_ref() {
            let id = (
                token_price.token.clone(),
                token_amount.currency.clone(),
                data.oracle_id,
                ctx.block.height.to_be_bytes(),
                ctx.tx.txid,
            );

            let oracle_price_feed = OraclePriceFeed {
                amount: token_amount.amount,
                block: ctx.block.clone(),
                time: data.timestamp as i32,
            };
            feeds.push((id, oracle_price_feed));
        }
    }
    feeds
}

fn start_new_bucket(
    services: &Arc<Services>,
    block: &BlockContext,
    token: Token,
    currency: Currency,
    aggregated: &OraclePriceAggregated,
    interval: u32,
) -> Result<()> {
    let id = (
        token,
        currency,
        interval.to_string(),
        block.height.to_be_bytes(),
    );
    services.oracle_price_aggregated_interval.by_id.put(
        &id,
        &OraclePriceAggregatedInterval {
            aggregated: OraclePriceAggregatedIntervalAggregated {
                amount: aggregated.aggregated.amount,
                weightage: aggregated.aggregated.weightage,
                count: 1,
                oracles: OraclePriceAggregatedIntervalAggregatedOracles {
                    active: aggregated.aggregated.oracles.active,
                    total: aggregated.aggregated.oracles.total,
                },
            },
            block: block.clone(),
        },
    )?;

    Ok(())
}

pub fn index_interval_mapper(
    services: &Arc<Services>,
    block: &BlockContext,
    token: Token,
    currency: Currency,
    aggregated: &OraclePriceAggregated,
    interval: u32,
) -> Result<()> {
    let repo = &services.oracle_price_aggregated_interval;
    let previous = repo
        .by_id
        .list(
            Some((
                token.clone(),
                currency.clone(),
                interval.to_string(),
                [0xffu8; 4],
            )),
            SortOrder::Descending,
        )?
        .take_while(|item| match item {
            Ok(((t, c, i, _), _)) => {
                t == &token.clone() && c == &currency.clone() && i == &interval.to_string()
            }
            _ => true,
        })
        .next()
        .transpose()?;

    if previous.is_none() {
        return start_new_bucket(services, block, token, currency, aggregated, interval);
    };

    if let Some(previous) = previous {
        if block.median_time - previous.1.block.median_time > interval as i64 {
            return start_new_bucket(services, block, token, currency, aggregated, interval);
        };
        forward_aggregate(services, previous, aggregated)?;
    };

    Ok(())
}

pub fn invalidate_oracle_interval(
    services: &Arc<Services>,
    _block: &BlockContext,
    token: &str,
    currency: &str,
    aggregated: &OraclePriceAggregated,
    interval: u32,
) -> Result<()> {
    let repo = &services.oracle_price_aggregated_interval;
    let previous = repo
        .by_id
        .list(
            Some((
                token.to_string(),
                currency.to_string(),
                interval.to_string(),
                [0xffu8; 4],
            )),
            SortOrder::Descending,
        )?
        .take_while(|item| match item {
            Ok((k, _)) => k.0 == token && k.1 == currency && k.2 == interval.to_string(),
            _ => true,
        })
        .next()
        .transpose()?;

    let Some((prev_id, previous)) = previous else {
        return Err(Error::NotFoundIndex {
            action: IndexAction::Invalidate,
            r#type: "Invalidate oracle price aggregated interval".to_string(),
            id: format!("{}-{}-{:?}", token, currency, interval.to_string()),
        });
    };

    if previous.aggregated.count == 1 {
        return repo.by_id.delete(&prev_id);
    }

    let last_price = previous.aggregated.clone();
    let count = last_price.count - 1;

    let aggregated_amount = backward_aggregate_value(
        last_price.amount,
        aggregated.aggregated.amount,
        Decimal::from(count),
    )?;

    let aggregated_weightage = backward_aggregate_value(
        last_price.weightage,
        aggregated.aggregated.weightage,
        Decimal::from(count),
    )?;

    let aggregated_active = backward_aggregate_value(
        last_price.oracles.active,
        aggregated.aggregated.oracles.active,
        Decimal::from(last_price.count),
    )?;

    let aggregated_total = backward_aggregate_value(
        Decimal::from(last_price.oracles.total),
        Decimal::from(aggregated.aggregated.oracles.total),
        Decimal::from(last_price.count),
    )?;

    let aggregated_interval = OraclePriceAggregatedInterval {
        aggregated: OraclePriceAggregatedIntervalAggregated {
            amount: aggregated_amount,
            weightage: aggregated_weightage,
            count,
            oracles: OraclePriceAggregatedIntervalAggregatedOracles {
                active: aggregated_active,
                total: aggregated_total
                    .to_i32()
                    .context(ToPrimitiveSnafu { msg: "to_i32" })?,
            },
        },
        block: previous.block.clone(),
    };
    repo.by_id.put(&prev_id, &aggregated_interval)?;
    Ok(())
}

fn forward_aggregate(
    services: &Arc<Services>,
    previous: (
        OraclePriceAggregatedIntervalId,
        OraclePriceAggregatedInterval,
    ),
    aggregated: &OraclePriceAggregated,
) -> Result<()> {
    let (prev_id, previous) = previous;
    let last_price = previous.aggregated.clone();
    let count = last_price.count + 1;

    let aggregated_amount = forward_aggregate_value(
        last_price.amount,
        aggregated.aggregated.amount,
        Decimal::from(count),
    )?;

    let aggregated_weightage = forward_aggregate_value(
        last_price.weightage,
        aggregated.aggregated.weightage,
        Decimal::from(count),
    )?;

    let aggregated_active = forward_aggregate_value(
        last_price.oracles.active,
        aggregated.aggregated.oracles.active,
        Decimal::from(last_price.count),
    )?;

    let aggregated_total = forward_aggregate_value(
        Decimal::from(last_price.oracles.total),
        Decimal::from(aggregated.aggregated.oracles.total),
        Decimal::from(last_price.count),
    )?;

    let aggregated_interval = OraclePriceAggregatedInterval {
        aggregated: OraclePriceAggregatedIntervalAggregated {
            amount: aggregated_amount,
            weightage: aggregated_weightage,
            count,
            oracles: OraclePriceAggregatedIntervalAggregatedOracles {
                active: aggregated_active,
                total: aggregated_total
                    .to_i32()
                    .context(ToPrimitiveSnafu { msg: "to_i32" })?,
            },
        },
        block: previous.block.clone(),
    };
    services
        .oracle_price_aggregated_interval
        .by_id
        .put(&prev_id, &aggregated_interval)?;
    Ok(())
}

fn forward_aggregate_value(
    last_value: Decimal,
    new_value: Decimal,
    count: Decimal,
) -> Result<Decimal> {
    (last_value * count + new_value)
        .checked_div(count + dec!(1))
        .context(ArithmeticUnderflowSnafu)
}

fn backward_aggregate_value(
    last_value: Decimal,
    new_value: Decimal,
    count: Decimal,
) -> Result<Decimal> {
    (last_value * count - new_value)
        .checked_div(count - dec!(1))
        .context(ArithmeticUnderflowSnafu)
}

fn get_previous_oracle(
    services: &Arc<Services>,
    oracle_id: Txid,
) -> Result<Option<(OracleHistoryId, Oracle)>> {
    let previous = services
        .oracle_history
        .by_id
        .list(Some((oracle_id, u32::MAX)), SortOrder::Descending)?
        .take_while(|item| match item {
            Ok((k, _)) => k.0 == oracle_id,
            _ => true,
        })
        .next()
        .transpose()?;

    Ok(previous)
}

#[cfg(test)]
mod tests {
    use ain_dftx::{
        common::CompactVec,
        oracles::{AppointOracle, RemoveOracle, SetOracleData, UpdateOracle},
        price::{CurrencyPair, TokenAmount, TokenPrice},
    };
    use bitcoin::{hashes::Hash, ScriptBuf, Txid};
    use rust_decimal_macros::dec;

    use super::{
        backward_aggregate_value, forward_aggregate_value, index_interval_mapper,
        invalidate_oracle_interval, AGGREGATED_INTERVALS,
    };
    use crate::{
        indexer::{
            test_helpers::{make_block_ctx, make_coinbase_vin, make_ctx, make_tx, TestServices},
            Index,
        },
        model::{
            OracleIntervalSeconds, OraclePriceActiveNext, OraclePriceActiveNextOracles,
            OraclePriceAggregated,
        },
        storage::RepositoryOps,
    };

    #[test]
    fn test_forward_and_backward_aggregate_value() {
        // count=1, last=100, new=200 => (100*1 + 200)/2 = 150
        let fwd = forward_aggregate_value(dec!(100), dec!(200), dec!(1)).unwrap();
        assert_eq!(fwd, dec!(150));

        // backward with count=2, last=150, new=200 => (150*2 - 200)/1 = 100
        let bwd = backward_aggregate_value(dec!(150), dec!(200), dec!(2)).unwrap();
        assert_eq!(bwd, dec!(100));

        // Division by zero returns error
        assert!(backward_aggregate_value(dec!(100), dec!(100), dec!(1)).is_err());
    }

    #[test]
    fn test_appoint_update_remove_oracle_lifecycle() {
        let env = TestServices::new("oracle-crud");
        let b1 = make_block_ctx(10, 1, 10_000);
        let b2 = make_block_ctx(20, 2, 10_300);
        let b3 = make_block_ctx(30, 3, 10_600);

        let tx1 = make_tx(1, vec![make_coinbase_vin()], vec![]);
        let oracle_id = tx1.txid;
        let ctx1 = make_ctx(b1.clone(), tx1, 0);

        let appoint = AppointOracle {
            script: ScriptBuf::from_bytes(vec![0x00, 0x14, 1, 2, 3]),
            weightage: 10,
            price_feeds: CompactVec::from(vec![CurrencyPair {
                token: "BTC".into(),
                currency: "USD".into(),
            }]),
        };
        appoint.clone().index(&env.services, &ctx1).unwrap();

        assert_eq!(
            env.services.oracle.by_id.get(&oracle_id).unwrap().unwrap().weightage,
            10
        );
        assert!(env
            .services
            .oracle_token_currency
            .by_id
            .get(&("BTC".into(), "USD".into(), oracle_id))
            .unwrap()
            .is_some());

        // UpdateOracle: change weightage and price feeds
        let tx2 = make_tx(2, vec![make_coinbase_vin()], vec![]);
        let ctx2 = make_ctx(b2.clone(), tx2, 0);
        let update = UpdateOracle {
            oracle_id,
            script: ScriptBuf::from_bytes(vec![0x00, 0x14, 4, 5, 6]),
            weightage: 20,
            price_feeds: CompactVec::from(vec![CurrencyPair {
                token: "ETH".into(),
                currency: "USD".into(),
            }]),
        };
        update.clone().index(&env.services, &ctx2).unwrap();
        assert_eq!(
            env.services.oracle.by_id.get(&oracle_id).unwrap().unwrap().weightage,
            20
        );
        assert!(env
            .services
            .oracle_token_currency
            .by_id
            .get(&("ETH".into(), "USD".into(), oracle_id))
            .unwrap()
            .is_some());

        // RemoveOracle
        let tx3 = make_tx(3, vec![make_coinbase_vin()], vec![]);
        let ctx3 = make_ctx(b3, tx3, 0);
        let remove = RemoveOracle { oracle_id };
        remove.clone().index(&env.services, &ctx3).unwrap();
        assert!(env.services.oracle.by_id.get(&oracle_id).unwrap().is_none());
        assert!(env
            .services
            .oracle_token_currency
            .by_id
            .get(&("ETH".into(), "USD".into(), oracle_id))
            .unwrap()
            .is_none());

        // Invalidate RemoveOracle restores oracle & token_currency
        remove.invalidate(&env.services, &ctx3).unwrap();
        assert_eq!(
            env.services.oracle.by_id.get(&oracle_id).unwrap().unwrap().weightage,
            20
        );
        assert!(env
            .services
            .oracle_token_currency
            .by_id
            .get(&("ETH".into(), "USD".into(), oracle_id))
            .unwrap()
            .is_some());

        // Invalidate UpdateOracle restores original appoint state
        update.invalidate(&env.services, &ctx2).unwrap();
        assert_eq!(
            env.services.oracle.by_id.get(&oracle_id).unwrap().unwrap().weightage,
            10
        );
        assert!(env
            .services
            .oracle_token_currency
            .by_id
            .get(&("BTC".into(), "USD".into(), oracle_id))
            .unwrap()
            .is_some());

        // Invalidate AppointOracle removes oracle & history & token_currency
        appoint.invalidate(&env.services, &ctx1).unwrap();
        assert!(env.services.oracle.by_id.get(&oracle_id).unwrap().is_none());
        assert!(env
            .services
            .oracle_history
            .by_id
            .get(&(oracle_id, 10))
            .unwrap()
            .is_none());

        // Removing/invalidating unknown oracle returns error
        let unknown = RemoveOracle {
            oracle_id: Txid::from_byte_array([99u8; 32]),
        };
        assert!(unknown.clone().index(&env.services, &ctx3).is_err());
        assert!(unknown.invalidate(&env.services, &ctx3).is_err());
    }

    #[test]
    fn test_set_oracle_data_aggregation_intervals_and_invalidation() {
        let env = TestServices::new("oracle-data");
        let b1 = make_block_ctx(100, 1, 20_000);
        let b2 = make_block_ctx(101, 2, 20_100); // within 15m bucket
        let b3 = make_block_ctx(150, 3, 22_000); // > 15m bucket, new bucket

        // Appoint 3 oracles: weight 10, weight 20, weight 0 (ignored)
        let mut oracle_ids = Vec::new();
        for (idx, weightage) in [(1u8, 10u8), (2u8, 20u8), (3u8, 0u8)] {
            let tx = make_tx(idx, vec![make_coinbase_vin()], vec![]);
            oracle_ids.push(tx.txid);
            let ctx = make_ctx(b1.clone(), tx, 0);
            AppointOracle {
                script: ScriptBuf::from_bytes(vec![0x00, 0x14, idx]),
                weightage,
                price_feeds: CompactVec::from(vec![CurrencyPair {
                    token: "BTC".into(),
                    currency: "USD".into(),
                }]),
            }
            .index(&env.services, &ctx)
            .unwrap();
        }

        // Feed 1 from oracle 1 (weight 10, amount 100) at b1
        let set1 = SetOracleData {
            oracle_id: oracle_ids[0],
            timestamp: 20_000,
            token_prices: CompactVec::from(vec![TokenPrice {
                token: "BTC".into(),
                prices: CompactVec::from(vec![TokenAmount {
                    currency: "USD".into(),
                    amount: 100_0000_0000,
                }]),
            }]),
        };
        let ctx_s1 = make_ctx(b1.clone(), make_tx(10, vec![make_coinbase_vin()], vec![]), 0);
        set1.clone().index(&env.services, &ctx_s1).unwrap();

        let agg1 = env
            .services
            .oracle_price_aggregated
            .by_id
            .get(&(
                "BTC".into(),
                "USD".into(),
                b1.median_time.to_be_bytes(),
                b1.height.to_be_bytes(),
            ))
            .unwrap()
            .unwrap();
        assert_eq!(agg1.aggregated.amount, dec!(100_0000_0000));
        assert_eq!(agg1.aggregated.weightage, dec!(10));
        assert_eq!(agg1.aggregated.oracles.active, dec!(1));
        assert_eq!(agg1.aggregated.oracles.total, 3);

        // Price ticker updated
        let sort_key = env
            .services
            .price_ticker
            .by_key
            .get(&("BTC".into(), "USD".into()))
            .unwrap()
            .unwrap();
        assert!(env.services.price_ticker.by_id.get(&sort_key).unwrap().is_some());

        // Feed 2 from oracle 2 (weight 20, amount 130) at b2 (same 15m bucket -> forward_aggregate)
        let set2 = SetOracleData {
            oracle_id: oracle_ids[1],
            timestamp: 20_100,
            token_prices: CompactVec::from(vec![TokenPrice {
                token: "BTC".into(),
                prices: CompactVec::from(vec![TokenAmount {
                    currency: "USD".into(),
                    amount: 130_0000_0000,
                }]),
            }]),
        };
        let ctx_s2 = make_ctx(b2.clone(), make_tx(11, vec![make_coinbase_vin()], vec![]), 0);
        set2.clone().index(&env.services, &ctx_s2).unwrap();

        let agg2 = env
            .services
            .oracle_price_aggregated
            .by_id
            .get(&(
                "BTC".into(),
                "USD".into(),
                b2.median_time.to_be_bytes(),
                b2.height.to_be_bytes(),
            ))
            .unwrap()
            .unwrap();
        // Weighted avg: (100*10 + 130*20) / 30 = 120
        assert_eq!(agg2.aggregated.amount, dec!(120_0000_0000));
        assert_eq!(agg2.aggregated.weightage, dec!(30));
        assert_eq!(agg2.aggregated.oracles.active, dec!(2));

        // 15m interval bucket now has count == 2
        let interval_15m = (OracleIntervalSeconds::FifteenMinutes as u32).to_string();
        let bucket = env
            .services
            .oracle_price_aggregated_interval
            .by_id
            .get(&("BTC".into(), "USD".into(), interval_15m.clone(), b1.height.to_be_bytes()))
            .unwrap()
            .unwrap();
        assert_eq!(bucket.aggregated.count, 2);

        // Feed 2b at b2b (still within 15m bucket -> count == 3) so invalidation exercises backward_aggregate_value
        let b2b = make_block_ctx(102, 4, 20_200);
        let set2b = SetOracleData {
            oracle_id: oracle_ids[1],
            timestamp: 20_200,
            token_prices: CompactVec::from(vec![TokenPrice {
                token: "BTC".into(),
                prices: CompactVec::from(vec![TokenAmount {
                    currency: "USD".into(),
                    amount: 130_0000_0000,
                }]),
            }]),
        };
        let ctx_s2b = make_ctx(b2b.clone(), make_tx(12, vec![make_coinbase_vin()], vec![]), 0);
        set2b.clone().index(&env.services, &ctx_s2b).unwrap();
        let bucket_3 = env
            .services
            .oracle_price_aggregated_interval
            .by_id
            .get(&("BTC".into(), "USD".into(), interval_15m.clone(), b1.height.to_be_bytes()))
            .unwrap()
            .unwrap();
        assert_eq!(bucket_3.aggregated.count, 3);

        // Invalidate set2b (count 3 -> 2 via backward_aggregate_value)
        set2b.invalidate(&env.services, &ctx_s2b).unwrap();
        assert!(env
            .services
            .oracle_price_aggregated
            .by_id
            .get(&(
                "BTC".into(),
                "USD".into(),
                b2b.median_time.to_be_bytes(),
                b2b.height.to_be_bytes(),
            ))
            .unwrap()
            .is_none());
        let bucket_2 = env
            .services
            .oracle_price_aggregated_interval
            .by_id
            .get(&("BTC".into(), "USD".into(), interval_15m.clone(), b1.height.to_be_bytes()))
            .unwrap()
            .unwrap();
        assert_eq!(bucket_2.aggregated.count, 2);

        // Feed 3 at b3 (> 900s later) opens a new 15m bucket
        let agg3 = OraclePriceAggregated {
            aggregated: OraclePriceActiveNext {
                amount: dec!(125_0000_0000),
                weightage: dec!(30),
                oracles: OraclePriceActiveNextOracles {
                    active: dec!(2),
                    total: 3,
                },
            },
            block: b3.clone(),
        };
        index_interval_mapper(
            &env.services,
            &b3,
            "BTC".into(),
            "USD".into(),
            &agg3,
            OracleIntervalSeconds::FifteenMinutes as u32,
        )
        .unwrap();
        let new_bucket = env
            .services
            .oracle_price_aggregated_interval
            .by_id
            .get(&("BTC".into(), "USD".into(), interval_15m.clone(), b3.height.to_be_bytes()))
            .unwrap()
            .unwrap();
        assert_eq!(new_bucket.aggregated.count, 1);

        // Invalidate b3 bucket (count==1 -> deleted)
        invalidate_oracle_interval(
            &env.services,
            &b3,
            "BTC",
            "USD",
            &agg3,
            OracleIntervalSeconds::FifteenMinutes as u32,
        )
        .unwrap();
        assert!(env
            .services
            .oracle_price_aggregated_interval
            .by_id
            .get(&("BTC".into(), "USD".into(), interval_15m, b3.height.to_be_bytes()))
            .unwrap()
            .is_none());

        // Invalidating missing interval returns NotFoundIndex error
        assert!(invalidate_oracle_interval(
            &env.services,
            &b1,
            "MISSING",
            "USD",
            &agg1,
            OracleIntervalSeconds::FifteenMinutes as u32,
        )
        .is_err());

        // Verify all AGGREGATED_INTERVALS buckets exist for b1
        for interval in AGGREGATED_INTERVALS {
            assert!(env
                .services
                .oracle_price_aggregated_interval
                .by_id
                .get(&(
                    "BTC".into(),
                    "USD".into(),
                    interval.to_string(),
                    b1.height.to_be_bytes(),
                ))
                .unwrap()
                .is_some());
        }
    }
}
