mod auction;
pub mod loan_token;
mod masternode;
pub mod oracle;
pub mod poolswap;
pub mod transaction;
pub mod tx_result;

pub mod helper;

use std::{
    collections::{BTreeMap, HashSet},
    sync::Arc,
    time::Instant,
};

use ain_dftx::{deserialize, is_skipped_tx, DfTx, Stack};
use defichain_rpc::json::blockchain::{Block, Transaction, Vin, VinStandard, Vout};
use helper::check_if_evm_tx;
use loan_token::{index_active_price, invalidate_active_price};
use log::trace;
pub use poolswap::PoolSwapAggregatedInterval;
use poolswap::{index_pool_swap_aggregated, invalidate_pool_swap_aggregated};

use crate::{
    error::{Error, IndexAction},
    hex_encoder::as_sha256,
    index_transaction, invalidate_transaction,
    model::{
        Block as BlockMapper, BlockContext, ScriptActivity, ScriptActivityScript,
        ScriptActivityType, ScriptActivityTypeHex, ScriptActivityVin, ScriptActivityVout,
        ScriptAggregation, ScriptAggregationAmount, ScriptAggregationScript,
        ScriptAggregationStatistic, ScriptUnspent, ScriptUnspentScript, ScriptUnspentVout,
        TransactionVout, TransactionVoutScript,
    },
    storage::{RepositoryOps, SortOrder},
    Result, Services,
};

pub trait Index {
    fn index(self, services: &Arc<Services>, ctx: &Context) -> Result<()>;

    fn invalidate(&self, services: &Arc<Services>, ctx: &Context) -> Result<()>;
}

#[derive(Debug)]
pub struct Context {
    block: BlockContext,
    tx: Transaction,
    tx_idx: usize,
}

fn log_elapsed<S: AsRef<str> + std::fmt::Display>(previous: Instant, msg: S) {
    let now = Instant::now();
    trace!("{} in {} ms", msg, now.duration_since(previous).as_millis());
}

fn get_vin_standard(vin: &Vin) -> Option<VinStandard> {
    match vin {
        Vin::Coinbase(_vin) => None,
        Vin::Standard(vin) => Some(vin.clone()),
    }
}

fn find_tx_vout(
    services: &Arc<Services>,
    vin: &VinStandard,
    txs: &[Transaction],
) -> Result<Option<TransactionVout>> {
    let tx = txs.iter().find(|tx| tx.txid == vin.txid);

    if let Some(tx) = tx {
        let vout = tx.vout.iter().find(|vout| vout.n == vin.vout);

        if let Some(vout) = vout {
            let tx_vout = TransactionVout {
                vout: vin.vout,
                txid: tx.txid,
                n: vout.n,
                value: vout.value,
                token_id: vout.token_id,
                script: TransactionVoutScript {
                    r#type: vout.script_pub_key.r#type.clone(),
                    hex: vout.script_pub_key.hex.clone(),
                },
            };
            return Ok(Some(tx_vout));
        }
    }
    services.transaction.vout_by_id.get(&(vin.txid, vin.vout))
}

fn index_script_activity_vin(
    services: &Arc<Services>,
    vin: &VinStandard,
    vout: &TransactionVout,
    ctx: &Context,
) -> Result<()> {
    let tx = &ctx.tx;
    let block = &ctx.block;

    let hid = as_sha256(&vout.script.hex); // as key
    let script_activity = ScriptActivity {
        hid,
        r#type: ScriptActivityType::Vin,
        type_hex: ScriptActivityTypeHex::Vin,
        txid: tx.txid,
        block: BlockContext {
            hash: block.hash,
            height: block.height,
            time: block.time,
            median_time: block.median_time,
        },
        script: ScriptActivityScript {
            r#type: vout.script.r#type.clone(),
            hex: vout.script.hex.clone(),
        },
        vin: Some(ScriptActivityVin {
            txid: vin.txid,
            n: vin.vout,
        }),
        vout: None,
        value: vout.value,
        token_id: vout.token_id,
    };
    let id = (
        hid,
        block.height.to_be_bytes(),
        ScriptActivityTypeHex::Vin,
        vin.txid,
        vin.vout.to_be_bytes(),
    );
    services.script_activity.by_id.put(&id, &script_activity)?;

    Ok(())
}

fn index_script_aggregation_vin(
    vout: &TransactionVout,
    block: &BlockContext,
    record: &mut BTreeMap<[u8; 32], ScriptAggregation>,
) {
    let hid = as_sha256(&vout.script.hex);
    let entry = record.entry(hid).or_insert_with(|| ScriptAggregation {
        hid,
        block: block.clone(),
        script: ScriptAggregationScript {
            r#type: vout.script.r#type.clone(),
            hex: vout.script.hex.clone(),
        },
        statistic: ScriptAggregationStatistic::default(),
        amount: ScriptAggregationAmount::default(),
    });
    entry.statistic.tx_out_count += 1;
    entry.amount.tx_out += vout.value;
}

fn index_script_unspent_vin(
    services: &Arc<Services>,
    vin: &VinStandard,
    ctx: &Context,
) -> Result<()> {
    let key = (
        ctx.block.height.to_be_bytes(),
        vin.txid,
        vin.vout.to_be_bytes(),
    );
    let id = services.script_unspent.by_key.get(&key)?;
    if let Some(id) = id {
        services.script_unspent.by_id.delete(&id)?;
        services.script_unspent.by_key.delete(&key)?;
    }
    Ok(())
}

fn index_script_activity_vout(services: &Arc<Services>, vout: &Vout, ctx: &Context) -> Result<()> {
    let tx = &ctx.tx;
    let block = &ctx.block;

    let hid = as_sha256(&vout.script_pub_key.hex);
    let script_activity = ScriptActivity {
        hid,
        r#type: ScriptActivityType::Vout,
        type_hex: ScriptActivityTypeHex::Vout,
        txid: tx.txid,
        block: BlockContext {
            hash: block.hash,
            height: block.height,
            time: block.time,
            median_time: block.median_time,
        },
        script: ScriptActivityScript {
            r#type: vout.script_pub_key.r#type.clone(),
            hex: vout.script_pub_key.hex.clone(),
        },
        vin: None,
        vout: Some(ScriptActivityVout {
            txid: tx.txid,
            n: vout.n,
        }),
        value: vout.value,
        token_id: vout.token_id,
    };
    let id = (
        hid,
        block.height.to_be_bytes(),
        ScriptActivityTypeHex::Vout,
        tx.txid,
        vout.n.to_be_bytes(),
    );
    services.script_activity.by_id.put(&id, &script_activity)?;
    Ok(())
}

fn index_script_aggregation_vout(
    vout: &Vout,
    block: &BlockContext,
    record: &mut BTreeMap<[u8; 32], ScriptAggregation>,
) {
    let hid = as_sha256(&vout.script_pub_key.hex);

    let entry = record.entry(hid).or_insert_with(|| ScriptAggregation {
        hid,
        block: block.clone(),
        script: ScriptAggregationScript {
            r#type: vout.script_pub_key.r#type.clone(),
            hex: vout.script_pub_key.hex.clone(),
        },
        statistic: ScriptAggregationStatistic::default(),
        amount: ScriptAggregationAmount::default(),
    });
    entry.statistic.tx_in_count += 1;
    entry.amount.tx_in += vout.value;
}

fn index_script_unspent_vout(services: &Arc<Services>, vout: &Vout, ctx: &Context) -> Result<()> {
    let tx = &ctx.tx;
    let block = &ctx.block;

    let hid = as_sha256(&vout.script_pub_key.hex);
    let script_unspent = ScriptUnspent {
        id: (tx.txid, vout.n.to_be_bytes()),
        hid,
        block: BlockContext {
            hash: block.hash,
            height: block.height,
            median_time: block.median_time,
            time: block.time,
        },
        script: ScriptUnspentScript {
            r#type: vout.script_pub_key.r#type.clone(),
            hex: vout.script_pub_key.hex.clone(),
        },
        vout: ScriptUnspentVout {
            txid: tx.txid,
            n: vout.n,
            value: vout.value,
            token_id: vout.token_id,
        },
    };

    let id = (
        hid,
        block.height.to_be_bytes(),
        tx.txid,
        vout.n.to_be_bytes(),
    );
    let key = (block.height.to_be_bytes(), tx.txid, vout.n.to_be_bytes());
    services.script_unspent.by_key.put(&key, &id)?;
    services.script_unspent.by_id.put(&id, &script_unspent)?;
    Ok(())
}

fn index_script(services: &Arc<Services>, ctx: &Context, txs: &[Transaction]) -> Result<()> {
    trace!("[index_transaction] Indexing...");
    let start = Instant::now();

    let is_evm_tx = check_if_evm_tx(&ctx.tx);

    let mut record = BTreeMap::new();

    for vin in &ctx.tx.vin {
        if is_evm_tx {
            continue;
        }

        let Some(vin) = get_vin_standard(vin) else {
            continue;
        };

        index_script_unspent_vin(services, &vin, ctx)?;

        let Some(vout) = find_tx_vout(services, &vin, txs)? else {
            if is_skipped_tx(&vin.txid) {
                continue;
            };

            return Err(Error::NotFoundIndex {
                action: IndexAction::Index,
                r#type: "index_script TransactionVout".to_string(),
                id: format!("{}-{}", vin.txid, vin.vout),
            });
        };

        index_script_activity_vin(services, &vin, &vout, ctx)?;

        // part of index_script_aggregation
        index_script_aggregation_vin(&vout, &ctx.block, &mut record);
    }

    for vout in &ctx.tx.vout {
        index_script_unspent_vout(services, vout, ctx)?;

        if vout.script_pub_key.hex.starts_with(&[0x6a]) {
            continue;
        }

        index_script_activity_vout(services, vout, ctx)?;

        // part of index_script_aggregation
        index_script_aggregation_vout(vout, &ctx.block, &mut record);
    }

    // index_script_aggregation
    for (_, mut aggregation) in record {
        let repo = &services.script_aggregation;
        let latest = repo
            .by_id
            .list(Some((aggregation.hid, [0xffu8; 4])), SortOrder::Descending)?
            .take_while(|item| match item {
                Ok(((hid, _), _)) => &aggregation.hid == hid,
                _ => true,
            })
            .next()
            .transpose()?
            .map(|item| {
                let (_, v) = item;
                v
            });

        if let Some(latest) = latest {
            aggregation.statistic.tx_in_count += latest.statistic.tx_in_count;
            aggregation.statistic.tx_out_count += latest.statistic.tx_out_count;

            aggregation.amount.tx_in += latest.amount.tx_in;
            aggregation.amount.tx_out += latest.amount.tx_out;
        }

        aggregation.statistic.tx_count =
            aggregation.statistic.tx_in_count + aggregation.statistic.tx_out_count;
        aggregation.amount.unspent = aggregation.amount.tx_in - aggregation.amount.tx_out;

        repo.by_id.put(
            &(aggregation.hid, ctx.block.height.to_be_bytes()),
            &aggregation,
        )?;
    }

    log_elapsed(start, format!("Indexed script {:x}", ctx.tx.txid));
    Ok(())
}

fn invalidate_script(services: &Arc<Services>, ctx: &Context, txs: &[Transaction]) -> Result<()> {
    let tx = &ctx.tx;
    let block = &ctx.block;

    let is_evm_tx = check_if_evm_tx(tx);

    let mut hid_set = HashSet::new();

    for vin in tx.vin.iter().rev() {
        if is_evm_tx {
            continue;
        }

        let Some(vin) = get_vin_standard(vin) else {
            continue;
        };

        invalidate_script_unspent_vin(services, &ctx.tx, &vin)?;

        let Some(vout) = find_tx_vout(services, &vin, txs)? else {
            if is_skipped_tx(&vin.txid) {
                continue;
            };

            return Err(Error::NotFoundIndex {
                action: IndexAction::Invalidate,
                r#type: "invalidate_script TransactionVout".to_string(),
                id: format!("{}-{}", vin.txid, vin.vout),
            });
        };

        invalidate_script_activity_vin(services, ctx.block.height, &vin, &vout)?;

        hid_set.insert(as_sha256(&vout.script.hex)); // part of invalidate_script_aggregation
    }

    for vout in tx.vout.iter().rev() {
        invalidate_script_unspent_vout(services, ctx, vout)?;

        if vout.script_pub_key.hex.starts_with(&[0x6a]) {
            continue;
        }

        invalidate_script_activity_vout(services, ctx, vout)?;

        hid_set.insert(as_sha256(&vout.script_pub_key.hex)); // part of invalidate_script_aggregation
    }

    // invalidate_script_aggregation
    for hid in hid_set.into_iter() {
        services
            .script_aggregation
            .by_id
            .delete(&(hid, block.height.to_be_bytes()))?
    }

    Ok(())
}

fn invalidate_script_unspent_vin(
    services: &Arc<Services>,
    tx: &Transaction,
    vin: &VinStandard,
) -> Result<()> {
    let Some(transaction) = services.transaction.by_id.get(&vin.txid)? else {
        return Err(Error::NotFoundIndex {
            action: IndexAction::Invalidate,
            r#type: "invalidate_script_unspent_vin Transaction".to_string(),
            id: vin.txid.to_string(),
        });
    };

    let Some(vout) = services.transaction.vout_by_id.get(&(vin.txid, vin.vout))? else {
        return Err(Error::NotFoundIndex {
            action: IndexAction::Invalidate,
            r#type: "invalidate_script_unspent_vin TransactionVout".to_string(),
            id: format!("{}{}", vin.txid, vin.vout),
        });
    };

    let hid = as_sha256(&vout.script.hex);

    let script_unspent = ScriptUnspent {
        id: (vout.txid, vout.n.to_be_bytes()),
        hid,
        block: BlockContext {
            hash: transaction.block.hash,
            height: transaction.block.height,
            median_time: transaction.block.median_time,
            time: transaction.block.time,
        },
        script: ScriptUnspentScript {
            r#type: vout.script.r#type,
            hex: vout.script.hex,
        },
        vout: ScriptUnspentVout {
            txid: tx.txid,
            n: vout.n,
            value: vout.value,
            token_id: vout.token_id,
        },
    };

    let id = (
        hid,
        transaction.block.height.to_be_bytes(),
        transaction.txid,
        vout.n.to_be_bytes(),
    );
    let key = (
        transaction.block.height.to_be_bytes(),
        transaction.txid,
        vout.n.to_be_bytes(),
    );

    services.script_unspent.by_key.put(&key, &id)?;
    services.script_unspent.by_id.put(&id, &script_unspent)?;

    Ok(())
}

fn invalidate_script_activity_vin(
    services: &Arc<Services>,
    height: u32,
    vin: &VinStandard,
    vout: &TransactionVout,
) -> Result<()> {
    let id = (
        as_sha256(&vout.script.hex),
        height.to_be_bytes(),
        ScriptActivityTypeHex::Vin,
        vin.txid,
        vin.vout.to_be_bytes(),
    );
    services.script_activity.by_id.delete(&id)?;

    Ok(())
}

fn invalidate_script_unspent_vout(
    services: &Arc<Services>,
    ctx: &Context,
    vout: &Vout,
) -> Result<()> {
    let hid = as_sha256(&vout.script_pub_key.hex);
    let id = (
        hid,
        ctx.block.height.to_be_bytes(),
        ctx.tx.txid,
        vout.n.to_be_bytes(),
    );
    let key = (
        ctx.block.height.to_be_bytes(),
        ctx.tx.txid,
        vout.n.to_be_bytes(),
    );
    services.script_unspent.by_id.delete(&id)?;
    services.script_unspent.by_key.delete(&key)?;

    Ok(())
}

fn invalidate_script_activity_vout(
    services: &Arc<Services>,
    ctx: &Context,
    vout: &Vout,
) -> Result<()> {
    let id = (
        as_sha256(&vout.script_pub_key.hex),
        ctx.block.height.to_be_bytes(),
        ScriptActivityTypeHex::Vout,
        ctx.tx.txid,
        vout.n.to_be_bytes(),
    );
    services.script_activity.by_id.delete(&id)?;
    Ok(())
}

pub fn get_block_height(services: &Arc<Services>) -> Result<u32> {
    Ok(services
        .block
        .by_height
        .get_highest()?
        .map_or(0, |block| block.height))
}

pub fn index_block_start(services: &Arc<Services>, block: &BlockContext) -> Result<()> {
    index_pool_swap_aggregated(services, block)
}

pub fn invalidate_block_start(services: &Arc<Services>, block: &BlockContext) -> Result<()> {
    invalidate_pool_swap_aggregated(services, block)
}

pub fn index_block_end(services: &Arc<Services>, block: &BlockContext) -> Result<()> {
    index_active_price(services, block)
}

pub fn invalidate_block_end(services: &Arc<Services>, block: &BlockContext) -> Result<()> {
    invalidate_active_price(services, block)
}

pub fn index_block(services: &Arc<Services>, block: Block<Transaction>) -> Result<()> {
    trace!("[index_block] Indexing block...");
    let start = Instant::now();
    let block_hash = block.hash;
    let transaction_count = block.tx.len();
    let block_ctx = BlockContext {
        height: block.height,
        hash: block_hash,
        time: block.time,
        median_time: block.mediantime,
    };

    let mut dftxs = Vec::new();

    for (tx_idx, tx) in block.tx.clone().into_iter().enumerate() {
        if is_skipped_tx(&tx.txid) {
            continue;
        }

        let ctx = Context {
            block: block_ctx.clone(),
            tx,
            tx_idx,
        };

        index_script(services, &ctx, &block.tx)?;

        index_transaction(services, &ctx)?;

        let bytes = &ctx.tx.vout[0].script_pub_key.hex;
        if bytes.len() <= 6 || bytes[0] != 0x6a || bytes[1] > 0x4e {
            continue;
        }

        let offset = 1 + match bytes[1] {
            0x4c => 2,
            0x4d => 3,
            0x4e => 4,
            _ => 1,
        };
        let raw_tx = &bytes[offset..];
        match deserialize::<Stack>(raw_tx) {
            Err(bitcoin::consensus::encode::Error::ParseFailed("Invalid marker")) => (),
            Err(e) => return Err(e.into()),
            Ok(Stack { dftx, .. }) => dftxs.push((dftx, ctx)),
        }
    }

    index_block_start(services, &block_ctx)?;

    // index_dftx
    for (dftx, ctx) in &dftxs {
        let start = Instant::now();

        match dftx.clone() {
            DfTx::CreateMasternode(data) => data.index(services, ctx)?,
            DfTx::UpdateMasternode(data) => data.index(services, ctx)?,
            DfTx::ResignMasternode(data) => data.index(services, ctx)?,
            DfTx::AppointOracle(data) => data.index(services, ctx)?,
            DfTx::RemoveOracle(data) => data.index(services, ctx)?,
            DfTx::UpdateOracle(data) => data.index(services, ctx)?,
            DfTx::SetOracleData(data) => data.index(services, ctx)?,
            DfTx::PoolSwap(data) => data.index(services, ctx)?,
            DfTx::SetLoanToken(data) => data.index(services, ctx)?,
            DfTx::CompositeSwap(data) => data.index(services, ctx)?,
            DfTx::PlaceAuctionBid(data) => data.index(services, ctx)?,
            DfTx::CreatePoolPair(_) => services.pool_pair_cache.invalidate(),
            _ => (),
        }
        log_elapsed(start, "Indexed dftx");
    }

    index_block_end(services, &block_ctx)?;

    let block_mapper = BlockMapper {
        hash: block_hash,
        id: block_hash,
        previous_hash: block.previousblockhash,
        height: block.height,
        version: block.version,
        time: block.time,
        median_time: block.mediantime,
        transaction_count,
        difficulty: block.difficulty,
        masternode: block.masternode,
        minter: block.minter,
        minter_block_count: block.minted_blocks,
        stake_modifier: block.stake_modifier.clone(),
        merkleroot: block.merkleroot,
        size: block.size,
        size_stripped: block.strippedsize,
        weight: block.weight,
    };

    // services.block.raw.put(&ctx.hash, &encoded_block)?; TODO
    services.block.by_id.put(&block_ctx.hash, &block_mapper)?;
    services
        .block
        .by_height
        .put(&block_ctx.height, &block_hash)?;

    log_elapsed(start, "Indexed block");

    Ok(())
}

pub fn invalidate_block(services: &Arc<Services>, block: Block<Transaction>) -> Result<()> {
    let block_ctx = BlockContext {
        height: block.height,
        hash: block.hash,
        time: block.time,
        median_time: block.mediantime,
    };

    let mut dftxs = Vec::new();

    for (tx_idx, tx) in block.tx.clone().into_iter().rev().enumerate() {
        if is_skipped_tx(&tx.txid) {
            continue;
        }
        let ctx = Context {
            block: block_ctx.clone(),
            tx,
            tx_idx,
        };

        invalidate_script(services, &ctx, &block.tx)?;

        invalidate_transaction(services, &ctx)?;

        let bytes = &ctx.tx.vout[0].script_pub_key.hex;
        if bytes.len() <= 6 || bytes[0] != 0x6a || bytes[1] > 0x4e {
            continue;
        }

        let offset = 1 + match bytes[1] {
            0x4c => 2,
            0x4d => 3,
            0x4e => 4,
            _ => 1,
        };
        let raw_tx = &bytes[offset..];
        match deserialize::<Stack>(raw_tx) {
            Err(bitcoin::consensus::encode::Error::ParseFailed("Invalid marker")) => {
                println!("Discarding invalid marker");
            }
            Err(e) => return Err(e.into()),
            Ok(Stack { dftx, .. }) => dftxs.push((dftx, ctx)),
        }
    }

    invalidate_block_end(services, &block_ctx)?;

    // invalidate_dftx
    for (dftx, ctx) in &dftxs {
        let start = Instant::now();
        match dftx {
            DfTx::CreateMasternode(data) => data.invalidate(services, ctx)?,
            DfTx::UpdateMasternode(data) => data.invalidate(services, ctx)?,
            DfTx::ResignMasternode(data) => data.invalidate(services, ctx)?,
            DfTx::AppointOracle(data) => data.invalidate(services, ctx)?,
            DfTx::RemoveOracle(data) => data.invalidate(services, ctx)?,
            DfTx::UpdateOracle(data) => data.invalidate(services, ctx)?,
            DfTx::SetOracleData(data) => data.invalidate(services, ctx)?,
            DfTx::PoolSwap(data) => data.invalidate(services, ctx)?,
            DfTx::SetLoanToken(data) => data.invalidate(services, ctx)?,
            DfTx::CompositeSwap(data) => data.invalidate(services, ctx)?,
            DfTx::PlaceAuctionBid(data) => data.invalidate(services, ctx)?,
            DfTx::CreatePoolPair(_) => services.pool_pair_cache.invalidate(),
            _ => (),
        }
        log_elapsed(start, "Invalidate dftx");
    }

    invalidate_block_start(services, &block_ctx)?;

    // invalidate_block
    services.block.by_height.delete(&block.height)?;
    services.block.by_id.delete(&block.hash)?;

    Ok(())
}

#[cfg(test)]
pub(crate) mod test_helpers {
    use std::{
        fs,
        path::PathBuf,
        sync::{
            atomic::{AtomicUsize, Ordering},
            Arc,
        },
    };

    use bitcoin::{hashes::Hash, BlockHash, Txid};
    use defichain_rpc::json::blockchain::{
        ScriptPubKey, ScriptSig, Transaction, Vin, VinCoinbase, VinStandard, Vout,
    };
    use serde_json::json;

    use super::Context;
    use crate::{model::BlockContext, storage::OceanStore, Services};

    static COUNTER: AtomicUsize = AtomicUsize::new(0);

    pub(crate) struct TestServices {
        dir: PathBuf,
        pub(crate) services: Arc<Services>,
    }

    impl TestServices {
        pub(crate) fn new(prefix: &str) -> Self {
            let id = COUNTER.fetch_add(1, Ordering::Relaxed);
            let dir = std::env::temp_dir().join(format!(
                "ain-ocean-indexer-{prefix}-{}-{id}",
                std::process::id()
            ));
            let _ = fs::remove_dir_all(&dir);
            fs::create_dir_all(&dir).unwrap();
            let store = Arc::new(OceanStore::new_for_test(&dir).unwrap());
            let services = Arc::new(Services::new(store));
            Self { dir, services }
        }
    }

    impl Drop for TestServices {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.dir);
        }
    }

    pub(crate) fn make_block_ctx(height: u32, hash_byte: u8, time: i64) -> BlockContext {
        BlockContext {
            hash: BlockHash::from_byte_array([hash_byte; 32]),
            height,
            time,
            median_time: time,
        }
    }

    pub(crate) fn make_script_sig() -> ScriptSig {
        serde_json::from_value(json!({ "asm": "", "hex": "00" })).unwrap()
    }

    pub(crate) fn make_vout(
        n: usize,
        value: f64,
        hex_str: &str,
        script_type: &str,
        addresses: Option<Vec<&str>>,
    ) -> Vout {
        let mut obj = json!({
            "asm": "",
            "hex": hex_str,
            "type": script_type,
        });
        if let Some(addrs) = addresses {
            obj["addresses"] = json!(addrs);
        }
        let script_pub_key: ScriptPubKey = serde_json::from_value(obj).unwrap();
        Vout {
            value,
            n,
            script_pub_key,
            token_id: Some(0),
        }
    }

    pub(crate) fn make_tx(txid_byte: u8, vin: Vec<Vin>, vout: Vec<Vout>) -> Transaction {
        let txid = Txid::from_byte_array([txid_byte; 32]);
        Transaction {
            txid,
            hash: txid.to_string(),
            version: 4,
            size: 150,
            vsize: 150,
            weight: 600,
            locktime: 0,
            vin,
            vout,
            hex: String::new(),
        }
    }

    pub(crate) fn make_coinbase_vin() -> Vin {
        Vin::Coinbase(VinCoinbase {
            coinbase: "010203".to_string(),
            sequence: 0,
        })
    }

    pub(crate) fn make_standard_vin(prev_txid: Txid, vout: usize) -> Vin {
        Vin::Standard(VinStandard {
            txid: prev_txid,
            vout,
            script_sig: make_script_sig(),
            txinwitness: None,
            sequence: 0,
        })
    }

    pub(crate) fn make_ctx(block: BlockContext, tx: Transaction, tx_idx: usize) -> Context {
        Context { block, tx, tx_idx }
    }
}

#[cfg(test)]
mod tests {
    use bitcoin::{hashes::Hash, BlockHash, Txid};
    use defichain_rpc::json::blockchain::{ScriptPubKey, VinStandard, Vout};
    use serde_json::json;

    use super::{
        find_tx_vout, get_block_height, get_vin_standard, index_script, invalidate_script,
        test_helpers::{
            make_block_ctx, make_coinbase_vin, make_ctx, make_script_sig, make_standard_vin,
            make_tx, make_vout, TestServices,
        },
    };
    use crate::{
        hex_encoder::as_sha256,
        index_transaction,
        model::{Block as BlockMapper, ScriptActivityTypeHex},
        storage::RepositoryOps,
    };

    #[test]
    fn test_get_vin_standard_and_get_block_height() {
        let env = TestServices::new("height");
        assert_eq!(get_block_height(&env.services).unwrap(), 0);

        let hash = BlockHash::from_byte_array([9u8; 32]);
        let blk = BlockMapper {
            hash,
            id: hash,
            previous_hash: None,
            height: 77,
            version: 1,
            time: 1000,
            median_time: 1000,
            transaction_count: 1,
            difficulty: 1.0,
            masternode: None,
            minter: None,
            minter_block_count: 0,
            stake_modifier: String::new(),
            merkleroot: String::new(),
            size: 100,
            size_stripped: 100,
            weight: 400,
        };
        env.services.block.by_id.put(&hash, &blk).unwrap();
        env.services.block.by_height.put(&77, &hash).unwrap();
        assert_eq!(get_block_height(&env.services).unwrap(), 77);

        assert!(get_vin_standard(&make_coinbase_vin()).is_none());
        let txid = Txid::from_byte_array([1u8; 32]);
        let std_vin = make_standard_vin(txid, 2);
        let parsed = get_vin_standard(&std_vin).unwrap();
        assert_eq!(parsed.txid, txid);
        assert_eq!(parsed.vout, 2);
    }

    #[test]
    fn test_index_and_invalidate_script_lifecycle() {
        let env = TestServices::new("script");
        let b1 = make_block_ctx(10, 1, 10_000);
        let b2 = make_block_ctx(11, 2, 10_030);

        // Block 1: coinbase tx creating a P2WPKH output + OP_RETURN output
        let tx1 = make_tx(
            1,
            vec![make_coinbase_vin()],
            vec![
                make_vout(0, 50.0, "0014aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "witness_v0_keyhash", None),
                make_vout(1, 0.0, "6a04deadbeef", "nulldata", None),
            ],
        );
        let ctx1 = make_ctx(b1.clone(), tx1.clone(), 0);
        index_script(&env.services, &ctx1, &[tx1.clone()]).unwrap();
        index_transaction(&env.services, &ctx1).unwrap();

        let hid = as_sha256(&tx1.vout[0].script_pub_key.hex);
        let agg1 = env
            .services
            .script_aggregation
            .by_id
            .get(&(hid, b1.height.to_be_bytes()))
            .unwrap()
            .unwrap();
        assert_eq!(agg1.statistic.tx_in_count, 1);
        assert_eq!(agg1.statistic.tx_out_count, 0);
        assert_eq!(agg1.statistic.tx_count, 1);
        assert!((agg1.amount.unspent - 50.0).abs() < 1e-9);

        // OP_RETURN output should NOT create script activity
        let op_ret_hid = as_sha256(&tx1.vout[1].script_pub_key.hex);
        assert!(env
            .services
            .script_activity
            .by_id
            .get(&(
                op_ret_hid,
                b1.height.to_be_bytes(),
                ScriptActivityTypeHex::Vout,
                tx1.txid,
                1usize.to_be_bytes()
            ))
            .unwrap()
            .is_none());

        // Block 2: spend tx1 vout 0 (found via DB) and create new output to same script
        let tx2 = make_tx(
            2,
            vec![make_standard_vin(tx1.txid, 0)],
            vec![make_vout(
                0,
                30.0,
                "0014aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                "witness_v0_keyhash",
                None,
            )],
        );
        let ctx2 = make_ctx(b2.clone(), tx2.clone(), 0);

        // find_tx_vout finds from in-block txs as well as DB
        let vin2 = VinStandard {
            txid: tx1.txid,
            vout: 0,
            script_sig: make_script_sig(),
            txinwitness: None,
            sequence: 0,
        };
        assert!(find_tx_vout(&env.services, &vin2, &[tx1.clone()])
            .unwrap()
            .is_some());
        assert!(find_tx_vout(&env.services, &vin2, &[]).unwrap().is_some());

        index_script(&env.services, &ctx2, &[tx2.clone()]).unwrap();
        index_transaction(&env.services, &ctx2).unwrap();

        let agg2 = env
            .services
            .script_aggregation
            .by_id
            .get(&(hid, b2.height.to_be_bytes()))
            .unwrap()
            .unwrap();
        assert_eq!(agg2.statistic.tx_in_count, 2);
        assert_eq!(agg2.statistic.tx_out_count, 1);
        assert_eq!(agg2.statistic.tx_count, 3);
        assert!((agg2.amount.unspent - 30.0).abs() < 1e-9);

        // Invalidate block 2 script: restores tx1 unspent & removes block 2 activity/aggregation
        invalidate_script(&env.services, &ctx2, &[tx2.clone()]).unwrap();
        assert!(env
            .services
            .script_aggregation
            .by_id
            .get(&(hid, b2.height.to_be_bytes()))
            .unwrap()
            .is_none());
        let restored_unspent_key = (b1.height.to_be_bytes(), tx1.txid, 0usize.to_be_bytes());
        assert!(env
            .services
            .script_unspent
            .by_key
            .get(&restored_unspent_key)
            .unwrap()
            .is_some());

        // Missing vout error on index_script
        let missing_tx = make_tx(
            3,
            vec![make_standard_vin(Txid::from_byte_array([99u8; 32]), 0)],
            vec![],
        );
        let missing_ctx = make_ctx(b2.clone(), missing_tx.clone(), 1);
        assert!(index_script(&env.services, &missing_ctx, &[missing_tx.clone()]).is_err());
        assert!(invalidate_script(&env.services, &missing_ctx, &[missing_tx]).is_err());

        // EVM tx skips vins on both index_script and invalidate_script
        let evm_spk: ScriptPubKey = serde_json::from_value(json!({
            "asm": "OP_RETURN 4466547839deadbeef",
            "hex": "6a04deadbeef",
            "type": "nulldata"
        }))
        .unwrap();
        let evm_tx = make_tx(
            4,
            vec![
                make_coinbase_vin(),
                make_standard_vin(Txid::all_zeros(), 0),
            ],
            vec![Vout {
                value: 0.0,
                n: 0,
                script_pub_key: evm_spk,
                token_id: Some(0),
            }],
        );
        let evm_ctx = make_ctx(b2, evm_tx.clone(), 2);
        index_script(&env.services, &evm_ctx, &[evm_tx.clone()]).unwrap();
        invalidate_script(&env.services, &evm_ctx, &[evm_tx]).unwrap();
    }
}
