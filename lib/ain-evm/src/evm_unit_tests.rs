use std::{
    path::PathBuf,
    sync::{
        atomic::{AtomicU64, Ordering},
        Arc,
    },
};

use ain_contracts::{
    get_dfi_reserved_contract, get_dst20_contract, get_dst20_v1_contract, get_dst20_v2_contract,
    get_dst20_v3_contract,
};
use ethereum::{
    Account, Block, Header, LegacyTransaction, PartialHeader, TransactionAction,
    TransactionSignature, TransactionV2,
};
use ethereum_types::{Bloom, H160, H256, U256};
use evm::{
    backend::{Apply, ApplyBackend, Backend, Basic},
    ExitReason, ExitRevert, ExitSucceed,
};
use once_cell::sync::OnceCell;
use vsdb_core::vsdb_set_base_dir;

use crate::{
    backend::{
        effective_nonce_for_account, is_empty_account, BackendError, EVMBackend,
        InsufficientBalance, Overlay, Vicinity, DF25_EVM_NONCE_OFFSET,
    },
    bytes::Bytes,
    contract::dst20::{
        bridge_dst20_in, bridge_dst20_out, dst20_allowance, dst20_deploy_contract_tx,
        dst20_v1_deploy_info, dst20_v2_deploy_info, dst20_v3_deploy_info, reserve_dst20_namespace,
    },
    core::{EVMCoreService, EthCallArgs},
    executor::{AinExecutor, ExecutorContext},
    storage::Storage,
    transaction::{
        cache::{SignedTxCache, TransactionCache, TxValidationCache},
        system::TransferDirection,
        SignedTx, LOWER_H256,
    },
    trie::{TrieDBStore, GENESIS_STATE_ROOT},
};

static TEST_TRIE_STORE: OnceCell<Arc<TrieDBStore>> = OnceCell::new();
static VSDB_LOCK: parking_lot::Mutex<()> = parking_lot::const_mutex(());
static TEST_DIR_COUNTER: AtomicU64 = AtomicU64::new(0);

pub(crate) fn vsdb_lock() -> parking_lot::MutexGuard<'static, ()> {
    VSDB_LOCK.lock()
}

pub(crate) fn test_trie_store() -> Arc<TrieDBStore> {
    Arc::clone(TEST_TRIE_STORE.get_or_init(|| {
        let dir = std::env::temp_dir().join(format!(
            "ain_evm_unit_tests_vsdb_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("create vsdb temp dir");
        vsdb_set_base_dir(&dir).expect("set vsdb base dir");
        Arc::new(TrieDBStore::new())
    }))
}

fn new_temp_storage() -> (
    parking_lot::MutexGuard<'static, ()>,
    Arc<TrieDBStore>,
    Arc<Storage>,
    PathBuf,
) {
    let guard = vsdb_lock();
    let trie_store = test_trie_store();
    let id = TEST_DIR_COUNTER.fetch_add(1, Ordering::SeqCst);
    let dir = std::env::temp_dir().join(format!(
        "ain_evm_unit_tests_storage_{}_{}",
        std::process::id(),
        id
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).expect("create storage temp dir");
    let storage = Arc::new(Storage::new(&dir).expect("create storage"));
    (guard, trie_store, storage, dir)
}

fn new_backend(
    vicinity: Vicinity,
) -> (
    parking_lot::MutexGuard<'static, ()>,
    EVMBackend,
    Arc<TrieDBStore>,
    Arc<Storage>,
    PathBuf,
) {
    let (guard, trie_store, storage, dir) = new_temp_storage();
    let backend = EVMBackend::from_root(
        GENESIS_STATE_ROOT,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        vicinity,
        None,
    )
    .expect("from_root with genesis state root");
    (guard, backend, trie_store, storage, dir)
}

fn sample_legacy_signed_tx(nonce: u64, gas_price: u64, gas_limit: u64) -> SignedTx {
    let tx = TransactionV2::Legacy(LegacyTransaction {
        nonce: U256::from(nonce),
        gas_price: U256::from(gas_price),
        gas_limit: U256::from(gas_limit),
        action: TransactionAction::Call(H160::from_low_u64_be(0x1234)),
        value: U256::zero(),
        input: Vec::new(),
        signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256).unwrap(),
    });
    SignedTx::try_from(tx).expect("valid signed tx")
}

fn sample_header(number: u64, state_root: H256, extra_data: Vec<u8>) -> Header {
    Header::new(
        PartialHeader {
            parent_hash: H256::zero(),
            beneficiary: H160::from_low_u64_be(0xbeef),
            state_root,
            receipts_root: H256::zero(),
            logs_bloom: Bloom::default(),
            difficulty: U256::from(7),
            number: U256::from(number),
            gas_limit: U256::from(30_000_000u64),
            gas_used: U256::zero(),
            timestamp: 1_700_000_000,
            extra_data,
            mix_hash: H256::zero(),
            nonce: Default::default(),
            base_fee: U256::from(10_000_000_000u64),
        },
        H256::zero(),
        H256::zero(),
    )
}

// ============================================================================
// backend.rs tests
// ============================================================================

#[test]
fn vicinity_from_header_parses_dvm_block_and_fields() {
    let header = sample_header(12, H256::zero(), b"DFI: 99".to_vec());
    let vicinity = Vicinity::from(header.clone());
    assert_eq!(vicinity.beneficiary, header.beneficiary);
    assert_eq!(vicinity.block_number, U256::from(12));
    assert_eq!(vicinity.timestamp, 1_700_000_000);
    assert_eq!(vicinity.block_difficulty, U256::from(7));
    assert_eq!(vicinity.block_gas_limit, U256::from(30_000_000u64));
    assert_eq!(
        vicinity.block_base_fee_per_gas,
        U256::from(10_000_000_000u64)
    );
    assert_eq!(vicinity.dvm_block, Some(99));
    assert_eq!(vicinity.block_randomness, None);

    let no_prefix = Vicinity::from(sample_header(1, H256::zero(), b"OTHER: 99".to_vec()));
    assert_eq!(no_prefix.dvm_block, None);

    let bad_utf8 = Vicinity::from(sample_header(1, H256::zero(), vec![0xff, 0xfe]));
    assert_eq!(bad_utf8.dvm_block, None);
}

#[test]
fn backend_from_root_unknown_root_has_no_accounts() {
    let (_guard, trie_store, storage, dir) = new_temp_storage();
    let backend = EVMBackend::from_root(
        H256::from_low_u64_be(0xdead),
        trie_store,
        storage,
        Vicinity::default(),
        None,
    )
    .expect("from_root succeeds lazily");
    assert!(backend.get_account(&H160::from_low_u64_be(1)).is_none());
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn backend_account_code_storage_commit_and_restore() {
    let (_guard, mut backend, trie_store, storage, dir) = new_backend(Vicinity {
        block_number: U256::from(5),
        block_base_fee_per_gas: U256::from(10),
        block_gas_limit: U256::from(30_000_000u64),
        beneficiary: H160::from_low_u64_be(0x11),
        timestamp: 12345,
        block_difficulty: U256::from(2),
        block_randomness: Some(H256::from_low_u64_be(0x99)),
        ..Vicinity::default()
    });

    let addr = H160::from_low_u64_be(0xaa);
    let slot = H256::from_low_u64_be(1);
    let val = H256::from_low_u64_be(0x42);
    let code = vec![0x60, 0x2a, 0x60, 0x00, 0x52];

    assert!(!backend.exists(addr));
    assert_eq!(backend.get_balance(&addr), U256::zero());
    assert_eq!(backend.get_nonce(&addr), U256::zero());
    assert_eq!(backend.storage(addr, slot), H256::zero());

    backend
        .apply(
            addr,
            Some(Basic {
                balance: U256::from(1_000),
                nonce: U256::from(3),
            }),
            Some(code.clone()),
            vec![(slot, val)],
            true,
        )
        .unwrap();

    assert!(backend.exists(addr));
    assert_eq!(backend.get_balance(&addr), U256::from(1_000));
    assert_eq!(backend.get_nonce(&addr), U256::from(3));
    assert_eq!(backend.code(addr), code);
    assert_eq!(backend.storage(addr, slot), val);
    assert_eq!(backend.original_storage(addr, slot), Some(val));
    assert_eq!(
        backend.get_contract_storage(addr, slot).unwrap(),
        U256::from(0x42)
    );

    // Backend trait getters
    assert_eq!(backend.block_number(), U256::from(5));
    assert_eq!(backend.block_coinbase(), H160::from_low_u64_be(0x11));
    assert_eq!(backend.block_timestamp(), U256::from(12345));
    assert_eq!(backend.block_difficulty(), U256::from(2));
    assert_eq!(
        backend.block_randomness(),
        Some(H256::from_low_u64_be(0x99))
    );
    assert_eq!(backend.block_gas_limit(), U256::from(30_000_000u64));
    assert_eq!(backend.block_base_fee_per_gas(), U256::from(10));
    assert_eq!(backend.block_hash(U256::from(999)), H256::zero());

    let new_root = backend.commit(false).unwrap();
    assert_ne!(new_root, GENESIS_STATE_ROOT);
    let _ro = backend.ro_handle();
    drop(_ro);

    // Deployed code is buffered on EVMBackend until explicitly persisted
    let deployed_codes = backend.take_deployed_codes();
    assert_eq!(deployed_codes.len(), 1);
    assert_eq!(deployed_codes[0].0, addr);
    assert_eq!(deployed_codes[0].2, code);
    assert_eq!(
        storage
            .get_code_by_hash(addr, deployed_codes[0].1)
            .unwrap(),
        None
    );
    for (code_addr, code_hash, code_bytes) in deployed_codes {
        storage
            .put_code(U256::from(5), code_addr, code_hash, code_bytes)
            .unwrap();
    }

    // Restore from committed root with empty overlay and verify persistence
    let restored = EVMBackend::from_root(
        new_root,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        Vicinity::default(),
        Some(Overlay::default()),
    )
    .unwrap();
    assert!(restored.exists(addr));
    assert_eq!(restored.get_balance(&addr), U256::from(1_000));
    assert_eq!(restored.get_nonce(&addr), U256::from(3));
    assert_eq!(restored.code(addr), code);
    assert_eq!(restored.storage(addr, slot), val);

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn backend_apply_backend_delete_and_changeset_resets() {
    let (_guard, mut backend, _trie_store, _storage, dir) = new_backend(Vicinity::default());
    let a1 = H160::from_low_u64_be(0x101);
    let a2 = H160::from_low_u64_be(0x102);

    backend.add_balance(a1, U256::from(500)).unwrap();
    backend.increase_tx_count(); // changeset[0] has a1=500

    backend.add_balance(a2, U256::from(700)).unwrap();
    backend.increase_tx_count(); // changeset[1] has a1=500, a2=700

    // Uncommitted overlay change
    backend.add_balance(a1, U256::from(100)).unwrap();
    assert_eq!(backend.get_balance(&a1), U256::from(600));

    // Reset to last changeset reverts uncommitted change
    backend.reset_to_last_changeset();
    assert_eq!(backend.get_balance(&a1), U256::from(500));
    assert_eq!(backend.get_balance(&a2), U256::from(700));

    // Reset from tx 0 reverts a2
    backend.reset_from_tx(0);
    assert_eq!(backend.get_balance(&a1), U256::from(500));
    assert_eq!(backend.get_balance(&a2), U256::zero());

    // clear_overlay clears in-memory state
    backend.clear_overlay();
    assert_eq!(backend.get_balance(&a1), U256::zero());

    // ApplyBackend::apply with Modify (delete_empty) and Delete
    let empty_addr = H160::from_low_u64_be(0x201);
    let live_addr = H160::from_low_u64_be(0x202);
    ApplyBackend::apply(
        &mut backend,
        vec![
            Apply::Modify {
                address: empty_addr,
                basic: Basic {
                    balance: U256::zero(),
                    nonce: U256::zero(),
                },
                code: None,
                storage: Vec::<(H256, H256)>::new(),
                reset_storage: false,
            },
            Apply::Modify {
                address: live_addr,
                basic: Basic {
                    balance: U256::from(10),
                    nonce: U256::from(1),
                },
                code: None,
                storage: Vec::new(),
                reset_storage: false,
            },
        ],
        Vec::new(),
        true,
    );
    let _root = backend.commit(true).unwrap();
    assert!(!backend.exists(empty_addr));
    assert!(backend.exists(live_addr));

    // Now delete live_addr via Apply::Delete
    ApplyBackend::apply(
        &mut backend,
        vec![Apply::<Vec<(H256, H256)>>::Delete { address: live_addr }],
        Vec::new(),
        true,
    );
    let _root2 = backend.commit(false).unwrap();
    assert!(!backend.exists(live_addr));

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn backend_balance_prepay_refund_and_vicinity_updates() {
    let (_guard, mut backend, _trie_store, _storage, dir) = new_backend(Vicinity {
        block_base_fee_per_gas: U256::from(10),
        ..Vicinity::default()
    });

    let tx = sample_legacy_signed_tx(0, 20, 21_000);
    let sender = tx.sender;

    // sub_balance on missing account fails with NoSuchAccount
    assert!(backend.sub_balance(sender, U256::from(1)).is_err());

    // add_balance + overflow check
    backend.add_balance(sender, U256::from(1_000_000)).unwrap();
    assert!(backend.add_balance(sender, U256::MAX).is_err());

    // sub_balance normal + insufficient balance
    backend.sub_balance(sender, U256::from(100_000)).unwrap();
    assert_eq!(backend.get_balance(&sender), U256::from(900_000));
    assert!(backend.sub_balance(sender, U256::from(900_001)).is_err());

    // update_vicinity_from_tx, update_vicinity_with_gas_used, update_vicinity_from_header
    backend.update_vicinity_from_tx(&tx).unwrap();
    assert_eq!(backend.origin(), sender);
    assert_eq!(backend.gas_price(), U256::from(20));

    backend.update_vicinity_with_gas_used(U256::from(21_000));
    assert_eq!(backend.vicinity.total_gas_used, U256::from(21_000));

    let header = sample_header(7, H256::zero(), b"DFI: 77".to_vec());
    backend.update_vicinity_from_header(header);
    assert_eq!(backend.block_number(), U256::from(7));
    assert_eq!(backend.vicinity.dvm_block, Some(77));

    // deduct_prepay_gas_fee & refund_unused_gas_fee
    backend
        .deduct_prepay_gas_fee(sender, U256::from(420_000))
        .unwrap();
    assert_eq!(backend.get_balance(&sender), U256::from(480_000));
    assert!(backend
        .deduct_prepay_gas_fee(sender, U256::from(999_999))
        .is_err());

    // Refund 11_000 unused gas at gas_price 20 => +220_000
    backend
        .refund_unused_gas_fee(&tx, U256::from(10_000), U256::from(10))
        .unwrap();
    assert_eq!(backend.get_balance(&sender), U256::from(700_000));

    // used_gas > gas_limit fails
    assert!(backend
        .refund_unused_gas_fee(&tx, U256::from(25_000), U256::from(10))
        .is_err());

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn backend_error_display_covers_all_variants() {
    let addr = H160::from_low_u64_be(1);
    let errors = [
        BackendError::TrieCreationFailed("c".into()),
        BackendError::TrieRestoreFailed("r".into()),
        BackendError::TrieError("t".into()),
        BackendError::NoSuchAccount(addr),
        BackendError::InsufficientBalance(InsufficientBalance {
            address: addr,
            account_balance: U256::from(5),
            amount: U256::from(10),
        }),
        BackendError::DeductPrepayGasFailed("d".into()),
        BackendError::RefundUnusedGasFailed("u".into()),
    ];
    for err in errors {
        assert!(!err.to_string().is_empty());
    }
}

#[test]
fn backend_overlay_delete_then_write_pre_and_post_df25() {
    // Pre-DF25 (df25_active = false): empty-touch followed by same-block write
    // preserves legacy behavior (account is still wiped at commit time).
    {
        let (_guard, mut backend, trie_store, storage, dir) = new_backend(Vicinity::default());
        let addr = H160::from_low_u64_be(0x31801);

        backend.apply_backend_with_df25(
            vec![Apply::Modify {
                address: addr,
                basic: Basic {
                    balance: U256::zero(),
                    nonce: U256::zero(),
                },
                code: None,
                storage: Vec::<(H256, H256)>::new(),
                reset_storage: false,
            }],
            Vec::new(),
            true,
            false,
        );
        backend
            .add_balance_with_df25(addr, U256::from(500), false)
            .unwrap();

        let root = backend.commit_with_df25(false, false).unwrap();
        let restored = EVMBackend::from_root(
            root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();
        assert!(!restored.exists_with_df25(addr, false));
        assert_eq!(restored.get_balance_with_df25(&addr, false), U256::zero());

        let _ = std::fs::remove_dir_all(&dir);
    }

    // Post-DF25 (df25_active = true): empty-touch followed by non-empty writes
    // clears the delete marker and persists balance, nonce, code, and storage,
    // while a subsequent 0-value write keeps an empty account deleted.
    {
        let (_guard, mut backend, trie_store, storage, dir) = new_backend(Vicinity {
            block_number: U256::from(10),
            ..Vicinity::default()
        });
        let eoa_balance = H160::from_low_u64_be(0x31802);
        let eoa_nonce = H160::from_low_u64_be(0x31803);
        let contract = H160::from_low_u64_be(0x31804);
        let still_empty = H160::from_low_u64_be(0x31805);
        let slot = H256::from_low_u64_be(7);
        let val = H256::from_low_u64_be(0x99);
        let code = vec![0x60, 0x01, 0x60, 0x00, 0x52];

        // Touch all four addresses as empty with delete_empty = true
        for addr in [eoa_balance, eoa_nonce, contract, still_empty] {
            backend.apply_backend_with_df25(
                vec![Apply::Modify {
                    address: addr,
                    basic: Basic {
                        balance: U256::zero(),
                        nonce: U256::zero(),
                    },
                    code: None,
                    storage: Vec::<(H256, H256)>::new(),
                    reset_storage: false,
                }],
                Vec::new(),
                true,
                true,
            );
            assert!(!backend.exists_with_df25(addr, true));
        }

        // Subsequent same-block writes
        backend
            .add_balance_with_df25(eoa_balance, U256::from(500), true)
            .unwrap();
        backend
            .apply_with_df25(
                eoa_nonce,
                Some(Basic {
                    balance: U256::from(250),
                    nonce: U256::from(DF25_EVM_NONCE_OFFSET + 1),
                }),
                None,
                Vec::new(),
                false,
                true,
            )
            .unwrap();
        backend
            .deploy_contract_with_df25(&contract, code.clone(), vec![(slot, val)], true)
            .unwrap();
        // 0-value add_balance on already-deleted address must not resurrect an empty account
        backend
            .add_balance_with_df25(still_empty, U256::zero(), true)
            .unwrap();

        assert!(backend.exists_with_df25(eoa_balance, true));
        assert!(backend.exists_with_df25(eoa_nonce, true));
        assert!(backend.exists_with_df25(contract, true));
        assert!(!backend.exists_with_df25(still_empty, true));

        let root = backend.commit_with_df25(false, true).unwrap();
        for (code_addr, code_hash, code_bytes) in backend.take_deployed_codes() {
            storage
                .put_code(U256::from(10), code_addr, code_hash, code_bytes)
                .unwrap();
        }
        let restored = EVMBackend::from_root(
            root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();

        assert!(restored.exists_with_df25(eoa_balance, true));
        assert_eq!(
            restored.get_balance_with_df25(&eoa_balance, true),
            U256::from(500)
        );

        assert!(restored.exists_with_df25(eoa_nonce, true));
        assert_eq!(
            restored.get_balance_with_df25(&eoa_nonce, true),
            U256::from(250)
        );
        assert_eq!(
            restored.get_nonce_with_df25(&eoa_nonce, true),
            U256::from(DF25_EVM_NONCE_OFFSET + 1)
        );

        assert!(restored.exists_with_df25(contract, true));
        assert_eq!(restored.code_with_df25(contract, true), code);
        assert_eq!(restored.storage_with_df25(contract, slot, true), val);

        assert!(!restored.exists_with_df25(still_empty, true));

        let _ = std::fs::remove_dir_all(&dir);
    }
}

#[test]
fn backend_overlay_selfdestruct_then_read_and_recreate_post_df25() {
    let (_guard, mut backend, trie_store, storage, dir) = new_backend(Vicinity {
        block_number: U256::from(20),
        origin: H160::from_low_u64_be(0x9999),
        ..Vicinity::default()
    });

    let contract = H160::from_low_u64_be(0x31810);
    let pure_delete = H160::from_low_u64_be(0x31811);
    let old_slot = H256::from_low_u64_be(1);
    let old_val = H256::from_low_u64_be(0xaa);
    let new_slot = H256::from_low_u64_be(2);
    let new_val = H256::from_low_u64_be(0xbb);
    let old_code = vec![0x60, 0xaa, 0x00];
    let new_code = vec![0x60, 0xbb, 0x60, 0x00, 0xf3];

    // Commit two contracts in a prior block
    backend
        .apply_with_df25(
            contract,
            Some(Basic {
                balance: U256::from(1_000),
                nonce: U256::from(1),
            }),
            Some(old_code.clone()),
            vec![(old_slot, old_val)],
            true,
            true,
        )
        .unwrap();
    backend
        .apply_with_df25(
            pure_delete,
            Some(Basic {
                balance: U256::from(500),
                nonce: U256::from(1),
            }),
            Some(old_code.clone()),
            vec![(old_slot, old_val)],
            true,
            true,
        )
        .unwrap();
    let root1 = backend.commit_with_df25(false, true).unwrap();

    // Next block: SELFDESTRUCT both contracts
    let mut block2 = EVMBackend::from_root(
        root1,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        Vicinity {
            block_number: U256::from(21),
            origin: H160::from_low_u64_be(0x9999),
            ..Vicinity::default()
        },
        None,
    )
    .unwrap();

    block2.apply_backend_with_df25(
        vec![
            Apply::<Vec<(H256, H256)>>::Delete { address: contract },
            Apply::<Vec<(H256, H256)>>::Delete {
                address: pure_delete,
            },
        ],
        Vec::new(),
        true,
        true,
    );

    // Immediately after Apply::Delete post-DF25, all read paths must observe the contract as absent
    assert!(block2.get_account_with_df25(&contract, true).is_none());
    assert!(!block2.exists_with_df25(contract, true));
    assert_eq!(block2.get_balance_with_df25(&contract, true), U256::zero());
    assert_eq!(
        block2.basic_with_df25(contract, true),
        Basic {
            balance: U256::zero(),
            nonce: U256::zero(),
        }
    );
    assert_eq!(
        block2.get_nonce_with_df25(&contract, true),
        U256::from(DF25_EVM_NONCE_OFFSET)
    );
    assert!(block2.code_with_df25(contract, true).is_empty());
    assert_eq!(
        block2.storage_with_df25(contract, old_slot, true),
        H256::zero()
    );

    // Re-create `contract` in the same block with new code, storage, and balance
    block2
        .deploy_contract_with_df25(&contract, new_code.clone(), vec![(new_slot, new_val)], true)
        .unwrap();
    block2
        .add_balance_with_df25(contract, U256::from(250), true)
        .unwrap();

    // Old balance/code/storage must not resurrect; new state must be visible
    assert!(block2.exists_with_df25(contract, true));
    assert_eq!(
        block2.get_balance_with_df25(&contract, true),
        U256::from(250)
    );
    assert_eq!(block2.code_with_df25(contract, true), new_code);
    assert_eq!(
        block2.storage_with_df25(contract, old_slot, true),
        H256::zero()
    );
    assert_eq!(
        block2.storage_with_df25(contract, new_slot, true),
        new_val
    );

    let root2 = block2.commit_with_df25(false, true).unwrap();
    for (code_addr, code_hash, code_bytes) in block2.take_deployed_codes() {
        storage
            .put_code(U256::from(21), code_addr, code_hash, code_bytes)
            .unwrap();
    }
    let restored = EVMBackend::from_root(
        root2,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        Vicinity::default(),
        None,
    )
    .unwrap();

    // Recreated contract persists cleanly without old storage
    assert!(restored.exists_with_df25(contract, true));
    assert_eq!(
        restored.get_balance_with_df25(&contract, true),
        U256::from(250)
    );
    assert_eq!(restored.code_with_df25(contract, true), new_code);
    assert_eq!(
        restored.storage_with_df25(contract, old_slot, true),
        H256::zero()
    );
    assert_eq!(
        restored.storage_with_df25(contract, new_slot, true),
        new_val
    );

    // Purely deleted contract is removed from MPT
    assert!(!restored.exists_with_df25(pure_delete, true));
    assert_eq!(
        restored.get_balance_with_df25(&pure_delete, true),
        U256::zero()
    );

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn backend_overlay_changeset_rollback_restores_deletes_and_creates() {
    for df25_active in [false, true] {
        let (_guard, mut base, trie_store, storage, dir) = new_backend(Vicinity {
            block_number: U256::from(30),
            ..Vicinity::default()
        });
        let existing = H160::from_low_u64_be(0x31820);
        let helper = H160::from_low_u64_be(0x31821);
        let evicted_target = H160::from_low_u64_be(0x31822);
        let evicted_created = H160::from_low_u64_be(0x31823);

        base.add_balance_with_df25(existing, U256::from(1_000), df25_active)
            .unwrap();
        let initial_root = base.commit_with_df25(false, df25_active).unwrap();

        // 1. reset_to_last_changeset rolls back uncommitted Apply::Delete so subsequent
        // writes produce the exact same state_root as a clean validator without the failed tx.
        let mut miner = EVMBackend::from_root(
            initial_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();
        let mut validator = EVMBackend::from_root(
            initial_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();

        miner
            .add_balance_with_df25(helper, U256::from(50), df25_active)
            .unwrap();
        miner.increase_tx_count();
        validator
            .add_balance_with_df25(helper, U256::from(50), df25_active)
            .unwrap();
        validator.increase_tx_count();

        // Failed tx on miner deletes `existing`, then rolls back
        miner.apply_backend_with_df25(
            vec![Apply::<Vec<(H256, H256)>>::Delete { address: existing }],
            Vec::new(),
            true,
            df25_active,
        );
        miner.reset_to_last_changeset();

        // Next valid tx credits `existing` on both miner and validator
        miner
            .add_balance_with_df25(existing, U256::from(100), df25_active)
            .unwrap();
        validator
            .add_balance_with_df25(existing, U256::from(100), df25_active)
            .unwrap();

        let miner_root = miner.commit_with_df25(true, df25_active).unwrap();
        let validator_root = validator.commit_with_df25(false, df25_active).unwrap();
        assert_eq!(miner_root, validator_root);
        assert_eq!(
            validator.get_balance_with_df25(&existing, df25_active),
            U256::from(1_100)
        );

        // 2. reset_from_tx rolls back deletes and creates from evicted txs
        let mut miner2 = EVMBackend::from_root(
            initial_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();
        let mut validator2 = EVMBackend::from_root(
            initial_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();

        // Tx 0: credit existing by 100
        miner2
            .add_balance_with_df25(existing, U256::from(100), df25_active)
            .unwrap();
        miner2.increase_tx_count();
        validator2
            .add_balance_with_df25(existing, U256::from(100), df25_active)
            .unwrap();
        validator2.increase_tx_count();

        // Tx 1 (will be evicted): empty-touch evicted_target + create evicted_created
        miner2.apply_backend_with_df25(
            vec![Apply::Modify {
                address: evicted_target,
                basic: Basic {
                    balance: U256::zero(),
                    nonce: U256::zero(),
                },
                code: None,
                storage: Vec::<(H256, H256)>::new(),
                reset_storage: false,
            }],
            Vec::new(),
            true,
            df25_active,
        );
        miner2
            .add_balance_with_df25(evicted_created, U256::from(777), df25_active)
            .unwrap();
        miner2.increase_tx_count();

        // Evict back to tx 0
        miner2.reset_from_tx(0);

        // Tx 2: credit evicted_target by 300
        miner2
            .add_balance_with_df25(evicted_target, U256::from(300), df25_active)
            .unwrap();
        validator2
            .add_balance_with_df25(evicted_target, U256::from(300), df25_active)
            .unwrap();

        let miner2_root = miner2.commit_with_df25(true, df25_active).unwrap();
        let validator2_root = validator2.commit_with_df25(false, df25_active).unwrap();
        assert_eq!(miner2_root, validator2_root);
        assert_eq!(
            validator2.get_balance_with_df25(&evicted_target, df25_active),
            U256::from(300)
        );
        assert!(!validator2.exists_with_df25(evicted_created, df25_active));

        // 3. clear_overlay clears deletes, creates, state, and changeset
        let mut cleared = EVMBackend::from_root(
            initial_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();
        cleared.apply_backend_with_df25(
            vec![Apply::<Vec<(H256, H256)>>::Delete { address: existing }],
            Vec::new(),
            true,
            df25_active,
        );
        cleared
            .add_balance_with_df25(evicted_created, U256::from(123), df25_active)
            .unwrap();
        cleared.increase_tx_count();
        cleared.clear_overlay();

        cleared
            .add_balance_with_df25(existing, U256::from(50), df25_active)
            .unwrap();
        let cleared_root = cleared.commit_with_df25(false, df25_active).unwrap();
        let restored = EVMBackend::from_root(
            cleared_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();
        assert_eq!(
            restored.get_balance_with_df25(&existing, df25_active),
            U256::from(1_050)
        );
        assert!(!restored.exists_with_df25(evicted_created, df25_active));

        let _ = std::fs::remove_dir_all(&dir);
    }
}

// ============================================================================
// contract/dst20.rs tests
// ============================================================================

#[test]
fn dst20_deploy_info_versions_and_tx() {
    let v1 = dst20_v1_deploy_info();
    assert_eq!(v1.address, get_dst20_v1_contract().fixed_address);
    assert!(!v1.bytecode.0.is_empty());
    assert!(v1.storage.is_empty());

    let v2 = dst20_v2_deploy_info();
    assert_eq!(v2.address, get_dst20_v2_contract().fixed_address);
    assert!(!v2.bytecode.0.is_empty());

    let v3 = dst20_v3_deploy_info();
    assert_eq!(v3.address, get_dst20_v3_contract().fixed_address);
    assert!(!v3.bytecode.0.is_empty());

    let base_fee = U256::from(10_000_000_000u64);
    let (tx, receipt) = dst20_deploy_contract_tx(42, &base_fee).unwrap();
    assert_eq!(tx.nonce(), U256::from(42));
    assert_eq!(tx.gas_price(), base_fee);
    assert_eq!(tx.action(), TransactionAction::Create);
    match receipt {
        ethereum::ReceiptV3::Legacy(data) | ethereum::ReceiptV3::EIP1559(data) | ethereum::ReceiptV3::EIP2930(data) => {
            assert_eq!(data.status_code, 1)
        }
    }
}

#[test]
fn dst20_allowance_and_bridge_in_out() {
    let (_guard, mut backend, _trie_store, _storage, dir) = new_backend(Vicinity::default());
    let contract_addr = H160::from_low_u64_be(0x5000);
    let user = H160::from_low_u64_be(0x6000);

    // Allowance differs by direction
    let allow_in = dst20_allowance(TransferDirection::EvmIn, user, U256::from(123));
    let allow_out = dst20_allowance(TransferDirection::EvmOut, user, U256::from(123));
    assert_eq!(allow_in.len(), 1);
    assert_eq!(allow_out.len(), 1);
    assert_ne!(allow_in[0].0, allow_out[0].0);

    // Bridge on non-existent contract fails
    assert!(bridge_dst20_in(&backend, contract_addr, U256::from(100), false).is_err());
    assert!(bridge_dst20_out(&backend, contract_addr, U256::from(100), false).is_err());

    // Bridge on invalid codehash fails
    backend
        .deploy_contract(&contract_addr, vec![0x60, 0x00], Vec::new())
        .unwrap();
    assert!(bridge_dst20_in(&backend, contract_addr, U256::from(100), false).is_err());
    assert!(bridge_dst20_out(&backend, contract_addr, U256::from(100), false).is_err());

    // Deploy valid legacy DST20 bytecode
    let dst20_bytecode = get_dst20_contract().runtime_bytecode;
    backend
        .deploy_contract(&contract_addr, dst20_bytecode, Vec::new())
        .unwrap();

    // Bridge in 500
    let in_info = bridge_dst20_in(&backend, contract_addr, U256::from(500), false).unwrap();
    assert_eq!(in_info.address, contract_addr);
    assert_eq!(in_info.storage.len(), 2);
    backend
        .update_storage(&contract_addr, in_info.storage)
        .unwrap();

    // Overflow on bridge_dst20_in
    assert!(bridge_dst20_in(&backend, contract_addr, U256::MAX, false).is_err());

    // Bridge out 200 (remaining total supply = 300)
    let out_info = bridge_dst20_out(&backend, contract_addr, U256::from(200), false).unwrap();
    assert_eq!(out_info.address, contract_addr);
    backend
        .update_storage(&contract_addr, out_info.storage)
        .unwrap();
    assert_eq!(
        backend
            .get_contract_storage(contract_addr, H256::from_low_u64_be(2))
            .unwrap(),
        U256::from(300)
    );

    // Underflow on bridge_dst20_out
    assert!(bridge_dst20_out(&backend, contract_addr, U256::from(301), false).is_err());

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn dst20_reserve_namespace_deploys_reserved_code() {
    let (_guard, mut backend, _trie_store, _storage, dir) = new_backend(Vicinity::default());
    let mut executor = AinExecutor::new(&mut backend);
    reserve_dst20_namespace(&mut executor).unwrap();

    let first = ain_contracts::dst20_address_from_token_id(0).unwrap();
    let last = ain_contracts::dst20_address_from_token_id(1023).unwrap();
    let expected_hash = get_dfi_reserved_contract().codehash;
    assert_eq!(
        executor.backend.get_account(&first).unwrap().code_hash,
        expected_hash
    );
    assert_eq!(
        executor.backend.get_account(&last).unwrap().code_hash,
        expected_hash
    );

    let _ = std::fs::remove_dir_all(&dir);
}

// ============================================================================
// executor.rs tests
// ============================================================================

#[test]
fn executor_state_helpers_and_readonly_calls() {
    let (_guard, mut backend, _trie_store, _storage, dir) = new_backend(Vicinity {
        block_gas_limit: U256::from(30_000_000u64),
        dvm_block: None,
        ..Vicinity::default()
    });
    let caller = H160::from_low_u64_be(0x10);
    let contract = H160::from_low_u64_be(0x20);
    let revert_contract = H160::from_low_u64_be(0x21);

    // Runtime bytecode that returns 0x2a (42) as a 32-byte word:
    // PUSH1 0x2a, PUSH1 0x00, MSTORE, PUSH1 0x20, PUSH1 0x00, RETURN
    let return_42_code = vec![0x60, 0x2a, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3];
    // Runtime bytecode that reverts: PUSH1 0x00, PUSH1 0x00, REVERT
    let revert_code = vec![0x60, 0x00, 0x60, 0x00, 0xfd];

    let mut executor = AinExecutor::new(&mut backend);
    executor.add_balance(caller, U256::from(1_000)).unwrap();
    executor.sub_balance(caller, U256::from(200)).unwrap();
    executor.update_total_gas_used(U256::from(21_000));
    assert_eq!(executor.get_nonce(&caller), U256::zero());

    executor
        .deploy_contract(contract, Bytes::from(return_42_code), Vec::new())
        .unwrap();
    executor
        .deploy_contract(revert_contract, Bytes::from(revert_code), Vec::new())
        .unwrap();
    executor
        .update_storage(
            contract,
            vec![(H256::from_low_u64_be(1), H256::from_low_u64_be(9))],
        )
        .unwrap();

    // Call returning 42
    let resp = executor.call(ExecutorContext {
        caller,
        to: Some(contract),
        value: U256::zero(),
        data: &[],
        gas_limit: 100_000,
        access_list: Vec::new(),
    });
    assert_eq!(resp.exit_reason, ExitReason::Succeed(ExitSucceed::Returned));
    assert_eq!(resp.data.len(), 32);
    assert_eq!(resp.data[31], 0x2a);

    // Call reverting
    let rev = executor.call(ExecutorContext {
        caller,
        to: Some(revert_contract),
        value: U256::zero(),
        data: &[],
        gas_limit: 100_000,
        access_list: Vec::new(),
    });
    assert_eq!(rev.exit_reason, ExitReason::Revert(ExitRevert::Reverted));

    // Create call (to: None) deploying empty runtime code: PUSH1 0x00, PUSH1 0x00, RETURN
    let init_code = [0x60, 0x00, 0x60, 0x00, 0xf3];
    let create_resp = executor.call(ExecutorContext {
        caller,
        to: None,
        value: U256::zero(),
        data: &init_code,
        gas_limit: 100_000,
        access_list: Vec::new(),
    });
    assert_eq!(
        create_resp.exit_reason,
        ExitReason::Succeed(ExitSucceed::Returned)
    );

    let root = executor.commit(false).unwrap();
    assert_ne!(root, GENESIS_STATE_ROOT);

    let _ = std::fs::remove_dir_all(&dir);
}

// ============================================================================
// core.rs tests
// ============================================================================

#[test]
fn core_service_state_queries_nonces_and_call() {
    let (_guard, trie_store, storage, dir) = new_temp_storage();
    let tx_cache = Arc::new(TransactionCache {
        signed_tx_cache: SignedTxCache::new(64),
        tx_validation_cache: TxValidationCache::new(64),
    });
    let core = EVMCoreService::restore(
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        Arc::clone(&tx_cache),
    );

    // Empty storage -> default state root & missing latest block backend
    assert_eq!(core.get_latest_state_root().unwrap(), H256::default());
    assert!(core.get_latest_block_backend().is_err());
    assert!(core
        .get_backend_from_block(Some(U256::zero()), None, None, None)
        .is_err());

    // Populate state and commit
    let mut backend = EVMBackend::from_root(
        GENESIS_STATE_ROOT,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        Vicinity::default(),
        None,
    )
    .unwrap();
    let addr = H160::from_low_u64_be(0x777);
    let return_7_code = vec![0x60, 0x07, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3];
    backend
        .apply(
            addr,
            Some(Basic {
                balance: U256::from(555),
                nonce: U256::from(2),
            }),
            Some(return_7_code.clone()),
            vec![(H256::from_low_u64_be(3), H256::from_low_u64_be(0xab))],
            true,
        )
        .unwrap();
    let state_root = backend.commit(false).unwrap();
    let deployed_codes = backend.take_deployed_codes();

    // Persist a block with this state_root and its deployed codes atomically
    let header = sample_header(0, state_root, Vec::new());
    let block: Block<TransactionV2> = Block {
        header,
        transactions: Vec::new(),
        ommers: Vec::new(),
    };
    storage
        .commit_block(&block, &[], &std::collections::HashMap::new(), &deployed_codes)
        .unwrap();

    assert_eq!(core.get_latest_state_root().unwrap(), state_root);
    assert_eq!(core.get_balance(addr, state_root).unwrap(), U256::from(555));
    assert_eq!(
        core.get_balance(H160::from_low_u64_be(0x999), state_root)
            .unwrap(),
        U256::zero()
    );
    assert_eq!(
        core.get_code(addr, state_root).unwrap(),
        Some(return_7_code)
    );
    assert_eq!(
        core.get_code(H160::from_low_u64_be(0x999), state_root)
            .unwrap(),
        None
    );
    assert_eq!(
        core.get_storage_at(addr, U256::from(3), state_root)
            .unwrap(),
        Some(H256::from_low_u64_be(0xab).as_bytes().to_vec())
    );
    assert_eq!(
        core.get_storage_at(H160::from_low_u64_be(0x999), U256::from(3), state_root)
            .unwrap(),
        None
    );

    let latest_backend = core.get_latest_block_backend().unwrap();
    assert_eq!(latest_backend.get_balance(&addr), U256::from(555));

    let block_backend = core
        .get_backend_from_block(
            Some(U256::zero()),
            Some(addr),
            Some(U256::from(123)),
            None,
        )
        .unwrap();
    assert_eq!(block_backend.origin(), addr);
    assert_eq!(block_backend.gas_price(), U256::from(123));

    // Read-only call via EVMCoreService::call
    let call_resp = core
        .call(
            EthCallArgs {
                caller: H160::from_low_u64_be(0x1),
                to: Some(addr),
                value: U256::zero(),
                data: &[],
                gas_limit: 100_000,
                gas_price: U256::zero(),
                access_list: Vec::new(),
                block_number: U256::zero(),
            },
            None,
        )
        .unwrap();
    assert_eq!(
        call_resp.exit_reason,
        ExitReason::Succeed(ExitSucceed::Returned)
    );
    assert_eq!(call_resp.data[31], 0x07);

    // Nonce store helpers
    assert!(core.store_account_nonce(addr, U256::from(2)));
    assert!(core.store_account_nonce(addr, U256::from(3)));
    core.clear_account_nonce();

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn test_df25_effective_nonce_for_account_eoa_and_contracts() {
    let offset = U256::from(DF25_EVM_NONCE_OFFSET);
    assert_eq!(DF25_EVM_NONCE_OFFSET, 1_000_000);

    // Non-existent EOA (None)
    assert_eq!(effective_nonce_for_account(None, false), U256::zero());
    assert_eq!(effective_nonce_for_account(None, true), offset);

    // Existing EOAs (code_hash == H256::zero()) across boundary values
    let eoa_cases: &[(u64, u64, u64)] = &[
        (0, 0, 1_000_000),
        (5, 5, 1_000_005),
        (203_776, 203_776, 1_203_776),
        (999_999, 999_999, 1_999_999),
        (1_000_000, 1_000_000, 1_000_000),
        (1_000_005, 1_000_005, 1_000_005),
    ];
    for &(stored, expected_pre, expected_post) in eoa_cases {
        let acc = Account {
            nonce: U256::from(stored),
            balance: U256::from(100),
            storage_root: H256::zero(),
            code_hash: H256::zero(),
        };
        assert_eq!(
            effective_nonce_for_account(Some(&acc), false),
            U256::from(expected_pre),
            "pre-DF25 EOA nonce mismatch for stored={stored}"
        );
        assert_eq!(
            effective_nonce_for_account(Some(&acc), true),
            U256::from(expected_post),
            "post-DF25 EOA nonce mismatch for stored={stored}"
        );
    }

    // Contract accounts (code_hash != H256::zero()) must never be offset
    let contract_code_hash = H256::from_low_u64_be(0xdeadbeef);
    for &stored in &[0u64, 1, 42, 999_999, 1_000_000] {
        let contract = Account {
            nonce: U256::from(stored),
            balance: U256::zero(),
            storage_root: H256::zero(),
            code_hash: contract_code_hash,
        };
        assert_eq!(
            effective_nonce_for_account(Some(&contract), false),
            U256::from(stored)
        );
        assert_eq!(
            effective_nonce_for_account(Some(&contract), true),
            U256::from(stored)
        );
    }

    // EIP-161 empty account check inspects raw trie fields only
    let empty_acc = Account {
        nonce: U256::zero(),
        balance: U256::zero(),
        storage_root: H256::zero(),
        code_hash: H256::zero(),
    };
    assert!(is_empty_account(&empty_acc));
    assert_eq!(effective_nonce_for_account(Some(&empty_acc), true), offset);

    let non_empty_acc = Account {
        nonce: U256::from(1),
        ..empty_acc
    };
    assert!(!is_empty_account(&non_empty_acc));
}

#[test]
fn test_df25_backend_nonce_offset_origin_scoping_and_no_double_offset() {
    let origin = H160::from_low_u64_be(0x1001);
    let other_eoa = H160::from_low_u64_be(0x1002);
    let new_contract_target = H160::from_low_u64_be(0x1003);
    let existing_contract = H160::from_low_u64_be(0x1004);

    let vicinity = Vicinity {
        origin,
        ..Vicinity::default()
    };
    let (_guard, mut backend, trie_store, storage, dir) = new_backend(vicinity.clone());

    // Pre-seed: origin with nonce 5, other_eoa with nonce 203_776, existing_contract with bytecode
    backend
        .apply(
            origin,
            Some(Basic {
                balance: U256::from(10_000),
                nonce: U256::from(5),
            }),
            None,
            Vec::new(),
            false,
        )
        .unwrap();
    backend
        .apply(
            other_eoa,
            Some(Basic {
                balance: U256::from(20_000),
                nonce: U256::from(203_776),
            }),
            None,
            Vec::new(),
            false,
        )
        .unwrap();
    backend
        .deploy_contract(&existing_contract, vec![0x60, 0x00, 0x00], Vec::new())
        .unwrap();

    // Pre-DF25: raw nonces everywhere
    assert_eq!(backend.get_nonce_with_df25(&origin, false), U256::from(5));
    assert_eq!(backend.basic_with_df25(origin, false).nonce, U256::from(5));
    assert_eq!(
        backend.get_nonce_with_df25(&other_eoa, false),
        U256::from(203_776)
    );
    assert_eq!(
        backend.get_nonce_with_df25(&new_contract_target, false),
        U256::zero()
    );
    assert_eq!(
        backend.basic_with_df25(new_contract_target, false).nonce,
        U256::zero()
    );

    // Post-DF25:
    // - get_nonce_with_df25 offsets all EOAs (including non-origin and non-existent)
    assert_eq!(
        backend.get_nonce_with_df25(&origin, true),
        U256::from(1_000_005)
    );
    assert_eq!(
        backend.get_nonce_with_df25(&other_eoa, true),
        U256::from(1_203_776)
    );
    assert_eq!(
        backend.get_nonce_with_df25(&new_contract_target, true),
        U256::from(1_000_000)
    );
    assert_eq!(
        backend.get_nonce_with_df25(&existing_contract, true),
        U256::zero()
    );

    // - basic_with_df25 offsets ONLY vicinity.origin (EOA); non-origin & CREATE/CREATE2 targets stay raw
    assert_eq!(
        backend.basic_with_df25(origin, true).nonce,
        U256::from(1_000_005)
    );
    assert_eq!(
        backend.basic_with_df25(other_eoa, true).nonce,
        U256::from(203_776)
    );
    assert_eq!(
        backend.basic_with_df25(new_contract_target, true).nonce,
        U256::zero()
    );
    assert_eq!(
        backend.basic_with_df25(existing_contract, true).nonce,
        U256::zero()
    );

    // Verify no double-offset after apply() + commit() + restore from trie root:
    // Simulate post-DF25 tx from `origin` (effective nonce 1_000_005 -> persisted 1_000_006)
    // and from a fresh EOA `fresh_sender` (effective nonce 1_000_000 -> persisted 1_000_001).
    let fresh_sender = H160::from_low_u64_be(0x1005);
    let next_origin_nonce = backend.get_nonce_with_df25(&origin, true) + U256::one();
    let next_fresh_nonce = backend.get_nonce_with_df25(&fresh_sender, true) + U256::one();
    assert_eq!(next_origin_nonce, U256::from(1_000_006));
    assert_eq!(next_fresh_nonce, U256::from(1_000_001));

    backend
        .apply(
            origin,
            Some(Basic {
                balance: U256::from(9_000),
                nonce: next_origin_nonce,
            }),
            None,
            Vec::new(),
            false,
        )
        .unwrap();
    backend
        .apply(
            fresh_sender,
            Some(Basic {
                balance: U256::from(500),
                nonce: next_fresh_nonce,
            }),
            None,
            Vec::new(),
            false,
        )
        .unwrap();

    // add_balance on an untouched account must preserve raw nonce == 0 in the trie
    let funded_only = H160::from_low_u64_be(0x1006);
    backend.add_balance(funded_only, U256::from(777)).unwrap();
    assert_eq!(
        backend.get_account(&funded_only).unwrap().nonce,
        U256::zero()
    );

    let root = backend.commit(false).unwrap();
    let restored = EVMBackend::from_root(
        root,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        vicinity,
        None,
    )
    .unwrap();

    // Restored accounts >= 1_000_000 must not be double-offset
    assert_eq!(
        restored.get_nonce_with_df25(&origin, true),
        U256::from(1_000_006)
    );
    assert_eq!(
        restored.basic_with_df25(origin, true).nonce,
        U256::from(1_000_006)
    );
    assert_eq!(
        restored.get_nonce_with_df25(&fresh_sender, true),
        U256::from(1_000_001)
    );
    assert_eq!(
        restored.get_account(&funded_only).unwrap().nonce,
        U256::zero()
    );
    assert_eq!(
        restored.get_nonce_with_df25(&funded_only, true),
        U256::from(1_000_000)
    );

    // Zero origin under Vicinity::default() must never apply an offset to H160::zero()
    let zero_origin_backend = EVMBackend::from_root(
        root,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        Vicinity::default(),
        None,
    )
    .unwrap();
    assert_eq!(
        zero_origin_backend
            .basic_with_df25(H160::zero(), true)
            .nonce,
        U256::zero()
    );
    assert!(!zero_origin_backend.is_df25_active());

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn test_df25_eoa_zero_code_hash_invariant() {
    let eoa = H160::from_low_u64_be(0x2001);
    let contract = H160::from_low_u64_be(0x2002);

    let (_guard, mut backend, trie_store, storage, dir) = new_backend(Vicinity::default());

    let eoa_account = backend
        .apply(
            eoa,
            Some(Basic {
                balance: U256::from(100),
                nonce: U256::from(3),
            }),
            None,
            vec![],
            false,
        )
        .unwrap();
    assert!(
        eoa_account.code_hash.is_zero(),
        "EOAs created with code: None must have H256::zero() code_hash for DF25 nonce offset"
    );
    assert_eq!(
        effective_nonce_for_account(Some(&eoa_account), true),
        U256::from(DF25_EVM_NONCE_OFFSET + 3)
    );

    let contract_account = backend
        .apply(
            contract,
            Some(Basic {
                balance: U256::zero(),
                nonce: U256::from(1),
            }),
            Some(vec![0x60, 0x00, 0x60, 0x00, 0xf3]),
            vec![],
            false,
        )
        .unwrap();
    assert!(
        !contract_account.code_hash.is_zero(),
        "Contract accounts with deployed bytecode must have a non-zero code_hash"
    );
    assert_eq!(
        effective_nonce_for_account(Some(&contract_account), true),
        U256::from(1)
    );

    // Verify invariant persists across trie commit and restore
    let root = backend.commit(false).unwrap();
    let restored = EVMBackend::from_root(
        root,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        Vicinity::default(),
        None,
    )
    .unwrap();
    let restored_eoa = restored.get_account(&eoa).unwrap();
    let restored_contract = restored.get_account(&contract).unwrap();
    assert!(restored_eoa.code_hash.is_zero());
    assert_eq!(
        effective_nonce_for_account(Some(&restored_eoa), true),
        U256::from(DF25_EVM_NONCE_OFFSET + 3)
    );
    assert!(!restored_contract.code_hash.is_zero());
    assert_eq!(
        effective_nonce_for_account(Some(&restored_contract), true),
        U256::from(1)
    );

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn execute_tx_rejects_malformed_transferdomain_and_dst20_bridge_without_panic() {
    use crate::transaction::system::{DST20Data, ExecuteTx, SystemTx, TransferDomainData};

    let (_guard, mut backend, _trie_store, _storage, dir) = new_backend(Vicinity::default());
    let mut executor = AinExecutor::new(&mut backend);

    let make_signed = |action: TransactionAction, input: Vec<u8>| -> Box<SignedTx> {
        let tx = TransactionV2::Legacy(LegacyTransaction {
            nonce: U256::zero(),
            gas_price: U256::zero(),
            gas_limit: U256::zero(),
            action,
            value: U256::zero(),
            input,
            signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256).unwrap(),
        });
        Box::new(SignedTx::try_from(tx).expect("valid signed tx"))
    };

    // 1. SystemTx::TransferDomain with TransactionAction::Create (to() == None)
    let tx_no_to = make_signed(TransactionAction::Create, vec![0u8; 100]);
    let err = executor
        .execute_tx(
            ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                signed_tx: tx_no_to,
                direction: TransferDirection::EvmIn,
            })),
            U256::zero(),
            None,
        )
        .unwrap_err()
        .to_string();
    assert!(
        err.contains("Transfer domain missing recipient address"),
        "expected missing recipient error, got: {err}"
    );

    // 2. SystemTx::TransferDomain with short calldata (< 100 bytes)
    let tx_short_td = make_signed(
        TransactionAction::Call(H160::from_low_u64_be(0x1234)),
        vec![0u8; 99],
    );
    let err = executor
        .execute_tx(
            ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                signed_tx: tx_short_td,
                direction: TransferDirection::EvmIn,
            })),
            U256::zero(),
            None,
        )
        .unwrap_err()
        .to_string();
    assert!(
        err.contains("Transfer domain calldata too short"),
        "expected Transfer domain short calldata error, got: {err}"
    );

    // 3. SystemTx::DST20Bridge with short calldata (< 132 bytes)
    let tx_short_dst20 = make_signed(
        TransactionAction::Call(H160::from_low_u64_be(0x1234)),
        vec![0u8; 131],
    );
    let err = executor
        .execute_tx(
            ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                signed_tx: tx_short_dst20,
                contract_address: H160::from_low_u64_be(0x5678),
                direction: TransferDirection::EvmIn,
            })),
            U256::zero(),
            None,
        )
        .unwrap_err()
        .to_string();
    assert!(
        err.contains("DST20Bridge calldata too short"),
        "expected DST20Bridge short calldata error, got: {err}"
    );

    let _ = std::fs::remove_dir_all(dir);
}

#[test]
fn tracking_stack_state_commits_reverts_and_discards_token_migrations() {
    use std::{cell::RefCell, rc::Rc};

    use evm::executor::stack::{MemoryStackState, StackState, StackSubstateMetadata};
    use evm::Config;

    use crate::{
        executor::TrackingStackState,
        precompiles::{TokenMigrationRecord, TokenSplitTracker},
    };

    let (_guard, backend, _trie_store, _storage, dir) = new_backend(Vicinity {
        gas_price: U256::from(10u64),
        origin: H160::from_low_u64_be(0x1111),
        block_number: U256::from(42u64),
        beneficiary: H160::from_low_u64_be(0x2222),
        timestamp: 1_700_000_000u64,
        block_difficulty: U256::from(3u64),
        block_gas_limit: U256::from(30_000_000u64),
        block_base_fee_per_gas: U256::from(5u64),
        ..Vicinity::default()
    });

    let config = Config::shanghai();
    let metadata = StackSubstateMetadata::new(1_000_000, &config);
    let inner = MemoryStackState::new(metadata, &backend);
    let tracker = Rc::new(RefCell::new(TokenSplitTracker::new()));
    let mut state = TrackingStackState::new(inner, Rc::clone(&tracker));

    // Verify Backend forwarding methods
    assert_eq!(state.gas_price(), U256::from(10u64));
    assert_eq!(state.origin(), H160::from_low_u64_be(0x1111));
    assert_eq!(state.block_number(), U256::from(42u64));
    assert_eq!(state.block_coinbase(), H160::from_low_u64_be(0x2222));
    assert_eq!(state.block_timestamp(), U256::from(1_700_000_000u64));
    assert_eq!(state.block_difficulty(), U256::from(3u64));
    assert_eq!(state.block_gas_limit(), U256::from(30_000_000u64));
    assert_eq!(state.block_base_fee_per_gas(), U256::from(5u64));

    let addr = H160::from_low_u64_be(0x4444);
    let slot = H256::from_low_u64_be(1);
    let val = H256::from_low_u64_be(99);
    state.touch(addr);
    state.set_storage(addr, slot, val);
    assert_eq!(state.storage(addr, slot), val);
    state.set_code(addr, vec![0x60, 0x00, 0x00]);
    assert_eq!(state.code_size(addr), U256::from(3));
    state.inc_nonce(addr).unwrap();
    assert_eq!(state.basic(addr).nonce, U256::from(1));

    // Frame 1: enter -> record -> commit -> survives
    state.enter(0, false);
    tracker.borrow_mut().record(TokenMigrationRecord {
        old_id: 1,
        old_amount: 100,
        new_id: 2,
        new_amount: 200,
    });
    state.exit_commit().unwrap();

    // Frame 2: enter -> record -> revert -> dropped
    state.enter(0, false);
    tracker.borrow_mut().record(TokenMigrationRecord {
        old_id: 3,
        old_amount: 50,
        new_id: 4,
        new_amount: 100,
    });
    state.exit_revert().unwrap();

    // Frame 3: enter -> record -> discard -> dropped
    state.enter(0, false);
    tracker.borrow_mut().record(TokenMigrationRecord {
        old_id: 5,
        old_amount: 10,
        new_id: 6,
        new_amount: 20,
    });
    state.exit_discard().unwrap();

    let committed = tracker.borrow_mut().take_committed();
    assert_eq!(committed.len(), 1);
    assert_eq!(committed[0].old_id, 1);
    assert_eq!(committed[0].new_id, 2);

    let (_values, _logs) = state.deconstruct();
    let _ = std::fs::remove_dir_all(dir);
}

#[test]
fn execute_tx_signed_tx_transfer_create_revert_nonce_and_gas_limit() {
    use crate::transaction::{
        system::ExecuteTx,
        test_helpers::{legacy_tx_with, TxFields},
    };

    let base_fee = U256::from(10_000_000_000u64);
    let (_guard, mut backend, _trie_store, _storage, dir) = new_backend(Vicinity {
        block_number: U256::from(5),
        block_gas_limit: U256::from(1_000_000u64),
        block_base_fee_per_gas: base_fee,
        beneficiary: H160::from_low_u64_be(0xbeef),
        ..Vicinity::default()
    });

    let recipient = H160::from_low_u64_be(0xabcd);
    let make_signed = |nonce: u64,
                       gas_price: u64,
                       gas_limit: u64,
                       action: TransactionAction,
                       value: U256,
                       input: Vec<u8>|
     -> SignedTx {
        legacy_tx_with(
            U256::from(gas_limit),
            U256::from(gas_price),
            action,
            input,
            TxFields::new(value, U256::from(nonce)),
        )
    };

    let tx0 = make_signed(
        0,
        20_000_000_000,
        21_000,
        TransactionAction::Call(recipient),
        U256::from(1_000_000_000_000_000_000u128),
        Vec::new(),
    );
    let sender = tx0.sender;
    let initial_balance = U256::from(10_000_000_000_000_000_000u128);

    let mut executor = AinExecutor::new(&mut backend);
    executor.add_balance(sender, initial_balance).unwrap();

    // 1. Nonce mismatch fails
    let bad_nonce_tx = make_signed(
        3,
        20_000_000_000,
        21_000,
        TransactionAction::Call(recipient),
        U256::zero(),
        Vec::new(),
    );
    let nonce_err = executor
        .execute_tx(ExecuteTx::from(bad_nonce_tx), base_fee, None)
        .unwrap_err()
        .to_string();
    assert!(nonce_err.contains("nonce check failed"), "got: {nonce_err}");

    // 2. Successful EOA value transfer
    let res0 = executor
        .execute_tx(ExecuteTx::from(tx0), base_fee, None)
        .expect("EOA transfer succeeds");
    assert!(res0.exec_flag);
    assert_eq!(res0.used_gas, U256::from(21_000u64));
    assert_eq!(executor.get_nonce(&sender), U256::from(1));
    assert_eq!(
        executor.backend.get_balance(&recipient),
        U256::from(1_000_000_000_000_000_000u128)
    );
    executor.update_total_gas_used(res0.used_gas);

    // 3. Contract creation (deploys bytecode that logs 0-topic event and reverts when calldata starts with 0x01)
    // Runtime bytecode: CALLDATASIZE ISZERO PUSH1 0x0a JUMPI PUSH1 0 PUSH1 0 REVERT JUMPDEST PUSH1 0 PUSH1 0 LOG0 STOP
    let mut init_code = vec![
        0x60, 0x11, 0x60, 0x0c, 0x60, 0x00, 0x39, 0x60, 0x11, 0x60, 0x00, 0xf3,
    ];
    let runtime_code = vec![
        0x36, 0x15, 0x60, 0x0a, 0x57, 0x60, 0x00, 0x60, 0x00, 0xfd, 0x5b, 0x60, 0x00, 0x60, 0x00,
        0xa0, 0x00,
    ];
    init_code.extend_from_slice(&runtime_code);

    let deploy_tx = make_signed(
        1,
        20_000_000_000,
        200_000,
        TransactionAction::Create,
        U256::zero(),
        init_code,
    );
    let deploy_res = executor
        .execute_tx(ExecuteTx::from(deploy_tx), base_fee, None)
        .expect("contract deploy succeeds");
    assert!(deploy_res.exec_flag);
    assert!(deploy_res.used_gas > U256::from(21_000u64));
    assert_eq!(executor.get_nonce(&sender), U256::from(2));

    // Compute CREATE address for (sender, nonce=1) via RLP
    let contract_addr = {
        let mut s = rlp::RlpStream::new_list(2);
        s.append(&sender);
        s.append(&1u64);
        H160::from_slice(&sp_core::hashing::keccak_256(&s.out())[12..])
    };
    assert_eq!(executor.backend.code(contract_addr), runtime_code);

    // 4. Call deployed contract with empty calldata -> succeeds & emits 1 log
    let call_ok = make_signed(
        2,
        20_000_000_000,
        100_000,
        TransactionAction::Call(contract_addr),
        U256::zero(),
        Vec::new(),
    );
    let call_res = executor
        .execute_tx(ExecuteTx::from(call_ok), base_fee, None)
        .expect("contract call succeeds");
    assert!(call_res.exec_flag);
    assert_eq!(call_res.logs.len(), 1);

    // 5. Call deployed contract with non-empty calldata -> REVERT (exec_flag == false, 0 logs, nonce still increments)
    let call_rev = make_signed(
        3,
        20_000_000_000,
        100_000,
        TransactionAction::Call(contract_addr),
        U256::zero(),
        vec![0x01],
    );
    let rev_res = executor
        .execute_tx(ExecuteTx::from(call_rev), base_fee, None)
        .expect("reverted tx returns ApplyTxResult");
    assert!(!rev_res.exec_flag);
    assert!(rev_res.logs.is_empty());
    assert_eq!(executor.get_nonce(&sender), U256::from(4));

    // 6. Block gas limit exceeded returns error
    executor.update_total_gas_used(U256::from(990_000u64));
    let over_limit = make_signed(
        4,
        20_000_000_000,
        50_000,
        TransactionAction::Call(recipient),
        U256::zero(),
        Vec::new(),
    );
    let limit_err = executor
        .execute_tx(ExecuteTx::from(over_limit), base_fee, None)
        .unwrap_err()
        .to_string();
    assert!(
        limit_err.contains("block size limit exceeded"),
        "expected block size limit exceeded, got: {limit_err}"
    );

    let root = executor.commit(false).expect("commit succeeds");
    assert_ne!(root, GENESIS_STATE_ROOT);
    let _ = std::fs::remove_dir_all(dir);
}

#[test]
fn execute_tx_transferdomain_and_dst20_nonce_and_codehash_checks() {
    use ain_contracts::get_transfer_domain_contract;
    use crate::transaction::system::{DST20Data, ExecuteTx, SystemTx, TransferDomainData};

    let (_guard, mut backend, _trie_store, _storage, dir) = new_backend(Vicinity {
        block_number: U256::from(10),
        block_gas_limit: U256::from(30_000_000u64),
        ..Vicinity::default()
    });
    let mut executor = AinExecutor::new(&mut backend);

    let make_signed = |nonce: u64, to: H160, input: Vec<u8>| -> Box<SignedTx> {
        let tx = TransactionV2::Legacy(LegacyTransaction {
            nonce: U256::from(nonce),
            gas_price: U256::zero(),
            gas_limit: U256::zero(),
            action: TransactionAction::Call(to),
            value: U256::zero(),
            input,
            signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256).unwrap(),
        });
        Box::new(SignedTx::try_from(tx).expect("valid signed tx"))
    };

    let td_addr = get_transfer_domain_contract().fixed_address;

    // 1. TransferDomain nonce mismatch
    let td_bad_nonce = make_signed(5, td_addr, vec![0u8; 100]);
    let err = executor
        .execute_tx(
            ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                signed_tx: td_bad_nonce,
                direction: TransferDirection::EvmIn,
            })),
            U256::zero(),
            None,
        )
        .unwrap_err()
        .to_string();
    assert!(err.contains("nonce check failed"), "got: {err}");

    // 2. DST20Bridge nonce mismatch
    let dst_bad_nonce = make_signed(5, H160::from_low_u64_be(0x5678), vec![0u8; 132]);
    let err = executor
        .execute_tx(
            ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                signed_tx: dst_bad_nonce,
                contract_address: H160::from_low_u64_be(0x5678),
                direction: TransferDirection::EvmIn,
            })),
            U256::zero(),
            None,
        )
        .unwrap_err()
        .to_string();
    assert!(err.contains("nonce check failed"), "got: {err}");

    // 3. TransferDomain codehash mismatch when fixed address holds unexpected bytecode
    executor
        .deploy_contract(td_addr, Bytes(vec![0x60, 0x00, 0x00]), Vec::new())
        .unwrap();
    let td_mismatch = make_signed(0, td_addr, vec![0u8; 100]);
    let err = executor
        .execute_tx(
            ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                signed_tx: td_mismatch,
                direction: TransferDirection::EvmIn,
            })),
            U256::zero(),
            None,
        )
        .unwrap_err()
        .to_string();
    assert!(
        err.contains("transferdomain account codehash mismatch"),
        "expected codehash mismatch, got: {err}"
    );

    let _ = std::fs::remove_dir_all(dir);
}

#[test]
fn backend_selfdestruct_preserves_ancestor_storage_trie() {
    for df25_active in [false, true] {
        let (_guard, mut backend, trie_store, storage, dir) = new_backend(Vicinity {
            block_number: U256::from(1),
            ..Vicinity::default()
        });
        let contract = H160::from_low_u64_be(0x30701);
        let slot1 = H256::from_low_u64_be(1);
        let val1 = H256::from_low_u64_be(0xdeadbeef);
        let slot2 = H256::from_low_u64_be(2);
        let val2 = H256::from_low_u64_be(0xcafebabe);
        let code = vec![0x60, 0x01, 0x60, 0x00, 0x55];

        backend
            .apply_with_df25(
                contract,
                Some(Basic {
                    balance: U256::from(1_000),
                    nonce: U256::from(1),
                }),
                Some(code.clone()),
                vec![(slot1, val1), (slot2, val2)],
                true,
                df25_active,
            )
            .unwrap();
        let ancestor_root = backend.commit_with_df25(false, df25_active).unwrap();

        // Simulate SELFDESTRUCT / account deletion in a subsequent block with is_miner = false
        let mut child_backend = EVMBackend::from_root(
            ancestor_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity {
                block_number: U256::from(2),
                ..Vicinity::default()
            },
            None,
        )
        .unwrap();
        child_backend.apply_backend_with_df25(
            vec![Apply::<Vec<(H256, H256)>>::Delete { address: contract }],
            Vec::new(),
            true,
            df25_active,
        );
        let deleted_root = child_backend.commit_with_df25(false, df25_active).unwrap();
        assert_ne!(deleted_root, ancestor_root);

        // At deleted_root, the account must be removed from state trie
        let at_deleted = EVMBackend::from_root(
            deleted_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();
        assert!(!at_deleted.exists_with_df25(contract, df25_active));
        assert_eq!(at_deleted.storage_with_df25(contract, slot1, df25_active), H256::zero());

        // At ancestor_root, the contract and its storage trie must remain restorable
        let at_ancestor = EVMBackend::from_root(
            ancestor_root,
            Arc::clone(&trie_store),
            Arc::clone(&storage),
            Vicinity::default(),
            None,
        )
        .unwrap();
        assert!(at_ancestor.exists_with_df25(contract, df25_active));
        assert_eq!(at_ancestor.storage_with_df25(contract, slot1, df25_active), val1);
        assert_eq!(at_ancestor.storage_with_df25(contract, slot2, df25_active), val2);

        let _ = std::fs::remove_dir_all(dir);
    }
}

#[test]
fn genesis_state_root_from_json_persists_contract_codes() {
    let (_guard, trie_store, storage, dir) = new_temp_storage();
    let contract_addr = H160::from_low_u64_be(0x30702);
    let genesis_code = vec![0x60, 0x2a, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3];
    let genesis_json = format!(
        r#"{{
            "alloc": {{
                "{contract_addr:x}": {{
                    "balance": "0x10",
                    "code": [96, 42, 96, 0, 82, 96, 32, 96, 0, 243]
                }}
            }}
        }}"#
    );
    let json_path = dir.join("genesis.json");
    std::fs::write(&json_path, genesis_json).unwrap();

    let (state_root, _genesis) =
        TrieDBStore::genesis_state_root_from_json(&trie_store, &storage, json_path).unwrap();
    assert_ne!(state_root, GENESIS_STATE_ROOT);

    let restored = EVMBackend::from_root(
        state_root,
        Arc::clone(&trie_store),
        Arc::clone(&storage),
        Vicinity::default(),
        None,
    )
    .unwrap();
    let account = restored.get_account(&contract_addr).unwrap();
    assert!(!account.code_hash.is_zero());
    assert_eq!(restored.code(contract_addr), genesis_code);
    assert_eq!(
        storage
            .get_code_by_hash(contract_addr, account.code_hash)
            .unwrap(),
        Some(genesis_code)
    );
    assert_eq!(
        storage
            .get_block_deployed_code_hash(U256::zero(), contract_addr)
            .unwrap(),
        Some(account.code_hash)
    );

    let _ = std::fs::remove_dir_all(dir);
}
