pub mod account;
pub mod balance;
pub mod common;
pub mod evmtx;
pub mod governance;
pub mod icxorderbook;
pub mod loans;
pub mod masternode;
pub mod oracles;
pub mod pool;
pub mod price;
pub mod token;
pub mod vault;

pub use ain_macros::ConsensusEncoding;
use bitcoin::{
    consensus::{Decodable, Encodable},
    io,
};

use self::{
    account::*, common::RawBytes, evmtx::*, governance::*, icxorderbook::*, loans::*,
    masternode::*, oracles::*, pool::*, token::*, vault::*,
};
use crate::custom_tx::CustomTxType;

pub type Token = String;
pub type Currency = String;
pub type Weightage = u8;

#[derive(Debug, PartialEq, Eq, Clone)]
pub enum DfTx {
    AccountToAccount(AccountToAccount),
    AccountToUtxos(AccountToUtxos),
    AnyAccountsToAccounts(AnyAccountsToAccounts),
    AppointOracle(AppointOracle),
    CloseVault(CloseVault),
    CompositeSwap(CompositeSwap),
    CreateCfp(CreateProposal),
    CreateMasternode(CreateMasternode),
    CreateVault(CreateVault),
    CreateVoc(CreateProposal),
    DepositToVault(DepositToVault),
    DestroyLoanScheme(DestroyLoanScheme),
    EvmTx(EvmTx),
    ICXClaimDFCHTLC(ICXClaimDFCHTLC),
    ICXCloseOffer(ICXCloseOffer),
    ICXCloseOrder(ICXCloseOrder),
    ICXCreateOrder(ICXCreateOrder),
    ICXMakeOffer(ICXMakeOffer),
    ICXSubmitDFCHTLC(ICXSubmitDFCHTLC),
    ICXSubmitEXTHTLC(ICXSubmitEXTHTLC),
    PaybackLoan(PaybackLoan),
    PaybackLoanV2(PaybackLoanV2),
    PlaceAuctionBid(PlaceAuctionBid),
    PoolAddLiquidity(PoolAddLiquidity),
    CreatePoolPair(CreatePoolPair),
    PoolRemoveLiquidity(PoolRemoveLiquidity),
    PoolSwap(PoolSwap),
    PoolUpdatePair(PoolUpdatePair),
    RemoveOracle(RemoveOracle),
    ResignMasternode(ResignMasternode),
    SetCollateralToken(SetCollateralToken),
    SetDefaultLoanScheme(SetDefaultLoanScheme),
    SetFutureSwap(SetFutureSwap),
    SetGovernance(SetGovernance),
    SetGovernanceHeight(SetGovernanceHeight),
    SetLoanScheme(SetLoanScheme),
    SetLoanToken(SetLoanToken),
    SetOracleData(SetOracleData),
    TakeLoan(TakeLoan),
    BurnToken(BurnToken),
    CreateToken(CreateToken),
    MintToken(MintToken),
    UpdateToken(UpdateToken),
    UpdateTokenAny(UpdateTokenAny),
    TransferDomain(TransferDomain),
    UpdateLoanToken(UpdateLoanToken),
    UpdateMasternode(UpdateMasternode),
    UpdateOracle(UpdateOracle),
    UpdateVault(UpdateVault),
    UtxosToAccount(UtxosToAccount),
    Vote(Vote),
    WithdrawFromVault(WithdrawFromVault),
    Reject,
    None,
}

impl DfTx {
    fn to_u8(&self) -> u8 {
        match self {
            DfTx::None => 0,
            DfTx::Reject => 1,
            DfTx::ICXCreateOrder(_) => b'1',
            DfTx::ICXMakeOffer(_) => b'2',
            DfTx::ICXSubmitDFCHTLC(_) => b'3',
            DfTx::ICXSubmitEXTHTLC(_) => b'4',
            DfTx::ICXClaimDFCHTLC(_) => b'5',
            DfTx::ICXCloseOrder(_) => b'6',
            DfTx::ICXCloseOffer(_) => b'7',
            DfTx::TransferDomain(_) => b'8',
            DfTx::EvmTx(_) => b'9',
            DfTx::AccountToAccount(_) => b'B',
            DfTx::CreateMasternode(_) => b'C',
            DfTx::DestroyLoanScheme(_) => b'D',
            DfTx::CreateVoc(_) => b'E',
            DfTx::BurnToken(_) => b'F',
            DfTx::SetGovernance(_) => b'G',
            DfTx::SetGovernanceHeight(_) => b'j',
            DfTx::PaybackLoan(_) => b'H',
            DfTx::PlaceAuctionBid(_) => b'I',
            DfTx::WithdrawFromVault(_) => b'J',
            DfTx::SetLoanScheme(_) => b'L',
            DfTx::MintToken(_) => b'M',
            DfTx::UpdateToken(_) => b'N',
            DfTx::Vote(_) => b'O',
            DfTx::SetFutureSwap(_) => b'Q',
            DfTx::ResignMasternode(_) => b'R',
            DfTx::DepositToVault(_) => b'S',
            DfTx::CreateToken(_) => b'T',
            DfTx::UtxosToAccount(_) => b'U',
            DfTx::CreateVault(_) => b'V',
            DfTx::TakeLoan(_) => b'X',
            DfTx::AnyAccountsToAccounts(_) => b'a',
            DfTx::AccountToUtxos(_) => b'b',
            DfTx::SetCollateralToken(_) => b'c',
            DfTx::SetDefaultLoanScheme(_) => b'd',
            DfTx::CloseVault(_) => b'e',
            DfTx::SetLoanToken(_) => b'g',
            DfTx::RemoveOracle(_) => b'h',
            DfTx::CompositeSwap(_) => b'i',
            DfTx::PaybackLoanV2(_) => b'k',
            DfTx::PoolAddLiquidity(_) => b'l',
            DfTx::UpdateMasternode(_) => b'm',
            DfTx::UpdateTokenAny(_) => b'n',
            DfTx::AppointOracle(_) => b'o',
            DfTx::CreatePoolPair(_) => b'p',
            DfTx::PoolRemoveLiquidity(_) => b'r',
            DfTx::PoolSwap(_) => b's',
            DfTx::UpdateOracle(_) => b't',
            DfTx::PoolUpdatePair(_) => b'u',
            DfTx::UpdateVault(_) => b'v',
            DfTx::UpdateLoanToken(_) => b'x',
            DfTx::SetOracleData(_) => b'y',
            DfTx::CreateCfp(_) => b'z',
        }
    }
}

const DFTX_MARKER: [u8; 4] = *b"DfTx";

impl Decodable for DfTx {
    fn consensus_decode<R: io::Read + ?Sized>(
        r: &mut R,
    ) -> Result<Self, bitcoin::consensus::encode::Error> {
        let signature = <[u8; 4]>::consensus_decode(r)?;
        if signature != DFTX_MARKER {
            return Err(bitcoin::consensus::encode::Error::ParseFailed(
                "Invalid marker",
            ));
        }

        let r#type = u8::consensus_decode(r)?;
        let message = match CustomTxType::from(r#type) {
            CustomTxType::AccountToAccount => {
                DfTx::AccountToAccount(AccountToAccount::consensus_decode(r)?)
            }
            CustomTxType::AccountToUtxos => {
                DfTx::AccountToUtxos(AccountToUtxos::consensus_decode(r)?)
            }
            CustomTxType::PoolAddLiquidity => {
                DfTx::PoolAddLiquidity(PoolAddLiquidity::consensus_decode(r)?)
            }
            CustomTxType::AnyAccountsToAccounts => {
                DfTx::AnyAccountsToAccounts(AnyAccountsToAccounts::consensus_decode(r)?)
            }
            CustomTxType::AppointOracle => DfTx::AppointOracle(AppointOracle::consensus_decode(r)?),
            CustomTxType::AuctionBid => {
                DfTx::PlaceAuctionBid(PlaceAuctionBid::consensus_decode(r)?)
            }
            CustomTxType::BurnToken => DfTx::BurnToken(BurnToken::consensus_decode(r)?),
            CustomTxType::CloseVault => DfTx::CloseVault(CloseVault::consensus_decode(r)?),
            CustomTxType::CreateCfp => DfTx::CreateCfp(CreateProposal::consensus_decode(r)?),
            CustomTxType::CreateMasternode => {
                DfTx::CreateMasternode(CreateMasternode::consensus_decode(r)?)
            }
            CustomTxType::CreatePoolPair => {
                DfTx::CreatePoolPair(CreatePoolPair::consensus_decode(r)?)
            }
            CustomTxType::CreateToken => DfTx::CreateToken(CreateToken::consensus_decode(r)?),
            CustomTxType::CreateVoc => DfTx::CreateVoc(CreateProposal::consensus_decode(r)?),
            CustomTxType::DefaultLoanScheme => {
                DfTx::SetDefaultLoanScheme(SetDefaultLoanScheme::consensus_decode(r)?)
            }
            CustomTxType::DepositToVault => {
                DfTx::DepositToVault(DepositToVault::consensus_decode(r)?)
            }
            CustomTxType::DestroyLoanScheme => {
                DfTx::DestroyLoanScheme(DestroyLoanScheme::consensus_decode(r)?)
            }
            CustomTxType::EvmTx => DfTx::EvmTx(EvmTx::consensus_decode(r)?),
            CustomTxType::ICXClaimDFCHTLC => {
                DfTx::ICXClaimDFCHTLC(ICXClaimDFCHTLC::consensus_decode(r)?)
            }
            CustomTxType::ICXCloseOffer => DfTx::ICXCloseOffer(ICXCloseOffer::consensus_decode(r)?),
            CustomTxType::ICXCloseOrder => DfTx::ICXCloseOrder(ICXCloseOrder::consensus_decode(r)?),
            CustomTxType::ICXCreateOrder => {
                DfTx::ICXCreateOrder(ICXCreateOrder::consensus_decode(r)?)
            }
            CustomTxType::ICXMakeOffer => DfTx::ICXMakeOffer(ICXMakeOffer::consensus_decode(r)?),
            CustomTxType::ICXSubmitDFCHTLC => {
                DfTx::ICXSubmitDFCHTLC(ICXSubmitDFCHTLC::consensus_decode(r)?)
            }
            CustomTxType::ICXSubmitEXTHTLC => {
                DfTx::ICXSubmitEXTHTLC(ICXSubmitEXTHTLC::consensus_decode(r)?)
            }
            CustomTxType::LoanScheme => DfTx::SetLoanScheme(SetLoanScheme::consensus_decode(r)?),
            CustomTxType::MintToken => DfTx::MintToken(MintToken::consensus_decode(r)?),
            CustomTxType::PaybackLoan => DfTx::PaybackLoan(PaybackLoan::consensus_decode(r)?),
            CustomTxType::PaybackLoanV2 => DfTx::PaybackLoanV2(PaybackLoanV2::consensus_decode(r)?),
            CustomTxType::PoolSwap => DfTx::PoolSwap(PoolSwap::consensus_decode(r)?),
            CustomTxType::PoolSwapV2 => DfTx::CompositeSwap(CompositeSwap::consensus_decode(r)?),
            CustomTxType::Reject => DfTx::AccountToUtxos(AccountToUtxos::consensus_decode(r)?),
            CustomTxType::RemoveOracle => DfTx::RemoveOracle(RemoveOracle::consensus_decode(r)?),
            CustomTxType::RemovePoolLiquidity => {
                DfTx::PoolRemoveLiquidity(PoolRemoveLiquidity::consensus_decode(r)?)
            }
            CustomTxType::ResignMasternode => {
                DfTx::ResignMasternode(ResignMasternode::consensus_decode(r)?)
            }
            CustomTxType::SetGovVariable => {
                DfTx::SetGovernance(SetGovernance::consensus_decode(r)?)
            }
            CustomTxType::SetGovVariableHeight => {
                DfTx::SetGovernanceHeight(SetGovernanceHeight::consensus_decode(r)?)
            }
            CustomTxType::SetLoanCollateralToken => {
                DfTx::SetCollateralToken(SetCollateralToken::consensus_decode(r)?)
            }
            CustomTxType::SetLoanToken => DfTx::SetLoanToken(SetLoanToken::consensus_decode(r)?),
            CustomTxType::SetOracleData => DfTx::SetOracleData(SetOracleData::consensus_decode(r)?),
            CustomTxType::TakeLoan => DfTx::TakeLoan(TakeLoan::consensus_decode(r)?),
            CustomTxType::TransferDomain => {
                DfTx::TransferDomain(TransferDomain::consensus_decode(r)?)
            }
            CustomTxType::UpdateLoanToken => {
                DfTx::UpdateLoanToken(UpdateLoanToken::consensus_decode(r)?)
            }
            CustomTxType::UpdateMasternode => {
                DfTx::UpdateMasternode(UpdateMasternode::consensus_decode(r)?)
            }
            CustomTxType::UpdateOracleAppoint => {
                DfTx::UpdateOracle(UpdateOracle::consensus_decode(r)?)
            }
            CustomTxType::UpdatePoolPair => {
                DfTx::PoolUpdatePair(PoolUpdatePair::consensus_decode(r)?)
            }
            CustomTxType::UpdateToken => DfTx::UpdateToken(UpdateToken::consensus_decode(r)?),
            CustomTxType::UpdateTokenAny => {
                DfTx::UpdateTokenAny(UpdateTokenAny::consensus_decode(r)?)
            }
            CustomTxType::UpdateVault => DfTx::UpdateVault(UpdateVault::consensus_decode(r)?),
            CustomTxType::UtxosToAccount => {
                DfTx::UtxosToAccount(UtxosToAccount::consensus_decode(r)?)
            }
            CustomTxType::CreateVault => DfTx::CreateVault(CreateVault::consensus_decode(r)?),
            CustomTxType::Vote => DfTx::Vote(Vote::consensus_decode(r)?),
            CustomTxType::WithdrawFromVault => {
                DfTx::WithdrawFromVault(WithdrawFromVault::consensus_decode(r)?)
            }
            _ => DfTx::None,
        };

        Ok(message)
    }
}

impl Encodable for DfTx {
    fn consensus_encode<W: io::Write + ?Sized>(&self, w: &mut W) -> Result<usize, io::Error> {
        let mut len = DFTX_MARKER.consensus_encode(w)?;

        let r#type = self.to_u8();
        len += r#type.consensus_encode(w)?;
        len += match self {
            DfTx::AccountToAccount(data) => data.consensus_encode(w),
            DfTx::AccountToUtxos(data) => data.consensus_encode(w),
            DfTx::PoolAddLiquidity(data) => data.consensus_encode(w),
            DfTx::AnyAccountsToAccounts(data) => data.consensus_encode(w),
            DfTx::AppointOracle(data) => data.consensus_encode(w),
            DfTx::PlaceAuctionBid(data) => data.consensus_encode(w),
            DfTx::BurnToken(data) => data.consensus_encode(w),
            DfTx::CloseVault(data) => data.consensus_encode(w),
            DfTx::CreateMasternode(data) => data.consensus_encode(w),
            DfTx::CreatePoolPair(data) => data.consensus_encode(w),
            DfTx::CreateCfp(data) => data.consensus_encode(w),
            DfTx::CreateToken(data) => data.consensus_encode(w),
            DfTx::CreateVoc(data) => data.consensus_encode(w),
            DfTx::SetDefaultLoanScheme(data) => data.consensus_encode(w),
            DfTx::DepositToVault(data) => data.consensus_encode(w),
            DfTx::DestroyLoanScheme(data) => data.consensus_encode(w),
            DfTx::EvmTx(data) => data.consensus_encode(w),
            DfTx::ICXClaimDFCHTLC(data) => data.consensus_encode(w),
            DfTx::ICXCloseOffer(data) => data.consensus_encode(w),
            DfTx::ICXCloseOrder(data) => data.consensus_encode(w),
            DfTx::ICXCreateOrder(data) => data.consensus_encode(w),
            DfTx::ICXMakeOffer(data) => data.consensus_encode(w),
            DfTx::ICXSubmitDFCHTLC(data) => data.consensus_encode(w),
            DfTx::ICXSubmitEXTHTLC(data) => data.consensus_encode(w),
            DfTx::SetLoanScheme(data) => data.consensus_encode(w),
            DfTx::MintToken(data) => data.consensus_encode(w),
            DfTx::PaybackLoan(data) => data.consensus_encode(w),
            DfTx::PaybackLoanV2(data) => data.consensus_encode(w),
            DfTx::PoolSwap(data) => data.consensus_encode(w),
            DfTx::CompositeSwap(data) => data.consensus_encode(w),
            DfTx::RemoveOracle(data) => data.consensus_encode(w),
            DfTx::PoolRemoveLiquidity(data) => data.consensus_encode(w),
            DfTx::ResignMasternode(data) => data.consensus_encode(w),
            DfTx::SetGovernance(data) => data.consensus_encode(w),
            DfTx::SetGovernanceHeight(data) => data.consensus_encode(w),
            DfTx::SetCollateralToken(data) => data.consensus_encode(w),
            DfTx::SetLoanToken(data) => data.consensus_encode(w),
            DfTx::SetOracleData(data) => data.consensus_encode(w),
            DfTx::TakeLoan(data) => data.consensus_encode(w),
            DfTx::TransferDomain(data) => data.consensus_encode(w),
            DfTx::UpdateLoanToken(data) => data.consensus_encode(w),
            DfTx::UpdateMasternode(data) => data.consensus_encode(w),
            DfTx::UpdateOracle(data) => data.consensus_encode(w),
            DfTx::PoolUpdatePair(data) => data.consensus_encode(w),
            DfTx::UpdateToken(data) => data.consensus_encode(w),
            DfTx::UpdateTokenAny(data) => data.consensus_encode(w),
            DfTx::UpdateVault(data) => data.consensus_encode(w),
            DfTx::UtxosToAccount(data) => data.consensus_encode(w),
            DfTx::CreateVault(data) => data.consensus_encode(w),
            DfTx::SetFutureSwap(data) => data.consensus_encode(w),
            DfTx::Vote(data) => data.consensus_encode(w),
            DfTx::WithdrawFromVault(data) => data.consensus_encode(w),
            DfTx::Reject | DfTx::None => Ok(0),
        }?;
        Ok(len)
    }
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq)]
pub struct Stack {
    pub dftx: DfTx,
    rest: RawBytes,
}

#[cfg(test)]
mod tests {
    use bitcoin::{hashes::Hash, PubkeyHash, ScriptBuf, Txid};

    use super::{
        balance::{ScriptBalances, TokenBalanceUInt32, TokenBalanceVarInt},
        common::{CompactVec, Maybe, VarInt as DftxVarInt},
        price::{CurrencyPair, TokenAmount, TokenPrice},
        *,
    };

    fn dummy_script(b: u8) -> ScriptBuf {
        ScriptBuf::from_bytes(vec![0x51, b])
    }

    fn dummy_txid(b: u8) -> Txid {
        Txid::from_byte_array([b; 32])
    }

    fn dummy_pkh(b: u8) -> PubkeyHash {
        PubkeyHash::from_byte_array([b; 20])
    }

    fn dummy_script_balances() -> ScriptBalances {
        ScriptBalances {
            script: dummy_script(1),
            balances: CompactVec::from(vec![TokenBalanceUInt32 {
                token: 0,
                amount: 100,
            }]),
        }
    }

    fn dummy_pool_swap() -> PoolSwap {
        // MaxPrice fields are private in pool.rs, so decode a valid PoolSwap fixture.
        let mut raw = Vec::new();
        dummy_script(1).consensus_encode(&mut raw).unwrap();
        DftxVarInt(0).consensus_encode(&mut raw).unwrap();
        100i64.consensus_encode(&mut raw).unwrap();
        dummy_script(2).consensus_encode(&mut raw).unwrap();
        DftxVarInt(1).consensus_encode(&mut raw).unwrap();
        10i64.consensus_encode(&mut raw).unwrap();
        5i64.consensus_encode(&mut raw).unwrap();
        PoolSwap::consensus_decode(&mut raw.as_slice()).unwrap()
    }

    fn roundtrip_dftx(tx: &DfTx, expected_tag: u8) {
        assert_eq!(tx.to_u8(), expected_tag);
        let mut buf = Vec::new();
        let written = tx.consensus_encode(&mut buf).unwrap();
        assert_eq!(written, buf.len());
        assert_eq!(&buf[0..4], &DFTX_MARKER);
        assert_eq!(buf[4], expected_tag);

        let decoded = DfTx::consensus_decode(&mut buf.as_slice()).unwrap();
        assert_eq!(&decoded, tx);
    }

    #[test]
    fn test_dftx_encode_decode_roundtrip_all_variants() {
        let tb_var = TokenBalanceVarInt {
            token: bitcoin::VarInt(1),
            amount: 500,
        };
        let cp = CurrencyPair {
            token: "DFI".into(),
            currency: "USD".into(),
        };
        let proposal = CreateProposal {
            r#type: 1,
            address: dummy_script(1),
            n_amount: 1000,
            n_cycles: 2,
            title: "title".into(),
            context: "ctx".into(),
            contexthash: "hash".into(),
            options: 0,
        };
        let create_token = CreateToken {
            symbol: "TOK".into(),
            name: "Token".into(),
            decimal: 8,
            limit: 0,
            flags: 3,
        };

        let cases: Vec<(DfTx, u8)> = vec![
            (
                DfTx::AccountToAccount(AccountToAccount {
                    from: dummy_script(1),
                    to: CompactVec::from(vec![dummy_script_balances()]),
                }),
                b'B',
            ),
            (
                DfTx::AccountToUtxos(AccountToUtxos {
                    from: dummy_script(1),
                    balances: CompactVec::from(vec![TokenBalanceUInt32 {
                        token: 0,
                        amount: 100,
                    }]),
                    minting_outputs_start: bitcoin::VarInt(2),
                }),
                b'b',
            ),
            (
                DfTx::AnyAccountsToAccounts(AnyAccountsToAccounts {
                    from: CompactVec::from(vec![dummy_script_balances()]),
                    to: CompactVec::from(vec![dummy_script_balances()]),
                }),
                b'a',
            ),
            (
                DfTx::AppointOracle(AppointOracle {
                    script: dummy_script(1),
                    weightage: 10,
                    price_feeds: CompactVec::from(vec![cp.clone()]),
                }),
                b'o',
            ),
            (
                DfTx::CloseVault(CloseVault {
                    vault_id: dummy_txid(1),
                    to: dummy_script(1),
                }),
                b'e',
            ),
            (
                DfTx::CompositeSwap(CompositeSwap {
                    pool_swap: dummy_pool_swap(),
                    pools: CompactVec::from(vec![PoolId { id: DftxVarInt(3) }]),
                }),
                b'i',
            ),
            (DfTx::CreateCfp(proposal.clone()), b'z'),
            (
                DfTx::CreateMasternode(CreateMasternode {
                    operator_type: 1,
                    operator_pub_key_hash: dummy_pkh(1),
                    timelock: Maybe(Some(260)),
                }),
                b'C',
            ),
            (
                DfTx::CreateVault(CreateVault {
                    owner_address: dummy_script(1),
                    scheme_id: "MIN150".into(),
                }),
                b'V',
            ),
            (DfTx::CreateVoc(proposal), b'E'),
            (
                DfTx::DepositToVault(DepositToVault {
                    vault_id: dummy_txid(2),
                    from: dummy_script(1),
                    token_amount: tb_var.clone(),
                }),
                b'S',
            ),
            (
                DfTx::DestroyLoanScheme(DestroyLoanScheme {
                    identifier: "MIN150".into(),
                    height: 100,
                }),
                b'D',
            ),
            (DfTx::EvmTx(EvmTx { raw: vec![1, 2, 3] }), b'9'),
            (
                DfTx::ICXClaimDFCHTLC(ICXClaimDFCHTLC {
                    dfc_htlc_tx: dummy_txid(3),
                    seed: vec![9, 8],
                }),
                b'5',
            ),
            (
                DfTx::ICXCloseOffer(ICXCloseOffer {
                    offer_tx: dummy_txid(4),
                }),
                b'7',
            ),
            (
                DfTx::ICXCloseOrder(ICXCloseOrder {
                    order_tx: dummy_txid(5),
                }),
                b'6',
            ),
            (
                DfTx::ICXCreateOrder(ICXCreateOrder {
                    order_type: 1,
                    token_id: DftxVarInt(0),
                    owner_address: dummy_script(1),
                    receive_pubkey: Maybe(Some(CompactVec::from(vec![1, 2, 3]))),
                    amount_from: 100,
                    amount_to_fill: 100,
                    order_price: 50,
                    expiry: 10,
                }),
                b'1',
            ),
            (
                DfTx::ICXMakeOffer(ICXMakeOffer {
                    order_tx: dummy_txid(6),
                    amount: 50,
                    owner_address: dummy_script(1),
                    receive_pubkey: Maybe(Some(CompactVec::from(vec![4, 5]))),
                    expiry: 10,
                    taker_fee: 1,
                }),
                b'2',
            ),
            (
                DfTx::ICXSubmitDFCHTLC(ICXSubmitDFCHTLC {
                    offer_tx: dummy_txid(7),
                    amount: 50,
                    hash: dummy_txid(8),
                    timeout: 20,
                }),
                b'3',
            ),
            (
                DfTx::ICXSubmitEXTHTLC(ICXSubmitEXTHTLC {
                    offer_tx: dummy_txid(9),
                    amount: 50,
                    hash: dummy_txid(10),
                    htlc_script_address: "bc1qtest".into(),
                    owner_pubkey: CompactVec::from(vec![1, 2, 3]),
                    timeout: 20,
                }),
                b'4',
            ),
            (
                DfTx::PaybackLoan(PaybackLoan {
                    vault_id: dummy_txid(11),
                    from: dummy_script(1),
                    token_amounts: CompactVec::from(vec![TokenBalanceUInt32 {
                        token: 1,
                        amount: 50,
                    }]),
                }),
                b'H',
            ),
            (
                DfTx::PaybackLoanV2(PaybackLoanV2 {
                    vault_id: dummy_txid(12),
                    from: dummy_script(1),
                    loans: CompactVec::from(vec![TokenPayback {
                        d_token: bitcoin::VarInt(1),
                        amounts: CompactVec::from(vec![TokenBalanceUInt32 {
                            token: 1,
                            amount: 50,
                        }]),
                    }]),
                }),
                b'k',
            ),
            (
                DfTx::PlaceAuctionBid(PlaceAuctionBid {
                    vault_id: dummy_txid(13),
                    index: 0,
                    from: dummy_script(1),
                    token_amount: tb_var.clone(),
                }),
                b'I',
            ),
            (
                DfTx::PoolAddLiquidity(PoolAddLiquidity {
                    from: CompactVec::from(vec![dummy_script_balances()]),
                    share_address: dummy_script(2),
                }),
                b'l',
            ),
            (
                DfTx::CreatePoolPair(CreatePoolPair {
                    token_a: DftxVarInt(0),
                    token_b: DftxVarInt(1),
                    commission: 1000,
                    owner_address: dummy_script(1),
                    status: 1,
                    pair_symbol: "DFI-BTC".into(),
                    custom_rewards: Maybe(None),
                }),
                b'p',
            ),
            (
                DfTx::PoolRemoveLiquidity(PoolRemoveLiquidity {
                    script: dummy_script(1),
                    amount: tb_var.clone(),
                }),
                b'r',
            ),
            (DfTx::PoolSwap(dummy_pool_swap()), b's'),
            (
                DfTx::PoolUpdatePair(PoolUpdatePair {
                    pool_id: 1,
                    status: 1,
                    commission: 500,
                    owner_address: dummy_script(1),
                    custom_rewards: Maybe(None),
                }),
                b'u',
            ),
            (
                DfTx::RemoveOracle(RemoveOracle {
                    oracle_id: dummy_txid(14),
                }),
                b'h',
            ),
            (
                DfTx::ResignMasternode(ResignMasternode {
                    node_id: dummy_txid(15),
                }),
                b'R',
            ),
            (
                DfTx::SetCollateralToken(SetCollateralToken {
                    token: bitcoin::VarInt(0),
                    factor: 100_000_000,
                    currency_pair: cp.clone(),
                    activate_after_block: 100,
                }),
                b'c',
            ),
            (
                DfTx::SetDefaultLoanScheme(SetDefaultLoanScheme {
                    identifier: "MIN150".into(),
                }),
                b'd',
            ),
            (
                DfTx::SetGovernance(SetGovernance {
                    governance_vars: vec![GovernanceVar::LpDailyReward(LpDailyReward {
                        key: "LP_DAILY_DFI_REWARD".into(),
                        value: 1000,
                    })],
                }),
                b'G',
            ),
            (
                DfTx::SetGovernanceHeight(SetGovernanceHeight {
                    var: GovernanceVar::LpDailyReward(LpDailyReward {
                        key: "LP_DAILY_DFI_REWARD".into(),
                        value: 1000,
                    }),
                    activation_height: 500,
                }),
                b'j',
            ),
            (
                DfTx::SetLoanScheme(SetLoanScheme {
                    ratio: 150,
                    rate: 500_000_000,
                    identifier: "MIN150".into(),
                    update: 0,
                }),
                b'L',
            ),
            (
                DfTx::SetLoanToken(SetLoanToken {
                    symbol: "DUSD".into(),
                    name: "Decentralized USD".into(),
                    currency_pair: cp.clone(),
                    mintable: true,
                    interest: 100,
                }),
                b'g',
            ),
            (
                DfTx::SetOracleData(SetOracleData {
                    oracle_id: dummy_txid(16),
                    timestamp: 1_700_000_000,
                    token_prices: CompactVec::from(vec![TokenPrice {
                        token: "DFI".into(),
                        prices: CompactVec::from(vec![TokenAmount {
                            currency: "USD".into(),
                            amount: 100_000_000,
                        }]),
                    }]),
                }),
                b'y',
            ),
            (
                DfTx::TakeLoan(TakeLoan {
                    vault_id: dummy_txid(17),
                    to: dummy_script(1),
                    token_amounts: CompactVec::from(vec![TokenBalanceUInt32 {
                        token: 1,
                        amount: 50,
                    }]),
                }),
                b'X',
            ),
            (
                DfTx::BurnToken(BurnToken {
                    amounts: CompactVec::from(vec![TokenBalanceUInt32 {
                        token: 1,
                        amount: 10,
                    }]),
                    from: dummy_script(1),
                    burn_type: 0,
                    variant_context: VariantScript {
                        r#type: 0,
                        context: dummy_script(2),
                    },
                }),
                b'F',
            ),
            (DfTx::CreateToken(create_token.clone()), b'T'),
            (
                DfTx::MintToken(MintToken {
                    balances: CompactVec::from(vec![TokenBalanceUInt32 {
                        token: 1,
                        amount: 100,
                    }]),
                    to: Maybe(Some(dummy_script(1))),
                }),
                b'M',
            ),
            (
                DfTx::UpdateToken(UpdateToken {
                    creation_tx: dummy_txid(18),
                    is_dat: true,
                }),
                b'N',
            ),
            (
                DfTx::UpdateTokenAny(UpdateTokenAny {
                    creation_tx: dummy_txid(19),
                    token: create_token,
                }),
                b'n',
            ),
            (
                DfTx::TransferDomain(TransferDomain {
                    items: CompactVec::from(vec![TransferDomainPair {
                        src: TransferDomainItem {
                            address: dummy_script(1),
                            amount: tb_var.clone(),
                            domain: 2,
                            data: vec![],
                        },
                        dst: TransferDomainItem {
                            address: dummy_script(2),
                            amount: tb_var.clone(),
                            domain: 3,
                            data: vec![0xAA],
                        },
                    }]),
                }),
                b'8',
            ),
            (
                DfTx::UpdateLoanToken(UpdateLoanToken {
                    symbol: "DUSD".into(),
                    name: "Decentralized USD".into(),
                    currency_pair: cp.clone(),
                    mintable: true,
                    interest: 200,
                    token_tx: dummy_txid(20),
                }),
                b'x',
            ),
            (
                DfTx::UpdateMasternode(UpdateMasternode {
                    node_id: dummy_txid(21),
                    updates: CompactVec::from(vec![UpdateMasternodeData {
                        r#type: 1,
                        address: UpdateMasternodeAddress {
                            r#type: 1,
                            address_pub_key_hash: Some(dummy_pkh(2)),
                        },
                    }]),
                }),
                b'm',
            ),
            (
                DfTx::UpdateOracle(UpdateOracle {
                    oracle_id: dummy_txid(22),
                    script: dummy_script(1),
                    weightage: 20,
                    price_feeds: CompactVec::from(vec![cp]),
                }),
                b't',
            ),
            (
                DfTx::UpdateVault(UpdateVault {
                    vault_id: dummy_txid(23),
                    owner_address: dummy_script(1),
                    scheme_id: "MIN200".into(),
                }),
                b'v',
            ),
            (
                DfTx::UtxosToAccount(UtxosToAccount {
                    to: CompactVec::from(vec![dummy_script_balances()]),
                }),
                b'U',
            ),
            (
                DfTx::Vote(Vote {
                    proposal_id: dummy_txid(24),
                    masternode_id: dummy_txid(25),
                    vote_decision: 1,
                }),
                b'O',
            ),
            (
                DfTx::WithdrawFromVault(WithdrawFromVault {
                    vault_id: dummy_txid(26),
                    to: dummy_script(1),
                    token_amount: tb_var,
                }),
                b'J',
            ),
        ];

        for (tx, tag) in &cases {
            roundtrip_dftx(tx, *tag);
        }
    }

    #[test]
    fn test_dftx_special_variants_and_malformed_payloads() {
        // SetFutureSwap encodes with tag b'Q' (decoder falls into `_ => DfTx::None`)
        let future_swap = DfTx::SetFutureSwap(SetFutureSwap {
            owner: dummy_script(1),
            source: TokenBalanceVarInt {
                token: bitcoin::VarInt(1),
                amount: 10,
            },
            destination: 0,
            withdraw: false,
        });
        assert_eq!(future_swap.to_u8(), b'Q');
        let mut fs_buf = Vec::new();
        future_swap.consensus_encode(&mut fs_buf).unwrap();
        assert_eq!(&fs_buf[0..4], &DFTX_MARKER);
        assert_eq!(fs_buf[4], b'Q');
        assert_eq!(
            DfTx::consensus_decode(&mut fs_buf.as_slice()).unwrap(),
            DfTx::None
        );

        // DfTx::None encodes marker + 0 and decodes to DfTx::None
        assert_eq!(DfTx::None.to_u8(), 0);
        let mut none_buf = Vec::new();
        assert_eq!(DfTx::None.consensus_encode(&mut none_buf).unwrap(), 5);
        assert_eq!(none_buf, b"DfTx\x00");
        assert_eq!(
            DfTx::consensus_decode(&mut none_buf.as_slice()).unwrap(),
            DfTx::None
        );

        // DfTx::Reject encodes marker + 1
        assert_eq!(DfTx::Reject.to_u8(), 1);
        let mut rej_buf = Vec::new();
        assert_eq!(DfTx::Reject.consensus_encode(&mut rej_buf).unwrap(), 5);
        assert_eq!(rej_buf, b"DfTx\x01");
        // CustomTxType::Reject decodes an AccountToUtxos payload
        let atu = AccountToUtxos {
            from: dummy_script(1),
            balances: CompactVec::from(vec![]),
            minting_outputs_start: bitcoin::VarInt(0),
        };
        atu.consensus_encode(&mut rej_buf).unwrap();
        assert_eq!(
            DfTx::consensus_decode(&mut rej_buf.as_slice()).unwrap(),
            DfTx::AccountToUtxos(atu)
        );

        // Invalid marker is rejected
        let bad_marker = b"XXXX\x00";
        let err = DfTx::consensus_decode(&mut bad_marker.as_slice()).unwrap_err();
        assert!(matches!(
            err,
            bitcoin::consensus::encode::Error::ParseFailed("Invalid marker")
        ));

        // Truncated marker & missing type byte are rejected
        assert!(DfTx::consensus_decode(&mut b"DfT".as_slice()).is_err());
        assert!(DfTx::consensus_decode(&mut b"DfTx".as_slice()).is_err());
        // Truncated payload for known type is rejected
        assert!(DfTx::consensus_decode(&mut b"DfTx9".as_slice()).is_err());

        // Stack roundtrip
        let stack = Stack {
            dftx: DfTx::EvmTx(EvmTx {
                raw: vec![0xAB, 0xCD],
            }),
            rest: RawBytes(vec![0x01, 0x02]),
        };
        let mut sbuf = Vec::new();
        stack.consensus_encode(&mut sbuf).unwrap();
        let decoded_stack = Stack::consensus_decode(&mut sbuf.as_slice()).unwrap();
        assert_eq!(decoded_stack, stack);
    }
}
