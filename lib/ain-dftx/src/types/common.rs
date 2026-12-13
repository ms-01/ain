use std::slice::Iter;

use bitcoin::{
    consensus::{Decodable, Encodable},
    io::{self, ErrorKind},
};
use serde::Serialize;

#[derive(Debug, PartialEq, Eq, Clone)]
pub struct CompactVec<T>(Vec<T>);

impl<T: Encodable + std::fmt::Debug> Encodable for CompactVec<T> {
    fn consensus_encode<W: bitcoin::io::Write + ?Sized>(
        &self,
        w: &mut W,
    ) -> Result<usize, bitcoin::io::Error> {
        let mut len = VarInt(self.0.len() as u64).consensus_encode(w)?;
        for item in self.0.iter() {
            len += item.consensus_encode(w)?;
        }
        Ok(len)
    }
}

impl<T: Decodable + std::fmt::Debug> Decodable for CompactVec<T> {
    fn consensus_decode<R: bitcoin::io::Read + ?Sized>(
        r: &mut R,
    ) -> Result<Self, bitcoin::consensus::encode::Error> {
        let len = VarInt::consensus_decode(r)?.0;
        let mut ret = Vec::with_capacity(len as usize);
        for _ in 0..len {
            ret.push(Decodable::consensus_decode(r)?);
        }
        Ok(CompactVec(ret))
    }
}

impl<T> From<Vec<T>> for CompactVec<T> {
    fn from(v: Vec<T>) -> Self {
        Self(v)
    }
}

impl<T> AsRef<Vec<T>> for CompactVec<T> {
    fn as_ref(&self) -> &Vec<T> {
        &self.0
    }
}

#[derive(Debug, PartialEq, Eq, Clone)]
pub struct Maybe<T>(pub Option<T>);
impl<T: Encodable + std::fmt::Debug> Encodable for Maybe<T> {
    fn consensus_encode<W: bitcoin::io::Write + ?Sized>(
        &self,
        w: &mut W,
    ) -> Result<usize, bitcoin::io::Error> {
        match &self.0 {
            Some(v) => v.consensus_encode(w),
            None => Ok(0),
        }
    }
}

impl<T: Decodable + std::fmt::Debug> Decodable for Maybe<T> {
    fn consensus_decode<R: bitcoin::io::Read + ?Sized>(
        r: &mut R,
    ) -> Result<Self, bitcoin::consensus::encode::Error> {
        match T::consensus_decode(r) {
            Ok(v) => Ok(Self(Some(v))),
            Err(bitcoin::consensus::encode::Error::Io(e))
                if e.kind() == ErrorKind::UnexpectedEof =>
            {
                Ok(Self(None))
            }
            Err(e) => Err(e),
        }
    }
}

impl<T> From<Option<T>> for Maybe<T> {
    fn from(v: Option<T>) -> Self {
        Self(v)
    }
}

#[derive(Debug, PartialEq, Eq, Clone)]
pub struct RawBytes(pub Vec<u8>);

impl Encodable for RawBytes {
    fn consensus_encode<W: bitcoin::io::Write + ?Sized>(
        &self,
        writer: &mut W,
    ) -> Result<usize, bitcoin::io::Error> {
        writer.write(&self.0)
    }
}

impl Decodable for RawBytes {
    fn consensus_decode<R: bitcoin::io::Read + ?Sized>(
        reader: &mut R,
    ) -> Result<Self, bitcoin::consensus::encode::Error> {
        let mut buf = [0u8; 4096];
        let v = reader.read(&mut buf)?;
        Ok(Self(buf[..v].to_vec()))
    }
}

/// This `VarInt` struct is designed to encode/decode in-line with Bitcoin core VarInt implementation
///
/// ## Motivation
/// In the rust-bitcoin library, variable-length integers are implemented as CompactSize.
/// See [issue #1016](https://github.com/rust-bitcoin/rust-bitcoin/issues/1016)

#[derive(Debug, PartialEq, Eq, Clone, Serialize)]
pub struct VarInt(pub u64);

impl Encodable for VarInt {
    fn consensus_encode<W: io::Write + ?Sized>(&self, writer: &mut W) -> Result<usize, io::Error> {
        let mut n = self.0;
        let mut len = 0;
        let mut tmp = Vec::new();

        loop {
            let byte = ((n & 0x7F) | if len > 0 { 0x80 } else { 0x00 }) as u8;
            tmp.push(byte);
            len += 1;

            if n <= 0x7F {
                break;
            }
            n = (n >> 7) - 1;
        }

        for byte in tmp.iter().rev() {
            writer.write_all(&[*byte])?;
        }

        Ok(len)
    }
}

impl Decodable for VarInt {
    fn consensus_decode<R: io::Read + ?Sized>(
        reader: &mut R,
    ) -> Result<Self, bitcoin::consensus::encode::Error> {
        let mut n = 0u64;

        loop {
            let mut buf = [0u8; 1];
            reader.read_exact(&mut buf)?;
            let ch_data = buf[0];
            if n > (u64::MAX >> 7) {
                return Err(bitcoin::consensus::encode::Error::Io(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    "VarInt: size too large",
                )));
            }
            n = (n << 7) | (ch_data & 0x7F) as u64;
            if ch_data & 0x80 != 0 {
                if n == u64::MAX {
                    return Err(bitcoin::consensus::encode::Error::Io(io::Error::new(
                        io::ErrorKind::InvalidInput,
                        "VarInt: size too large",
                    )));
                }
                n += 1;
            } else {
                break;
            }
        }

        Ok(VarInt(n))
    }
}

impl<T> CompactVec<T> {
    pub fn iter(&self) -> Iter<'_, T> {
        self.0.iter()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    struct FailingReader;

    impl io::Read for FailingReader {
        fn read(&mut self, _buf: &mut [u8]) -> io::Result<usize> {
            Err(io::Error::new(io::ErrorKind::Other, "simulated read error"))
        }
    }

    #[test]
    fn test_compact_vec_helpers_and_roundtrip() {
        let cv = CompactVec::from(vec![1u32, 2, 3]);
        assert_eq!(cv.as_ref(), &vec![1u32, 2, 3]);
        assert_eq!(cv.iter().copied().collect::<Vec<_>>(), vec![1u32, 2, 3]);

        let mut buf = Vec::new();
        let written = cv.consensus_encode(&mut buf).unwrap();
        assert_eq!(written, buf.len());
        let decoded = CompactVec::<u32>::consensus_decode(&mut buf.as_slice()).unwrap();
        assert_eq!(decoded, cv);

        let empty = CompactVec::<u32>::from(vec![]);
        let mut empty_buf = Vec::new();
        empty.consensus_encode(&mut empty_buf).unwrap();
        let decoded_empty = CompactVec::<u32>::consensus_decode(&mut empty_buf.as_slice()).unwrap();
        assert_eq!(decoded_empty, empty);
    }

    #[test]
    fn test_maybe_some_none_and_non_eof_error() {
        let some_val = Maybe::from(Some(42u32));
        let mut buf = Vec::new();
        let written = some_val.consensus_encode(&mut buf).unwrap();
        assert_eq!(written, 4);
        assert_eq!(
            Maybe::<u32>::consensus_decode(&mut buf.as_slice()).unwrap(),
            some_val
        );

        let none_val = Maybe::<u32>::from(None);
        let mut empty_buf = Vec::new();
        assert_eq!(none_val.consensus_encode(&mut empty_buf).unwrap(), 0);
        assert!(empty_buf.is_empty());
        assert_eq!(
            Maybe::<u32>::consensus_decode(&mut empty_buf.as_slice()).unwrap(),
            none_val
        );

        let err = Maybe::<u32>::consensus_decode(&mut FailingReader).unwrap_err();
        assert!(matches!(err, bitcoin::consensus::encode::Error::Io(_)));
    }

    #[test]
    fn test_raw_bytes_roundtrip() {
        let raw = RawBytes(vec![0xDE, 0xAD, 0xBE, 0xEF]);
        let mut buf = Vec::new();
        let written = raw.consensus_encode(&mut buf).unwrap();
        assert_eq!(written, 4);
        let decoded = RawBytes::consensus_decode(&mut buf.as_slice()).unwrap();
        assert_eq!(decoded, raw);
    }

    #[test]
    fn test_varint_roundtrip_and_overflow_errors() {
        for value in [
            0u64,
            1,
            0x7F,
            0x80,
            0xFF,
            0x3FFF,
            0x4000,
            u32::MAX as u64,
            u64::MAX,
        ] {
            let v = VarInt(value);
            let mut buf = Vec::new();
            let written = v.consensus_encode(&mut buf).unwrap();
            assert_eq!(written, buf.len());
            let decoded = VarInt::consensus_decode(&mut buf.as_slice()).unwrap();
            assert_eq!(decoded, v, "roundtrip failed for {value}");
        }

        // Overflow when n > u64::MAX >> 7
        let too_large = [0xFFu8; 10];
        let err = VarInt::consensus_decode(&mut too_large.as_slice()).unwrap_err();
        assert!(matches!(err, bitcoin::consensus::encode::Error::Io(_)));

        // Overflow when n == u64::MAX and continuation bit is still set:
        // Encode u64::MAX and flip the last byte's continuation bit on.
        let mut max_buf = Vec::new();
        VarInt(u64::MAX).consensus_encode(&mut max_buf).unwrap();
        *max_buf.last_mut().unwrap() |= 0x80;
        let err = VarInt::consensus_decode(&mut max_buf.as_slice()).unwrap_err();
        assert!(matches!(err, bitcoin::consensus::encode::Error::Io(_)));

        // Truncated VarInt (EOF)
        let truncated = [0x80u8];
        assert!(VarInt::consensus_decode(&mut truncated.as_slice()).is_err());
    }
}
