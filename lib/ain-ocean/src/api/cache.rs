use std::{collections::HashMap, sync::Arc};

use cached::proc_macro::cached;
use defichain_rpc::{
    json::{
        loan::LoanSchemeResult,
        poolpair::{PoolPairInfo, PoolPairPagination, PoolPairsResult},
        token::{TokenInfo, TokenPagination, TokenResult},
        GetNetworkInfoResult,
    },
    jsonrpc_async::error::{Error as JsonRpcError, RpcError},
    Error, LoanRPC, MasternodeRPC, PoolPairRPC, RpcApi, TokenRPC,
};

use super::AppContext;
use crate::Result;

#[cached(
    result = true,
    time = 600,
    key = "String",
    convert = r#"{ format!("gettoken{symbol}") }"#
)]
pub async fn get_token_cached(
    ctx: &Arc<AppContext>,
    symbol: &str,
) -> Result<Option<(String, TokenInfo)>> {
    let res = ctx.client.get_token(symbol).await;

    let is_err = res.as_ref().is_err_and(|err| {
        // allow `Token not found` err
        err.to_string()
            != Error::JsonRpc(JsonRpcError::Rpc(RpcError {
                code: -5,
                message: "Token not found".to_string(),
                data: None,
            }))
            .to_string()
    });
    if is_err {
        return Err(res.unwrap_err().into());
    };

    let res = res.ok();

    let token = if let Some(res) = res {
        res.0.into_iter().next()
    } else {
        None
    };

    Ok(token)
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    convert = r#"{ format!("listtokens") }"#
)]
pub async fn list_tokens_cached(ctx: &Arc<AppContext>) -> Result<TokenResult> {
    let tokens = ctx
        .client
        .list_tokens(
            Some(TokenPagination {
                start: 0,
                including_start: true,
                limit: 1000,
            }),
            Some(true),
        )
        .await?;

    Ok(tokens)
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    convert = r#"{ format!("getpoolpair{id}") }"#
)]
pub async fn get_pool_pair_cached(
    ctx: &Arc<AppContext>,
    id: String,
) -> Result<Option<(String, PoolPairInfo)>> {
    let res = ctx.client.get_pool_pair(id, Some(true)).await;

    let is_err = res.as_ref().is_err_and(|err| {
        // allow `Pool not found` err
        err.to_string()
            != Error::JsonRpc(JsonRpcError::Rpc(RpcError {
                code: -5,
                message: "Pool not found".to_string(),
                data: None,
            }))
            .to_string()
    });
    if is_err {
        return Err(res.unwrap_err().into());
    };

    let res = res.ok();

    let pool_pair = if let Some(res) = res {
        res.0.into_iter().next()
    } else {
        None
    };

    Ok(pool_pair)
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    convert = r#"{ format!("listpoolpairs{limit:?}{next:?}") }"#
)]
pub async fn list_pool_pairs_cached(
    ctx: &Arc<AppContext>,
    limit: Option<u64>,
    next: Option<u64>,
) -> Result<PoolPairsResult> {
    let pool_pairs = ctx
        .client
        .list_pool_pairs(
            Some(PoolPairPagination {
                start: next.unwrap_or_default(),
                including_start: next.is_none(),
                limit: limit.unwrap_or(1000),
            }),
            Some(true),
        )
        .await?;
    Ok(pool_pairs)
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    sync_writes = true,
    convert = r#"{ format!("getgov{id}") }"#
)]
pub async fn get_gov_cached(
    ctx: &Arc<AppContext>,
    id: String,
) -> Result<HashMap<String, serde_json::Value>> {
    let gov = ctx.client.get_gov(id).await?;
    Ok(gov)
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    convert = r#"{ format!("getloanscheme{id}") }"#
)]
pub async fn get_loan_scheme_cached(ctx: &Arc<AppContext>, id: String) -> Result<LoanSchemeResult> {
    let loan_scheme = ctx.client.get_loan_scheme(id).await?;
    Ok(loan_scheme)
}

#[cached(
    result = true,
    time = 600,
    key = "String",
    convert = r#"{ format!("getnetworkinfo") }"#
)]
pub async fn get_network_info_cached(ctx: &Arc<AppContext>) -> Result<GetNetworkInfoResult> {
    let info = ctx.client.get_network_info().await?;
    Ok(info)
}

#[cfg(test)]
pub(crate) mod test_cache {
    use cached::Cached;
    use tokio::sync::{Mutex, MutexGuard};

    static CACHE_TEST_LOCK: Mutex<()> = Mutex::const_new(());

    /// Serializes tests that touch process-global `#[cached]` statics in `api::cache`
    /// and clears all cached entries before returning the lock guard.
    pub(crate) async fn lock_and_clear() -> MutexGuard<'static, ()> {
        let guard = CACHE_TEST_LOCK.lock().await;
        clear_all().await;
        guard
    }

    pub(crate) async fn clear_all() {
        super::GET_TOKEN_CACHED.lock().await.cache_clear();
        super::LIST_TOKENS_CACHED.lock().await.cache_clear();
        super::GET_POOL_PAIR_CACHED.lock().await.cache_clear();
        super::LIST_POOL_PAIRS_CACHED.lock().await.cache_clear();
        super::GET_GOV_CACHED.lock().await.cache_clear();
        super::GET_LOAN_SCHEME_CACHED.lock().await.cache_clear();
        super::GET_NETWORK_INFO_CACHED.lock().await.cache_clear();
    }
}

#[cfg(test)]
mod tests {
    use serde_json::json;

    use super::{
        get_gov_cached, get_loan_scheme_cached, get_network_info_cached, get_pool_pair_cached,
        get_token_cached, list_pool_pairs_cached, list_tokens_cached, test_cache,
    };
    use crate::{
        api::test_helpers::{sample_pool_pair_json, sample_token_json, MockApp},
        network::Network,
    };

    #[tokio::test]
    async fn test_cache_rpc_wrappers_and_error_handling() {
        let _cache_guard = test_cache::lock_and_clear().await;
        let app = MockApp::new("cache-rpc", Network::Mainnet, |method, params| {
            let arg0 = params.get(0).and_then(|v| v.as_str()).unwrap_or_default();
            match method {
                "gettoken" => match arg0 {
                    "CACHE_TOK" => Ok(json!({ "701": sample_token_json("CACHE_TOK", true, false) })),
                    "CACHE_TOK_MISSING" => Err((-5, "Token not found".to_string())),
                    _ => Err((-1, "Internal error".to_string())),
                },
                "listtokens" => Ok(json!({ "701": sample_token_json("CACHE_TOK", true, false) })),
                "getpoolpair" => match arg0 {
                    "CACHE_PP" => Ok(json!({
                        "702": sample_pool_pair_json("A-B", "701", "0", 10.0, 20.0)
                    })),
                    "CACHE_PP_MISSING" => Err((-5, "Pool not found".to_string())),
                    _ => Err((-1, "Internal error".to_string())),
                },
                "listpoolpairs" => Ok(json!({
                    "702": sample_pool_pair_json("A-B", "701", "0", 10.0, 20.0)
                })),
                "getgov" => Ok(json!({ "CACHE_GOV": 42 })),
                "getloanscheme" => Ok(json!({
                    "id": "MIN150",
                    "mincolratio": 150,
                    "interestrate": 5.0
                })),
                "getnetworkinfo" => Ok(json!({
                    "version": 4020700,
                    "subversion": "/DeFiChain:4.2.7/",
                    "protocolversion": 70029,
                    "localservices": "0000000000000409",
                    "localrelay": true,
                    "timeoffset": 0,
                    "connections": 8,
                    "networkactive": true,
                    "networks": [],
                    "relayfee": 0.00001,
                    "incrementalfee": 0.00001,
                    "localaddresses": [],
                    "warnings": ""
                })),
                _ => Ok(json!({})),
            }
        })
        .await;

        assert!(get_token_cached(&app.ctx, "CACHE_TOK").await.unwrap().is_some());
        assert!(get_token_cached(&app.ctx, "CACHE_TOK_MISSING")
            .await
            .unwrap()
            .is_none());
        assert!(get_token_cached(&app.ctx, "CACHE_TOK_ERR").await.is_err());

        assert!(!list_tokens_cached(&app.ctx).await.unwrap().0.is_empty());

        assert!(get_pool_pair_cached(&app.ctx, "CACHE_PP".into())
            .await
            .unwrap()
            .is_some());
        assert!(get_pool_pair_cached(&app.ctx, "CACHE_PP_MISSING".into())
            .await
            .unwrap()
            .is_none());
        assert!(get_pool_pair_cached(&app.ctx, "CACHE_PP_ERR".into())
            .await
            .is_err());

        assert!(!list_pool_pairs_cached(&app.ctx, Some(10), None)
            .await
            .unwrap()
            .0
            .is_empty());
        assert_eq!(
            get_gov_cached(&app.ctx, "CACHE_GOV".into())
                .await
                .unwrap()
                .get("CACHE_GOV"),
            Some(&json!(42))
        );
        assert_eq!(
            get_loan_scheme_cached(&app.ctx, "MIN150".into())
                .await
                .unwrap()
                .id,
            "MIN150"
        );
        assert_eq!(
            get_network_info_cached(&app.ctx).await.unwrap().version,
            4020700
        );
    }
}
