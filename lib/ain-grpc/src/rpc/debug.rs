use std::{collections::BTreeMap, sync::Arc};

use ain_evm::{
    core::EthCallArgs,
    evm::EVMServices,
    executor::TxResponse,
    storage::traits::{BlockStorage, ReceiptStorage, TransactionStorage},
    trace::types::single::TransactionTrace,
    transaction::SignedTx,
};

use ethereum_types::{H160, H256, U256};
use jsonrpsee::{
    core::{JsonValue, RpcResult},
    proc_macros::rpc,
};
use log::debug;
use serde_json::json;

use crate::{
    block::BlockNumber,
    call_request::{override_to_overlay, CallRequest, CallStateOverride},
    errors::{to_custom_err, RPCError},
    trace::{handle_trace_params, TraceParams},
};

use super::common::{resolve_block, selector_kind, SelectorKind};

#[derive(Clone, Serialize, Deserialize)]
pub struct FeeEstimate {
    used_gas: U256,
    gas_fee: U256,
    burnt_fee: U256,
    priority_fee: U256,
}

#[rpc(server, client, namespace = "debug")]
pub trait MetachainDebugRPC {
    #[method(name = "traceTransaction")]
    fn trace_transaction(
        &self,
        tx_hash: H256,
        trace_params: Option<TraceParams>,
    ) -> RpcResult<TransactionTrace>;

    #[method(name = "traceCall")]
    fn trace_call(
        &self,
        call: CallRequest,
        block_number: BlockNumber,
        trace_params: Option<TraceParams>,
        state_overrides: Option<BTreeMap<H160, CallStateOverride>>,
    ) -> RpcResult<TransactionTrace>;

    #[method(name = "traceBlockByNumber")]
    fn trace_block_by_number(
        &self,
        block_number: BlockNumber,
        trace_params: Option<TraceParams>,
    ) -> RpcResult<Vec<JsonValue>>;

    #[method(name = "traceBlockByHash")]
    fn trace_block_by_hash(
        &self,
        hash: H256,
        trace_params: Option<TraceParams>,
    ) -> RpcResult<Vec<JsonValue>>;

    // Get transaction fee estimate
    #[method(name = "feeEstimate")]
    fn fee_estimate(&self, call: CallRequest) -> RpcResult<FeeEstimate>;
}

pub struct MetachainDebugRPCModule {
    handler: Arc<EVMServices>,
}

impl MetachainDebugRPCModule {
    #[must_use]
    pub fn new(handler: Arc<EVMServices>) -> Self {
        Self { handler }
    }

    fn is_enabled(&self) -> RpcResult<()> {
        if !ain_cpp_imports::is_eth_debug_rpc_enabled() {
            return Err(RPCError::DebugNotEnabled.into());
        }
        Ok(())
    }

    fn is_trace_enabled(&self) -> RpcResult<()> {
        if !ain_cpp_imports::is_eth_debug_trace_rpc_enabled() {
            return Err(RPCError::TraceNotEnabled.into());
        }
        Ok(())
    }
}

impl MetachainDebugRPCServer for MetachainDebugRPCModule {
    /// Replays a transaction in the Runtime at a given block height.
    /// In order to succesfully reproduce the result of the original transaction we need a correct
    /// state to replay over.
    fn trace_transaction(
        &self,
        tx_hash: H256,
        trace_params: Option<TraceParams>,
    ) -> RpcResult<TransactionTrace> {
        self.is_trace_enabled().or_else(|_| self.is_enabled())?;

        // Handle trace params
        let params = handle_trace_params(trace_params)?;
        let raw_max_memory_usage =
            usize::try_from(ain_cpp_imports::get_tracing_raw_max_memory_usage_bytes())
                .map_err(|_| to_custom_err("failed to convert response size limit to usize"))?;

        // Get signed tx
        let receipt = self
            .handler
            .storage
            .get_receipt(&tx_hash)
            .map_err(to_custom_err)?
            .ok_or(RPCError::ReceiptNotFound(tx_hash))?;
        let tx = self
            .handler
            .storage
            .get_transaction_by_block_hash_and_index(&receipt.block_hash, receipt.tx_index)
            .map_err(RPCError::EvmError)?
            .ok_or(RPCError::TxNotFound(tx_hash))?;
        let signed_tx = SignedTx::try_from(tx).map_err(to_custom_err)?;

        Ok(self
            .handler
            .tracer
            .trace_transaction(
                &signed_tx,
                receipt.block_number,
                params,
                raw_max_memory_usage,
            )
            .map_err(RPCError::EvmError)?)
    }

    fn trace_call(
        &self,
        call: CallRequest,
        block_number: BlockNumber,
        trace_params: Option<TraceParams>,
        state_overrides: Option<BTreeMap<H160, CallStateOverride>>,
    ) -> RpcResult<TransactionTrace> {
        self.is_trace_enabled().or_else(|_| self.is_enabled())?;

        // Handle trace params
        let params = handle_trace_params(trace_params)?;
        let raw_max_memory_usage =
            usize::try_from(ain_cpp_imports::get_tracing_raw_max_memory_usage_bytes())
                .map_err(|_| to_custom_err("failed to convert response size limit to usize"))?;

        // Get call arguments
        let caller = call.from.unwrap_or_default();
        let byte_data = call.get_data()?;
        let data = byte_data.0.as_slice();

        // Get gas
        let block_gas_limit = ain_cpp_imports::get_attribute_values(None).block_gas_limit;
        let gas_limit = u64::try_from(call.gas.unwrap_or(U256::from(block_gas_limit)))
            .map_err(to_custom_err)?;

        // The `pending` selector resolves explicitly to the latest committed
        // block, the pending block cannot be executed against.
        let resolved = resolve_block(&self.handler.storage, Some(block_number))?;
        let block = resolved.committed();
        let block_base_fee = block.header.base_fee;
        let gas_price = call.get_effective_gas_price()?.unwrap_or(block_base_fee);

        Ok(self
            .handler
            .tracer
            .trace_call(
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
                params,
                raw_max_memory_usage,
            )
            .map_err(RPCError::EvmError)?)
    }

    fn trace_block_by_number(
        &self,
        block_number: BlockNumber,
        trace_params: Option<TraceParams>,
    ) -> RpcResult<Vec<JsonValue>> {
        self.is_trace_enabled().or_else(|_| self.is_enabled())?;

        // Handle trace params
        let params = handle_trace_params(trace_params)?;
        let raw_max_memory_usage =
            usize::try_from(ain_cpp_imports::get_tracing_raw_max_memory_usage_bytes())
                .map_err(|_| to_custom_err("failed to convert response size limit to usize"))?;

        // The pending block is synthetic, it does not exist in the chain and
        // can therefore not be traced.
        if selector_kind(&block_number) == SelectorKind::Pending {
            return Err(to_custom_err("pending block cannot be traced"));
        }

        // Get block
        let resolved = resolve_block(&self.handler.storage, Some(block_number))?;
        let trace_block = resolved.committed().clone();
        let res = self
            .handler
            .tracer
            .trace_block(trace_block, params, raw_max_memory_usage)
            .map_err(RPCError::EvmError)?
            .into_iter()
            .map(|(tx_hash, trace)| json!({ "txHash": format!("{:?}", tx_hash), "result": trace }))
            .collect();
        Ok(res)
    }

    fn trace_block_by_hash(
        &self,
        hash: H256,
        trace_params: Option<TraceParams>,
    ) -> RpcResult<Vec<JsonValue>> {
        self.is_trace_enabled().or_else(|_| self.is_enabled())?;

        // Handle trace params
        let params = handle_trace_params(trace_params)?;
        let raw_max_memory_usage =
            usize::try_from(ain_cpp_imports::get_tracing_raw_max_memory_usage_bytes())
                .map_err(|_| to_custom_err("failed to convert response size limit to usize"))?;

        // Get block
        let trace_block = self
            .handler
            .storage
            .get_block_by_hash(&hash)
            .map_err(to_custom_err)?
            .ok_or(RPCError::BlockNotFound)?;
        let res = self
            .handler
            .tracer
            .trace_block(trace_block, params, raw_max_memory_usage)
            .map_err(RPCError::EvmError)?
            .into_iter()
            .map(|(tx_hash, trace)| json!({ "txHash": format!("{:?}", tx_hash), "result": trace }))
            .collect();
        Ok(res)
    }

    fn fee_estimate(&self, call: CallRequest) -> RpcResult<FeeEstimate> {
        self.is_enabled()?;

        debug!(target:"rpc",  "Fee estimate");
        let caller = call.from.unwrap_or_default();
        let byte_data = call.get_data()?;
        let data = byte_data.0.as_slice();
        let attrs = ain_cpp_imports::get_attribute_values(None);

        // Get latest block information
        let (block_hash, block_number) = self
            .handler
            .block
            .get_latest_block_hash_and_number()
            .map_err(to_custom_err)?
            .unwrap_or_default();

        let block_gas_target_factor = attrs.block_gas_target_factor;
        let block_gas_limit = attrs.block_gas_limit;

        let gas_limit = u64::try_from(call.gas.unwrap_or(U256::from(block_gas_limit)))
            .map_err(to_custom_err)?;

        // Get gas price
        let block_base_fee = self
            .handler
            .block
            .calculate_base_fee(block_hash, block_gas_target_factor)
            .map_err(to_custom_err)?;
        let gas_price = call.get_effective_gas_price()?.unwrap_or(block_base_fee);

        let TxResponse { used_gas, .. } = self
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
                    block_number,
                },
                None,
            )
            .map_err(RPCError::EvmError)?;

        let used_gas = U256::from(used_gas);
        let gas_fee = used_gas
            .checked_mul(gas_price)
            .ok_or(RPCError::ValueOverflow)?;
        let burnt_fee = used_gas
            .checked_mul(block_base_fee)
            .ok_or(RPCError::ValueOverflow)?;
        let priority_fee = gas_fee
            .checked_sub(burnt_fee)
            .ok_or(RPCError::ValueOverflow)?;

        Ok(FeeEstimate {
            used_gas,
            gas_fee,
            burnt_fee,
            priority_fee,
        })
    }
}

#[cfg(test)]
mod tests {
    use ethereum_types::U256;
    use serde_json::json;

    use super::{FeeEstimate, MetachainDebugRPCModule, MetachainDebugRPCServer};
    use crate::tests::harness::TestServices;

    #[test]
    fn fee_estimate_serde_roundtrip() {
        let original = FeeEstimate {
            used_gas: U256::from(21_000u64),
            gas_fee: U256::from(420_000_000_000_000u64),
            burnt_fee: U256::from(210_000_000_000_000u64),
            priority_fee: U256::from(210_000_000_000_000u64),
        };
        let encoded = serde_json::to_value(&original).unwrap();
        assert_eq!(
            encoded,
            json!({
                "used_gas": "0x5208",
                "gas_fee": "0x17dfcdece4000",
                "burnt_fee": "0xbefe6f672000",
                "priority_fee": "0xbefe6f672000"
            })
        );

        let decoded: FeeEstimate = serde_json::from_value(encoded).unwrap();
        assert_eq!(decoded.used_gas, original.used_gas);
        assert_eq!(decoded.gas_fee, original.gas_fee);
        assert_eq!(decoded.burnt_fee, original.burnt_fee);
        assert_eq!(decoded.priority_fee, original.priority_fee);
    }

    #[tokio::test]
    async fn debug_rpc_module_registers_methods_and_rejects_malformed_params() {
        let services = TestServices::new();
        let rpc = MetachainDebugRPCModule::new(services.evm.clone()).into_rpc();

        let methods: Vec<&str> = rpc.method_names().collect();
        assert!(methods.contains(&"debug_traceTransaction"));
        assert!(methods.contains(&"debug_traceCall"));
        assert!(methods.contains(&"debug_traceBlockByNumber"));
        assert!(methods.contains(&"debug_traceBlockByHash"));
        assert!(methods.contains(&"debug_feeEstimate"));

        // Invalid hash parameter is rejected by JSON-RPC deserialization before C++ FFI.
        let (resp, _) = rpc
            .raw_json_request(
                r#"{"jsonrpc":"2.0","id":1,"method":"debug_traceTransaction","params":["not-a-hash"]}"#,
                1,
            )
            .await
            .unwrap();
        let parsed: serde_json::Value = serde_json::from_str(&resp).unwrap();
        assert_eq!(parsed["error"]["code"], -32602);

        // Missing required parameters for debug_traceBlockByNumber returns invalid params.
        let (resp, _) = rpc
            .raw_json_request(
                r#"{"jsonrpc":"2.0","id":2,"method":"debug_traceBlockByNumber","params":[]}"#,
                1,
            )
            .await
            .unwrap();
        let parsed: serde_json::Value = serde_json::from_str(&resp).unwrap();
        assert_eq!(parsed["error"]["code"], -32602);

        // Invalid hash parameter for debug_traceBlockByHash returns invalid params.
        let (resp, _) = rpc
            .raw_json_request(
                r#"{"jsonrpc":"2.0","id":3,"method":"debug_traceBlockByHash","params":["0x1234"]}"#,
                1,
            )
            .await
            .unwrap();
        let parsed: serde_json::Value = serde_json::from_str(&resp).unwrap();
        assert_eq!(parsed["error"]["code"], -32602);

        // Unknown field in TraceParams for debug_traceCall is rejected by serde(deny_unknown_fields).
        let (resp, _) = rpc
            .raw_json_request(
                r#"{"jsonrpc":"2.0","id":4,"method":"debug_traceCall","params":[{},"latest",{"unknownField":true}]}"#,
                1,
            )
            .await
            .unwrap();
        let parsed: serde_json::Value = serde_json::from_str(&resp).unwrap();
        assert_eq!(parsed["error"]["code"], -32602);

        // Malformed CallRequest for debug_feeEstimate returns invalid params.
        let (resp, _) = rpc
            .raw_json_request(
                r#"{"jsonrpc":"2.0","id":5,"method":"debug_feeEstimate","params":["not-an-object"]}"#,
                1,
            )
            .await
            .unwrap();
        let parsed: serde_json::Value = serde_json::from_str(&resp).unwrap();
        assert_eq!(parsed["error"]["code"], -32602);
    }

    #[test]
    fn debug_trace_call_pipeline_with_harness_and_state_overrides() {
        use std::collections::BTreeMap;

        use ain_evm::{
            bytes::Bytes,
            core::EthCallArgs,
            trace::types::single::{Call, TransactionTrace},
        };
        use ethereum_types::{H160, H256};

        use crate::{
            block::BlockNumber,
            call_request::{override_to_overlay, CallStateOverride},
            rpc::common::{resolve_block, selector_kind, SelectorKind},
            tests::harness::{make_block, TestAccountState, TestServices},
            trace::{handle_trace_params, TraceParams},
        };

        // PUSH1 0x00, SLOAD, PUSH1 0x00, MSTORE, PUSH1 0x20, PUSH1 0x00, RETURN
        let sload_return = vec![
            0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
        ];
        let caller = H160::from_low_u64_be(0x1001);
        let contract = H160::from_low_u64_be(0x2002);

        let services = TestServices::new();
        let root = services.commit_accounts(vec![
            TestAccountState {
                address: caller,
                balance: U256::from(10_000_000_000_000_000_000u128),
                nonce: U256::zero(),
                code: None,
                storage: BTreeMap::new(),
            },
            TestAccountState {
                address: contract,
                balance: U256::zero(),
                nonce: U256::zero(),
                code: Some(sload_return.clone()),
                storage: BTreeMap::new(),
            },
        ]);
        let b0 = make_block(0, H256::zero(), root, vec![]);
        services.store_block(&b0);

        // Verify pending selector detection used by debug_traceBlockByNumber
        assert_eq!(selector_kind(&BlockNumber::Pending), SelectorKind::Pending);
        let resolved = resolve_block(&services.evm.storage, Some(BlockNumber::Latest)).unwrap();
        let block = resolved.committed();
        assert_eq!(block.header.number, U256::zero());

        // Override storage slot 0 to 0x55 and trace with default raw struct-log tracer
        let mut state_diff = BTreeMap::new();
        state_diff.insert(H256::zero(), H256::from_low_u64_be(0x55));
        let mut overrides = BTreeMap::new();
        overrides.insert(
            contract,
            CallStateOverride {
                balance: None,
                nonce: None,
                code: Some(Bytes::new(sload_return)),
                state: Some(state_diff),
                state_diff: None,
            },
        );

        let raw_params = handle_trace_params(None).unwrap();
        let raw_trace = services
            .evm
            .tracer
            .trace_call(
                EthCallArgs {
                    caller,
                    to: Some(contract),
                    value: U256::zero(),
                    data: &[],
                    gas_limit: 500_000,
                    gas_price: block.header.base_fee,
                    access_list: Vec::new(),
                    block_number: block.header.number,
                },
                Some(override_to_overlay(overrides)),
                raw_params,
                10 * 1024 * 1024,
            )
            .unwrap();
        match raw_trace {
            TransactionTrace::Raw {
                failed,
                return_value,
                struct_logs,
                ..
            } => {
                assert!(!failed);
                assert_eq!(return_value.len(), 32);
                assert_eq!(return_value[31], 0x55);
                assert!(!struct_logs.is_empty());
            }
            other => panic!("expected Raw trace, got {other:?}"),
        }

        // Trace with callTracer selection
        let call_params = handle_trace_params(Some(TraceParams {
            tracer: Some("callTracer".to_string()),
            ..Default::default()
        }))
        .unwrap();
        let call_trace = services
            .evm
            .tracer
            .trace_call(
                EthCallArgs {
                    caller,
                    to: Some(contract),
                    value: U256::zero(),
                    data: &[],
                    gas_limit: 500_000,
                    gas_price: block.header.base_fee,
                    access_list: Vec::new(),
                    block_number: block.header.number,
                },
                None,
                call_params,
                10 * 1024 * 1024,
            )
            .unwrap();
        assert!(matches!(
            call_trace,
            TransactionTrace::CallListNested(Call::CallTracer(_))
        ));
    }
}
