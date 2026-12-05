#!/usr/bin/env python3
# Copyright (c) 2026 The DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test Masternode Version Gate minimum timestamp (nMNVersionGateMinTime) enforcement.

Scenario:
  * Two disconnected nodes advance to GATE_HEIGHT - 1 (204) with timestamps below min_time.
  * Node 0 runs with -mnversiongateheight=205 and -mnversiongatemintime=<min_time>.
  * Node 1 initially runs with -mnversiongateheight=205 only (no min_time rule).
  * Before min_time (min_time - 900, min_time - 400, min_time - 296):
      - Node 0 refuses to mint blocks at GATE_HEIGHT.
      - Node 1 mints early bit-24 blocks dated before min_time.
      - Node 0 rejects Node 1's early bit-24 block via submitblock with 'time-before-restart'.
  * Restarting Node 1 with -mnversiongatemintime=<min_time> and -autoreset=1:
      - Startup scan rewinds Node 1 to GATE_HEIGHT - 1 and marks the early bit-24 chain invalid.
      - Calling reconsiderblock on the early bit-24 block is rejected by ConnectBlock with
        RPC error -20 and 'time-before-restart'.
  * Once mocktime reaches min_time:
      - Node 0 mints bit-24 blocks dated >= min_time.
      - Node 1 accepts Node 0's valid post-restart chain.
      - Restarting Node 0 preserves the post-restart chain without rewinding.
"""

import os

from test_framework.test_framework import DefiTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

VERSION_BIT_BALANCE_OVERFLOW = 1 << 24
GATE_HEIGHT = 205


class MasternodeVersionGateMinTimeTest(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        base_args = [
            f"-mnversiongateheight={GATE_HEIGHT}",
            f"-balanceoverflowheight={GATE_HEIGHT}",
            "-autoreset=1",
        ]
        self.extra_args = [list(base_args), list(base_args)]

    def setup_network(self):
        # Keep nodes disconnected so Node 1 can mint an early bit-24 block independently.
        self.setup_nodes()

    def _tip_status(self, node, block_hash):
        tips = {tip["hash"]: tip["status"] for tip in node.getchaintips()}
        return tips.get(block_hash)

    def run_test(self):
        node0 = self.nodes[0]
        node1 = self.nodes[1]

        assert_equal(node0.getblockcount(), 200)
        assert_equal(node1.getblockcount(), 200)

        tip_time = node0.getblockheader(node0.getbestblockhash())["time"]
        min_time = tip_time + 2000

        enforced_args = [
            f"-mnversiongateheight={GATE_HEIGHT}",
            f"-balanceoverflowheight={GATE_HEIGHT}",
            f"-mnversiongatemintime={min_time}",
            "-autoreset=1",
        ]

        # Restart Node 0 with -mnversiongatemintime active.
        self.stop_node(0)
        self.start_node(0, extra_args=enforced_args)

        # 1. Below GATE_HEIGHT: blocks dated before min_time mint and sync normally.
        pre_gate_time = min_time - 1000
        node0.set_mocktime(pre_gate_time)
        node0.setmocktime(pre_gate_time)
        node1.setmocktime(pre_gate_time)

        node0.generate(GATE_HEIGHT - 1 - 200)
        assert_equal(node0.getblockcount(), GATE_HEIGHT - 1)
        hash_pre_gate = node0.getblockhash(GATE_HEIGHT - 1)
        assert node0.getblockheader(hash_pre_gate)["time"] < min_time

        for h in range(201, GATE_HEIGHT):
            b_hash = node0.getblockhash(h)
            res = node1.submitblock(node0.getblock(b_hash, 0))
            assert res is None, f"submitblock below gate height failed: {res}"
        assert_equal(node1.getblockcount(), GATE_HEIGHT - 1)
        assert_equal(node1.getbestblockhash(), hash_pre_gate)

        # 2. Pre-time minting guard: Node 0 must not mint at GATE_HEIGHT before min_time.
        #    Use generatetoaddress directly with bounded maxtries so mocktime is not
        #    advanced by TestNode.generate().
        minter_addr = node0.get_genesis_keys().ownerAuthAddress
        for early_ts in (min_time - 900, min_time - 400, min_time - 296):
            node0.setmocktime(early_ts)
            minted = node0.generatetoaddress(1, minter_addr, 10)
            assert_equal(minted, 0)
            assert_equal(node0.getblockcount(), GATE_HEIGHT - 1)

        # 3. Header rejection: Node 1 (without min_time) mints early bit-24 blocks;
        #    Node 0 must reject them with exact reason 'time-before-restart'.
        node1.set_mocktime(min_time - 400)
        node1.setmocktime(min_time - 400)
        early_hashes = node1.generate(2)
        assert_equal(len(early_hashes), 2)
        assert_equal(node1.getblockcount(), GATE_HEIGHT + 1)

        early_gate_hash = early_hashes[0]
        early_tip_hash = early_hashes[-1]
        early_header = node1.getblockheader(early_gate_hash)
        assert (
            early_header["version"] & VERSION_BIT_BALANCE_OVERFLOW
        ) != 0, "Expected bit 24 set on early block"
        assert early_header["time"] < min_time

        submit_res = node0.submitblock(node1.getblock(early_gate_hash, 0))
        assert_equal(submit_res, "time-before-restart")
        assert_equal(node0.getblockcount(), GATE_HEIGHT - 1)
        assert_equal(node0.getbestblockhash(), hash_pre_gate)

        # 4. Startup scan & ConnectBlock / reconsiderblock:
        #    Restart Node 1 with -mnversiongatemintime=<min_time>. It must rewind to
        #    GATE_HEIGHT - 1, mark the early bit-24 chain invalid, and reject reconsiderblock
        #    with 'time-before-restart' (not 'bad-version').
        self.stop_node(1)
        self.start_node(1, extra_args=enforced_args)

        assert_equal(node1.getblockcount(), GATE_HEIGHT - 1)
        assert_equal(node1.getbestblockhash(), hash_pre_gate)
        assert_equal(self._tip_status(node1, early_tip_hash), "invalid")

        debug_log_path = os.path.join(node1.datadir, "regtest", "debug.log")
        with open(debug_log_path, "r", encoding="utf-8") as f:
            rewind_lines = [
                line for line in f
                if "Masternode version gate: rewinding 2 block(s)" in line
            ]
        assert rewind_lines, "Missing startup rewind log line in Node 1 debug.log"
        rewind_line = rewind_lines[-1]
        assert "time-before-restart" in rewind_line, (
            f"Expected time-before-restart in rewind log line, got: {rewind_line}"
        )
        assert "dated before the restart time" in rewind_line, (
            f"Expected dated before the restart time in rewind log line, got: {rewind_line}"
        )
        assert "bad-version" not in rewind_line, (
            f"Unexpected bad-version in min-time rewind log line: {rewind_line}"
        )

        assert_raises_rpc_error(
            -20, "time-before-restart", node1.reconsiderblock, early_gate_hash
        )
        assert_equal(node1.getblockcount(), GATE_HEIGHT - 1)
        assert_equal(node1.getbestblockhash(), hash_pre_gate)
        assert_equal(self._tip_status(node1, early_tip_hash), "invalid")

        # 5. Post-time minting & restart persistence:
        #    Once clock reaches min_time, Node 0 mints bit-24 blocks dated >= min_time,
        #    Node 1 accepts them, and restarting Node 0 does not rewind.
        node0.set_mocktime(min_time)
        node0.setmocktime(min_time)
        node1.setmocktime(min_time)

        post_hashes = node0.generate(3)
        assert_equal(len(post_hashes), 3)
        assert_equal(node0.getblockcount(), GATE_HEIGHT + 2)
        for b_hash in post_hashes:
            hdr = node0.getblockheader(b_hash)
            assert (hdr["version"] & VERSION_BIT_BALANCE_OVERFLOW) != 0
            assert hdr["time"] >= min_time, f"Block {b_hash} timestamp {hdr['time']} < {min_time}"

        for b_hash in post_hashes:
            res = node1.submitblock(node0.getblock(b_hash, 0))
            assert res is None, f"Node 1 rejected valid post-restart block {b_hash}: {res}"
        assert_equal(node1.getblockcount(), GATE_HEIGHT + 2)
        assert_equal(node1.getbestblockhash(), post_hashes[-1])

        self.stop_node(0)
        self.start_node(0, extra_args=enforced_args)
        assert_equal(node0.getblockcount(), GATE_HEIGHT + 2)
        assert_equal(node0.getbestblockhash(), post_hashes[-1])


if __name__ == "__main__":
    MasternodeVersionGateMinTimeTest().main()
