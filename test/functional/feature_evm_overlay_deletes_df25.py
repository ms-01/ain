#!/usr/bin/env python3
# Copyright (c) DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test DF25Height EVMBackend overlay deletes clearing on same-block rewrite.

Verifies:
1. Pre-DF25 (height < DF25Height):
   - Same-block 0-value call to a fresh EOA followed by an EVM value transfer
     preserves legacy behavior (recipient balance is wiped to 0 at commit time).
2. Post-DF25 (height >= DF25Height):
   - Same-block 0-value call to a fresh EOA followed by an EVM value transfer
     preserves the recipient's balance.
   - Same-block 0-value call to a fresh EOA followed by a TransferDomain
     DVM->EVM deposit preserves the deposited balance.
   - Spending from the funded EOA advances its post-DF25 nonce monotonically
     and prevents transaction replay.
   - Same-block 0-value call to a precomputed CREATE2 target address followed
     by a factory CREATE2 deployment preserves the deployed bytecode and
     constructor storage.
   - Lone 0-value call to a fresh never-existing address (no subsequent write)
     across a miner (is_miner=true) and a validating peer (is_miner=false,
     exercising trie_remove) completes without panic and produces identical
     block hashes, state roots, and absent account state.
"""

from test_framework.evm_key_pair import EvmKeyPair
from test_framework.test_framework import DefiTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

DF25_HEIGHT = 120
DF25_NONCE_OFFSET = 1_000_000
GAS_PRICE = 10_000_000_000
HIGH_GAS_PRICE = 50_000_000_000
TX_GAS = 200_000
SINK_ADDRESS = "0x00000000000000000000000000000000000000ee"

# Child contract runtime (10 bytes): returns 0x42
CHILD_RUNTIME = "604260005260206000f3"
# Child initcode (24 bytes): SSTORE(0, 0x42), then return CHILD_RUNTIME
CHILD_INITCODE = (
    "6042"                          # PUSH1 0x42
    "6000"                          # PUSH1 0x00
    "55"                            # SSTORE (slot 0 = 0x42)
    "69" + CHILD_RUNTIME            # PUSH10 <CHILD_RUNTIME>
    + "6000"                        # PUSH1 0x00
    "52"                            # MSTORE (bytes 22..32)
    "600a"                          # PUSH1 0x0a (size = 10)
    "6016"                          # PUSH1 0x16 (offset = 22)
    "f3"                            # RETURN
)
# Factory runtime (41 bytes): CREATE2(0, 8, 24, salt=0) deploying CHILD_INITCODE, SSTORE(0, addr)
CREATE2_FACTORY_RUNTIME = (
    "77" + CHILD_INITCODE           # PUSH24 <CHILD_INITCODE>
    + "6000"                        # PUSH1 0x00
    "52"                            # MSTORE (bytes 8..32)
    "6000"                          # PUSH1 0x00 (salt = 0)
    "6018"                          # PUSH1 0x18 (size = 24)
    "6008"                          # PUSH1 0x08 (offset = 8)
    "6000"                          # PUSH1 0x00 (value = 0)
    "f5"                            # CREATE2
    "6000"                          # PUSH1 0x00
    "55"                            # SSTORE (slot 0 = deployed address)
    "00"                            # STOP
)
CREATE2_FACTORY_INITCODE = "0x6029600c60003960296000f3" + CREATE2_FACTORY_RUNTIME


class EvmOverlayDeletesDF25Test(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        node_args = [
            "-dummypos=0",
            "-txnotokens=0",
            "-amkheight=50",
            "-bayfrontheight=51",
            "-dakotaheight=51",
            "-eunosheight=80",
            "-fortcanningheight=82",
            "-fortcanninghillheight=84",
            "-fortcanningroadheight=86",
            "-fortcanningcrunchheight=88",
            "-fortcanningspringheight=90",
            "-fortcanninggreatworldheight=94",
            "-fortcanningepilogueheight=96",
            "-grandcentralheight=101",
            "-metachainheight=105",
            "-df23height=105",
            "-df24height=105",
            f"-df25height={DF25_HEIGHT}",
            "-subsidytest=1",
        ]
        self.extra_args = [node_args, node_args]

    def setup(self):
        self.node = self.nodes[0]
        self.peer = self.nodes[1]
        self.w3 = self.node.w3
        self.dvm_address = self.node.get_genesis_keys().ownerAuthAddress
        self.sender_pair = EvmKeyPair.from_node(self.node)
        self.sender = self.w3.to_checksum_address(self.sender_pair.address)

        self.node.generate(105)
        self.node.setgov(
            {
                "ATTRIBUTES": {
                    "v0/params/feature/evm": "true",
                    "v0/params/feature/transferdomain": "true",
                    "v0/transferdomain/dvm-evm/enabled": "true",
                    "v0/transferdomain/dvm-evm/src-formats": ["p2pkh", "bech32"],
                    "v0/transferdomain/dvm-evm/dest-formats": ["erc55"],
                    "v0/transferdomain/evm-dvm/enabled": "true",
                    "v0/transferdomain/evm-dvm/src-formats": ["erc55"],
                    "v0/transferdomain/evm-dvm/dest-formats": ["p2pkh", "bech32"],
                }
            }
        )
        self.node.generate(2)

        self.node.utxostoaccount({self.dvm_address: "200@DFI"})
        self.node.generate(1)
        self.sync_blocks()

        self.node.transferdomain(
            [
                {
                    "src": {"address": self.dvm_address, "amount": "50@DFI", "domain": 2},
                    "dst": {"address": self.sender, "amount": "50@DFI", "domain": 3},
                    "singlekeycheck": False,
                }
            ]
        )
        self.node.generate(1)
        self.sync_blocks()

    def sign_tx(
        self,
        pair: EvmKeyPair,
        nonce: int,
        to: str = SINK_ADDRESS,
        data: str = "0x",
        value: int = 0,
        gas: int = TX_GAS,
        gas_price: int = GAS_PRICE,
    ):
        tx = {
            "chainId": self.w3.eth.chain_id,
            "nonce": nonce,
            "gas": gas,
            "gasPrice": gas_price,
            "value": value,
        }
        if to is not None:
            tx["to"] = self.w3.to_checksum_address(to)
        if data and data != "0x":
            tx["data"] = data
        return self.w3.eth.account.sign_transaction(tx, pair.privkey)

    def send_raw(
        self,
        pair: EvmKeyPair,
        nonce: int,
        to: str = SINK_ADDRESS,
        data: str = "0x",
        value: int = 0,
        gas: int = TX_GAS,
        gas_price: int = GAS_PRICE,
    ):
        signed = self.sign_tx(
            pair, nonce, to=to, data=data, value=value, gas=gas, gas_price=gas_price
        )
        return self.node.eth_sendRawTransaction(signed.rawTransaction.hex())

    def get_tx_count(self, address: str, block_id: str = "latest") -> int:
        return int(self.node.eth_getTransactionCount(address, block_id), 16)

    def get_balance(self, address: str) -> int:
        return int(self.node.eth_getBalance(address, "latest"), 16)

    def compute_create2_address(self, factory_addr: str, salt_bytes: bytes, initcode_hex: str) -> str:
        initcode_hash = self.w3.keccak(bytes.fromhex(initcode_hex))
        raw = b"\xff" + bytes.fromhex(factory_addr[2:]) + salt_bytes + initcode_hash
        return self.w3.to_checksum_address(self.w3.keccak(raw)[12:].hex())

    def run_test(self):
        self.setup()

        # ------------------------------------------------------------------
        # 1. Pre-DF25 (height < DF25Height): legacy delete-then-write behavior
        # ------------------------------------------------------------------
        self.log.info("1. Pre-DF25: same-block empty-touch + transfer preserves legacy behavior")
        assert self.node.getblockcount() < DF25_HEIGHT - 2
        a_pre = self.w3.to_checksum_address(EvmKeyPair.from_node(self.node).address)
        n = self.get_tx_count(self.sender)

        tx1 = self.send_raw(self.sender_pair, nonce=n, to=a_pre, value=0)
        tx2 = self.send_raw(self.sender_pair, nonce=n + 1, to=a_pre, value=10**18)
        self.node.generate(1)
        self.sync_blocks()

        r1 = self.w3.eth.wait_for_transaction_receipt(tx1)
        r2 = self.w3.eth.wait_for_transaction_receipt(tx2)
        assert_equal(r1["status"], 1)
        assert_equal(r2["status"], 1)
        assert_equal(r1["blockNumber"], r2["blockNumber"])
        # Legacy pre-DF25 behavior: sticky overlay.deletes wipes a_pre at commit
        assert_equal(self.get_balance(a_pre), 0)

        # Advance to DF25Height
        blocks_needed = DF25_HEIGHT - self.node.getblockcount()
        assert blocks_needed > 0
        self.node.generate(blocks_needed)
        self.sync_blocks()
        assert_equal(self.node.getblockcount(), DF25_HEIGHT)

        # ------------------------------------------------------------------
        # 2. Post-DF25: same-block empty-touch + EVM transfer & replay prevention
        # ------------------------------------------------------------------
        self.log.info("2. Post-DF25: same-block empty-touch + EVM transfer preserves balance")
        a_post_pair = EvmKeyPair.from_node(self.node)
        a_post = self.w3.to_checksum_address(a_post_pair.address)
        n = self.get_tx_count(self.sender)
        assert n >= DF25_NONCE_OFFSET

        tx1 = self.send_raw(self.sender_pair, nonce=n, to=a_post, value=0)
        tx2 = self.send_raw(self.sender_pair, nonce=n + 1, to=a_post, value=2 * 10**18)
        self.node.generate(1)
        self.sync_blocks()

        r1 = self.w3.eth.wait_for_transaction_receipt(tx1)
        r2 = self.w3.eth.wait_for_transaction_receipt(tx2)
        assert_equal(r1["status"], 1)
        assert_equal(r2["status"], 1)
        assert_equal(r1["blockNumber"], r2["blockNumber"])
        assert_equal(self.get_balance(a_post), 2 * 10**18)
        assert_equal(self.get_tx_count(a_post), DF25_NONCE_OFFSET)

        # Spend from a_post and verify nonce advances and replay is rejected
        self.log.info("3. Post-DF25: funded EOA spends from offset nonce and replay is rejected")
        spend_signed = self.sign_tx(
            a_post_pair, nonce=DF25_NONCE_OFFSET, to=SINK_ADDRESS, value=5 * 10**17
        )
        spend_hash = self.node.eth_sendRawTransaction(spend_signed.rawTransaction.hex())
        self.node.generate(1)
        self.sync_blocks()

        spend_receipt = self.w3.eth.wait_for_transaction_receipt(spend_hash)
        assert_equal(spend_receipt["status"], 1)
        assert_equal(self.get_tx_count(a_post), DF25_NONCE_OFFSET + 1)

        assert_raises_rpc_error(
            -32001,
            None,
            self.node.eth_sendRawTransaction,
            spend_signed.rawTransaction.hex(),
        )

        # ------------------------------------------------------------------
        # 4. Post-DF25: same-block empty-touch + TransferDomain DVM->EVM deposit
        # ------------------------------------------------------------------
        self.log.info("4. Post-DF25: same-block empty-touch + TransferDomain deposit preserves balance")
        b_post = self.w3.to_checksum_address(EvmKeyPair.from_node(self.node).address)
        n = self.get_tx_count(self.sender)

        # Prioritise the 0-value EVM call so CreateNewBlock orders it before TransferDomain
        touch_tx = self.send_raw(
            self.sender_pair, nonce=n, to=b_post, value=0, gas_price=HIGH_GAS_PRICE
        )
        mempool_after_touch = self.node.getrawmempool()
        assert_equal(len(mempool_after_touch), 1)
        touch_dvm_txid = mempool_after_touch[0]
        self.node.prioritisetransaction(touch_dvm_txid, 0, 1_000_000)
        td_txid = self.node.transferdomain(
            [
                {
                    "src": {"address": self.dvm_address, "amount": "5@DFI", "domain": 2},
                    "dst": {"address": b_post, "amount": "5@DFI", "domain": 3},
                    "singlekeycheck": False,
                }
            ]
        )
        self.node.generate(1)
        self.sync_blocks()

        touch_receipt = self.w3.eth.wait_for_transaction_receipt(touch_tx)
        assert_equal(touch_receipt["status"], 1)
        block_txs = self.node.getblock(self.node.getbestblockhash())["tx"]
        assert td_txid in block_txs
        assert touch_dvm_txid in block_txs
        assert block_txs.index(touch_dvm_txid) < block_txs.index(td_txid)
        assert_equal(self.get_balance(b_post), 5 * 10**18)

        # ------------------------------------------------------------------
        # 5. Post-DF25: same-block empty-touch + CREATE2 contract deployment
        # ------------------------------------------------------------------
        self.log.info("5. Post-DF25: same-block empty-touch + CREATE2 deployment preserves code & storage")
        n = self.get_tx_count(self.sender)
        deploy_factory_tx = self.send_raw(
            self.sender_pair,
            nonce=n,
            to=None,
            data=CREATE2_FACTORY_INITCODE,
            gas=500_000,
        )
        self.node.generate(1)
        self.sync_blocks()
        factory_receipt = self.w3.eth.wait_for_transaction_receipt(deploy_factory_tx)
        assert_equal(factory_receipt["status"], 1)
        factory_addr = self.w3.to_checksum_address(factory_receipt["contractAddress"])

        c_post = self.compute_create2_address(factory_addr, b"\x00" * 32, CHILD_INITCODE)
        assert_equal(self.node.eth_getCode(c_post, "latest"), "0x")

        n = self.get_tx_count(self.sender)
        touch_c_tx = self.send_raw(self.sender_pair, nonce=n, to=c_post, value=0)
        create2_tx = self.send_raw(
            self.sender_pair, nonce=n + 1, to=factory_addr, data="0x", gas=500_000
        )
        self.node.generate(1)
        self.sync_blocks()

        touch_c_receipt = self.w3.eth.wait_for_transaction_receipt(touch_c_tx)
        create2_receipt = self.w3.eth.wait_for_transaction_receipt(create2_tx)
        assert_equal(touch_c_receipt["status"], 1)
        assert_equal(create2_receipt["status"], 1)
        assert_equal(touch_c_receipt["blockNumber"], create2_receipt["blockNumber"])

        stored_addr = "0x" + self.node.eth_getStorageAt(factory_addr, "0x0", "latest")[-40:]
        assert_equal(self.w3.to_checksum_address(stored_addr), c_post)
        assert_equal(self.node.eth_getCode(c_post, "latest"), "0x" + CHILD_RUNTIME)
        assert_equal(int(self.node.eth_getStorageAt(c_post, "0x0", "latest"), 16), 0x42)

        # ------------------------------------------------------------------
        # 6. Post-DF25: lone empty-touch delete across miner and validating peer
        # ------------------------------------------------------------------
        self.log.info(
            "6. Post-DF25: lone empty-touch delete across miner and validating peer"
        )
        d_lone = self.w3.to_checksum_address(EvmKeyPair.from_node(self.node).address)
        assert_equal(self.get_balance(d_lone), 0)
        assert_equal(self.node.eth_getCode(d_lone, "latest"), "0x")
        assert_equal(self.get_tx_count(d_lone), DF25_NONCE_OFFSET)

        n = self.get_tx_count(self.sender)
        lone_touch_tx = self.send_raw(self.sender_pair, nonce=n, to=d_lone, value=0)
        self.node.generate(1)
        self.sync_blocks()

        lone_receipt = self.w3.eth.wait_for_transaction_receipt(lone_touch_tx)
        assert_equal(lone_receipt["status"], 1)

        # Verify both miner (is_miner=true) and validating peer (is_miner=false,
        # calling trie_remove on the absent address) agree on block hash, EVM
        # stateRoot, and absent account state.
        assert_equal(self.node.getbestblockhash(), self.peer.getbestblockhash())
        miner_evm_block = self.node.eth_getBlockByNumber("latest", False)
        peer_evm_block = self.peer.eth_getBlockByNumber("latest", False)
        assert_equal(miner_evm_block["hash"], peer_evm_block["hash"])
        assert_equal(miner_evm_block["stateRoot"], peer_evm_block["stateRoot"])

        for check_node in self.nodes:
            assert_equal(int(check_node.eth_getBalance(d_lone, "latest"), 16), 0)
            assert_equal(check_node.eth_getCode(d_lone, "latest"), "0x")
            assert_equal(
                int(check_node.eth_getTransactionCount(d_lone, "latest"), 16),
                DF25_NONCE_OFFSET,
            )


if __name__ == "__main__":
    EvmOverlayDeletesDF25Test().main()
