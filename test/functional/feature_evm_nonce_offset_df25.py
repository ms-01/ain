#!/usr/bin/env python3
# Copyright (c) DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test DF25Height lazy EVM nonce offset end-to-end.

Verifies:
1. Pre-DF25 (tip < DF25Height - 1): normal 0-based nonces, TransferDomain,
   historical block snapshot, and pre-DF25 future-nonce mempool acceptance.
2. Boundary (tip == DF25Height - 1, next block == DF25Height):
   - Pre-DF25 mempool tx is evicted via MempoolRulesChangedBetween.
   - eth_getTransactionCount("latest" / "pending") reflects +1_000_000 offset
     for EOAs (both used and untouched).
   - Historical eth_getTransactionCount(pre_df25_block) remains un-offset.
   - Replay / low-nonce txs (< 1_000_000) are rejected.
   - A boundary tx submitted at tip == DF25Height - 1 is mined into block
     DF25Height without double-offsetting.
3. Post-DF25 (height >= DF25Height):
   - Replay txs remain rejected.
   - Subsequent auto-nonce tx advances monotonically without double-offset.
   - TransferDomain DVM->EVM and EVM->DVM succeed.
   - Contract deployment, CREATE child deployment, and SSTORE call succeed,
     and contract nonces remain raw (not offset by 1_000_000).
   - Historical eth_getTransactionCount(pre_df25_block) remains un-offset.
4. Reorg rollback below DF25Height:
   - Invalidating back to DF25Height - 2 reverts latest/pending nonces to
     pre-DF25 values and allows mining nonce 3 again.
"""

from test_framework.evm_key_pair import EvmKeyPair
from test_framework.test_framework import DefiTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

DF25_HEIGHT = 120
DF25_NONCE_OFFSET = 1_000_000
GAS_PRICE = 10_000_000_000
TX_GAS = 200_000
SINK_ADDRESS = "0x00000000000000000000000000000000000000ee"

# Minimal factory contract bytecode:
# - Empty calldata: CREATEs a 1-byte child contract and stores its address in slot 0.
# - Non-empty calldata: stores the first 32-byte calldata word in slot 1.
FACTORY_RUNTIME = (
    "36"            # CALLDATASIZE
    "6018"          # PUSH1 0x18
    "57"            # JUMPI
    "6460016000f3"  # PUSH5 0x60016000f3 (child initcode: PUSH1 1, PUSH1 0, RETURN)
    "6000"          # PUSH1 0x00
    "52"            # MSTORE
    "6005"          # PUSH1 0x05 (size)
    "601b"          # PUSH1 0x1b (offset = 27)
    "6000"          # PUSH1 0x00 (value)
    "f0"            # CREATE
    "6000"          # PUSH1 0x00
    "55"            # SSTORE (slot 0 = child address)
    "00"            # STOP
    "5b"            # JUMPDEST (0x18)
    "6000"          # PUSH1 0x00
    "35"            # CALLDATALOAD
    "6001"          # PUSH1 0x01
    "55"            # SSTORE (slot 1 = calldata word)
    "00"            # STOP
)
FACTORY_INITCODE = "0x6020600c60003960206000f3" + FACTORY_RUNTIME


class EvmNonceOffsetDF25Test(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.extra_args = [
            [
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
        ]

    def setup(self):
        self.node = self.nodes[0]
        self.w3 = self.node.w3
        self.dvm_address = self.node.get_genesis_keys().ownerAuthAddress
        self.eoa_pair = EvmKeyPair.from_node(self.node)
        self.fresh_pair = EvmKeyPair.from_node(self.node)
        self.eoa = self.w3.to_checksum_address(self.eoa_pair.address)
        self.fresh_eoa = self.w3.to_checksum_address(self.fresh_pair.address)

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

    def sign_tx(self, pair: EvmKeyPair, nonce: int, to: str = SINK_ADDRESS, data: str = "0x", value: int = 0, gas: int = TX_GAS):
        tx = {
            "chainId": self.w3.eth.chain_id,
            "nonce": nonce,
            "gas": gas,
            "gasPrice": GAS_PRICE,
            "value": value,
        }
        if to is not None:
            tx["to"] = self.w3.to_checksum_address(to)
        if data and data != "0x":
            tx["data"] = data
        return self.w3.eth.account.sign_transaction(tx, pair.privkey)

    def send_raw(self, pair: EvmKeyPair, nonce: int, to: str = SINK_ADDRESS, data: str = "0x", value: int = 0, gas: int = TX_GAS):
        signed = self.sign_tx(pair, nonce, to=to, data=data, value=value, gas=gas)
        return self.node.eth_sendRawTransaction(signed.rawTransaction.hex())

    def get_tx_count(self, address: str, block_id: str = "latest") -> int:
        return int(self.node.eth_getTransactionCount(address, block_id), 16)

    def run_test(self):
        self.setup()

        # ------------------------------------------------------------------
        # 1. Pre-DF25 (tip < DF25Height - 1)
        # ------------------------------------------------------------------
        self.log.info("1. Pre-DF25: TransferDomain, 0-based nonces, and future-nonce mempool tx")
        self.node.transferdomain(
            [
                {
                    "src": {"address": self.dvm_address, "amount": "50@DFI", "domain": 2},
                    "dst": {"address": self.eoa, "amount": "50@DFI", "domain": 3},
                    "singlekeycheck": False,
                }
            ]
        )
        self.node.generate(1)
        assert self.node.getblockcount() < DF25_HEIGHT - 2

        assert_equal(self.get_tx_count(self.eoa, "latest"), 0)
        assert_equal(self.get_tx_count(self.fresh_eoa, "latest"), 0)

        for n in range(3):
            tx_hash = self.send_raw(self.eoa_pair, nonce=n)
            self.node.generate(1)
            receipt = self.w3.eth.wait_for_transaction_receipt(tx_hash)
            assert_equal(receipt["status"], 1)

        assert_equal(self.get_tx_count(self.eoa, "latest"), 3)
        assert_equal(self.get_tx_count(self.eoa, "pending"), 3)
        pre_df25_block_hex = self.node.eth_blockNumber()

        # Advance to tip == DF25Height - 2
        blocks_needed = (DF25_HEIGHT - 2) - self.node.getblockcount()
        assert blocks_needed >= 0
        if blocks_needed > 0:
            self.node.generate(blocks_needed)
        assert_equal(self.node.getblockcount(), DF25_HEIGHT - 2)

        # Submit a future-nonce pre-DF25 EVM tx (nonce = 10); accepted pre-DF25
        # but unmined at DF25Height - 1 due to nonce gap 3..9.
        self.send_raw(self.eoa_pair, nonce=10)
        assert_equal(len(self.node.getrawmempool()), 1)

        # ------------------------------------------------------------------
        # 2. Boundary (tip == DF25Height - 1, prospective next block == DF25Height)
        # ------------------------------------------------------------------
        self.log.info("2. Boundary (tip == DF25Height - 1): mempool eviction, offset queries, replay rejection")
        self.node.generate(1)
        assert_equal(self.node.getblockcount(), DF25_HEIGHT - 1)
        boundary_block_hash = self.node.getbestblockhash()

        # CTxMemPool::removeForBlock checks MempoolRulesChangedBetween with
        # prospectiveHeight = nBlockHeight + 1 == DF25Height, evicting the
        # pre-DF25 nonce=10 tx immediately at tip == DF25Height - 1.
        assert_equal(len(self.node.getrawmempool()), 0)

        # latest and pending now reflect +DF25_NONCE_OFFSET for EOAs
        assert_equal(self.get_tx_count(self.eoa, "latest"), DF25_NONCE_OFFSET + 3)
        assert_equal(self.get_tx_count(self.eoa, "pending"), DF25_NONCE_OFFSET + 3)
        assert_equal(self.get_tx_count(self.fresh_eoa, "latest"), DF25_NONCE_OFFSET)
        assert_equal(self.get_tx_count(self.fresh_eoa, "pending"), DF25_NONCE_OFFSET)

        # Historical query at pre-DF25 block remains un-offset
        assert_equal(self.get_tx_count(self.eoa, pre_df25_block_hex), 3)

        # Replay / low-nonce txs are rejected at the boundary
        for low_nonce in (0, 3, DF25_NONCE_OFFSET - 1):
            signed_low = self.sign_tx(self.eoa_pair, nonce=low_nonce)
            assert_raises_rpc_error(
                -32001,
                "nonce below DF25 minimum offset",
                self.node.eth_sendRawTransaction,
                signed_low.rawTransaction.hex(),
            )

        # Submit a valid tx at the boundary (tip == DF25Height - 1) and mine
        # it into block DF25Height; verify no double-offsetting.
        boundary_tx_hash = self.send_raw(self.eoa_pair, nonce=DF25_NONCE_OFFSET + 3)
        assert_equal(len(self.node.getrawmempool()), 1)
        assert_equal(self.get_tx_count(self.eoa, "pending"), DF25_NONCE_OFFSET + 4)

        self.node.generate(1)
        assert_equal(self.node.getblockcount(), DF25_HEIGHT)
        assert_equal(len(self.node.getrawmempool()), 0)
        boundary_receipt = self.w3.eth.wait_for_transaction_receipt(boundary_tx_hash)
        assert_equal(boundary_receipt["status"], 1)
        assert_equal(self.get_tx_count(self.eoa, "latest"), DF25_NONCE_OFFSET + 4)
        assert_equal(self.get_tx_count(self.eoa, "pending"), DF25_NONCE_OFFSET + 4)

        # ------------------------------------------------------------------
        # 3. Post-DF25 (height >= DF25Height)
        # ------------------------------------------------------------------
        self.log.info("3. Post-DF25: replay rejection, auto-nonce, TransferDomain, contracts, historical query")
        for low_nonce in (0, 3, DF25_NONCE_OFFSET - 1):
            signed_low = self.sign_tx(self.eoa_pair, nonce=low_nonce)
            assert_raises_rpc_error(
                -32001,
                "nonce below DF25 minimum offset",
                self.node.eth_sendRawTransaction,
                signed_low.rawTransaction.hex(),
            )

        # Auto-nonce via eth_sendTransaction advances monotonically (no double-offset)
        auto_tx_hash = self.node.eth_sendTransaction(
            {
                "from": self.eoa,
                "to": SINK_ADDRESS,
                "gas": hex(TX_GAS),
                "gasPrice": hex(GAS_PRICE),
                "value": "0x0",
            }
        )
        self.node.generate(1)
        auto_receipt = self.w3.eth.wait_for_transaction_receipt(auto_tx_hash)
        assert_equal(auto_receipt["status"], 1)
        assert_equal(self.get_tx_count(self.eoa, "latest"), DF25_NONCE_OFFSET + 5)

        # TransferDomain DVM->EVM and EVM->DVM both succeed post-DF25
        self.node.transferdomain(
            [
                {
                    "src": {"address": self.dvm_address, "amount": "10@DFI", "domain": 2},
                    "dst": {"address": self.eoa, "amount": "10@DFI", "domain": 3},
                    "singlekeycheck": False,
                }
            ]
        )
        self.node.generate(1)

        nonce_before_evm_dvm = self.get_tx_count(self.eoa, "latest")
        self.node.transferdomain(
            [
                {
                    "src": {"address": self.eoa, "amount": "5@DFI", "domain": 3},
                    "dst": {"address": self.dvm_address, "amount": "5@DFI", "domain": 2},
                    "singlekeycheck": False,
                }
            ]
        )
        self.node.generate(1)
        assert_equal(self.get_tx_count(self.eoa, "latest"), nonce_before_evm_dvm + 1)

        # Deploy minimal factory contract post-DF25
        deploy_nonce = self.get_tx_count(self.eoa, "latest")
        deploy_tx_hash = self.send_raw(
            self.eoa_pair,
            nonce=deploy_nonce,
            to=None,
            data=FACTORY_INITCODE,
            gas=500_000,
        )
        self.node.generate(1)
        deploy_receipt = self.w3.eth.wait_for_transaction_receipt(deploy_tx_hash)
        assert_equal(deploy_receipt["status"], 1)
        factory_addr = deploy_receipt["contractAddress"]
        assert factory_addr is not None
        assert_equal(self.get_tx_count(self.eoa, "latest"), deploy_nonce + 1)

        # Contract nonce must remain raw (1 after deployment, not offset by 1_000_000)
        assert_equal(self.get_tx_count(factory_addr, "latest"), 1)
        assert_equal(self.get_tx_count(factory_addr, "pending"), 1)

        # Call factory with empty calldata -> executes CREATE, increments contract nonce to 2
        create_tx_hash = self.send_raw(
            self.eoa_pair,
            nonce=deploy_nonce + 1,
            to=factory_addr,
            data="0x",
            gas=500_000,
        )
        self.node.generate(1)
        create_receipt = self.w3.eth.wait_for_transaction_receipt(create_tx_hash)
        assert_equal(create_receipt["status"], 1)
        child_slot = self.node.eth_getStorageAt(factory_addr, "0x0", "latest")
        assert child_slot != "0x" + "00" * 32
        assert_equal(self.get_tx_count(factory_addr, "latest"), 2)

        # Call factory with calldata -> executes SSTORE, contract nonce remains 2
        val_hex = "0x" + "00" * 31 + "42"
        store_tx_hash = self.send_raw(
            self.eoa_pair,
            nonce=deploy_nonce + 2,
            to=factory_addr,
            data=val_hex,
            gas=500_000,
        )
        self.node.generate(1)
        store_receipt = self.w3.eth.wait_for_transaction_receipt(store_tx_hash)
        assert_equal(store_receipt["status"], 1)
        assert_equal(self.node.eth_getStorageAt(factory_addr, "0x1", "latest"), val_hex)
        assert_equal(self.get_tx_count(factory_addr, "latest"), 2)

        # Historical query at pre-DF25 block still returns un-offset nonce 3
        assert_equal(self.get_tx_count(self.eoa, pre_df25_block_hex), 3)

        # ------------------------------------------------------------------
        # 4. Reorg rollback below DF25Height
        # ------------------------------------------------------------------
        self.log.info("4. Reorg rollback below DF25Height: nonces revert and nonce 3 is accepted again")
        self.node.invalidateblock(boundary_block_hash)
        assert_equal(self.node.getblockcount(), DF25_HEIGHT - 2)
        # Disconnected post-DF25 txs (nonce >= 1_000_000) are returned to the
        # mempool as future-nonce txs; clear them before checking pending == 3.
        self.node.clearmempool()

        assert_equal(self.get_tx_count(self.eoa, "latest"), 3)
        assert_equal(self.get_tx_count(self.eoa, "pending"), 3)
        assert_equal(self.get_tx_count(self.fresh_eoa, "latest"), 0)
        assert_equal(self.get_tx_count(self.fresh_eoa, "pending"), 0)

        reorg_tx_hash = self.send_raw(self.eoa_pair, nonce=3)
        self.node.generate(1)
        assert_equal(self.node.getblockcount(), DF25_HEIGHT - 1)
        reorg_receipt = self.w3.eth.wait_for_transaction_receipt(reorg_tx_hash)
        assert_equal(reorg_receipt["status"], 1)
        # At tip == DF25Height - 1, nonce 4 is now offset to 1_000_004
        assert_equal(self.get_tx_count(self.eoa, "latest"), DF25_NONCE_OFFSET + 4)


if __name__ == "__main__":
    EvmNonceOffsetDF25Test().main()
