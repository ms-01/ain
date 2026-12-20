pub mod dst20;

use ain_contracts::{
    get_dfi_instrinics_registry_contract, get_dfi_intrinsics_v1_contract,
    get_dfi_reserved_contract, get_transfer_domain_contract, get_transfer_domain_v1_contract,
    Contract, FixedContract, IMPLEMENTATION_SLOT,
};
use anyhow::format_err;
use ethbloom::Bloom;
use ethereum::{
    EIP1559ReceiptData, LegacyTransaction, ReceiptV3, TransactionAction, TransactionSignature,
    TransactionV2,
};
use ethereum_types::{H160, H256, U256};
use log::trace;
use sha3::{Digest, Keccak256};

use crate::{
    backend::EVMBackend,
    bytes::Bytes,
    executor::AinExecutor,
    transaction::{system::TransferDirection, SignedTx, LOWER_H256},
    Result,
};

pub fn u256_to_h256(input: U256) -> H256 {
    let mut bytes = [0_u8; 32];
    input.to_big_endian(&mut bytes);

    H256::from(bytes)
}

pub fn h160_to_h256(h160: H160) -> H256 {
    let mut h256 = H256::zero();
    h256.0[12..].copy_from_slice(&h160.0);
    h256
}

pub fn get_abi_encoded_string(input: &str) -> Result<H256> {
    let length = input.len();
    if length > 31 {
        return Err(format_err!(
            "ABI short string exceeds maximum length of 31 bytes (got {length})"
        )
        .into());
    }

    let mut storage_value = H256::default();
    storage_value.0[31] = (length * 2) as u8;
    storage_value.0[..length].copy_from_slice(input.as_bytes());

    Ok(storage_value)
}

pub fn get_address_storage_index(slot: H256, address: H160) -> H256 {
    // padded key
    let key = H256::from(address);

    // keccak256(padded key + padded slot)
    let mut hasher = Keccak256::new();
    hasher.update(key.as_fixed_bytes());
    hasher.update(slot.as_fixed_bytes());
    let hash_result = hasher.finalize();

    let mut index_bytes = [0u8; 32];
    index_bytes.copy_from_slice(&hash_result);

    H256::from(index_bytes)
}

pub fn get_uint_storage_index(slot: H256, num: u64) -> H256 {
    // padded key
    let key = H256::from_low_u64_be(num);

    // keccak256(padded key + padded slot)
    let mut hasher = Keccak256::new();
    hasher.update(key.as_fixed_bytes());
    hasher.update(slot.as_fixed_bytes());
    let hash_result = hasher.finalize();

    let mut index_bytes = [0u8; 32];
    index_bytes.copy_from_slice(&hash_result);

    H256::from(index_bytes)
}

pub struct DeployContractInfo {
    pub address: H160,
    pub storage: Vec<(H256, H256)>,
    pub bytecode: Bytes,
}

pub fn dfi_intrinsics_registry_deploy_info(addresses: Vec<H160>) -> DeployContractInfo {
    let FixedContract {
        contract,
        fixed_address,
    } = get_dfi_instrinics_registry_contract();

    let storage = addresses
        .into_iter()
        .enumerate()
        .map(|(index, address)| {
            (
                get_uint_storage_index(H256::from_low_u64_be(0), index as u64),
                h160_to_h256(address),
            )
        })
        .collect();

    DeployContractInfo {
        address: fixed_address,
        bytecode: Bytes::from(contract.runtime_bytecode),
        storage,
    }
}
/// Returns address, bytecode and storage with incremented count for the counter contract
pub fn dfi_intrinsics_v1_deploy_info(
    dvm_block_number: u64,
    evm_block_number: U256,
) -> Result<DeployContractInfo> {
    let FixedContract {
        contract,
        fixed_address,
        ..
    } = get_dfi_intrinsics_v1_contract();

    Ok(DeployContractInfo {
        address: fixed_address,
        bytecode: Bytes::from(contract.runtime_bytecode),
        storage: vec![
            (H256::from_low_u64_be(0), u256_to_h256(U256::one())),
            (H256::from_low_u64_be(1), u256_to_h256(evm_block_number)),
            (
                H256::from_low_u64_be(2),
                u256_to_h256(U256::from(dvm_block_number)),
            ),
        ],
    })
}

pub fn transfer_domain_deploy_info(implementation_address: H160) -> Result<DeployContractInfo> {
    let FixedContract {
        contract,
        fixed_address,
        ..
    } = get_transfer_domain_contract();

    Ok(DeployContractInfo {
        address: fixed_address,
        bytecode: Bytes::from(contract.runtime_bytecode),
        storage: vec![(IMPLEMENTATION_SLOT, h160_to_h256(implementation_address))],
    })
}

/// Returns transfer domain address, bytecode and null storage
pub fn transfer_domain_v1_contract_deploy_info() -> DeployContractInfo {
    let FixedContract {
        contract,
        fixed_address,
    } = get_transfer_domain_v1_contract();

    DeployContractInfo {
        address: fixed_address,
        bytecode: Bytes::from(contract.runtime_bytecode),
        storage: Vec::new(),
    }
}

pub fn bridge_dfi(
    backend: &EVMBackend,
    amount: U256,
    direction: TransferDirection,
) -> Result<Vec<(H256, H256)>> {
    let FixedContract { fixed_address, .. } = get_transfer_domain_contract();

    let total_supply_index = H256::from_low_u64_be(1);
    let total_supply = backend.get_contract_storage(fixed_address, total_supply_index)?;

    let new_total_supply = if direction == TransferDirection::EvmOut {
        total_supply.checked_sub(amount)
    } else {
        total_supply.checked_add(amount)
    };

    let new_total_supply =
        new_total_supply.ok_or_else(|| format_err!("Total supply overflow/underflow"))?;

    Ok(vec![(total_supply_index, u256_to_h256(new_total_supply))])
}

pub fn reserve_intrinsics_namespace(executor: &mut AinExecutor) -> Result<()> {
    let Contract {
        runtime_bytecode, ..
    } = get_dfi_reserved_contract();
    let addresses = (0..128)
        .map(|token_id| ain_contracts::intrinsics_address_from_id(token_id).unwrap())
        .collect::<Vec<H160>>();

    for address in addresses {
        trace!(
            "[reserve_intrinsics_namespace] Deploying address to {:#?}",
            address
        );
        executor.deploy_contract(address, runtime_bytecode.clone().into(), Vec::new())?;
    }

    Ok(())
}

pub fn deploy_contract_tx(bytecode: Vec<u8>, base_fee: &U256) -> Result<(SignedTx, ReceiptV3)> {
    let tx = TransactionV2::Legacy(LegacyTransaction {
        nonce: U256::zero(),
        gas_price: *base_fee,
        gas_limit: U256::from(u64::MAX),
        action: TransactionAction::Create,
        value: U256::zero(),
        input: bytecode,
        signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256)
            .ok_or(format_err!("Invalid transaction signature format"))?,
    })
    .try_into()?;

    let receipt = get_default_successful_receipt();

    Ok((tx, receipt))
}

pub fn rename_contract_tx(token_id: u64, base_fee: &U256) -> Result<(Box<SignedTx>, ReceiptV3)> {
    let tx = TransactionV2::Legacy(LegacyTransaction {
        nonce: U256::from(token_id),
        gas_price: *base_fee,
        gas_limit: U256::from(u64::MAX),
        action: TransactionAction::Create,
        value: U256::zero(),
        input: Vec::new(),
        signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256)
            .ok_or(format_err!("Invalid transaction signature format"))?,
    })
    .try_into()?;

    let receipt = get_default_successful_receipt();

    Ok((Box::new(tx), receipt))
}

fn get_default_successful_receipt() -> ReceiptV3 {
    ReceiptV3::Legacy(EIP1559ReceiptData {
        status_code: 1u8,
        used_gas: U256::zero(),
        logs_bloom: Bloom::default(),
        logs: Vec::new(),
    })
}

#[cfg(test)]
mod tests {
    use std::sync::Arc;

    use super::*;
    use crate::{
        backend::Vicinity,
        evm_unit_tests::{test_trie_store, vsdb_lock},
        storage::Storage,
        trie::GENESIS_STATE_ROOT,
    };

    #[test]
    fn test_encoding_and_storage_index_helpers() {
        assert_eq!(u256_to_h256(U256::zero()), H256::zero());
        assert_eq!(
            u256_to_h256(U256::from(0x1234u64)),
            H256::from_low_u64_be(0x1234)
        );

        let addr = H160::from_low_u64_be(0xABCD);
        let padded = h160_to_h256(addr);
        assert_eq!(&padded.0[..12], &[0u8; 12]);
        assert_eq!(&padded.0[12..], &addr.0);

        let encoded = get_abi_encoded_string("DFI").unwrap();
        assert_eq!(&encoded.0[..3], b"DFI");
        assert_eq!(encoded.0[31], 6);

        let slot = H256::from_low_u64_be(1);
        let addr_idx_1 = get_address_storage_index(slot, addr);
        let addr_idx_2 = get_address_storage_index(slot, H160::from_low_u64_be(0xABCE));
        assert_ne!(addr_idx_1, H256::zero());
        assert_ne!(addr_idx_1, addr_idx_2);

        let uint_idx_0 = get_uint_storage_index(slot, 0);
        let uint_idx_1 = get_uint_storage_index(slot, 1);
        assert_ne!(uint_idx_0, H256::zero());
        assert_ne!(uint_idx_0, uint_idx_1);
    }

    #[test]
    fn test_get_abi_encoded_string_bounds() {
        let empty = get_abi_encoded_string("").unwrap();
        assert_eq!(empty, H256::zero());

        let exact_31 = "a".repeat(31);
        let encoded_31 = get_abi_encoded_string(&exact_31).unwrap();
        assert_eq!(&encoded_31.0[..31], exact_31.as_bytes());
        assert_eq!(encoded_31.0[31], 62);

        let len_32 = "b".repeat(32);
        assert!(get_abi_encoded_string(&len_32).is_err());

        let len_64 = "c".repeat(64);
        assert!(get_abi_encoded_string(&len_64).is_err());
    }

    #[test]
    fn test_deploy_info_and_system_contract_tx_builders() {
        let a1 = H160::from_low_u64_be(1);
        let a2 = H160::from_low_u64_be(2);
        let reg = dfi_intrinsics_registry_deploy_info(vec![a1, a2]);
        assert_eq!(
            reg.address,
            get_dfi_instrinics_registry_contract().fixed_address
        );
        assert!(!reg.bytecode.0.is_empty());
        assert_eq!(reg.storage.len(), 2);
        assert_eq!(
            reg.storage[0],
            (get_uint_storage_index(H256::zero(), 0), h160_to_h256(a1))
        );
        assert_eq!(
            reg.storage[1],
            (get_uint_storage_index(H256::zero(), 1), h160_to_h256(a2))
        );

        let v1 = dfi_intrinsics_v1_deploy_info(42, U256::from(7)).unwrap();
        assert_eq!(v1.address, get_dfi_intrinsics_v1_contract().fixed_address);
        assert_eq!(v1.storage.len(), 3);
        assert_eq!(v1.storage[0].1, u256_to_h256(U256::one()));
        assert_eq!(v1.storage[1].1, u256_to_h256(U256::from(7)));
        assert_eq!(v1.storage[2].1, u256_to_h256(U256::from(42)));

        let impl_addr = H160::from_low_u64_be(0x99);
        let td = transfer_domain_deploy_info(impl_addr).unwrap();
        assert_eq!(td.address, get_transfer_domain_contract().fixed_address);
        assert_eq!(
            td.storage,
            vec![(IMPLEMENTATION_SLOT, h160_to_h256(impl_addr))]
        );

        let td_v1 = transfer_domain_v1_contract_deploy_info();
        assert_eq!(
            td_v1.address,
            get_transfer_domain_v1_contract().fixed_address
        );
        assert!(td_v1.storage.is_empty());
        assert!(!td_v1.bytecode.0.is_empty());

        let base_fee = U256::from(10_000_000_000u64);
        let (tx, receipt) = deploy_contract_tx(vec![0x60, 0x00], &base_fee).unwrap();
        assert_eq!(tx.gas_price(), base_fee);
        assert_eq!(tx.data(), &[0x60, 0x00]);
        assert!(matches!(
            receipt,
            ReceiptV3::Legacy(EIP1559ReceiptData { status_code: 1, .. })
        ));

        let (rtx, rreceipt) = rename_contract_tx(55, &base_fee).unwrap();
        assert_eq!(rtx.nonce(), U256::from(55));
        assert_eq!(rtx.gas_price(), base_fee);
        assert!(matches!(
            rreceipt,
            ReceiptV3::Legacy(EIP1559ReceiptData { status_code: 1, .. })
        ));
    }

    #[test]
    fn test_bridge_dfi_and_reserve_intrinsics_namespace() {
        let _guard = vsdb_lock();
        let trie_store = test_trie_store();
        let dir =
            std::env::temp_dir().join(format!("ain_evm_contract_mod_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let storage = Arc::new(Storage::new(&dir).unwrap());
        let mut backend = EVMBackend::from_root(
            GENESIS_STATE_ROOT,
            trie_store,
            storage,
            Vicinity::default(),
            None,
        )
        .unwrap();

        let td_addr = get_transfer_domain_contract().fixed_address;
        let supply_slot = H256::from_low_u64_be(1);

        // Bridge in from 0 -> 100
        let in_updates = bridge_dfi(&backend, U256::from(100), TransferDirection::EvmIn).unwrap();
        assert_eq!(
            in_updates,
            vec![(supply_slot, u256_to_h256(U256::from(100)))]
        );

        // Underflow on EvmOut when supply is 0
        assert!(bridge_dfi(&backend, U256::from(1), TransferDirection::EvmOut).is_err());

        // Apply storage and test EvmOut success & EvmIn overflow
        {
            let mut executor = AinExecutor::new(&mut backend);
            reserve_intrinsics_namespace(&mut executor).unwrap();
            executor
                .deploy_contract(td_addr, Bytes::from(vec![0x00]), in_updates)
                .unwrap();
        }

        let out_updates = bridge_dfi(&backend, U256::from(40), TransferDirection::EvmOut).unwrap();
        assert_eq!(
            out_updates,
            vec![(supply_slot, u256_to_h256(U256::from(60)))]
        );
        assert!(bridge_dfi(&backend, U256::MAX, TransferDirection::EvmIn).is_err());

        // Verify reserved intrinsics namespace deployed
        let first_reserved = ain_contracts::intrinsics_address_from_id(0).unwrap();
        let last_reserved = ain_contracts::intrinsics_address_from_id(127).unwrap();
        assert!(backend.get_account(&first_reserved).is_some());
        assert!(backend.get_account(&last_reserved).is_some());

        let _ = std::fs::remove_dir_all(&dir);
    }
}
