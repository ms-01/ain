use anyhow::format_err;
use ethereum_types::H160;

use super::SignedTx;
use crate::Result;
use ain_contracts::dst20_address_from_token_id;
use ain_cpp_imports::{SystemTxData, SystemTxType};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DeployContractData {
    pub name: String,
    pub symbol: String,
    pub address: H160,
    pub token_id: u64,
}
pub type UpdateContractNameData = DeployContractData;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DST20Data {
    pub signed_tx: Box<SignedTx>,
    pub contract_address: H160,
    pub direction: TransferDirection,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TransferDomainData {
    pub signed_tx: Box<SignedTx>,
    pub direction: TransferDirection,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SystemTx {
    DeployContract(DeployContractData),
    DST20Bridge(DST20Data),
    TransferDomain(TransferDomainData),
    UpdateContractName(UpdateContractNameData),
}

impl SystemTx {
    pub fn sender(&self) -> Option<H160> {
        match self {
            SystemTx::TransferDomain(data) => Some(data.signed_tx.sender),
            SystemTx::DST20Bridge(data) => Some(data.signed_tx.sender),
            SystemTx::DeployContract(_) => None,
            SystemTx::UpdateContractName(_) => None,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TransferDirection {
    EvmIn,
    EvmOut,
}

impl From<bool> for TransferDirection {
    fn from(direction: bool) -> TransferDirection {
        if direction {
            TransferDirection::EvmIn
        } else {
            TransferDirection::EvmOut
        }
    }
}

use std::fmt;

impl fmt::Display for TransferDirection {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        match *self {
            TransferDirection::EvmIn => write!(f, "EVM In"),
            TransferDirection::EvmOut => write!(f, "EVM Out"),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ExecuteTx {
    SignedTx(Box<SignedTx>),
    SystemTx(SystemTx),
}

impl From<SignedTx> for ExecuteTx {
    fn from(tx: SignedTx) -> Self {
        Self::SignedTx(Box::new(tx))
    }
}

impl ExecuteTx {
    pub fn from_tx_data(tx_data: SystemTxData, tx: SignedTx) -> Result<Self> {
        match tx_data.tx_type {
            SystemTxType::EVMTx => Ok(Self::SignedTx(Box::new(tx))),
            SystemTxType::TransferDomainIn => Ok(Self::SystemTx(SystemTx::TransferDomain(
                TransferDomainData {
                    signed_tx: Box::new(tx),
                    direction: TransferDirection::EvmIn,
                },
            ))),
            SystemTxType::TransferDomainOut => Ok(ExecuteTx::SystemTx(SystemTx::TransferDomain(
                TransferDomainData {
                    signed_tx: Box::new(tx),
                    direction: TransferDirection::EvmOut,
                },
            ))),
            SystemTxType::DST20BridgeIn => {
                let contract_address = dst20_address_from_token_id(tx_data.token.id)?;
                Ok(ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                    signed_tx: Box::new(tx),
                    contract_address,
                    direction: TransferDirection::EvmIn,
                })))
            }
            SystemTxType::DST20BridgeOut => {
                let contract_address = dst20_address_from_token_id(tx_data.token.id)?;
                Ok(ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                    signed_tx: Box::new(tx),
                    contract_address,
                    direction: TransferDirection::EvmOut,
                })))
            }
            SystemTxType::DeployContract => {
                let address = dst20_address_from_token_id(tx_data.token.id)?;
                Ok(ExecuteTx::SystemTx(SystemTx::DeployContract(
                    UpdateContractNameData {
                        name: tx_data.token.name,
                        symbol: tx_data.token.symbol,
                        address,
                        token_id: tx_data.token.id,
                    },
                )))
            }
            SystemTxType::UpdateContractName => {
                let address = dst20_address_from_token_id(tx_data.token.id)?;
                Ok(ExecuteTx::SystemTx(SystemTx::UpdateContractName(
                    UpdateContractNameData {
                        name: tx_data.token.name,
                        symbol: tx_data.token.symbol,
                        address,
                        token_id: tx_data.token.id,
                    },
                )))
            }
            _ => {
                Err(format_err!("Cannot get execute tx from tx data, system tx type error.").into())
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use ain_contracts::dst20_address_from_token_id;
    use ain_cpp_imports::{DST20Token, SystemTxData, SystemTxType};
    use ethereum::{LegacyTransaction, TransactionAction, TransactionSignature, TransactionV2};
    use ethereum_types::{H160, U256};

    use super::*;
    use crate::transaction::LOWER_H256;

    fn sample_signed_tx() -> SignedTx {
        let tx = TransactionV2::Legacy(LegacyTransaction {
            nonce: U256::zero(),
            gas_price: U256::from(10_000_000_000u64),
            gas_limit: U256::from(21_000u64),
            action: TransactionAction::Call(H160::from_low_u64_be(0x1234)),
            value: U256::zero(),
            input: Vec::new(),
            signature: TransactionSignature::new(27, LOWER_H256, LOWER_H256).unwrap(),
        });
        SignedTx::try_from(tx).expect("valid signed tx")
    }

    fn sample_token(id: u64) -> DST20Token {
        DST20Token {
            id,
            name: "Test Token".to_string(),
            symbol: "TST".to_string(),
        }
    }

    #[test]
    fn transfer_direction_from_bool_and_display() {
        assert_eq!(TransferDirection::from(true), TransferDirection::EvmIn);
        assert_eq!(TransferDirection::from(false), TransferDirection::EvmOut);
        assert_eq!(format!("{}", TransferDirection::EvmIn), "EVM In");
        assert_eq!(format!("{}", TransferDirection::EvmOut), "EVM Out");
    }

    #[test]
    fn system_tx_sender_and_execute_tx_from_signed() {
        let signed = sample_signed_tx();
        let expected_sender = signed.sender;

        let td = SystemTx::TransferDomain(TransferDomainData {
            signed_tx: Box::new(signed.clone()),
            direction: TransferDirection::EvmIn,
        });
        assert_eq!(td.sender(), Some(expected_sender));

        let dst20 = SystemTx::DST20Bridge(DST20Data {
            signed_tx: Box::new(signed.clone()),
            contract_address: H160::from_low_u64_be(0x55),
            direction: TransferDirection::EvmOut,
        });
        assert_eq!(dst20.sender(), Some(expected_sender));

        let deploy = SystemTx::DeployContract(DeployContractData {
            name: "Token".to_string(),
            symbol: "TOK".to_string(),
            address: H160::from_low_u64_be(0x66),
            token_id: 5,
        });
        assert_eq!(deploy.sender(), None);

        let rename = SystemTx::UpdateContractName(UpdateContractNameData {
            name: "Token2".to_string(),
            symbol: "TOK2".to_string(),
            address: H160::from_low_u64_be(0x66),
            token_id: 5,
        });
        assert_eq!(rename.sender(), None);

        let wrapped: ExecuteTx = signed.clone().into();
        assert_eq!(wrapped, ExecuteTx::SignedTx(Box::new(signed)));
    }

    #[test]
    fn execute_tx_from_tx_data_maps_all_system_tx_types() {
        let signed = sample_signed_tx();
        let token_id = 42u64;
        let expected_dst20_addr = dst20_address_from_token_id(token_id).unwrap();

        let evm_tx = ExecuteTx::from_tx_data(
            SystemTxData {
                tx_type: SystemTxType::EVMTx,
                token: sample_token(token_id),
            },
            signed.clone(),
        )
        .unwrap();
        assert_eq!(evm_tx, ExecuteTx::SignedTx(Box::new(signed.clone())));

        let td_in = ExecuteTx::from_tx_data(
            SystemTxData {
                tx_type: SystemTxType::TransferDomainIn,
                token: sample_token(token_id),
            },
            signed.clone(),
        )
        .unwrap();
        assert_eq!(
            td_in,
            ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                signed_tx: Box::new(signed.clone()),
                direction: TransferDirection::EvmIn,
            }))
        );

        let td_out = ExecuteTx::from_tx_data(
            SystemTxData {
                tx_type: SystemTxType::TransferDomainOut,
                token: sample_token(token_id),
            },
            signed.clone(),
        )
        .unwrap();
        assert_eq!(
            td_out,
            ExecuteTx::SystemTx(SystemTx::TransferDomain(TransferDomainData {
                signed_tx: Box::new(signed.clone()),
                direction: TransferDirection::EvmOut,
            }))
        );

        let bridge_in = ExecuteTx::from_tx_data(
            SystemTxData {
                tx_type: SystemTxType::DST20BridgeIn,
                token: sample_token(token_id),
            },
            signed.clone(),
        )
        .unwrap();
        assert_eq!(
            bridge_in,
            ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                signed_tx: Box::new(signed.clone()),
                contract_address: expected_dst20_addr,
                direction: TransferDirection::EvmIn,
            }))
        );

        let bridge_out = ExecuteTx::from_tx_data(
            SystemTxData {
                tx_type: SystemTxType::DST20BridgeOut,
                token: sample_token(token_id),
            },
            signed.clone(),
        )
        .unwrap();
        assert_eq!(
            bridge_out,
            ExecuteTx::SystemTx(SystemTx::DST20Bridge(DST20Data {
                signed_tx: Box::new(signed.clone()),
                contract_address: expected_dst20_addr,
                direction: TransferDirection::EvmOut,
            }))
        );

        let deploy = ExecuteTx::from_tx_data(
            SystemTxData {
                tx_type: SystemTxType::DeployContract,
                token: sample_token(token_id),
            },
            signed.clone(),
        )
        .unwrap();
        assert_eq!(
            deploy,
            ExecuteTx::SystemTx(SystemTx::DeployContract(DeployContractData {
                name: "Test Token".to_string(),
                symbol: "TST".to_string(),
                address: expected_dst20_addr,
                token_id,
            }))
        );

        let rename = ExecuteTx::from_tx_data(
            SystemTxData {
                tx_type: SystemTxType::UpdateContractName,
                token: sample_token(token_id),
            },
            signed,
        )
        .unwrap();
        assert_eq!(
            rename,
            ExecuteTx::SystemTx(SystemTx::UpdateContractName(UpdateContractNameData {
                name: "Test Token".to_string(),
                symbol: "TST".to_string(),
                address: expected_dst20_addr,
                token_id,
            }))
        );
    }
}
