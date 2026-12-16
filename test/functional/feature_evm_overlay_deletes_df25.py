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
   - Double intra-block SELFDESTRUCT of a funded contract transfers its balance
     to the beneficiary exactly once (no duplicate balance transfer) and leaves the
     contract with zero balance, empty bytecode, zeroed storage, and offset
     nonce across both miner and validating peer.
   - Same-block SELFDESTRUCT followed by a value transfer to the destroyed
     contract address preserves only the new transfer value with empty bytecode
     and zeroed storage across both nodes.
   - Same-block SELFDESTRUCT followed by CREATE2 redeployment at the identical
     address preserves the new balance, bytecode, and fresh constructor storage
     without resurrecting the destroyed contract's old balance or storage.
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

# Generic calldata CREATE2 factory runtime (17 bytes):
# Copies calldata as initcode, forwards msg.value, executes CREATE2 with salt=0,
# and stores the deployed address in slot 0.
CALLDATA_CREATE2_FACTORY_RUNTIME = (
    "36"                            # CALLDATASIZE
    "6000"                          # PUSH1 0x00 (calldata offset)
    "6000"                          # PUSH1 0x00 (memory dest offset)
    "37"                            # CALLDATACOPY
    "6000"                          # PUSH1 0x00 (salt = 0)
    "36"                            # CALLDATASIZE (initcode size)
    "6000"                          # PUSH1 0x00 (memory offset)
    "34"                            # CALLVALUE (forward msg.value)
    "f5"                            # CREATE2
    "6000"                          # PUSH1 0x00
    "55"                            # SSTORE (slot 0 = deployed address)
    "00"                            # STOP
)
CALLDATA_CREATE2_FACTORY_INITCODE = (
    "0x6011600c60003960116000f3" + CALLDATA_CREATE2_FACTORY_RUNTIME
)


def build_selfdestruct_initcode(beneficiary: str):
    """Build (initcode_hex, runtime_hex) for a contract that sets slot[0]=0xde
    in its constructor and executes SELFDESTRUCT(beneficiary) on any call.
    """
    beneficiary_hex = beneficiary.lower().removeprefix("0x")
    assert len(beneficiary_hex) == 40
    # Runtime (22 bytes = 0x16): PUSH20 <beneficiary>; SELFDESTRUCT
    runtime = "73" + beneficiary_hex + "ff"
    assert len(runtime) == 44
    # Constructor prefix (17 bytes = 0x11): SSTORE(0, 0xde), CODECOPY + RETURN runtime
    prefix = (
        "60de"                      # PUSH1 0xde
        "6000"                      # PUSH1 0x00
        "55"                        # SSTORE (slot 0 = 0xde)
        "6016"                      # PUSH1 0x16 (runtime size = 22)
        "6011"                      # PUSH1 0x11 (runtime offset = 17)
        "6000"                      # PUSH1 0x00 (memory dest = 0)
        "39"                        # CODECOPY
        "6016"                      # PUSH1 0x16 (size = 22)
        "6000"                      # PUSH1 0x00 (offset = 0)
        "f3"                        # RETURN
    )
    assert len(prefix) == 34
    return prefix + runtime, runtime


def build_conditional_selfdestruct_initcode(beneficiary: str):
    """Build (initcode_hex, runtime_hex) for a contract that sets slot[0]=0xde
    in its constructor and whose runtime executes SELFDESTRUCT(beneficiary) on
    empty calldata, or writes slot[1]=0xaa on non-empty calldata.
    """
    beneficiary_hex = beneficiary.lower().removeprefix("0x")
    assert len(beneficiary_hex) == 40
    # Runtime (33 bytes = 0x21):
    #   pc 0x00: CALLDATASIZE
    #   pc 0x01: PUSH1 0x1a
    #   pc 0x03: JUMPI
    #   pc 0x04: PUSH20 <beneficiary>
    #   pc 0x19: SELFDESTRUCT
    #   pc 0x1a: JUMPDEST
    #   pc 0x1b: PUSH1 0xaa; PUSH1 0x01; SSTORE; STOP
    runtime = (
        "36"                        # CALLDATASIZE
        "601a"                      # PUSH1 0x1a (JUMPDEST offset = 26)
        "57"                        # JUMPI
        "73" + beneficiary_hex      # PUSH20 <beneficiary>
        + "ff"                      # SELFDESTRUCT
        "5b"                        # JUMPDEST
        "60aa"                      # PUSH1 0xaa
        "6001"                      # PUSH1 0x01
        "55"                        # SSTORE (slot 1 = 0xaa)
        "00"                        # STOP
    )
    assert len(runtime) == 66
    # Constructor prefix (17 bytes = 0x11): SSTORE(0, 0xde), CODECOPY + RETURN runtime
    prefix = (
        "60de"                      # PUSH1 0xde
        "6000"                      # PUSH1 0x00
        "55"                        # SSTORE (slot 0 = 0xde)
        "6021"                      # PUSH1 0x21 (runtime size = 33)
        "6011"                      # PUSH1 0x11 (runtime offset = 17)
        "6000"                      # PUSH1 0x00 (memory dest = 0)
        "39"                        # CODECOPY
        "6021"                      # PUSH1 0x21 (size = 33)
        "6000"                      # PUSH1 0x00 (offset = 0)
        "f3"                        # RETURN
    )
    assert len(prefix) == 34
    return prefix + runtime, runtime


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

    def assert_nodes_in_sync(self):
        assert_equal(self.node.getbestblockhash(), self.peer.getbestblockhash())
        miner_evm_block = self.node.eth_getBlockByNumber("latest", False)
        peer_evm_block = self.peer.eth_getBlockByNumber("latest", False)
        assert_equal(miner_evm_block["hash"], peer_evm_block["hash"])
        assert_equal(miner_evm_block["stateRoot"], peer_evm_block["stateRoot"])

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
        self.assert_nodes_in_sync()

        for check_node in self.nodes:
            assert_equal(int(check_node.eth_getBalance(d_lone, "latest"), 16), 0)
            assert_equal(check_node.eth_getCode(d_lone, "latest"), "0x")
            assert_equal(
                int(check_node.eth_getTransactionCount(d_lone, "latest"), 16),
                DF25_NONCE_OFFSET,
            )

        # ------------------------------------------------------------------
        # 7. Post-DF25: double intra-block SELFDESTRUCT transfers balance once
        # ------------------------------------------------------------------
        self.log.info(
            "7. Post-DF25: double intra-block SELFDESTRUCT transfers balance exactly once"
        )
        beneficiary1 = self.w3.to_checksum_address(
            EvmKeyPair.from_node(self.node).address
        )
        sd1_initcode, sd1_runtime = build_selfdestruct_initcode(beneficiary1)
        sd1_value = 3 * 10**18

        n = self.get_tx_count(self.sender)
        deploy_sd1_tx = self.send_raw(
            self.sender_pair,
            nonce=n,
            to=None,
            data="0x" + sd1_initcode,
            value=sd1_value,
            gas=500_000,
        )
        self.node.generate(1)
        self.sync_blocks()

        deploy_sd1_receipt = self.w3.eth.wait_for_transaction_receipt(deploy_sd1_tx)
        assert_equal(deploy_sd1_receipt["status"], 1)
        sd1_addr = self.w3.to_checksum_address(deploy_sd1_receipt["contractAddress"])

        assert_equal(self.get_balance(sd1_addr), sd1_value)
        assert_equal(self.node.eth_getCode(sd1_addr, "latest"), "0x" + sd1_runtime)
        assert_equal(int(self.node.eth_getStorageAt(sd1_addr, "0x0", "latest"), 16), 0xDE)
        assert_equal(self.get_balance(beneficiary1), 0)

        # Submit two nonce-ordered calls to sd1_addr in the same block
        n = self.get_tx_count(self.sender)
        sd1_call1 = self.send_raw(self.sender_pair, nonce=n, to=sd1_addr, value=0)
        sd1_call2 = self.send_raw(self.sender_pair, nonce=n + 1, to=sd1_addr, value=0)
        self.node.generate(1)
        self.sync_blocks()

        r1 = self.w3.eth.wait_for_transaction_receipt(sd1_call1)
        r2 = self.w3.eth.wait_for_transaction_receipt(sd1_call2)
        assert_equal(r1["status"], 1)
        assert_equal(r2["status"], 1)
        assert_equal(r1["blockNumber"], r2["blockNumber"])

        self.assert_nodes_in_sync()
        for check_node in self.nodes:
            assert_equal(
                int(check_node.eth_getBalance(beneficiary1, "latest"), 16),
                sd1_value,
            )
            assert_equal(int(check_node.eth_getBalance(sd1_addr, "latest"), 16), 0)
            assert_equal(check_node.eth_getCode(sd1_addr, "latest"), "0x")
            assert_equal(
                int(check_node.eth_getStorageAt(sd1_addr, "0x0", "latest"), 16), 0
            )
            assert_equal(
                int(check_node.eth_getTransactionCount(sd1_addr, "latest"), 16),
                DF25_NONCE_OFFSET,
            )

        # ------------------------------------------------------------------
        # 8. Post-DF25: same-block SELFDESTRUCT followed by value transfer
        # ------------------------------------------------------------------
        self.log.info(
            "8. Post-DF25: same-block SELFDESTRUCT + value transfer preserves only new value"
        )
        beneficiary2 = self.w3.to_checksum_address(
            EvmKeyPair.from_node(self.node).address
        )
        sd2_initcode, sd2_runtime = build_selfdestruct_initcode(beneficiary2)
        sd2_value = 2 * 10**18
        sd2_refund_value = 1 * 10**18

        n = self.get_tx_count(self.sender)
        deploy_sd2_tx = self.send_raw(
            self.sender_pair,
            nonce=n,
            to=None,
            data="0x" + sd2_initcode,
            value=sd2_value,
            gas=500_000,
        )
        self.node.generate(1)
        self.sync_blocks()

        deploy_sd2_receipt = self.w3.eth.wait_for_transaction_receipt(deploy_sd2_tx)
        assert_equal(deploy_sd2_receipt["status"], 1)
        sd2_addr = self.w3.to_checksum_address(deploy_sd2_receipt["contractAddress"])
        assert_equal(self.get_balance(sd2_addr), sd2_value)
        assert_equal(self.node.eth_getCode(sd2_addr, "latest"), "0x" + sd2_runtime)
        assert_equal(int(self.node.eth_getStorageAt(sd2_addr, "0x0", "latest"), 16), 0xDE)

        n = self.get_tx_count(self.sender)
        sd2_destroy_tx = self.send_raw(self.sender_pair, nonce=n, to=sd2_addr, value=0)
        sd2_transfer_tx = self.send_raw(
            self.sender_pair, nonce=n + 1, to=sd2_addr, value=sd2_refund_value
        )
        self.node.generate(1)
        self.sync_blocks()

        r1 = self.w3.eth.wait_for_transaction_receipt(sd2_destroy_tx)
        r2 = self.w3.eth.wait_for_transaction_receipt(sd2_transfer_tx)
        assert_equal(r1["status"], 1)
        assert_equal(r2["status"], 1)
        assert_equal(r1["blockNumber"], r2["blockNumber"])

        self.assert_nodes_in_sync()
        for check_node in self.nodes:
            assert_equal(
                int(check_node.eth_getBalance(beneficiary2, "latest"), 16),
                sd2_value,
            )
            assert_equal(
                int(check_node.eth_getBalance(sd2_addr, "latest"), 16),
                sd2_refund_value,
            )
            assert_equal(check_node.eth_getCode(sd2_addr, "latest"), "0x")
            assert_equal(
                int(check_node.eth_getStorageAt(sd2_addr, "0x0", "latest"), 16), 0
            )

        # ------------------------------------------------------------------
        # 9. Post-DF25: same-block SELFDESTRUCT followed by CREATE2 redeployment
        # ------------------------------------------------------------------
        self.log.info(
            "9. Post-DF25: same-block SELFDESTRUCT + CREATE2 redeployment clears old storage"
        )
        n = self.get_tx_count(self.sender)
        deploy_c2_factory_tx = self.send_raw(
            self.sender_pair,
            nonce=n,
            to=None,
            data=CALLDATA_CREATE2_FACTORY_INITCODE,
            gas=500_000,
        )
        self.node.generate(1)
        self.sync_blocks()

        c2_factory_receipt = self.w3.eth.wait_for_transaction_receipt(
            deploy_c2_factory_tx
        )
        assert_equal(c2_factory_receipt["status"], 1)
        c2_factory_addr = self.w3.to_checksum_address(
            c2_factory_receipt["contractAddress"]
        )

        beneficiary3 = self.w3.to_checksum_address(
            EvmKeyPair.from_node(self.node).address
        )
        sd3_initcode, sd3_runtime = build_conditional_selfdestruct_initcode(
            beneficiary3
        )
        sd3_addr = self.compute_create2_address(
            c2_factory_addr, b"\x00" * 32, sd3_initcode
        )
        sd3_initial_value = 2 * 10**18
        sd3_redeploy_value = 1 * 10**18

        # Initial CREATE2 deployment of C3 with value = 2 DFI
        n = self.get_tx_count(self.sender)
        sd3_deploy_tx = self.send_raw(
            self.sender_pair,
            nonce=n,
            to=c2_factory_addr,
            data="0x" + sd3_initcode,
            value=sd3_initial_value,
            gas=500_000,
        )
        self.node.generate(1)
        self.sync_blocks()

        sd3_deploy_receipt = self.w3.eth.wait_for_transaction_receipt(sd3_deploy_tx)
        assert_equal(sd3_deploy_receipt["status"], 1)
        stored_c3 = "0x" + self.node.eth_getStorageAt(c2_factory_addr, "0x0", "latest")[-40:]
        assert_equal(self.w3.to_checksum_address(stored_c3), sd3_addr)
        assert_equal(self.get_balance(sd3_addr), sd3_initial_value)
        assert_equal(self.node.eth_getCode(sd3_addr, "latest"), "0x" + sd3_runtime)
        assert_equal(int(self.node.eth_getStorageAt(sd3_addr, "0x0", "latest"), 16), 0xDE)
        assert_equal(int(self.node.eth_getStorageAt(sd3_addr, "0x1", "latest"), 16), 0)

        # Write slot[1] = 0xaa in a prior block so it is committed in trie storage
        n = self.get_tx_count(self.sender)
        sd3_write_tx = self.send_raw(
            self.sender_pair, nonce=n, to=sd3_addr, data="0x01", value=0
        )
        self.node.generate(1)
        self.sync_blocks()

        sd3_write_receipt = self.w3.eth.wait_for_transaction_receipt(sd3_write_tx)
        assert_equal(sd3_write_receipt["status"], 1)
        assert_equal(int(self.node.eth_getStorageAt(sd3_addr, "0x1", "latest"), 16), 0xAA)

        # In a single post-DF25 block: SELFDESTRUCT C3, then redeploy C3 via CREATE2
        n = self.get_tx_count(self.sender)
        sd3_destroy_tx = self.send_raw(
            self.sender_pair, nonce=n, to=sd3_addr, data="0x", value=0
        )
        sd3_redeploy_tx = self.send_raw(
            self.sender_pair,
            nonce=n + 1,
            to=c2_factory_addr,
            data="0x" + sd3_initcode,
            value=sd3_redeploy_value,
            gas=500_000,
        )
        self.node.generate(1)
        self.sync_blocks()

        r1 = self.w3.eth.wait_for_transaction_receipt(sd3_destroy_tx)
        r2 = self.w3.eth.wait_for_transaction_receipt(sd3_redeploy_tx)
        assert_equal(r1["status"], 1)
        assert_equal(r2["status"], 1)
        assert_equal(r1["blockNumber"], r2["blockNumber"])

        self.assert_nodes_in_sync()
        for check_node in self.nodes:
            stored_c3 = "0x" + check_node.eth_getStorageAt(
                c2_factory_addr, "0x0", "latest"
            )[-40:]
            assert_equal(self.w3.to_checksum_address(stored_c3), sd3_addr)
            assert_equal(
                int(check_node.eth_getBalance(beneficiary3, "latest"), 16),
                sd3_initial_value,
            )
            assert_equal(
                int(check_node.eth_getBalance(sd3_addr, "latest"), 16),
                sd3_redeploy_value,
            )
            assert_equal(check_node.eth_getCode(sd3_addr, "latest"), "0x" + sd3_runtime)
            assert_equal(
                int(check_node.eth_getStorageAt(sd3_addr, "0x0", "latest"), 16), 0xDE
            )
            assert_equal(
                int(check_node.eth_getStorageAt(sd3_addr, "0x1", "latest"), 16), 0
            )


if __name__ == "__main__":
    EvmOverlayDeletesDF25Test().main()
