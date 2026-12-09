#!/usr/bin/env python3
# Copyright (c) DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test DF25 TokenSplit precompile hardening, EVM revert isolation, CUndo reorg safety,
and cumulative multi-split commit overflow handling across nodes."""

from decimal import Decimal
import time
from web3 import Web3

from test_framework.blocktools import WITNESS_COMMITMENT_HEADER
from test_framework.evm_contract import EVMContract
from test_framework.messages import hash256
from test_framework.test_framework import DefiTestFramework
from test_framework.util import (
    assert_equal,
    connect_nodes,
    disconnect_nodes,
    get_solc_artifact_path,
)


HARNESS_SOL = """
// SPDX-License-Identifier: MIT
pragma solidity ^0.8.20;

interface IDST20Upgrade {
    function upgradeToken(uint256 amount) external returns (address, uint256);
}

contract TokenSplitHarness {
    bool public lastSuccess;

    function tryUpgrade(address dst20, uint256 amount) external {
        try IDST20Upgrade(dst20).upgradeToken(amount) returns (address, uint256) {
            lastSuccess = true;
        } catch {
            lastSuccess = false;
        }
    }

    function staticUpgradeAndRecord(address dst20, uint256 amount) external {
        (bool ok, ) = dst20.staticcall(
            abi.encodeWithSelector(IDST20Upgrade.upgradeToken.selector, amount)
        );
        lastSuccess = ok;
    }

    function upgradeThenRevert(address dst20, uint256 amount) external {
        IDST20Upgrade(dst20).upgradeToken(amount);
        revert("forced revert after upgradeToken");
    }

    function tryFundedUpgradeThenRevert(address dst20, uint256 amount) external {
        try this.upgradeThenRevert(dst20, amount) {
            lastSuccess = true;
        } catch {
            lastSuccess = false;
        }
    }

    function mixedCommitAndRevert(
        address dst20,
        uint256 commitAmount,
        uint256 revertAmount
    ) external {
        IDST20Upgrade(dst20).upgradeToken(commitAmount);
        try this.upgradeThenRevert(dst20, revertAmount) {
            lastSuccess = true;
        } catch {
            lastSuccess = false;
        }
    }

    function doubleUpgrade(
        address dst20,
        uint256 amount1,
        uint256 amount2
    ) external {
        IDST20Upgrade(dst20).upgradeToken(amount1);
        IDST20Upgrade(dst20).upgradeToken(amount2);
    }
}
"""


class DF25TokenSplitPrecompileTest(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.df25_height = 170
        node_args = [
            "-txnotokens=0",
            "-subsidytest=1",
            "-amkheight=1",
            "-bayfrontheight=1",
            "-dakotaheight=1",
            "-eunosheight=1",
            "-fortcanningheight=1",
            "-fortcanninghillheight=1",
            "-fortcanningroadheight=1",
            "-fortcanningcrunchheight=1",
            "-fortcanningspringheight=1",
            "-fortcanninggreatworldheight=1",
            "-fortcanningepilogueheight=1",
            "-grandcentralheight=1",
            "-metachainheight=105",
            "-df23height=150",
            "-df24height=150",
            f"-df25height={self.df25_height}",
        ]
        self.extra_args = [node_args, node_args]

    def get_dvm_split_state(self, node=None):
        if node is None:
            node = self.nodes[0]
        attrs = node.getgov("ATTRIBUTES")["ATTRIBUTES"]
        minted = node.gettoken("META")[f"{self.meta_v2_id}"]["minted"]
        return {
            "dvm_cur_old": Decimal(
                attrs.get("v0/live/economy/transferdomain/dvm/1/current", "0")
            ),
            "evm_cur_old": Decimal(
                attrs.get("v0/live/economy/transferdomain/evm/1/current", "0")
            ),
            "dvm_cur_new": Decimal(
                attrs.get("v0/live/economy/transferdomain/dvm/2/current", "0")
            ),
            "evm_cur_new": Decimal(
                attrs.get("v0/live/economy/transferdomain/evm/2/current", "0")
            ),
            "minted_new": Decimal(minted),
        }

    def send_and_mine(self, tx_dict, privkey):
        signed = self.nodes[0].w3.eth.account.sign_transaction(tx_dict, privkey)
        tx_hash = self.nodes[0].w3.eth.send_raw_transaction(signed.rawTransaction)
        self.nodes[0].generate(1)
        self.sync_blocks()
        receipt = self.nodes[0].w3.eth.wait_for_transaction_receipt(tx_hash)
        return receipt

    def setup_chain_and_split(self):
        node = self.nodes[0]
        self.address = node.get_genesis_keys().ownerAuthAddress
        node.generate(105)

        # Oracles
        oracle_addr = node.getnewaddress("", "legacy")
        price_feed = [
            {"currency": "USD", "token": "DFI"},
            {"currency": "USD", "token": "META"},
        ]
        oracle = node.appointoracle(oracle_addr, price_feed, 10)
        node.generate(1)
        node.setoracledata(
            oracle,
            int(time.time()),
            [
                {"currency": "USD", "tokenAmount": "1@DFI"},
                {"currency": "USD", "tokenAmount": "1@META"},
            ],
        )
        node.generate(10)

        # Tokens
        node.setloantoken(
            {
                "symbol": "META",
                "name": "Meta",
                "fixedIntervalPriceId": "META/USD",
                "isDAT": True,
                "interest": 0,
            }
        )
        node.generate(1)
        node.setcollateraltoken(
            {
                "token": "DFI",
                "factor": 1,
                "fixedIntervalPriceId": "DFI/USD",
            }
        )
        node.generate(1)
        node.minttokens(["1000@META"])
        node.generate(1)
        node.utxostoaccount({self.address: "100@DFI"})
        node.generate(1)

        # Enable EVM & TransferDomain
        node.setgov(
            {
                "ATTRIBUTES": {
                    "v0/params/feature/evm": "true",
                    "v0/params/feature/transferdomain": "true",
                    "v0/transferdomain/dvm-evm/enabled": "true",
                    "v0/transferdomain/evm-dvm/enabled": "true",
                    "v0/transferdomain/dvm-evm/dat-enabled": "true",
                    "v0/transferdomain/evm-dvm/dat-enabled": "true",
                }
            }
        )
        node.generate(1)

        # Advance to DF24 height (still below DF25Height = 170)
        node.generate(150 - node.getblockcount())

        self.evm_address = node.getnewaddress("", "erc55")
        self.evm_privkey = node.dumpprivkey(self.evm_address)
        self.attacker_address = node.getnewaddress("", "erc55")
        self.attacker_privkey = node.dumpprivkey(self.attacker_address)

        self.dst20_v3_abi = open(
            get_solc_artifact_path("dst20_v3", "abi.json"), "r", encoding="utf8"
        ).read()
        self.contract_v1 = node.w3.to_checksum_address(
            "0xff00000000000000000000000000000000000001"
        )
        self.contract_v2 = node.w3.to_checksum_address(
            "0xff00000000000000000000000000000000000002"
        )
        self.meta_v1 = node.w3.eth.contract(
            address=self.contract_v1, abi=self.dst20_v3_abi
        )
        self.meta_v2 = node.w3.eth.contract(
            address=self.contract_v2, abi=self.dst20_v3_abi
        )

        # Bridge 30 META and 10 DFI to evm_address, and 5 DFI (0 META) to attacker_address
        node.transferdomain(
            [
                {
                    "src": {"address": self.address, "amount": "30@META", "domain": 2},
                    "dst": {
                        "address": self.evm_address,
                        "amount": "30@META",
                        "domain": 3,
                    },
                    "singlekeycheck": False,
                }
            ]
        )
        node.generate(1)
        node.transferdomain(
            [
                {
                    "src": {"address": self.address, "amount": "10@DFI", "domain": 2},
                    "dst": {
                        "address": self.evm_address,
                        "amount": "10@DFI",
                        "domain": 3,
                    },
                    "singlekeycheck": False,
                }
            ]
        )
        node.generate(1)
        node.transferdomain(
            [
                {
                    "src": {"address": self.address, "amount": "5@DFI", "domain": 2},
                    "dst": {
                        "address": self.attacker_address,
                        "amount": "5@DFI",
                        "domain": 3,
                    },
                    "singlekeycheck": False,
                }
            ]
        )
        node.generate(1)

        # Execute 2x split on META (token 1 -> token 2)
        node.setgov({"ATTRIBUTES": {f"v0/oracles/splits/{node.getblockcount() + 2}": "1/2"}})
        node.generate(2)
        self.meta_v2_id = list(node.gettoken("META").keys())[0]
        assert_equal(self.meta_v2_id, "2")

        # Deploy TokenSplitHarness
        abi, bytecode, _ = EVMContract.from_str(
            HARNESS_SOL, "TokenSplitHarness"
        ).compile()
        harness_factory = node.w3.eth.contract(abi=abi, bytecode=bytecode)
        deploy_tx = harness_factory.constructor().build_transaction(
            {
                "from": self.evm_address,
                "nonce": node.eth_getTransactionCount(self.evm_address),
            }
        )
        deploy_receipt = self.send_and_mine(deploy_tx, self.evm_privkey)
        assert_equal(deploy_receipt["status"], 1)
        self.harness = node.w3.eth.contract(
            address=deploy_receipt["contractAddress"], abi=abi
        )

    def test_pre_df25_legacy_compatibility(self):
        node = self.nodes[0]
        assert node.getblockcount() < self.df25_height

        # Below DF25Height, a legitimate upgradeToken works normally.
        state_before = self.get_dvm_split_state()
        tx = self.meta_v1.functions.upgradeToken(
            Web3.to_wei(5, "ether")
        ).build_transaction(
            {
                "from": self.evm_address,
                "nonce": node.eth_getTransactionCount(self.evm_address),
            }
        )
        receipt = self.send_and_mine(tx, self.evm_privkey)
        assert_equal(receipt["status"], 1)
        state_after = self.get_dvm_split_state()
        assert_equal(state_after["dvm_cur_old"], state_before["dvm_cur_old"] + Decimal("5"))
        assert_equal(state_after["dvm_cur_new"], state_before["dvm_cur_new"] - Decimal("10"))
        assert_equal(state_after["minted_new"], state_before["minted_new"] + Decimal("10"))

        # Below DF25Height, historical eager mutation on reverting try/catch is preserved
        # for deterministic historical sync.
        pre_revert_state = self.get_dvm_split_state()
        tx = self.harness.functions.tryUpgrade(
            self.contract_v1, Web3.to_wei(1, "ether")
        ).build_transaction(
            {
                "from": self.attacker_address,
                "nonce": node.eth_getTransactionCount(self.attacker_address),
            }
        )
        receipt = self.send_and_mine(tx, self.attacker_privkey)
        assert_equal(receipt["status"], 1)
        assert_equal(self.harness.functions.lastSuccess().call(), False)
        post_revert_state = self.get_dvm_split_state()
        assert_equal(
            post_revert_state["dvm_cur_old"],
            pre_revert_state["dvm_cur_old"] + Decimal("1"),
        )
        assert_equal(
            post_revert_state["minted_new"],
            pre_revert_state["minted_new"] + Decimal("2"),
        )

    def test_post_df25_hardening_and_reorg(self):
        node = self.nodes[0]
        if node.getblockcount() < self.df25_height:
            node.generate(self.df25_height - node.getblockcount())
        assert node.getblockcount() >= self.df25_height

        # 1. Zero-balance direct upgradeToken(Q) with Q > -dvmCurrent[oldId]:
        #    Previously halted block production by pushing dvmCurrent > 0 while _burn reverted.
        #    Under DF25, it reverts cleanly, block mines normally, and DVM state is untouched.
        state_before = self.get_dvm_split_state()
        assert state_before["dvm_cur_old"] < 0
        exploit_amount = Web3.to_wei(100, "ether")  # 100 > -dvm_cur_old
        tx = self.meta_v1.functions.upgradeToken(exploit_amount).build_transaction(
            {
                "from": self.attacker_address,
                "nonce": node.eth_getTransactionCount(self.attacker_address),
                "gas": 500_000,
            }
        )
        receipt = self.send_and_mine(tx, self.attacker_privkey)
        assert_equal(receipt["status"], 0)
        assert_equal(self.get_dvm_split_state(), state_before)

        # 2. try/catch wrapping zero-balance upgradeToken leaves DVM state untouched.
        tx = self.harness.functions.tryUpgrade(
            self.contract_v1, Web3.to_wei(50, "ether")
        ).build_transaction(
            {
                "from": self.attacker_address,
                "nonce": node.eth_getTransactionCount(self.attacker_address),
            }
        )
        receipt = self.send_and_mine(tx, self.attacker_privkey)
        assert_equal(receipt["status"], 1)
        assert_equal(self.harness.functions.lastSuccess().call(), False)
        assert_equal(self.get_dvm_split_state(), state_before)

        # Fund the harness with 10 META/v1 so balance checks pass inside nested frames.
        tx = self.meta_v1.functions.transfer(
            self.harness.address, Web3.to_wei(10, "ether")
        ).build_transaction(
            {
                "from": self.evm_address,
                "nonce": node.eth_getTransactionCount(self.evm_address),
            }
        )
        receipt = self.send_and_mine(tx, self.evm_privkey)
        assert_equal(receipt["status"], 1)
        assert_equal(
            self.meta_v1.functions.balanceOf(self.harness.address).call(),
            Web3.to_wei(10, "ether"),
        )

        # 3. STATICCALL to upgradeToken (even with funded caller) is rejected & leaves DVM untouched.
        tx = self.harness.functions.staticUpgradeAndRecord(
            self.contract_v1, Web3.to_wei(5, "ether")
        ).build_transaction(
            {
                "from": self.evm_address,
                "nonce": node.eth_getTransactionCount(self.evm_address),
            }
        )
        receipt = self.send_and_mine(tx, self.evm_privkey)
        assert_equal(receipt["status"], 1)
        assert_equal(self.harness.functions.lastSuccess().call(), False)
        assert_equal(self.get_dvm_split_state(), state_before)
        assert_equal(
            self.meta_v1.functions.balanceOf(self.harness.address).call(),
            Web3.to_wei(10, "ether"),
        )

        # 4. try/catch wrapping a FUNDED upgradeToken that subsequently reverts:
        #    Both EVM storage and DVM state must remain completely untouched.
        tx = self.harness.functions.tryFundedUpgradeThenRevert(
            self.contract_v1, Web3.to_wei(5, "ether")
        ).build_transaction(
            {
                "from": self.evm_address,
                "nonce": node.eth_getTransactionCount(self.evm_address),
            }
        )
        receipt = self.send_and_mine(tx, self.evm_privkey)
        assert_equal(receipt["status"], 1)
        assert_equal(self.harness.functions.lastSuccess().call(), False)
        assert_equal(self.get_dvm_split_state(), state_before)
        assert_equal(
            self.meta_v1.functions.balanceOf(self.harness.address).call(),
            Web3.to_wei(10, "ether"),
        )
        assert_equal(
            self.meta_v2.functions.balanceOf(self.harness.address).call(), 0
        )

        # 5. Mixed tx: commit 4 META/v1 -> 8 META, then revert 6 META/v1 inside try/catch.
        #    Only the committed 4 META/v1 migration must be reflected in DVM state.
        tx = self.harness.functions.mixedCommitAndRevert(
            self.contract_v1, Web3.to_wei(4, "ether"), Web3.to_wei(6, "ether")
        ).build_transaction(
            {
                "from": self.evm_address,
                "nonce": node.eth_getTransactionCount(self.evm_address),
            }
        )
        receipt = self.send_and_mine(tx, self.evm_privkey)
        assert_equal(receipt["status"], 1)
        assert_equal(self.harness.functions.lastSuccess().call(), False)
        state_after_mixed = self.get_dvm_split_state()
        assert_equal(
            state_after_mixed["dvm_cur_old"],
            state_before["dvm_cur_old"] + Decimal("4"),
        )
        assert_equal(
            state_after_mixed["evm_cur_old"],
            state_before["evm_cur_old"] - Decimal("4"),
        )
        assert_equal(
            state_after_mixed["dvm_cur_new"],
            state_before["dvm_cur_new"] - Decimal("8"),
        )
        assert_equal(
            state_after_mixed["evm_cur_new"],
            state_before["evm_cur_new"] + Decimal("8"),
        )
        assert_equal(
            state_after_mixed["minted_new"],
            state_before["minted_new"] + Decimal("8"),
        )
        assert_equal(
            self.meta_v1.functions.balanceOf(self.harness.address).call(),
            Web3.to_wei(6, "ether"),
        )
        assert_equal(
            self.meta_v2.functions.balanceOf(self.harness.address).call(),
            Web3.to_wei(8, "ether"),
        )

        # 6. Legitimate upgradeToken post-DF25 + invalidateblock reorg undo verification.
        pre_upgrade_state = self.get_dvm_split_state()
        tx = self.meta_v1.functions.upgradeToken(
            Web3.to_wei(5, "ether")
        ).build_transaction(
            {
                "from": self.evm_address,
                "nonce": node.eth_getTransactionCount(self.evm_address),
            }
        )
        receipt = self.send_and_mine(tx, self.evm_privkey)
        assert_equal(receipt["status"], 1)
        upgrade_block_hash = node.getbestblockhash()
        post_upgrade_state = self.get_dvm_split_state()
        assert_equal(
            post_upgrade_state["dvm_cur_old"],
            pre_upgrade_state["dvm_cur_old"] + Decimal("5"),
        )
        assert_equal(
            post_upgrade_state["dvm_cur_new"],
            pre_upgrade_state["dvm_cur_new"] - Decimal("10"),
        )
        assert_equal(
            post_upgrade_state["minted_new"],
            pre_upgrade_state["minted_new"] + Decimal("10"),
        )

        # Disconnect the block via invalidateblock and verify CUndo restores exact DVM state.
        node.invalidateblock(upgrade_block_hash)
        assert_equal(self.get_dvm_split_state(), pre_upgrade_state)

        # Reconsider and verify state is restored again cleanly.
        node.reconsiderblock(upgrade_block_hash)
        self.sync_blocks()
        assert_equal(self.get_dvm_split_state(self.nodes[0]), post_upgrade_state)
        assert_equal(self.get_dvm_split_state(self.nodes[1]), post_upgrade_state)

        # 7. Cumulative two-call TokenSplit commit overflow within one transaction:
        #    Each individual upgradeToken(2 META/v1 -> 4 META) fits within the
        #    6 META headroom below INT64_MAX during preview, but the cumulative
        #    8 META commit overflows AddMintedTokens in CommitTokenMigrationEVM.
        peer = self.nodes[1]
        int64_max_coins = Decimal("92233720368.54775807")
        headroom = Decimal("6.00000000")
        target_minted = int64_max_coins - headroom
        remaining = target_minted - self.get_dvm_split_state()["minted_new"]
        assert remaining > 0

        # ParseFixedPoint caps each individual amount string at < 10^10 coins.
        max_chunk = Decimal("9999999999.00000000")
        chunks = []
        while remaining > 0:
            chunk = min(remaining, max_chunk)
            chunks.append(f"{chunk:.8f}@META")
            remaining -= chunk
        node.minttokens(chunks)
        node.generate(1)
        self.sync_blocks()

        pre_overflow_state = self.get_dvm_split_state(node)
        assert_equal(pre_overflow_state["minted_new"], target_minted)
        assert_equal(self.get_dvm_split_state(peer), pre_overflow_state)

        pre_v1_bal = self.meta_v1.functions.balanceOf(self.harness.address).call()
        pre_v2_bal = self.meta_v2.functions.balanceOf(self.harness.address).call()
        assert pre_v1_bal >= Web3.to_wei(4, "ether")
        pre_evm_nonce = node.eth_getTransactionCount(self.evm_address)

        # Submit the double-split tx (2 + 2 META/v1 -> 4 + 4 = 8 META > 6 META headroom).
        bad_tx_dict = self.harness.functions.doubleUpgrade(
            self.contract_v1, Web3.to_wei(2, "ether"), Web3.to_wei(2, "ether")
        ).build_transaction(
            {
                "from": self.evm_address,
                "nonce": pre_evm_nonce,
                "gas": 500_000,
                "gasPrice": 10_000_000_000,
            }
        )
        bad_signed = node.w3.eth.account.sign_transaction(bad_tx_dict, self.evm_privkey)
        node.w3.eth.send_raw_transaction(bad_signed.rawTransaction)
        mempool_txids = node.getrawmempool()
        assert_equal(len(mempool_txids), 1)
        bad_dvm_txid = mempool_txids[0]
        bad_dvm_raw_hex = node.getrawtransaction(bad_dvm_txid)

        # Also submit a valid sibling EVM tx in the same block candidate to verify
        # evm_try_unsafe_remove_txs_above_hash_in_template rolls back only the bad tx.
        sink_addr = node.w3.to_checksum_address(
            "0x00000000000000000000000000000000000000ee"
        )
        sibling_value = Web3.to_wei(0.1, "ether")
        sibling_tx_dict = {
            "chainId": node.w3.eth.chain_id,
            "nonce": node.eth_getTransactionCount(self.attacker_address),
            "to": sink_addr,
            "value": sibling_value,
            "gas": 21_000,
            "gasPrice": 10_000_000_000,
        }
        sibling_signed = node.w3.eth.account.sign_transaction(
            sibling_tx_dict, self.attacker_privkey
        )
        sibling_hash = node.w3.eth.send_raw_transaction(sibling_signed.rawTransaction)

        node.generate(1)
        self.sync_blocks()

        # Sibling tx must be mined and reflected on both nodes.
        sibling_receipt = node.w3.eth.wait_for_transaction_receipt(sibling_hash)
        assert_equal(sibling_receipt["status"], 1)
        for check_node in self.nodes:
            assert_equal(
                int(check_node.eth_getBalance(sink_addr, "latest"), 16),
                sibling_value,
            )

        # Overflowing double-split tx must NOT be included; DVM & EVM state unchanged.
        mined_block = node.getblock(node.getbestblockhash())
        assert bad_dvm_txid not in mined_block["tx"]
        assert_equal(self.get_dvm_split_state(node), pre_overflow_state)
        assert_equal(self.get_dvm_split_state(peer), pre_overflow_state)
        assert_equal(
            self.meta_v1.functions.balanceOf(self.harness.address).call(),
            pre_v1_bal,
        )
        assert_equal(
            self.meta_v2.functions.balanceOf(self.harness.address).call(),
            pre_v2_bal,
        )
        assert_equal(node.getbestblockhash(), peer.getbestblockhash())
        assert_equal(
            node.eth_getBlockByNumber("latest", False)["stateRoot"],
            peer.eth_getBlockByNumber("latest", False)["stateRoot"],
        )

        # Verify deterministic block-level rejection ("bad-custom-tx") across both nodes
        # when a candidate block explicitly includes the overflowing CEvmTxMessage.
        tip_before_submit = node.getbestblockhash()
        tip_state_root = node.eth_getBlockByNumber("latest", False)["stateRoot"]

        disconnect_nodes(node, 1)
        disconnect_nodes(peer, 0)
        template_hash = node.generate(1)[0]
        template_block_info = node.getblock(template_hash)
        assert_equal(len(template_block_info["tx"]), 1)
        template_bytes = bytearray.fromhex(node.getblock(template_hash, 0))
        node.invalidateblock(template_hash)
        assert_equal(node.getbestblockhash(), tip_before_submit)
        connect_nodes(node, 1)

        # Parse DeFiChain block header boundary:
        # 4 (version) + 32 (prev) + 32 (merkle) + 4 (time) + 4 (bits)
        # + 32 (stakeModifier) + 8 (height) + 8 (mintedBlocks) = 124 bytes,
        # followed by compact-size sig length + sig bytes, then vtx count (1).
        sig_len = template_bytes[124]
        assert sig_len < 253
        header_end = 125 + sig_len
        assert_equal(template_bytes[header_end], 1)

        header_bytes = bytearray(template_bytes[:header_end])
        coinbase_bytes = bytearray(template_bytes[header_end + 1 :])
        assert_equal(
            node.decoderawtransaction(coinbase_bytes.hex())["txid"],
            template_block_info["tx"][0],
        )

        bad_tx_bytes = bytes.fromhex(bad_dvm_raw_hex)
        bad_tx_info = node.decoderawtransaction(bad_dvm_raw_hex)

        # If coinbase carries a BIP141 witness commitment, update it in place for
        # [coinbase, bad_tx] using witness_nonce = 0^32.
        witness_marker = b"\x6a\x24" + WITNESS_COMMITMENT_HEADER
        marker_pos = coinbase_bytes.rfind(witness_marker)
        if marker_pos != -1:
            witness_root = hash256(
                b"\x00" * 32 + bytes.fromhex(bad_tx_info["hash"])[::-1]
            )
            new_commitment = hash256(witness_root + b"\x00" * 32)
            commit_start = marker_pos + len(witness_marker)
            coinbase_bytes[commit_start : commit_start + 32] = new_commitment

        new_coinbase_txid = node.decoderawtransaction(coinbase_bytes.hex())["txid"]
        new_merkle_root = hash256(
            bytes.fromhex(new_coinbase_txid)[::-1]
            + bytes.fromhex(bad_tx_info["txid"])[::-1]
        )
        header_bytes[36:68] = new_merkle_root
        bad_block_hex = (header_bytes + b"\x02" + coinbase_bytes + bad_tx_bytes).hex()

        for check_node in self.nodes:
            assert_equal(check_node.submitblock(bad_block_hex), "bad-custom-tx")
            assert_equal(check_node.getbestblockhash(), tip_before_submit)
            assert_equal(self.get_dvm_split_state(check_node), pre_overflow_state)
            assert_equal(
                check_node.eth_getBlockByNumber("latest", False)["stateRoot"],
                tip_state_root,
            )

    def run_test(self):
        self.setup_chain_and_split()
        self.test_pre_df25_legacy_compatibility()
        self.test_post_df25_hardening_and_reorg()


if __name__ == "__main__":
    DF25TokenSplitPrecompileTest().main()
