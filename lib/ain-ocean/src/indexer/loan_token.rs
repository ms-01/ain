use std::{collections::HashSet, str::FromStr, sync::Arc};

use ain_dftx::{loans::SetLoanToken, Currency, Token};
use log::trace;
use rust_decimal::{prelude::Zero, Decimal};
use rust_decimal_macros::dec;

use crate::{
    indexer::{Context, Index, Result},
    model::{BlockContext, OraclePriceActive, OraclePriceActiveNext, OraclePriceAggregated},
    network::Network,
    storage::{RepositoryOps, SortOrder},
    Services,
};

impl Index for SetLoanToken {
    fn index(self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        let ticker = (self.currency_pair.token, self.currency_pair.currency);
        perform_active_price_tick(services, ticker, &ctx.block)?;
        Ok(())
    }

    fn invalidate(&self, services: &Arc<Services>, context: &Context) -> Result<()> {
        trace!("[SetLoanToken] Invalidating...");
        let ticker_id = (
            self.currency_pair.token.clone(),
            self.currency_pair.currency.clone(),
            context.block.height.to_be_bytes(),
        );
        services.oracle_price_active.by_id.delete(&ticker_id)?;
        Ok(())
    }
}

fn is_aggregate_valid(aggregate: &OraclePriceAggregated, block: &BlockContext) -> bool {
    if (aggregate.block.time - block.time).abs() >= 3600 {
        return false;
    }

    if aggregate.aggregated.oracles.active < dec!(2) {
        // minimum live oracles
        return false;
    }

    if aggregate.aggregated.weightage <= dec!(0) {
        return false;
    }

    true
}

fn is_live(active: Option<OraclePriceActiveNext>, next: Option<OraclePriceActiveNext>) -> bool {
    let Some(active) = active else {
        return false;
    };

    let Some(next) = next else {
        return false;
    };

    let active_price = active.amount;

    let next_price = next.amount;

    if active_price <= Decimal::zero() {
        return false;
    }

    if next_price <= Decimal::zero() {
        return false;
    }

    let diff = (next_price - active_price).abs();
    let threshold = active_price * dec!(0.3); // deviation_threshold 0.3
    if diff >= threshold {
        return false;
    }

    true
}

pub fn index_active_price(services: &Arc<Services>, block: &BlockContext) -> Result<()> {
    let network = ain_cpp_imports::get_network();
    let block_interval = match Network::from_str(&network)? {
        Network::Regtest => 6,
        _ => 120,
    };
    if block.height % block_interval == 0 {
        let pairs = services
            .price_ticker
            .by_id
            .list(None, SortOrder::Descending)?
            .filter_map(|item| {
                item.ok()
                    .map(|((_, _, token, currency), _)| (token, currency))
            })
            .collect::<HashSet<(Token, Currency)>>();

        for (token, currency) in pairs {
            perform_active_price_tick(services, (token, currency), block)?;
        }
    }
    Ok(())
}

fn map_active_price(
    block: &BlockContext,
    aggregated_price: OraclePriceAggregated,
    prev_price: Option<OraclePriceActive>,
) -> OraclePriceActive {
    let next_price = if is_aggregate_valid(&aggregated_price, block) {
        Some(aggregated_price.aggregated)
    } else {
        None
    };

    let active_price = if let Some(prev_price) = prev_price {
        if let Some(next) = prev_price.next {
            Some(next)
        } else {
            prev_price.active
        }
    } else {
        None
    };

    OraclePriceActive {
        active: active_price.clone(),
        next: next_price.clone(),
        is_live: is_live(active_price, next_price),
        block: block.clone(),
    }
}

pub fn invalidate_active_price(services: &Arc<Services>, block: &BlockContext) -> Result<()> {
    let network = ain_cpp_imports::get_network();
    let block_interval = match Network::from_str(&network)? {
        Network::Regtest => 6,
        _ => 120,
    };
    if block.height % block_interval == 0 {
        let pairs = services
            .price_ticker
            .by_id
            .list(None, SortOrder::Descending)?
            .filter_map(|item| {
                item.ok()
                    .map(|((_, _, token, currency), _)| (token, currency))
            })
            .collect::<HashSet<(Token, Currency)>>();

        // convert to vector to reverse the hashset is required
        let mut rev_pairs = Vec::new();
        for pair in pairs {
            rev_pairs.insert(0, pair);
        }

        for (token, currency) in rev_pairs {
            services.oracle_price_active.by_id.delete(&(
                token,
                currency,
                block.height.to_be_bytes(),
            ))?;
        }
    }

    Ok(())
}

pub fn perform_active_price_tick(
    services: &Arc<Services>,
    ticker_id: (Token, Currency),
    block: &BlockContext,
) -> Result<()> {
    let id = (
        ticker_id.0.clone(),
        ticker_id.1.clone(),
        [0xffu8; 8],
        [0xffu8; 4],
    );

    let prev = services
        .oracle_price_aggregated
        .by_id
        .list(Some(id.clone()), SortOrder::Descending)?
        .take_while(|item| match item {
            Ok((k, _)) => k.0 == id.0 && k.1 == id.1,
            _ => true,
        })
        .next()
        .transpose()?;

    let Some((_, aggregated_price)) = prev else {
        return Ok(());
    };

    let id = (ticker_id.0, ticker_id.1, [0xffu8; 4]);
    let repo = &services.oracle_price_active;
    let prev = repo
        .by_id
        .list(Some(id.clone()), SortOrder::Descending)?
        .take_while(|item| match item {
            Ok((k, _)) => k.0 == id.0 && k.1 == id.1,
            _ => true,
        })
        .next()
        .transpose()?;

    let prev_price = if let Some((_, prev)) = prev {
        Some(prev)
    } else {
        None
    };

    let active_price = map_active_price(block, aggregated_price, prev_price);

    repo.by_id
        .put(&(id.0, id.1, block.height.to_be_bytes()), &active_price)?;

    Ok(())
}

#[cfg(test)]
mod tests {
    use ain_dftx::{loans::SetLoanToken, price::CurrencyPair};
    use rust_decimal_macros::dec;

    use super::{is_aggregate_valid, is_live, map_active_price, perform_active_price_tick};
    use crate::{
        indexer::{
            test_helpers::{make_block_ctx, make_coinbase_vin, make_ctx, make_tx, TestServices},
            Index,
        },
        model::{OraclePriceActiveNext, OraclePriceActiveNextOracles, OraclePriceAggregated},
        storage::RepositoryOps,
    };

    fn make_next(amount: rust_decimal::Decimal, active: i32, weightage: i32) -> OraclePriceActiveNext {
        OraclePriceActiveNext {
            amount,
            weightage: rust_decimal::Decimal::from(weightage),
            oracles: OraclePriceActiveNextOracles {
                active: rust_decimal::Decimal::from(active),
                total: active,
            },
        }
    }

    #[test]
    fn test_is_aggregate_valid_and_is_live() {
        let block = make_block_ctx(100, 1, 10_000);
        let valid = OraclePriceAggregated {
            aggregated: make_next(dec!(100), 3, 30),
            block: make_block_ctx(99, 1, 9_500),
        };
        assert!(is_aggregate_valid(&valid, &block));

        // Stale (>= 3600s)
        let stale = OraclePriceAggregated {
            block: make_block_ctx(10, 1, 6_400),
            ..valid.clone()
        };
        assert!(!is_aggregate_valid(&stale, &block));

        // Too few active oracles
        let low_oracles = OraclePriceAggregated {
            aggregated: make_next(dec!(100), 1, 30),
            ..valid.clone()
        };
        assert!(!is_aggregate_valid(&low_oracles, &block));

        // Zero weightage
        let zero_w = OraclePriceAggregated {
            aggregated: make_next(dec!(100), 3, 0),
            ..valid
        };
        assert!(!is_aggregate_valid(&zero_w, &block));

        // is_live edge cases
        assert!(!is_live(None, Some(make_next(dec!(100), 3, 30))));
        assert!(!is_live(Some(make_next(dec!(100), 3, 30)), None));
        assert!(!is_live(
            Some(make_next(dec!(0), 3, 30)),
            Some(make_next(dec!(100), 3, 30))
        ));
        assert!(!is_live(
            Some(make_next(dec!(100), 3, 30)),
            Some(make_next(dec!(-1), 3, 30))
        ));
        // >= 30% deviation is not live
        assert!(!is_live(
            Some(make_next(dec!(100), 3, 30)),
            Some(make_next(dec!(130), 3, 30))
        ));
        // Within 30% is live
        assert!(is_live(
            Some(make_next(dec!(100), 3, 30)),
            Some(make_next(dec!(115), 3, 30))
        ));
    }

    #[test]
    fn test_map_and_perform_active_price_tick_and_set_loan_token() {
        let env = TestServices::new("loan-token");
        let b1 = make_block_ctx(120, 1, 10_000);
        let b2 = make_block_ctx(240, 2, 10_600);

        // No aggregated price yet -> no-op
        perform_active_price_tick(&env.services, ("DUSD".into(), "USD".into()), &b1).unwrap();
        assert!(env
            .services
            .oracle_price_active
            .by_id
            .get(&("DUSD".into(), "USD".into(), b1.height.to_be_bytes()))
            .unwrap()
            .is_none());

        // Seed aggregated price
        let agg1 = OraclePriceAggregated {
            aggregated: make_next(dec!(100), 3, 30),
            block: b1.clone(),
        };
        env.services
            .oracle_price_aggregated
            .by_id
            .put(
                &(
                    "DUSD".into(),
                    "USD".into(),
                    b1.median_time.to_be_bytes(),
                    b1.height.to_be_bytes(),
                ),
                &agg1,
            )
            .unwrap();

        // First tick via SetLoanToken::index: active=None, next=Some(100), is_live=false
        let set_lt = SetLoanToken {
            symbol: "DUSD".into(),
            name: "Decentralized USD".into(),
            currency_pair: CurrencyPair {
                token: "DUSD".into(),
                currency: "USD".into(),
            },
            mintable: true,
            interest: 0,
        };
        let tx = make_tx(1, vec![make_coinbase_vin()], vec![]);
        let ctx1 = make_ctx(b1.clone(), tx.clone(), 0);
        set_lt.clone().index(&env.services, &ctx1).unwrap();

        let p1 = env
            .services
            .oracle_price_active
            .by_id
            .get(&("DUSD".into(), "USD".into(), b1.height.to_be_bytes()))
            .unwrap()
            .unwrap();
        assert!(p1.active.is_none());
        assert_eq!(p1.next.as_ref().unwrap().amount, dec!(100));
        assert!(!p1.is_live);

        // Second tick: active becomes previous next (100), next=105 -> is_live=true
        let agg2 = OraclePriceAggregated {
            aggregated: make_next(dec!(105), 3, 30),
            block: b2.clone(),
        };
        env.services
            .oracle_price_aggregated
            .by_id
            .put(
                &(
                    "DUSD".into(),
                    "USD".into(),
                    b2.median_time.to_be_bytes(),
                    b2.height.to_be_bytes(),
                ),
                &agg2,
            )
            .unwrap();
        perform_active_price_tick(&env.services, ("DUSD".into(), "USD".into()), &b2).unwrap();
        let p2 = env
            .services
            .oracle_price_active
            .by_id
            .get(&("DUSD".into(), "USD".into(), b2.height.to_be_bytes()))
            .unwrap()
            .unwrap();
        assert_eq!(p2.active.as_ref().unwrap().amount, dec!(100));
        assert_eq!(p2.next.as_ref().unwrap().amount, dec!(105));
        assert!(p2.is_live);

        // map_active_price when prev.next is None falls back to prev.active
        let invalid_agg = OraclePriceAggregated {
            aggregated: make_next(dec!(105), 1, 30),
            block: b2.clone(),
        };
        let p3 = map_active_price(&b2, invalid_agg.clone(), Some(p2));
        assert_eq!(p3.active.as_ref().unwrap().amount, dec!(105));
        assert!(p3.next.is_none());
        let p4 = map_active_price(&b2, invalid_agg, Some(p3));
        assert_eq!(p4.active.as_ref().unwrap().amount, dec!(105));

        // Invalidate SetLoanToken removes b1 entry
        set_lt.invalidate(&env.services, &ctx1).unwrap();
        assert!(env
            .services
            .oracle_price_active
            .by_id
            .get(&("DUSD".into(), "USD".into(), b1.height.to_be_bytes()))
            .unwrap()
            .is_none());
    }
}
