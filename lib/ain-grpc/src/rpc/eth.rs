use std::{collections::BTreeMap, convert::Into, str::FromStr, sync::Arc};

use ain_cpp_imports::get_eth_priv_key;
use ain_evm::{
    backend::Vicinity,
    bytes::Bytes,
    core::EthCallArgs,
    evm::EVMServices,
    executor::TxResponse,
    filters::FilterCriteria,
    storage::traits::{BlockStorage, ReceiptStorage, TransactionStorage},
    transaction::SignedTx,
};
use ethereum::{EnvelopedEncodable, TransactionV2};
use ethereum_types::{H160, H256, U256};
use evm::{Config, ExitError, ExitReason};
use jsonrpsee::{core::RpcResult, proc_macros::rpc, types::ErrorObjectOwned};
use log::trace;
use secp256k1::{ecdsa::RecoverableSignature, Message, SecretKey};

use crate::{
    block::{BlockNumber, RpcBlock, RpcFeeHistory},
    call_request::{override_to_overlay, AccessListResult, CallRequest, CallStateOverride},
    codegen::types::EthTransactionInfo,
    errors::{to_custom_err, RPCError},
    filters::{GetFilterChangesResult, NewFilterRequest},
    logs::{GetLogsRequest, LogResult},
    receipt::ReceiptResult,
    sync::{SyncInfo, SyncState},
    transaction_request::{TransactionMessage, TransactionRequest},
    utils::{format_h256, format_u256, try_get_reverted_error_or_default},
};

use super::common::{committed_block_number, pending_transactions, resolve_block};

#[rpc(server, client, namespace = "eth")]
pub trait MetachainRPC {
    // ----------------------------------------
    // Client
    // ----------------------------------------

    /// Makes a call to the Ethereum node without creating a transaction on the blockchain.
    /// Returns the output data as a hexadecimal string.
    #[method(name = "call")]
    fn call(
        &self,
        input: CallRequest,
        block_number: Option<BlockNumber>,
        state_overrides: Option<BTreeMap<H160, CallStateOverride>>,
    ) -> RpcResult<Bytes>;

    /// Retrieves the list of accounts managed by the node.
    /// Returns a vector of Ethereum addresses as hexadecimal strings.
    #[method(name = "accounts")]
    fn accounts(&self) -> RpcResult<Vec<String>>;

    /// Returns the current chain ID as a hexadecimal string.
    #[method(name = "chainId")]
    fn chain_id(&self) -> RpcResult<String>;

    #[method(name = "syncing")]
    fn syncing(&self) -> RpcResult<SyncState>;

    // ----------------------------------------
    // Block
    // ----------------------------------------

    /// Returns the current block number as U256.
    #[method(name = "blockNumber")]
    fn block_number(&self) -> RpcResult<U256>;

    /// Retrieves a specific block, identified by its block number.
    /// Returns full transaction info or transaction hash depending on full_transactions param
    #[method(name = "getBlockByNumber")]
    fn get_block_by_number(
        &self,
        block_number: BlockNumber,
        full_transactions: Option<bool>,
    ) -> RpcResult<Option<RpcBlock>>;

    /// Retrieves a specific block, identified by its hash.
    #[method(name = "getBlockByHash")]
    fn get_block_by_hash(
        &self,
        hash: H256,
        full_transactions: Option<bool>,
    ) -> RpcResult<Option<RpcBlock>>;

    /// Retrieves the transaction count for a specific block, identified by its hash.
    #[method(name = "getBlockTransactionCountByHash")]
    fn get_block_transaction_count_by_hash(&self, hash: H256) -> RpcResult<usize>;

    /// Retrieves the transaction count for a specific block, identified by its block number.
    #[method(name = "getBlockTransactionCountByNumber")]
    fn get_block_transaction_count_by_number(&self, number: BlockNumber) -> RpcResult<usize>;

    // ----------------------------------------
    // Mining
    // ----------------------------------------

    /// Checks if the node is currently mining.
    #[method(name = "mining")]
    fn mining(&self) -> RpcResult<bool>;

    /// Returns the hash of the current block, the seedHash, and the boundary condition to be met ("target").
    #[method(name = "getWork")]
    fn get_work(&self) -> RpcResult<Vec<String>>;

    /// Submits a proof of work solution to the node.
    /// Always returns false
    #[method(name = "submitWork")]
    fn submit_work(&self, nonce: String, hash: String, digest: String) -> RpcResult<bool>;

    /// Retrieves the current hash rate of the node.
    /// Always returns 0x0
    #[method(name = "hashrate")]
    fn hash_rate(&self) -> RpcResult<String>;

    /// Submit mining hashrate.
    /// Always returns false
    #[method(name = "submitHashrate")]
    fn submit_hashrate(&self, hashrate: String, id: String) -> RpcResult<bool>;

    // ----------------------------------------
    // Transaction
    // ----------------------------------------

    /// Retrieves a specific transaction, identified by its hash.
    #[method(name = "getTransactionByHash")]
    fn get_transaction_by_hash(&self, hash: H256) -> RpcResult<Option<EthTransactionInfo>>;

    /// Retrieves a specific transaction, identified by the block hash and transaction index.
    #[method(name = "getTransactionByBlockHashAndIndex")]
    fn get_transaction_by_block_hash_and_index(
        &self,
        hash: H256,
        index: U256,
    ) -> RpcResult<Option<EthTransactionInfo>>;

    /// Retrieves a specific transaction, identified by the block number and transaction index.
    #[method(name = "getTransactionByBlockNumberAndIndex")]
    fn get_transaction_by_block_number_and_index(
        &self,
        block_number: U256,
        index: U256,
    ) -> RpcResult<Option<EthTransactionInfo>>;

    /// Retrieves the list of pending transactions.
    #[method(name = "pendingTransactions")]
    fn get_pending_transaction(&self) -> RpcResult<Vec<EthTransactionInfo>>;

    /// Retrieves the receipt of a specific transaction, identified by its hash.
    #[method(name = "getTransactionReceipt")]
    fn get_receipt(&self, hash: H256) -> RpcResult<Option<ReceiptResult>>;

    /// Create access list from a specified transaction call context.
    #[method(name = "createAccessList")]
    fn create_access_list(
        &self,
        call: CallRequest,
        block_number: Option<BlockNumber>,
    ) -> RpcResult<AccessListResult>;

    // ----------------------------------------
    // Account state
    // ----------------------------------------

    /// Retrieves the balance of a specific Ethereum address at a given block number.
    /// Returns the balance as U256.
    #[method(name = "getBalance")]
    fn get_balance(&self, address: H160, block_number: Option<BlockNumber>) -> RpcResult<U256>;

    /// Retrieves the bytecode of a contract at a specific address.
    #[method(name = "getCode")]
    fn get_code(&self, address: H160, block_number: Option<BlockNumber>) -> RpcResult<String>;

    /// Retrieves the storage value at a specific position in a contract.
    #[method(name = "getStorageAt")]
    fn get_storage_at(
        &self,
        address: H160,
        position: U256,
        block_number: Option<BlockNumber>,
    ) -> RpcResult<H256>;

    /// Retrieves the number of transactions sent from a specific address.
    #[method(name = "getTransactionCount")]
    fn get_transaction_count(
        &self,
        address: H160,
        block_number: Option<BlockNumber>,
    ) -> RpcResult<U256>;

    // ----------------------------------------
    // Sign
    // ----------------------------------------

    /// Signs a transaction.
    /// Retuns a raw transaction as a hexademical string.
    #[method(name = "signTransaction")]
    fn sign_transaction(&self, req: TransactionRequest) -> RpcResult<String>;

    // ----------------------------------------
    // Send
    // ----------------------------------------

    /// Sends a transaction.
    /// Returns the transaction hash as a hexadecimal string.
    #[method(name = "sendTransaction")]
    fn send_transaction(&self, req: TransactionRequest) -> RpcResult<String>;

    /// Sends a signed transaction.
    /// Returns the transaction hash as a hexadecimal string.
    #[method(name = "sendRawTransaction")]
    fn send_raw_transaction(&self, tx: &str) -> RpcResult<String>;

    // ----------------------------------------
    // Gas
    // ----------------------------------------

    /// Estimate gas needed for execution of given contract.
    #[method(name = "estimateGas")]
    fn estimate_gas(
        &self,
        input: CallRequest,
        block_number: Option<BlockNumber>,
        state_overrides: Option<BTreeMap<H160, CallStateOverride>>,
    ) -> RpcResult<U256>;

    /// Returns current gas_price.
    #[method(name = "gasPrice")]
    fn gas_price(&self) -> RpcResult<U256>;

    #[method(name = "feeHistory")]
    fn fee_history(
        &self,
        block_count: U256,
        newest_block: BlockNumber,
        reward_percentile: Vec<i64>,
    ) -> RpcResult<RpcFeeHistory>;

    #[method(name = "maxPriorityFeePerGas")]
    fn max_priority_fee_per_gas(&self) -> RpcResult<U256>;

    // ----------------------------------------
    // Uncle blocks
    // All methods return null or default values as we do not have uncle blocks
    // ----------------------------------------
    #[method(name = "getUncleCountByBlockNumber")]
    fn get_uncle_count_by_block_number(&self) -> RpcResult<U256>;
    //
    #[method(name = "getUncleCountByBlockHash")]
    fn get_uncle_count_by_block_hash(&self) -> RpcResult<U256>;

    #[method(name = "getUncleByBlockNumberAndIndex")]
    fn get_uncle_by_block_number(&self) -> RpcResult<Option<bool>>;

    #[method(name = "getUncleByBlockHashAndIndex")]
    fn get_uncle_by_block_hash(&self) -> RpcResult<Option<bool>>;

    // ----------------------------------------
    // Logs and filters
    // ----------------------------------------

    #[method(name = "getLogs")]
    fn get_logs(&self, input: GetLogsRequest) -> RpcResult<Vec<LogResult>>;

    #[method(name = "newFilter")]
    fn new_filter(&self, input: NewFilterRequest) -> RpcResult<U256>;

    #[method(name = "newBlockFilter")]
    fn new_block_filter(&self) -> RpcResult<U256>;

    #[method(name = "getFilterChanges")]
    fn get_filter_changes(&self, filter_id: U256) -> RpcResult<GetFilterChangesResult>;

    #[method(name = "uninstallFilter")]
    fn uninstall_filter(&self, filter_id: U256) -> RpcResult<bool>;

    #[method(name = "getFilterLogs")]
    fn get_filter_logs(&self, filter_id: U256) -> RpcResult<Vec<LogResult>>;

    #[method(name = "newPendingTransactionFilter")]
    fn new_pending_transaction_filter(&self) -> RpcResult<U256>;
}

pub struct MetachainRPCModule {
    handler: Arc<EVMServices>,
}

impl MetachainRPCModule {
    const CONFIG: Config = Config::shanghai();

    #[must_use]
    pub fn new(handler: Arc<EVMServices>) -> Self {
        Self { handler }
    }
}

impl MetachainRPCServer for MetachainRPCModule {
    fn call(
        &self,
        call: CallRequest,
        block_number: Option<BlockNumber>,
        state_overrides: Option<BTreeMap<H160, CallStateOverride>>,
    ) -> RpcResult<Bytes> {
        trace!(target:"rpc",  "Call, input {:#?}", call);

        let caller = call.from.unwrap_or_default();
        let byte_data = call.get_data()?;
        let data = byte_data.0.as_slice();

        // Get gas
        let block_gas_limit = ain_cpp_imports::get_attribute_values(None).block_gas_limit;
        let gas_limit = u64::try_from(call.gas.unwrap_or(U256::from(block_gas_limit)))
            .map_err(to_custom_err)?;

        // The `pending` selector resolves explicitly to the latest committed
        // block: the node cannot compute a faithful pending state, the mempool
        // transactions are executed on the C++ side during block production.
        // The pending state therefore does not show the mempool effects.
        let resolved = resolve_block(&self.handler.storage, block_number)?;
        let block = resolved.committed();
        let block_base_fee = block.header.base_fee;
        let gas_price = call.get_effective_gas_price()?.unwrap_or(block_base_fee);

        let TxResponse {
            data, exit_reason, ..
        } = self
            .handler
            .core
            .call(
                EthCallArgs {
                    caller,
                    to: call.to,
                    value: call.value.unwrap_or_default(),
                    data,
                    gas_limit,
                    gas_price,
                    access_list: call.access_list.unwrap_or_default(),
                    block_number: block.header.number,
                },
                state_overrides.map(override_to_overlay),
            )
            .map_err(RPCError::EvmError)?;

        match exit_reason {
            ExitReason::Succeed(_) => Ok(Bytes(data)),
            ExitReason::Error(e) => Err(to_custom_err(format!("exit error {e:?}"))),
            ExitReason::Revert(_) => {
                let revert_msg = try_get_reverted_error_or_default(&data);
                let encoded_data = format!("0x{}", hex::encode(data));
                Err(RPCError::RevertError(revert_msg, encoded_data).into())
            }
            ExitReason::Fatal(e) => Err(to_custom_err(format!("fatal error {e:?}"))),
        }
    }

    fn accounts(&self) -> RpcResult<Vec<String>> {
        let accounts = ain_cpp_imports::get_accounts()
            .map_err(|e| to_custom_err(format!("Error getting accounts {e}")))?;
        Ok(accounts)
    }

    // State RPC

    fn get_balance(&self, address: H160, block_number: Option<BlockNumber>) -> RpcResult<U256> {
        // The `pending` selector resolves explicitly to the latest committed
        // block: the node cannot compute a faithful pending state, the mempool
        // transactions are executed on the C++ side during block production.
        // The pending state therefore does not show the mempool effects.
        let resolved = resolve_block(&self.handler.storage, block_number)?;
        let block = resolved.committed();
        trace!(target:"rpc",
            "Getting balance for address: {:?} at block : {} ",
            address, block.header.number
        );
        let balance = self
            .handler
            .core
            .get_balance(address, block.header.state_root)
            .map_err(to_custom_err)?;

        trace!(target:"rpc", "Address: {:?} balance : {} ", address, balance);
        Ok(balance)
    }

    fn get_code(&self, address: H160, block_number: Option<BlockNumber>) -> RpcResult<String> {
        // The `pending` selector resolves explicitly to the latest committed
        // block: the node cannot compute a faithful pending state, the mempool
        // transactions are executed on the C++ side during block production.
        // The pending state therefore does not show the mempool effects.
        let resolved = resolve_block(&self.handler.storage, block_number)?;
        let block = resolved.committed();

        trace!(target:"rpc",
            "Getting code for address: {:?} at block : {}",
            address, block.header.number
        );

        let code = self
            .handler
            .core
            .get_code(address, block.header.state_root)
            .map_err(to_custom_err)?;

        trace!(target:"rpc", "code : {:?} for address {address:?}", code);
        match code {
            Some(code) => Ok(format!("0x{}", hex::encode(code))),
            None => Ok(String::from("0x")),
        }
    }

    fn get_storage_at(
        &self,
        address: H160,
        position: U256,
        block_number: Option<BlockNumber>,
    ) -> RpcResult<H256> {
        // The `pending` selector resolves explicitly to the latest committed
        // block: the node cannot compute a faithful pending state, the mempool
        // transactions are executed on the C++ side during block production.
        // The pending state therefore does not show the mempool effects.
        let resolved = resolve_block(&self.handler.storage, block_number)?;
        let block = resolved.committed();
        trace!(target:"rpc",
            "Getting storage for address: {:?}, at position {:?}, for block {}",
            address, position, block.header.number
        );

        self.handler
            .core
            .get_storage_at(address, position, block.header.state_root)
            .map_err(to_custom_err)?
            .map_or(Ok(H256::default()), |storage| {
                Ok::<H256, ErrorObjectOwned>(H256::from_slice(&storage))
            })
    }

    fn get_block_by_hash(
        &self,
        hash: H256,
        full_transactions: Option<bool>,
    ) -> RpcResult<Option<RpcBlock>> {
        trace!("Getting block by hash {:#x}", hash);
        self.handler
            .storage
            .get_block_by_hash(&hash)
            .map_err(to_custom_err)?
            .map_or(Ok(None), |block| {
                Ok(Some(RpcBlock::from_block_with_tx(
                    block,
                    full_transactions.unwrap_or_default(),
                )))
            })
    }

    fn chain_id(&self) -> RpcResult<String> {
        let chain_id = ain_cpp_imports::get_chain_id().map_err(RPCError::Error)?;
        Ok(format!("{chain_id:#x}"))
    }

    fn hash_rate(&self) -> RpcResult<String> {
        Ok(String::from("0x0"))
    }

    fn block_number(&self) -> RpcResult<U256> {
        let count = self
            .handler
            .storage
            .get_latest_block()
            .map_err(to_custom_err)?
            .map(|block| block.header.number)
            .unwrap_or_default();

        trace!(target:"rpc",  "Current block number: {:?}", count);
        Ok(count)
    }

    fn get_block_by_number(
        &self,
        block_number: BlockNumber,
        full_transactions: Option<bool>,
    ) -> RpcResult<Option<RpcBlock>> {
        let resolved = resolve_block(&self.handler.storage, Some(block_number))?;
        // The pending block is synthetic, it does not exist in the storage and
        // is therefore returned directly.
        if let Some(pending) = resolved.pending() {
            trace!(target:"rpc", "Getting the pending block");
            return Ok(Some(RpcBlock::from_block_with_tx(
                pending.clone(),
                full_transactions.unwrap_or_default(),
            )));
        }
        let block_number = resolved.committed().header.number;
        trace!(target:"rpc", "Getting block by number : {}", block_number);
        self.handler
            .storage
            .get_block_by_number(&block_number)
            .map_err(to_custom_err)?
            .map_or(Ok(None), |block| {
                Ok(Some(RpcBlock::from_block_with_tx(
                    block,
                    full_transactions.unwrap_or_default(),
                )))
            })
    }

    fn mining(&self) -> RpcResult<bool> {
        ain_cpp_imports::is_mining().map_err(|e| RPCError::Error(e).into())
    }

    fn get_transaction_by_hash(&self, hash: H256) -> RpcResult<Option<EthTransactionInfo>> {
        self.handler
            .storage
            .get_transaction_by_hash(&hash)
            .map_err(to_custom_err)?
            .map_or(Ok(None), |tx| {
                let mut transaction_info: EthTransactionInfo =
                    tx.try_into().map_err(to_custom_err)?;

                // TODO: Improve efficiency by indexing the block_hash, block_number, and transaction_index fields.
                // Temporary workaround: Makes an additional call to get_receipt where these fields are available.
                if let Some(receipt) = self
                    .handler
                    .storage
                    .get_receipt(&hash)
                    .map_err(to_custom_err)?
                {
                    transaction_info.block_hash = Some(format_h256(receipt.block_hash));
                    transaction_info.block_number = Some(format_u256(receipt.block_number));
                    transaction_info.transaction_index =
                        Some(format_u256(U256::from(receipt.tx_index)));
                    transaction_info.gas_price = format_u256(receipt.effective_gas_price)
                }

                Ok(Some(transaction_info))
            })
    }

    fn get_pending_transaction(&self) -> RpcResult<Vec<EthTransactionInfo>> {
        ain_cpp_imports::get_pool_transactions()
            .map(|txs| {
                txs.into_iter()
                    .flat_map(|tx| EthTransactionInfo::try_from(tx.data.as_str()))
                    .map(EthTransactionInfo::into_pending_transaction_info)
                    .collect()
            })
            .map_err(to_custom_err)
    }

    fn get_transaction_by_block_hash_and_index(
        &self,
        hash: H256,
        index: U256,
    ) -> RpcResult<Option<EthTransactionInfo>> {
        self.handler
            .storage
            .get_transaction_by_block_hash_and_index(
                &hash,
                index.try_into().map_err(to_custom_err)?,
            )
            .map_err(to_custom_err)?
            .map_or(Ok(None), |tx| {
                let tx_hash = &tx.hash();
                let mut transaction_info: EthTransactionInfo =
                    tx.try_into().map_err(to_custom_err)?;

                // TODO: Improve efficiency by indexing the block_hash, block_number, and transaction_index fields.
                // Temporary workaround: Makes an additional call to get_receipt where these fields are available.
                if let Some(receipt) = self
                    .handler
                    .storage
                    .get_receipt(tx_hash)
                    .map_err(to_custom_err)?
                {
                    transaction_info.block_hash = Some(format_h256(receipt.block_hash));
                    transaction_info.block_number = Some(format_u256(receipt.block_number));
                    transaction_info.transaction_index =
                        Some(format_u256(U256::from(receipt.tx_index)));
                    transaction_info.gas_price = format_u256(receipt.effective_gas_price)
                }

                Ok(Some(transaction_info))
            })
    }

    fn get_transaction_by_block_number_and_index(
        &self,
        number: U256,
        index: U256,
    ) -> RpcResult<Option<EthTransactionInfo>> {
        self.handler
            .storage
            .get_transaction_by_block_number_and_index(
                &number,
                index.try_into().map_err(to_custom_err)?,
            )
            .map_err(to_custom_err)?
            .map_or(Ok(None), |tx| {
                let tx_hash = &tx.hash();
                let mut transaction_info: EthTransactionInfo =
                    tx.try_into().map_err(to_custom_err)?;

                // TODO: Improve efficiency by indexing the block_hash, block_number, and transaction_index fields.
                // Temporary workaround: Makes an additional call to get_receipt where these fields are available.
                if let Some(receipt) = self
                    .handler
                    .storage
                    .get_receipt(tx_hash)
                    .map_err(to_custom_err)?
                {
                    transaction_info.block_hash = Some(format_h256(receipt.block_hash));
                    transaction_info.block_number = Some(format_u256(receipt.block_number));
                    transaction_info.transaction_index =
                        Some(format_u256(U256::from(receipt.tx_index)));
                    transaction_info.gas_price = format_u256(receipt.effective_gas_price)
                }

                Ok(Some(transaction_info))
            })
    }

    fn get_block_transaction_count_by_hash(&self, hash: H256) -> RpcResult<usize> {
        self.handler
            .storage
            .get_block_by_hash(&hash)
            .map_err(to_custom_err)?
            .map_or(Ok(0), |b| Ok(b.transactions.len()))
    }

    fn get_block_transaction_count_by_number(&self, block_number: BlockNumber) -> RpcResult<usize> {
        let resolved = resolve_block(&self.handler.storage, Some(block_number))?;
        // The pending block carries the transactions that are currently in the
        // mempool, it does not exist in the storage.
        if let Some(pending) = resolved.pending() {
            return Ok(pending.transactions.len());
        }
        let block_number = resolved.committed().header.number;
        self.handler
            .storage
            .get_block_by_number(&block_number)
            .map_err(to_custom_err)?
            .map_or(Ok(0), |b| Ok(b.transactions.len()))
    }

    fn sign_transaction(&self, request: TransactionRequest) -> RpcResult<String> {
        trace!(target:"rpc", "Signing transaction: {:?}", request);

        let from = match request.from {
            Some(from) => from,
            None => {
                let accounts = self.accounts()?;

                match accounts.first() {
                    Some(account) => H160::from_str(account.as_str())
                        .map_err(|_| to_custom_err("Wrong from address"))?,
                    None => return Err(to_custom_err("from is not available")),
                }
            }
        };
        trace!(target:"rpc", "[sign_transaction] from: {:?}", from);

        let chain_id = ain_cpp_imports::get_chain_id().map_err(RPCError::Error)?;
        let Ok(state_root) = self.handler.core.get_latest_state_root() else {
            return Err(RPCError::StateRootNotFound.into());
        };
        let nonce = match request.nonce {
            Some(nonce) => nonce,
            None => self
                .handler
                .core
                .get_next_account_nonce(from, state_root)
                .map_err(RPCError::EvmError)?,
        };

        let gas_price = request.gas_price;
        let gas_limit = match request.gas {
            Some(gas_limit) => gas_limit,
            // TODO(): get the gas_limit from block.header
            // set 21000 (min gas_limit req) by default first
            None => U256::from(21000),
        };
        let max_fee_per_gas = request.max_fee_per_gas;
        let message: Option<TransactionMessage> = request.into();
        let message = match message {
            Some(TransactionMessage::Legacy(mut m)) => {
                m.nonce = nonce;
                m.chain_id = Some(chain_id);
                m.gas_limit = gas_limit;
                if gas_price.is_none() {
                    m.gas_price = self.gas_price()?;
                }
                TransactionMessage::Legacy(m)
            }
            Some(TransactionMessage::EIP2930(mut m)) => {
                m.nonce = nonce;
                m.chain_id = chain_id;
                m.gas_limit = gas_limit;
                if gas_price.is_none() {
                    m.gas_price = self.gas_price()?;
                }
                TransactionMessage::EIP2930(m)
            }
            Some(TransactionMessage::EIP1559(mut m)) => {
                m.nonce = nonce;
                m.chain_id = chain_id;
                m.gas_limit = gas_limit;
                if max_fee_per_gas.is_none() {
                    m.max_fee_per_gas = self.gas_price()?;
                }
                TransactionMessage::EIP1559(m)
            }
            _ => {
                return Err(RPCError::InvalidTransactionMessage.into());
            }
        };

        let signed = sign(from, message)?;
        let encoded = hex::encode(signed.encode());
        Ok(encoded)
    }

    fn send_transaction(&self, request: TransactionRequest) -> RpcResult<String> {
        trace!(target:"rpc", "Sending transaction: {:?}", request);
        let signed = self.sign_transaction(request)?;
        let hash = self.send_raw_transaction(signed.as_str())?;

        trace!(target:"rpc", "[send_transaction] signed: {:?}", hash);
        Ok(hash)
    }

    fn send_raw_transaction(&self, tx: &str) -> RpcResult<String> {
        trace!(target:"rpc", "Sending raw transaction: {:?}", tx);
        let raw_tx = tx.strip_prefix("0x").unwrap_or(tx);
        let hex = hex::decode(raw_tx).map_err(to_custom_err)?;

        let res_string = ain_cpp_imports::publish_eth_transaction(hex).map_err(RPCError::Error)?;
        if res_string.is_empty() {
            let signed_tx: SignedTx = self
                .handler
                .core
                .tx_cache
                .try_get_or_create(raw_tx)
                .map_err(RPCError::EvmError)?;

            trace!(target:"rpc",
                "[send_raw_transaction] signed_tx sender : {:#x}",
                signed_tx.sender
            );
            trace!(target:"rpc",
                "[send_raw_transaction] signed_tx nonce : {:#x}",
                signed_tx.nonce()
            );
            trace!(target:"rpc",
                "[send_raw_transaction] transaction hash : {:#x}",
                signed_tx.hash()
            );

            if !self
                .handler
                .core
                .store_account_nonce(signed_tx.sender, signed_tx.nonce())
            {
                return Err(RPCError::NonceCacheError.into());
            }
            Ok(format!("{:#x}", signed_tx.hash()))
        } else {
            trace!(target:"rpc", "[send_raw_transaction] Could not publish raw transaction: {tx} reason: {res_string}");
            Err(to_custom_err(format!(
                "Could not publish raw transaction: {tx} reason: {res_string}"
            )))
        }
    }

    fn get_transaction_count(
        &self,
        address: H160,
        block_number: Option<BlockNumber>,
    ) -> RpcResult<U256> {
        trace!(target:"rpc", "Getting transaction count for address: {:?}", address);
        let resolved = resolve_block(&self.handler.storage, block_number)?;
        let block = resolved.committed();
        let block_dvm_height = Vicinity::from(block.header.clone()).dvm_block;
        let dvm_block = match block_number {
            None | Some(BlockNumber::Latest | BlockNumber::Pending) => {
                let df25_active = ain_cpp_imports::is_df25_active_for_next_block();
                let df25_height = if df25_active {
                    ain_cpp_imports::get_df25_height()
                } else {
                    u64::MAX
                };
                resolve_nonce_dvm_block(block_number, block_dvm_height, df25_active, df25_height)
            }
            _ => resolve_nonce_dvm_block(block_number, block_dvm_height, false, u64::MAX),
        };
        let nonce = self
            .handler
            .core
            .get_nonce(address, block.header.state_root, dvm_block)
            .map_err(to_custom_err)?;

        // The pending nonce is the committed nonce plus the number of the
        // transactions of that sender that are currently in the mempool. A
        // transaction that cannot be decoded is not attributed to a sender, the
        // committed nonce is returned for it.
        let nonce = if resolved.is_pending() {
            let pending = pending_transactions()
                .into_iter()
                .filter(|transaction| transaction.sender == address)
                .count();
            nonce + U256::from(pending)
        } else {
            nonce
        };

        trace!(target:"rpc", "Count: {:#?}", nonce);
        Ok(nonce)
    }

    /// Estimate returns the lowest possible gas limit that allows the transaction to
    /// run successfully with the provided context options. It returns an error if the
    /// transaction would always revert, or if there are unexpected failures.
    ///
    /// To configure the gas estimation error ratio, set-evmestimategaserrorratio=n on
    /// startup. Otherwise, the default parameter is set at 15% error ratio.
    ///
    /// Ref: https://github.com/ethereum/go-ethereum/blob/e2778cd59f04f7587c9aa5983282074026ff6684/eth/gasestimator/gasestimator.go
    fn estimate_gas(
        &self,
        call: CallRequest,
        block_number: Option<BlockNumber>,
        state_overrides: Option<BTreeMap<H160, CallStateOverride>>,
    ) -> RpcResult<U256> {
        trace!(target:"rpc",  "Estimate gas, input {:#?}", call);

        let caller = call.from.unwrap_or_default();
        let byte_data = call.get_data()?;
        let data = byte_data.0.as_slice();
        let overlay = state_overrides.map(override_to_overlay);

        let block_gas_limit = ain_cpp_imports::get_attribute_values(None).block_gas_limit;
        let call_gas = u64::try_from(call.gas.unwrap_or(U256::from(block_gas_limit)))
            .map_err(to_custom_err)?;

        // Determine the highest gas limit can be used during the estimation.
        let mut hi = block_gas_limit;
        if call_gas >= Self::CONFIG.gas_transaction_call {
            hi = call_gas;
        }

        // Get block base fee
        // The `pending` selector resolves explicitly to the latest committed
        // block: the node cannot compute a faithful pending state, the mempool
        // transactions are executed on the C++ side during block production.
        // The pending state therefore does not show the mempool effects.
        let resolved = resolve_block(&self.handler.storage, block_number)?;
        let block = resolved.committed();
        let block_base_fee = block.header.base_fee;

        // Normalize the max fee per gas the call is willing to spend.
        let fee_cap = call.get_effective_gas_price()?;

        // Recap the highest gas allowance with account's balance if gas price
        if let Some(cap) = fee_cap {
            if call.from.is_some() {
                let balance = if let Some(balance) = overlay
                    .as_ref()
                    .and_then(|o| o.get_account(&caller).map(|acc| acc.balance))
                {
                    balance
                } else {
                    self.handler
                        .core
                        .get_balance(caller, block.header.state_root)
                        .map_err(to_custom_err)?
                };
                let mut available = balance;
                if let Some(value) = call.value {
                    if balance < value {
                        return Err(RPCError::InsufficientFunds.into());
                    }
                    available = balance.checked_sub(value).ok_or(RPCError::ValueUnderflow)?;
                }

                let allowance = available.checked_div(cap).ok_or(RPCError::DivideError)?;
                trace!(target:"rpc",  "[estimate_gas] allowance: {:#?}", allowance);

                if let Ok(allowance) = u64::try_from(allowance) {
                    if hi > allowance {
                        trace!("[estimate_gas] gas estimation capped by limited funds. original: {:#?}, balance: {:#?}, feecap: {:#?}, fundable: {:#?}", hi, balance, fee_cap, allowance);
                        hi = allowance;
                    }
                }
            }
        }
        let fee_cap = fee_cap.unwrap_or(block_base_fee);

        // If the transaction is plain value transfer, short circuit estimation and directly
        // try 21_000. Returning 21_000 without any execution is dangerous as some tx field
        // combos might bump the price up even for plain transfers (e.g. unused access list
        // items). Ever so slightly wasteful, but safer overall.
        if data.is_empty() {
            if let Some(to) = call.to {
                if overlay.as_ref().and_then(|o| o.get_code(&to)).is_none()
                    && self
                        .handler
                        .core
                        .get_code(to, block.header.state_root)
                        .map_err(to_custom_err)?
                        .is_none()
                {
                    let tx_response = self
                        .handler
                        .core
                        .call(
                            EthCallArgs {
                                caller,
                                to: Some(to),
                                value: call.value.unwrap_or_default(),
                                data,
                                gas_limit: call_gas,
                                gas_price: fee_cap,
                                access_list: call.access_list.clone().unwrap_or_default(),
                                block_number: block.header.number,
                            },
                            overlay.clone(),
                        )
                        .map_err(RPCError::EvmError)?;
                    if let ExitReason::Succeed(_) = tx_response.exit_reason {
                        return Ok(U256::from(tx_response.used_gas));
                    }
                }
            }
        }

        // Create a helper to check if a gas allowance results in an executable transaction
        // Returns: (tx execution failure flag, out of gas failure flag, used gas)
        let executable = |gas_limit: u64| -> Result<(bool, bool, u64), ErrorObjectOwned> {
            // Consensus error, this means the provided message call or transaction will
            // never be accepted no matter how much gas it is assigned. Return the error
            // directly, don't struggle any more
            let tx_response = self
                .handler
                .core
                .call(
                    EthCallArgs {
                        caller,
                        to: call.to,
                        value: call.value.unwrap_or_default(),
                        data,
                        gas_limit,
                        gas_price: fee_cap,
                        access_list: call.access_list.clone().unwrap_or_default(),
                        block_number: block.header.number,
                    },
                    overlay.clone(),
                )
                .map_err(RPCError::EvmError)?;

            match tx_response.exit_reason {
                ExitReason::Error(ExitError::OutOfGas) => Ok((true, true, tx_response.used_gas)),
                ExitReason::Succeed(_) => Ok((false, false, tx_response.used_gas)),
                _ => Ok((true, false, tx_response.used_gas)),
            }
        };

        // We first execute the transaction at the highest allowable gas limit, since
        // if this fails we can return error immediately.
        let (failed, out_of_gas, used_gas) = executable(hi)?;
        if failed {
            if !out_of_gas {
                return Err(RPCError::TxExecutionFailed.into());
            } else {
                return Err(RPCError::GasCapTooLow(hi).into());
            }
        }

        // For almost any transaction, the gas consumed by the unconstrained execution
        // above lower-bounds the gas limit required for it to succeed. One exception
        // is those that explicitly check gas remaining in order to execute within a
        // given limit, but we probably don't want to return the lowest possible gas
        // limit for these cases anyway.
        let mut lo = used_gas.saturating_sub(1u64);
        while lo + 1 < hi {
            // Safe, since highest gas limit possible is set at BLOCK_GAS_LIMIT
            let diff_percentage = ((hi.saturating_sub(lo) as f64) / (hi as f64) * 100f64) as u64;
            if diff_percentage < ain_cpp_imports::get_estimate_gas_error_ratio() {
                break;
            }

            let sum = hi.checked_add(lo).ok_or(RPCError::ValueOverflow)?;
            let mut mid = sum.checked_div(2u64).ok_or(RPCError::DivideError)?;

            // Most txs don't need much higher gas limit than their gas used, and most txs don't
            // require near the full block limit of gas, so the selection of where to bisect the
            // range here is skewed to favor the low side.
            if mid > lo.saturating_mul(2u64) {
                mid = lo * 2;
            }

            let (failed, ..) = executable(mid)?;
            if failed {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        Ok(U256::from(hi))
    }

    fn gas_price(&self) -> RpcResult<U256> {
        self.handler
            .block
            .suggest_legacy_fee()
            .map_err(to_custom_err)
    }

    fn get_receipt(&self, hash: H256) -> RpcResult<Option<ReceiptResult>> {
        self.handler
            .storage
            .get_receipt(&hash)
            .map_err(to_custom_err)?
            .map_or(Ok(None), |receipt| Ok(Some(ReceiptResult::from(receipt))))
    }

    fn get_work(&self) -> RpcResult<Vec<String>> {
        Ok(vec![
            "0x0000000000000000000000000000000000000000000000000000000000000000".to_string(),
            "0x0000000000000000000000000000000000000000000000000000000000000000".to_string(),
            "0x0000000000000000000000000000000000000000000000000000000000000000".to_string(),
        ])
    }

    fn create_access_list(
        &self,
        call: CallRequest,
        block_number: Option<BlockNumber>,
    ) -> RpcResult<AccessListResult> {
        let caller = call.from.unwrap_or_default();
        let byte_data = call.get_data()?;
        let data = byte_data.0.as_slice();

        // Get gas
        let block_gas_limit = ain_cpp_imports::get_attribute_values(None).block_gas_limit;
        let gas_limit = u64::try_from(call.gas.unwrap_or(U256::from(block_gas_limit)))
            .map_err(to_custom_err)?;

        // The `pending` selector resolves explicitly to the latest committed
        // block: the node cannot compute a faithful pending state, the mempool
        // transactions are executed on the C++ side during block production.
        // The pending state therefore does not show the mempool effects.
        let resolved = resolve_block(&self.handler.storage, block_number)?;
        let block = resolved.committed();
        let block_base_fee = block.header.base_fee;
        let gas_price = call.get_effective_gas_price()?.unwrap_or(block_base_fee);

        let res = self
            .handler
            .tracer
            .create_access_list(EthCallArgs {
                caller,
                to: call.to,
                value: call.value.unwrap_or_default(),
                data,
                gas_limit,
                gas_price,
                access_list: call.access_list.unwrap_or_default(),
                block_number: block.header.number,
            })
            .map_err(RPCError::EvmError)?
            .into();
        Ok(res)
    }

    fn submit_work(&self, _nonce: String, _hash: String, _digest: String) -> RpcResult<bool> {
        Ok(false)
    }

    fn submit_hashrate(&self, _hashrate: String, _id: String) -> RpcResult<bool> {
        Ok(false)
    }

    fn fee_history(
        &self,
        block_count: U256,
        newest_block: BlockNumber,
        reward_percentile: Vec<i64>,
    ) -> RpcResult<RpcFeeHistory> {
        // The pending block carries no fee history, the selector resolves
        // explicitly to the latest committed block.
        let highest_block_number =
            committed_block_number(&self.handler.storage, Some(newest_block))?;
        let attrs = ain_cpp_imports::get_attribute_values(None);

        let fee_history = self
            .handler
            .block
            .fee_history(
                block_count,
                highest_block_number,
                reward_percentile,
                attrs.block_gas_target_factor,
            )
            .map_err(RPCError::EvmError)?;

        Ok(RpcFeeHistory::from(fee_history))
    }

    fn max_priority_fee_per_gas(&self) -> RpcResult<U256> {
        self.handler
            .block
            .suggest_priority_fee()
            .map_err(to_custom_err)
    }

    fn syncing(&self) -> RpcResult<SyncState> {
        let (current_native_height, highest_native_block) =
            ain_cpp_imports::get_sync_status().map_err(RPCError::Error)?;

        if current_native_height == -1 {
            return Err(to_custom_err("Block index not available"));
        }

        match current_native_height != highest_native_block {
            true => {
                let current_block = self
                    .handler
                    .storage
                    .get_latest_block()
                    .map_err(to_custom_err)?
                    .map(|block| block.header.number)
                    .ok_or(RPCError::BlockNotFound)?;

                let starting_block = self.handler.block.get_starting_block_number();

                let highest_block = current_block + (highest_native_block - current_native_height); // safe since current height cannot be higher than seen height
                trace!(target:"rpc", "Highest native: {highest_native_block}\nCurrent native: {current_native_height}\nCurrent ETH: {current_block}\nHighest ETH: {highest_block}");

                Ok(SyncState::Syncing(SyncInfo {
                    starting_block,
                    current_block,
                    highest_block,
                }))
            }
            false => Ok(SyncState::Synced(false)),
        }
    }
    fn get_uncle_count_by_block_number(&self) -> RpcResult<U256> {
        Ok(U256::default())
    }

    fn get_uncle_count_by_block_hash(&self) -> RpcResult<U256> {
        Ok(U256::default())
    }

    fn get_uncle_by_block_number(&self) -> RpcResult<Option<bool>> {
        Ok(None)
    }

    fn get_uncle_by_block_hash(&self) -> RpcResult<Option<bool>> {
        Ok(None)
    }

    fn get_logs(&self, input: GetLogsRequest) -> RpcResult<Vec<LogResult>> {
        let from_block = if input.from_block.is_some() {
            if let Some(BlockNumber::Num(block_num)) = input.from_block {
                // Allow future block number to be specified
                Some(U256::from(block_num))
            } else {
                // The pending block carries no logs, the selector resolves
                // explicitly to the latest committed block.
                Some(committed_block_number(
                    &self.handler.storage,
                    input.from_block,
                )?)
            }
        } else {
            None
        };
        let to_block = if input.to_block.is_some() {
            if let Some(BlockNumber::Num(block_num)) = input.to_block {
                // Allow future block number to be specified
                Some(U256::from(block_num))
            } else {
                // The pending block carries no logs, the selector resolves
                // explicitly to the latest committed block.
                Some(committed_block_number(
                    &self.handler.storage,
                    input.to_block,
                )?)
            }
        } else {
            None
        };
        let topics = input.topics.map(|topics| topics.into_filter_topics());
        let curr_block = committed_block_number(&self.handler.storage, Some(BlockNumber::Latest))?;
        let mut criteria = FilterCriteria {
            block_hash: input.block_hash,
            from_block,
            to_block,
            addresses: input.address,
            topics,
        };
        criteria
            .verify_criteria(curr_block)
            .map_err(RPCError::EvmError)?;
        let logs = self
            .handler
            .filters
            .get_logs_from_filter(&criteria)
            .map_err(RPCError::EvmError)?;
        Ok(logs.into_iter().map(|log| log.into()).collect())
    }

    fn new_filter(&self, input: NewFilterRequest) -> RpcResult<U256> {
        let from_block = if input.from_block.is_some() {
            if let Some(BlockNumber::Num(block_num)) = input.from_block {
                // Allow future block number to be specified
                Some(U256::from(block_num))
            } else {
                // The pending block carries no logs, the selector resolves
                // explicitly to the latest committed block.
                Some(committed_block_number(
                    &self.handler.storage,
                    input.from_block,
                )?)
            }
        } else {
            None
        };
        let to_block = if input.to_block.is_some() {
            if let Some(BlockNumber::Num(block_num)) = input.to_block {
                // Allow future block number to be specified
                Some(U256::from(block_num))
            } else {
                // The pending block carries no logs, the selector resolves
                // explicitly to the latest committed block.
                Some(committed_block_number(
                    &self.handler.storage,
                    input.to_block,
                )?)
            }
        } else {
            None
        };
        let topics = input.topics.map(|topics| topics.into_filter_topics());
        let curr_block = committed_block_number(&self.handler.storage, Some(BlockNumber::Latest))?;
        let mut criteria = FilterCriteria {
            from_block,
            to_block,
            addresses: input.address,
            topics,
            ..Default::default()
        };
        criteria
            .verify_criteria(curr_block)
            .map_err(RPCError::EvmError)?;
        Ok(self.handler.filters.create_log_filter(criteria).into())
    }

    fn new_block_filter(&self) -> RpcResult<U256> {
        Ok(self
            .handler
            .filters
            .create_block_filter()
            .map_err(RPCError::EvmError)?
            .into())
    }

    fn new_pending_transaction_filter(&self) -> RpcResult<U256> {
        Ok(self.handler.filters.create_tx_filter().into())
    }

    fn get_filter_changes(&self, filter_id: U256) -> RpcResult<GetFilterChangesResult> {
        let filter_id = usize::try_from(filter_id).map_err(to_custom_err)?;
        let curr_block = committed_block_number(&self.handler.storage, Some(BlockNumber::Latest))?;
        let res = self
            .handler
            .filters
            .get_changes_from_filter_id(filter_id, curr_block)
            .map_err(RPCError::EvmError)?
            .into();
        Ok(res)
    }

    fn uninstall_filter(&self, filter_id: U256) -> RpcResult<bool> {
        let filter_id = usize::try_from(filter_id).map_err(to_custom_err)?;
        Ok(self.handler.filters.delete_filter(filter_id))
    }

    fn get_filter_logs(&self, filter_id: U256) -> RpcResult<Vec<LogResult>> {
        let filter_id = usize::try_from(filter_id).map_err(to_custom_err)?;
        let curr_block = committed_block_number(&self.handler.storage, Some(BlockNumber::Latest))?;
        let logs = self
            .handler
            .filters
            .get_logs_from_filter_id(filter_id, curr_block)
            .map_err(RPCError::EvmError)?;
        Ok(logs.into_iter().map(|log| log.into()).collect())
    }
}

/// Computes the `v` component of an Ethereum signature from the recovery id.
///
/// * pre-EIP-155 (no chain id): `v = recid + 27`
/// * EIP-155: `v = 2 * chain_id + 35 + recid`
fn signature_v(recid: u8, chain_id: Option<u64>) -> u64 {
    match chain_id {
        None => 27 + u64::from(recid),
        Some(chain_id) => 2 * chain_id + 35 + u64::from(recid),
    }
}

fn sign(address: H160, message: TransactionMessage) -> RpcResult<TransactionV2> {
    trace!(target: "rpc", "sign address {:#x}", address);
    let priv_key = get_eth_priv_key(address.to_fixed_bytes())
        .map_err(|_| to_custom_err("Invalid private key"))?;
    let secret_key = SecretKey::from_secret_bytes(priv_key)
        .map_err(|e| to_custom_err(format!("Error parsing SecretKey {e}")))?;

    sign_with_secret_key(secret_key, message)
}

fn sign_with_secret_key(
    secret_key: SecretKey,
    message: TransactionMessage,
) -> RpcResult<TransactionV2> {
    match message {
        TransactionMessage::Legacy(m) => {
            let hash = m.hash();
            let signing_message = Message::from_digest(*hash.as_fixed_bytes());
            let signature =
                RecoverableSignature::sign_ecdsa_recoverable(signing_message, &secret_key);
            let (recid, rs) = signature.serialize_compact();
            let v = signature_v(recid.to_u8(), m.chain_id);
            let r = H256::from_slice(&rs[0..32]);
            let s = H256::from_slice(&rs[32..64]);

            Ok(TransactionV2::Legacy(ethereum::LegacyTransaction {
                nonce: m.nonce,
                value: m.value,
                input: m.input,
                signature: ethereum::TransactionSignature::new(v, r, s)
                    .ok_or(to_custom_err("Signer generated invalid signature"))?,
                gas_price: m.gas_price,
                gas_limit: m.gas_limit,
                action: m.action,
            }))
        }
        TransactionMessage::EIP2930(m) => {
            let hash = m.hash();
            let signing_message = Message::from_digest(*hash.as_fixed_bytes());
            let signature =
                RecoverableSignature::sign_ecdsa_recoverable(signing_message, &secret_key);
            let (recid, rs) = signature.serialize_compact();
            let r = H256::from_slice(&rs[0..32]);
            let s = H256::from_slice(&rs[32..64]);

            Ok(TransactionV2::EIP2930(ethereum::EIP2930Transaction {
                chain_id: m.chain_id,
                nonce: m.nonce,
                gas_price: m.gas_price,
                gas_limit: m.gas_limit,
                action: m.action,
                value: m.value,
                input: m.input.clone(),
                access_list: m.access_list,
                odd_y_parity: recid.to_u8() & 1 == 1,
                r,
                s,
            }))
        }
        TransactionMessage::EIP1559(m) => {
            let hash = m.hash();
            let signing_message = Message::from_digest(*hash.as_fixed_bytes());
            let signature =
                RecoverableSignature::sign_ecdsa_recoverable(signing_message, &secret_key);
            let (recid, rs) = signature.serialize_compact();
            let r = H256::from_slice(&rs[0..32]);
            let s = H256::from_slice(&rs[32..64]);

            Ok(TransactionV2::EIP1559(ethereum::EIP1559Transaction {
                chain_id: m.chain_id,
                nonce: m.nonce,
                max_priority_fee_per_gas: m.max_priority_fee_per_gas,
                max_fee_per_gas: m.max_fee_per_gas,
                gas_limit: m.gas_limit,
                action: m.action,
                value: m.value,
                input: m.input.clone(),
                access_list: m.access_list,
                odd_y_parity: recid.to_u8() & 1 == 1,
                r,
                s,
            }))
        }
    }
}

fn resolve_nonce_dvm_block(
    block_number: Option<BlockNumber>,
    block_dvm_height: Option<u64>,
    df25_active_for_next_block: bool,
    df25_height: u64,
) -> Option<u64> {
    match block_number {
        None | Some(BlockNumber::Latest | BlockNumber::Pending) => {
            if df25_active_for_next_block {
                Some(block_dvm_height.map_or(df25_height, |h| h.max(df25_height)))
            } else {
                block_dvm_height
            }
        }
        Some(
            BlockNumber::Num(_)
            | BlockNumber::Earliest
            | BlockNumber::Hash { .. }
            | BlockNumber::Safe
            | BlockNumber::Finalized,
        ) => block_dvm_height,
    }
}

#[cfg(test)]
mod tests {
    use ethereum_types::H256;

    use super::{resolve_nonce_dvm_block, signature_v};
    use crate::block::BlockNumber;

    #[test]
    fn signature_v_uses_the_pre_eip155_encoding_without_a_chain_id() {
        assert_eq!(signature_v(0, None), 27);
        assert_eq!(signature_v(1, None), 28);
        assert_eq!(signature_v(2, None), 29);
        assert_eq!(signature_v(3, None), 30);
    }

    #[test]
    fn signature_v_uses_the_eip155_encoding_with_a_chain_id() {
        assert_eq!(signature_v(0, Some(1)), 37);
        assert_eq!(signature_v(1, Some(1)), 38);
        assert_eq!(signature_v(0, Some(1127)), 2289);
        assert_eq!(signature_v(1, Some(1127)), 2290);
    }

    #[test]
    fn resolve_nonce_dvm_block_handles_latest_pending_and_historical_selectors() {
        let df25_height = 100;

        // Pre-DF25 (tip < DF25Height - 1): latest/pending/None keep block's DVM height
        for selector in [None, Some(BlockNumber::Latest), Some(BlockNumber::Pending)] {
            assert_eq!(
                resolve_nonce_dvm_block(selector, Some(98), false, df25_height),
                Some(98)
            );
            assert_eq!(
                resolve_nonce_dvm_block(selector, None, false, df25_height),
                None
            );
        }

        // Boundary (tip == DF25Height - 1): latest/pending/None promote to DF25Height
        for selector in [None, Some(BlockNumber::Latest), Some(BlockNumber::Pending)] {
            assert_eq!(
                resolve_nonce_dvm_block(selector, Some(99), true, df25_height),
                Some(df25_height)
            );
            // Even when the latest EVM block is older than tip (DVM-only blocks at tip)
            assert_eq!(
                resolve_nonce_dvm_block(selector, Some(95), true, df25_height),
                Some(df25_height)
            );
            // Even if header lacked DFI extra_data
            assert_eq!(
                resolve_nonce_dvm_block(selector, None, true, df25_height),
                Some(df25_height)
            );
        }

        // Post-DF25 (tip >= DF25Height): preserves block_dvm_height >= df25_height
        for selector in [None, Some(BlockNumber::Latest), Some(BlockNumber::Pending)] {
            assert_eq!(
                resolve_nonce_dvm_block(selector, Some(105), true, df25_height),
                Some(105)
            );
        }

        // Historical selectors always return the block's own DVM height even post-DF25
        let historical_selectors = [
            Some(BlockNumber::Num(50)),
            Some(BlockNumber::Earliest),
            Some(BlockNumber::Hash {
                hash: H256::zero(),
                require_canonical: false,
            }),
            Some(BlockNumber::Safe),
            Some(BlockNumber::Finalized),
        ];
        for selector in historical_selectors {
            assert_eq!(
                resolve_nonce_dvm_block(selector, Some(50), true, df25_height),
                Some(50)
            );
            assert_eq!(
                resolve_nonce_dvm_block(selector, Some(105), true, df25_height),
                Some(105)
            );
            assert_eq!(
                resolve_nonce_dvm_block(selector, None, true, df25_height),
                None
            );
        }

        // DF25 disabled (u64::MAX)
        assert_eq!(
            resolve_nonce_dvm_block(Some(BlockNumber::Latest), Some(999), false, u64::MAX),
            Some(999)
        );
    }

    #[test]
    fn sign_with_secret_key_recovers_expected_sender_across_all_tx_types() {
        use ain_evm::transaction::SignedTx;
        use ethereum::{
            EIP1559TransactionMessage, EIP2930TransactionMessage, LegacyTransactionMessage,
            TransactionAction, TransactionV2,
        };
        use ethereum_types::{H160, U256};
        use secp256k1::SecretKey;

        use super::sign_with_secret_key;
        use crate::transaction_request::TransactionMessage;

        let secret = SecretKey::from_secret_bytes([0x11u8; 32]).unwrap();
        let to = H160::from_low_u64_be(0xdeadbeef);

        // 1. Legacy pre-EIP-155 (chain_id = None)
        let legacy_pre = sign_with_secret_key(
            secret,
            TransactionMessage::Legacy(LegacyTransactionMessage {
                nonce: U256::from(1),
                gas_price: U256::from(20_000_000_000u64),
                gas_limit: U256::from(21_000u64),
                action: TransactionAction::Call(to),
                value: U256::from(1000u64),
                input: Vec::new(),
                chain_id: None,
            }),
        )
        .expect("legacy pre-EIP155 signs");
        assert!(matches!(legacy_pre, TransactionV2::Legacy(_)));
        let signed_legacy_pre = SignedTx::try_from(legacy_pre).expect("valid SignedTx");
        let expected_sender = signed_legacy_pre.sender;
        assert_ne!(expected_sender, H160::zero());

        // 2. Legacy EIP-155 (chain_id = Some(1133))
        let legacy_155 = sign_with_secret_key(
            secret,
            TransactionMessage::Legacy(LegacyTransactionMessage {
                nonce: U256::from(2),
                gas_price: U256::from(20_000_000_000u64),
                gas_limit: U256::from(21_000u64),
                action: TransactionAction::Call(to),
                value: U256::from(500u64),
                input: vec![0xaa, 0xbb],
                chain_id: Some(1133),
            }),
        )
        .expect("legacy EIP155 signs");
        let signed_legacy_155 = SignedTx::try_from(legacy_155).expect("valid SignedTx");
        assert_eq!(signed_legacy_155.sender, expected_sender);

        // 3. EIP-2930
        let eip2930 = sign_with_secret_key(
            secret,
            TransactionMessage::EIP2930(EIP2930TransactionMessage {
                chain_id: 1133,
                nonce: U256::from(3),
                gas_price: U256::from(25_000_000_000u64),
                gas_limit: U256::from(30_000u64),
                action: TransactionAction::Call(to),
                value: U256::zero(),
                input: vec![0x01],
                access_list: Vec::new(),
            }),
        )
        .expect("eip2930 signs");
        assert!(matches!(eip2930, TransactionV2::EIP2930(_)));
        let signed_2930 = SignedTx::try_from(eip2930).expect("valid SignedTx");
        assert_eq!(signed_2930.sender, expected_sender);

        // 4. EIP-1559
        let eip1559 = sign_with_secret_key(
            secret,
            TransactionMessage::EIP1559(EIP1559TransactionMessage {
                chain_id: 1133,
                nonce: U256::from(4),
                max_priority_fee_per_gas: U256::from(1_000_000_000u64),
                max_fee_per_gas: U256::from(30_000_000_000u64),
                gas_limit: U256::from(21_000u64),
                action: TransactionAction::Call(to),
                value: U256::from(42u64),
                input: Vec::new(),
                access_list: Vec::new(),
            }),
        )
        .expect("eip1559 signs");
        assert!(matches!(eip1559, TransactionV2::EIP1559(_)));
        let signed_1559 = SignedTx::try_from(eip1559).expect("valid SignedTx");
        assert_eq!(signed_1559.sender, expected_sender);
    }

    #[test]
    fn static_mining_and_uncle_rpc_methods_return_defaults() {
        use super::{MetachainRPCModule, MetachainRPCServer};
        use crate::tests::harness::TestServices;
        use ethereum_types::U256;

        let services = TestServices::new();
        let rpc = MetachainRPCModule::new(services.evm.clone());

        assert_eq!(rpc.hash_rate().unwrap(), "0x0");
        let work = rpc.get_work().unwrap();
        assert_eq!(work.len(), 3);
        assert!(work
            .iter()
            .all(|w| w == "0x0000000000000000000000000000000000000000000000000000000000000000"));
        assert!(!rpc
            .submit_work("0x0".into(), "0x0".into(), "0x0".into())
            .unwrap());
        assert!(!rpc.submit_hashrate("0x0".into(), "0x0".into()).unwrap());
        assert_eq!(rpc.get_uncle_count_by_block_number().unwrap(), U256::zero());
        assert_eq!(rpc.get_uncle_count_by_block_hash().unwrap(), U256::zero());
        assert_eq!(rpc.get_uncle_by_block_number().unwrap(), None);
        assert_eq!(rpc.get_uncle_by_block_hash().unwrap(), None);
    }

    #[test]
    fn block_queries_and_transaction_counts() {
        use super::{MetachainRPCModule, MetachainRPCServer};
        use crate::block::BlockTransactions;
        use crate::tests::harness::{make_block, signed_legacy_tx, TestServices};
        use ethereum_types::{H160, U256};

        let services = TestServices::new();
        let rpc = MetachainRPCModule::new(services.evm.clone());

        // Empty storage
        assert_eq!(rpc.block_number().unwrap(), U256::zero());
        assert!(rpc.get_block_by_hash(H256::zero(), None).unwrap().is_none());
        assert!(rpc.get_block_by_number(BlockNumber::Latest, None).is_err());
        assert_eq!(
            rpc.get_block_transaction_count_by_hash(H256::zero())
                .unwrap(),
            0
        );
        assert!(rpc
            .get_block_transaction_count_by_number(BlockNumber::Latest)
            .is_err());

        // Store blocks 0 (empty) and 1 (2 transactions)
        let b0 = make_block(0, H256::zero(), H256::zero(), vec![]);
        let tx0 = signed_legacy_tx([0x11; 32], 0, H160::from_low_u64_be(0xaa), 100);
        let tx1 = signed_legacy_tx([0x11; 32], 1, H160::from_low_u64_be(0xbb), 200);
        let b1 = make_block(
            1,
            b0.header.hash(),
            H256::zero(),
            vec![tx0.clone(), tx1.clone()],
        );
        services.store_block(&b0);
        services.store_block(&b1);

        assert_eq!(rpc.block_number().unwrap(), U256::from(1));
        assert_eq!(
            rpc.get_block_transaction_count_by_hash(b0.header.hash())
                .unwrap(),
            0
        );
        assert_eq!(
            rpc.get_block_transaction_count_by_hash(b1.header.hash())
                .unwrap(),
            2
        );
        assert_eq!(
            rpc.get_block_transaction_count_by_number(BlockNumber::Earliest)
                .unwrap(),
            0
        );
        assert_eq!(
            rpc.get_block_transaction_count_by_number(BlockNumber::Latest)
                .unwrap(),
            2
        );
        assert_eq!(
            rpc.get_block_transaction_count_by_number(BlockNumber::Num(1))
                .unwrap(),
            2
        );

        // getBlockByHash with hashes only vs full transactions
        let b1_hashes = rpc
            .get_block_by_hash(b1.header.hash(), Some(false))
            .unwrap()
            .expect("block 1");
        assert!(matches!(
            b1_hashes.transactions,
            BlockTransactions::Hashes(ref hashes) if hashes.len() == 2
        ));
        let b1_full = rpc
            .get_block_by_hash(b1.header.hash(), Some(true))
            .unwrap()
            .expect("block 1 full");
        assert!(matches!(
            b1_full.transactions,
            BlockTransactions::Full(ref txs) if txs.len() == 2
        ));

        // getBlockByNumber with Earliest, Latest, Num, Hash
        let earliest = rpc
            .get_block_by_number(BlockNumber::Earliest, None)
            .unwrap()
            .expect("earliest");
        assert_eq!(earliest.header.number, U256::zero());

        let latest = rpc
            .get_block_by_number(BlockNumber::Latest, Some(true))
            .unwrap()
            .expect("latest");
        assert_eq!(latest.header.number, U256::from(1));
        assert!(matches!(
            latest.transactions,
            BlockTransactions::Full(ref txs) if txs.len() == 2
        ));

        let by_hash = rpc
            .get_block_by_number(
                BlockNumber::Hash {
                    hash: b1.header.hash(),
                    require_canonical: false,
                },
                Some(false),
            )
            .unwrap()
            .expect("by hash");
        assert_eq!(by_hash.header.hash, b1.header.hash());
    }

    #[test]
    fn transaction_and_receipt_queries() {
        use super::{MetachainRPCModule, MetachainRPCServer};
        use crate::tests::harness::{make_block, make_receipt, signed_legacy_tx, TestServices};
        use ethereum_types::{H160, U256};

        let services = TestServices::new();
        let rpc = MetachainRPCModule::new(services.evm.clone());

        let tx0 = signed_legacy_tx([0x22; 32], 0, H160::from_low_u64_be(0xaa), 100);
        let tx1 = signed_legacy_tx([0x22; 32], 1, H160::from_low_u64_be(0xbb), 200);
        let b0 = make_block(
            0,
            H256::zero(),
            H256::zero(),
            vec![tx0.clone(), tx1.clone()],
        );
        services.store_block(&b0);

        // Missing tx & receipt
        assert!(rpc.get_transaction_by_hash(H256::zero()).unwrap().is_none());
        assert!(rpc.get_receipt(H256::zero()).unwrap().is_none());
        assert!(rpc
            .get_transaction_by_block_hash_and_index(H256::zero(), U256::zero())
            .unwrap()
            .is_none());
        assert!(rpc
            .get_transaction_by_block_number_and_index(U256::from(99), U256::zero())
            .is_err());
        assert!(rpc
            .get_transaction_by_block_number_and_index(U256::zero(), U256::from(99))
            .unwrap()
            .is_none());

        // Overflowing index returns error
        assert!(rpc
            .get_transaction_by_block_hash_and_index(b0.header.hash(), U256::MAX)
            .is_err());
        assert!(rpc
            .get_transaction_by_block_number_and_index(U256::zero(), U256::MAX)
            .is_err());

        // Before receipt is stored: block_hash/block_number/transaction_index are None
        let info_no_receipt = rpc
            .get_transaction_by_hash(tx0.hash())
            .unwrap()
            .expect("tx0");
        assert!(info_no_receipt.block_hash.is_none());
        assert!(info_no_receipt.block_number.is_none());

        let by_hash_no_receipt = rpc
            .get_transaction_by_block_hash_and_index(b0.header.hash(), U256::zero())
            .unwrap()
            .expect("tx0 by hash");
        assert!(by_hash_no_receipt.block_hash.is_none());

        let by_num_no_receipt = rpc
            .get_transaction_by_block_number_and_index(U256::zero(), U256::from(1))
            .unwrap()
            .expect("tx1 by num");
        assert!(by_num_no_receipt.block_hash.is_none());

        // Store receipts and verify enrichment
        let r0 = make_receipt(&tx0, &b0, 0, 12_345);
        let r1 = make_receipt(&tx1, &b0, 1, 67_890);
        services.store_receipts(vec![r0, r1]);

        let info = rpc
            .get_transaction_by_hash(tx0.hash())
            .unwrap()
            .expect("tx0 with receipt");
        assert!(info.block_hash.is_some());
        assert_eq!(info.block_number.as_deref(), Some("0x0"));
        assert_eq!(info.transaction_index.as_deref(), Some("0x0"));
        assert_eq!(info.gas_price, "0x3039");

        let by_hash = rpc
            .get_transaction_by_block_hash_and_index(b0.header.hash(), U256::from(1))
            .unwrap()
            .expect("tx1 by hash with receipt");
        assert_eq!(by_hash.transaction_index.as_deref(), Some("0x1"));
        assert_eq!(by_hash.gas_price, "0x10932");

        let by_num = rpc
            .get_transaction_by_block_number_and_index(U256::zero(), U256::from(1))
            .unwrap()
            .expect("tx1 by num with receipt");
        assert_eq!(by_num.transaction_index.as_deref(), Some("0x1"));
        assert_eq!(by_num.gas_price, "0x10932");

        let receipt = rpc.get_receipt(tx0.hash()).unwrap().expect("receipt0");
        assert_eq!(receipt.transaction_hash, tx0.hash());
        assert_eq!(receipt.block_number, U256::zero());
        assert_eq!(receipt.effective_gas_price, U256::from(12_345));
    }

    #[test]
    fn account_state_queries_read_committed_trie_state() {
        use std::collections::BTreeMap;

        use super::{MetachainRPCModule, MetachainRPCServer};
        use crate::tests::harness::{make_block, TestAccountState, TestServices};
        use ethereum_types::{H160, U256};

        let services = TestServices::new();
        let rpc = MetachainRPCModule::new(services.evm.clone());

        let eoa = H160::from_low_u64_be(0x1001);
        let contract = H160::from_low_u64_be(0x2002);
        let unknown = H160::from_low_u64_be(0x3003);
        let slot = H256::from_low_u64_be(7);
        let slot_value = H256::from_low_u64_be(0xdeadbeef);
        let bytecode = vec![0x60, 0x01, 0x60, 0x02, 0x01];

        let mut storage_map = BTreeMap::new();
        storage_map.insert(slot, slot_value);

        let state_root = services.commit_accounts(vec![
            TestAccountState {
                address: eoa,
                balance: U256::from(5_000_000u64),
                nonce: U256::from(3u64),
                code: None,
                storage: BTreeMap::new(),
            },
            TestAccountState {
                address: contract,
                balance: U256::from(42u64),
                nonce: U256::from(1u64),
                code: Some(bytecode.clone()),
                storage: storage_map,
            },
        ]);

        // Empty storage returns BlockNotFound
        assert!(rpc.get_balance(eoa, None).is_err());
        assert!(rpc.get_code(contract, None).is_err());
        assert!(rpc.get_storage_at(contract, U256::from(7), None).is_err());
        assert!(rpc
            .get_transaction_count(eoa, Some(BlockNumber::Num(0)))
            .is_err());

        let b0 = make_block(0, H256::zero(), state_root, vec![]);
        services.store_block(&b0);

        // getBalance
        assert_eq!(
            rpc.get_balance(eoa, Some(BlockNumber::Latest)).unwrap(),
            U256::from(5_000_000u64)
        );
        assert_eq!(
            rpc.get_balance(unknown, Some(BlockNumber::Earliest))
                .unwrap(),
            U256::zero()
        );

        // getCode
        assert_eq!(rpc.get_code(eoa, Some(BlockNumber::Num(0))).unwrap(), "0x");
        assert_eq!(
            rpc.get_code(contract, None).unwrap(),
            format!("0x{}", hex::encode(&bytecode))
        );

        // getStorageAt
        assert_eq!(
            rpc.get_storage_at(contract, U256::from(7), Some(BlockNumber::Latest))
                .unwrap(),
            slot_value
        );
        assert_eq!(
            rpc.get_storage_at(contract, U256::from(8), Some(BlockNumber::Latest))
                .unwrap(),
            H256::zero()
        );

        // getTransactionCount for historical selectors (does not invoke C++ FFI)
        assert_eq!(
            rpc.get_transaction_count(eoa, Some(BlockNumber::Num(0)))
                .unwrap(),
            U256::from(3u64)
        );
        assert_eq!(
            rpc.get_transaction_count(eoa, Some(BlockNumber::Earliest))
                .unwrap(),
            U256::from(3u64)
        );
        assert_eq!(
            rpc.get_transaction_count(
                eoa,
                Some(BlockNumber::Hash {
                    hash: b0.header.hash(),
                    require_canonical: true,
                })
            )
            .unwrap(),
            U256::from(3u64)
        );
        assert_eq!(
            rpc.get_transaction_count(unknown, Some(BlockNumber::Num(0)))
                .unwrap(),
            U256::zero()
        );
    }

    #[test]
    fn early_validation_errors_in_call_estimate_access_list_and_send_raw_tx() {
        use super::{MetachainRPCModule, MetachainRPCServer};
        use crate::call_request::CallRequest;
        use crate::tests::harness::TestServices;
        use ain_evm::bytes::Bytes;

        let services = TestServices::new();
        let rpc = MetachainRPCModule::new(services.evm.clone());

        let conflicting = CallRequest {
            data: Some(Bytes::new(vec![0x01])),
            input: Some(Bytes::new(vec![0x02])),
            ..Default::default()
        };

        let err = rpc.call(conflicting.clone(), None, None).unwrap_err();
        assert_eq!(err.code(), -32001);
        assert!(err.message().contains("mutually exclusive"));

        let err = rpc
            .estimate_gas(conflicting.clone(), None, None)
            .unwrap_err();
        assert_eq!(err.code(), -32001);

        let err = rpc.create_access_list(conflicting, None).unwrap_err();
        assert_eq!(err.code(), -32001);

        // Invalid hex in sendRawTransaction fails before C++ publish FFI
        assert!(rpc.send_raw_transaction("0xzzzz").is_err());
        assert!(rpc.send_raw_transaction("not-hex").is_err());
    }

    #[test]
    fn logs_and_filter_lifecycle_end_to_end() {
        use super::{MetachainRPCModule, MetachainRPCServer};
        use crate::filters::{GetFilterChangesResult, NewFilterRequest};
        use crate::logs::{GetLogsRequest, LogRequestTopics};
        use crate::tests::harness::{make_block, make_log, TestServices};
        use ethereum_types::{H160, U256};

        let services = TestServices::new();
        let rpc = MetachainRPCModule::new(services.evm.clone());

        let addr_a = H160::from_low_u64_be(0xaaa1);
        let addr_b = H160::from_low_u64_be(0xbbb2);
        let topic_1 = H256::from_low_u64_be(0x1111);
        let topic_2 = H256::from_low_u64_be(0x2222);

        // Empty storage -> getLogs fails with BlockNotFound
        assert!(rpc
            .get_logs(GetLogsRequest {
                address: None,
                block_hash: None,
                from_block: None,
                to_block: None,
                topics: None,
            })
            .is_err());

        // Populate blocks 0 and 1 with logs
        let b0 = make_block(0, H256::zero(), H256::zero(), vec![]);
        let b1 = make_block(1, b0.header.hash(), H256::zero(), vec![]);
        services.store_block(&b0);
        services.store_block(&b1);

        let log_a0 = make_log(
            &b0,
            addr_a,
            vec![topic_1, topic_2],
            vec![0xaa],
            H256::from_low_u64_be(1),
            0,
        );
        let log_b1 = make_log(
            &b1,
            addr_b,
            vec![topic_2],
            vec![0xbb],
            H256::from_low_u64_be(2),
            0,
        );
        services.store_logs(addr_a, vec![log_a0], U256::from(0));
        services.store_logs(addr_b, vec![log_b1], U256::from(1));

        // getLogs across range [Earliest, Latest]
        let all_logs = rpc
            .get_logs(GetLogsRequest {
                address: None,
                block_hash: None,
                from_block: Some(BlockNumber::Earliest),
                to_block: Some(BlockNumber::Latest),
                topics: None,
            })
            .unwrap();
        assert_eq!(all_logs.len(), 2);

        // getLogs filtered by address + topic with Num range
        let filtered = rpc
            .get_logs(GetLogsRequest {
                address: Some(vec![addr_a]),
                block_hash: None,
                from_block: Some(BlockNumber::Num(0)),
                to_block: Some(BlockNumber::Num(1)),
                topics: Some(LogRequestTopics::VecOfHashes(vec![Some(topic_1)])),
            })
            .unwrap();
        assert_eq!(filtered.len(), 1);
        assert_eq!(filtered[0].address, addr_a);

        // getLogs by blockHash
        let by_hash = rpc
            .get_logs(GetLogsRequest {
                address: None,
                block_hash: Some(b1.header.hash()),
                from_block: None,
                to_block: None,
                topics: None,
            })
            .unwrap();
        assert_eq!(by_hash.len(), 1);
        assert_eq!(by_hash[0].address, addr_b);

        // getLogs with invalid criteria (>4 topics) fails
        assert!(rpc
            .get_logs(GetLogsRequest {
                address: None,
                block_hash: None,
                from_block: Some(BlockNumber::Num(0)),
                to_block: Some(BlockNumber::Num(1)),
                topics: Some(LogRequestTopics::VecOfHashes(vec![
                    Some(topic_1),
                    Some(topic_1),
                    Some(topic_1),
                    Some(topic_1),
                    Some(topic_1),
                ])),
            })
            .is_err());

        // newFilter + getFilterLogs + getFilterChanges + uninstallFilter
        let filter_id = rpc
            .new_filter(NewFilterRequest {
                address: Some(vec![addr_a]),
                from_block: Some(BlockNumber::Num(0)),
                to_block: Some(BlockNumber::Latest),
                topics: None,
            })
            .unwrap();
        let filter_logs = rpc.get_filter_logs(filter_id).unwrap();
        assert_eq!(filter_logs.len(), 1);

        // Store block 2 with a new log for addr_a and poll getFilterChanges
        let b2 = make_block(2, b1.header.hash(), H256::zero(), vec![]);
        services.store_block(&b2);
        let log_a2 = make_log(
            &b2,
            addr_a,
            vec![topic_1],
            vec![0xcc],
            H256::from_low_u64_be(3),
            0,
        );
        services.store_logs(addr_a, vec![log_a2], U256::from(2));

        let changes = rpc.get_filter_changes(filter_id).unwrap();
        assert!(matches!(changes, GetFilterChangesResult::Logs(ref l) if !l.is_empty()));

        // Uninstall twice: true then false
        assert!(rpc.uninstall_filter(filter_id).unwrap());
        assert!(!rpc.uninstall_filter(filter_id).unwrap());
        assert!(rpc.get_filter_logs(filter_id).is_err());
        assert!(rpc.get_filter_changes(filter_id).is_err());

        // newBlockFilter + getFilterChanges + getFilterLogs error + uninstall
        let block_filter = rpc.new_block_filter().unwrap();
        let b3 = make_block(3, b2.header.hash(), H256::zero(), vec![]);
        services.store_block(&b3);
        let block_changes = rpc.get_filter_changes(block_filter).unwrap();
        assert!(matches!(
            block_changes,
            GetFilterChangesResult::NewBlock(ref hashes) if hashes.contains(&b3.header.hash())
        ));
        assert!(rpc.get_filter_logs(block_filter).is_err());
        assert!(rpc.uninstall_filter(block_filter).unwrap());

        // newPendingTransactionFilter + uninstall
        let tx_filter = rpc.new_pending_transaction_filter().unwrap();
        assert!(rpc.uninstall_filter(tx_filter).unwrap());

        // Overflowing filter IDs return error
        assert!(rpc.get_filter_changes(U256::MAX).is_err());
        assert!(rpc.get_filter_logs(U256::MAX).is_err());
        assert!(rpc.uninstall_filter(U256::MAX).is_err());
    }

    #[tokio::test]
    async fn eth_rpc_module_serves_jsonrpc_requests() {
        use super::{MetachainRPCModule, MetachainRPCServer};
        use crate::tests::harness::{make_block, TestServices};

        let services = TestServices::new();
        let b0 = make_block(0, H256::zero(), H256::zero(), vec![]);
        let b1 = make_block(1, b0.header.hash(), H256::zero(), vec![]);
        services.store_block(&b0);
        services.store_block(&b1);

        let rpc = MetachainRPCModule::new(services.evm.clone()).into_rpc();

        let (resp, _) = rpc
            .raw_json_request(
                r#"{"jsonrpc":"2.0","id":1,"method":"eth_blockNumber","params":[]}"#,
                1,
            )
            .await
            .unwrap();
        let parsed: serde_json::Value = serde_json::from_str(&resp).unwrap();
        assert_eq!(parsed["result"], "0x1");

        let (resp, _) = rpc
            .raw_json_request(
                r#"{"jsonrpc":"2.0","id":2,"method":"eth_hashrate","params":[]}"#,
                1,
            )
            .await
            .unwrap();
        let parsed: serde_json::Value = serde_json::from_str(&resp).unwrap();
        assert_eq!(parsed["result"], "0x0");
    }
}
