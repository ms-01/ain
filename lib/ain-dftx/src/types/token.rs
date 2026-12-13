use ain_macros::ConsensusEncoding;
use bitcoin::{
    consensus::{Decodable, Encodable, ReadExt},
    io, ScriptBuf, Txid,
};
use bitflags::bitflags;

use super::{balance::TokenBalanceUInt32, common::CompactVec};
use crate::common::Maybe;

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct MintToken {
    pub balances: CompactVec<TokenBalanceUInt32>,
    pub to: Maybe<ScriptBuf>,
}

bitflags! {
    #[derive(Debug, PartialEq, Eq, Clone)]
    struct TokenFlags: u8 {
        const NONE = 0;
        const MINTABLE = 0x01;
        const TRADEABLE = 0x02;
        const DAT = 0x04;
        const LPS = 0x08;       // Liquidity Pool Share
        const FINALIZED = 0x10; // locked forever
        const LOANTOKEN = 0x20; // token created for loan
        const DEFAULT = TokenFlags::MINTABLE.bits() | TokenFlags::TRADEABLE.bits();
    }
}

impl Default for TokenFlags {
    fn default() -> Self {
        Self::DEFAULT
    }
}

impl Encodable for TokenFlags {
    fn consensus_encode<W: io::Write + ?Sized>(&self, writer: &mut W) -> Result<usize, io::Error> {
        self.bits().consensus_encode(writer)
    }
}

impl Decodable for TokenFlags {
    fn consensus_decode<R: io::Read + ?Sized>(
        reader: &mut R,
    ) -> Result<Self, bitcoin::consensus::encode::Error> {
        let v = reader.read_u8()?;
        Ok(Self::from_bits_retain(v))
    }
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct CreateToken {
    pub symbol: String,
    pub name: String,
    pub decimal: u8,
    pub limit: i64,
    pub flags: u8,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct UpdateToken {
    pub creation_tx: Txid,
    pub is_dat: bool,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct UpdateTokenAny {
    pub creation_tx: Txid,
    pub token: CreateToken,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct VariantScript {
    pub r#type: u32,
    pub context: ScriptBuf,
}

#[derive(ConsensusEncoding, Debug, PartialEq, Eq, Clone)]
pub struct BurnToken {
    pub amounts: CompactVec<TokenBalanceUInt32>,
    pub from: ScriptBuf,
    pub burn_type: u8,
    pub variant_context: VariantScript,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_token_flags_default_and_encoding_roundtrip() {
        assert_eq!(
            TokenFlags::default(),
            TokenFlags::MINTABLE | TokenFlags::TRADEABLE
        );

        let flags_cases = [
            TokenFlags::NONE,
            TokenFlags::DEFAULT,
            TokenFlags::DAT | TokenFlags::LPS | TokenFlags::FINALIZED | TokenFlags::LOANTOKEN,
            TokenFlags::from_bits_retain(0xFF),
        ];

        for flags in flags_cases {
            let mut buf = Vec::new();
            let written = flags.consensus_encode(&mut buf).unwrap();
            assert_eq!(written, 1);
            assert_eq!(buf, vec![flags.bits()]);

            let decoded = TokenFlags::consensus_decode(&mut buf.as_slice()).unwrap();
            assert_eq!(decoded, flags);
        }

        // Empty buffer triggers EOF error
        assert!(TokenFlags::consensus_decode(&mut [].as_slice()).is_err());
    }
}
