use std::{borrow::ToOwned, num::NonZeroUsize};

use ethereum::{BlockAny, TransactionV2};
use ethereum_types::{H256, U256};
use lru::LruCache;
use parking_lot::{Mutex, RwLock};

use super::traits::{BlockStorage, Rollback, TransactionStorage};
use crate::Result;

#[derive(Debug)]
pub struct Cache {
    transactions: Mutex<LruCache<H256, TransactionV2>>,
    blocks: Mutex<LruCache<U256, BlockAny>>,
    block_hashes: Mutex<LruCache<H256, U256>>,
    latest_block: RwLock<Option<BlockAny>>,
    contract_code: Mutex<LruCache<H256, Vec<u8>>>,
}

impl Cache {
    const DEFAULT_CACHE_SIZE: usize = 1000;

    pub fn new(cache_size: Option<usize>) -> Self {
        let capacity = NonZeroUsize::new(cache_size.unwrap_or(Self::DEFAULT_CACHE_SIZE))
            .unwrap_or(NonZeroUsize::MIN);
        Cache {
            transactions: Mutex::new(LruCache::new(capacity)),
            blocks: Mutex::new(LruCache::new(capacity)),
            block_hashes: Mutex::new(LruCache::new(capacity)),
            contract_code: Mutex::new(LruCache::new(capacity)),
            latest_block: RwLock::new(None),
        }
    }

    pub fn put_transaction(&self, transaction: &TransactionV2) -> Result<()> {
        self.transactions
            .lock()
            .put(transaction.hash(), transaction.clone());
        Ok(())
    }
}

impl BlockStorage for Cache {
    fn get_block_by_number(&self, number: &U256) -> Result<Option<BlockAny>> {
        let block = self.blocks.lock().get(number).map(ToOwned::to_owned);
        Ok(block)
    }

    fn get_block_by_hash(&self, block_hash: &H256) -> Result<Option<BlockAny>> {
        self.block_hashes
            .lock()
            .get(block_hash)
            .map_or(Ok(None), |block_number| {
                self.get_block_by_number(block_number)
            })
    }

    fn put_block(&self, block: &BlockAny) -> Result<()> {
        self.put_transactions_from_block(block)?;

        let block_number = block.header.number;
        let hash = block.header.hash();
        self.blocks.lock().put(block_number, block.clone());
        self.block_hashes.lock().put(hash, block_number);
        Ok(())
    }

    fn get_latest_block(&self) -> Result<Option<BlockAny>> {
        let block = self.latest_block.read().as_ref().map(ToOwned::to_owned);
        Ok(block)
    }

    fn put_latest_block(&self, block: Option<&BlockAny>) -> Result<()> {
        let mut cache = self.latest_block.write();
        *cache = block.cloned();
        Ok(())
    }
}

impl TransactionStorage for Cache {
    fn put_transactions_from_block(&self, block: &BlockAny) -> Result<()> {
        let mut cache = self.transactions.lock();

        for transaction in &block.transactions {
            let hash = transaction.hash();
            cache.put(hash, transaction.clone());
        }
        Ok(())
    }

    fn get_transaction_by_hash(&self, hash: &H256) -> Result<Option<TransactionV2>> {
        let transaction = self.transactions.lock().get(hash).map(ToOwned::to_owned);
        Ok(transaction)
    }

    fn get_transaction_by_block_hash_and_index(
        &self,
        block_hash: &H256,
        index: usize,
    ) -> Result<Option<TransactionV2>> {
        self.block_hashes
            .lock()
            .get(block_hash)
            .map_or(Ok(None), |block_number| {
                self.get_transaction_by_block_number_and_index(block_number, index)
            })
    }

    fn get_transaction_by_block_number_and_index(
        &self,
        block_number: &U256,
        index: usize,
    ) -> Result<Option<TransactionV2>> {
        let transaction = self
            .blocks
            .lock()
            .get(block_number)
            .and_then(|block| block.transactions.get(index).map(ToOwned::to_owned));
        Ok(transaction)
    }
}

impl Cache {
    pub(crate) fn disconnect_block(
        &self,
        block: &BlockAny,
        parent_block: Option<&BlockAny>,
    ) -> Result<()> {
        let mut transaction_cache = self.transactions.lock();
        for tx in &block.transactions {
            transaction_cache.pop(&tx.hash());
        }
        drop(transaction_cache);

        self.block_hashes.lock().pop(&block.header.hash());
        self.blocks.lock().pop(&block.header.number);
        self.put_latest_block(parent_block)
    }
}

impl Rollback for Cache {
    fn disconnect_latest_block(&self) -> Result<()> {
        if let Some(block) = self.get_latest_block()? {
            let previous_block = self.get_block_by_hash(&block.header.parent_hash)?;
            self.disconnect_block(&block, previous_block.as_ref())?;
        }
        Ok(())
    }
}

impl Cache {
    pub fn get_code_by_hash(&self, hash: &H256) -> Result<Option<Vec<u8>>> {
        Ok(self.contract_code.lock().get(hash).map(ToOwned::to_owned))
    }

    pub fn put_code(&self, hash: H256, code: &[u8]) -> Result<()> {
        self.contract_code.lock().put(hash, code.to_vec());
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use ethereum::{Block, PartialHeader};
    use ethereum_types::{Bloom, H160};

    use super::*;

    fn sample_block(number: u64) -> BlockAny {
        let partial = PartialHeader {
            parent_hash: H256::zero(),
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
        Block::new(partial, Vec::new(), Vec::new())
    }

    #[test]
    fn zero_cache_size_clamps_to_one_and_latest_block_round_trips() {
        let cache = Cache::new(Some(0));
        assert_eq!(cache.transactions.lock().cap().get(), 1);
        assert_eq!(cache.blocks.lock().cap().get(), 1);
        assert_eq!(cache.block_hashes.lock().cap().get(), 1);
        assert_eq!(cache.contract_code.lock().cap().get(), 1);

        assert!(cache.get_latest_block().unwrap().is_none());
        let block = sample_block(42);
        cache.put_latest_block(Some(&block)).unwrap();
        let latest = cache.get_latest_block().unwrap().expect("expected block");
        assert_eq!(latest.header.number, U256::from(42));
        cache.put_latest_block(None).unwrap();
        assert!(cache.get_latest_block().unwrap().is_none());
    }
}
