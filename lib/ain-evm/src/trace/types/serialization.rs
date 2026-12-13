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

//! Provide serialization functions for various types and formats.

use ethereum_types::{H256, U256};
use serde::{
    ser::{Error, SerializeSeq},
    Serializer,
};

pub fn seq_h256_serialize<S>(data: &Option<Vec<H256>>, serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    if let Some(vec) = data {
        let mut seq = serializer.serialize_seq(Some(vec.len()))?;
        for hash in vec {
            seq.serialize_element(&format!("{:x}", hash))?;
        }
        seq.end()
    } else {
        let seq = serializer.serialize_seq(Some(0))?;
        seq.end()
    }
}

pub fn bytes_serialize<S>(bytes: &[u8], serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    serializer.serialize_str(hex::encode(bytes).as_str())
}

pub fn bytes_0x_serialize<S>(bytes: &[u8], serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    serializer.serialize_str(&format!("0x{}", hex::encode(bytes)))
}

pub fn option_bytes_0x_serialize<S>(
    bytes: &Option<Vec<u8>>,
    serializer: S,
) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    if let Some(bytes) = bytes.as_ref() {
        return serializer.serialize_str(&format!("0x{}", hex::encode(&bytes[..])));
    }
    Err(S::Error::custom("String serialize error."))
}

pub fn opcode_serialize<S>(opcode: &[u8], serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    let d = std::str::from_utf8(opcode)
        .map_err(|_| S::Error::custom("Opcode serialize error."))?
        .to_uppercase();
    serializer.serialize_str(&d)
}

pub fn string_serialize<S>(value: &[u8], serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    let d = std::str::from_utf8(value)
        .map_err(|_| S::Error::custom("String serialize error."))?
        .to_string();
    serializer.serialize_str(&d)
}

pub fn option_string_serialize<S>(value: &Option<Vec<u8>>, serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    if let Some(value) = value.as_ref() {
        let d = std::str::from_utf8(&value[..])
            .map_err(|_| S::Error::custom("String serialize error."))?
            .to_string();
        return serializer.serialize_str(&d);
    }
    Err(S::Error::custom("String serialize error."))
}

pub fn u256_serialize<S>(data: &U256, serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    let data = u64::try_from(*data).unwrap_or(u64::MAX);
    serializer.serialize_u64(data)
}

pub fn h256_serialize<S>(data: &H256, serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    serializer.serialize_str(&format!("{:x}", data))
}

pub fn h256_0x_serialize<S>(data: &H256, serializer: S) -> Result<S::Ok, S::Error>
where
    S: Serializer,
{
    serializer.serialize_str(&format!("0x{:x}", data))
}

#[cfg(test)]
mod tests {
    use serde::Serialize;

    use super::*;

    #[derive(Serialize)]
    struct SeqH256Wrap(#[serde(serialize_with = "seq_h256_serialize")] Option<Vec<H256>>);

    #[derive(Serialize)]
    struct BytesWrap(#[serde(serialize_with = "bytes_serialize")] Vec<u8>);

    #[derive(Serialize)]
    struct Bytes0xWrap(#[serde(serialize_with = "bytes_0x_serialize")] Vec<u8>);

    #[derive(Serialize)]
    struct OptBytes0xWrap(#[serde(serialize_with = "option_bytes_0x_serialize")] Option<Vec<u8>>);

    #[derive(Serialize)]
    struct OpcodeWrap(#[serde(serialize_with = "opcode_serialize")] Vec<u8>);

    #[derive(Serialize)]
    struct StringWrap(#[serde(serialize_with = "string_serialize")] Vec<u8>);

    #[derive(Serialize)]
    struct OptStringWrap(#[serde(serialize_with = "option_string_serialize")] Option<Vec<u8>>);

    #[derive(Serialize)]
    struct U256Wrap(#[serde(serialize_with = "u256_serialize")] U256);

    #[derive(Serialize)]
    struct H256Wrap(#[serde(serialize_with = "h256_serialize")] H256);

    #[derive(Serialize)]
    struct H2560xWrap(#[serde(serialize_with = "h256_0x_serialize")] H256);

    #[test]
    fn test_trace_serialization_helpers_success_and_error_paths() {
        let h = H256::from_low_u64_be(0xAB);
        assert_eq!(
            serde_json::to_string(&SeqH256Wrap(Some(vec![h]))).unwrap(),
            format!("[\"{:x}\"]", h)
        );
        assert_eq!(serde_json::to_string(&SeqH256Wrap(None)).unwrap(), "[]");

        assert_eq!(
            serde_json::to_string(&BytesWrap(vec![0xDE, 0xAD])).unwrap(),
            "\"dead\""
        );
        assert_eq!(
            serde_json::to_string(&Bytes0xWrap(vec![0xBE, 0xEF])).unwrap(),
            "\"0xbeef\""
        );

        assert_eq!(
            serde_json::to_string(&OptBytes0xWrap(Some(vec![0x01, 0x02]))).unwrap(),
            "\"0x0102\""
        );
        assert!(serde_json::to_string(&OptBytes0xWrap(None)).is_err());

        assert_eq!(
            serde_json::to_string(&OpcodeWrap(b"sstore".to_vec())).unwrap(),
            "\"SSTORE\""
        );
        assert!(serde_json::to_string(&OpcodeWrap(vec![0xFF, 0xFE])).is_err());

        assert_eq!(
            serde_json::to_string(&StringWrap(b"reverted".to_vec())).unwrap(),
            "\"reverted\""
        );
        assert!(serde_json::to_string(&StringWrap(vec![0xFF])).is_err());

        assert_eq!(
            serde_json::to_string(&OptStringWrap(Some(b"ok".to_vec()))).unwrap(),
            "\"ok\""
        );
        assert!(serde_json::to_string(&OptStringWrap(Some(vec![0xFF]))).is_err());
        assert!(serde_json::to_string(&OptStringWrap(None)).is_err());

        assert_eq!(
            serde_json::to_string(&U256Wrap(U256::from(1234u64))).unwrap(),
            "1234"
        );
        assert_eq!(
            serde_json::to_string(&U256Wrap(U256::MAX)).unwrap(),
            format!("{}", u64::MAX)
        );

        assert_eq!(
            serde_json::to_string(&H256Wrap(h)).unwrap(),
            format!("\"{:x}\"", h)
        );
        assert_eq!(
            serde_json::to_string(&H2560xWrap(h)).unwrap(),
            format!("\"0x{:x}\"", h)
        );
    }
}
