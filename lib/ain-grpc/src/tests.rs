use ain_evm::bytes::Bytes;
use ethereum_types::{H160, H256, U256};
use jsonrpsee::types::ErrorObjectOwned;

use crate::call_request::CallRequest;
use crate::errors::RPCError;
use crate::utils::{format_address, format_h256, format_u256, try_get_reverted_error_or_default};

const CUSTOM_ERROR_CODE: i32 = -32001;
const REVERT_ERROR_CODE: i32 = 3;

fn call_request(data: Option<Bytes>, input: Option<Bytes>) -> CallRequest {
    CallRequest {
        data,
        input,
        ..Default::default()
    }
}

/// Builds ABI-encoded revert data: 4 byte selector, 32 byte offset, 32 byte length and the
/// reason string.
fn revert_data(reason: &str) -> Vec<u8> {
    let mut data = Vec::new();
    data.extend_from_slice(&[0x08, 0xc3, 0x79, 0xa0]); // Error(string) selector
    data.extend_from_slice(&[0u8; 31]);
    data.push(0x20); // offset of the string
    data.extend_from_slice(&[0u8; 24]);
    data.extend_from_slice(&(reason.len() as u64).to_be_bytes()); // 32 byte string length
    data.extend_from_slice(reason.as_bytes());
    data
}

fn error_code(error: &ErrorObjectOwned) -> i32 {
    error.code()
}

#[test]
fn call_request_data_precedence() {
    // `data` wins when it is the only payload set.
    let request = call_request(Some(Bytes::new(vec![1, 2, 3])), None);
    assert_eq!(request.get_data().unwrap(), Bytes::new(vec![1, 2, 3]));

    // `input` is used when `data` is absent.
    let request = call_request(None, Some(Bytes::new(vec![4, 5])));
    assert_eq!(request.get_data().unwrap(), Bytes::new(vec![4, 5]));

    // Without any payload an empty payload is returned.
    let request = call_request(None, None);
    assert_eq!(request.get_data().unwrap(), Bytes::default());

    // Both fields set at the same time are rejected.
    let request = call_request(Some(Bytes::new(vec![1])), Some(Bytes::new(vec![2])));
    let error = request.get_data().unwrap_err();
    assert_eq!(error_code(&error), CUSTOM_ERROR_CODE);
    assert_eq!(
        error.message(),
        "Custom error: data and input fields are mutually exclusive"
    );
}

#[test]
fn call_request_effective_gas_price() {
    // Legacy transactions use the gas price as is.
    let mut request = call_request(None, None);
    request.gas_price = Some(U256::from(100));
    assert_eq!(
        request.get_effective_gas_price().unwrap(),
        Some(U256::from(100))
    );

    // A zero gas price means "no gas price".
    request.gas_price = Some(U256::zero());
    assert_eq!(request.get_effective_gas_price().unwrap(), None);

    // EIP-1559 transactions use the max fee per gas.
    let mut request = call_request(None, None);
    request.max_fee_per_gas = Some(U256::from(200));
    request.max_priority_fee_per_gas = Some(U256::from(1));
    assert_eq!(
        request.get_effective_gas_price().unwrap(),
        Some(U256::from(200))
    );

    request.max_fee_per_gas = Some(U256::zero());
    assert_eq!(request.get_effective_gas_price().unwrap(), None);

    // A gas price combined with the EIP-1559 fee fields is ambiguous.
    let mut request = call_request(None, None);
    request.gas_price = Some(U256::from(100));
    request.max_fee_per_gas = Some(U256::from(200));
    let error = request.get_effective_gas_price().unwrap_err();
    assert_eq!(error_code(&error), CUSTOM_ERROR_CODE);
    assert_eq!(
        error.message(),
        "Custom error: both gasPrice and (maxFeePerGas or maxPriorityFeePerGas) specified"
    );

    // A max fee per gas without a priority fee is incomplete.
    let mut request = call_request(None, None);
    request.max_fee_per_gas = Some(U256::from(200));
    let error = request.get_effective_gas_price().unwrap_err();
    assert_eq!(error_code(&error), CUSTOM_ERROR_CODE);

    // Unknown transaction types are rejected.
    let mut request = call_request(None, None);
    request.transaction_type = Some(U256::from(3));
    let error = request.get_effective_gas_price().unwrap_err();
    assert_eq!(error_code(&error), CUSTOM_ERROR_CODE);
    assert_eq!(
        error.message(),
        "Custom error: invalid transaction type specified"
    );
}

#[test]
fn rpc_error_mapping() {
    let error: ErrorObjectOwned = RPCError::BlockNotFound.into();
    assert_eq!(error_code(&error), CUSTOM_ERROR_CODE);
    assert_eq!(error.message(), "Custom error: header not found");

    let error: ErrorObjectOwned = RPCError::InvalidTransactionType.into();
    assert_eq!(error_code(&error), CUSTOM_ERROR_CODE);
    assert_eq!(
        error.message(),
        "Custom error: invalid transaction type specified"
    );

    let error: ErrorObjectOwned = RPCError::InsufficientFunds.into();
    assert_eq!(error_code(&error), CUSTOM_ERROR_CODE);
    assert_eq!(
        error.message(),
        "Custom error: insufficient funds for transfer"
    );

    // Revert errors carry their own error code and keep the revert payload as data.
    let error: ErrorObjectOwned =
        RPCError::RevertError("execution reverted".to_string(), "0x01".to_string()).into();
    assert_eq!(error_code(&error), REVERT_ERROR_CODE);
    assert_eq!(error.message(), "execution reverted");
    assert_eq!(error.data().unwrap().to_string(), "\"0x01\"");
}

#[test]
fn utils_formatting_and_revert_reason() {
    assert_eq!(
        format_h256(H256::from_low_u64_be(0x1234)),
        "0x0000000000000000000000000000000000000000000000000000000000001234"
    );
    assert_eq!(
        format_address(H160::from_low_u64_be(0xabcd)),
        "0x000000000000000000000000000000000000abcd"
    );
    assert_eq!(format_u256(U256::from(255)), "0xff");

    // A revert reason is decoded from the ABI-encoded revert data.
    assert_eq!(
        try_get_reverted_error_or_default(&revert_data("boom")),
        "execution reverted: boom"
    );

    // Truncated or non-UTF-8 payloads do not produce a reason.
    assert_eq!(try_get_reverted_error_or_default(&[]), "");
    assert_eq!(try_get_reverted_error_or_default(&[0u8; 40]), "");

    let mut invalid = revert_data("boom");
    let len = invalid.len();
    invalid[len - 1] = 0xff;
    assert_eq!(try_get_reverted_error_or_default(&invalid), "");
}

/// Shared standalone `EVMServices` test harness for unit-testing RPC handlers
/// and WebSocket subscriptions without requiring a running C++ `defid` daemon.
pub(crate) mod harness {
    use std::{
        collections::BTreeMap,
        path::PathBuf,
        sync::{
            atomic::{AtomicU64, Ordering},
            Arc, OnceLock,
        },
    };

    use ain_evm::{
        backend::{EVMBackend, Vicinity},
        block::BlockService,
        core::EVMCoreService,
        evm::EVMServices,
        filters::FilterService,
        log::{LogIndex, LogService},
        receipt::{Receipt, ReceiptService},
        storage::{
            traits::{BlockStorage, LogStorage, ReceiptStorage, TransactionStorage},
            Storage,
        },
        subscription::SubscriptionService,
        trace::service::TracerService,
        transaction::{
            cache::{SignedTxCache, TransactionCache, TxValidationCache},
            LegacyUnsignedTransaction, SignedTx,
        },
    };
    use ethereum::{
        Block, BlockAny, EIP658ReceiptData, PartialHeader, ReceiptV3, TransactionAction,
        TransactionSignature, TransactionV2,
    };
    use ethereum_types::{Bloom, H160, H256, U256};
    use evm::backend::Basic;

    const GENESIS_STATE_ROOT: H256 = H256([
        188, 54, 120, 158, 122, 30, 40, 20, 54, 70, 66, 41, 130, 143, 129, 125, 102, 18, 247, 180,
        119, 214, 101, 145, 255, 150, 169, 224, 100, 188, 201, 138,
    ]);

    static VSDB_INIT: OnceLock<()> = OnceLock::new();
    static VSDB_LOCK: parking_lot::Mutex<()> = parking_lot::const_mutex(());
    static TEST_DIR_COUNTER: AtomicU64 = AtomicU64::new(0);

    pub const TEST_CHAIN_ID: u64 = 1127;

    fn ensure_vsdb_dir() {
        VSDB_INIT.get_or_init(|| {
            let dir = std::env::temp_dir()
                .join(format!("ain_grpc_unit_tests_vsdb_{}", std::process::id()));
            let _ = std::fs::remove_dir_all(&dir);
            std::fs::create_dir_all(&dir).expect("create vsdb temp dir");
            std::env::set_var("VSDB_BASE_DIR", &dir);
        });
    }

    pub struct TestAccountState {
        pub address: H160,
        pub balance: U256,
        pub nonce: U256,
        pub code: Option<Vec<u8>>,
        pub storage: BTreeMap<H256, H256>,
    }

    pub struct TestServices {
        _guard: parking_lot::MutexGuard<'static, ()>,
        pub evm: Arc<EVMServices>,
        storage_dir: PathBuf,
    }

    impl Drop for TestServices {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.storage_dir);
        }
    }

    impl TestServices {
        pub fn new() -> Self {
            let guard = VSDB_LOCK.lock();
            ensure_vsdb_dir();
            let id = TEST_DIR_COUNTER.fetch_add(1, Ordering::SeqCst);
            let storage_dir = std::env::temp_dir().join(format!(
                "ain_grpc_unit_tests_storage_{}_{}",
                std::process::id(),
                id
            ));
            let _ = std::fs::remove_dir_all(&storage_dir);
            std::fs::create_dir_all(&storage_dir).expect("create storage temp dir");

            let trie_store = Arc::default();
            let storage = Arc::new(Storage::new(&storage_dir).expect("create storage"));
            let tx_cache = Arc::new(TransactionCache {
                signed_tx_cache: SignedTxCache::new(64),
                tx_validation_cache: TxValidationCache::new(64),
            });
            let core = EVMCoreService::restore(
                Arc::clone(&trie_store),
                Arc::clone(&storage),
                Arc::clone(&tx_cache),
            );
            let block = BlockService::new(Arc::clone(&storage)).expect("create block service");
            let receipt = ReceiptService::new(Arc::clone(&storage));
            let logs = LogService::new(Arc::clone(&storage));
            let filters = FilterService::new(Arc::clone(&storage), Arc::clone(&tx_cache));
            let (tx, _rx) = tokio::sync::broadcast::channel(128);
            let subscriptions = SubscriptionService { tx };
            let tracer = TracerService::new(Arc::clone(&trie_store), Arc::clone(&storage));

            let evm = Arc::new(EVMServices {
                core,
                block,
                receipt,
                logs,
                filters,
                subscriptions,
                tracer,
                storage,
                tx_cache,
            });

            Self {
                _guard: guard,
                evm,
                storage_dir,
            }
        }

        pub fn commit_accounts(&self, accounts: Vec<TestAccountState>) -> H256 {
            let mut backend = EVMBackend::from_root(
                GENESIS_STATE_ROOT,
                Arc::clone(&self.evm.core.trie_store),
                Arc::clone(&self.evm.storage),
                Vicinity::default(),
                None,
            )
            .expect("from_root with genesis state root");

            for acc in accounts {
                backend
                    .apply(
                        acc.address,
                        Some(Basic {
                            balance: acc.balance,
                            nonce: acc.nonce,
                        }),
                        acc.code,
                        acc.storage,
                        false,
                    )
                    .expect("apply account");
            }
            let root = backend.commit(false).expect("commit state");
            for (address, code_hash, code) in backend.take_deployed_codes() {
                self.evm
                    .storage
                    .put_code(U256::zero(), address, code_hash, code)
                    .expect("put_code");
            }
            root
        }

        pub fn store_block(&self, block: &BlockAny) {
            self.evm.storage.put_block(block).expect("put_block");
            self.evm
                .storage
                .put_transactions_from_block(block)
                .expect("put_transactions_from_block");
            self.evm
                .storage
                .put_latest_block(Some(block))
                .expect("put_latest_block");
        }

        pub fn store_receipts(&self, receipts: Vec<Receipt>) {
            self.evm
                .storage
                .put_receipts(receipts)
                .expect("put_receipts");
        }

        pub fn store_logs(&self, address: H160, logs: Vec<LogIndex>, block_number: U256) {
            self.evm
                .storage
                .put_logs(address, logs, block_number)
                .expect("put_logs");
        }
    }

    pub fn signed_legacy_tx(
        secret_key: [u8; 32],
        nonce: u64,
        to: H160,
        value: u64,
    ) -> TransactionV2 {
        let unsigned = LegacyUnsignedTransaction {
            nonce: U256::from(nonce),
            gas_price: U256::from(10_000_000_000u64),
            gas_limit: U256::from(21_000u64),
            action: TransactionAction::Call(to),
            value: U256::from(value),
            input: Vec::new(),
            sig: TransactionSignature::new(27, H256::from_low_u64_be(1), H256::from_low_u64_be(1))
                .unwrap(),
        };
        let signed = unsigned
            .sign_with_chain_id(&secret_key, TEST_CHAIN_ID)
            .expect("sign legacy tx");
        TransactionV2::Legacy(signed)
    }

    pub fn make_block(
        number: u64,
        parent_hash: H256,
        state_root: H256,
        transactions: Vec<TransactionV2>,
    ) -> BlockAny {
        let partial_header = PartialHeader {
            parent_hash,
            beneficiary: H160::from_low_u64_be(0xfe),
            state_root,
            receipts_root: H256::from_low_u64_be(0xcc),
            logs_bloom: Bloom::default(),
            difficulty: U256::zero(),
            number: U256::from(number),
            gas_limit: U256::from(30_000_000u64),
            gas_used: U256::from(21_000u64 * transactions.len() as u64),
            timestamp: 1_700_000_000 + number * 30,
            extra_data: Vec::new(),
            mix_hash: H256::zero(),
            nonce: Default::default(),
            base_fee: U256::from(1_000_000_000u64),
        };
        Block::new(partial_header, transactions, Vec::new())
    }

    pub fn make_receipt(
        tx: &TransactionV2,
        block: &BlockAny,
        tx_index: usize,
        effective_gas_price: u64,
    ) -> Receipt {
        let signed = SignedTx::try_from(tx.clone()).expect("SignedTx from tx");
        Receipt {
            tx_hash: tx.hash(),
            receipt: ReceiptV3::EIP1559(EIP658ReceiptData {
                status_code: 1,
                used_gas: U256::from(21_000u64 * (tx_index as u64 + 1)),
                logs_bloom: Bloom::default(),
                logs: Vec::new(),
            }),
            block_hash: block.header.hash(),
            block_number: block.header.number,
            from: signed.sender,
            to: signed.to(),
            tx_index,
            tx_type: 0,
            contract_address: None,
            logs_index: 0,
            cumulative_gas: U256::from(21_000u64 * (tx_index as u64 + 1)),
            effective_gas_price: U256::from(effective_gas_price),
        }
    }

    pub fn make_log(
        block: &BlockAny,
        address: H160,
        topics: Vec<H256>,
        data: Vec<u8>,
        tx_hash: H256,
        log_index: u64,
    ) -> LogIndex {
        LogIndex {
            block_hash: block.header.hash(),
            block_number: block.header.number,
            topics,
            data,
            log_index: U256::from(log_index),
            address,
            removed: false,
            transaction_hash: tx_hash,
            transaction_index: U256::zero(),
        }
    }
}

#[tokio::test]
async fn http_server_builder_enforces_batch_limit() {
    use jsonrpsee::Methods;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpStream;

    use crate::{http_server_builder, MAX_BATCH_REQUESTS};

    let server = http_server_builder(10, 1024 * 1024, tokio::runtime::Handle::current())
        .build("127.0.0.1:0")
        .await
        .expect("bind http server");
    let addr = server.local_addr().expect("local addr");

    let mut module = jsonrpsee::RpcModule::new(());
    module.register_method("test_ping", |_, _, _| "pong").unwrap();
    let handle = server.start(Methods::from(module));

    let send_batch = |count: usize| async move {
        let items: Vec<serde_json::Value> = (0..count)
            .map(|i| {
                serde_json::json!({
                    "jsonrpc": "2.0",
                    "id": i,
                    "method": "test_ping",
                    "params": []
                })
            })
            .collect();
        let body = serde_json::to_string(&items).unwrap();
        let req = format!(
            "POST / HTTP/1.1\r\nHost: {addr}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
            body.len()
        );
        let mut stream = TcpStream::connect(addr).await.expect("connect");
        stream.write_all(req.as_bytes()).await.expect("write");
        let mut resp = String::new();
        stream.read_to_string(&mut resp).await.expect("read");
        resp
    };

    let ok_resp = send_batch(MAX_BATCH_REQUESTS as usize).await;
    assert!(
        ok_resp.starts_with("HTTP/1.1 200 OK"),
        "expected 200 for batch at limit, got: {ok_resp}"
    );
    assert!(ok_resp.contains("pong"), "expected pong in body: {ok_resp}");

    let err_resp = send_batch(MAX_BATCH_REQUESTS as usize + 1).await;
    assert!(
        err_resp.contains("batch") || err_resp.contains("-32010") || err_resp.contains("413"),
        "expected batch limit rejection for >MAX_BATCH_REQUESTS, got: {err_resp}"
    );

    handle.stop().unwrap();
    handle.stopped().await;
}

#[tokio::test]
async fn ws_server_builder_enforces_max_connections() {
    use std::time::Duration;

    use jsonrpsee::Methods;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpStream;

    use crate::ws_server_builder;

    let server = ws_server_builder(1, 1024 * 1024, tokio::runtime::Handle::current())
        .build("127.0.0.1:0")
        .await
        .expect("bind ws server");
    let addr = server.local_addr().expect("local addr");
    let handle = server.start(Methods::new());

    let ws_handshake = || async move {
        let mut stream = TcpStream::connect(addr).await.expect("connect");
        let req = format!(
            "GET / HTTP/1.1\r\n\
             Host: {addr}\r\n\
             Upgrade: websocket\r\n\
             Connection: Upgrade\r\n\
             Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\
             Sec-WebSocket-Version: 13\r\n\r\n"
        );
        stream.write_all(req.as_bytes()).await.expect("write");
        let mut buf = vec![0u8; 512];
        let n = tokio::time::timeout(Duration::from_secs(2), stream.read(&mut buf))
            .await
            .expect("read timeout")
            .expect("read");
        let resp = String::from_utf8_lossy(&buf[..n]).into_owned();
        (stream, resp)
    };

    let (first_stream, first_resp) = ws_handshake().await;
    assert!(
        first_resp.starts_with("HTTP/1.1 101"),
        "expected first WS connection to succeed, got: {first_resp}"
    );

    let (_second_stream, second_resp) = ws_handshake().await;
    assert!(
        !second_resp.starts_with("HTTP/1.1 101"),
        "expected second WS connection to be rejected at max_connections=1, got: {second_resp}"
    );

    drop(first_stream);
    tokio::time::sleep(Duration::from_millis(50)).await;

    let (_third_stream, third_resp) = ws_handshake().await;
    assert!(
        third_resp.starts_with("HTTP/1.1 101"),
        "expected WS connection to succeed after first closed, got: {third_resp}"
    );

    handle.stop().unwrap();
    handle.stopped().await;
}
