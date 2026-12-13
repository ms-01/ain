use std::{net::SocketAddr, str::FromStr, sync::Arc, time::Instant};

use axum::{
    body::{to_bytes, Body},
    extract::{ConnectInfo, OriginalUri, Request},
    http::{HeaderMap, HeaderValue, StatusCode},
    middleware::{self, from_fn, Next},
    response::{IntoResponse, Response},
    Json, Router,
};
use log::{debug, log_enabled, trace, Level};

mod address;
mod block;
mod cache;
pub mod common;
mod debug;
mod fee;
mod governance;
mod loan;
mod masternode;
mod oracle;
mod path;
mod pool_pair;
pub mod prices;
mod query;
mod rawtx;
mod response;
mod rpc;
mod stats;
mod tokens;
mod transactions;

use defichain_rpc::Client;
use serde::{Deserialize, Serialize};
use serde_json::json;
use stats::subsidy::{BlockSubsidy, BLOCK_SUBSIDY};

use crate::{network::Network, Result, Services};

#[derive(Serialize, Deserialize, Debug, Clone)]
#[serde(rename_all = "camelCase")]
struct NotFound {
    status_code: u16,
    message: String,
    error: &'static str,
}

async fn not_found(req: Request<axum::body::Body>) -> impl IntoResponse {
    let method = req.method().clone();
    let path = req.uri().path().to_string();

    let message = format!("Cannot {method} {path}");
    (
        StatusCode::NOT_FOUND,
        Json(NotFound {
            status_code: StatusCode::NOT_FOUND.as_u16(),
            message,
            error: "Not found",
        }),
    )
}

pub struct AppContext {
    services: Arc<Services>,
    client: Arc<Client>,
    network: Network,
    pub block_subsidy: BlockSubsidy,
}

// NOTE(canonbrother): manually scratch cors since CorsLayer + Axum can only be supported in `tower-http 0.5`
async fn cors(request: Request, next: Next) -> Response {
    let mut response = next.run(request).await;

    response
        .headers_mut()
        .append("Access-Control-Allow-Origin", HeaderValue::from_static("*"));
    response.headers_mut().append(
        "Access-Control-Allow-Methods",
        HeaderValue::from_static("GET,POST,PUT,DELETE"),
    );
    response.headers_mut().append(
        "Access-Control-Allow-Headers",
        HeaderValue::from_static("Content-Type"),
    );
    response
        .headers_mut()
        .append("Access-Control-Max-Age", HeaderValue::from_static("10080")); // 60 * 24 * 7

    response
}

pub async fn ocean_router(
    services: &Arc<Services>,
    client: Arc<Client>,
    network: String,
) -> Result<Router> {
    let network = Network::from_str(&network)?;
    let context = Arc::new(AppContext {
        client,
        services: services.clone(),
        block_subsidy: BLOCK_SUBSIDY.get(&network).cloned().unwrap_or_default(),
        network,
    });
    let main_router = Router::new()
        .nest("/address/", address::router(Arc::clone(&context)))
        .nest("/governance", governance::router(Arc::clone(&context)))
        .nest("/loans", loan::router(Arc::clone(&context)))
        .nest("/fee", fee::router(Arc::clone(&context)))
        .nest("/masternodes", masternode::router(Arc::clone(&context)))
        .nest("/oracles", oracle::router(Arc::clone(&context)))
        .nest("/poolpairs", pool_pair::router(Arc::clone(&context)))
        .nest("/prices", prices::router(Arc::clone(&context)))
        .nest("/rawtx", rawtx::router(Arc::clone(&context)))
        .nest("/stats", stats::router(Arc::clone(&context)))
        .nest("/tokens", tokens::router(Arc::clone(&context)))
        .nest("/transactions", transactions::router(Arc::clone(&context)))
        .nest("/blocks", block::router(Arc::clone(&context)))
        .nest("/rpc", rpc::router(Arc::clone(&context)))
        .fallback(not_found);

    let debug_router = Router::new()
        .nest("/debug", debug::router(Arc::clone(&context)))
        .layer(from_fn(localhost_only));

    Ok(Router::new()
        .nest(
            format!("/v0/{}", context.network).as_str(),
            main_router.merge(debug_router),
        )
        .layer(from_fn(cors))
        .layer(middleware::from_fn(logging_middleware)))
}

async fn localhost_only(
    req: Request<Body>,
    next: Next,
) -> std::result::Result<Response, StatusCode> {
    let is_localhost = req
        .extensions()
        .get::<ConnectInfo<SocketAddr>>()
        .map(|connect_info| connect_info.ip().is_loopback())
        .unwrap_or_else(|| {
            req.headers()
                .get("X-Forwarded-For")
                .and_then(|addr| addr.to_str().ok())
                .map(|addr| addr.split(',').next().unwrap_or("").trim() == "127.0.0.1")
                .or_else(|| {
                    req.headers()
                        .get("Host")
                        .and_then(|host| host.to_str().ok())
                        .map(|host| {
                            host.starts_with("localhost:") || host.starts_with("127.0.0.1:")
                        })
                })
                .unwrap_or(false)
        });

    if is_localhost {
        Ok(next.run(req).await)
    } else {
        println!("Access denied: Request is not from localhost");
        Err(StatusCode::FORBIDDEN)
    }
}

const MAX_BODY_SIZE: usize = 1024 * 1024 * 16; // 16MB limit for body logging

async fn logging_middleware(
    OriginalUri(original_uri): OriginalUri,
    req: Request<Body>,
    next: Next,
) -> std::result::Result<impl IntoResponse, StatusCode> {
    let method = req.method().clone();
    let path = req.uri().path().to_owned();
    let query = req.uri().query().unwrap_or("").to_owned();

    debug!("Request: {} {}", method, path);

    if log_enabled!(Level::Trace) {
        let headers = format_headers(req.headers());
        let request_log = json!({
            "method": method.as_str(),
            "path": path,
            "query": query,
            "headers": headers,
            "original_uri": original_uri.to_string(),
        });
        if let Ok(json) = serde_json::to_string(&request_log) {
            trace!("Request: {json}");
        }
    }

    let start = Instant::now();
    let res = next.run(req).await;
    let latency = start.elapsed();

    debug!("Response: {} {} {:?}", method, path, latency);

    if log_enabled!(Level::Trace) {
        let (parts, body) = res.into_parts();
        let bytes = to_bytes(body, MAX_BODY_SIZE).await.unwrap_or_default();
        let body_str = String::from_utf8_lossy(&bytes);

        let response_log = json!({
            "status": parts.status.as_u16(),
            "headers": format_headers(&parts.headers),
            "body": body_str,
        });
        if let Ok(json) = serde_json::to_string(&response_log) {
            trace!("Response: {json}",);
        }

        Ok(Response::from_parts(parts, Body::from(bytes)))
    } else {
        Ok(res)
    }
}

fn format_headers(headers: &HeaderMap) -> serde_json::Value {
    let mut map = serde_json::Map::new();
    for (key, value) in headers.iter() {
        if let Ok(v) = value.to_str() {
            map.insert(
                key.as_str().to_owned(),
                serde_json::Value::String(v.to_owned()),
            );
        }
    }
    serde_json::Value::Object(map)
}

#[cfg(test)]
pub(crate) mod test_helpers {
    use std::{
        io::{BufRead, BufReader, Read, Write},
        net::TcpListener,
        sync::{
            atomic::{AtomicBool, Ordering},
            Arc,
        },
        time::Duration,
    };

    use defichain_rpc::{Auth, Client};
    use serde_json::{json, Value};

    use super::{stats::subsidy::BLOCK_SUBSIDY, AppContext};
    use crate::{indexer::test_helpers::TestServices, network::Network};

    pub(crate) type RpcHandler =
        Arc<dyn Fn(&str, &Value) -> std::result::Result<Value, (i64, String)> + Send + Sync>;

    pub(crate) struct MockApp {
        pub(crate) _services: TestServices,
        pub(crate) ctx: Arc<AppContext>,
        stop: Arc<AtomicBool>,
        addr: std::net::SocketAddr,
        thread: Option<std::thread::JoinHandle<()>>,
    }

    impl Drop for MockApp {
        fn drop(&mut self) {
            self.stop.store(true, Ordering::SeqCst);
            let _ = std::net::TcpStream::connect(self.addr);
            if let Some(h) = self.thread.take() {
                let _ = h.join();
            }
        }
    }

    impl MockApp {
        pub(crate) async fn new<F>(prefix: &str, network: Network, handler: F) -> Self
        where
            F: Fn(&str, &Value) -> std::result::Result<Value, (i64, String)>
                + Send
                + Sync
                + 'static,
        {
            let handler: RpcHandler = Arc::new(handler);
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            let addr = listener.local_addr().unwrap();
            let stop = Arc::new(AtomicBool::new(false));
            let stop_flag = Arc::clone(&stop);

            let thread = std::thread::spawn(move || {
                for stream in listener.incoming() {
                    if stop_flag.load(Ordering::SeqCst) {
                        break;
                    }
                    let Ok(mut stream) = stream else { continue };
                    let _ = stream.set_read_timeout(Some(Duration::from_secs(2)));
                    let mut reader = BufReader::new(stream.try_clone().unwrap());
                    let mut content_len = 0usize;
                    let mut line = String::new();
                    loop {
                        line.clear();
                        match reader.read_line(&mut line) {
                            Ok(0) | Err(_) => break,
                            Ok(_) => {
                                if line == "\r\n" || line == "\n" {
                                    break;
                                }
                                let lower = line.to_ascii_lowercase();
                                if let Some(val) = lower.strip_prefix("content-length:") {
                                    content_len = val.trim().parse().unwrap_or(0);
                                }
                            }
                        }
                    }
                    if content_len == 0 {
                        continue;
                    }
                    let mut body_buf = vec![0u8; content_len];
                    if reader.read_exact(&mut body_buf).is_err() {
                        continue;
                    }
                    let req: Value = match serde_json::from_slice(&body_buf) {
                        Ok(v) => v,
                        Err(_) => continue,
                    };
                    let id = req.get("id").cloned().unwrap_or(json!(1));
                    let method = req
                        .get("method")
                        .and_then(Value::as_str)
                        .unwrap_or_default();
                    let params = req.get("params").cloned().unwrap_or(json!([]));
                    let resp_json = match handler(method, &params) {
                        Ok(result) => json!({
                            "result": result,
                            "error": null,
                            "id": id,
                        }),
                        Err((code, message)) => json!({
                            "result": null,
                            "error": { "code": code, "message": message },
                            "id": id,
                        }),
                    };
                    let resp_body = format!("{}\n", serde_json::to_string(&resp_json).unwrap());
                    let http_resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        resp_body.len(),
                        resp_body
                    );
                    let _ = stream.write_all(http_resp.as_bytes());
                    let _ = stream.flush();
                }
            });

            let client = Arc::new(
                Client::new(&format!("http://{addr}"), Auth::None)
                    .await
                    .unwrap(),
            );
            let test_services = TestServices::new(prefix);
            let ctx = Arc::new(AppContext {
                services: Arc::clone(&test_services.services),
                client,
                block_subsidy: BLOCK_SUBSIDY.get(&network).cloned().unwrap_or_default(),
                network,
            });

            Self {
                _services: test_services,
                ctx,
                stop,
                addr,
                thread: Some(thread),
            }
        }
    }

    pub(crate) fn sample_token_json(symbol: &str, is_dat: bool, is_lps: bool) -> Value {
        json!({
            "symbol": symbol,
            "symbolKey": symbol,
            "name": symbol,
            "decimal": 8,
            "limit": 0,
            "mintable": true,
            "tradeable": true,
            "isDAT": is_dat,
            "isLPS": is_lps,
            "finalized": false,
            "isLoanToken": false,
            "minted": 1000.0,
            "creationTx": "0000000000000000000000000000000000000000000000000000000000000000",
            "creationHeight": 1,
            "destructionTx": "0000000000000000000000000000000000000000000000000000000000000000",
            "destructionHeight": -1
        })
    }

    pub(crate) fn sample_pool_pair_json(
        symbol: &str,
        id_a: &str,
        id_b: &str,
        res_a: f64,
        res_b: f64,
    ) -> Value {
        json!({
            "symbol": symbol,
            "name": symbol,
            "status": true,
            "idTokenA": id_a,
            "idTokenB": id_b,
            "reserveA": res_a,
            "reserveB": res_b,
            "commission": 0.002,
            "totalLiquidity": 1000.0,
            "reserveA/reserveB": if res_b == 0.0 { 0.0 } else { res_a / res_b },
            "reserveB/reserveA": if res_a == 0.0 { 0.0 } else { res_b / res_a },
            "tradeEnabled": true,
            "ownerAddress": "df1qowner",
            "blockCommissionA": 0.0,
            "blockCommissionB": 0.0,
            "rewardPct": 0.1,
            "rewardLoanPct": 0.0,
            "creationTx": "0000000000000000000000000000000000000000000000000000000000000000",
            "creationHeight": 10
        })
    }

    pub(crate) struct TestRouterServer {
        addr: std::net::SocketAddr,
        handle: tokio::task::JoinHandle<()>,
    }

    impl Drop for TestRouterServer {
        fn drop(&mut self) {
            self.handle.abort();
        }
    }

    impl TestRouterServer {
        pub(crate) async fn start(router: axum::Router) -> Self {
            let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr = listener.local_addr().unwrap();
            let handle = tokio::spawn(async move {
                let _ = axum::serve(listener, router).await;
            });
            Self { addr, handle }
        }

        pub(crate) async fn get_json(&self, path: &str) -> (u16, Value) {
            use tokio::io::{AsyncReadExt, AsyncWriteExt};
            let mut stream = tokio::net::TcpStream::connect(self.addr).await.unwrap();
            let req = format!(
                "GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n",
                self.addr.port()
            );
            stream.write_all(req.as_bytes()).await.unwrap();
            let mut raw = String::new();
            stream.read_to_string(&mut raw).await.unwrap();
            let (head, body) = raw.split_once("\r\n\r\n").unwrap_or((&raw, ""));
            let status: u16 = head
                .lines()
                .next()
                .and_then(|l| l.split_whitespace().nth(1))
                .and_then(|s| s.parse().ok())
                .unwrap_or(0);
            let json_val: Value = serde_json::from_str(body.trim()).unwrap_or(Value::Null);
            (status, json_val)
        }
    }
}

#[cfg(test)]
mod tests {
    use axum::{
        body::Body,
        http::{HeaderMap, HeaderValue, Request, StatusCode},
        middleware::from_fn,
        response::IntoResponse,
        routing::get,
        Router,
    };
    use serde_json::json;

    use super::{cors, format_headers, localhost_only, not_found, test_helpers::MockApp};
    use crate::network::Network;

    #[test]
    fn test_format_headers() {
        let mut headers = HeaderMap::new();
        headers.insert("x-test", HeaderValue::from_static("hello"));
        let val = format_headers(&headers);
        assert_eq!(val["x-test"], json!("hello"));
    }

    #[tokio::test]
    async fn test_not_found_and_cors_and_localhost_only() {
        let req = Request::builder().uri("/missing").body(Body::empty()).unwrap();
        let resp = not_found(req).await.into_response();
        assert_eq!(resp.status(), StatusCode::NOT_FOUND);

        // Test cors + localhost_only middleware over an ephemeral listener
        let router = Router::new()
            .route("/ok", get(|| async { "ok" }))
            .layer(from_fn(localhost_only))
            .layer(from_fn(cors));
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let server = tokio::spawn(async move {
            let _ = axum::serve(listener, router).await;
        });

        // Connect with Host: 127.0.0.1:<port> -> allowed
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        let mut stream = tokio::net::TcpStream::connect(addr).await.unwrap();
        stream
            .write_all(format!("GET /ok HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n", addr.port()).as_bytes())
            .await
            .unwrap();
        let mut buf = String::new();
        stream.read_to_string(&mut buf).await.unwrap();
        assert!(buf.contains("200 OK"));
        assert!(buf.contains("access-control-allow-origin: *"));

        // Connect with non-localhost Host -> 403 Forbidden
        let mut stream2 = tokio::net::TcpStream::connect(addr).await.unwrap();
        stream2
            .write_all(b"GET /ok HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n")
            .await
            .unwrap();
        let mut buf2 = String::new();
        stream2.read_to_string(&mut buf2).await.unwrap();
        assert!(buf2.contains("403 Forbidden"));

        server.abort();

        // Also smoke-test MockApp construction
        let app = MockApp::new("api-smoke", Network::Regtest, |_, _| Ok(json!({}))).await;
        assert_eq!(app.ctx.network, Network::Regtest);
    }
}
