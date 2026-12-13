use std::{sync::Arc, time::Instant};

use defichain_rpc::json::blockchain::Vin;
use log::trace;
use rust_decimal::{
    prelude::{FromPrimitive, Zero},
    Decimal,
};
use snafu::OptionExt;

use super::{helper::check_if_evm_tx, Context};
use crate::{
    error::DecimalConversionSnafu,
    indexer::{log_elapsed, Result},
    model::{
        Transaction as TransactionMapper, TransactionVin, TransactionVinType, TransactionVout,
        TransactionVoutScript,
    },
    storage::RepositoryOps,
    Services,
};

pub fn index_transaction(services: &Arc<Services>, ctx: &Context) -> Result<()> {
    trace!("[index_transaction] Indexing...");
    let start = Instant::now();

    let idx = ctx.tx_idx;
    let is_evm = check_if_evm_tx(&ctx.tx);

    let txid = ctx.tx.txid;
    let vin_count = ctx.tx.vin.len();
    let vout_count = ctx.tx.vout.len();

    let mut total_vout_value = Decimal::zero();
    let mut vouts = Vec::with_capacity(vout_count);

    // Index transaction vout
    let start_vout = Instant::now();
    for vout in ctx.tx.vout.clone() {
        let tx_vout = TransactionVout {
            vout: vout.n,
            txid,
            n: vout.n,
            value: vout.value,
            token_id: Some(0),
            script: TransactionVoutScript {
                hex: vout.script_pub_key.hex,
                r#type: vout.script_pub_key.r#type,
            },
        };
        services
            .transaction
            .vout_by_id
            .put(&(txid, vout.n), &tx_vout)?;

        total_vout_value += Decimal::from_f64(vout.value).context(DecimalConversionSnafu)?;
        vouts.push(tx_vout);
    }
    log_elapsed(start_vout, "Indexed vouts");

    // Indexing transaction vin
    let start_vin = Instant::now();
    for vin in ctx.tx.vin.clone() {
        if is_evm {
            continue;
        }

        let vin = TransactionVin::from_vin_and_txid(vin, txid, &vouts);

        match &vin.r#type {
            TransactionVinType::Coinbase(_) => {
                let vin_id = format!("{}00", ctx.tx.txid);
                services.transaction.vin_by_id.put(&vin_id, &vin)?;
            }
            TransactionVinType::Standard((txid, vout)) => {
                let vin_id = format!("{}{}{:x}", ctx.tx.txid, txid, vout);
                services.transaction.vin_by_id.put(&vin_id, &vin)?;
            }
        }
    }

    let order = idx;

    let tx = TransactionMapper {
        id: txid,
        txid,
        order,
        hash: ctx.tx.hash.clone(),
        block: ctx.block.clone(),
        version: ctx.tx.version,
        size: ctx.tx.size,
        v_size: ctx.tx.vsize,
        weight: ctx.tx.weight,
        total_vout_value,
        lock_time: ctx.tx.locktime,
        vin_count,
        vout_count,
    };
    log_elapsed(start_vin, "Indexed vins");

    // Index transaction
    services.transaction.by_id.put(&txid, &tx)?;
    services
        .transaction
        .by_block_hash
        .put(&(ctx.block.hash, order), &txid)?;

    log_elapsed(start, format!("Indexed transaction {:x}", txid));
    Ok(())
}

pub fn invalidate_transaction(services: &Arc<Services>, ctx: &Context) -> Result<()> {
    services
        .transaction
        .by_block_hash
        .delete(&(ctx.block.hash, ctx.tx_idx))?;
    services.transaction.by_id.delete(&ctx.tx.txid)?;

    let is_evm = check_if_evm_tx(&ctx.tx);
    for vin in ctx.tx.vin.clone().into_iter().rev() {
        if is_evm {
            continue;
        }
        match vin {
            Vin::Coinbase(_) => {
                let vin_id = format!("{}00", ctx.tx.txid);
                services.transaction.vin_by_id.delete(&vin_id)?
            }
            Vin::Standard(vin) => {
                let vin_id = format!("{}{}{:x}", ctx.tx.txid, vin.txid, vin.vout);
                services.transaction.vin_by_id.delete(&vin_id)?
            }
        }
    }

    for vout in ctx.tx.vout.clone().into_iter().rev() {
        services
            .transaction
            .vout_by_id
            .delete(&(ctx.tx.txid, vout.n))?
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use bitcoin::{hashes::Hash, Txid};
    use defichain_rpc::json::blockchain::{ScriptPubKey, Vout};
    use rust_decimal_macros::dec;
    use serde_json::json;

    use super::{index_transaction, invalidate_transaction};
    use crate::{
        indexer::test_helpers::{
            make_block_ctx, make_coinbase_vin, make_ctx, make_standard_vin, make_tx, make_vout,
            TestServices,
        },
        storage::RepositoryOps,
    };

    #[test]
    fn test_index_and_invalidate_coinbase_and_standard_transactions() {
        let env = TestServices::new("tx");
        let block = make_block_ctx(50, 3, 1_700_000_000);

        // Coinbase tx
        let cb_tx = make_tx(
            1,
            vec![make_coinbase_vin()],
            vec![make_vout(0, 12.5, "0014aa", "witness_v0_keyhash", None)],
        );
        let cb_ctx = make_ctx(block.clone(), cb_tx.clone(), 0);
        index_transaction(&env.services, &cb_ctx).unwrap();

        let stored = env.services.transaction.by_id.get(&cb_tx.txid).unwrap().unwrap();
        assert_eq!(stored.total_vout_value, dec!(12.5));
        assert_eq!(stored.vin_count, 1);
        assert_eq!(stored.vout_count, 1);
        assert_eq!(
            env.services
                .transaction
                .by_block_hash
                .get(&(block.hash, 0))
                .unwrap(),
            Some(cb_tx.txid)
        );
        assert!(env
            .services
            .transaction
            .vin_by_id
            .get(&format!("{}00", cb_tx.txid))
            .unwrap()
            .is_some());
        assert!(env
            .services
            .transaction
            .vout_by_id
            .get(&(cb_tx.txid, 0))
            .unwrap()
            .is_some());

        // Standard tx spending cb_tx
        let std_tx = make_tx(
            2,
            vec![make_standard_vin(cb_tx.txid, 0)],
            vec![
                make_vout(0, 7.25, "0014bb", "witness_v0_keyhash", None),
                make_vout(1, 5.0, "0014cc", "witness_v0_keyhash", None),
            ],
        );
        let std_ctx = make_ctx(block.clone(), std_tx.clone(), 1);
        index_transaction(&env.services, &std_ctx).unwrap();

        let stored_std = env.services.transaction.by_id.get(&std_tx.txid).unwrap().unwrap();
        assert_eq!(stored_std.total_vout_value, dec!(12.25));
        let std_vin_id = format!("{}{}{:x}", std_tx.txid, cb_tx.txid, 0usize);
        assert!(env
            .services
            .transaction
            .vin_by_id
            .get(&std_vin_id)
            .unwrap()
            .is_some());

        // Invalidate both
        invalidate_transaction(&env.services, &std_ctx).unwrap();
        assert!(env.services.transaction.by_id.get(&std_tx.txid).unwrap().is_none());
        assert!(env.services.transaction.vin_by_id.get(&std_vin_id).unwrap().is_none());
        assert!(env
            .services
            .transaction
            .vout_by_id
            .get(&(std_tx.txid, 1))
            .unwrap()
            .is_none());

        invalidate_transaction(&env.services, &cb_ctx).unwrap();
        assert!(env.services.transaction.by_id.get(&cb_tx.txid).unwrap().is_none());
        assert!(env
            .services
            .transaction
            .vin_by_id
            .get(&format!("{}00", cb_tx.txid))
            .unwrap()
            .is_none());
    }

    #[test]
    fn test_index_and_invalidate_evm_transaction_skips_vins() {
        let env = TestServices::new("tx-evm");
        let block = make_block_ctx(51, 4, 1_700_000_030);
        let evm_spk: ScriptPubKey = serde_json::from_value(json!({
            "asm": "OP_RETURN 4466547839deadbeef",
            "hex": "6a04deadbeef",
            "type": "nulldata"
        }))
        .unwrap();
        let evm_tx = make_tx(
            5,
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
        let ctx = make_ctx(block, evm_tx.clone(), 0);

        index_transaction(&env.services, &ctx).unwrap();
        assert!(env.services.transaction.by_id.get(&evm_tx.txid).unwrap().is_some());
        assert!(env
            .services
            .transaction
            .vin_by_id
            .get(&format!("{}00", evm_tx.txid))
            .unwrap()
            .is_none());

        invalidate_transaction(&env.services, &ctx).unwrap();
        assert!(env.services.transaction.by_id.get(&evm_tx.txid).unwrap().is_none());
    }
}
