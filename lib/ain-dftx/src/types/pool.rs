use std::fmt;

use ain_macros::ConsensusEncoding;
use bitcoin::{io, ScriptBuf};

use super::{
    balance::{ScriptBalances, TokenBalanceUInt32, TokenBalanceVarInt},
    common::{CompactVec, Maybe},
};
use crate::common::VarInt;

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct MaxPrice {
    integer: i64,
    fraction: i64,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct PoolSwap {
    pub from_script: ScriptBuf,
    pub from_token_id: VarInt,
    pub from_amount: i64,
    pub to_script: ScriptBuf,
    pub to_token_id: VarInt,
    pub max_price: MaxPrice,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct PoolId {
    pub id: VarInt,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct CompositeSwap {
    pub pool_swap: PoolSwap,
    pub pools: CompactVec<PoolId>,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct PoolAddLiquidity {
    pub from: CompactVec<ScriptBalances>,
    pub share_address: ScriptBuf,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct PoolRemoveLiquidity {
    pub script: ScriptBuf,
    pub amount: TokenBalanceVarInt,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct CreatePoolPair {
    pub token_a: VarInt,
    pub token_b: VarInt,
    pub commission: i64,
    pub owner_address: ScriptBuf,
    pub status: u8,
    pub pair_symbol: String,
    pub custom_rewards: Maybe<CompactVec<TokenBalanceUInt32>>,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct PoolUpdatePair {
    pub pool_id: u32,
    pub status: u8,
    pub commission: i64,
    pub owner_address: ScriptBuf,
    pub custom_rewards: Maybe<CompactVec<TokenBalanceUInt32>>,
}
impl fmt::Display for PoolId {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "PoolId: {:?}", self.id)
    }
}

#[cfg(test)]
mod tests {
    use bitcoin::consensus::{Decodable, Encodable};

    use super::*;

    #[test]
    fn test_pool_id_display_and_pool_swap_roundtrip() {
        let pool_id = PoolId { id: VarInt(42) };
        assert_eq!(format!("{pool_id}"), "PoolId: VarInt(42)");

        let swap = PoolSwap {
            from_script: ScriptBuf::from_bytes(vec![0x51]),
            from_token_id: VarInt(0),
            from_amount: 100_000_000,
            to_script: ScriptBuf::from_bytes(vec![0x52]),
            to_token_id: VarInt(1),
            max_price: MaxPrice {
                integer: 10,
                fraction: 500_000,
            },
        };
        let mut buf = Vec::new();
        swap.consensus_encode(&mut buf).unwrap();
        let decoded = PoolSwap::consensus_decode(&mut buf.as_slice()).unwrap();
        assert_eq!(decoded, swap);

        let composite = CompositeSwap {
            pool_swap: swap,
            pools: CompactVec::from(vec![pool_id]),
        };
        let mut cbuf = Vec::new();
        composite.consensus_encode(&mut cbuf).unwrap();
        let decoded_comp = CompositeSwap::consensus_decode(&mut cbuf.as_slice()).unwrap();
        assert_eq!(decoded_comp, composite);
    }
}
