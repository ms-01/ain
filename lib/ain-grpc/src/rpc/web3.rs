use std::sync::Arc;

use ain_evm::{bytes::Bytes, evm::EVMServices};
use ethereum_types::H256;
use jsonrpsee::{core::RpcResult, proc_macros::rpc};
use rustc_version_runtime;
use sha3::Digest;

#[rpc(server, client, namespace = "web3")]
pub trait MetachainWeb3RPC {
    /// Returns the current network ID as a string.
    #[method(name = "clientVersion")]
    fn client_version(&self) -> RpcResult<String>;
    /// Returns the current network ID as a string.
    #[method(name = "sha3")]
    fn sha3(&self, input: Bytes) -> RpcResult<H256>;
}

pub struct MetachainWeb3RPCModule {
    _handler: Arc<EVMServices>,
}

impl MetachainWeb3RPCModule {
    #[must_use]
    pub fn new(handler: Arc<EVMServices>) -> Self {
        Self { _handler: handler }
    }
}

impl MetachainWeb3RPCServer for MetachainWeb3RPCModule {
    fn client_version(&self) -> RpcResult<String> {
        let version: String = ain_cpp_imports::get_client_version();
        let os = std::env::consts::OS;
        let arch = std::env::consts::ARCH;
        let rust_version = rustc_version_runtime::version();
        Ok(format!(
            "DeFiChain/{}/{}-{}/rustc-{}",
            version, os, arch, rust_version
        ))
    }

    fn sha3(&self, input: Bytes) -> RpcResult<H256> {
        let keccak_256: [u8; 32] = sha3::Keccak256::digest(input.into_vec()).into();
        Ok(H256::from(keccak_256))
    }
}

#[cfg(test)]
mod tests {
    use std::str::FromStr;

    use ain_evm::bytes::Bytes;
    use ethereum_types::H256;

    use super::{MetachainWeb3RPCModule, MetachainWeb3RPCServer};
    use crate::tests::harness::TestServices;

    #[test]
    fn web3_sha3_matches_known_keccak256_vectors() {
        let services = TestServices::new();
        let module = MetachainWeb3RPCModule::new(services.evm.clone());

        // Keccak-256("")
        let empty = module.sha3(Bytes::new(vec![])).unwrap();
        assert_eq!(
            empty,
            H256::from_str("0xc5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470")
                .unwrap()
        );

        // Keccak-256("hello")
        let hello = module.sha3(Bytes::new(b"hello".to_vec())).unwrap();
        assert_eq!(
            hello,
            H256::from_str("0x1c8aff950685c2ed4bc3174f3472287b56d9517b9c948127319a09a7a36deac8")
                .unwrap()
        );

        // Keccak-256("hello world")
        let hello_world = module.sha3(Bytes::new(b"hello world".to_vec())).unwrap();
        assert_eq!(
            hello_world,
            H256::from_str("0x47173285a8d7341e5e972fc677286384f802f8ef42a5ec5f03bbfa254cb01fad")
                .unwrap()
        );
    }

    #[tokio::test]
    async fn web3_rpc_module_registers_methods_and_serves_sha3_over_jsonrpc() {
        let services = TestServices::new();
        let rpc = MetachainWeb3RPCModule::new(services.evm.clone()).into_rpc();

        let methods: Vec<&str> = rpc.method_names().collect();
        assert!(methods.contains(&"web3_clientVersion"));
        assert!(methods.contains(&"web3_sha3"));

        let (resp, _) = rpc
            .raw_json_request(
                r#"{"jsonrpc":"2.0","id":1,"method":"web3_sha3","params":["0x68656c6c6f"]}"#,
                1,
            )
            .await
            .unwrap();
        let parsed: serde_json::Value = serde_json::from_str(&resp).unwrap();
        assert_eq!(
            parsed["result"],
            "0x1c8aff950685c2ed4bc3174f3472287b56d9517b9c948127319a09a7a36deac8"
        );
    }
}
