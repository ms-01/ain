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

use ethereum_types::{H160, H256, U256};
use evm::ExitReason;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Transfer {
    /// Source address.
    pub source: H160,
    /// Target address.
    pub target: H160,
    /// Transfer value.
    pub value: U256,
}

impl From<evm_runtime::Transfer> for Transfer {
    fn from(i: evm_runtime::Transfer) -> Self {
        Self {
            source: i.source,
            target: i.target,
            value: i.value,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CreateScheme {
    /// Legacy create scheme of `CREATE`.
    Legacy {
        /// Caller of the create.
        caller: H160,
    },
    /// Create scheme of `CREATE2`.
    Create2 {
        /// Caller of the create.
        caller: H160,
        /// Code hash.
        code_hash: H256,
        /// Salt.
        salt: H256,
    },
    /// Create at a fixed location.
    Fixed(H160),
}

impl From<evm_runtime::CreateScheme> for CreateScheme {
    fn from(i: evm_runtime::CreateScheme) -> Self {
        match i {
            evm_runtime::CreateScheme::Legacy { caller } => Self::Legacy { caller },
            evm_runtime::CreateScheme::Create2 {
                caller,
                code_hash,
                salt,
            } => Self::Create2 {
                caller,
                code_hash,
                salt,
            },
            evm_runtime::CreateScheme::Fixed(address) => Self::Fixed(address),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum EvmEvent {
    Call {
        code_address: H160,
        transfer: Option<Transfer>,
        input: Vec<u8>,
        target_gas: Option<u64>,
        is_static: bool,
        context: super::Context,
    },
    Create {
        caller: H160,
        address: H160,
        scheme: CreateScheme,
        value: U256,
        init_code: Vec<u8>,
        target_gas: Option<u64>,
    },
    Suicide {
        address: H160,
        target: H160,
        balance: U256,
    },
    Exit {
        reason: ExitReason,
        return_value: Vec<u8>,
    },
    TransactCall {
        caller: H160,
        address: H160,
        value: U256,
        data: Vec<u8>,
        gas_limit: u64,
    },
    TransactCreate {
        caller: H160,
        value: U256,
        init_code: Vec<u8>,
        gas_limit: u64,
        address: H160,
    },
    TransactCreate2 {
        caller: H160,
        value: U256,
        init_code: Vec<u8>,
        salt: H256,
        gas_limit: u64,
        address: H160,
    },
    PrecompileSubcall {
        code_address: H160,
        transfer: Option<Transfer>,
        input: Vec<u8>,
        target_gas: Option<u64>,
        is_static: bool,
        context: super::Context,
    },
}

impl<'a> From<evm::tracing::Event<'a>> for EvmEvent {
    fn from(i: evm::tracing::Event<'a>) -> Self {
        match i {
            evm::tracing::Event::Call {
                code_address,
                transfer,
                input,
                target_gas,
                is_static,
                context,
            } => Self::Call {
                code_address,
                transfer: transfer.as_ref().map(|transfer| transfer.clone().into()),
                input: input.to_vec(),
                target_gas,
                is_static,
                context: context.clone().into(),
            },
            evm::tracing::Event::Create {
                caller,
                address,
                scheme,
                value,
                init_code,
                target_gas,
            } => Self::Create {
                caller,
                address,
                scheme: scheme.into(),
                value,
                init_code: init_code.to_vec(),
                target_gas,
            },
            evm::tracing::Event::Suicide {
                address,
                target,
                balance,
            } => Self::Suicide {
                address,
                target,
                balance,
            },
            evm::tracing::Event::Exit {
                reason,
                return_value,
            } => Self::Exit {
                reason: reason.clone(),
                return_value: return_value.to_vec(),
            },
            evm::tracing::Event::TransactCall {
                caller,
                address,
                value,
                data,
                gas_limit,
            } => Self::TransactCall {
                caller,
                address,
                value,
                data: data.to_vec(),
                gas_limit,
            },
            evm::tracing::Event::TransactCreate {
                caller,
                value,
                init_code,
                gas_limit,
                address,
            } => Self::TransactCreate {
                caller,
                value,
                init_code: init_code.to_vec(),
                gas_limit,
                address,
            },
            evm::tracing::Event::TransactCreate2 {
                caller,
                value,
                init_code,
                salt,
                gas_limit,
                address,
            } => Self::TransactCreate2 {
                caller,
                value,
                init_code: init_code.to_vec(),
                salt,
                gas_limit,
                address,
            },
            evm::tracing::Event::PrecompileSubcall {
                code_address,
                transfer,
                input,
                target_gas,
                is_static,
                context,
            } => Self::PrecompileSubcall {
                code_address,
                transfer: transfer.as_ref().map(|transfer| transfer.clone().into()),
                input: input.to_vec(),
                target_gas,
                is_static,
                context: context.clone().into(),
            },
        }
    }
}

#[cfg(test)]
mod tests {
    use ethereum_types::{H160, H256, U256};
    use evm::{ExitReason, ExitSucceed};

    use super::{CreateScheme, EvmEvent, Transfer};
    use crate::trace::tracing::Context;

    fn sample_runtime_context() -> evm_runtime::Context {
        evm_runtime::Context {
            address: H160::from_low_u64_be(0x11),
            caller: H160::from_low_u64_be(0x22),
            apparent_value: U256::from(500u64),
        }
    }

    fn sample_runtime_transfer() -> evm_runtime::Transfer {
        evm_runtime::Transfer {
            source: H160::from_low_u64_be(0xaa),
            target: H160::from_low_u64_be(0xbb),
            value: U256::from(777u64),
        }
    }

    #[test]
    fn transfer_and_create_scheme_conversions() {
        let transfer = Transfer::from(sample_runtime_transfer());
        assert_eq!(transfer.source, H160::from_low_u64_be(0xaa));
        assert_eq!(transfer.target, H160::from_low_u64_be(0xbb));
        assert_eq!(transfer.value, U256::from(777u64));

        let caller = H160::from_low_u64_be(0x01);
        let code_hash = H256::from_low_u64_be(0x02);
        let salt = H256::from_low_u64_be(0x03);
        let fixed = H160::from_low_u64_be(0x04);

        assert_eq!(
            CreateScheme::from(evm_runtime::CreateScheme::Legacy { caller }),
            CreateScheme::Legacy { caller }
        );
        assert_eq!(
            CreateScheme::from(evm_runtime::CreateScheme::Create2 {
                caller,
                code_hash,
                salt,
            }),
            CreateScheme::Create2 {
                caller,
                code_hash,
                salt,
            }
        );
        assert_eq!(
            CreateScheme::from(evm_runtime::CreateScheme::Fixed(fixed)),
            CreateScheme::Fixed(fixed)
        );
    }

    #[test]
    fn evm_event_from_converts_all_variants() {
        let ctx = sample_runtime_context();
        let expected_ctx = Context::from(ctx.clone());
        let rt_transfer = sample_runtime_transfer();
        let expected_transfer = Transfer::from(rt_transfer.clone());
        let code_address = H160::from_low_u64_be(0x33);
        let caller = H160::from_low_u64_be(0x44);
        let target = H160::from_low_u64_be(0x55);

        let call_with_transfer = EvmEvent::from(evm::tracing::Event::Call {
            code_address,
            transfer: &Some(rt_transfer.clone()),
            input: &[1, 2, 3],
            target_gas: Some(25_000),
            is_static: false,
            context: &ctx,
        });
        assert_eq!(
            call_with_transfer,
            EvmEvent::Call {
                code_address,
                transfer: Some(expected_transfer),
                input: vec![1, 2, 3],
                target_gas: Some(25_000),
                is_static: false,
                context: expected_ctx,
            }
        );

        let call_without_transfer = EvmEvent::from(evm::tracing::Event::Call {
            code_address,
            transfer: &None,
            input: &[],
            target_gas: None,
            is_static: true,
            context: &ctx,
        });
        assert_eq!(
            call_without_transfer,
            EvmEvent::Call {
                code_address,
                transfer: None,
                input: vec![],
                target_gas: None,
                is_static: true,
                context: expected_ctx,
            }
        );

        let create = EvmEvent::from(evm::tracing::Event::Create {
            caller,
            address: target,
            scheme: evm_runtime::CreateScheme::Legacy { caller },
            value: U256::from(10u64),
            init_code: &[0x60, 0x00],
            target_gas: Some(50_000),
        });
        assert_eq!(
            create,
            EvmEvent::Create {
                caller,
                address: target,
                scheme: CreateScheme::Legacy { caller },
                value: U256::from(10u64),
                init_code: vec![0x60, 0x00],
                target_gas: Some(50_000),
            }
        );

        let suicide = EvmEvent::from(evm::tracing::Event::Suicide {
            address: caller,
            target,
            balance: U256::from(99u64),
        });
        assert_eq!(
            suicide,
            EvmEvent::Suicide {
                address: caller,
                target,
                balance: U256::from(99u64),
            }
        );

        let exit = EvmEvent::from(evm::tracing::Event::Exit {
            reason: &ExitReason::Succeed(ExitSucceed::Returned),
            return_value: &[0xde, 0xad],
        });
        assert_eq!(
            exit,
            EvmEvent::Exit {
                reason: ExitReason::Succeed(ExitSucceed::Returned),
                return_value: vec![0xde, 0xad],
            }
        );

        let transact_call = EvmEvent::from(evm::tracing::Event::TransactCall {
            caller,
            address: target,
            value: U256::from(1u64),
            data: &[0xaa, 0xbb],
            gas_limit: 21_000,
        });
        assert_eq!(
            transact_call,
            EvmEvent::TransactCall {
                caller,
                address: target,
                value: U256::from(1u64),
                data: vec![0xaa, 0xbb],
                gas_limit: 21_000,
            }
        );

        let transact_create = EvmEvent::from(evm::tracing::Event::TransactCreate {
            caller,
            value: U256::from(2u64),
            init_code: &[0x60, 0x01],
            gas_limit: 100_000,
            address: target,
        });
        assert_eq!(
            transact_create,
            EvmEvent::TransactCreate {
                caller,
                value: U256::from(2u64),
                init_code: vec![0x60, 0x01],
                gas_limit: 100_000,
                address: target,
            }
        );

        let salt = H256::from_low_u64_be(0x99);
        let transact_create2 = EvmEvent::from(evm::tracing::Event::TransactCreate2 {
            caller,
            value: U256::from(3u64),
            init_code: &[0x60, 0x02],
            salt,
            gas_limit: 120_000,
            address: target,
        });
        assert_eq!(
            transact_create2,
            EvmEvent::TransactCreate2 {
                caller,
                value: U256::from(3u64),
                init_code: vec![0x60, 0x02],
                salt,
                gas_limit: 120_000,
                address: target,
            }
        );

        let precompile_subcall = EvmEvent::from(evm::tracing::Event::PrecompileSubcall {
            code_address,
            transfer: &Some(rt_transfer),
            input: &[0x04, 0x05],
            target_gas: Some(15_000),
            is_static: true,
            context: &ctx,
        });
        assert_eq!(
            precompile_subcall,
            EvmEvent::PrecompileSubcall {
                code_address,
                transfer: Some(expected_transfer),
                input: vec![0x04, 0x05],
                target_gas: Some(15_000),
                is_static: true,
                context: expected_ctx,
            }
        );
    }
}
