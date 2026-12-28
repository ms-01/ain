use anyhow::format_err;
use ethereum::{BlockAny, TransactionV2};
use ethereum_types::{H160, H256, U256};
use log::{debug, info};
use std::{
    collections::HashMap, fmt::Write, fs, marker::PhantomData, path::Path, str::FromStr, sync::Arc,
    time::Instant,
};

use ain_db::{
    version::{DBVersionControl, Migration},
    Column, ColumnName, DBError, LedgerColumn, Result as DBResult, Rocks, TypedColumn, WriteBatch,
};

use super::{
    migration::MigrationV1,
    traits::{BlockStorage, FlushableStorage, ReceiptStorage, Rollback, TransactionStorage},
};
use crate::{
    log::LogIndex,
    receipt::Receipt,
    storage::{
        db::{columns, COLUMN_NAMES},
        traits::LogStorage,
    },
    EVMError, Result,
};

#[derive(Debug, Clone)]
pub struct BlockStore(Arc<Rocks>);

impl BlockStore {
    pub fn new(path: &Path) -> Result<Self> {
        let path = path.join("indexes");
        fs::create_dir_all(&path)?;

        let cf_with_opts = COLUMN_NAMES
            .into_iter()
            .zip(std::iter::repeat(None))
            .collect::<Vec<_>>();

        let backend = Arc::new(Rocks::open(&path, cf_with_opts, None)?);
        let store = Self(backend);
        store.startup()?;
        Ok(store)
    }

    pub fn column<C>(&self) -> LedgerColumn<C>
    where
        C: Column + ColumnName,
    {
        LedgerColumn {
            backend: Arc::clone(&self.0),
            column: PhantomData,
        }
    }

    pub fn hash_db_state(&self) -> Result<String> {
        Ok(self.0.hash_db_state(&COLUMN_NAMES)?)
    }
}

impl DBVersionControl for BlockStore {
    const VERSION_KEY: &'static str = "version";
    const CURRENT_VERSION: u32 = 1;

    fn set_version(&self, version: u32) -> DBResult<()> {
        let metadata_cf = self.column::<columns::Metadata>();
        metadata_cf.put_bytes(&String::from(Self::VERSION_KEY), &version.to_be_bytes())?;
        self.0.flush()?;
        Ok(())
    }

    fn get_version(&self) -> DBResult<u32> {
        let metadata_cf = self.column::<columns::Metadata>();
        let version = metadata_cf
            .get_bytes(&String::from(Self::VERSION_KEY))?
            .ok_or(format_err!("Missing version"))
            .and_then(|bytes| {
                bytes
                    .as_slice()
                    .try_into()
                    .map_err(|e| format_err!("{e}"))
                    .map(u32::from_be_bytes)
            })?;
        Ok(version)
    }

    fn migrate(&self) -> DBResult<()> {
        let version = self.get_version().unwrap_or(0);
        if version > Self::CURRENT_VERSION {
            return Err(DBError::UnsupportedVersion);
        }

        let mut migrations: [Box<dyn Migration<Self>>; Self::CURRENT_VERSION as usize] =
            [Box::new(MigrationV1)];
        migrations.sort_by_key(|a| a.version());

        for migration in migrations {
            if version < migration.version() {
                info!("Migrating to version {}...", migration.version());
                let start = Instant::now();
                migration.migrate(self)?;
                info!(
                    "Migration to version {} took {:?}",
                    migration.version(),
                    start.elapsed()
                );
                self.set_version(migration.version())?;
            }
        }

        self.set_version(Self::CURRENT_VERSION)
    }

    fn startup(&self) -> DBResult<()> {
        self.migrate()
    }
}

impl TransactionStorage for BlockStore {
    fn put_transactions_from_block(&self, block: &BlockAny) -> Result<()> {
        let transactions_cf = self.column::<columns::Transactions>();
        let block_hash = block.header.hash();
        for (index, transaction) in block.transactions.iter().enumerate() {
            transactions_cf.put(&transaction.hash(), &(block_hash, index))?
        }
        Ok(())
    }

    fn get_transaction_by_hash(&self, hash: &H256) -> Result<Option<TransactionV2>> {
        let transactions_cf = self.column::<columns::Transactions>();
        transactions_cf.get(hash)?.map_or(Ok(None), |(hash, idx)| {
            self.get_transaction_by_block_hash_and_index(&hash, idx)
        })
    }

    fn get_transaction_by_block_hash_and_index(
        &self,
        block_hash: &H256,
        index: usize,
    ) -> Result<Option<TransactionV2>> {
        let blockmap_cf = self.column::<columns::BlockMap>();
        let blocks_cf = self.column::<columns::Blocks>();

        if let Some(block_number) = blockmap_cf.get(block_hash)? {
            let block = blocks_cf.get(&block_number)?;

            match block {
                Some(block) => Ok(block.transactions.get(index).cloned()),
                None => Ok(None),
            }
        } else {
            Ok(None)
        }
    }

    fn get_transaction_by_block_number_and_index(
        &self,
        block_number: &U256,
        index: usize,
    ) -> Result<Option<TransactionV2>> {
        let blocks_cf = self.column::<columns::Blocks>();
        let block = blocks_cf
            .get(block_number)?
            .ok_or(format_err!("Error fetching block by number"))?;

        Ok(block.transactions.get(index).cloned())
    }
}

impl BlockStorage for BlockStore {
    fn get_block_by_number(&self, number: &U256) -> Result<Option<BlockAny>> {
        let blocks_cf = self.column::<columns::Blocks>();
        Ok(blocks_cf.get(number)?)
    }

    fn get_block_by_hash(&self, block_hash: &H256) -> Result<Option<BlockAny>> {
        let blocks_map_cf = self.column::<columns::BlockMap>();
        match blocks_map_cf.get(block_hash)? {
            Some(block_number) => self.get_block_by_number(&block_number),
            None => Ok(None),
        }
    }

    fn put_block(&self, block: &BlockAny) -> Result<()> {
        let mut batch = WriteBatch::default();
        let block_number = block.header.number;
        let hash = block.header.hash();

        let transactions_cf = self.column::<columns::Transactions>();
        for (index, transaction) in block.transactions.iter().enumerate() {
            transactions_cf.put_batch(&mut batch, &transaction.hash(), &(hash, index))?;
        }

        let blocks_cf = self.column::<columns::Blocks>();
        let blocks_map_cf = self.column::<columns::BlockMap>();
        blocks_cf.put_batch(&mut batch, &block_number, block)?;
        blocks_map_cf.put_batch(&mut batch, &hash, &block_number)?;

        Ok(self.0.write_batch(batch)?)
    }

    fn get_latest_block(&self) -> Result<Option<BlockAny>> {
        let latest_block_cf = self.column::<columns::LatestBlockNumber>();

        match latest_block_cf.get(&String::new())? {
            Some(block_number) => self.get_block_by_number(&block_number),
            None => Ok(None),
        }
    }

    fn put_latest_block(&self, block: Option<&BlockAny>) -> Result<()> {
        if let Some(block) = block {
            let latest_block_cf = self.column::<columns::LatestBlockNumber>();
            let block_number = block.header.number;
            // latest_block_cf.put(&"", &block_number)?;
            latest_block_cf.put(&String::new(), &block_number)?;
        }
        Ok(())
    }
}

impl ReceiptStorage for BlockStore {
    fn get_receipt(&self, tx: &H256) -> Result<Option<Receipt>> {
        let receipts_cf = self.column::<columns::Receipts>();
        Ok(receipts_cf.get(tx)?)
    }

    fn put_receipts(&self, receipts: Vec<Receipt>) -> Result<()> {
        let receipts_cf = self.column::<columns::Receipts>();
        for receipt in receipts {
            receipts_cf.put(&receipt.tx_hash, &receipt)?;
        }
        Ok(())
    }
}

impl LogStorage for BlockStore {
    fn get_logs(&self, block_number: &U256) -> Result<Option<HashMap<H160, Vec<LogIndex>>>> {
        let logs_cf = self.column::<columns::AddressLogsMap>();
        Ok(logs_cf.get(block_number)?)
    }

    fn put_logs(&self, address: H160, logs: Vec<LogIndex>, block_number: U256) -> Result<()> {
        let logs_cf = self.column::<columns::AddressLogsMap>();
        if let Some(mut map) = self.get_logs(&block_number)? {
            map.insert(address, logs);
            Ok(logs_cf.put(&block_number, &map)?)
        } else {
            let map = HashMap::from([(address, logs)]);
            Ok(logs_cf.put(&block_number, &map)?)
        }
    }
}

impl FlushableStorage for BlockStore {
    fn flush(&self) -> Result<()> {
        Ok(self.0.flush()?)
    }
}

impl BlockStore {
    pub fn get_code_by_hash(&self, address: H160, hash: &H256) -> Result<Option<Vec<u8>>> {
        let address_codes_cf = self.column::<columns::AddressCodeMap>();
        Ok(address_codes_cf.get_bytes(&(address, *hash))?)
    }

    pub fn put_code(
        &self,
        block_number: U256,
        address: H160,
        hash: &H256,
        code: &[u8],
    ) -> Result<()> {
        let address_codes_cf = self.column::<columns::AddressCodeMap>();
        address_codes_cf.put_bytes(&(address, *hash), code)?;

        let block_deployed_codes_cf = self.column::<columns::BlockDeployedCodeHashes>();
        Ok(block_deployed_codes_cf.put(&(block_number, address), hash)?)
    }

    pub fn commit_block(
        &self,
        block: &BlockAny,
        receipts: &[Receipt],
        logs: &HashMap<H160, Vec<LogIndex>>,
        deployed_codes: &[(H160, H256, Vec<u8>)],
    ) -> Result<()> {
        let mut batch = WriteBatch::default();
        let block_number = block.header.number;
        let block_hash = block.header.hash();

        let transactions_cf = self.column::<columns::Transactions>();
        for (index, transaction) in block.transactions.iter().enumerate() {
            transactions_cf.put_batch(&mut batch, &transaction.hash(), &(block_hash, index))?;
        }

        let blocks_cf = self.column::<columns::Blocks>();
        blocks_cf.put_batch(&mut batch, &block_number, block)?;

        let blocks_map_cf = self.column::<columns::BlockMap>();
        blocks_map_cf.put_batch(&mut batch, &block_hash, &block_number)?;

        let receipts_cf = self.column::<columns::Receipts>();
        for receipt in receipts {
            receipts_cf.put_batch(&mut batch, &receipt.tx_hash, receipt)?;
        }

        if !logs.is_empty() {
            let logs_cf = self.column::<columns::AddressLogsMap>();
            logs_cf.put_batch(&mut batch, &block_number, logs)?;
        }

        let address_codes_cf = self.column::<columns::AddressCodeMap>();
        let block_deployed_codes_cf = self.column::<columns::BlockDeployedCodeHashes>();
        for (address, code_hash, code) in deployed_codes {
            address_codes_cf.put_bytes_batch(&mut batch, &(*address, *code_hash), code)?;
            block_deployed_codes_cf.put_batch(&mut batch, &(block_number, *address), code_hash)?;
        }

        let latest_block_cf = self.column::<columns::LatestBlockNumber>();
        latest_block_cf.put_batch(&mut batch, &String::new(), &block_number)?;

        Ok(self.0.write_batch(batch)?)
    }

    pub(crate) fn disconnect_latest_block_with_info(
        &self,
    ) -> Result<Option<(BlockAny, Option<BlockAny>)>> {
        let Some(block) = self.get_latest_block()? else {
            return Ok(None);
        };

        debug!(
            "[disconnect_latest_block] disconnecting block number : {:x?}",
            block.header.number
        );
        let mut batch = WriteBatch::default();

        let transactions_cf = self.column::<columns::Transactions>();
        let receipts_cf = self.column::<columns::Receipts>();
        for tx in &block.transactions {
            transactions_cf.delete_batch(&mut batch, &tx.hash())?;
            receipts_cf.delete_batch(&mut batch, &tx.hash())?;
        }

        let blocks_cf = self.column::<columns::Blocks>();
        blocks_cf.delete_batch(&mut batch, &block.header.number)?;

        let blocks_map_cf = self.column::<columns::BlockMap>();
        blocks_map_cf.delete_batch(&mut batch, &block.header.hash())?;

        let latest_block_cf = self.column::<columns::LatestBlockNumber>();
        let parent_block = self.get_block_by_hash(&block.header.parent_hash)?;
        if let Some(ref parent) = parent_block {
            latest_block_cf.put_batch(&mut batch, &String::new(), &parent.header.number)?;
        } else {
            latest_block_cf.delete_batch(&mut batch, &String::new())?;
        }

        let logs_cf = self.column::<columns::AddressLogsMap>();
        logs_cf.delete_batch(&mut batch, &block.header.number)?;

        // Retain AddressCodeMap entries (keyed by (address, code_hash)) so earlier blocks
        // referencing the same bytecode remain intact; only drop the per-block index.
        let block_deployed_codes_cf = self.column::<columns::BlockDeployedCodeHashes>();
        for item in block_deployed_codes_cf.iter(
            Some((block.header.number, H160::zero())),
            rocksdb::Direction::Forward,
        )? {
            let ((block_number, address), _hash) = item?;

            if block_number == block.header.number {
                block_deployed_codes_cf
                    .delete_batch(&mut batch, &(block.header.number, address))?;
            } else {
                break;
            }
        }

        self.0.write_batch(batch)?;
        Ok(Some((block, parent_block)))
    }
}

impl Rollback for BlockStore {
    fn disconnect_latest_block(&self) -> Result<()> {
        self.disconnect_latest_block_with_info()?;
        Ok(())
    }
}

pub enum DumpArg {
    All,
    Blocks,
    Txs,
    Receipts,
    BlockMap,
    Logs,
}

impl TryFrom<String> for DumpArg {
    type Error = EVMError;

    fn try_from(arg: String) -> Result<Self> {
        match arg.as_str() {
            "all" => Ok(DumpArg::All),
            "blocks" => Ok(DumpArg::Blocks),
            "txs" => Ok(DumpArg::Txs),
            "receipts" => Ok(DumpArg::Receipts),
            "blockmap" => Ok(DumpArg::BlockMap),
            "logs" => Ok(DumpArg::Logs),
            _ => Err(format_err!("Invalid dump arg").into()),
        }
    }
}

impl BlockStore {
    pub fn dump(&self, arg: &DumpArg, from: Option<&str>, limit: usize) -> Result<String> {
        let s_to_u256 = |s| {
            U256::from_str_radix(s, 10)
                .or(U256::from_str_radix(s, 16))
                .unwrap_or_else(|_| U256::zero())
        };
        let s_to_h256 = |s: &str| H256::from_str(s).unwrap_or(H256::zero());

        match arg {
            DumpArg::All => self.dump_all(limit),
            DumpArg::Blocks => self.dump_column(columns::Blocks, from.map(s_to_u256), limit),
            DumpArg::Txs => self.dump_column(columns::Transactions, from.map(s_to_h256), limit),
            DumpArg::Receipts => self.dump_column(columns::Receipts, from.map(s_to_h256), limit),
            DumpArg::BlockMap => self.dump_column(columns::BlockMap, from.map(s_to_h256), limit),
            DumpArg::Logs => self.dump_column(columns::AddressLogsMap, from.map(s_to_u256), limit),
        }
    }

    fn dump_all(&self, limit: usize) -> Result<String> {
        let mut out = String::new();
        let response_max_size = usize::try_from(ain_cpp_imports::get_max_response_byte_size())
            .map_err(|_| format_err!("failed to convert response size limit to usize"))?;

        for arg in &[
            DumpArg::Blocks,
            DumpArg::Txs,
            DumpArg::Receipts,
            DumpArg::BlockMap,
            DumpArg::Logs,
        ] {
            if out.len() > response_max_size {
                return Err(format_err!("exceed response max size limit").into());
            }
            writeln!(&mut out, "{}", self.dump(arg, None, limit)?)
                .map_err(|_| format_err!("failed to write to stream"))?;
        }
        Ok(out)
    }

    fn dump_column<C>(&self, _: C, from: Option<C::Index>, limit: usize) -> Result<String>
    where
        C: TypedColumn + ColumnName,
    {
        let mut out = format!("{}\n", C::NAME);
        let response_max_size = usize::try_from(ain_cpp_imports::get_max_response_byte_size())
            .map_err(|_| format_err!("failed to convert response size limit to usize"))?;

        for item in self
            .column::<C>()
            .iter(from, rocksdb::Direction::Reverse)?
            .take(limit)
        {
            let (k, v) = item?;

            if out.len() > response_max_size {
                return Err(format_err!("exceed response max size limit").into());
            }
            writeln!(&mut out, "{:?}: {:#?}", k, v)
                .map_err(|_| format_err!("failed to write to stream"))?;
        }
        Ok(out)
    }
}

#[cfg(test)]
mod tests {
    use ethereum::{
        Block, EIP658ReceiptData, LegacyTransaction, PartialHeader, ReceiptV3,
        TransactionAction, TransactionSignature, TransactionV2,
    };
    use ethereum_types::{Bloom, H160, H256, U256};

    use super::*;
    use crate::transaction::LOWER_H256;

    fn sample_tx(nonce: u64, to: u64) -> TransactionV2 {
        TransactionV2::Legacy(LegacyTransaction {
            nonce: U256::from(nonce),
            gas_price: U256::from(10_000_000_000u64),
            gas_limit: U256::from(21_000u64),
            action: TransactionAction::Call(H160::from_low_u64_be(to)),
            value: U256::from(100u64),
            input: Vec::new(),
            signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256).unwrap(),
        })
    }

    fn sample_block(number: u64, parent_hash: H256, txs: Vec<TransactionV2>) -> BlockAny {
        let partial = PartialHeader {
            parent_hash,
            beneficiary: H160::from_low_u64_be(0xbeef),
            state_root: H256::from_low_u64_be(number + 1),
            receipts_root: H256::zero(),
            logs_bloom: Bloom::default(),
            difficulty: U256::zero(),
            number: U256::from(number),
            gas_limit: U256::from(30_000_000u64),
            gas_used: U256::from(21_000u64 * txs.len() as u64),
            timestamp: 1_700_000_000 + number,
            extra_data: Vec::new(),
            mix_hash: H256::zero(),
            nonce: Default::default(),
            base_fee: U256::from(10_000_000_000u64),
        };
        Block::new(partial, txs, Vec::new())
    }

    fn sample_receipt(tx: &TransactionV2, block: &BlockAny, tx_index: usize) -> Receipt {
        Receipt {
            tx_hash: tx.hash(),
            receipt: ReceiptV3::EIP1559(EIP658ReceiptData {
                status_code: 1,
                used_gas: U256::from(21_000u64),
                logs_bloom: Bloom::default(),
                logs: Vec::new(),
            }),
            block_hash: block.header.hash(),
            block_number: block.header.number,
            from: H160::from_low_u64_be(0x1111),
            to: Some(H160::from_low_u64_be(0x2222)),
            tx_index,
            tx_type: 0,
            contract_address: None,
            logs_index: 0,
            cumulative_gas: U256::from(21_000u64),
            effective_gas_price: U256::from(10_000_000_000u64),
        }
    }

    fn sample_log(tx_hash: H256, block: &BlockAny, address: H160, log_index: u64) -> LogIndex {
        LogIndex {
            block_hash: block.header.hash(),
            block_number: block.header.number,
            topics: vec![H256::from_low_u64_be(0xaa)],
            data: vec![1, 2, 3],
            log_index: U256::from(log_index),
            address,
            removed: false,
            transaction_hash: tx_hash,
            transaction_index: U256::zero(),
        }
    }

    #[test]
    fn block_store_crud_versioning_reopen_and_disconnect_latest_block() {
        let dir = std::env::temp_dir().join(format!("ain_evm_block_store_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("create temp dir");
        let store = BlockStore::new(&dir).expect("open BlockStore");

        // Version control: startup sets CURRENT_VERSION, idempotent migrate, unsupported future version fails
        assert_eq!(store.get_version().unwrap(), BlockStore::CURRENT_VERSION);
        store.migrate().unwrap();

        let tx1 = sample_tx(0, 0x100);
        let block1 = sample_block(1, H256::zero(), vec![tx1.clone()]);
        let b1_hash = block1.header.hash();
        let rec1 = sample_receipt(&tx1, &block1, 0);
        let addr1 = H160::from_low_u64_be(0xca01);
        let code1_hash = H256::from_low_u64_be(0xc0de1);

        store.put_block(&block1).unwrap();
        store.put_latest_block(Some(&block1)).unwrap();
        store.put_receipts(vec![rec1.clone()]).unwrap();
        store
            .put_logs(addr1, vec![sample_log(tx1.hash(), &block1, addr1, 0)], U256::from(1))
            .unwrap();
        store
            .put_code(U256::from(1), addr1, &code1_hash, &[0x60, 0x01])
            .unwrap();

        let tx2 = sample_tx(1, 0x200);
        let block2 = sample_block(2, b1_hash, vec![tx2.clone()]);
        let b2_hash = block2.header.hash();
        let rec2 = sample_receipt(&tx2, &block2, 0);
        let addr2 = H160::zero();
        let code2_hash = H256::from_low_u64_be(0xc0de2);
        let addr2_mid = H160::from_low_u64_be(0xca02);
        let code2_mid_hash = H256::from_low_u64_be(0xc0de3);
        let addr2_max = H160::repeat_byte(0xff);
        let code2_max_hash = H256::from_low_u64_be(0xc0de4);

        store.put_block(&block2).unwrap();
        store.put_latest_block(Some(&block2)).unwrap();
        store.put_receipts(vec![rec2.clone()]).unwrap();
        store
            .put_logs(addr2, vec![sample_log(tx2.hash(), &block2, addr2, 0)], U256::from(2))
            .unwrap();
        // Second put_logs on same block merges into existing HashMap
        store
            .put_logs(addr1, vec![sample_log(tx2.hash(), &block2, addr1, 1)], U256::from(2))
            .unwrap();
        store
            .put_code(U256::from(2), addr2, &code2_hash, &[0x60, 0x02])
            .unwrap();
        store
            .put_code(U256::from(2), addr2_mid, &code2_mid_hash, &[0x60, 0x03])
            .unwrap();
        store
            .put_code(U256::from(2), addr2_max, &code2_max_hash, &[0x60, 0x04])
            .unwrap();
        store.flush().unwrap();

        // Lookup checks across blocks, transactions, receipts, logs, code
        assert_eq!(store.get_latest_block().unwrap().unwrap().header.hash(), b2_hash);
        assert_eq!(store.get_block_by_number(&U256::from(1)).unwrap().unwrap().header.hash(), b1_hash);
        assert_eq!(store.get_block_by_hash(&b2_hash).unwrap().unwrap().header.number, U256::from(2));
        assert!(store.get_block_by_hash(&H256::from_low_u64_be(0xdead)).unwrap().is_none());

        assert_eq!(store.get_transaction_by_hash(&tx2.hash()).unwrap().unwrap().hash(), tx2.hash());
        assert!(store.get_transaction_by_hash(&H256::from_low_u64_be(0xdead)).unwrap().is_none());
        assert_eq!(
            store.get_transaction_by_block_hash_and_index(&b1_hash, 0).unwrap().unwrap().hash(),
            tx1.hash()
        );
        assert!(store.get_transaction_by_block_hash_and_index(&b1_hash, 5).unwrap().is_none());
        assert!(store.get_transaction_by_block_hash_and_index(&H256::from_low_u64_be(0xdead), 0).unwrap().is_none());
        assert_eq!(
            store.get_transaction_by_block_number_and_index(&U256::from(2), 0).unwrap().unwrap().hash(),
            tx2.hash()
        );
        assert!(store.get_transaction_by_block_number_and_index(&U256::from(99), 0).is_err());

        assert_eq!(store.get_receipt(&tx2.hash()).unwrap().unwrap().block_hash, b2_hash);
        assert_eq!(store.get_logs(&U256::from(2)).unwrap().unwrap().len(), 2);
        assert_eq!(store.get_code_by_hash(addr2, &code2_hash).unwrap().unwrap(), vec![0x60, 0x02]);
        assert_eq!(
            store.get_code_by_hash(addr2_mid, &code2_mid_hash).unwrap().unwrap(),
            vec![0x60, 0x03]
        );
        assert_eq!(
            store.get_code_by_hash(addr2_max, &code2_max_hash).unwrap().unwrap(),
            vec![0x60, 0x04]
        );

        let state_hash = store.hash_db_state().unwrap();
        assert!(!state_hash.is_empty());

        // Disconnect block 2 -> block 2, tx2, rec2, logs@2, and block-2 deployed-code index removed;
        // AddressCodeMap entries are retained; latest rolls back to block 1
        store.disconnect_latest_block().unwrap();
        assert_eq!(store.get_latest_block().unwrap().unwrap().header.hash(), b1_hash);
        assert!(store.get_block_by_number(&U256::from(2)).unwrap().is_none());
        assert!(store.get_block_by_hash(&b2_hash).unwrap().is_none());
        assert!(store.get_transaction_by_hash(&tx2.hash()).unwrap().is_none());
        assert!(store.get_receipt(&tx2.hash()).unwrap().is_none());
        assert!(store.get_logs(&U256::from(2)).unwrap().is_none());
        assert_eq!(
            store.get_code_by_hash(addr2, &code2_hash).unwrap().unwrap(),
            vec![0x60, 0x02]
        );
        assert_eq!(
            store.get_code_by_hash(addr2_mid, &code2_mid_hash).unwrap().unwrap(),
            vec![0x60, 0x03]
        );
        assert_eq!(
            store.get_code_by_hash(addr2_max, &code2_max_hash).unwrap().unwrap(),
            vec![0x60, 0x04]
        );
        let block_deployed_codes_cf = store.column::<columns::BlockDeployedCodeHashes>();
        assert!(block_deployed_codes_cf.get(&(U256::from(2), addr2)).unwrap().is_none());
        assert!(block_deployed_codes_cf.get(&(U256::from(2), addr2_mid)).unwrap().is_none());
        assert!(block_deployed_codes_cf.get(&(U256::from(2), addr2_max)).unwrap().is_none());

        // Block 1 artifacts remain intact
        assert_eq!(store.get_block_by_number(&U256::from(1)).unwrap().unwrap().header.hash(), b1_hash);
        assert_eq!(store.get_transaction_by_hash(&tx1.hash()).unwrap().unwrap().hash(), tx1.hash());
        assert_eq!(store.get_receipt(&tx1.hash()).unwrap().unwrap().block_hash, b1_hash);
        assert_eq!(store.get_code_by_hash(addr1, &code1_hash).unwrap().unwrap(), vec![0x60, 0x01]);
        assert_eq!(
            block_deployed_codes_cf.get(&(U256::from(1), addr1)).unwrap(),
            Some(code1_hash)
        );

        // Unsupported version check
        store.set_version(BlockStore::CURRENT_VERSION + 1).unwrap();
        assert!(matches!(store.migrate(), Err(DBError::UnsupportedVersion)));
        drop(store);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn dump_arg_try_from_parses_all_variants_and_rejects_invalid() {
        assert!(matches!(DumpArg::try_from("all".to_string()), Ok(DumpArg::All)));
        assert!(matches!(DumpArg::try_from("blocks".to_string()), Ok(DumpArg::Blocks)));
        assert!(matches!(DumpArg::try_from("txs".to_string()), Ok(DumpArg::Txs)));
        assert!(matches!(DumpArg::try_from("receipts".to_string()), Ok(DumpArg::Receipts)));
        assert!(matches!(DumpArg::try_from("blockmap".to_string()), Ok(DumpArg::BlockMap)));
        assert!(matches!(DumpArg::try_from("logs".to_string()), Ok(DumpArg::Logs)));
        assert!(DumpArg::try_from("invalid".to_string()).is_err());
    }

    #[test]
    fn disconnect_latest_block_preserves_shared_code_handles_genesis_and_persists_on_reopen() {
        let dir = std::env::temp_dir().join(format!(
            "ain_evm_block_store_genesis_test_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("create temp dir");

        let shared_addr = H160::from_low_u64_be(0xabcd);
        let shared_code_hash = H256::from_low_u64_be(0x5a1e);
        let shared_code = vec![0x60, 0x42, 0x60, 0x00, 0x52];
        let b1_only_addr = H160::from_low_u64_be(0xd00d);
        let b1_only_code_hash = H256::from_low_u64_be(0xb10c);
        let b1_only_code = vec![0x60, 0x99];

        let tx0 = sample_tx(0, 0x100);
        let block0 = sample_block(0, H256::zero(), vec![tx0.clone()]);
        let b0_hash = block0.header.hash();
        let rec0 = sample_receipt(&tx0, &block0, 0);

        let tx1 = sample_tx(1, 0x200);
        let block1 = sample_block(1, b0_hash, vec![tx1.clone()]);
        let b1_hash = block1.header.hash();
        let rec1 = sample_receipt(&tx1, &block1, 0);

        {
            let store = BlockStore::new(&dir).expect("open BlockStore");

            // Disconnecting an empty store is a no-op
            store.disconnect_latest_block().unwrap();
            assert!(store.get_latest_block().unwrap().is_none());

            // Insert genesis (block 0) and block 1 sharing (shared_addr, shared_code_hash)
            store.put_block(&block0).unwrap();
            store.put_latest_block(Some(&block0)).unwrap();
            store.put_receipts(vec![rec0]).unwrap();
            store
                .put_logs(
                    shared_addr,
                    vec![sample_log(tx0.hash(), &block0, shared_addr, 0)],
                    U256::zero(),
                )
                .unwrap();
            store
                .put_code(U256::zero(), shared_addr, &shared_code_hash, &shared_code)
                .unwrap();

            store.put_block(&block1).unwrap();
            store.put_latest_block(Some(&block1)).unwrap();
            store.put_receipts(vec![rec1]).unwrap();
            store
                .put_logs(
                    b1_only_addr,
                    vec![sample_log(tx1.hash(), &block1, b1_only_addr, 0)],
                    U256::from(1),
                )
                .unwrap();
            store
                .put_code(U256::from(1), shared_addr, &shared_code_hash, &shared_code)
                .unwrap();
            store
                .put_code(U256::from(1), b1_only_addr, &b1_only_code_hash, &b1_only_code)
                .unwrap();
            store.flush().unwrap();

            // Disconnect block 1: rolls back to genesis and preserves shared & historical bytecode
            store.disconnect_latest_block().unwrap();
            assert_eq!(store.get_latest_block().unwrap().unwrap().header.hash(), b0_hash);
            assert!(store.get_block_by_number(&U256::from(1)).unwrap().is_none());
            assert!(store.get_block_by_hash(&b1_hash).unwrap().is_none());
            assert!(store.get_transaction_by_hash(&tx1.hash()).unwrap().is_none());
            assert!(store.get_receipt(&tx1.hash()).unwrap().is_none());
            assert!(store.get_logs(&U256::from(1)).unwrap().is_none());
            assert_eq!(
                store
                    .get_code_by_hash(shared_addr, &shared_code_hash)
                    .unwrap()
                    .unwrap(),
                shared_code
            );
            assert_eq!(
                store
                    .get_code_by_hash(b1_only_addr, &b1_only_code_hash)
                    .unwrap()
                    .unwrap(),
                b1_only_code
            );

            let deployed_cf = store.column::<columns::BlockDeployedCodeHashes>();
            assert!(deployed_cf.get(&(U256::from(1), shared_addr)).unwrap().is_none());
            assert!(deployed_cf.get(&(U256::from(1), b1_only_addr)).unwrap().is_none());
            assert_eq!(
                deployed_cf.get(&(U256::zero(), shared_addr)).unwrap(),
                Some(shared_code_hash)
            );
        }

        // Reopen and verify block 1 disconnect persisted, then disconnect genesis (block 0)
        {
            let store = BlockStore::new(&dir).expect("reopen BlockStore after block 1 disconnect");
            assert_eq!(store.get_latest_block().unwrap().unwrap().header.hash(), b0_hash);
            assert!(store.get_block_by_number(&U256::from(1)).unwrap().is_none());
            assert_eq!(
                store
                    .get_code_by_hash(shared_addr, &shared_code_hash)
                    .unwrap()
                    .unwrap(),
                shared_code
            );

            store.disconnect_latest_block().unwrap();
            assert!(store.get_latest_block().unwrap().is_none());
            assert!(store
                .column::<columns::LatestBlockNumber>()
                .get(&String::new())
                .unwrap()
                .is_none());
            assert!(store.get_block_by_number(&U256::zero()).unwrap().is_none());
            assert!(store.get_block_by_hash(&b0_hash).unwrap().is_none());
            assert!(store.get_transaction_by_hash(&tx0.hash()).unwrap().is_none());
            assert!(store.get_receipt(&tx0.hash()).unwrap().is_none());
            assert!(store.get_logs(&U256::zero()).unwrap().is_none());
            assert!(store
                .column::<columns::BlockDeployedCodeHashes>()
                .get(&(U256::zero(), shared_addr))
                .unwrap()
                .is_none());
            assert_eq!(
                store
                    .get_code_by_hash(shared_addr, &shared_code_hash)
                    .unwrap()
                    .unwrap(),
                shared_code
            );

            // Second disconnect on empty store remains a no-op
            store.disconnect_latest_block().unwrap();
            assert!(store.get_latest_block().unwrap().is_none());
        }

        // Reopen after genesis disconnect and verify LatestBlockNumber stays deleted
        {
            let store = BlockStore::new(&dir).expect("reopen BlockStore after genesis disconnect");
            assert!(store.get_latest_block().unwrap().is_none());
            assert!(store
                .column::<columns::LatestBlockNumber>()
                .get(&String::new())
                .unwrap()
                .is_none());
            assert!(store.get_block_by_number(&U256::zero()).unwrap().is_none());
        }

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn commit_block_atomic_multi_cf_rollback_and_reopen() {
        let dir = std::env::temp_dir().join(format!(
            "ain_evm_block_store_commit_block_test_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("create temp dir");

        let tx0 = sample_tx(0, 0x100);
        let block0 = sample_block(0, H256::zero(), vec![tx0.clone()]);
        let b0_hash = block0.header.hash();
        let rec0 = sample_receipt(&tx0, &block0, 0);
        let addr0 = H160::from_low_u64_be(0x1001);
        let code0_hash = H256::from_low_u64_be(0xc000);
        let code0 = vec![0x60, 0x00];
        let mut logs0 = HashMap::new();
        logs0.insert(addr0, vec![sample_log(tx0.hash(), &block0, addr0, 0)]);

        // Block 1 has no logs (verifies AddressLogsMap is not written when empty)
        let tx1 = sample_tx(1, 0x200);
        let block1 = sample_block(1, b0_hash, vec![tx1.clone()]);
        let b1_hash = block1.header.hash();
        let rec1 = sample_receipt(&tx1, &block1, 0);

        // Block 2 has logs across 2 addresses and deployed codes at non-zero addresses
        let tx2 = sample_tx(2, 0x300);
        let block2 = sample_block(2, b1_hash, vec![tx2.clone()]);
        let b2_hash = block2.header.hash();
        let rec2 = sample_receipt(&tx2, &block2, 0);
        let addr2_a = H160::from_low_u64_be(0x2002);
        let code2_a_hash = H256::from_low_u64_be(0xc002);
        let code2_a = vec![0x60, 0x02];
        let addr2_b = H160::repeat_byte(0xfe);
        let code2_b_hash = H256::from_low_u64_be(0xc003);
        let code2_b = vec![0x60, 0x03];
        let mut logs2 = HashMap::new();
        logs2.insert(addr2_a, vec![sample_log(tx2.hash(), &block2, addr2_a, 0)]);
        logs2.insert(addr2_b, vec![sample_log(tx2.hash(), &block2, addr2_b, 1)]);

        {
            let store = BlockStore::new(&dir).expect("open BlockStore");
            store
                .commit_block(
                    &block0,
                    &[rec0],
                    &logs0,
                    &[(addr0, code0_hash, code0.clone())],
                )
                .unwrap();
            store
                .commit_block(&block1, &[rec1], &HashMap::new(), &[])
                .unwrap();
            store
                .commit_block(
                    &block2,
                    &[rec2],
                    &logs2,
                    &[
                        (addr2_a, code2_a_hash, code2_a.clone()),
                        (addr2_b, code2_b_hash, code2_b.clone()),
                    ],
                )
                .unwrap();
        }

        // Reopen and verify all 8 data CFs persisted across reopen
        {
            let store = BlockStore::new(&dir).expect("reopen BlockStore after commit_block");
            assert_eq!(store.get_latest_block().unwrap().unwrap().header.hash(), b2_hash);
            assert_eq!(store.get_block_by_number(&U256::zero()).unwrap().unwrap().header.hash(), b0_hash);
            assert_eq!(store.get_block_by_number(&U256::from(1)).unwrap().unwrap().header.hash(), b1_hash);
            assert_eq!(store.get_block_by_hash(&b2_hash).unwrap().unwrap().header.number, U256::from(2));
            assert_eq!(store.get_transaction_by_hash(&tx2.hash()).unwrap().unwrap().hash(), tx2.hash());
            assert_eq!(store.get_receipt(&tx2.hash()).unwrap().unwrap().block_hash, b2_hash);
            assert!(store.get_logs(&U256::from(1)).unwrap().is_none());
            assert_eq!(store.get_logs(&U256::from(2)).unwrap().unwrap().len(), 2);
            assert_eq!(store.get_code_by_hash(addr2_a, &code2_a_hash).unwrap().unwrap(), code2_a);
            assert_eq!(store.get_code_by_hash(addr2_b, &code2_b_hash).unwrap().unwrap(), code2_b);

            let deployed_cf = store.column::<columns::BlockDeployedCodeHashes>();
            assert_eq!(deployed_cf.get(&(U256::zero(), addr0)).unwrap(), Some(code0_hash));
            assert_eq!(deployed_cf.get(&(U256::from(2), addr2_a)).unwrap(), Some(code2_a_hash));
            assert_eq!(deployed_cf.get(&(U256::from(2), addr2_b)).unwrap(), Some(code2_b_hash));

            // Multi-block rollback: disconnect 2 -> 1 -> 0
            store.disconnect_latest_block().unwrap();
            assert_eq!(store.get_latest_block().unwrap().unwrap().header.hash(), b1_hash);
            assert!(store.get_block_by_number(&U256::from(2)).unwrap().is_none());
            assert!(store.get_block_by_hash(&b2_hash).unwrap().is_none());
            assert!(store.get_transaction_by_hash(&tx2.hash()).unwrap().is_none());
            assert!(store.get_receipt(&tx2.hash()).unwrap().is_none());
            assert!(store.get_logs(&U256::from(2)).unwrap().is_none());
            assert!(deployed_cf.get(&(U256::from(2), addr2_a)).unwrap().is_none());
            assert!(deployed_cf.get(&(U256::from(2), addr2_b)).unwrap().is_none());
            // AddressCodeMap entries retained
            assert_eq!(store.get_code_by_hash(addr2_a, &code2_a_hash).unwrap().unwrap(), code2_a);
            assert_eq!(store.get_code_by_hash(addr2_b, &code2_b_hash).unwrap().unwrap(), code2_b);

            store.disconnect_latest_block().unwrap();
            assert_eq!(store.get_latest_block().unwrap().unwrap().header.hash(), b0_hash);
            assert!(store.get_block_by_number(&U256::from(1)).unwrap().is_none());
            assert!(store.get_transaction_by_hash(&tx1.hash()).unwrap().is_none());
            assert!(store.get_receipt(&tx1.hash()).unwrap().is_none());

            // Disconnect genesis block 0 -> deletes LatestBlockNumber and block 0 deployed-code index
            store.disconnect_latest_block().unwrap();
            assert!(store.get_latest_block().unwrap().is_none());
            assert!(store
                .column::<columns::LatestBlockNumber>()
                .get(&String::new())
                .unwrap()
                .is_none());
            assert!(deployed_cf.get(&(U256::zero(), addr0)).unwrap().is_none());
            assert_eq!(store.get_code_by_hash(addr0, &code0_hash).unwrap().unwrap(), code0);
        }

        // Reopen and verify empty tip persisted
        {
            let store = BlockStore::new(&dir).expect("reopen BlockStore after full rollback");
            assert!(store.get_latest_block().unwrap().is_none());
            assert!(store
                .column::<columns::LatestBlockNumber>()
                .get(&String::new())
                .unwrap()
                .is_none());
        }

        let _ = std::fs::remove_dir_all(&dir);
    }
}
