use std::{cmp::min, num::NonZeroUsize, sync::Arc};

use anyhow::format_err;
use ethereum_types::{H160, H256, U256};
use log::debug;
use lru::LruCache;
use parking_lot::Mutex;

use crate::{
    log::LogIndex,
    storage::{
        traits::{BlockStorage, LogStorage},
        Storage,
    },
    transaction::cache::TransactionCache,
    EVMError, Result,
};

// The maximum number of topic criteria allowed, vm.LOG4 - vm.LOG0
pub const MAX_TOPICS: usize = 4;

// The maximum number of contract addresses allowed in a log filter
pub const MAX_FILTER_ADDRESSES: usize = 1_000;

// The maximum number of alternative topics allowed per topic position
pub const MAX_FILTER_TOPICS_PER_POSITION: usize = 1_000;

// The default LRU cache size
const FILTER_LRU_CACHE_DEFAULT_SIZE: usize = 5000;

// The maximum block range limit
const BLOCK_RANGE_LIMIT: U256 = U256([2000, 0, 0, 0]);

// The maximum number of logs returned in a single response
const RESPONSE_LOG_LIMIT: usize = 10_000;

#[derive(Clone, Debug)]
pub enum FilterResults {
    Logs(Vec<LogIndex>),
    Blocks(Vec<H256>),
    Transactions(Vec<H256>),
}

// Filter is a helper struct that holds meta information over the filter type. It
// represents a request to create a new filter, and the polling information.
#[derive(Clone, Debug)]
pub enum Filter {
    // Logs filter holds the filter criteria and the last block polled.
    Logs(LogsFilter),
    // Blocks filter holds the last block number polled.
    Blocks(U256),
    // Transactions filter holds the latest unix time of evm tx hashes polled.
    Transactions(Option<i64>),
}

// FilterCriteria encapsulates the arguments to the filter query, containing options
// for contract log filtering.
// Ref: https://github.com/ethereum/go-ethereum/blob/master/interfaces.go#L154-L172
#[derive(Clone, Debug, Default)]
pub struct FilterCriteria {
    // Used by eth_getLogs, return logs only from block with this hash
    pub block_hash: Option<H256>,
    // Start of the queried range, nil represents genesis block
    pub from_block: Option<U256>,
    // End of the range, nil represents latest block
    pub to_block: Option<U256>,
    // Restricts matches to events created by specific contracts
    pub addresses: Option<Vec<H160>>,
    // The topic list restricts matches to particular event topics. Each event has a list
    // of topics. Topics matches a prefix of that list. An empty element slice matches any
    // topic. Non-empty elements represent an alternative that matches any of the contained
    // topics. A log only matches if it has at least as many topics as the list has entries.
    // Examples:
    // {} or nil          matches any topic list
    // {{A}}              matches topic A in first position
    // {{}, {B}}          matches any topic in first position, B in second position
    // {{A}, {B}}         matches topic A in first position, B in second position
    // {{A, B}}, {C, D}}  matches topic (A OR B) in first position, (C OR D) in second position
    pub topics: Option<Vec<Vec<H256>>>,
}

impl FilterCriteria {
    /// Validates the number of contract addresses of the criteria (at most `MAX_FILTER_ADDRESSES`).
    pub fn verify_addresses(&self) -> Result<()> {
        if let Some(addresses) = &self.addresses {
            if addresses.len() > MAX_FILTER_ADDRESSES {
                return Err(FilterError::ExceedMaxAddresses.into());
            }
        }
        Ok(())
    }

    /// Validates the number of topic positions of the criteria (at most `MAX_TOPICS`)
    /// and the number of alternative topics per position (at most `MAX_FILTER_TOPICS_PER_POSITION`).
    ///
    /// This check is independent of the block range, so it can be used by the RPC
    /// surfaces that do not carry a block range (e.g. `eth_subscribe`).
    pub fn verify_topics(&self) -> Result<()> {
        if let Some(topics) = &self.topics {
            if topics.len() > MAX_TOPICS {
                return Err(FilterError::ExceedMaxTopics.into());
            }
            if topics
                .iter()
                .any(|topic| topic.len() > MAX_FILTER_TOPICS_PER_POSITION)
            {
                return Err(FilterError::ExceedMaxTopicsPerPosition.into());
            }
        }
        Ok(())
    }

    pub fn verify_criteria(&mut self, latest: U256) -> Result<()> {
        if self.block_hash.is_some() && (self.from_block.is_some() || self.to_block.is_some()) {
            return Err(FilterError::InvalidFilter.into());
        }
        self.verify_addresses()?;
        self.verify_topics()?;
        if self.block_hash.is_none() {
            let from_block = if let Some(from) = self.from_block {
                from
            } else {
                // Default to genesis block if input not specified
                U256::zero()
            };
            let to_block = if let Some(to) = self.to_block {
                to
            } else {
                // Default to latest block (inclusive of finality count) if input not specified
                latest
            };
            if from_block > to_block {
                return Err(FilterError::InvalidBlockRange.into());
            }
            if to_block - from_block > BLOCK_RANGE_LIMIT {
                return Err(FilterError::ExceedBlockRange.into());
            }
            self.from_block = Some(from_block);
            self.to_block = Some(to_block);
        }
        Ok(())
    }
}

#[derive(Clone, Debug)]
pub struct LogsFilter {
    pub criteria: FilterCriteria,
    // Last height that getFilterChanges was called at. We only need to store this since
    // logs are generated during block creation, so new logs will return all logs of the blocks
    // since the RPC was last called.
    pub last_block: Option<U256>,
}

pub enum FilterError {
    InvalidFilter,
    FilterNotFound,
    InvalidBlockRange,
    ExceedBlockRange,
    ExceedMaxAddresses,
    ExceedMaxTopics,
    ExceedMaxTopicsPerPosition,
    BlockNotFound,
}

impl From<FilterError> for EVMError {
    fn from(e: FilterError) -> Self {
        match e {
            FilterError::InvalidFilter => format_err!("invalid filter").into(),
            FilterError::FilterNotFound => format_err!("filter not found").into(),
            FilterError::InvalidBlockRange => {
                format_err!("fromBlock is greater than toBlock").into()
            }
            FilterError::ExceedBlockRange => format_err!("block range exceed max limit").into(),
            FilterError::ExceedMaxAddresses => format_err!("exceed max addresses").into(),
            FilterError::ExceedMaxTopics => format_err!("exceed max topics").into(),
            FilterError::ExceedMaxTopicsPerPosition => {
                format_err!("exceed max topics per position").into()
            }
            FilterError::BlockNotFound => format_err!("header not found").into(),
        }
    }
}

pub struct FilterSystem {
    id: usize,
    cache: LruCache<usize, Filter>,
}

impl FilterSystem {
    pub fn create_log_filter(&mut self, criteria: FilterCriteria) -> usize {
        self.id = self.id.wrapping_add(1);
        self.cache.put(
            self.id,
            Filter::Logs(LogsFilter {
                criteria,
                last_block: None,
            }),
        );
        self.id
    }

    pub fn create_block_filter(&mut self, block_number: U256) -> usize {
        self.id = self.id.wrapping_add(1);
        self.cache.put(self.id, Filter::Blocks(block_number));
        self.id
    }

    pub fn create_tx_filter(&mut self) -> usize {
        self.id = self.id.wrapping_add(1);
        self.cache.put(self.id, Filter::Transactions(None));
        self.id
    }

    pub fn get_filter(&mut self, filter_id: usize) -> Result<Filter> {
        if let Some(entry) = self.cache.get(&filter_id) {
            Ok(entry.clone())
        } else {
            Err(FilterError::FilterNotFound.into())
        }
    }

    pub fn delete_filter(&mut self, filter_id: usize) -> bool {
        self.cache.pop(&filter_id).is_some()
    }

    // Update last block information for logs and blocks filter
    pub fn update_filter_last_block(&mut self, filter_id: usize, last_block: U256) -> Result<()> {
        if let Some(entry) = self.cache.get_mut(&filter_id) {
            match entry {
                Filter::Logs(f) => f.last_block = Some(last_block),
                Filter::Blocks(f) => *f = last_block,
                Filter::Transactions(_) => return Err(FilterError::InvalidFilter.into()),
            };
            Ok(())
        } else {
            Err(FilterError::FilterNotFound.into())
        }
    }

    // Update last pending tx entry time for pending txs filter
    pub fn update_filter_last_tx_time(
        &mut self,
        filter_id: usize,
        last_entry_time: i64,
    ) -> Result<()> {
        if let Some(entry) = self.cache.get_mut(&filter_id) {
            match entry {
                Filter::Transactions(last_time) => {
                    *last_time = Some(last_entry_time);
                    Ok(())
                }
                _ => Err(FilterError::InvalidFilter.into()),
            }
        } else {
            Err(FilterError::FilterNotFound.into())
        }
    }
}

pub struct FilterService {
    storage: Arc<Storage>,
    tx_cache: Arc<TransactionCache>,
    system: Mutex<FilterSystem>,
}

// Filter system methods
impl FilterService {
    pub fn new(storage: Arc<Storage>, tx_cache: Arc<TransactionCache>) -> Self {
        Self {
            storage,
            tx_cache,
            system: Mutex::new(FilterSystem {
                id: 0,
                cache: LruCache::new(NonZeroUsize::new(FILTER_LRU_CACHE_DEFAULT_SIZE).unwrap()),
            }),
        }
    }

    pub fn create_log_filter(&self, criteria: FilterCriteria) -> usize {
        let mut system = self.system.lock();
        system.create_log_filter(criteria)
    }

    pub fn create_block_filter(&self) -> Result<usize> {
        let block_number = if let Some(block) = self.storage.get_latest_block()? {
            block.header.number
        } else {
            U256::zero()
        };
        let mut system = self.system.lock();
        let id = system.create_block_filter(block_number);
        Ok(id)
    }

    pub fn create_tx_filter(&self) -> usize {
        let mut system = self.system.lock();
        system.create_tx_filter()
    }

    pub fn delete_filter(&self, filter_id: usize) -> bool {
        let mut system = self.system.lock();
        system.delete_filter(filter_id)
    }
}

// Log filter methods
impl FilterService {
    /// Get logs from a specified block based on filter criteria.
    ///
    /// # Arguments
    ///
    /// * `criteria` - The log filter criteria
    /// * `block_number` - The block number of the block to get the transaction logs from.
    ///
    /// # Returns
    ///
    /// Returns a vector of transaction logs.
    ///
    pub fn filter_logs(
        criteria: &FilterCriteria,
        logs: std::collections::HashMap<ethereum_types::H160, Vec<LogIndex>>,
    ) -> Vec<LogIndex> {
        use std::collections::HashSet;

        // Filter by addresses using HashSet lookup for O(1) average matching.
        let logs: Vec<LogIndex> = match &criteria.addresses {
            None => logs.into_iter().flat_map(|(_, log)| log).collect(),
            Some(addresses) if addresses.is_empty() => return Vec::new(),
            Some(addresses) => {
                let address_set: HashSet<&H160> = addresses.iter().collect();
                logs.into_iter()
                    .filter(|(address, _)| address_set.contains(address))
                    .flat_map(|(_, log)| log)
                    .collect()
            }
        };

        // Filter by topics using per-position HashSet lookup for O(1) average matching.
        match &criteria.topics {
            None => logs,
            Some(topics) => {
                let topic_sets: Vec<Option<HashSet<&H256>>> = topics
                    .iter()
                    .map(|topic| {
                        if topic.is_empty() {
                            None
                        } else {
                            Some(topic.iter().collect())
                        }
                    })
                    .collect();
                logs.into_iter()
                    .filter(|log| {
                        // A log can only match if it provides at least as many topics as the
                        // filter has positions (wildcard positions included).
                        if log.topics.len() < topic_sets.len() {
                            return false;
                        }
                        topic_sets.iter().enumerate().all(|(idx, topic_set)| {
                            match topic_set {
                                // Any topic is accepted at this position.
                                None => true,
                                Some(set) => set.contains(&log.topics[idx]),
                            }
                        })
                    })
                    .collect()
            }
        }
    }

    pub fn get_block_logs(
        &self,
        criteria: &FilterCriteria,
        block_number: U256,
    ) -> Result<Vec<LogIndex>> {
        debug!("Getting logs for block {:#x?}", block_number);
        // Possible for blocks to contain no logs, default to empty map.
        let logs = self.storage.get_logs(&block_number)?.unwrap_or_default();
        Ok(Self::filter_logs(criteria, logs))
    }

    /// Get all transaction logs from a specified criteria.
    ///
    /// # Arguments
    ///
    /// * `criteria` - The log filter criteria
    ///
    /// # Returns
    ///
    /// Returns a vector of transaction logs.
    ///
    pub fn get_logs_from_filter(&self, criteria: &FilterCriteria) -> Result<Vec<LogIndex>> {
        if let Some(block_hash) = criteria.block_hash {
            let block_number = if let Some(block) = self.storage.get_block_by_hash(&block_hash)? {
                block.header.number
            } else {
                return Err(FilterError::BlockNotFound.into());
            };
            self.get_block_logs(criteria, block_number)
        } else {
            let Some(from_block) = criteria.from_block else {
                return Err(FilterError::InvalidFilter.into());
            };
            let Some(to_block) = criteria.to_block else {
                return Err(FilterError::InvalidFilter.into());
            };

            let mut logs = vec![];
            let mut curr = from_block;
            while curr <= to_block && logs.len() < RESPONSE_LOG_LIMIT {
                let mut block_logs = self.get_block_logs(criteria, curr)?;
                logs.append(&mut block_logs);
                curr += U256::one();
            }
            Ok(logs)
        }
    }

    /// Get all transaction logs from a logs filter entry.
    ///
    /// # Arguments
    ///
    /// * `entry` - The log filter entry.
    /// * `filter_change` - Flag to specify getting logs based on filter changes or criteria.
    /// * `curr_block` - The current latest block number.
    ///
    /// # Returns
    ///
    /// Returns a vector of transaction logs.
    ///
    pub fn get_logs_filter_from_entry(
        &self,
        entry: LogsFilter,
        filter_change: bool,
        curr_block: U256,
    ) -> Result<Vec<LogIndex>> {
        let mut criteria = entry.criteria.clone();
        if filter_change {
            if let Some(last_block) = entry.last_block {
                criteria.from_block = Some(last_block + U256::one());
            }
        }
        if let Some(to_block) = criteria.to_block {
            criteria.to_block = Some(min(curr_block, to_block));
        }
        self.get_logs_from_filter(&criteria)
    }
}

// Block and pending transactions filter methods
impl FilterService {
    /// Get all new block hashes within the target block range of a block filter entry.
    ///
    /// # Arguments
    ///
    /// * `last_block` - The last queried block number of the block filter.
    /// * `target_block` - The target block number of the block filter.
    ///
    /// # Returns
    ///
    /// Returns a vector of new block hash changes.
    ///
    pub fn get_blocks_filter_from_entry(
        &self,
        last_block: U256,
        target_block: U256,
    ) -> Result<Vec<H256>> {
        let mut out = vec![];
        let mut curr = last_block + U256::one();
        while curr <= target_block && out.len() < RESPONSE_LOG_LIMIT {
            let hash = if let Some(block) = self.storage.get_block_by_number(&curr)? {
                block.header.hash()
            } else {
                return Err(FilterError::BlockNotFound.into());
            };
            out.push(hash);
            curr += U256::one();
        }
        Ok(out)
    }

    /// Get all new pending transaction hashes of a pending txs filter entry.
    ///
    /// # Arguments
    ///
    /// * `last_entry_time` - The last queried pending tx time that entered the tx mempool.
    ///
    /// # Returns
    ///
    /// Returns a vector of pending transaction hash changes.
    ///
    pub fn get_pending_txs_filter_from_entry(
        &self,
        last_entry_time: Option<i64>,
    ) -> Result<(Vec<H256>, i64)> {
        let last_entry_time = last_entry_time.unwrap_or_default();
        let mut pool_txs = ain_cpp_imports::get_pool_transactions()
            .map_err(|_| format_err!("Error getting pooled transactions"))?;

        // Discard pending txs that are above last entry time
        let mut new_pool_txs = Vec::new();
        if let Some(index) = pool_txs
            .iter()
            .position(|pool_tx| pool_tx.entry_time > last_entry_time)
        {
            pool_txs.drain(..index);
            new_pool_txs = pool_txs;
        }

        // get new latest entry time
        let entry_time = if let Some(last_tx) = new_pool_txs.last() {
            last_tx.entry_time
        } else {
            0
        };

        let new_tx_hashes = new_pool_txs
            .iter()
            .flat_map(|pool_tx| {
                self.tx_cache
                    .try_get_or_create(pool_tx.data.as_str())
                    .map(|tx| tx.hash())
            })
            .collect();
        Ok((new_tx_hashes, entry_time))
    }
}

// Filter service methods
impl FilterService {
    /// Get the full transaction logs from the filter id.
    ///
    /// # Arguments
    ///
    /// * `filter_id` - The filter entry id.
    /// * `curr_block` - The current latest block number.
    ///
    /// # Returns
    ///
    /// Returns a vector of transaction logs.
    ///
    pub fn get_logs_from_filter_id(
        &self,
        filter_id: usize,
        curr_block: U256,
    ) -> Result<Vec<LogIndex>> {
        let mut system = self.system.lock();
        let entry = system.get_filter(filter_id)?;
        if let Filter::Logs(entry) = entry {
            self.get_logs_filter_from_entry(entry, false, curr_block)
        } else {
            Err(FilterError::InvalidFilter.into())
        }
    }

    /// Get filter changes from the filter id.
    ///
    /// # Arguments
    ///
    /// * `filter_id` - The filter entry id.
    /// * `curr_block` - The current latest block number.
    ///
    /// # Returns
    ///
    /// Returns a vector of transaction logs if logs filter entry.
    /// Returns a vector of new block hash changes if blocks filter entry.
    /// Returns a vector of transaction logs if pending transactions filter entry.
    ///
    pub fn get_changes_from_filter_id(
        &self,
        filter_id: usize,
        curr_block: U256,
    ) -> Result<FilterResults> {
        let mut system = self.system.lock();
        let entry = system.get_filter(filter_id)?;
        match entry {
            Filter::Logs(entry) => {
                let out = self.get_logs_filter_from_entry(entry, true, curr_block)?;
                system.update_filter_last_block(filter_id, curr_block)?;
                Ok(FilterResults::Logs(out))
            }
            Filter::Blocks(last_block) => {
                let out = self.get_blocks_filter_from_entry(last_block, curr_block)?;
                system.update_filter_last_block(filter_id, curr_block)?;
                Ok(FilterResults::Blocks(out))
            }
            Filter::Transactions(last_entry_time) => {
                let (out, curr_entry_time) =
                    self.get_pending_txs_filter_from_entry(last_entry_time)?;
                system.update_filter_last_tx_time(filter_id, curr_entry_time)?;
                Ok(FilterResults::Transactions(out))
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use std::collections::HashMap;

    use ethereum_types::{H160, H256, U256};

    use super::{FilterCriteria, FilterService, MAX_TOPICS};
    use crate::log::LogIndex;

    fn make_log(address: H160, topic: H256, removed: bool) -> LogIndex {
        make_log_with_topics(address, vec![topic], removed)
    }

    fn make_log_with_topics(address: H160, topics: Vec<H256>, removed: bool) -> LogIndex {
        LogIndex {
            block_hash: H256::zero(),
            block_number: U256::from(1),
            topics,
            data: vec![],
            log_index: U256::zero(),
            address,
            removed,
            transaction_hash: H256::zero(),
            transaction_index: U256::zero(),
        }
    }

    #[test]
    fn filter_logs_preserves_removed_flag_and_filters_address_and_topic() {
        let addr_a = H160::from_low_u64_be(1);
        let addr_b = H160::from_low_u64_be(2);
        let topic_1 = H256::from_low_u64_be(10);
        let topic_2 = H256::from_low_u64_be(20);

        let mut logs = HashMap::new();
        logs.insert(
            addr_a,
            vec![
                make_log(addr_a, topic_1, true),
                make_log(addr_a, topic_2, true),
            ],
        );
        logs.insert(addr_b, vec![make_log(addr_b, topic_1, true)]);

        let criteria = FilterCriteria {
            addresses: Some(vec![addr_a]),
            topics: Some(vec![vec![topic_1]]),
            ..Default::default()
        };

        let filtered = FilterService::filter_logs(&criteria, logs);
        assert_eq!(filtered.len(), 1);
        assert_eq!(filtered[0].address, addr_a);
        assert_eq!(filtered[0].topics, vec![topic_1]);
        assert!(filtered[0].removed);
    }

    #[test]
    fn verify_criteria_defaults_from_and_to_block() {
        let mut criteria = FilterCriteria::default();
        criteria.verify_criteria(U256::from(100)).unwrap();
        assert_eq!(criteria.from_block, Some(U256::zero()));
        assert_eq!(criteria.to_block, Some(U256::from(100)));
    }

    #[test]
    fn verify_criteria_rejects_from_block_after_to_block() {
        let mut criteria = FilterCriteria {
            from_block: Some(U256::from(10)),
            to_block: Some(U256::from(9)),
            ..Default::default()
        };
        let err = criteria.verify_criteria(U256::from(100)).unwrap_err();
        assert!(
            err.to_string()
                .contains("fromBlock is greater than toBlock"),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn verify_criteria_accepts_a_range_of_exactly_the_limit() {
        let mut criteria = FilterCriteria {
            from_block: Some(U256::zero()),
            to_block: Some(U256::from(2000)),
            ..Default::default()
        };
        criteria.verify_criteria(U256::from(10_000)).unwrap();
        assert_eq!(criteria.from_block, Some(U256::zero()));
        assert_eq!(criteria.to_block, Some(U256::from(2000)));
    }

    #[test]
    fn verify_criteria_rejects_a_range_above_the_limit() {
        let mut criteria = FilterCriteria {
            from_block: Some(U256::zero()),
            to_block: Some(U256::from(2001)),
            ..Default::default()
        };
        let err = criteria.verify_criteria(U256::from(10_000)).unwrap_err();
        assert!(
            err.to_string().contains("block range exceed max limit"),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn verify_criteria_accepts_four_topic_positions() {
        let mut criteria = FilterCriteria {
            topics: Some(vec![
                vec![H256::from_low_u64_be(1)],
                vec![H256::from_low_u64_be(2)],
                vec![H256::from_low_u64_be(3)],
                vec![H256::from_low_u64_be(4)],
            ]),
            ..Default::default()
        };
        criteria.verify_criteria(U256::from(100)).unwrap();
        assert_eq!(criteria.topics.as_ref().unwrap().len(), 4);
    }

    #[test]
    fn verify_criteria_rejects_more_than_four_topic_positions() {
        let mut criteria = FilterCriteria {
            topics: Some(vec![
                vec![H256::from_low_u64_be(1)],
                vec![H256::from_low_u64_be(2)],
                vec![H256::from_low_u64_be(3)],
                vec![H256::from_low_u64_be(4)],
                vec![H256::from_low_u64_be(5)],
            ]),
            ..Default::default()
        };
        let err = criteria.verify_criteria(U256::from(100)).unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics"),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn verify_topics_accepts_up_to_four_topic_positions() {
        for positions in 0..=MAX_TOPICS {
            let topics = (0..positions)
                .map(|i| vec![H256::from_low_u64_be(i as u64 + 1)])
                .collect();
            let criteria = FilterCriteria {
                topics: Some(topics),
                ..Default::default()
            };
            criteria.verify_topics().unwrap();
        }
    }

    #[test]
    fn verify_topics_rejects_more_than_four_topic_positions() {
        let criteria = FilterCriteria {
            topics: Some(
                (0..=MAX_TOPICS)
                    .map(|i| vec![H256::from_low_u64_be(i as u64 + 1)])
                    .collect(),
            ),
            ..Default::default()
        };
        let err = criteria.verify_topics().unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics"),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn verify_topics_accepts_criteria_without_topics() {
        let criteria = FilterCriteria::default();
        criteria.verify_topics().unwrap();
    }

    #[test]
    fn verify_criteria_rejects_block_hash_together_with_a_block_range() {
        let mut criteria = FilterCriteria {
            block_hash: Some(H256::from_low_u64_be(1)),
            from_block: Some(U256::from(1)),
            ..Default::default()
        };
        let err = criteria.verify_criteria(U256::from(100)).unwrap_err();
        assert!(
            err.to_string().contains("invalid filter"),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn verify_criteria_keeps_a_block_hash_only_criteria_untouched() {
        let mut criteria = FilterCriteria {
            block_hash: Some(H256::from_low_u64_be(1)),
            ..Default::default()
        };
        criteria.verify_criteria(U256::from(100)).unwrap();
        assert_eq!(criteria.from_block, None);
        assert_eq!(criteria.to_block, None);
        assert_eq!(criteria.block_hash, Some(H256::from_low_u64_be(1)));
    }

    #[test]
    fn verify_criteria_rejects_more_than_four_topics_with_block_hash() {
        let mut criteria = FilterCriteria {
            block_hash: Some(H256::from_low_u64_be(1)),
            topics: Some(vec![vec![H256::zero()]; MAX_TOPICS + 1]),
            ..Default::default()
        };
        let err = criteria.verify_criteria(U256::from(100)).unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics"),
            "unexpected error: {err}"
        );
        assert_eq!(criteria.from_block, None);
        assert_eq!(criteria.to_block, None);
    }

    #[test]
    fn verify_criteria_accepts_up_to_four_topics_with_block_hash() {
        for count in 0..=MAX_TOPICS {
            let mut criteria = FilterCriteria {
                block_hash: Some(H256::from_low_u64_be(1)),
                topics: Some(vec![vec![H256::zero()]; count]),
                ..Default::default()
            };
            criteria.verify_criteria(U256::from(100)).unwrap();
            assert_eq!(criteria.from_block, None);
            assert_eq!(criteria.to_block, None);
        }
    }

    #[test]
    fn verify_criteria_prefers_invalid_filter_over_exceed_max_topics() {
        let mut criteria = FilterCriteria {
            block_hash: Some(H256::from_low_u64_be(1)),
            from_block: Some(U256::from(1)),
            topics: Some(vec![vec![H256::zero()]; MAX_TOPICS + 1]),
            ..Default::default()
        };
        let err = criteria.verify_criteria(U256::from(100)).unwrap_err();
        assert!(
            err.to_string().contains("invalid filter"),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn filter_logs_matches_a_topic_prefix() {
        let address = H160::from_low_u64_be(1);
        let topic_a = H256::from_low_u64_be(10);
        let topic_b = H256::from_low_u64_be(20);

        let mut logs = HashMap::new();
        logs.insert(
            address,
            vec![make_log_with_topics(address, vec![topic_a, topic_b], false)],
        );

        // A filter with a single position matches the first topic of the log.
        let criteria = FilterCriteria {
            topics: Some(vec![vec![topic_a]]),
            ..Default::default()
        };
        let filtered = FilterService::filter_logs(&criteria, logs.clone());
        assert_eq!(filtered.len(), 1);
        assert_eq!(filtered[0].topics, vec![topic_a, topic_b]);

        // A filter with two positions matches both topics of the log.
        let criteria = FilterCriteria {
            topics: Some(vec![vec![topic_a], vec![topic_b]]),
            ..Default::default()
        };
        let filtered = FilterService::filter_logs(&criteria, logs.clone());
        assert_eq!(filtered.len(), 1);

        // A filter with a non-matching topic in the first position rejects the log.
        let criteria = FilterCriteria {
            topics: Some(vec![vec![topic_b], vec![topic_a]]),
            ..Default::default()
        };
        let filtered = FilterService::filter_logs(&criteria, logs);
        assert!(filtered.is_empty());
    }

    #[test]
    fn filter_logs_treats_an_empty_topic_list_as_a_wildcard() {
        let address = H160::from_low_u64_be(1);
        let topic_x = H256::from_low_u64_be(30);
        let topic_b = H256::from_low_u64_be(20);

        let mut logs = HashMap::new();
        logs.insert(
            address,
            vec![make_log_with_topics(address, vec![topic_x, topic_b], false)],
        );

        // An empty topic list in the first position matches any topic.
        let criteria = FilterCriteria {
            topics: Some(vec![vec![], vec![topic_b]]),
            ..Default::default()
        };
        let filtered = FilterService::filter_logs(&criteria, logs.clone());
        assert_eq!(filtered.len(), 1);
        assert_eq!(filtered[0].topics, vec![topic_x, topic_b]);

        // The wildcard does not extend to the remaining positions: a log whose
        // second topic does not match the filter is rejected.
        let criteria = FilterCriteria {
            topics: Some(vec![vec![], vec![H256::from_low_u64_be(99)]]),
            ..Default::default()
        };
        let filtered = FilterService::filter_logs(&criteria, logs);
        assert!(filtered.is_empty());
    }

    #[test]
    fn filter_logs_filters_by_address() {
        let addr_a = H160::from_low_u64_be(1);
        let addr_b = H160::from_low_u64_be(2);
        let topic = H256::from_low_u64_be(10);

        let mut logs = HashMap::new();
        logs.insert(addr_a, vec![make_log(addr_a, topic, false)]);
        logs.insert(addr_b, vec![make_log(addr_b, topic, false)]);

        let criteria = FilterCriteria {
            addresses: Some(vec![addr_b]),
            ..Default::default()
        };
        let filtered = FilterService::filter_logs(&criteria, logs);
        assert_eq!(filtered.len(), 1);
        assert_eq!(filtered[0].address, addr_b);
    }
}

#[cfg(test)]
mod filter_topics_tests {
    use std::collections::HashMap;

    use ethereum_types::{H160, H256, U256};

    use super::{FilterCriteria, FilterService};
    use crate::log::LogIndex;

    fn make_log(address: H160, topics: Vec<H256>) -> LogIndex {
        LogIndex {
            block_hash: H256::zero(),
            block_number: U256::from(1),
            topics,
            data: vec![],
            log_index: U256::zero(),
            address,
            removed: false,
            transaction_hash: H256::zero(),
            transaction_index: U256::zero(),
        }
    }

    #[test]
    fn filter_logs_matches_a_wildcard_in_a_middle_position() {
        let address = H160::from_low_u64_be(1);
        let topic_a = H256::from_low_u64_be(10);
        let topic_x = H256::from_low_u64_be(30);
        let topic_b = H256::from_low_u64_be(20);

        let mut logs = HashMap::new();
        logs.insert(
            address,
            vec![make_log(address, vec![topic_a, topic_x, topic_b])],
        );

        let criteria = FilterCriteria {
            topics: Some(vec![vec![topic_a], vec![], vec![topic_b]]),
            ..Default::default()
        };
        let filtered = FilterService::filter_logs(&criteria, logs);
        assert_eq!(filtered.len(), 1);
        assert_eq!(filtered[0].topics, vec![topic_a, topic_x, topic_b]);
    }

    #[test]
    fn filter_logs_rejects_a_log_with_fewer_topics_than_the_filter() {
        let address = H160::from_low_u64_be(1);
        let topic_a = H256::from_low_u64_be(10);
        let topic_b = H256::from_low_u64_be(20);

        let mut logs = HashMap::new();
        logs.insert(address, vec![make_log(address, vec![topic_a, topic_b])]);

        let criteria = FilterCriteria {
            topics: Some(vec![vec![topic_a], vec![], vec![topic_b]]),
            ..Default::default()
        };
        let filtered = FilterService::filter_logs(&criteria, logs);
        assert!(filtered.is_empty());
    }

    #[test]
    fn filter_system_and_service_lifecycle_blocks_and_logs() {
        use std::sync::Arc;

        use ethereum::{Block, PartialHeader};
        use ethereum_types::{Bloom, H64};

        use super::{Filter, FilterError, FilterResults, FilterSystem};
        use crate::{
            storage::{
                traits::{BlockStorage, LogStorage},
                Storage,
            },
            transaction::cache::{SignedTxCache, TransactionCache, TxValidationCache},
            EVMError,
        };

        // Verify all FilterError -> EVMError conversions
        for err in [
            FilterError::InvalidFilter,
            FilterError::FilterNotFound,
            FilterError::InvalidBlockRange,
            FilterError::ExceedBlockRange,
            FilterError::ExceedMaxAddresses,
            FilterError::ExceedMaxTopics,
            FilterError::ExceedMaxTopicsPerPosition,
            FilterError::BlockNotFound,
        ] {
            let evm_err: EVMError = err.into();
            assert!(!evm_err.to_string().is_empty());
        }

        // FilterSystem direct unit checks
        let mut sys = FilterSystem {
            id: 0,
            cache: lru::LruCache::new(std::num::NonZeroUsize::new(8).unwrap()),
        };
        let log_id = sys.create_log_filter(FilterCriteria::default());
        let blk_id = sys.create_block_filter(U256::zero());
        let tx_id = sys.create_tx_filter();

        assert!(matches!(sys.get_filter(log_id).unwrap(), Filter::Logs(_)));
        assert!(matches!(sys.get_filter(blk_id).unwrap(), Filter::Blocks(_)));
        assert!(matches!(
            sys.get_filter(tx_id).unwrap(),
            Filter::Transactions(None)
        ));
        assert!(sys.get_filter(999).is_err());

        sys.update_filter_last_block(log_id, U256::from(2)).unwrap();
        sys.update_filter_last_block(blk_id, U256::from(3)).unwrap();
        assert!(sys.update_filter_last_block(tx_id, U256::from(1)).is_err());
        assert!(sys.update_filter_last_block(999, U256::from(1)).is_err());

        sys.update_filter_last_tx_time(tx_id, 12345).unwrap();
        assert!(sys.update_filter_last_tx_time(log_id, 12345).is_err());
        assert!(sys.update_filter_last_tx_time(blk_id, 12345).is_err());
        assert!(sys.update_filter_last_tx_time(999, 12345).is_err());

        assert!(sys.delete_filter(tx_id));
        assert!(!sys.delete_filter(tx_id));

        // FilterService with temporary Storage
        let dir = std::env::temp_dir().join(format!(
            "ain_evm_filter_service_test_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let storage = Arc::new(Storage::new(&dir).unwrap());
        let tx_cache = Arc::new(TransactionCache {
            signed_tx_cache: SignedTxCache::new(64),
            tx_validation_cache: TxValidationCache::new(64),
        });
        let svc = FilterService::new(Arc::clone(&storage), tx_cache);

        // Empty storage block filter starts at 0
        let empty_blk_fid = svc.create_block_filter().unwrap();
        assert!(svc.delete_filter(empty_blk_fid));

        let make_block = |n: u64| {
            Block::new(
                PartialHeader {
                    parent_hash: H256::zero(),
                    beneficiary: H160::zero(),
                    state_root: H256::zero(),
                    receipts_root: H256::zero(),
                    logs_bloom: Bloom::default(),
                    difficulty: U256::zero(),
                    number: U256::from(n),
                    gas_limit: U256::from(30_000_000),
                    gas_used: U256::zero(),
                    timestamp: 1000 + n,
                    extra_data: vec![],
                    mix_hash: H256::zero(),
                    nonce: H64::zero(),
                    base_fee: U256::from(10_000_000_000u64),
                },
                vec![],
                vec![],
            )
        };
        let b0 = make_block(0);
        let b1 = make_block(1);
        let b2 = make_block(2);
        storage.put_block(&b0).unwrap();
        storage.put_latest_block(Some(&b0)).unwrap();

        let blk_fid = svc.create_block_filter().unwrap();
        storage.put_block(&b1).unwrap();
        storage.put_block(&b2).unwrap();
        storage.put_latest_block(Some(&b2)).unwrap();

        // get_changes_from_filter_id on block filter returns b1 & b2 hashes, then empty on second poll
        match svc
            .get_changes_from_filter_id(blk_fid, U256::from(2))
            .unwrap()
        {
            FilterResults::Blocks(hashes) => {
                assert_eq!(hashes, vec![b1.header.hash(), b2.header.hash()]);
            }
            _ => panic!("expected Blocks result"),
        }
        match svc
            .get_changes_from_filter_id(blk_fid, U256::from(2))
            .unwrap()
        {
            FilterResults::Blocks(hashes) => assert!(hashes.is_empty()),
            _ => panic!("expected empty Blocks result"),
        }
        // Missing block in range -> BlockNotFound
        assert!(svc
            .get_blocks_filter_from_entry(U256::from(2), U256::from(5))
            .is_err());

        // Logs stored at block 1 & 2
        let addr = H160::from_low_u64_be(0xAA);
        let topic = H256::from_low_u64_be(0xBB);
        let log1 = make_log(addr, vec![topic]);
        storage.put_logs(addr, vec![log1], U256::one()).unwrap();

        let log_fid = svc.create_log_filter(FilterCriteria {
            from_block: Some(U256::zero()),
            to_block: Some(U256::from(2)),
            addresses: Some(vec![addr]),
            topics: Some(vec![vec![topic]]),
            block_hash: None,
        });
        let full_logs = svc.get_logs_from_filter_id(log_fid, U256::from(2)).unwrap();
        assert_eq!(full_logs.len(), 1);

        // Non-log filter rejected by get_logs_from_filter_id
        assert!(svc.get_logs_from_filter_id(blk_fid, U256::from(2)).is_err());
        assert!(svc.get_logs_from_filter_id(9999, U256::from(2)).is_err());

        // Polling changes on log filter returns log once, then empty
        match svc
            .get_changes_from_filter_id(log_fid, U256::from(2))
            .unwrap()
        {
            FilterResults::Logs(logs) => assert_eq!(logs.len(), 1),
            _ => panic!("expected Logs result"),
        }
        match svc
            .get_changes_from_filter_id(log_fid, U256::from(2))
            .unwrap()
        {
            FilterResults::Logs(logs) => assert!(logs.is_empty()),
            _ => panic!("expected empty Logs result"),
        }

        // Block-hash log filter (found & not found)
        let hash_fid = svc.create_log_filter(FilterCriteria {
            block_hash: Some(b1.header.hash()),
            ..Default::default()
        });
        assert_eq!(
            svc.get_logs_from_filter_id(hash_fid, U256::from(2))
                .unwrap()
                .len(),
            1
        );
        let missing_hash_fid = svc.create_log_filter(FilterCriteria {
            block_hash: Some(H256::from_low_u64_be(0x9999)),
            ..Default::default()
        });
        assert!(svc
            .get_logs_from_filter_id(missing_hash_fid, U256::from(2))
            .is_err());

        let tx_fid = svc.create_tx_filter();
        assert!(svc.delete_filter(tx_fid));

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn verify_addresses_and_topics_per_position_limits() {
        use super::{MAX_FILTER_ADDRESSES, MAX_FILTER_TOPICS_PER_POSITION};

        let at_limit_addrs = (0..MAX_FILTER_ADDRESSES)
            .map(|i| H160::from_low_u64_be(i as u64))
            .collect();
        let mut criteria = FilterCriteria {
            addresses: Some(at_limit_addrs),
            ..Default::default()
        };
        criteria.verify_addresses().unwrap();
        criteria.verify_criteria(U256::from(100)).unwrap();

        let over_limit_addrs = (0..=MAX_FILTER_ADDRESSES)
            .map(|i| H160::from_low_u64_be(i as u64))
            .collect();
        let mut criteria_over_addrs = FilterCriteria {
            addresses: Some(over_limit_addrs),
            ..Default::default()
        };
        let err = criteria_over_addrs.verify_addresses().unwrap_err();
        assert!(
            err.to_string().contains("exceed max addresses"),
            "unexpected error: {err}"
        );
        let err = criteria_over_addrs
            .verify_criteria(U256::from(100))
            .unwrap_err();
        assert!(
            err.to_string().contains("exceed max addresses"),
            "unexpected error: {err}"
        );

        let at_limit_topics: Vec<H256> = (0..MAX_FILTER_TOPICS_PER_POSITION)
            .map(|i| H256::from_low_u64_be(i as u64))
            .collect();
        let mut criteria_topics = FilterCriteria {
            topics: Some(vec![at_limit_topics]),
            ..Default::default()
        };
        criteria_topics.verify_topics().unwrap();
        criteria_topics.verify_criteria(U256::from(100)).unwrap();

        let over_limit_topics: Vec<H256> = (0..=MAX_FILTER_TOPICS_PER_POSITION)
            .map(|i| H256::from_low_u64_be(i as u64))
            .collect();
        let mut criteria_over_topics = FilterCriteria {
            topics: Some(vec![vec![], over_limit_topics]),
            ..Default::default()
        };
        let err = criteria_over_topics.verify_topics().unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics per position"),
            "unexpected error: {err}"
        );
        let err = criteria_over_topics
            .verify_criteria(U256::from(100))
            .unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics per position"),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn filter_logs_hashset_preserves_matching_semantics() {
        let addr_a = H160::from_low_u64_be(1);
        let addr_b = H160::from_low_u64_be(2);
        let addr_c = H160::from_low_u64_be(3);
        let t1 = H256::from_low_u64_be(11);
        let t2 = H256::from_low_u64_be(22);
        let t3 = H256::from_low_u64_be(33);

        let mk_log = |address: H160, topics: Vec<H256>, idx: u64| LogIndex {
            block_hash: H256::zero(),
            block_number: U256::from(1),
            topics,
            data: vec![],
            log_index: U256::from(idx),
            address,
            removed: false,
            transaction_hash: H256::zero(),
            transaction_index: U256::zero(),
        };

        let logs_map = || {
            let mut m = HashMap::new();
            m.insert(
                addr_a,
                vec![mk_log(addr_a, vec![t1, t2], 0), mk_log(addr_a, vec![t1], 1)],
            );
            m.insert(addr_b, vec![mk_log(addr_b, vec![t3, t2], 2)]);
            m.insert(addr_c, vec![mk_log(addr_c, vec![t1, t3], 3)]);
            m
        };

        // Empty Some(vec![]) addresses matches nothing
        let res = FilterService::filter_logs(
            &FilterCriteria {
                addresses: Some(vec![]),
                ..Default::default()
            },
            logs_map(),
        );
        assert!(res.is_empty());

        // Empty Some(vec![]) topics matches all logs
        let res = FilterService::filter_logs(
            &FilterCriteria {
                topics: Some(vec![]),
                ..Default::default()
            },
            logs_map(),
        );
        assert_eq!(res.len(), 4);

        // Multiple addresses + wildcard pos 0 + OR alternatives at pos 1
        // Log with only 1 topic must NOT match a 2-position filter
        let mut res = FilterService::filter_logs(
            &FilterCriteria {
                addresses: Some(vec![addr_a, addr_b]),
                topics: Some(vec![vec![], vec![t2, t3]]),
                ..Default::default()
            },
            logs_map(),
        );
        res.sort_by_key(|l| l.log_index);
        let idxs: Vec<u64> = res.iter().map(|l| l.log_index.as_u64()).collect();
        assert_eq!(idxs, vec![0, 2]);
    }
}
