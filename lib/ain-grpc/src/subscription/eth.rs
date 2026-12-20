use std::sync::Arc;

use ain_evm::{
    evm::EVMServices,
    filters::{FilterCriteria, FilterService},
    storage::traits::BlockStorage,
    subscription::Notification,
};
use anyhow::format_err;
use ethereum_types::U256;
use jsonrpsee::{
    core::{async_trait, SubscriptionResult},
    proc_macros::rpc,
    types::ErrorObjectOwned,
    PendingSubscriptionSink, SubscriptionMessage, SubscriptionSink,
};
use log::{debug, trace};
use tokio::{runtime::Handle as AsyncHandle, sync::broadcast};

use crate::{
    errors::RPCError,
    subscription::{PubSubResult, Subscription, SubscriptionParams, SyncStatus},
    sync::compute_highest_block,
};

/// Builds the filter criteria of a log subscription from the subscription params.
///
/// The topic filter is converted with the very same helper as on the
/// `eth_getLogs` / `eth_newFilter` path, so that both RPC surfaces interpret the
/// payload identically (incl. the `null` placeholder of a positional wildcard).
fn log_criteria(params: Option<&SubscriptionParams>) -> FilterCriteria {
    params
        .map(|p| {
            let topics = p.topics.clone().map(|topics| topics.into_filter_topics());
            FilterCriteria {
                addresses: p.address.clone(),
                topics,
                ..Default::default()
            }
        })
        .unwrap_or_default()
}

/// Awaits the next broadcast notification or returns `Ok(None)` immediately when
/// the WebSocket subscription sink closes, preventing idle subscriber task leaks.
async fn recv_or_closed(
    rx: &mut broadcast::Receiver<Notification>,
    sink: &SubscriptionSink,
) -> Result<Option<Notification>, broadcast::error::RecvError> {
    tokio::select! {
        biased;
        () = sink.closed() => Ok(None),
        res = rx.recv() => res.map(Some),
    }
}

/// Metachain WebSockets interface.
#[rpc(server, namespace = "eth")]
pub trait MetachainPubSub {
    /// Subscribe to Eth subscription.
    #[subscription(
    name = "subscribe" => "subscription",
    unsubscribe = "unsubscribe",
    item = Result,
    )]
    async fn subscribe(
        &self,
        subscription: Subscription,
        params: Option<SubscriptionParams>,
    ) -> SubscriptionResult;
}

pub struct MetachainPubSubModule {
    handler: Arc<EVMServices>,
    tokio_runtime: AsyncHandle,
}

impl MetachainPubSubModule {
    #[must_use]
    pub fn new(handler: Arc<EVMServices>, tokio_runtime: AsyncHandle) -> Self {
        Self {
            handler,
            tokio_runtime,
        }
    }
}

#[async_trait]
impl MetachainPubSubServer for MetachainPubSubModule {
    async fn subscribe(
        &self,
        pending: PendingSubscriptionSink,
        subscription: Subscription,
        params: Option<SubscriptionParams>,
    ) -> SubscriptionResult {
        // The filter criteria of a log subscription are validated before the
        // subscription is accepted, so that no subscription id is handed out and no
        // log stream is started for an invalid filter. The validation is independent
        // of the block range (a subscription carries no range) and uses the same
        // limit as `eth_getLogs` / `eth_newFilter`, i.e. the very same error object
        // is returned for the very same payload.
        if let Subscription::Logs = &subscription {
            let criteria = log_criteria(params.as_ref());
            if let Err(e) = criteria
                .verify_addresses()
                .and_then(|()| criteria.verify_topics())
            {
                pending
                    .reject(ErrorObjectOwned::from(RPCError::EvmError(e)))
                    .await;
                return Ok(());
            }
        }
        let sink = pending.accept().await?;
        trace!(target: "pubsub", "subscribing to {:#?}", subscription);
        trace!(target: "pubsub", "params {:?}", params);

        let mut rx = self.handler.subscriptions.tx.subscribe();
        let handler = self.handler.clone();
        match subscription {
            Subscription::NewHeads => {
                let fut = async move {
                    while !sink.is_closed() {
                        let Some(notification) = recv_or_closed(&mut rx, &sink).await? else {
                            break;
                        };
                        if let Notification::Block(hash) = notification {
                            if let Some(block) = handler.storage.get_block_by_hash(&hash)? {
                                if sink
                                    .send(SubscriptionMessage::from_json(&PubSubResult::Header(
                                        Box::new(block.header.into()),
                                    ))?)
                                    .await
                                    .is_err()
                                {
                                    break;
                                }
                            } else {
                                return Err(format_err!(
                                    "failed to retrieve block from storage with block hash: {:x?}",
                                    hash
                                ));
                            }
                        }
                    }
                    debug!("Ws connection ended, thread closing");
                    Ok::<(), anyhow::Error>(())
                };
                self.tokio_runtime.spawn(fut);
            }
            Subscription::Logs => {
                let criteria = log_criteria(params.as_ref());
                let fut = async move {
                    while !sink.is_closed() {
                        let Some(notification) = recv_or_closed(&mut rx, &sink).await? else {
                            break;
                        };
                        let logs = match notification {
                            Notification::Block(hash) => {
                                if let Some(block) = handler.storage.get_block_by_hash(&hash)? {
                                    handler
                                        .filters
                                        .get_block_logs(&criteria, block.header.number)?
                                } else {
                                    return Err(format_err!(
                                        "failed to retrieve block from storage with block hash: {:x?}",
                                        hash
                                    ));
                                }
                            }
                            Notification::LogsRemoved(logs) => {
                                FilterService::filter_logs(&criteria, logs)
                            }
                            Notification::Transaction(_) => continue,
                        };
                        let mut disconnect = false;
                        for log in logs {
                            if sink
                                .send(SubscriptionMessage::from_json(&PubSubResult::Log(
                                    Box::new(log.into()),
                                ))?)
                                .await
                                .is_err()
                            {
                                disconnect = true;
                                break;
                            }
                        }
                        if disconnect {
                            break;
                        }
                    }
                    debug!("Ws connection ended, thread closing");
                    Ok::<(), anyhow::Error>(())
                };
                self.tokio_runtime.spawn(fut);
            }
            Subscription::NewPendingTransactions => {
                let fut = async move {
                    while !sink.is_closed() {
                        let Some(notification) = recv_or_closed(&mut rx, &sink).await? else {
                            break;
                        };
                        if let Notification::Transaction(hash) = notification {
                            if sink
                                .send(SubscriptionMessage::from_json(
                                    &PubSubResult::TransactionHash(hash),
                                )?)
                                .await
                                .is_err()
                            {
                                break;
                            }
                        }
                    }
                    debug!("Ws connection ended, thread closing");
                    Ok::<(), anyhow::Error>(())
                };
                self.tokio_runtime.spawn(fut);
            }
            Subscription::Syncing => {
                let fut = async move {
                    let get_sync_status = || -> Result<SyncStatus, anyhow::Error> {
                        let (current, highest) = ain_cpp_imports::get_sync_status()
                            .map_err(|_| format_err!("failed to get sync status"))?;
                        if current < 0 {
                            return Err(format_err!("Block index not available"));
                        }
                        let current_block = handler
                            .storage
                            .get_latest_block()?
                            .ok_or(format_err!("Unable to find latest block"))?
                            .header
                            .number;
                        let highest_block = compute_highest_block(current_block, current, highest);
                        Ok(SyncStatus {
                            syncing: current < highest,
                            starting_block: handler.block.get_starting_block_number(),
                            current_block,
                            highest_block,
                        })
                    };
                    let mut last_sync_status = get_sync_status()?;
                    if !last_sync_status.syncing {
                        // Node is at tip. Return false flag once and exit thread
                        let _ = sink.send(SubscriptionMessage::from_json(&false)?).await;
                        return Ok::<(), anyhow::Error>(());
                    } else {
                        sink.send(SubscriptionMessage::from_json(&PubSubResult::SyncState(
                            last_sync_status.clone(),
                        ))?)
                        .await
                        .map_err(|_| format_err!("send failed, sink closed"))?;
                    }

                    while !sink.is_closed() {
                        let Some(notification) = recv_or_closed(&mut rx, &sink).await? else {
                            break;
                        };
                        if let Notification::Block(_) = notification {
                            let sync_status = get_sync_status()?;
                            if sync_status.current_block != last_sync_status.current_block {
                                if !sync_status.syncing {
                                    // Node sync-ed to tip. Return false flag once and exit thread
                                    let _ =
                                        sink.send(SubscriptionMessage::from_json(&false)?).await;
                                    break;
                                }
                                if sink
                                    .send(SubscriptionMessage::from_json(
                                        &PubSubResult::SyncState(sync_status.clone()),
                                    )?)
                                    .await
                                    .is_err()
                                {
                                    break;
                                }
                            }
                            last_sync_status = sync_status;
                        }
                    }
                    debug!("Ws connection ended, thread closing");
                    Ok::<(), anyhow::Error>(())
                };
                self.tokio_runtime.spawn(fut);
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use jsonrpsee::types::ErrorObjectOwned;
    use serde_json::json;

    use super::{log_criteria, FilterCriteria};
    use crate::errors::RPCError;
    use crate::subscription::SubscriptionParams;

    const TOPIC_A: &str = "0x00000000000000000000000000000000000000000000000000000000000000aa";
    const TOPIC_B: &str = "0x00000000000000000000000000000000000000000000000000000000000000bb";
    const TOPIC_C: &str = "0x00000000000000000000000000000000000000000000000000000000000000cc";
    const TOPIC_D: &str = "0x00000000000000000000000000000000000000000000000000000000000000dd";
    const TOPIC_E: &str = "0x00000000000000000000000000000000000000000000000000000000000000ee";

    fn criteria(value: serde_json::Value) -> FilterCriteria {
        let params: SubscriptionParams = serde_json::from_value(value).unwrap();
        log_criteria(Some(&params))
    }

    /// A subscription without any topic filter is valid.
    #[test]
    fn subscription_without_topics_is_accepted() {
        let criteria = criteria(json!({"address": null}));
        criteria.verify_topics().unwrap();
    }

    /// Exactly four topic positions are valid.
    #[test]
    fn subscription_with_four_topic_positions_is_accepted() {
        let criteria = criteria(json!({"topics": [TOPIC_A, TOPIC_B, TOPIC_C, TOPIC_D]}));
        criteria.verify_topics().unwrap();
        assert_eq!(criteria.topics.as_ref().unwrap().len(), 4);
    }

    /// Five topic positions in the flat form are rejected.
    #[test]
    fn subscription_with_five_flat_topic_positions_is_rejected() {
        let criteria = criteria(json!({"topics": [TOPIC_A, TOPIC_B, TOPIC_C, TOPIC_D, TOPIC_E]}));
        let err = criteria.verify_topics().unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics"),
            "unexpected error: {err}"
        );
    }

    /// Five topic positions in the nested form are rejected as well.
    #[test]
    fn subscription_with_five_nested_topic_positions_is_rejected() {
        let criteria =
            criteria(json!({"topics": [[TOPIC_A], [TOPIC_B], [TOPIC_C], [TOPIC_D], [TOPIC_E]]}));
        let err = criteria.verify_topics().unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics"),
            "unexpected error: {err}"
        );
    }

    /// The `null` placeholder keeps its position, so five entries are five positions.
    #[test]
    fn subscription_with_a_null_placeholder_counts_the_position() {
        let accepted = criteria(json!({"topics": [TOPIC_A, null, TOPIC_B]}));
        accepted.verify_topics().unwrap();
        assert_eq!(accepted.topics.as_ref().unwrap().len(), 3);

        let rejected = criteria(json!({"topics": [TOPIC_A, null, TOPIC_B, TOPIC_C, TOPIC_D]}));
        let err = rejected.verify_topics().unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics"),
            "unexpected error: {err}"
        );
    }

    /// The rejected subscription carries the same error object as `eth_newFilter` /
    /// `eth_getLogs` for the same payload.
    #[test]
    fn rejected_subscription_carries_the_new_filter_error_object() {
        let err = criteria(json!({"topics": [TOPIC_A, TOPIC_B, TOPIC_C, TOPIC_D, TOPIC_E]}))
            .verify_topics()
            .unwrap_err();
        let error = ErrorObjectOwned::from(RPCError::EvmError(err));
        assert_eq!(error.code(), -32001);
        assert_eq!(
            error.message(),
            "Custom error: error calling EVM : \"exceed max topics\""
        );
    }

    #[test]
    fn log_criteria_none_returns_default() {
        let criteria = log_criteria(None);
        assert!(criteria.addresses.is_none());
        assert!(criteria.topics.is_none());
        criteria.verify_topics().unwrap();
    }

    #[tokio::test]
    async fn subscribe_new_heads_streams_block_headers_and_stops_on_missing_block() {
        use std::time::Duration;

        use ain_evm::subscription::Notification;
        use ethereum_types::H256;

        use super::{MetachainPubSubModule, MetachainPubSubServer};
        use crate::tests::harness::{make_block, TestServices};

        let services = TestServices::new();
        let b0 = make_block(0, H256::zero(), H256::zero(), vec![]);
        services.store_block(&b0);

        let rpc =
            MetachainPubSubModule::new(services.evm.clone(), tokio::runtime::Handle::current())
                .into_rpc();

        let mut sub = rpc
            .subscribe_unbounded("eth_subscribe", ["newHeads"])
            .await
            .expect("subscribe newHeads");

        // Non-block notification is ignored
        services
            .evm
            .subscriptions
            .send(Notification::Transaction(H256::from_low_u64_be(99)))
            .unwrap();
        // Stored block notification yields header JSON
        services
            .evm
            .subscriptions
            .send(Notification::Block(b0.header.hash()))
            .unwrap();

        let (item, _) =
            tokio::time::timeout(Duration::from_secs(2), sub.next::<serde_json::Value>())
                .await
                .expect("header notification timeout")
                .expect("header item")
                .expect("valid header json");
        assert_eq!(item["number"], "0x0");
        assert_eq!(item["hash"], format!("{:#x}", b0.header.hash()));

        // Missing block hash terminates the subscription task cleanly
        services
            .evm
            .subscriptions
            .send(Notification::Block(H256::from_low_u64_be(0xdead)))
            .unwrap();
        let closed = tokio::time::timeout(Duration::from_secs(2), sub.next::<serde_json::Value>())
            .await
            .expect("close timeout");
        assert!(closed.is_none());
    }

    #[tokio::test]
    async fn subscribe_new_pending_transactions_streams_tx_hashes() {
        use std::time::Duration;

        use ain_evm::subscription::Notification;
        use ethereum_types::H256;

        use super::{MetachainPubSubModule, MetachainPubSubServer};
        use crate::tests::harness::TestServices;

        let services = TestServices::new();
        let rpc =
            MetachainPubSubModule::new(services.evm.clone(), tokio::runtime::Handle::current())
                .into_rpc();

        let mut sub = rpc
            .subscribe_unbounded("eth_subscribe", ["newPendingTransactions"])
            .await
            .expect("subscribe newPendingTransactions");

        let tx_hash = H256::from_low_u64_be(0x123456);
        // Block notification is ignored by pending tx subscription
        services
            .evm
            .subscriptions
            .send(Notification::Block(H256::from_low_u64_be(1)))
            .unwrap();
        services
            .evm
            .subscriptions
            .send(Notification::Transaction(tx_hash))
            .unwrap();

        let (item, _) = tokio::time::timeout(Duration::from_secs(2), sub.next::<H256>())
            .await
            .expect("tx notification timeout")
            .expect("tx item")
            .expect("valid tx hash");
        assert_eq!(item, tx_hash);
    }

    #[tokio::test]
    async fn subscribe_logs_filters_block_and_removed_logs_and_rejects_invalid_topics() {
        use std::{collections::HashMap, time::Duration};

        use ain_evm::subscription::Notification;
        use ethereum_types::{H160, H256, U256};

        use super::{MetachainPubSubModule, MetachainPubSubServer};
        use crate::tests::harness::{make_block, make_log, TestServices};

        let services = TestServices::new();
        let rpc =
            MetachainPubSubModule::new(services.evm.clone(), tokio::runtime::Handle::current())
                .into_rpc();

        // 1. Reject subscription with >4 topic positions before accepting
        let rejected = rpc
            .subscribe_unbounded(
                "eth_subscribe",
                (
                    "logs",
                    json!({"topics": [TOPIC_A, TOPIC_B, TOPIC_C, TOPIC_D, TOPIC_E]}),
                ),
            )
            .await;
        assert!(rejected.is_err());

        // 2. Accept valid filtered log subscription
        let addr_match = H160::from_low_u64_be(0xaaaa);
        let addr_other = H160::from_low_u64_be(0xbbbb);
        let topic_match = H256::from_low_u64_be(0xaa);

        let mut sub = rpc
            .subscribe_unbounded(
                "eth_subscribe",
                (
                    "logs",
                    json!({
                        "address": format!("{:#x}", addr_match),
                        "topics": [TOPIC_A]
                    }),
                ),
            )
            .await
            .expect("subscribe logs");

        let b0 = make_block(0, H256::zero(), H256::zero(), vec![]);
        services.store_block(&b0);
        let matching_log = make_log(
            &b0,
            addr_match,
            vec![topic_match],
            vec![0xde, 0xad],
            H256::from_low_u64_be(10),
            0,
        );
        let non_matching_log = make_log(
            &b0,
            addr_other,
            vec![topic_match],
            vec![0xbe, 0xef],
            H256::from_low_u64_be(11),
            1,
        );
        services.store_logs(addr_match, vec![matching_log.clone()], U256::zero());
        services.store_logs(addr_other, vec![non_matching_log.clone()], U256::zero());

        // Transaction notification is skipped
        services
            .evm
            .subscriptions
            .send(Notification::Transaction(H256::from_low_u64_be(1)))
            .unwrap();
        // Block notification emits only matching log
        services
            .evm
            .subscriptions
            .send(Notification::Block(b0.header.hash()))
            .unwrap();

        let (item, _) =
            tokio::time::timeout(Duration::from_secs(2), sub.next::<serde_json::Value>())
                .await
                .expect("log notification timeout")
                .expect("log item")
                .expect("valid log json");
        assert_eq!(item["address"], format!("{:#x}", addr_match));
        assert_eq!(item["removed"], false);

        // LogsRemoved notification filters and emits matching removed log
        let mut removed_log = matching_log;
        removed_log.removed = true;
        let mut removed_map = HashMap::new();
        removed_map.insert(addr_match, vec![removed_log]);
        removed_map.insert(addr_other, vec![non_matching_log]);
        services
            .evm
            .subscriptions
            .send(Notification::LogsRemoved(removed_map))
            .unwrap();

        let (item, _) =
            tokio::time::timeout(Duration::from_secs(2), sub.next::<serde_json::Value>())
                .await
                .expect("removed log notification timeout")
                .expect("removed log item")
                .expect("valid removed log json");
        assert_eq!(item["address"], format!("{:#x}", addr_match));
        assert_eq!(item["removed"], true);

        // Missing block hash closes stream
        services
            .evm
            .subscriptions
            .send(Notification::Block(H256::from_low_u64_be(0x9999)))
            .unwrap();
        let closed = tokio::time::timeout(Duration::from_secs(2), sub.next::<serde_json::Value>())
            .await
            .expect("close timeout");
        assert!(closed.is_none());
    }

    #[test]
    fn subscription_rejects_too_many_addresses_and_topics_per_position() {
        use ain_evm::filters::{MAX_FILTER_ADDRESSES, MAX_FILTER_TOPICS_PER_POSITION};
        use ethereum_types::{H160, H256};

        let addrs: Vec<String> = (0..=MAX_FILTER_ADDRESSES)
            .map(|i| format!("{:#x}", H160::from_low_u64_be(i as u64)))
            .collect();
        let addr_criteria = criteria(json!({ "address": addrs }));
        let err = addr_criteria.verify_addresses().unwrap_err();
        assert!(
            err.to_string().contains("exceed max addresses"),
            "unexpected error: {err}"
        );

        let topics: Vec<String> = (0..=MAX_FILTER_TOPICS_PER_POSITION)
            .map(|i| format!("{:#x}", H256::from_low_u64_be(i as u64)))
            .collect();
        let topic_criteria = criteria(json!({ "topics": [topics] }));
        let err = topic_criteria.verify_topics().unwrap_err();
        assert!(
            err.to_string().contains("exceed max topics per position"),
            "unexpected error: {err}"
        );
    }

    #[tokio::test]
    async fn subscribe_new_heads_exits_when_sink_closed_without_notifications() {
        use std::time::Duration;

        use super::{MetachainPubSubModule, MetachainPubSubServer};
        use crate::tests::harness::TestServices;

        let services = TestServices::new();
        let rpc =
            MetachainPubSubModule::new(services.evm.clone(), tokio::runtime::Handle::current())
                .into_rpc();

        let sub = rpc
            .subscribe_unbounded("eth_subscribe", ["newHeads"])
            .await
            .expect("subscribe newHeads");

        assert_eq!(services.evm.subscriptions.tx.receiver_count(), 1);
        drop(sub);

        // Without sending any notification, the spawned task must exit promptly.
        tokio::time::timeout(Duration::from_secs(2), async {
            while services.evm.subscriptions.tx.receiver_count() > 0 {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("subscriber task leaked after sink close");
    }
}
