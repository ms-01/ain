use std::sync::Arc;

use bitcoin::{hashes::Hash, Txid};

use crate::{model::TxResult, storage::RepositoryOps, Result, Services};

pub fn index(
    services: &Arc<Services>,
    tx_type: u8,
    tx_hash: [u8; 32],
    result_ptr: usize,
) -> Result<()> {
    let txid = Txid::from_byte_array(tx_hash);
    let result = TxResult::try_from((tx_type, result_ptr))?;
    services.result.put(&txid, &result)
}

pub fn invalidate(services: &Arc<Services>, txid: &Txid) -> Result<()> {
    services.result.delete(txid)
}

#[cfg(test)]
mod tests {
    use ain_dftx::custom_tx::CustomTxType;
    use bitcoin::{hashes::Hash, Txid};

    use super::{index, invalidate};
    use crate::{
        indexer::test_helpers::TestServices,
        model::{PoolSwapResult, TxResult},
        storage::RepositoryOps,
    };

    #[test]
    fn test_tx_result_index_and_invalidate() {
        let env = TestServices::new("tx-result");
        let tx_hash = [7u8; 32];
        let txid = Txid::from_byte_array(tx_hash);

        let swap_res = PoolSwapResult {
            to_amount: 500_000,
            pool_id: 12,
        };
        let ptr = &swap_res as *const PoolSwapResult as usize;
        index(&env.services, CustomTxType::PoolSwap as u8, tx_hash, ptr).unwrap();

        match env.services.result.get(&txid).unwrap().unwrap() {
            TxResult::PoolSwap(res) => {
                assert_eq!(res.to_amount, 500_000);
                assert_eq!(res.pool_id, 12);
            }
            _ => panic!("expected PoolSwap result"),
        }

        invalidate(&env.services, &txid).unwrap();
        assert!(env.services.result.get(&txid).unwrap().is_none());

        // Non-poolswap custom tx type stores TxResult::None
        index(
            &env.services,
            CustomTxType::CreateMasternode as u8,
            tx_hash,
            0,
        )
        .unwrap();
        assert!(matches!(
            env.services.result.get(&txid).unwrap().unwrap(),
            TxResult::None
        ));
    }

    #[test]
    fn test_tx_result_index_rejects_null_and_misaligned_pointers() {
        let env = TestServices::new("tx-result-invalid-ptr");
        let tx_hash = [9u8; 32];
        let txid = Txid::from_byte_array(tx_hash);

        assert!(index(&env.services, CustomTxType::PoolSwap as u8, tx_hash, 0).is_err());
        assert!(index(&env.services, CustomTxType::PoolSwapV2 as u8, tx_hash, 0).is_err());

        let buf = [0u64; 4];
        let misaligned_ptr = buf.as_ptr() as usize + 1;
        assert!(index(
            &env.services,
            CustomTxType::PoolSwap as u8,
            tx_hash,
            misaligned_ptr
        )
        .is_err());
        assert!(env.services.result.get(&txid).unwrap().is_none());
    }
}
