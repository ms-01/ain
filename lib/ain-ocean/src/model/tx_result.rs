use ain_dftx::custom_tx::CustomTxType;
use serde::{Deserialize, Serialize};

#[repr(C)]
#[derive(Debug, Serialize, Deserialize, Clone, Copy)]
pub struct PoolSwapResult {
    pub to_amount: i64,
    pub pool_id: u32,
}

#[derive(Serialize, Deserialize, Debug)]
pub enum TxResult {
    PoolSwap(PoolSwapResult),
    None,
}

impl TryFrom<(u8, usize)> for TxResult {
    type Error = crate::Error;

    fn try_from((tx_type, result_ptr): (u8, usize)) -> Result<Self, Self::Error> {
        let dftx = CustomTxType::from(tx_type);

        match dftx {
            CustomTxType::PoolSwap | CustomTxType::PoolSwapV2 => {
                if result_ptr == 0 {
                    return Err(crate::Error::Other {
                        msg: "TxResult pointer is null for PoolSwap transaction".to_string(),
                    });
                }
                let align = std::mem::align_of::<PoolSwapResult>();
                if result_ptr % align != 0 {
                    return Err(crate::Error::Other {
                        msg: format!(
                            "TxResult pointer {result_ptr:#x} is misaligned for PoolSwapResult (required alignment {align})"
                        ),
                    });
                }
                let ptr = result_ptr as *const PoolSwapResult;
                Ok(Self::PoolSwap(unsafe { *ptr }))
            }
            _ => Ok(Self::None),
        }
    }
}

#[cfg(test)]
mod tests {
    use ain_dftx::custom_tx::CustomTxType;

    use super::{PoolSwapResult, TxResult};

    #[test]
    fn test_try_from_rejects_null_pointer_for_pool_swap() {
        assert!(TxResult::try_from((CustomTxType::PoolSwap as u8, 0)).is_err());
        assert!(TxResult::try_from((CustomTxType::PoolSwapV2 as u8, 0)).is_err());
    }

    #[test]
    fn test_try_from_rejects_misaligned_pointer_for_pool_swap() {
        let align = std::mem::align_of::<PoolSwapResult>();
        assert!(align > 1);
        let buf = [0u64; 4];
        let misaligned_ptr = buf.as_ptr() as usize + 1;
        assert_ne!(misaligned_ptr % align, 0);

        assert!(TxResult::try_from((CustomTxType::PoolSwap as u8, misaligned_ptr)).is_err());
        assert!(TxResult::try_from((CustomTxType::PoolSwapV2 as u8, misaligned_ptr)).is_err());
    }

    #[test]
    fn test_try_from_accepts_valid_pool_swap_and_non_pool_swap_null() {
        let swap_res = PoolSwapResult {
            to_amount: 123_456,
            pool_id: 7,
        };
        let ptr = &swap_res as *const PoolSwapResult as usize;
        match TxResult::try_from((CustomTxType::PoolSwap as u8, ptr)).unwrap() {
            TxResult::PoolSwap(res) => {
                assert_eq!(res.to_amount, 123_456);
                assert_eq!(res.pool_id, 7);
            }
            TxResult::None => panic!("expected PoolSwap result"),
        }

        assert!(matches!(
            TxResult::try_from((CustomTxType::CreateMasternode as u8, 0)).unwrap(),
            TxResult::None
        ));
    }
}
