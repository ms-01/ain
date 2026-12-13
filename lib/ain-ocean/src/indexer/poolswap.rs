use std::{str::FromStr, sync::Arc};

use ain_cpp_imports::PoolPairCreationHeight;
use ain_dftx::{pool::*, COIN};
use log::trace;
use parking_lot::RwLock;
use rust_decimal::Decimal;
use rust_decimal_macros::dec;
use snafu::OptionExt;

use super::Context;
use crate::{
    error::{ArithmeticOverflowSnafu, ArithmeticUnderflowSnafu, Error, NotFoundKind},
    indexer::{tx_result, Index, Result},
    model::{
        self, BlockContext, PoolSwapAggregated, PoolSwapAggregatedAggregated, PoolSwapResult,
        TxResult,
    },
    storage::{RepositoryOps, SortOrder},
    PoolSwapAggregatedService, Services,
};

pub const AGGREGATED_INTERVALS: [u32; 2] = [
    PoolSwapAggregatedInterval::OneDay as u32,
    PoolSwapAggregatedInterval::OneHour as u32,
];

#[derive(Debug, Clone, Copy)]
pub enum PoolSwapAggregatedInterval {
    OneDay = 60 * 60 * 24,
    OneHour = 60 * 60,
}

fn index_swap_aggregated(
    services: &Arc<Services>,
    pool_id: u32,
    from_token_id: u64,
    from_amount: i64,
) -> Result<()> {
    for interval in AGGREGATED_INTERVALS {
        let repo = &services.pool_swap_aggregated;
        let prev = repo
            .by_key
            .list(Some((pool_id, interval, i64::MAX)), SortOrder::Descending)?
            .take_while(|item| match item {
                Ok((k, _)) => k.0 == pool_id && k.1 == interval,
                _ => true,
            })
            .next()
            .transpose()?;

        let Some((_, id)) = prev else {
            continue;
        };

        let aggregated = repo.by_id.get(&id)?;

        let Some(mut aggregated) = aggregated else {
            continue;
        };

        let amount = aggregated
            .aggregated
            .amounts
            .get(&from_token_id)
            .map(|amt| Decimal::from_str(amt))
            .transpose()?
            .unwrap_or(dec!(0));

        let aggregated_amount = amount
            .checked_add(Decimal::from(from_amount) / Decimal::from(COIN))
            .context(ArithmeticOverflowSnafu)?;

        aggregated
            .aggregated
            .amounts
            .insert(from_token_id, format!("{aggregated_amount:.8}"));

        repo.by_id.put(&id, &aggregated)?;
    }

    Ok(())
}

fn invalidate_swap_aggregated(
    services: &Arc<Services>,
    pool_id: u32,
    from_token_id: u64,
    from_amount: i64,
) -> Result<()> {
    for interval in AGGREGATED_INTERVALS.into_iter().rev() {
        let repo = &services.pool_swap_aggregated;
        let prev = repo
            .by_key
            .list(Some((pool_id, interval, i64::MAX)), SortOrder::Descending)?
            .take_while(|item| match item {
                Ok((k, _)) => k.0 == pool_id && k.1 == interval,
                _ => true,
            })
            .next()
            .transpose()?;

        let Some((_, id)) = prev else {
            continue;
        };

        let aggregated = repo.by_id.get(&id)?;

        let Some(mut aggregated) = aggregated else {
            continue;
        };

        let amount = aggregated
            .aggregated
            .amounts
            .get(&from_token_id)
            .map(|amt| Decimal::from_str(amt))
            .transpose()?
            .unwrap_or(dec!(0));

        let aggregated_amount = amount
            .checked_sub(Decimal::from(from_amount) / Decimal::from(COIN))
            .context(ArithmeticUnderflowSnafu)?;

        aggregated
            .aggregated
            .amounts
            .insert(from_token_id, format!("{aggregated_amount:.8}"));

        repo.by_id.put(&id, &aggregated)?;
    }

    Ok(())
}

fn create_new_bucket(
    repo: &PoolSwapAggregatedService,
    bucket: i64,
    pool_pair_id: u32,
    interval: u32,
    block: &BlockContext,
) -> Result<()> {
    let aggregated = PoolSwapAggregated {
        bucket,
        aggregated: PoolSwapAggregatedAggregated {
            amounts: Default::default(),
        },
        block: BlockContext {
            hash: block.hash,
            height: block.height,
            time: block.time,
            median_time: block.median_time,
        },
    };

    let pool_swap_aggregated_key = (pool_pair_id, interval, bucket);
    let pool_swap_aggregated_id = (pool_pair_id, interval, block.hash);

    repo.by_key
        .put(&pool_swap_aggregated_key, &pool_swap_aggregated_id)?;
    repo.by_id.put(&pool_swap_aggregated_id, &aggregated)?;

    Ok(())
}

pub fn index_pool_swap_aggregated(services: &Arc<Services>, block: &BlockContext) -> Result<()> {
    let mut pool_pairs = ain_cpp_imports::get_pool_pairs();
    pool_pairs.sort_by(|a, b| b.creation_height.cmp(&a.creation_height));

    for interval in AGGREGATED_INTERVALS {
        for pool_pair in &pool_pairs {
            let repo = &services.pool_swap_aggregated;

            let prev = repo
                .by_key
                .list(
                    Some((pool_pair.id, interval, i64::MAX)),
                    SortOrder::Descending,
                )?
                .take_while(|item| match item {
                    Ok((k, _)) => k.0 == pool_pair.id && k.1 == interval,
                    _ => true,
                })
                .next()
                .transpose()?;

            let bucket = block.median_time - (block.median_time % interval as i64);

            let Some((_, prev_id)) = prev else {
                create_new_bucket(repo, bucket, pool_pair.id, interval, block)?;
                continue;
            };

            let Some(prev) = repo.by_id.get(&prev_id)? else {
                create_new_bucket(repo, bucket, pool_pair.id, interval, block)?;
                continue;
            };

            if prev.bucket >= bucket {
                break;
            }

            create_new_bucket(repo, bucket, pool_pair.id, interval, block)?;
        }
    }

    Ok(())
}

pub fn invalidate_pool_swap_aggregated(
    services: &Arc<Services>,
    block: &BlockContext,
) -> Result<()> {
    let mut pool_pairs = ain_cpp_imports::get_pool_pairs();
    pool_pairs.sort_by(|a, b| b.creation_height.cmp(&a.creation_height));

    for interval in AGGREGATED_INTERVALS.into_iter().rev() {
        for pool_pair in pool_pairs.iter().rev() {
            let pool_swap_aggregated_id = (pool_pair.id, interval, block.hash);
            services
                .pool_swap_aggregated
                .by_id
                .delete(&pool_swap_aggregated_id)?;
        }
    }

    Ok(())
}

impl Index for PoolSwap {
    fn index(self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        trace!("[Poolswap] Indexing {self:?}...");
        let txid = ctx.tx.txid;
        let idx = ctx.tx_idx;
        let from = self.from_script;
        let to = self.to_script;
        let from_token_id = self.from_token_id.0;
        let from_amount = self.from_amount;
        let to_token_id = self.to_token_id.0;

        let (to_amount, pool_id) = match services.result.get(&txid)? {
            Some(TxResult::PoolSwap(PoolSwapResult { to_amount, pool_id })) => {
                (Some(to_amount), pool_id)
            }
            _ => {
                let poolpairs = services.pool_pair_cache.get();

                let pool_id = poolpairs
                    .into_iter()
                    .find(|pp| {
                        (pp.id_token_a == self.from_token_id.0 as u32
                            && pp.id_token_b == self.to_token_id.0 as u32)
                            || (pp.id_token_a == self.to_token_id.0 as u32
                                && pp.id_token_b == self.from_token_id.0 as u32)
                    })
                    .map(|pp| pp.id)
                    .ok_or(Error::NotFound {
                        kind: NotFoundKind::PoolPair,
                    })?;

                (None, pool_id)
            }
        };

        let swap: model::PoolSwap = model::PoolSwap {
            txid,
            txno: idx,
            from_amount,
            from_token_id,
            to_token_id,
            to_amount,
            pool_id,
            from,
            to,
            block: ctx.block.clone(),
        };
        trace!("swap : {:?}", swap);

        services
            .pool
            .by_id
            .put(&(pool_id, ctx.block.height, idx), &swap)?;

        index_swap_aggregated(services, pool_id, from_token_id, from_amount)?;

        Ok(())
    }

    fn invalidate(&self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        trace!("[PoolSwap] Invalidating...");
        let txid = ctx.tx.txid;
        let from_token_id = self.from_token_id.0;
        let from_amount = self.from_amount;

        let Some(TxResult::PoolSwap(PoolSwapResult { pool_id, .. })) =
            services.result.get(&txid)?
        else {
            return Err("Missing swap result".into());
        };

        services
            .pool
            .by_id
            .delete(&(pool_id, ctx.block.height, ctx.tx_idx))?;
        tx_result::invalidate(services, &txid)?;

        invalidate_swap_aggregated(services, pool_id, from_token_id, from_amount)?;

        Ok(())
    }
}

impl Index for CompositeSwap {
    fn index(self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        trace!("[CompositeSwap] Indexing {self:?}...");
        let txid = ctx.tx.txid;
        let from_token_id = self.pool_swap.from_token_id.0;
        let from_amount = self.pool_swap.from_amount;
        let to_token_id = self.pool_swap.to_token_id.0;

        let (to_amount, pool_id) = match services.result.get(&txid)? {
            Some(TxResult::PoolSwap(PoolSwapResult { to_amount, pool_id })) => {
                (Some(to_amount), Some(pool_id))
            }
            _ => {
                let poolpairs = services.pool_pair_cache.get();

                let pool_id = poolpairs
                    .into_iter()
                    .find(|pp| {
                        (pp.id_token_a == self.pool_swap.from_token_id.0 as u32
                            && pp.id_token_b == self.pool_swap.to_token_id.0 as u32)
                            || (pp.id_token_a == self.pool_swap.to_token_id.0 as u32
                                && pp.id_token_b == self.pool_swap.from_token_id.0 as u32)
                    })
                    .map(|pp| pp.id);

                (None, pool_id)
            }
        };

        let from = self.pool_swap.from_script;
        let to = self.pool_swap.to_script;
        let pools = self.pools.as_ref();

        let pool_ids = if pools.is_empty() {
            // the pool_id from finals wap is the only swap while pools is empty
            let pool_id = pool_id.ok_or(Error::NotFound {
                kind: NotFoundKind::PoolPair,
            })?;
            Vec::from([pool_id])
        } else {
            pools.iter().map(|pool| pool.id.0 as u32).collect()
        };

        for pool_id in pool_ids {
            let swap = model::PoolSwap {
                txid,
                txno: ctx.tx_idx,
                from_amount: self.pool_swap.from_amount,
                from_token_id,
                to_token_id,
                to_amount,
                pool_id,
                from: from.clone(),
                to: to.clone(),
                block: ctx.block.clone(),
            };
            services
                .pool
                .by_id
                .put(&(pool_id, ctx.block.height, ctx.tx_idx), &swap)?;

            index_swap_aggregated(services, pool_id, from_token_id, from_amount)?;
        }

        Ok(())
    }

    fn invalidate(&self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        trace!("[ComposoteSwap] Invalidating...");
        let from_token_id = self.pool_swap.from_token_id.0;
        let from_amount = self.pool_swap.from_amount;
        for pool in self.pools.iter().rev() {
            let pool_id = pool.id.0 as u32;
            services
                .pool
                .by_id
                .delete(&(pool_id, ctx.block.height, ctx.tx_idx))?;

            invalidate_swap_aggregated(services, pool_id, from_token_id, from_amount)?;
        }
        tx_result::invalidate(services, &ctx.tx.txid)
    }
}

#[derive(Default)]
pub struct PoolPairCache {
    cache: RwLock<Option<Vec<PoolPairCreationHeight>>>,
}

impl PoolPairCache {
    pub fn new() -> Self {
        Self {
            cache: RwLock::new(None),
        }
    }

    pub fn get(&self) -> Vec<PoolPairCreationHeight> {
        {
            let guard = self.cache.read();
            if let Some(poolpairs) = guard.as_ref() {
                return poolpairs.clone();
            }
        }

        let poolpairs = ain_cpp_imports::get_pool_pairs();

        let mut guard = self.cache.write();
        *guard = Some(poolpairs.clone());

        poolpairs
    }

    pub fn invalidate(&self) {
        let mut guard = self.cache.write();
        *guard = None;
    }
}

#[cfg(test)]
mod tests {
    use ain_dftx::{
        common::{CompactVec, VarInt},
        pool::{CompositeSwap, MaxPrice, PoolId, PoolSwap},
        COIN,
    };
    use bitcoin::ScriptBuf;

    use super::{
        create_new_bucket, index_swap_aggregated, invalidate_swap_aggregated, PoolPairCache,
        AGGREGATED_INTERVALS,
    };
    use crate::{
        indexer::{
            test_helpers::{make_block_ctx, make_coinbase_vin, make_ctx, make_tx, TestServices},
            Index,
        },
        model::{self, PoolSwapResult, TxResult},
        storage::RepositoryOps,
    };

    fn make_pool_swap(from_token: u64, to_token: u64, amount: i64) -> PoolSwap {
        let max_price: MaxPrice = ain_dftx::deserialize(&[0u8; 16]).unwrap();
        PoolSwap {
            from_script: ScriptBuf::from_bytes(vec![0x00, 0x14, 1]),
            from_token_id: VarInt(from_token),
            from_amount: amount,
            to_script: ScriptBuf::from_bytes(vec![0x00, 0x14, 2]),
            to_token_id: VarInt(to_token),
            max_price,
        }
    }

    #[test]
    fn test_pool_swap_aggregation_and_invalidation() {
        let env = TestServices::new("poolswap");
        let block = make_block_ctx(500, 5, 1_700_000_000);

        // Create aggregated buckets for pool_id=7 across both intervals
        for interval in AGGREGATED_INTERVALS {
            let bucket = block.median_time - (block.median_time % interval as i64);
            create_new_bucket(&env.services.pool_swap_aggregated, bucket, 7, interval, &block)
                .unwrap();
        }

        // Index swap aggregated twice (2 + 1 = 3 DFI)
        index_swap_aggregated(&env.services, 7, 0, 2 * COIN).unwrap();
        index_swap_aggregated(&env.services, 7, 0, COIN).unwrap();
        for interval in AGGREGATED_INTERVALS {
            let agg = env
                .services
                .pool_swap_aggregated
                .by_id
                .get(&(7, interval, block.hash))
                .unwrap()
                .unwrap();
            assert_eq!(agg.aggregated.amounts.get(&0).unwrap(), "3.00000000");
        }

        // Seed pool swap + TxResult::PoolSwap and invalidate PoolSwap (subtracts 2 DFI)
        let tx = make_tx(1, vec![make_coinbase_vin()], vec![]);
        let ctx = make_ctx(block.clone(), tx.clone(), 0);
        let swap = make_pool_swap(0, 1, 2 * COIN);
        env.services
            .pool
            .by_id
            .put(
                &(7, 500, 0),
                &model::PoolSwap {
                    txid: tx.txid,
                    txno: 0,
                    from_amount: 2 * COIN,
                    from_token_id: 0,
                    to_token_id: 1,
                    to_amount: Some(5 * COIN),
                    pool_id: 7,
                    from: swap.from_script.clone(),
                    to: swap.to_script.clone(),
                    block: block.clone(),
                },
            )
            .unwrap();
        env.services
            .result
            .put(
                &tx.txid,
                &TxResult::PoolSwap(PoolSwapResult {
                    to_amount: 5 * COIN,
                    pool_id: 7,
                }),
            )
            .unwrap();

        swap.invalidate(&env.services, &ctx).unwrap();
        assert!(env.services.pool.by_id.get(&(7, 500, 0)).unwrap().is_none());
        assert!(env.services.result.get(&tx.txid).unwrap().is_none());
        for interval in AGGREGATED_INTERVALS {
            let agg = env
                .services
                .pool_swap_aggregated
                .by_id
                .get(&(7, interval, block.hash))
                .unwrap()
                .unwrap();
            assert_eq!(agg.aggregated.amounts.get(&0).unwrap(), "1.00000000");
        }

        // Invalidate again without TxResult returns error
        assert!(swap.invalidate(&env.services, &ctx).is_err());

        // CompositeSwap::invalidate across multiple pools
        for interval in AGGREGATED_INTERVALS {
            let bucket = block.median_time - (block.median_time % interval as i64);
            create_new_bucket(&env.services.pool_swap_aggregated, bucket, 8, interval, &block)
                .unwrap();
        }
        index_swap_aggregated(&env.services, 8, 0, COIN).unwrap();
        let tx2 = make_tx(2, vec![make_coinbase_vin()], vec![]);
        let ctx2 = make_ctx(block.clone(), tx2.clone(), 1);
        for pool_id in [7u32, 8u32] {
            env.services
                .pool
                .by_id
                .put(
                    &(pool_id, 500, 1),
                    &model::PoolSwap {
                        txid: tx2.txid,
                        txno: 1,
                        from_amount: COIN,
                        from_token_id: 0,
                        to_token_id: 2,
                        to_amount: None,
                        pool_id,
                        from: swap.from_script.clone(),
                        to: swap.to_script.clone(),
                        block: block.clone(),
                    },
                )
                .unwrap();
        }
        let comp = CompositeSwap {
            pool_swap: make_pool_swap(0, 2, COIN),
            pools: CompactVec::from(vec![PoolId { id: VarInt(7) }, PoolId { id: VarInt(8) }]),
        };
        comp.invalidate(&env.services, &ctx2).unwrap();
        assert!(env.services.pool.by_id.get(&(7, 500, 1)).unwrap().is_none());
        assert!(env.services.pool.by_id.get(&(8, 500, 1)).unwrap().is_none());
        for pool_id in [7u32, 8u32] {
            for interval in AGGREGATED_INTERVALS {
                let agg = env
                    .services
                    .pool_swap_aggregated
                    .by_id
                    .get(&(pool_id, interval, block.hash))
                    .unwrap()
                    .unwrap();
                assert_eq!(agg.aggregated.amounts.get(&0).unwrap(), "0.00000000");
            }
        }

        // No-op when no bucket exists
        index_swap_aggregated(&env.services, 999, 0, COIN).unwrap();
        invalidate_swap_aggregated(&env.services, 999, 0, COIN).unwrap();

        // PoolPairCache::invalidate clears cache
        let cache = PoolPairCache::new();
        *cache.cache.write() = Some(vec![]);
        cache.invalidate();
        assert!(cache.cache.read().is_none());
    }
}
