use ethereum_types::U256;
use serde::{Serialize, Serializer};

#[derive(Debug, Serialize, Deserialize, Clone)]
pub struct SyncInfo {
    pub starting_block: U256,
    pub current_block: U256,
    pub highest_block: U256,
}

/// Sync state
#[derive(Debug, Deserialize, Clone)]
pub enum SyncState {
    /// Only hashes
    Synced(bool),
    /// Full transactions
    Syncing(SyncInfo),
}

impl Serialize for SyncState {
    fn serialize<S>(&self, serializer: S) -> Result<S::Ok, S::Error>
    where
        S: Serializer,
    {
        match *self {
            SyncState::Synced(ref sync) => sync.serialize(serializer),
            SyncState::Syncing(ref sync_info) => sync_info.serialize(serializer),
        }
    }
}

pub(crate) fn compute_highest_block(
    current_block: U256,
    current_native: i64,
    highest_native: i64,
) -> U256 {
    let delta = highest_native.saturating_sub(current_native).max(0) as u64;
    current_block.saturating_add(U256::from(delta))
}

#[cfg(test)]
mod tests {
    use ethereum_types::U256;
    use serde_json::json;

    use super::{compute_highest_block, SyncInfo, SyncState};

    #[test]
    fn sync_state_serializes_synced_and_syncing_variants() {
        assert_eq!(serde_json::to_value(SyncState::Synced(false)).unwrap(), json!(false));
        assert_eq!(serde_json::to_value(SyncState::Synced(true)).unwrap(), json!(true));

        let info = SyncInfo {
            starting_block: U256::from(1),
            current_block: U256::from(50),
            highest_block: U256::from(100),
        };
        assert_eq!(
            serde_json::to_value(SyncState::Syncing(info)).unwrap(),
            json!({
                "starting_block": "0x1",
                "current_block": "0x32",
                "highest_block": "0x64"
            })
        );
    }

    #[test]
    fn compute_highest_block_normal_and_large_deltas() {
        assert_eq!(compute_highest_block(U256::from(100), 10, 25), U256::from(115));
        assert_eq!(compute_highest_block(U256::from(100), 10, 10), U256::from(100));

        let large_delta = i64::from(i32::MAX) + 100;
        assert_eq!(
            compute_highest_block(U256::from(10), 0, large_delta),
            U256::from(10) + U256::from(large_delta as u64)
        );
    }

    #[test]
    fn compute_highest_block_clamps_negative_deltas() {
        assert_eq!(compute_highest_block(U256::from(100), 50, 40), U256::from(100));
        assert_eq!(compute_highest_block(U256::from(100), 0, -1), U256::from(100));
        assert_eq!(compute_highest_block(U256::from(100), 50, -1), U256::from(100));
        assert_eq!(compute_highest_block(U256::from(100), -1, -1), U256::from(100));
    }

    #[test]
    fn compute_highest_block_saturates_on_bounds() {
        assert_eq!(compute_highest_block(U256::MAX - 5, 0, 100), U256::MAX);
        assert_eq!(
            compute_highest_block(U256::from(1), i64::MIN, i64::MAX),
            U256::from(1) + U256::from(i64::MAX as u64)
        );
        assert_eq!(
            compute_highest_block(U256::from(1), i64::MAX, i64::MIN),
            U256::from(1)
        );
    }
}
