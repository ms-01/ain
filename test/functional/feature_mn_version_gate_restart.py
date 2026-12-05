#!/usr/bin/env python3
# Copyright (c) 2026 The DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test Masternode Version Gate enforcement across restart, stored side branches, and reconsiderblock.

Scenario:
  * Two disconnected nodes run on legacy rules (no gate, legacy block version without bit 24).
  * Both reach GATE_HEIGHT - 1 (204).
  * Node 0 mines an old-version active chain past GATE_HEIGHT (205..212).
  * Node 1 mines a shorter old-version side branch from 204 (205'..207') and submits it
    to Node 0 while Node 0 is still running legacy rules, so the side branch headers and
    blocks are stored in Node 0's block index prior to upgrade.
  * Node 0 restarts with the version gate active at GATE_HEIGHT (205) and -autoreset=1:
      - Active chain rewinds to GATE_HEIGHT - 1 (204).
      - Stored old-version side branch is marked invalid and is NOT connected.
      - Both the old active chain tip and the stored side branch tip report 'invalid'
        in getchaintips.
  * Calling reconsiderblock on either the side-branch root or the old main-chain root
    is rejected by ConnectBlock with RPC error -20 ('bad-version'), leaving the active
    tip at 204 and both branches invalid.
  * Mining a new upgraded block at GATE_HEIGHT (205) succeeds with bit 24 set, and a
    subsequent restart does not rewind.
"""

from test_framework.test_framework import DefiTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal, assert_raises_rpc_error, connect_nodes_bi

VERSION_BIT_BALANCE_OVERFLOW = 1 << 24
LEGACY_BLOCK_VERSION = 0x20000000  # 536870912
GATE_HEIGHT = 205


class MasternodeVersionGateRestartTest(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        legacy_args = [
            "-mnversiongateheight=1000000",
            "-balanceoverflowheight=1000000",
            f"-blockversion={LEGACY_BLOCK_VERSION}",
            "-autoreset=0",
        ]
        self.extra_args = [legacy_args, list(legacy_args)]

    def setup_network(self):
        # Keep nodes disconnected so they can mine independent forks on legacy rules.
        self.setup_nodes()

    def _tip_status(self, node, block_hash):
        tips = {tip["hash"]: tip["status"] for tip in node.getchaintips()}
        return tips.get(block_hash)

    def run_test(self):
        node0 = self.nodes[0]
        node1 = self.nodes[1]

        assert_equal(node0.getblockcount(), 200)
        assert_equal(node1.getblockcount(), 200)

        # Advance Node 0 to GATE_HEIGHT - 1 (204) and sync Node 1 to the same tip.
        node0.generate(GATE_HEIGHT - 1 - 200)
        assert_equal(node0.getblockcount(), GATE_HEIGHT - 1)
        for h in range(201, GATE_HEIGHT):
            b_hash = node0.getblockhash(h)
            node1.submitblock(node0.getblock(b_hash, 0))
        assert_equal(node1.getblockcount(), GATE_HEIGHT - 1)
        hash_pre_gate = node0.getblockhash(GATE_HEIGHT - 1)
        assert_equal(node1.getblockhash(GATE_HEIGHT - 1), hash_pre_gate)

        # Node 0 mines legacy active chain: heights 205..212 (8 blocks without bit 24).
        main_hashes = node0.generate(8)
        assert_equal(node0.getblockcount(), GATE_HEIGHT + 7)
        main_gate_hash = main_hashes[0]
        main_tip_hash = main_hashes[-1]
        assert_equal(node0.getblock(main_gate_hash)["version"] & VERSION_BIT_BALANCE_OVERFLOW, 0)

        # Node 1 mines a shorter legacy side branch from 204: heights 205'..207' (3 blocks).
        side_hashes = node1.generate(3)
        assert_equal(node1.getblockcount(), GATE_HEIGHT + 2)
        side_gate_hash = side_hashes[0]
        side_tip_hash = side_hashes[-1]
        assert_equal(node1.getblock(side_gate_hash)["version"] & VERSION_BIT_BALANCE_OVERFLOW, 0)

        # Submit the legacy side branch to Node 0 while Node 0 is still on legacy rules.
        for h_hash in side_hashes:
            res = node0.submitblock(node1.getblock(h_hash, 0))
            assert res in (None, "inconclusive"), f"submitblock failed unexpectedly: {res}"

        # Confirm Node 0 stored the side branch as a valid fork while active tip stays at 212.
        assert_equal(node0.getblockcount(), GATE_HEIGHT + 7)
        assert_equal(self._tip_status(node0, main_tip_hash), "active")
        assert self._tip_status(node0, side_tip_hash) in (
            "valid-fork",
            "valid-headers",
        ), f"Unexpected side branch status before restart: {node0.getchaintips()}"

        # Restart Node 0 with version gate active at GATE_HEIGHT (205).
        self.stop_node(0)

        # Fail-closed check: starting with -autoreset=0 on a violating active chain must refuse startup
        # without suggesting -reindex.
        node0.assert_start_raises_init_error(
            extra_args=[
                f"-mnversiongateheight={GATE_HEIGHT}",
                f"-balanceoverflowheight={GATE_HEIGHT}",
                "-autoreset=0",
            ],
            expected_msg=r"(?s)^(?!.*-reindex).*gate-rewind-disabled.*-autoreset=0 forbids the rewind.*Remove -autoreset=0.*$",
            match=ErrorMatch.FULL_REGEX,
        )

        upgraded_args = [
            f"-mnversiongateheight={GATE_HEIGHT}",
            f"-balanceoverflowheight={GATE_HEIGHT}",
            "-autoreset=1",
        ]
        self.start_node(0, extra_args=upgraded_args)

        # Node 0 must rewind to GATE_HEIGHT - 1 (204) and must NOT connect the stored side branch.
        assert_equal(node0.getblockcount(), GATE_HEIGHT - 1)
        assert_equal(node0.getbestblockhash(), hash_pre_gate)
        assert_equal(self._tip_status(node0, main_tip_hash), "invalid")
        assert_equal(self._tip_status(node0, side_tip_hash), "invalid")

        # reconsiderblock on the stored side-branch root must fail with bad-version in ConnectBlock.
        assert_raises_rpc_error(-20, "bad-version", node0.reconsiderblock, side_gate_hash)
        assert_equal(node0.getblockcount(), GATE_HEIGHT - 1)
        assert_equal(node0.getbestblockhash(), hash_pre_gate)
        assert_equal(self._tip_status(node0, side_tip_hash), "invalid")

        # reconsiderblock on the old active chain root must also fail with bad-version in ConnectBlock.
        assert_raises_rpc_error(-20, "bad-version", node0.reconsiderblock, main_gate_hash)
        assert_equal(node0.getblockcount(), GATE_HEIGHT - 1)
        assert_equal(node0.getbestblockhash(), hash_pre_gate)
        assert_equal(self._tip_status(node0, main_tip_hash), "invalid")

        # Upgrade Node 1 as well (it currently has a 3-block legacy chain 205'..207').
        # Because auto-reset runs synchronously in AppInitMain before P2P starts,
        # connecting Node 0 and Node 1 immediately after startup must advertise the
        # post-rewind height (GATE_HEIGHT - 1) in P2P version messages and propagate
        # the first upgraded block without requiring a second restart.
        self.stop_node(1)
        self.start_node(1, extra_args=upgraded_args)
        assert_equal(node1.getblockcount(), GATE_HEIGHT - 1)
        assert_equal(node1.getbestblockhash(), hash_pre_gate)

        connect_nodes_bi(self.nodes, 0, 1)
        for idx, n in enumerate(self.nodes):
            peers = n.getpeerinfo()
            assert len(peers) >= 1, f"Expected connected peers on node {idx}"
            for peer in peers:
                assert_equal(peer["startingheight"], GATE_HEIGHT - 1)

        # Blocks below GATE_HEIGHT remain valid; mining the first upgraded bit-24 block
        # at GATE_HEIGHT on Node 0 must propagate to Node 1 without a second restart.
        new_gate_hash = node0.generate(1)[0]
        assert_equal(node0.getblockcount(), GATE_HEIGHT)
        assert (
            node0.getblock(new_gate_hash)["version"] & VERSION_BIT_BALANCE_OVERFLOW
        ) != 0, "Expected bit 24 set on upgraded block"
        self.sync_blocks()
        assert_equal(node1.getblockcount(), GATE_HEIGHT)
        assert_equal(node1.getbestblockhash(), new_gate_hash)

        # Minting the next block on Node 1 must also propagate back to Node 0.
        next_hash = node1.generate(1)[0]
        self.sync_blocks()
        assert_equal(node0.getblockcount(), GATE_HEIGHT + 1)
        assert_equal(node0.getbestblockhash(), next_hash)

        # Subsequent restart must keep the upgraded chain without rewinding.
        self.stop_node(0)
        self.start_node(0, extra_args=upgraded_args)
        assert_equal(node0.getblockcount(), GATE_HEIGHT + 1)
        assert_equal(node0.getbestblockhash(), next_hash)


if __name__ == "__main__":
    MasternodeVersionGateRestartTest().main()
