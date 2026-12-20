use std::{cell::RefCell, rc::Rc};

use ain_contracts::{get_transfer_domain_contract, FixedContract};
use anyhow::format_err;
use ethereum::{AccessList, EIP658ReceiptData, Log, ReceiptV3};
use ethereum_types::{Bloom, H160, H256, U256};
use evm::{
    backend::{Apply, ApplyBackend, Backend, Basic},
    executor::stack::{MemoryStackState, StackExecutor, StackState, StackSubstateMetadata},
    Config, CreateScheme, ExitError, ExitReason, Transfer,
};

use log::trace;

use crate::{
    backend::EVMBackend,
    blocktemplate::ReceiptAndOptionalContractAddress,
    bytes::Bytes,
    contract::{
        bridge_dfi,
        dst20::{
            bridge_dst20_in, bridge_dst20_out, dst20_allowance, dst20_deploy_contract_tx,
            dst20_deploy_info, dst20_name_info, DST20BridgeInfo,
        },
        rename_contract_tx, DeployContractInfo,
    },
    core::EVMCoreService,
    evm::BlockContext,
    fee::{calculate_current_prepay_gas_fee, calculate_gas_fee},
    precompiles::{MetachainPrecompiles, TokenMigrationRecord, TokenSplitTracker},
    transaction::{
        system::{
            DST20Data, DeployContractData, ExecuteTx, SystemTx, TransferDirection,
            TransferDomainData, UpdateContractNameData,
        },
        SignedTx,
    },
    Result,
};

/// Wraps [`MemoryStackState`] to mirror EVM substate frame transitions
/// (`enter`, `exit_commit`, `exit_revert`, `exit_discard`) into a shared
/// [`TokenSplitTracker`] without modifying the external `evm` crate.
pub(crate) struct TrackingStackState<'backend, 'config, B: Backend> {
    inner: MemoryStackState<'backend, 'config, B>,
    tracker: Rc<RefCell<TokenSplitTracker>>,
}

impl<'backend, 'config, B: Backend> TrackingStackState<'backend, 'config, B> {
    pub(crate) fn new(
        inner: MemoryStackState<'backend, 'config, B>,
        tracker: Rc<RefCell<TokenSplitTracker>>,
    ) -> Self {
        Self { inner, tracker }
    }

    pub(crate) fn deconstruct(
        self,
    ) -> (
        impl IntoIterator<Item = Apply<impl IntoIterator<Item = (H256, H256)>>>,
        impl IntoIterator<Item = Log>,
    ) {
        self.inner.deconstruct()
    }
}

impl<'backend, 'config, B: Backend> Backend for TrackingStackState<'backend, 'config, B> {
    fn gas_price(&self) -> U256 {
        self.inner.gas_price()
    }
    fn origin(&self) -> H160 {
        self.inner.origin()
    }
    fn block_hash(&self, number: U256) -> H256 {
        self.inner.block_hash(number)
    }
    fn block_number(&self) -> U256 {
        self.inner.block_number()
    }
    fn block_coinbase(&self) -> H160 {
        self.inner.block_coinbase()
    }
    fn block_timestamp(&self) -> U256 {
        self.inner.block_timestamp()
    }
    fn block_difficulty(&self) -> U256 {
        self.inner.block_difficulty()
    }
    fn block_randomness(&self) -> Option<H256> {
        self.inner.block_randomness()
    }
    fn block_gas_limit(&self) -> U256 {
        self.inner.block_gas_limit()
    }
    fn block_base_fee_per_gas(&self) -> U256 {
        self.inner.block_base_fee_per_gas()
    }
    fn chain_id(&self) -> U256 {
        self.inner.chain_id()
    }
    fn exists(&self, address: H160) -> bool {
        self.inner.exists(address)
    }
    fn basic(&self, address: H160) -> Basic {
        self.inner.basic(address)
    }
    fn code(&self, address: H160) -> Vec<u8> {
        self.inner.code(address)
    }
    fn storage(&self, address: H160, key: H256) -> H256 {
        self.inner.storage(address, key)
    }
    fn original_storage(&self, address: H160, key: H256) -> Option<H256> {
        self.inner.original_storage(address, key)
    }
}

impl<'backend, 'config, B: Backend> StackState<'config>
    for TrackingStackState<'backend, 'config, B>
{
    fn metadata(&self) -> &StackSubstateMetadata<'config> {
        self.inner.metadata()
    }

    fn metadata_mut(&mut self) -> &mut StackSubstateMetadata<'config> {
        self.inner.metadata_mut()
    }

    fn enter(&mut self, gas_limit: u64, is_static: bool) {
        self.tracker.borrow_mut().enter();
        self.inner.enter(gas_limit, is_static);
    }

    fn exit_commit(&mut self) -> std::result::Result<(), ExitError> {
        let res = self.inner.exit_commit();
        if res.is_ok() {
            self.tracker.borrow_mut().exit_commit();
        }
        res
    }

    fn exit_revert(&mut self) -> std::result::Result<(), ExitError> {
        self.tracker.borrow_mut().exit_revert();
        self.inner.exit_revert()
    }

    fn exit_discard(&mut self) -> std::result::Result<(), ExitError> {
        self.tracker.borrow_mut().exit_discard();
        self.inner.exit_discard()
    }

    fn is_empty(&self, address: H160) -> bool {
        self.inner.is_empty(address)
    }

    fn deleted(&self, address: H160) -> bool {
        self.inner.deleted(address)
    }

    fn is_cold(&self, address: H160) -> bool {
        self.inner.is_cold(address)
    }

    fn is_storage_cold(&self, address: H160, key: H256) -> bool {
        self.inner.is_storage_cold(address, key)
    }

    fn inc_nonce(&mut self, address: H160) -> std::result::Result<(), ExitError> {
        self.inner.inc_nonce(address)
    }

    fn set_storage(&mut self, address: H160, key: H256, value: H256) {
        self.inner.set_storage(address, key, value);
    }

    fn reset_storage(&mut self, address: H160) {
        self.inner.reset_storage(address);
    }

    fn log(&mut self, address: H160, topics: Vec<H256>, data: Vec<u8>) {
        self.inner.log(address, topics, data);
    }

    fn set_deleted(&mut self, address: H160) {
        self.inner.set_deleted(address);
    }

    fn set_code(&mut self, address: H160, code: Vec<u8>) {
        self.inner.set_code(address, code);
    }

    fn transfer(&mut self, transfer: Transfer) -> std::result::Result<(), ExitError> {
        self.inner.transfer(transfer)
    }

    fn reset_balance(&mut self, address: H160) {
        self.inner.reset_balance(address);
    }

    fn touch(&mut self, address: H160) {
        self.inner.touch(address);
    }

    fn code_size(&self, address: H160) -> U256 {
        self.inner.code_size(address)
    }

    fn code_hash(&self, address: H160) -> H256 {
        self.inner.code_hash(address)
    }
}

#[derive(Debug)]
pub struct ExecutorContext<'a> {
    pub caller: H160,
    pub to: Option<H160>,
    pub value: U256,
    pub data: &'a [u8],
    pub gas_limit: u64,
    pub access_list: AccessList,
}

pub struct AinExecutor<'backend> {
    pub backend: &'backend mut EVMBackend,
}

/// Resolves the effective DVM block height used by height-gated EVM rules.
///
/// The normal execution path always provides a [`BlockContext`] carrying the
/// DVM height of the block that is being processed. The RPC tracer replays
/// blocks without such a context and falls back to the backend vicinity, which
/// is derived from the traced block header (`"DFI: <height>"` extra data) and
/// therefore refers to the very same block.
pub(crate) fn resolve_dvm_block(
    ctx_dvm_block: Option<u64>,
    vicinity_dvm_block: Option<u64>,
) -> Option<u64> {
    ctx_dvm_block.or(vicinity_dvm_block)
}

/// Returns whether the DF25-gated rules are active at the given DVM height.
///
/// The activation height is passed in explicitly to keep this helper free of
/// any C++ FFI dependency and thus unit-testable in isolation.
pub(crate) fn is_df25_active(dvm_block: Option<u64>, df25_height: u64) -> bool {
    dvm_block.is_some_and(|height| height >= df25_height)
}

// State update methods
impl<'backend> AinExecutor<'backend> {
    pub fn new(backend: &'backend mut EVMBackend) -> Self {
        Self { backend }
    }

    pub fn add_balance(&mut self, address: H160, amount: U256) -> Result<()> {
        self.backend.add_balance(address, amount)
    }

    pub fn sub_balance(&mut self, address: H160, amount: U256) -> Result<()> {
        self.backend.sub_balance(address, amount)
    }

    pub fn deploy_contract(
        &mut self,
        address: H160,
        bytecode: Bytes,
        storage: Vec<(H256, H256)>,
    ) -> Result<()> {
        self.backend.deploy_contract(&address, bytecode.0, storage)
    }

    pub fn update_storage(&mut self, address: H160, storage: Vec<(H256, H256)>) -> Result<()> {
        self.backend.update_storage(&address, storage)
    }

    pub fn update_total_gas_used(&mut self, gas_used: U256) {
        self.backend.update_vicinity_with_gas_used(gas_used)
    }

    pub fn commit(&mut self, is_miner: bool) -> Result<H256> {
        self.backend.commit(is_miner)
    }

    pub fn get_nonce(&self, address: &H160) -> U256 {
        self.backend.get_nonce(address)
    }
}

// EVM executor methods
impl<'backend> AinExecutor<'backend> {
    const CONFIG: Config = Config::shanghai();

    /// Read-only call
    pub fn call(&mut self, ctx: ExecutorContext) -> TxResponse {
        let metadata = StackSubstateMetadata::new(ctx.gas_limit, &Self::CONFIG);
        let df25_active = self
            .backend
            .vicinity
            .dvm_block
            .is_some_and(|h| h >= ain_cpp_imports::get_df25_height());
        let state = MemoryStackState::new(metadata, self.backend);
        let precompiles = MetachainPrecompiles::default().with_df25_active(df25_active);
        let mut executor = StackExecutor::new_with_precompiles(state, &Self::CONFIG, &precompiles);
        let access_list = ctx
            .access_list
            .into_iter()
            .map(|x| (x.address, x.storage_keys))
            .collect::<Vec<_>>();

        let (exit_reason, data) = match ctx.to {
            Some(address) => executor.transact_call(
                ctx.caller,
                address,
                ctx.value,
                ctx.data.to_vec(),
                ctx.gas_limit,
                access_list,
            ),
            None => {
                let contract_address =
                    executor.create_address(CreateScheme::Legacy { caller: ctx.caller });
                let (exit_reason, _) = executor.transact_create(
                    ctx.caller,
                    ctx.value,
                    ctx.data.to_vec(),
                    ctx.gas_limit,
                    access_list,
                );
                let code = executor.state().code(contract_address);
                (exit_reason, code)
            }
        };

        TxResponse {
            exit_reason,
            data,
            logs: Vec::new(),
            used_gas: executor.used_gas(),
            token_migrations: Vec::new(),
        }
    }

    /// Update state
    pub fn exec(
        &mut self,
        signed_tx: &SignedTx,
        gas_limit: U256,
        base_fee: U256,
        system_tx: bool,
        block_ctx: Option<&BlockContext>,
    ) -> Result<(TxResponse, ReceiptV3)> {
        let dvm_block = resolve_dvm_block(
            block_ctx.map(|ctx| ctx.dvm_block),
            self.backend.vicinity.dvm_block,
        );
        let df25_active = dvm_block.is_some_and(|h| h >= ain_cpp_imports::get_df25_height());
        self.exec_with_df25(
            signed_tx,
            gas_limit,
            base_fee,
            system_tx,
            block_ctx,
            df25_active,
        )
    }

    pub(crate) fn exec_with_df25(
        &mut self,
        signed_tx: &SignedTx,
        gas_limit: U256,
        base_fee: U256,
        system_tx: bool,
        block_ctx: Option<&BlockContext>,
        df25_active: bool,
    ) -> Result<(TxResponse, ReceiptV3)> {
        self.backend.update_vicinity_from_tx(signed_tx)?;
        trace!(
            "[Executor] Executing EVM TX with vicinity : {:?}",
            self.backend.vicinity
        );
        let ctx = ExecutorContext {
            caller: signed_tx.sender,
            to: signed_tx.to(),
            value: signed_tx.value(),
            data: signed_tx.data(),
            gas_limit: u64::try_from(gas_limit).unwrap_or(u64::MAX), // Sets to u64 if overflows
            access_list: signed_tx.access_list(),
        };

        let prepay_fee = if system_tx {
            U256::zero()
        } else {
            calculate_current_prepay_gas_fee(signed_tx, base_fee)?
        };

        if !system_tx {
            self.backend
                .deduct_prepay_gas_fee(signed_tx.sender, prepay_fee)?;
        }

        let metadata = StackSubstateMetadata::new(ctx.gas_limit, &Self::CONFIG);
        let token_split_tracker = Rc::new(RefCell::new(TokenSplitTracker::new()));
        let state = TrackingStackState::new(
            MemoryStackState::new(metadata, self.backend),
            Rc::clone(&token_split_tracker),
        );
        let precompiles = if let Some(block_ctx) = block_ctx {
            MetachainPrecompiles::new(block_ctx.mnview_ptr)
                .with_df25_active(df25_active)
                .with_token_split_tracker(Rc::clone(&token_split_tracker))
        } else {
            MetachainPrecompiles::default()
                .with_df25_active(df25_active)
                .with_token_split_tracker(Rc::clone(&token_split_tracker))
        };
        let mut executor = StackExecutor::new_with_precompiles(state, &Self::CONFIG, &precompiles);
        let access_list = ctx
            .access_list
            .into_iter()
            .map(|x| (x.address, x.storage_keys))
            .collect::<Vec<_>>();

        let (exit_reason, data) = match ctx.to {
            Some(address) => executor.transact_call(
                ctx.caller,
                address,
                ctx.value,
                ctx.data.to_vec(),
                ctx.gas_limit,
                access_list,
            ),
            None => executor.transact_create(
                ctx.caller,
                ctx.value,
                ctx.data.to_vec(),
                ctx.gas_limit,
                access_list,
            ),
        };

        let used_gas = if system_tx { 0u64 } else { executor.used_gas() };
        let total_gas_used = self.backend.vicinity.total_gas_used;
        let block_gas_limit = self.backend.vicinity.block_gas_limit;
        if !system_tx
            && total_gas_used
                .checked_add(U256::from(used_gas))
                .ok_or_else(|| format_err!("total_gas_used overflow"))?
                > block_gas_limit
        {
            return Err(format_err!(
                "[exec] block size limit exceeded, tx cannot make it into the block"
            )
            .into());
        }
        let (values, logs) = executor.into_state().deconstruct();
        let logs = logs.into_iter().collect::<Vec<_>>();
        let token_migrations = if exit_reason.is_succeed() {
            token_split_tracker.borrow_mut().take_committed()
        } else {
            Vec::new()
        };

        ApplyBackend::apply(self.backend, values, logs.clone(), true);

        if !system_tx {
            self.backend
                .refund_unused_gas_fee(signed_tx, U256::from(used_gas), base_fee)?;
        }

        let receipt = ReceiptV3::EIP1559(EIP658ReceiptData {
            logs_bloom: {
                let mut bloom: Bloom = Bloom::default();
                EVMCoreService::logs_bloom(logs.clone(), &mut bloom);
                bloom
            },
            status_code: u8::from(exit_reason.is_succeed()),
            logs: logs.clone(),
            used_gas: U256::from(used_gas),
        });

        Ok((
            TxResponse {
                exit_reason,
                data,
                logs,
                used_gas,
                token_migrations,
            },
            receipt,
        ))
    }
}

impl<'backend> AinExecutor<'backend> {
    /// System tx execution
    pub fn execute_tx(
        &mut self,
        tx: ExecuteTx,
        base_fee: U256,
        ctx: Option<&BlockContext>,
    ) -> Result<ApplyTxResult> {
        // Resolve the DVM block height once for all height-gated rules below.
        // The normal execution path provides the height via the block context,
        // while the RPC tracer replays blocks without one and falls back to the
        // backend vicinity, which holds the height of the replayed block.
        let dvm_block =
            resolve_dvm_block(ctx.map(|c| c.dvm_block), self.backend.vicinity.dvm_block);
        match tx {
            ExecuteTx::SignedTx(signed_tx) => {
                // Validate nonce
                let nonce = self.backend.get_nonce(&signed_tx.sender);
                if nonce != signed_tx.nonce() {
                    return Err(format_err!(
                        "[execute_tx] nonce check failed. Account nonce {}, signed_tx nonce {}",
                        nonce,
                        signed_tx.nonce(),
                    )
                    .into());
                }

                let (tx_response, receipt) =
                    self.exec(&signed_tx, signed_tx.gas_limit(), base_fee, false, ctx)?;

                trace!(
                    "[execute_tx] receipt : {:?}, exit_reason {:#?} for signed_tx : {:#x}",
                    receipt,
                    tx_response.exit_reason,
                    signed_tx.hash()
                );

                let gas_fee =
                    calculate_gas_fee(&signed_tx, U256::from(tx_response.used_gas), base_fee)?;

                Ok(ApplyTxResult {
                    tx: signed_tx,
                    exec_flag: tx_response.exit_reason.is_succeed(),
                    used_gas: U256::from(tx_response.used_gas),
                    logs: tx_response.logs,
                    gas_fee,
                    receipt: (receipt, None),
                    token_migrations: tx_response.token_migrations,
                })
            }
            ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                signed_tx,
                direction,
            })) => {
                // Validate nonce
                let nonce = self.backend.get_nonce(&signed_tx.sender);
                if nonce != signed_tx.nonce() {
                    return Err(format_err!(
                        "[execute_tx] nonce check failed. Account nonce {}, signed_tx nonce {}",
                        nonce,
                        signed_tx.nonce(),
                    )
                    .into());
                }

                let to = signed_tx.to().ok_or_else(|| {
                    format_err!("[execute_tx] Transfer domain missing recipient address")
                })?;
                let input = signed_tx.data();
                let amount_slice = input.get(68..100).ok_or_else(|| {
                    format_err!(
                        "[execute_tx] Transfer domain calldata too short: {} bytes",
                        input.len()
                    )
                })?;
                let amount = U256::from_big_endian(amount_slice);

                trace!(
                    "[execute_tx] Transfer domain: {} from address {:x?}, nonce {:x?}, to address {:x?}, amount: {}",
                    direction, signed_tx.sender, signed_tx.nonce(), to, amount,
                );

                let FixedContract {
                    contract,
                    fixed_address,
                    ..
                } = get_transfer_domain_contract();
                let mismatch = match self.backend.get_account(&fixed_address) {
                    None => false,
                    Some(account) => account.code_hash != contract.codehash,
                };
                if mismatch {
                    trace!(
                        "[execute_tx] {} failed with as transferdomain account codehash mismatch",
                        direction
                    );
                    return Err(format_err!(
                        "[execute_tx] {} failed with as transferdomain account codehash mismatch",
                        direction
                    )
                    .into());
                }

                if direction == TransferDirection::EvmIn {
                    let storage = bridge_dfi(self.backend, amount, direction)?;
                    self.update_storage(fixed_address, storage)?;
                    self.add_balance(fixed_address, amount)?;
                }

                let (tx_response, receipt) =
                    self.exec(&signed_tx, U256::MAX, U256::zero(), true, ctx)?;
                if !tx_response.exit_reason.is_succeed() {
                    return Err(format_err!(
                        "[execute_tx] Transfer domain failed VM execution {:?}",
                        tx_response.exit_reason
                    )
                    .into());
                }

                trace!(
                    "[execute_tx] receipt : {:?}, exit_reason {:#?} for signed_tx : {:#x}, logs: {:x?}",
                    receipt,
                    tx_response.exit_reason,
                    signed_tx.hash(),
                    tx_response.logs
                );

                if direction == TransferDirection::EvmOut {
                    let storage = bridge_dfi(self.backend, amount, direction)?;
                    self.update_storage(fixed_address, storage)?;
                    self.sub_balance(signed_tx.sender, amount)?;
                }

                Ok(ApplyTxResult {
                    tx: signed_tx,
                    exec_flag: true,
                    used_gas: U256::zero(),
                    logs: tx_response.logs,
                    gas_fee: U256::zero(),
                    receipt: (receipt, None),
                    token_migrations: Vec::new(),
                })
            }
            ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                signed_tx,
                contract_address,
                direction,
            })) => {
                // Validate nonce
                let nonce = self.backend.get_nonce(&signed_tx.sender);
                if nonce != signed_tx.nonce() {
                    return Err(format_err!(
                        "[execute_tx] nonce check failed. Account nonce {}, signed_tx nonce {}",
                        nonce,
                        signed_tx.nonce(),
                    )
                    .into());
                }

                let input = signed_tx.data();
                let amount_slice = input.get(100..132).ok_or_else(|| {
                    format_err!(
                        "[execute_tx] DST20Bridge calldata too short: {} bytes",
                        input.len()
                    )
                })?;
                let amount = U256::from_big_endian(amount_slice);

                trace!(
                    "[execute_tx] DST20Bridge from {}, contract_address {}, amount {}, direction {}",
                    signed_tx.sender, contract_address, amount, direction
                );

                let df25_active =
                    dvm_block.is_some_and(|h| h >= ain_cpp_imports::get_df25_height());

                if direction == TransferDirection::EvmIn {
                    let DST20BridgeInfo { address, storage } =
                        bridge_dst20_in(self.backend, contract_address, amount, df25_active)?;
                    self.update_storage(address, storage)?;
                }

                let allowance = dst20_allowance(direction, signed_tx.sender, amount);
                self.update_storage(contract_address, allowance)?;

                let (tx_response, receipt) =
                    self.exec(&signed_tx, U256::MAX, U256::zero(), true, ctx)?;
                if !tx_response.exit_reason.is_succeed() {
                    return Err(format_err!(
                        "[execute_tx] DST20 bridge failed VM execution {:?}, data {:?}",
                        tx_response.exit_reason,
                        tx_response.data
                    )
                    .into());
                }

                trace!(
                    "[execute_tx] receipt : {:?}, exit_reason {:#?} for signed_tx : {:#x}, logs: {:x?}",
                    receipt,
                    tx_response.exit_reason,
                    signed_tx.hash(),
                    tx_response.logs
                );

                if direction == TransferDirection::EvmOut {
                    let DST20BridgeInfo { address, storage } =
                        bridge_dst20_out(self.backend, contract_address, amount, df25_active)?;
                    self.update_storage(address, storage)?;
                }

                Ok(ApplyTxResult {
                    tx: signed_tx,
                    exec_flag: true,
                    used_gas: U256::zero(),
                    logs: tx_response.logs,
                    gas_fee: U256::zero(),
                    receipt: (receipt, None),
                    token_migrations: Vec::new(),
                })
            }
            ExecuteTx::SystemTx(SystemTx::DeployContract(DeployContractData {
                name,
                symbol,
                address,
                token_id,
            })) => {
                trace!(
                    "[execute_tx] DeployContract for address {:x?}, name {}, symbol {}",
                    address,
                    name,
                    symbol
                );

                let DeployContractInfo {
                    address,
                    bytecode,
                    storage,
                } = dst20_deploy_info(
                    self.backend,
                    dvm_block.unwrap_or(0),
                    address,
                    &name,
                    &symbol,
                )?;

                self.deploy_contract(address, bytecode, storage)?;
                let (tx, receipt) = dst20_deploy_contract_tx(token_id, &base_fee)?;

                Ok(ApplyTxResult {
                    tx,
                    exec_flag: true,
                    used_gas: U256::zero(),
                    logs: Vec::new(),
                    gas_fee: U256::zero(),
                    receipt: (receipt, Some(address)),
                    token_migrations: Vec::new(),
                })
            }
            ExecuteTx::SystemTx(SystemTx::UpdateContractName(UpdateContractNameData {
                name,
                symbol,
                address,
                token_id,
            })) => {
                trace!(
                    "[execute_tx] Rename contract for address {:x?}, name {}, symbol {}",
                    address,
                    name,
                    symbol
                );

                let storage = dst20_name_info(dvm_block.unwrap_or(0), &name, &symbol)?;

                self.update_storage(address, storage)?;
                let (tx, receipt) = rename_contract_tx(token_id, &base_fee)?;

                Ok(ApplyTxResult {
                    tx,
                    used_gas: U256::zero(),
                    logs: Vec::new(),
                    gas_fee: U256::zero(),
                    receipt: (receipt, Some(address)),
                    exec_flag: true,
                    token_migrations: Vec::new(),
                })
            }
        }
    }
}

#[derive(Debug)]
pub struct ApplyTxResult {
    pub tx: Box<SignedTx>,
    pub exec_flag: bool,
    pub used_gas: U256,
    pub logs: Vec<Log>,
    pub gas_fee: U256,
    pub receipt: ReceiptAndOptionalContractAddress,
    pub token_migrations: Vec<TokenMigrationRecord>,
}

#[derive(Debug)]
pub struct TxResponse {
    pub exit_reason: ExitReason,
    pub data: Vec<u8>,
    pub logs: Vec<Log>,
    pub used_gas: u64,
    pub token_migrations: Vec<TokenMigrationRecord>,
}

#[cfg(test)]
mod tests {
    use ain_contracts::{
        get_dst20_contract, get_dst20_contract_for_height, is_valid_dst20_codehash,
    };
    use ethereum_types::H256;

    use super::{is_df25_active, resolve_dvm_block};

    const DF25_HEIGHT: u64 = 100;

    #[test]
    fn resolve_dvm_block_prefers_the_block_context() {
        assert_eq!(resolve_dvm_block(Some(120), Some(110)), Some(120));
    }

    #[test]
    fn resolve_dvm_block_falls_back_to_the_vicinity() {
        // The RPC tracer replays blocks without a block context and relies on
        // the backend vicinity, which holds the height of the replayed block.
        assert_eq!(resolve_dvm_block(None, Some(110)), Some(110));
    }

    #[test]
    fn resolve_dvm_block_without_any_height() {
        assert_eq!(resolve_dvm_block(None, None), None);
    }

    #[test]
    fn df25_is_inactive_below_the_activation_height() {
        assert!(!is_df25_active(Some(DF25_HEIGHT - 1), DF25_HEIGHT));
    }

    #[test]
    fn df25_is_active_at_and_above_the_activation_height() {
        assert!(is_df25_active(Some(DF25_HEIGHT), DF25_HEIGHT));
        assert!(is_df25_active(Some(DF25_HEIGHT + 1), DF25_HEIGHT));
    }

    #[test]
    fn df25_is_inactive_without_any_height() {
        assert!(!is_df25_active(None, DF25_HEIGHT));
    }

    #[test]
    fn dst20_codehash_gate_follows_the_resolved_height() {
        let legacy_hash = get_dst20_contract().codehash;
        let df25_hash = get_dst20_contract_for_height(true).codehash;
        let foreign_hash = H256::from_low_u64_be(0xdeadbeef);

        // A foreign code hash is never accepted, no matter which height is resolved.
        assert!(!is_valid_dst20_codehash(foreign_hash, false));
        assert!(!is_valid_dst20_codehash(foreign_hash, true));

        // The legacy facade stays valid at any height.
        assert!(is_valid_dst20_codehash(legacy_hash, false));
        assert!(is_valid_dst20_codehash(legacy_hash, true));

        if df25_hash != legacy_hash {
            // Below DF25Height the DF25 facade is not accepted yet ...
            let below = resolve_dvm_block(None, Some(DF25_HEIGHT - 1));
            assert!(!is_df25_active(below, DF25_HEIGHT));
            assert!(!is_valid_dst20_codehash(df25_hash, false));

            // ... at/above DF25Height it is.
            let above = resolve_dvm_block(None, Some(DF25_HEIGHT));
            assert!(is_df25_active(above, DF25_HEIGHT));
            assert!(is_valid_dst20_codehash(df25_hash, true));
        }
    }

    #[test]
    fn tracking_stack_state_mirrors_substate_commit_revert_and_discard() {
        use std::{cell::RefCell, collections::BTreeMap, rc::Rc};

        use evm::{
            backend::{MemoryBackend, MemoryVicinity},
            executor::stack::{MemoryStackState, StackState, StackSubstateMetadata},
            Config,
        };

        use super::{TokenMigrationRecord, TokenSplitTracker, TrackingStackState};

        let config = Config::shanghai();
        let vicinity = MemoryVicinity {
            gas_price: Default::default(),
            origin: Default::default(),
            chain_id: Default::default(),
            block_hashes: Vec::new(),
            block_number: Default::default(),
            block_coinbase: Default::default(),
            block_timestamp: Default::default(),
            block_difficulty: Default::default(),
            block_randomness: None,
            block_gas_limit: Default::default(),
            block_base_fee_per_gas: Default::default(),
        };
        let backend = MemoryBackend::new(&vicinity, BTreeMap::new());
        let tracker = Rc::new(RefCell::new(TokenSplitTracker::new()));
        let mut state = TrackingStackState::new(
            MemoryStackState::new(StackSubstateMetadata::new(1_000_000, &config), &backend),
            Rc::clone(&tracker),
        );

        let m_commit = TokenMigrationRecord {
            old_id: 1,
            old_amount: 100,
            new_id: 2,
            new_amount: 200,
        };
        let m_revert = TokenMigrationRecord {
            old_id: 1,
            old_amount: 300,
            new_id: 2,
            new_amount: 600,
        };
        let m_discard = TokenMigrationRecord {
            old_id: 1,
            old_amount: 400,
            new_id: 2,
            new_amount: 800,
        };

        state.enter(0, false);
        tracker.borrow_mut().record(m_commit);
        state.exit_commit().expect("commit succeeds");

        state.enter(0, false);
        tracker.borrow_mut().record(m_revert);
        state.exit_revert().expect("revert succeeds");

        state.enter(0, false);
        tracker.borrow_mut().record(m_discard);
        state.exit_discard().expect("discard succeeds");

        assert_eq!(tracker.borrow_mut().take_committed(), vec![m_commit]);
    }

    #[test]
    fn test_execute_tx_signed_and_system_paths_and_helpers() {
        use std::sync::Arc;

        use ethereum::{LegacyTransaction, TransactionAction, TransactionSignature, TransactionV2};
        use ethereum_types::{H160, U256};

        use super::*;
        use crate::{
            backend::{EVMBackend, Vicinity},
            bytes::Bytes,
            evm_unit_tests::{test_trie_store, vsdb_lock},
            storage::Storage,
            transaction::{
                system::{DST20Data, ExecuteTx, SystemTx, TransferDirection, TransferDomainData},
                SignedTx, LOWER_H256,
            },
            trie::GENESIS_STATE_ROOT,
        };

        let _guard = vsdb_lock();
        let trie_store = test_trie_store();
        let dir =
            std::env::temp_dir().join(format!("ain_evm_executor_tx_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let storage = Arc::new(Storage::new(&dir).unwrap());
        let mut backend = EVMBackend::from_root(
            GENESIS_STATE_ROOT,
            trie_store,
            storage,
            Vicinity {
                block_gas_limit: U256::from(30_000_000),
                block_base_fee_per_gas: U256::from(10_000_000_000u64),
                ..Vicinity::default()
            },
            None,
        )
        .unwrap();

        let base_fee = U256::from(10_000_000_000u64);
        let mut executor = AinExecutor::new(&mut backend);

        // Deploy a minimal STOP contract and update its storage
        let contract_addr = H160::from_low_u64_be(0x7777);
        executor
            .deploy_contract(
                contract_addr,
                Bytes::from(vec![0x00]),
                vec![(H256::zero(), H256::from_low_u64_be(1))],
            )
            .unwrap();
        executor
            .update_storage(
                contract_addr,
                vec![(H256::from_low_u64_be(1), H256::from_low_u64_be(2))],
            )
            .unwrap();
        executor.update_total_gas_used(U256::from(1000));

        // Direct call() to STOP contract succeeds
        let call_res = executor.call(ExecutorContext {
            caller: H160::from_low_u64_be(0x1234),
            to: Some(contract_addr),
            value: U256::zero(),
            data: &[],
            gas_limit: 50_000,
            access_list: vec![],
        });
        assert!(call_res.exit_reason.is_succeed());

        // SignedTx helper
        let make_signed = |nonce: u64, input: Vec<u8>, action: TransactionAction| {
            Box::new(
                SignedTx::try_from(TransactionV2::Legacy(LegacyTransaction {
                    nonce: U256::from(nonce),
                    gas_price: base_fee,
                    gas_limit: U256::from(100_000),
                    action,
                    value: U256::zero(),
                    input,
                    signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256).unwrap(),
                }))
                .unwrap(),
            )
        };

        // TransferDomain nonce mismatch & short calldata
        let bad_nonce_td = make_signed(5, vec![0u8; 132], TransactionAction::Call(H160::zero()));
        assert!(executor
            .execute_tx(
                ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                    signed_tx: bad_nonce_td,
                    direction: TransferDirection::EvmIn,
                })),
                base_fee,
                None,
            )
            .is_err());

        let short_td = make_signed(0, vec![0u8; 10], TransactionAction::Call(H160::zero()));
        assert!(executor
            .execute_tx(
                ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                    signed_tx: short_td,
                    direction: TransferDirection::EvmIn,
                })),
                base_fee,
                None,
            )
            .is_err());

        // DST20Bridge nonce mismatch & short calldata
        let dst20_addr = ain_contracts::dst20_address_from_token_id(1).unwrap();
        let bad_nonce_dst = make_signed(5, vec![0u8; 132], TransactionAction::Call(dst20_addr));
        assert!(executor
            .execute_tx(
                ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                    signed_tx: bad_nonce_dst,
                    contract_address: dst20_addr,
                    direction: TransferDirection::EvmIn,
                })),
                base_fee,
                None,
            )
            .is_err());

        let short_dst = make_signed(0, vec![0u8; 10], TransactionAction::Call(dst20_addr));
        assert!(executor
            .execute_tx(
                ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                    signed_tx: short_dst,
                    contract_address: dst20_addr,
                    direction: TransferDirection::EvmIn,
                })),
                base_fee,
                None,
            )
            .is_err());

        // Regular SignedTx: fund sender and execute a simple value-0 call
        let tx = make_signed(0, vec![], TransactionAction::Call(contract_addr));
        executor
            .add_balance(tx.sender, U256::from(1_000_000_000_000_000_000u64))
            .unwrap();
        let res = executor
            .execute_tx(ExecuteTx::SignedTx(tx), base_fee, None)
            .unwrap();
        assert!(res.exec_flag);
        assert_eq!(res.used_gas, U256::from(21_000));
        assert_eq!(res.gas_fee, U256::from(21_000) * base_fee);

        let root = executor.commit(false).unwrap();
        assert_ne!(root, GENESIS_STATE_ROOT);

        let _ = std::fs::remove_dir_all(&dir);
    }
}
