pub mod block_store;
mod cache;
mod db;
mod migration;
pub mod traits;

use std::{collections::HashMap, path::Path};

use ethereum::{BlockAny, TransactionV2};
use ethereum_types::{H160, H256, U256};

use self::{
    block_store::{BlockStore, DumpArg},
    cache::Cache,
    traits::{BlockStorage, FlushableStorage, ReceiptStorage, Rollback, TransactionStorage},
};
use crate::{log::LogIndex, receipt::Receipt, storage::traits::LogStorage, Result};

#[derive(Debug)]
pub struct Storage {
    cache: Cache,
    blockstore: BlockStore,
}

impl Storage {
    pub fn new(path: &Path) -> Result<Self> {
        Ok(Self {
            cache: Cache::new(None),
            blockstore: BlockStore::new(path)?,
        })
    }

    pub fn restore(path: &Path) -> Result<Self> {
        Ok(Self {
            cache: Cache::new(None),
            blockstore: BlockStore::new(path)?,
        })
    }
}

impl BlockStorage for Storage {
    fn get_block_by_number(&self, number: &U256) -> Result<Option<BlockAny>> {
        match self.cache.get_block_by_number(number) {
            Ok(Some(block)) => Ok(Some(block)),
            Ok(None) => {
                let block = self.blockstore.get_block_by_number(number);
                if let Ok(Some(ref block)) = block {
                    self.cache.put_block(block)?;
                }
                block
            }
            Err(e) => Err(e),
        }
    }

    fn get_block_by_hash(&self, block_hash: &H256) -> Result<Option<BlockAny>> {
        match self.cache.get_block_by_hash(block_hash) {
            Ok(Some(block)) => Ok(Some(block)),
            Ok(None) => {
                let block = self.blockstore.get_block_by_hash(block_hash);
                if let Ok(Some(ref block)) = block {
                    self.cache.put_block(block)?;
                }
                block
            }
            Err(e) => Err(e),
        }
    }

    fn put_block(&self, block: &BlockAny) -> Result<()> {
        self.blockstore.put_block(block)
    }

    fn get_latest_block(&self) -> Result<Option<BlockAny>> {
        match self.cache.get_latest_block() {
            Ok(Some(block)) => Ok(Some(block)),
            Ok(None) => {
                let block = self.blockstore.get_latest_block();
                if let Ok(Some(ref block)) = block {
                    self.cache.put_latest_block(Some(block))?;
                }
                block
            }
            Err(e) => Err(e),
        }
    }

    fn put_latest_block(&self, block: Option<&BlockAny>) -> Result<()> {
        self.blockstore.put_latest_block(block)?;
        self.cache.put_latest_block(block)
    }
}

impl TransactionStorage for Storage {
    fn put_transactions_from_block(&self, block: &BlockAny) -> Result<()> {
        self.blockstore.put_transactions_from_block(block)
    }

    fn get_transaction_by_hash(&self, hash: &H256) -> Result<Option<TransactionV2>> {
        match self.cache.get_transaction_by_hash(hash) {
            Ok(Some(transaction)) => Ok(Some(transaction)),
            Ok(None) => {
                let transaction = self.blockstore.get_transaction_by_hash(hash);
                if let Ok(Some(ref transaction)) = transaction {
                    self.cache.put_transaction(transaction)?;
                }
                transaction
            }
            Err(e) => Err(e),
        }
    }

    fn get_transaction_by_block_hash_and_index(
        &self,
        hash: &H256,
        index: usize,
    ) -> Result<Option<TransactionV2>> {
        match self
            .cache
            .get_transaction_by_block_hash_and_index(hash, index)
        {
            Ok(Some(transaction)) => Ok(Some(transaction)),
            Ok(None) => {
                let transaction = self
                    .blockstore
                    .get_transaction_by_block_hash_and_index(hash, index);
                if let Ok(Some(ref transaction)) = transaction {
                    self.cache.put_transaction(transaction)?;
                }
                transaction
            }
            Err(e) => Err(e),
        }
    }

    fn get_transaction_by_block_number_and_index(
        &self,
        number: &U256,
        index: usize,
    ) -> Result<Option<TransactionV2>> {
        match self
            .cache
            .get_transaction_by_block_number_and_index(number, index)
        {
            Ok(Some(transaction)) => Ok(Some(transaction)),
            Ok(None) => {
                let transaction = self
                    .blockstore
                    .get_transaction_by_block_number_and_index(number, index);
                if let Ok(Some(ref transaction)) = transaction {
                    self.cache.put_transaction(transaction)?;
                }
                transaction
            }
            Err(e) => Err(e),
        }
    }
}

impl ReceiptStorage for Storage {
    fn get_receipt(&self, tx: &H256) -> Result<Option<Receipt>> {
        self.blockstore.get_receipt(tx)
    }

    fn put_receipts(&self, receipts: Vec<Receipt>) -> Result<()> {
        self.blockstore.put_receipts(receipts)
    }
}

impl LogStorage for Storage {
    fn get_logs(&self, block_number: &U256) -> Result<Option<HashMap<H160, Vec<LogIndex>>>> {
        self.blockstore.get_logs(block_number)
    }

    fn put_logs(&self, address: H160, logs: Vec<LogIndex>, block_number: U256) -> Result<()> {
        self.blockstore.put_logs(address, logs, block_number)
    }
}

impl FlushableStorage for Storage {
    fn flush(&self) -> Result<()> {
        self.blockstore.flush()
    }
}

impl Storage {
    pub fn get_code_by_hash(&self, address: H160, hash: H256) -> Result<Option<Vec<u8>>> {
        match self.cache.get_code_by_hash(&hash) {
            Ok(Some(code)) => Ok(Some(code)),
            Ok(None) => {
                let code = self.blockstore.get_code_by_hash(address, &hash);
                if let Ok(Some(ref code)) = code {
                    self.cache.put_code(hash, code)?;
                }
                code
            }
            Err(e) => Err(e),
        }
    }

    pub fn put_code(
        &self,
        block_number: U256,
        address: H160,
        hash: H256,
        code: Vec<u8>,
    ) -> Result<()> {
        self.blockstore
            .put_code(block_number, address, &hash, &code)
    }

    pub fn commit_block(
        &self,
        block: &BlockAny,
        receipts: &[Receipt],
        logs: &HashMap<H160, Vec<LogIndex>>,
        deployed_codes: &[(H160, H256, Vec<u8>)],
    ) -> Result<()> {
        self.blockstore
            .commit_block(block, receipts, logs, deployed_codes)?;

        self.cache.put_block(block)?;
        for (_address, code_hash, code) in deployed_codes {
            self.cache.put_code(*code_hash, code)?;
        }
        self.cache.put_latest_block(Some(block))
    }

    #[cfg(test)]
    pub(crate) fn get_block_deployed_code_hash(
        &self,
        block_number: U256,
        address: H160,
    ) -> Result<Option<H256>> {
        let cf = self
            .blockstore
            .column::<db::columns::BlockDeployedCodeHashes>();
        Ok(cf.get(&(block_number, address))?)
    }
}

impl Storage {
    pub fn dump_db(&self, arg: DumpArg, from: Option<&str>, limit: usize) -> Result<String> {
        self.blockstore.dump(&arg, from, limit)
    }

    pub fn hash_db_state(&self) -> Result<String> {
        self.blockstore.hash_db_state()
    }
}

impl Rollback for Storage {
    fn disconnect_latest_block(&self) -> Result<()> {
        if let Some((disconnected_block, parent_block)) =
            self.blockstore.disconnect_latest_block_with_info()?
        {
            self.cache
                .disconnect_block(&disconnected_block, parent_block.as_ref())?;
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use std::sync::Arc;

    use ethereum::{
        Block, EIP658ReceiptData, LegacyTransaction, Log, PartialHeader, ReceiptV3,
        TransactionAction, TransactionSignature, TransactionV2,
    };
    use ethereum_types::{Bloom, H160, H256, U256};

    use super::*;
    use crate::{
        log::LogService,
        receipt::ReceiptService,
        transaction::{SignedTx, LOWER_H256},
    };

    fn make_tx(nonce: u64, action: TransactionAction) -> SignedTx {
        let tx = TransactionV2::Legacy(LegacyTransaction {
            nonce: U256::from(nonce),
            gas_price: U256::from(10_000_000_000u64),
            gas_limit: U256::from(50_000u64),
            action,
            value: U256::zero(),
            input: Vec::new(),
            signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256).unwrap(),
        });
        SignedTx::try_from(tx).unwrap()
    }

    fn make_block(number: u64, parent_hash: H256, txs: Vec<TransactionV2>) -> BlockAny {
        let partial = PartialHeader {
            parent_hash,
            beneficiary: H160::from_low_u64_be(0xbeef),
            state_root: H256::from_low_u64_be(number),
            receipts_root: H256::zero(),
            logs_bloom: Bloom::default(),
            difficulty: U256::zero(),
            number: U256::from(number),
            gas_limit: U256::from(30_000_000u64),
            gas_used: U256::from(21_000u64),
            timestamp: 1_700_000_000 + number,
            extra_data: Vec::new(),
            mix_hash: H256::zero(),
            nonce: Default::default(),
            base_fee: U256::from(10_000_000_000u64),
        };
        Block::new(partial, txs, Vec::new())
    }

    #[test]
    fn storage_cache_receipts_logs_rollback_and_restore() {
        let dir = std::env::temp_dir().join(format!("ain_evm_storage_mod_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("create temp dir");
        let storage = Arc::new(Storage::new(&dir).expect("open Storage"));

        let stx1 = make_tx(0, TransactionAction::Create);
        let stx2 = make_tx(1, TransactionAction::Call(H160::from_low_u64_be(0x3333)));
        let b1 = make_block(1, H256::zero(), vec![stx1.transaction.clone()]);
        let b2 = make_block(2, b1.header.hash(), vec![stx2.transaction.clone()]);

        // Put block 1 & block 2
        storage.put_block(&b1).unwrap();
        storage.put_latest_block(Some(&b1)).unwrap();
        storage.put_block(&b2).unwrap();
        storage.put_latest_block(Some(&b2)).unwrap();

        // Exercise cold miss -> cache warm hit paths
        assert_eq!(storage.get_block_by_number(&U256::from(1)).unwrap().unwrap().header.hash(), b1.header.hash());
        assert_eq!(storage.get_block_by_number(&U256::from(1)).unwrap().unwrap().header.hash(), b1.header.hash());
        assert_eq!(storage.get_block_by_hash(&b2.header.hash()).unwrap().unwrap().header.number, U256::from(2));
        assert_eq!(storage.get_block_by_hash(&b2.header.hash()).unwrap().unwrap().header.number, U256::from(2));
        assert_eq!(storage.get_latest_block().unwrap().unwrap().header.number, U256::from(2));

        assert_eq!(storage.get_transaction_by_hash(&stx1.hash()).unwrap().unwrap().hash(), stx1.hash());
        assert_eq!(storage.get_transaction_by_hash(&stx1.hash()).unwrap().unwrap().hash(), stx1.hash());
        assert_eq!(
            storage.get_transaction_by_block_hash_and_index(&b1.header.hash(), 0).unwrap().unwrap().hash(),
            stx1.hash()
        );
        assert_eq!(
            storage.get_transaction_by_block_number_and_index(&U256::from(2), 0).unwrap().unwrap().hash(),
            stx2.hash()
        );

        // Code put & get (cold miss -> cache hit)
        let code_addr = H160::from_low_u64_be(0xabcd);
        let code_hash = H256::from_low_u64_be(0x9999);
        storage.put_code(U256::from(2), code_addr, code_hash, vec![0x60, 0x2a]).unwrap();
        assert_eq!(storage.get_code_by_hash(code_addr, code_hash).unwrap().unwrap(), vec![0x60, 0x2a]);
        assert_eq!(storage.get_code_by_hash(code_addr, code_hash).unwrap().unwrap(), vec![0x60, 0x2a]);

        // Exercise ReceiptService + LogService against Storage
        let log_emitter = H160::from_low_u64_be(0x7777);
        let raw_receipt = ReceiptV3::EIP1559(EIP658ReceiptData {
            status_code: 1,
            used_gas: U256::from(25_000u64),
            logs_bloom: Bloom::default(),
            logs: vec![Log {
                address: log_emitter,
                topics: vec![H256::from_low_u64_be(0x42)],
                data: vec![0xde, 0xad],
            }],
        });
        let receipt_service = ReceiptService::new(Arc::clone(&storage));
        let receipts_root = ReceiptService::get_receipts_root(&[(raw_receipt.clone(), None)]);
        assert_ne!(receipts_root, H256::zero());

        let generated = receipt_service
            .generate_receipts(
                &[Box::new(stx1.clone())],
                vec![(raw_receipt, None)],
                b1.header.hash(),
                b1.header.number,
                b1.header.base_fee,
            )
            .unwrap();
        assert_eq!(generated.len(), 1);
        assert!(generated[0].contract_address.is_some());
        receipt_service.put_receipts(generated.clone()).unwrap();
        assert!(storage.get_receipt(&stx1.hash()).unwrap().is_some());

        let log_service = LogService::new(Arc::clone(&storage));
        log_service.generate_logs_from_receipts(&generated, b1.header.number).unwrap();
        let stored_logs = storage.get_logs(&b1.header.number).unwrap().unwrap();
        assert_eq!(stored_logs.get(&log_emitter).unwrap().len(), 1);
        assert_eq!(stored_logs.get(&log_emitter).unwrap()[0].data, vec![0xde, 0xad]);

        // Disconnect block 2 -> cache & rocksdb rolled back to block 1
        storage.disconnect_latest_block().unwrap();
        assert_eq!(storage.get_latest_block().unwrap().unwrap().header.number, U256::from(1));
        assert!(storage.get_block_by_number(&U256::from(2)).unwrap().is_none());
        storage.flush().unwrap();
        let hash_before = storage.hash_db_state().unwrap();
        drop(receipt_service);
        drop(log_service);
        drop(storage);

        // Restore from disk -> block 1 + state hash preserved
        let restored = Storage::restore(&dir).expect("restore Storage");
        assert_eq!(restored.get_latest_block().unwrap().unwrap().header.hash(), b1.header.hash());
        assert_eq!(restored.hash_db_state().unwrap(), hash_before);
        drop(restored);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn storage_commit_block_cache_consistency_cold_disconnect_and_genesis_rollback() {
        let dir = std::env::temp_dir().join(format!(
            "ain_evm_storage_commit_block_test_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("create temp dir");

        let stx0 = make_tx(0, TransactionAction::Create);
        let stx1 = make_tx(1, TransactionAction::Call(H160::from_low_u64_be(0x4444)));
        let b0 = make_block(0, H256::zero(), vec![stx0.transaction.clone()]);
        let b1 = make_block(1, b0.header.hash(), vec![stx1.transaction.clone()]);

        let log_emitter = H160::from_low_u64_be(0x8888);
        let raw_receipt = ReceiptV3::EIP1559(EIP658ReceiptData {
            status_code: 1,
            used_gas: U256::from(25_000u64),
            logs_bloom: Bloom::default(),
            logs: vec![Log {
                address: log_emitter,
                topics: vec![H256::from_low_u64_be(0x55)],
                data: vec![0xca, 0xfe],
            }],
        });

        let code_addr = H160::from_low_u64_be(0x5678);
        let code_hash = H256::from_low_u64_be(0xdeadbeef);
        let code_bytes = vec![0x60, 0x80, 0x60, 0x40];

        {
            let storage = Arc::new(Storage::new(&dir).expect("open Storage"));
            let receipt_service = ReceiptService::new(Arc::clone(&storage));

            let r0 = receipt_service
                .generate_receipts(
                    &[Box::new(stx0.clone())],
                    vec![(raw_receipt.clone(), None)],
                    b0.header.hash(),
                    b0.header.number,
                    b0.header.base_fee,
                )
                .unwrap();
            let logs0 = LogService::build_logs_map(&r0, b0.header.number).unwrap();
            storage.commit_block(&b0, &r0, &logs0, &[]).unwrap();

            let r1 = receipt_service
                .generate_receipts(
                    &[Box::new(stx1.clone())],
                    vec![(raw_receipt, None)],
                    b1.header.hash(),
                    b1.header.number,
                    b1.header.base_fee,
                )
                .unwrap();
            let logs1 = LogService::build_logs_map(&r1, b1.header.number).unwrap();
            storage
                .commit_block(
                    &b1,
                    &r1,
                    &logs1,
                    &[(code_addr, code_hash, code_bytes.clone())],
                )
                .unwrap();

            // Cache is warmed immediately after atomic commit_block
            assert_eq!(
                storage.cache.get_latest_block().unwrap().unwrap().header.hash(),
                b1.header.hash()
            );
            assert_eq!(
                storage.cache.get_block_by_number(&U256::from(1)).unwrap().unwrap().header.hash(),
                b1.header.hash()
            );
            assert_eq!(
                storage.cache.get_transaction_by_hash(&stx1.hash()).unwrap().unwrap().hash(),
                stx1.hash()
            );
            assert_eq!(
                storage.cache.get_code_by_hash(&code_hash).unwrap().unwrap(),
                code_bytes
            );
            assert_eq!(storage.get_logs(&U256::from(1)).unwrap().unwrap().len(), 1);
            assert!(storage.get_receipt(&stx1.hash()).unwrap().is_some());
        }

        // Restore with cold cache; warm only blocks/txs for block 1 (NOT latest_block),
        // then disconnect and verify cold-cache eviction works cleanly.
        {
            let restored = Storage::restore(&dir).expect("restore Storage");
            assert!(restored.cache.get_latest_block().unwrap().is_none());
            assert_eq!(
                restored.get_block_by_number(&U256::from(1)).unwrap().unwrap().header.hash(),
                b1.header.hash()
            );
            assert_eq!(
                restored.get_transaction_by_hash(&stx1.hash()).unwrap().unwrap().hash(),
                stx1.hash()
            );
            assert!(restored.cache.get_latest_block().unwrap().is_none());

            restored.disconnect_latest_block().unwrap();
            assert!(restored.cache.get_block_by_number(&U256::from(1)).unwrap().is_none());
            assert!(restored.cache.get_block_by_hash(&b1.header.hash()).unwrap().is_none());
            assert!(restored.cache.get_transaction_by_hash(&stx1.hash()).unwrap().is_none());
            assert_eq!(
                restored.cache.get_latest_block().unwrap().unwrap().header.hash(),
                b0.header.hash()
            );
            assert!(restored.get_block_by_number(&U256::from(1)).unwrap().is_none());
            assert!(restored.get_receipt(&stx1.hash()).unwrap().is_none());
            assert!(restored.get_logs(&U256::from(1)).unwrap().is_none());

            // Disconnect genesis block 0 -> clears Cache::latest_block and RocksDB LatestBlockNumber
            restored.disconnect_latest_block().unwrap();
            assert!(restored.cache.get_latest_block().unwrap().is_none());
            assert!(restored.get_latest_block().unwrap().is_none());
            assert!(restored.get_block_by_number(&U256::zero()).unwrap().is_none());
        }

        // Reopen and verify genesis rollback persisted
        {
            let reopened = Storage::restore(&dir).expect("reopen Storage after genesis rollback");
            assert!(reopened.get_latest_block().unwrap().is_none());
            assert!(reopened.get_block_by_number(&U256::zero()).unwrap().is_none());
        }

        let _ = std::fs::remove_dir_all(&dir);
    }
}
