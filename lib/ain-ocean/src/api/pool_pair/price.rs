use std::{collections::HashMap, sync::Arc};

use defichain_rpc::json::token::TokenInfo;
use rust_decimal::Decimal;
use serde::Serialize;
use snafu::OptionExt;

use super::{path::get_best_path, AppContext};
use crate::{
    api::{
        cache::{get_token_cached, list_tokens_cached},
        common::parse_display_symbol,
    },
    error::{Error, NotFoundKind, NotFoundSnafu},
    Result, TokenIdentifier,
};

#[derive(Clone, Debug, Serialize, Eq, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct DexPrice {
    pub token: TokenIdentifier,
    #[serde(with = "rust_decimal::serde::str")]
    pub denomination_price: Decimal,
}

#[derive(Clone, Debug, Serialize, Eq, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct DexPriceResponse {
    pub denomination: TokenIdentifier,
    pub dex_prices: HashMap<String, DexPrice>,
}

fn is_untradable_token(token: &TokenInfo) -> bool {
    token.is_lps || !token.is_dat || token.symbol == *"BURN" || !token.tradeable
}

pub async fn list_dex_prices(ctx: &Arc<AppContext>, symbol: String) -> Result<DexPriceResponse> {
    let (denomination_token_id, denomination_token_info) = get_token_cached(ctx, &symbol)
        .await?
        .context(NotFoundSnafu {
            kind: NotFoundKind::Token { id: symbol },
        })?;

    if is_untradable_token(&denomination_token_info) {
        return Err(Error::Other {
            msg: format!(
                "Token \"{}\" is invalid as it is not tradeable",
                denomination_token_info.symbol
            ),
        });
    };

    let tokens = list_tokens_cached(ctx)
        .await?
        .0
        .into_iter()
        .filter(|(_, info)| !is_untradable_token(info))
        .collect::<Vec<_>>();

    let mut dex_prices = HashMap::<String, DexPrice>::new();

    // For every token available, compute estimated return in denomination token
    for (id, info) in tokens {
        if id == denomination_token_id {
            continue;
        }
        let best_path = get_best_path(ctx, &id, &denomination_token_id).await?;

        dex_prices.insert(
            info.clone().symbol,
            DexPrice {
                token: TokenIdentifier {
                    id,
                    display_symbol: parse_display_symbol(&info),
                    name: info.name,
                    symbol: info.symbol,
                },
                denomination_price: best_path.estimated_return,
            },
        );
    }

    Ok(DexPriceResponse {
        denomination: TokenIdentifier {
            id: denomination_token_id,
            display_symbol: parse_display_symbol(&denomination_token_info),
            name: denomination_token_info.name,
            symbol: denomination_token_info.symbol,
        },
        dex_prices,
    })
}

#[cfg(test)]
mod tests {
    use bitcoin::{hashes::Hash, Txid};
    use defichain_rpc::json::token::TokenInfo;

    use super::is_untradable_token;

    fn make_token(symbol: &str, is_dat: bool, is_lps: bool, tradeable: bool) -> TokenInfo {
        TokenInfo {
            symbol: symbol.to_string(),
            symbol_key: symbol.to_string(),
            name: symbol.to_string(),
            decimal: 8,
            limit: 0,
            mintable: true,
            tradeable,
            is_dat,
            is_lps,
            finalized: false,
            is_loan_token: false,
            minted: 0.0,
            creation_tx: Txid::all_zeros().to_string(),
            creation_height: 0,
            destruction_tx: Txid::all_zeros().to_string(),
            destruction_height: 0,
            collateral_address: None,
        }
    }

    #[test]
    fn test_is_untradable_token() {
        assert!(!is_untradable_token(&make_token("DFI", true, false, true)));
        assert!(is_untradable_token(&make_token("BTC-DFI", true, true, true)));
        assert!(is_untradable_token(&make_token("CUSTOM", false, false, true)));
        assert!(is_untradable_token(&make_token("BURN", true, false, true)));
        assert!(is_untradable_token(&make_token("BTC", true, false, false)));
    }

    #[tokio::test]
    async fn test_list_dex_prices_success_and_untradable_error() {
        use rust_decimal_macros::dec;
        use serde_json::json;

        use crate::{
            api::{
                cache::test_cache,
                test_helpers::{sample_pool_pair_json, sample_token_json, MockApp},
            },
            network::Network,
        };

        let _cache_guard = test_cache::lock_and_clear().await;

        let app = MockApp::new("dex-prices", Network::Mainnet, |method, params| {
            let arg0 = params.get(0).and_then(|v| v.as_str()).unwrap_or_default();
            match method {
                "gettoken" => match arg0 {
                    "301" | "PXUSD" => Ok(json!({ "301": sample_token_json("PXUSD", true, false) })),
                    "302" | "PXBTC" => Ok(json!({ "302": sample_token_json("PXBTC", true, false) })),
                    "303" | "PXLPS" => Ok(json!({ "303": sample_token_json("PXLPS", true, true) })),
                    _ => Err((-5, "Token not found".to_string())),
                },
                "listtokens" => Ok(json!({
                    "301": sample_token_json("PXUSD", true, false),
                    "302": sample_token_json("PXBTC", true, false),
                    "303": sample_token_json("PXLPS", true, true),
                })),
                "getpoolpair" => match arg0 {
                    "401" => Ok(json!({
                        "401": sample_pool_pair_json("PXBTC-PXUSD", "302", "301", 10.0, 50000.0)
                    })),
                    _ => Err((-5, "Pool not found".to_string())),
                },
                _ => Ok(json!({})),
            }
        })
        .await;

        app.ctx
            .services
            .token_graph
            .lock()
            .add_edge(302, 301, "401".to_string());

        // Untradable LPS token is rejected
        assert!(super::list_dex_prices(&app.ctx, "PXLPS".to_string())
            .await
            .is_err());

        // Missing token is rejected
        assert!(super::list_dex_prices(&app.ctx, "NO_SUCH_TOKEN".to_string())
            .await
            .is_err());

        // Valid denomination computes price for PXBTC in PXUSD
        let res = super::list_dex_prices(&app.ctx, "PXUSD".to_string())
            .await
            .unwrap();
        assert_eq!(res.denomination.symbol, "PXUSD");
        assert_eq!(res.dex_prices.len(), 1);
        assert_eq!(
            res.dex_prices.get("PXBTC").unwrap().denomination_price,
            dec!(5000)
        );
    }
}
