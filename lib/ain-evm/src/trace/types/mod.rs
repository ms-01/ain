// Copyright 2019-2022 PureStake Inc.
// This file is part of Moonbeam.

// Moonbeam is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

// Moonbeam is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License
// along with Moonbeam.  If not, see <http://www.gnu.org/licenses/>.

//! Runtime API allowing to debug/trace Ethereum

extern crate alloc;

use ethereum_types::{H160, H256};

pub mod block;
pub mod serialization;
pub mod single;

use serde::{Deserialize, Serialize};
use serialization::*;

pub const MANUAL_BLOCK_INITIALIZATION_RUNTIME_VERSION: u32 = 159;

#[derive(Clone, Eq, PartialEq, Debug, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub enum CallResult {
    Output(#[serde(serialize_with = "bytes_0x_serialize")] Vec<u8>),
    // field "error"
    Error(#[serde(serialize_with = "string_serialize")] Vec<u8>),
}

#[derive(Clone, Eq, PartialEq, Debug, Serialize, Deserialize)]
#[serde(rename_all = "camelCase", untagged)]
pub enum CreateResult {
    Error {
        #[serde(serialize_with = "string_serialize")]
        error: Vec<u8>,
    },
    Success {
        #[serde(rename = "createdContractAddressHash")]
        created_contract_address_hash: H160,
        #[serde(serialize_with = "bytes_0x_serialize", rename = "createdContractCode")]
        created_contract_code: Vec<u8>,
    },
}

#[derive(Clone, Eq, PartialEq, Debug, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum CallType {
    Call,
    CallCode,
    DelegateCall,
    StaticCall,
}

#[derive(Clone, Eq, PartialEq, Debug, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum CreateType {
    Create,
}

#[derive(Debug)]
pub enum ContextType {
    Call(CallType),
    Create,
}

impl ContextType {
    pub fn from(opcode: Vec<u8>) -> Option<Self> {
        let opcode = match alloc::str::from_utf8(&opcode[..]) {
            Ok(op) => op.to_uppercase(),
            _ => return None,
        };
        match &opcode[..] {
            "CREATE" | "CREATE2" => Some(ContextType::Create),
            "CALL" => Some(ContextType::Call(CallType::Call)),
            "CALLCODE" => Some(ContextType::Call(CallType::CallCode)),
            "DELEGATECALL" => Some(ContextType::Call(CallType::DelegateCall)),
            "STATICCALL" => Some(ContextType::Call(CallType::StaticCall)),
            _ => None,
        }
    }
}

pub fn convert_memory(memory: Vec<u8>) -> Vec<H256> {
    let size = 32;
    memory
        .chunks(size)
        .map(|c| {
            let mut msg = [0u8; 32];
            let chunk = c.len();
            if chunk < size {
                let left = size - chunk;
                let remainder = vec![0; left];
                msg[0..left].copy_from_slice(&remainder[..]);
                msg[left..size].copy_from_slice(c);
            } else {
                msg[0..size].copy_from_slice(c)
            }
            H256::from_slice(&msg[..])
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use std::collections::BTreeMap;

    use ethereum_types::U256;

    use super::{
        block::{
            TransactionTrace as BlockTransactionTrace, TransactionTraceAction,
            TransactionTraceOutput, TransactionTraceResult,
        },
        single::{RawStepLog, TransactionTrace as SingleTransactionTrace},
        *,
    };

    #[test]
    fn test_context_type_from_opcodes() {
        assert!(matches!(
            ContextType::from(b"CREATE".to_vec()),
            Some(ContextType::Create)
        ));
        assert!(matches!(
            ContextType::from(b"create2".to_vec()),
            Some(ContextType::Create)
        ));
        assert!(matches!(
            ContextType::from(b"CALL".to_vec()),
            Some(ContextType::Call(CallType::Call))
        ));
        assert!(matches!(
            ContextType::from(b"callcode".to_vec()),
            Some(ContextType::Call(CallType::CallCode))
        ));
        assert!(matches!(
            ContextType::from(b"DELEGATECALL".to_vec()),
            Some(ContextType::Call(CallType::DelegateCall))
        ));
        assert!(matches!(
            ContextType::from(b"STATICCALL".to_vec()),
            Some(ContextType::Call(CallType::StaticCall))
        ));
        assert!(ContextType::from(b"PUSH1".to_vec()).is_none());
        assert!(ContextType::from(vec![0xFF, 0xFE]).is_none());
    }

    #[test]
    fn test_convert_memory_chunks() {
        assert!(convert_memory(vec![]).is_empty());

        let exact = vec![0xAA; 32];
        assert_eq!(convert_memory(exact), vec![H256::repeat_byte(0xAA)]);

        let partial = vec![0x01, 0x02];
        let mut expected_partial = [0u8; 32];
        expected_partial[30] = 0x01;
        expected_partial[31] = 0x02;
        assert_eq!(convert_memory(partial), vec![H256::from(expected_partial)]);

        let mut multi = vec![0x11; 32];
        multi.push(0x22);
        let words = convert_memory(multi);
        assert_eq!(words.len(), 2);
        assert_eq!(words[0], H256::repeat_byte(0x11));
        assert_eq!(words[1], H256::from_low_u64_be(0x22));
    }

    #[test]
    fn test_trace_types_json_serialization() {
        let out_json = serde_json::to_string(&CallResult::Output(vec![0xAB])).unwrap();
        assert!(out_json.contains("\"output\":\"0xab\""));
        let err_json = serde_json::to_string(&CallResult::Error(b"fail".to_vec())).unwrap();
        assert!(err_json.contains("\"error\":\"fail\""));

        let create_ok = CreateResult::Success {
            created_contract_address_hash: H160::from_low_u64_be(1),
            created_contract_code: vec![0x60, 0x00],
        };
        assert!(serde_json::to_string(&create_ok)
            .unwrap()
            .contains("\"createdContractCode\":\"0x6000\""));
        let create_err = CreateResult::Error {
            error: b"out of gas".to_vec(),
        };
        assert!(serde_json::to_string(&create_err)
            .unwrap()
            .contains("\"error\":\"out of gas\""));

        let block_trace = BlockTransactionTrace {
            action: TransactionTraceAction::Call {
                call_type: CallType::Call,
                from: H160::from_low_u64_be(1),
                gas: U256::from(21_000),
                input: vec![0x01],
                to: H160::from_low_u64_be(2),
                value: U256::zero(),
            },
            block_hash: H256::from_low_u64_be(3),
            block_number: 10,
            output: TransactionTraceOutput::Result(TransactionTraceResult::Call {
                gas_used: U256::from(100),
                output: vec![0x02],
            }),
            subtraces: 0,
            trace_address: vec![],
            transaction_hash: H256::from_low_u64_be(4),
            transaction_position: 0,
        };
        let bt_json = serde_json::to_string(&block_trace).unwrap();
        assert!(bt_json.contains("\"type\":\"call\""));
        assert!(bt_json.contains("\"output\":\"0x02\""));

        let raw_trace = SingleTransactionTrace::Raw {
            gas: U256::from(21_000),
            failed: false,
            return_value: vec![0xFF],
            struct_logs: vec![RawStepLog {
                depth: U256::one(),
                gas: U256::from(500),
                gas_cost: U256::from(3),
                memory: Some(vec![H256::zero()]),
                op: b"add".to_vec(),
                pc: U256::zero(),
                stack: Some(vec![H256::from_low_u64_be(1)]),
                storage: Some(BTreeMap::new()),
            }],
        };
        let rt_json = serde_json::to_string(&raw_trace).unwrap();
        assert!(rt_json.contains("\"op\":\"ADD\""));
        assert!(rt_json.contains("\"returnValue\":\"0xff\""));
    }
}
