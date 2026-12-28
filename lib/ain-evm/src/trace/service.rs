use std::{cell::RefCell, num::NonZeroUsize, rc::Rc, sync::Arc};

use anyhow::format_err;
use ethereum::{AccessList, BlockAny};
use ethereum_types::{H160, H256, U256};
use log::debug;
use lru::LruCache;
use parking_lot::Mutex;

use crate::{
    backend::{EVMBackend, Overlay, Vicinity},
    block::INITIAL_BASE_FEE,
    core::EthCallArgs,
    executor::{AinExecutor, ExecutorContext},
    storage::{traits::BlockStorage, Storage},
    trace::{
        formatters::{
            Blockscout as BlockscoutFormatter, CallTracer as CallTracerFormatter,
            Raw as RawFormatter, ResponseFormatter,
        },
        get_dst20_system_tx_trace, listeners,
        types::single::{TraceType, TracerInput, TransactionTrace},
        EvmTracer,
    },
    transaction::{
        system::{DeployContractData, ExecuteTx, SystemTx, UpdateContractNameData},
        SignedTx,
    },
    trie::{TrieDBStore, GENESIS_STATE_ROOT},
    Result,
};

// The default LRU cache size
const TRACER_TX_LRU_CACHE_DEFAULT_SIZE: usize = 10_000;
const TRACER_BLOCK_LRU_CACHE_DEFAULT_SIZE: usize = 1_000;

pub struct AccessListInfo {
    pub access_list: AccessList,
    pub gas_used: U256,
}
pub struct TraceCache {
    tx_cache: LruCache<(H256, TracerInput), TransactionTrace>,
    block_cache: LruCache<(H256, TracerInput), Vec<(H256, TransactionTrace)>>,
}

pub struct TracerService {
    trie_store: Arc<TrieDBStore>,
    storage: Arc<Storage>,
    tracer_cache: Mutex<TraceCache>,
}

/// Tracer service methods
impl TracerService {
    pub fn new(trie_store: Arc<TrieDBStore>, storage: Arc<Storage>) -> Self {
        Self {
            trie_store,
            storage,
            tracer_cache: Mutex::new(TraceCache {
                tx_cache: LruCache::new(
                    NonZeroUsize::new(TRACER_TX_LRU_CACHE_DEFAULT_SIZE).unwrap(),
                ),
                block_cache: LruCache::new(
                    NonZeroUsize::new(TRACER_BLOCK_LRU_CACHE_DEFAULT_SIZE).unwrap(),
                ),
            }),
        }
    }

    pub fn trace_transaction(
        &self,
        tx: &SignedTx,
        block_number: U256,
        tracer_params: (TracerInput, TraceType),
        raw_max_memory_usage: usize,
    ) -> Result<TransactionTrace> {
        if let Some(res) = self.get_tx_trace((tx.hash(), tracer_params.0)) {
            return Ok(res);
        }

        // Backend state to start the tx replay should be at the end of the previous block
        let start_block_number = block_number.checked_sub(U256::one());
        let mut backend = self
            .get_backend_from_block(start_block_number, None, None, None)
            .map_err(|e| format_err!("Could not restore backend {}", e))?;
        let trace_block = self
            .storage
            .get_block_by_number(&block_number)?
            .ok_or(format_err!("Block number {:x?} not found", block_number))?;
        backend.update_vicinity_from_header(trace_block.header.clone());
        let base_fee = trace_block.header.base_fee;
        let replay_txs: Vec<_> = trace_block
            .transactions
            .into_iter()
            .flat_map(SignedTx::try_from)
            .collect();
        let txs_data = ain_cpp_imports::get_evm_system_txs_from_block(
            trace_block.header.hash().to_fixed_bytes(),
        );
        if replay_txs.len() != txs_data.len() {
            return Err(format_err!("Cannot replay tx, DVM and EVM block state mismatch.").into());
        }

        for (idx, replay_tx) in replay_txs.iter().enumerate() {
            let tx_data = &txs_data[idx];
            let exec_tx = ExecuteTx::from_tx_data(tx_data.clone(), replay_tx.clone())?;
            if tx.hash() == replay_tx.hash() {
                let res = self.execute_tx_with_tracer(
                    &mut backend,
                    exec_tx,
                    tracer_params,
                    raw_max_memory_usage,
                    base_fee,
                )?;
                // Add tracer to cache
                self.cache_tx_trace((tx.hash(), tracer_params.0), res.clone());
                return Ok(res);
            }
            AinExecutor::new(&mut backend).execute_tx(exec_tx, base_fee, None)?;
        }
        Err(format_err!("Cannot replay tx, does not exist in block.").into())
    }

    pub fn trace_call(
        &self,
        arguments: EthCallArgs,
        overlay: Option<Overlay>,
        tracer_params: (TracerInput, TraceType),
        raw_max_memory_usage: usize,
    ) -> Result<TransactionTrace> {
        let EthCallArgs {
            caller,
            to,
            value,
            data,
            gas_limit,
            gas_price,
            access_list,
            block_number,
        } = arguments;
        let mut backend = self
            .get_backend_from_block(Some(block_number), Some(caller), Some(gas_price), overlay)
            .map_err(|e| format_err!("Could not restore backend {}", e))?;
        let block_gas_limit = u64::try_from(backend.vicinity.block_gas_limit).unwrap_or(u64::MAX);
        let gas_limit = gas_limit.min(block_gas_limit);
        let ctx = ExecutorContext {
            caller,
            to,
            value,
            data,
            gas_limit,
            access_list,
        };
        self.call_with_tracer(&mut backend, ctx, tracer_params, raw_max_memory_usage)
    }

    pub fn trace_block(
        &self,
        trace_block: BlockAny,
        tracer_params: (TracerInput, TraceType),
        raw_max_memory_usage: usize,
    ) -> Result<Vec<(H256, TransactionTrace)>> {
        let block_hash = trace_block.header.hash();
        if let Some(res) = self.get_block_trace((block_hash, tracer_params.0)) {
            return Ok(res);
        }

        // Backend state to start the tx replay should be at the end of the previous block
        let start_block_number = trace_block.header.number.checked_sub(U256::one());
        let mut backend = self
            .get_backend_from_block(start_block_number, None, None, None)
            .map_err(|e| format_err!("Could not restore backend {}", e))?;
        backend.update_vicinity_from_header(trace_block.header.clone());
        let base_fee = trace_block.header.base_fee;
        let replay_txs: Vec<_> = trace_block
            .transactions
            .into_iter()
            .flat_map(SignedTx::try_from)
            .collect();
        let txs_data = ain_cpp_imports::get_evm_system_txs_from_block(
            trace_block.header.hash().to_fixed_bytes(),
        );
        if replay_txs.len() != txs_data.len() {
            return Err(format_err!("Cannot replay tx, DVM and EVM block state mismatch.").into());
        }

        let mut res = vec![];
        for (idx, replay_tx) in replay_txs.iter().enumerate() {
            let tx_data = &txs_data[idx];
            let exec_tx = ExecuteTx::from_tx_data(tx_data.clone(), replay_tx.clone())?;
            let trace = if let Some(trace) = self.get_tx_trace((replay_tx.hash(), tracer_params.0))
            {
                AinExecutor::new(&mut backend).execute_tx(exec_tx, base_fee, None)?;
                trace
            } else {
                let trace = self.execute_tx_with_tracer(
                    &mut backend,
                    exec_tx,
                    tracer_params,
                    raw_max_memory_usage,
                    base_fee,
                )?;
                self.cache_tx_trace((replay_tx.hash(), tracer_params.0), trace.clone());
                trace
            };
            res.push((replay_tx.hash(), trace));
        }
        self.cache_block_trace((block_hash, tracer_params.0), res.clone());
        Ok(res)
    }

    pub fn create_access_list(&self, arguments: EthCallArgs) -> Result<AccessListInfo> {
        let EthCallArgs {
            caller,
            to,
            value,
            data,
            gas_limit,
            gas_price,
            access_list,
            block_number,
        } = arguments;
        let mut backend = self
            .get_backend_from_block(Some(block_number), Some(caller), Some(gas_price), None)
            .map_err(|e| format_err!("Could not restore backend {}", e))?;
        let block_gas_limit = u64::try_from(backend.vicinity.block_gas_limit).unwrap_or(u64::MAX);
        let gas_limit = gas_limit.min(block_gas_limit);
        let ctx = ExecutorContext {
            caller,
            to,
            value,
            data,
            gas_limit,
            access_list,
        };
        let al = self.call_with_access_list_tracer(&mut backend, ctx);

        // Re-execute call to get gas usage
        let mut backend = self
            .get_backend_from_block(Some(block_number), Some(caller), Some(gas_price), None)
            .map_err(|e| format_err!("Could not restore backend {}", e))?;
        let gas_used = AinExecutor::new(&mut backend)
            .call(ExecutorContext {
                caller,
                to,
                value,
                data,
                gas_limit,
                access_list: al.clone(),
            })
            .used_gas;
        Ok(AccessListInfo {
            access_list: al,
            gas_used: U256::from(gas_used),
        })
    }
}

/// Internal tracer service state methods
impl TracerService {
    /// Wraps system tx execution with EVMTracer
    fn execute_tx_with_tracer(
        &self,
        backend: &mut EVMBackend,
        exec_tx: ExecuteTx,
        tracer_params: (TracerInput, TraceType),
        raw_max_memory_usage: usize,
        base_fee: U256,
    ) -> Result<TransactionTrace> {
        let tx = exec_tx.clone();
        let system_tx = match tx {
            ExecuteTx::SystemTx(_) => true,
            ExecuteTx::SignedTx(_) => false,
        };
        let f = move || AinExecutor::new(backend).execute_tx(exec_tx, base_fee, None);

        let res = match tracer_params.1 {
            TraceType::Raw {
                disable_storage,
                disable_memory,
                disable_stack,
            } => {
                let listener = Rc::new(RefCell::new(listeners::Raw::new(
                    disable_storage,
                    disable_memory,
                    disable_stack,
                    raw_max_memory_usage,
                )));
                let tracer = EvmTracer::new(Rc::clone(&listener));
                let tx_res = tracer.trace(f)?;
                listener.borrow_mut().finish_transaction(
                    !tx_res.exec_flag,
                    u64::try_from(tx_res.used_gas).unwrap_or(u64::MAX),
                );
                RawFormatter::format(listener, system_tx).ok_or_else(|| {
                    format_err!(
                        "replayed transaction generated too much data. \
                        try disabling memory or storage?"
                    )
                })?
            }
            TraceType::CallList => {
                let listener = Rc::new(RefCell::new(listeners::CallList::default()));
                let tracer = EvmTracer::new(Rc::clone(&listener));
                tracer.trace(f)?;
                listener.borrow_mut().finish_transaction();
                match tracer_params.0 {
                    TracerInput::Blockscout => BlockscoutFormatter::format(listener, system_tx),
                    TracerInput::CallTracer => CallTracerFormatter::format(listener, system_tx)
                        .and_then(|mut response| response.pop()),
                    _ => return Err(format_err!("failed to resolve tracer format").into()),
                }
                .ok_or_else(|| format_err!("trace result is empty"))?
            }
        };

        match tx {
            ExecuteTx::SystemTx(SystemTx::DeployContract(DeployContractData {
                address, ..
            })) => get_dst20_system_tx_trace(address, tracer_params),
            ExecuteTx::SystemTx(SystemTx::UpdateContractName(UpdateContractNameData {
                address,
                ..
            })) => get_dst20_system_tx_trace(address, tracer_params),
            _ => Ok(res),
        }
    }

    /// Wraps eth read-only call with tracer
    fn call_with_tracer(
        &self,
        backend: &mut EVMBackend,
        ctx: ExecutorContext,
        tracer_params: (TracerInput, TraceType),
        raw_max_memory_usage: usize,
    ) -> Result<TransactionTrace> {
        let f = move || AinExecutor::new(backend).call(ctx);
        let res = match tracer_params.1 {
            TraceType::Raw {
                disable_storage,
                disable_memory,
                disable_stack,
            } => {
                let listener = Rc::new(RefCell::new(listeners::Raw::new(
                    disable_storage,
                    disable_memory,
                    disable_stack,
                    raw_max_memory_usage,
                )));
                let tracer = EvmTracer::new(Rc::clone(&listener));
                let tx_res = tracer.trace(f);
                listener
                    .borrow_mut()
                    .finish_transaction(!tx_res.exit_reason.is_succeed(), tx_res.used_gas);
                RawFormatter::format(listener, false).ok_or_else(|| {
                    format_err!(
                        "replayed transaction generated too much data. \
                        try disabling memory or storage?"
                    )
                })?
            }
            TraceType::CallList => {
                let listener = Rc::new(RefCell::new(listeners::CallList::default()));
                let tracer = EvmTracer::new(Rc::clone(&listener));
                tracer.trace(f);
                listener.borrow_mut().finish_transaction();
                match tracer_params.0 {
                    TracerInput::Blockscout => BlockscoutFormatter::format(listener, false),
                    TracerInput::CallTracer => CallTracerFormatter::format(listener, false)
                        .and_then(|mut response| response.pop()),
                    _ => return Err(format_err!("failed to resolve tracer format").into()),
                }
                .ok_or_else(|| format_err!("trace result is empty"))?
            }
        };
        Ok(res)
    }

    /// Wraps eth read-only call with access list tracer
    fn call_with_access_list_tracer(
        &self,
        backend: &mut EVMBackend,
        ctx: ExecutorContext,
    ) -> AccessList {
        let f = move || AinExecutor::new(backend).call(ctx);
        let listener = Rc::new(RefCell::new(listeners::AccessList::default()));
        let tracer = EvmTracer::new(Rc::clone(&listener));
        tracer.trace(f);
        let res = listener.borrow_mut().finish_transaction();
        res
    }

    fn get_backend_from_block(
        &self,
        block_number: Option<U256>,
        caller: Option<H160>,
        gas_price: Option<U256>,
        overlay: Option<Overlay>,
    ) -> Result<EVMBackend> {
        let (state_root, vicinity) = if let Some(block_number) = block_number {
            let block_header = self
                .storage
                .get_block_by_number(&block_number)?
                .map(|block| block.header)
                .ok_or(format_err!("Block number {:x?} not found", block_number))?;
            let state_root = block_header.state_root;
            debug!(
                "Calling EVM at block number : {:#x}, state_root : {:#x}",
                block_number, state_root
            );

            let mut vicinity = Vicinity::from(block_header);
            if let Some(gas_price) = gas_price {
                vicinity.gas_price = gas_price;
            }
            if let Some(caller) = caller {
                vicinity.origin = caller;
            }
            debug!("Vicinity: {:?}", vicinity);
            (state_root, vicinity)
        } else {
            // Handle edge case of no genesis block
            let block_gas_limit =
                U256::from(ain_cpp_imports::get_attribute_values(None).block_gas_limit);
            let vicinity: Vicinity = Vicinity {
                block_number: U256::zero(),
                block_gas_limit,
                block_base_fee_per_gas: INITIAL_BASE_FEE,
                ..Vicinity::default()
            };
            (GENESIS_STATE_ROOT, vicinity)
        };
        EVMBackend::from_root(
            state_root,
            Arc::clone(&self.trie_store),
            Arc::clone(&self.storage),
            vicinity,
            overlay,
        )
    }

    fn get_tx_trace(&self, key: (H256, TracerInput)) -> Option<TransactionTrace> {
        let mut cache = self.tracer_cache.lock();
        cache.tx_cache.get(&key).cloned()
    }

    fn get_block_trace(&self, key: (H256, TracerInput)) -> Option<Vec<(H256, TransactionTrace)>> {
        let mut cache = self.tracer_cache.lock();
        cache.block_cache.get(&key).cloned()
    }

    fn cache_tx_trace(&self, key: (H256, TracerInput), trace_tx: TransactionTrace) {
        let mut cache = self.tracer_cache.lock();
        cache.tx_cache.put(key, trace_tx);
    }

    fn cache_block_trace(
        &self,
        key: (H256, TracerInput),
        block_trace: Vec<(H256, TransactionTrace)>,
    ) {
        let mut cache = self.tracer_cache.lock();
        cache.block_cache.put(key, block_trace);
    }
}

#[cfg(test)]
mod tests {
    use std::{
        collections::{BTreeMap, HashMap},
        path::PathBuf,
        sync::{
            atomic::{AtomicU64, Ordering},
            Arc,
        },
    };

    use ethereum::{
        Account, Block, BlockAny, PartialHeader, TransactionAction, TransactionSignature,
        TransactionV2,
    };
    use ethereum_types::{Bloom, H160, H256, U256};
    use evm::backend::Basic;

    use super::TracerService;
    use crate::{
        backend::{EVMBackend, Overlay, Vicinity},
        core::EthCallArgs,
        storage::{traits::BlockStorage, Storage},
        trace::types::single::{Call, TraceType, TracerInput, TransactionTrace},
        transaction::{system::ExecuteTx, LegacyUnsignedTransaction, SignedTx},
        trie::GENESIS_STATE_ROOT,
    };

    static STORAGE_COUNTER: AtomicU64 = AtomicU64::new(0);

    // PUSH1 0x2a, PUSH1 0x00, SSTORE, PUSH1 0x00, SLOAD, PUSH1 0x00, MSTORE, PUSH1 0x20, PUSH1 0x00, RETURN
    const CONTRACT_SSTORE_RETURN: &[u8] = &[
        0x60, 0x2a, 0x60, 0x00, 0x55, 0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00,
        0xf3,
    ];

    // PUSH1 0x00, PUSH1 0x00, REVERT
    const CONTRACT_REVERT: &[u8] = &[0x60, 0x00, 0x60, 0x00, 0xfd];

    // PUSH1 0x00, SLOAD, PUSH1 0x00, MSTORE, PUSH1 0x20, PUSH1 0x00, RETURN
    const CONTRACT_SLOAD_RETURN: &[u8] = &[
        0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
    ];

    struct TestTracerHarness {
        _guard: parking_lot::MutexGuard<'static, ()>,
        trie_store: Arc<crate::trie::TrieDBStore>,
        storage: Arc<Storage>,
        tracer: TracerService,
        storage_dir: PathBuf,
    }

    impl Drop for TestTracerHarness {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.storage_dir);
        }
    }

    impl TestTracerHarness {
        fn new() -> Self {
            let guard = crate::evm_unit_tests::vsdb_lock();
            let trie_store = crate::evm_unit_tests::test_trie_store();
            let id = STORAGE_COUNTER.fetch_add(1, Ordering::SeqCst);
            let storage_dir = std::env::temp_dir().join(format!(
                "ain_evm_trace_service_tests_{}_{}",
                std::process::id(),
                id
            ));
            let _ = std::fs::remove_dir_all(&storage_dir);
            std::fs::create_dir_all(&storage_dir).expect("create temp storage dir");
            let storage = Arc::new(Storage::new(&storage_dir).expect("create storage"));
            let tracer = TracerService::new(Arc::clone(&trie_store), Arc::clone(&storage));
            Self {
                _guard: guard,
                trie_store,
                storage,
                tracer,
                storage_dir,
            }
        }

        fn commit_accounts(&self, accounts: Vec<(H160, Basic, Option<Vec<u8>>)>) -> H256 {
            let mut backend = EVMBackend::from_root(
                GENESIS_STATE_ROOT,
                Arc::clone(&self.trie_store),
                Arc::clone(&self.storage),
                Vicinity::default(),
                None,
            )
            .expect("from_root");
            for (addr, basic, code) in accounts {
                backend
                    .apply(addr, Some(basic), code, BTreeMap::new(), false)
                    .expect("apply account");
            }
            let root = backend.commit(false).expect("commit");
            for (address, code_hash, code) in backend.take_deployed_codes() {
                self.storage
                    .put_code(U256::zero(), address, code_hash, code)
                    .expect("put_code");
            }
            root
        }

        fn store_block(&self, number: u64, parent_hash: H256, state_root: H256) -> BlockAny {
            let header = PartialHeader {
                parent_hash,
                beneficiary: H160::from_low_u64_be(0xfe),
                state_root,
                receipts_root: H256::zero(),
                logs_bloom: Bloom::default(),
                difficulty: U256::zero(),
                number: U256::from(number),
                gas_limit: U256::from(30_000_000u64),
                gas_used: U256::zero(),
                timestamp: 1_700_000_000 + number * 30,
                extra_data: Vec::new(),
                mix_hash: H256::zero(),
                nonce: Default::default(),
                base_fee: U256::from(1_000_000_000u64),
            };
            let block = Block::new(header, Vec::new(), Vec::new());
            self.storage.put_block(&block).expect("put_block");
            block
        }
    }

    fn signed_call_tx(secret_key: [u8; 32], nonce: u64, to: H160) -> SignedTx {
        let unsigned = LegacyUnsignedTransaction {
            nonce: U256::from(nonce),
            gas_price: U256::from(10_000_000_000u64),
            gas_limit: U256::from(500_000u64),
            action: TransactionAction::Call(to),
            value: U256::zero(),
            input: Vec::new(),
            sig: TransactionSignature::new(27, H256::from_low_u64_be(1), H256::from_low_u64_be(1))
                .unwrap(),
        };
        let signed = unsigned.sign_with_chain_id(&secret_key, 1127).unwrap();
        SignedTx::try_from(TransactionV2::Legacy(signed)).unwrap()
    }

    #[test]
    fn trace_call_covers_raw_call_tracer_blockscout_overlay_and_errors() {
        let harness = TestTracerHarness::new();
        let caller = H160::from_low_u64_be(0x1001);
        let contract = H160::from_low_u64_be(0x2002);
        let revert_contract = H160::from_low_u64_be(0x3003);

        let root = harness.commit_accounts(vec![
            (
                caller,
                Basic {
                    balance: U256::from(10_000_000_000_000_000_000u128),
                    nonce: U256::zero(),
                },
                None,
            ),
            (
                contract,
                Basic::default(),
                Some(CONTRACT_SSTORE_RETURN.to_vec()),
            ),
            (
                revert_contract,
                Basic::default(),
                Some(CONTRACT_REVERT.to_vec()),
            ),
        ]);
        harness.store_block(0, H256::zero(), root);

        let make_args = |to: H160, block_number: u64| EthCallArgs {
            caller,
            to: Some(to),
            value: U256::zero(),
            data: &[],
            gas_limit: 500_000,
            gas_price: U256::from(1_000_000_000u64),
            access_list: Vec::new(),
            block_number: U256::from(block_number),
        };

        // 1. Raw trace with full stack/memory/storage capture
        let raw_full = harness
            .tracer
            .trace_call(
                make_args(contract, 0),
                None,
                (
                    TracerInput::None,
                    TraceType::Raw {
                        disable_storage: false,
                        disable_memory: false,
                        disable_stack: false,
                    },
                ),
                10 * 1024 * 1024,
            )
            .expect("raw full trace_call");
        match raw_full {
            TransactionTrace::Raw {
                gas,
                failed,
                return_value,
                struct_logs,
            } => {
                assert!(!failed);
                assert!(gas > U256::zero());
                assert_eq!(return_value.len(), 32);
                assert_eq!(return_value[31], 0x2a);
                assert!(!struct_logs.is_empty());
            }
            other => panic!("expected Raw trace, got {other:?}"),
        }

        // 2. Raw trace on reverting contract reports failed = true
        let raw_revert = harness
            .tracer
            .trace_call(
                make_args(revert_contract, 0),
                None,
                (
                    TracerInput::None,
                    TraceType::Raw {
                        disable_storage: true,
                        disable_memory: true,
                        disable_stack: true,
                    },
                ),
                10 * 1024 * 1024,
            )
            .expect("raw revert trace_call");
        assert!(matches!(
            raw_revert,
            TransactionTrace::Raw { failed: true, .. }
        ));

        // 3. Raw trace exceeding max memory usage returns an error
        let mem_err = harness
            .tracer
            .trace_call(
                make_args(contract, 0),
                None,
                (
                    TracerInput::None,
                    TraceType::Raw {
                        disable_storage: false,
                        disable_memory: false,
                        disable_stack: false,
                    },
                ),
                1,
            )
            .unwrap_err();
        assert!(mem_err.to_string().contains("generated too much data"));

        // 4. CallTracer formatter
        let call_tracer = harness
            .tracer
            .trace_call(
                make_args(contract, 0),
                None,
                (TracerInput::CallTracer, TraceType::CallList),
                10 * 1024 * 1024,
            )
            .expect("callTracer trace_call");
        assert!(matches!(
            call_tracer,
            TransactionTrace::CallListNested(Call::CallTracer(_))
        ));

        // 5. Blockscout formatter
        let blockscout = harness
            .tracer
            .trace_call(
                make_args(contract, 0),
                None,
                (TracerInput::Blockscout, TraceType::CallList),
                10 * 1024 * 1024,
            )
            .expect("blockscout trace_call");
        assert!(matches!(blockscout, TransactionTrace::CallList(ref v) if !v.is_empty()));

        // 6. Invalid TracerInput with TraceType::CallList returns error
        let fmt_err = harness
            .tracer
            .trace_call(
                make_args(contract, 0),
                None,
                (TracerInput::None, TraceType::CallList),
                10 * 1024 * 1024,
            )
            .unwrap_err();
        assert!(fmt_err
            .to_string()
            .contains("failed to resolve tracer format"));

        // 7. State overlay overrides contract code and storage
        let mut storage_map = HashMap::new();
        storage_map.insert(H256::zero(), H256::from_low_u64_be(0x7f));
        let mut overlay = Overlay::new();
        overlay.apply(
            contract,
            Account {
                nonce: U256::zero(),
                balance: U256::zero(),
                storage_root: H256::zero(),
                code_hash: H256::zero(),
            },
            Some(CONTRACT_SLOAD_RETURN.to_vec()),
            storage_map,
            true,
        );
        let overlay_trace = harness
            .tracer
            .trace_call(
                make_args(contract, 0),
                Some(overlay),
                (
                    TracerInput::None,
                    TraceType::Raw {
                        disable_storage: false,
                        disable_memory: false,
                        disable_stack: false,
                    },
                ),
                10 * 1024 * 1024,
            )
            .expect("overlay trace_call");
        match overlay_trace {
            TransactionTrace::Raw {
                failed,
                return_value,
                ..
            } => {
                assert!(!failed);
                assert_eq!(return_value.len(), 32);
                assert_eq!(return_value[31], 0x7f);
            }
            other => panic!("expected Raw trace, got {other:?}"),
        }

        // 8. Missing block number returns restore backend error
        let missing_err = harness
            .tracer
            .trace_call(
                make_args(contract, 99),
                None,
                (TracerInput::CallTracer, TraceType::CallList),
                10 * 1024 * 1024,
            )
            .unwrap_err();
        assert!(missing_err
            .to_string()
            .contains("Could not restore backend"));
    }

    #[test]
    fn create_access_list_records_storage_slots_and_handles_missing_block() {
        let harness = TestTracerHarness::new();
        let caller = H160::from_low_u64_be(0x1001);
        let contract = H160::from_low_u64_be(0x2002);

        let root = harness.commit_accounts(vec![
            (
                caller,
                Basic {
                    balance: U256::from(10_000_000_000_000_000_000u128),
                    nonce: U256::zero(),
                },
                None,
            ),
            (
                contract,
                Basic::default(),
                Some(CONTRACT_SSTORE_RETURN.to_vec()),
            ),
        ]);
        harness.store_block(0, H256::zero(), root);

        let info = harness
            .tracer
            .create_access_list(EthCallArgs {
                caller,
                to: Some(contract),
                value: U256::zero(),
                data: &[],
                gas_limit: 500_000,
                gas_price: U256::from(1_000_000_000u64),
                access_list: Vec::new(),
                block_number: U256::zero(),
            })
            .expect("create_access_list");

        assert!(info.gas_used > U256::zero());
        assert!(info
            .access_list
            .iter()
            .any(|item| item.address == contract && item.storage_keys.contains(&H256::zero())));

        let err = harness
            .tracer
            .create_access_list(EthCallArgs {
                caller,
                to: Some(contract),
                value: U256::zero(),
                data: &[],
                gas_limit: 500_000,
                gas_price: U256::from(1_000_000_000u64),
                access_list: Vec::new(),
                block_number: U256::from(42u64),
            })
            .err()
            .expect("missing block should error");
        assert!(err.to_string().contains("Could not restore backend"));
    }

    #[test]
    fn execute_tx_with_tracer_covers_signed_tx_paths() {
        let harness = TestTracerHarness::new();
        let contract = H160::from_low_u64_be(0x2002);
        let secret_key = [0x11u8; 32];
        let signed_tx = signed_call_tx(secret_key, 0, contract);
        let sender = signed_tx.sender;

        let root = harness.commit_accounts(vec![
            (
                sender,
                Basic {
                    balance: U256::from(10_000_000_000_000_000_000u128),
                    nonce: U256::zero(),
                },
                None,
            ),
            (
                contract,
                Basic::default(),
                Some(CONTRACT_SSTORE_RETURN.to_vec()),
            ),
        ]);
        harness.store_block(0, H256::zero(), root);
        let base_fee = U256::from(1_000_000_000u64);

        // Raw trace of signed tx
        let mut backend = harness
            .tracer
            .get_backend_from_block(Some(U256::zero()), None, None, None)
            .unwrap();
        let raw = harness
            .tracer
            .execute_tx_with_tracer(
                &mut backend,
                ExecuteTx::SignedTx(Box::new(signed_tx.clone())),
                (
                    TracerInput::None,
                    TraceType::Raw {
                        disable_storage: false,
                        disable_memory: false,
                        disable_stack: false,
                    },
                ),
                10 * 1024 * 1024,
                base_fee,
            )
            .expect("raw execute_tx_with_tracer");
        assert!(matches!(raw, TransactionTrace::Raw { failed: false, .. }));

        // Raw trace exceeding memory limit
        let mut backend = harness
            .tracer
            .get_backend_from_block(Some(U256::zero()), None, None, None)
            .unwrap();
        let err = harness
            .tracer
            .execute_tx_with_tracer(
                &mut backend,
                ExecuteTx::SignedTx(Box::new(signed_tx.clone())),
                (
                    TracerInput::None,
                    TraceType::Raw {
                        disable_storage: false,
                        disable_memory: false,
                        disable_stack: false,
                    },
                ),
                1,
                base_fee,
            )
            .unwrap_err();
        assert!(err.to_string().contains("generated too much data"));

        // CallTracer & Blockscout & invalid tracer on signed tx
        for (input, expect_ok) in [
            (TracerInput::CallTracer, true),
            (TracerInput::Blockscout, true),
            (TracerInput::None, false),
        ] {
            let mut backend = harness
                .tracer
                .get_backend_from_block(Some(U256::zero()), None, None, None)
                .unwrap();
            let res = harness.tracer.execute_tx_with_tracer(
                &mut backend,
                ExecuteTx::SignedTx(Box::new(signed_tx.clone())),
                (input, TraceType::CallList),
                10 * 1024 * 1024,
                base_fee,
            );
            assert_eq!(res.is_ok(), expect_ok);
        }
    }

    #[test]
    fn trace_transaction_and_trace_block_cache_and_missing_block_paths() {
        let harness = TestTracerHarness::new();
        let block0 = harness.store_block(0, H256::zero(), GENESIS_STATE_ROOT);
        let signed_tx = signed_call_tx([0x22u8; 32], 0, H160::from_low_u64_be(0x2002));

        let cached_trace = TransactionTrace::Raw {
            gas: U256::from(21_000u64),
            failed: false,
            return_value: vec![1, 2, 3],
            struct_logs: vec![],
        };

        // Pre-populate tx cache -> trace_transaction returns cached result directly
        harness
            .tracer
            .cache_tx_trace((signed_tx.hash(), TracerInput::None), cached_trace.clone());
        let hit = harness
            .tracer
            .trace_transaction(
                &signed_tx,
                U256::from(1u64),
                (
                    TracerInput::None,
                    TraceType::Raw {
                        disable_storage: false,
                        disable_memory: false,
                        disable_stack: false,
                    },
                ),
                1024,
            )
            .expect("tx cache hit");
        assert!(matches!(
            hit,
            TransactionTrace::Raw {
                gas,
                failed: false,
                ref return_value,
                ..
            } if gas == U256::from(21_000u64) && return_value == &vec![1, 2, 3]
        ));

        // Cache miss with missing previous block -> backend restore error
        let err = harness
            .tracer
            .trace_transaction(
                &signed_tx,
                U256::from(5u64),
                (TracerInput::CallTracer, TraceType::CallList),
                1024,
            )
            .unwrap_err();
        assert!(err.to_string().contains("Could not restore backend"));

        // Cache miss with existing prev block 0, missing target block 1 -> block not found
        let err = harness
            .tracer
            .trace_transaction(
                &signed_tx,
                U256::from(1u64),
                (TracerInput::CallTracer, TraceType::CallList),
                1024,
            )
            .unwrap_err();
        assert!(err.to_string().contains("not found"));

        // Pre-populate block cache -> trace_block returns cached traces directly
        let block_hash = block0.header.hash();
        harness.tracer.cache_block_trace(
            (block_hash, TracerInput::CallTracer),
            vec![(signed_tx.hash(), cached_trace)],
        );
        let block_hit = harness
            .tracer
            .trace_block(
                block0.clone(),
                (TracerInput::CallTracer, TraceType::CallList),
                1024,
            )
            .expect("block cache hit");
        assert_eq!(block_hit.len(), 1);
        assert_eq!(block_hit[0].0, signed_tx.hash());

        // trace_block cache miss with missing previous block -> backend restore error
        let block5 = harness.store_block(5, H256::from_low_u64_be(4), GENESIS_STATE_ROOT);
        let err = harness
            .tracer
            .trace_block(block5, (TracerInput::Blockscout, TraceType::CallList), 1024)
            .unwrap_err();
        assert!(err.to_string().contains("Could not restore backend"));
    }
}
