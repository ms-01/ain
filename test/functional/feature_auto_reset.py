#!/usr/bin/env python3
# Copyright (c) 2026 The DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test the automatic chainstate reset and mempool discard on node startup (v4.2.6.1).

Scenario:
  * Node is initially run simulating pre-fix v4.2.5 behavior (no gate, legacy version).
  * Node mines blocks across ACTIVATION_HEIGHT up to height 210.
  * A transaction is placed in the mempool so mempool.dat is populated on shutdown.
  * Node is stopped.
  * Node is restarted with v4.2.6.1+ rules (-balanceoverflowheight=205, -mnversiongateheight=205, -autoreset=1, -persistmempool=0).
  * On startup, the synchronous masternode version gate hook in AppInitMain detects that
    the active chain contains a legacy block at ACTIVATION_HEIGHT (height 205) without bit 24.
  * Node automatically calls InvalidateBlock on that block, rewinding the active
    chain to ACTIVATION_HEIGHT - 1 (height 204), flushing state to disk, and clearing both
    in-memory mempool transactions (re-added from the top 10 disconnected blocks) and
    mempool.dat on disk regardless of -persistmempool.
  * Node then mines a new block at ACTIVATION_HEIGHT, which now carries bit 24.
  * Node restarts again to verify that the upgraded chain is not rewound.
"""

import os

from test_framework.test_framework import DefiTestFramework
from test_framework.util import assert_equal

VERSION_BIT_BALANCE_OVERFLOW = 1 << 24
LEGACY_BLOCK_VERSION = 0x20000000  # 536870912
ACTIVATION_HEIGHT = 205
FORK_WARNING_TEXT = "We do not appear to fully agree with our peers"
FORK_WARNING_LOG = "Found invalid chain at least ~120 blocks longer"


class AutoResetTest(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        # Start node simulating legacy pre-fix v4.2.5 node (gates disabled, blockversion legacy)
        self.extra_args = [
            [
                "-mnversiongateheight=1000000",
                "-balanceoverflowheight=1000000",
                f"-blockversion={LEGACY_BLOCK_VERSION}",
                "-autoreset=0",
                "-persistmempool=1",
            ]
        ]

    def run_test(self):
        node = self.nodes[0]

        # Initial chain starts at height 200 on regtest
        assert_equal(node.getblockcount(), 200)

        # 1. Mine >120 legacy blocks across ACTIVATION_HEIGHT up to height 325,
        #    confirm a transaction inside the top 10 legacy blocks (so InvalidateBlock's
        #    UpdateMempoolForReorg re-adds it to ::mempool during rewind), then mine to 330.
        #    (Blocks 201-330 have nVersion = 0x20000000 without bit 24, exceeding the
        #    120-block CheckForkWarningConditions threshold.)
        node.generate(125)
        assert_equal(node.getblockcount(), 325)
        recipient_confirmed = node.getnewaddress()
        txid_in_top10 = node.sendtoaddress(recipient_confirmed, 1.0)
        node.generate(5)
        assert_equal(node.getblockcount(), 330)
        assert txid_in_top10 not in node.getrawmempool()

        # Verify block at ACTIVATION_HEIGHT does NOT have bit 24 set
        hash205 = node.getblockhash(ACTIVATION_HEIGHT)
        block205 = node.getblock(hash205)
        assert_equal(block205["version"] & VERSION_BIT_BALANCE_OVERFLOW, 0)

        # 2. Add an unconfirmed transaction to the mempool (persisted to mempool.dat on shutdown)
        recipient = node.getnewaddress()
        txid_unconfirmed = node.sendtoaddress(recipient, 1.0)
        mempool_before = node.getrawmempool()
        assert txid_unconfirmed in mempool_before, "Mempool should contain unconfirmed transaction"

        # 3. Record block 204 timestamp before stopping node 0 (persisting mempool.dat)
        tip204_time = node.getblockheader(node.getblockhash(ACTIVATION_HEIGHT - 1))["time"]
        aged_mocktime = tip204_time + 30 * 24 * 3600  # 30 days after block 204
        self.stop_node(0)

        mempool_dat_path = os.path.join(node.datadir, "regtest", "mempool.dat")
        assert os.path.exists(mempool_dat_path), "Expected mempool.dat to exist before auto-reset"

        # 4. Restart node 0 with v4.2.6.1+ rules active (-autoreset=1, -persistmempool=0,
        #    gate and overflow active at 205) and an aged tip (mocktime > nMaxTipAge ahead
        #    of block 204) to verify that:
        #      - auto-reset rewinds to 204 and exits IBD,
        #      - in-memory mempool (including txid_in_top10 re-added by UpdateMempoolForReorg) is cleared,
        #      - mempool.dat is deleted from disk even with -persistmempool=0.
        self.start_node(
            0,
            extra_args=[
                f"-mnversiongateheight={ACTIVATION_HEIGHT}",
                f"-balanceoverflowheight={ACTIVATION_HEIGHT}",
                "-autoreset=1",
                "-persistmempool=0",
                f"-mocktime={aged_mocktime}",
            ],
        )

        # 5. Verify that Auto-Reset rewound the active chain to ACTIVATION_HEIGHT - 1 (204)
        #    and exited IBD despite the tip being 30 days older than mocktime.
        current_height = node.getblockcount()
        assert_equal(current_height, ACTIVATION_HEIGHT - 1)
        assert_equal(node.getblockchaininfo()["initialblockdownload"], False)

        # 6. Verify that both in-memory mempool and on-disk mempool.dat were cleared
        mempool_after = node.getrawmempool()
        assert_equal(mempool_after, [])
        assert not os.path.exists(mempool_dat_path), "Expected mempool.dat to be removed on auto-reset even with -persistmempool=0"

        debug_log_path = os.path.join(node.datadir, "regtest", "debug.log")
        with open(debug_log_path, "r", encoding="utf-8") as f:
            rewind_log = f.read()
        rewind_lines = [
            line for line in rewind_log.splitlines()
            if "Masternode version gate: rewinding 126 block(s)" in line
        ]
        assert rewind_lines, "Missing rewind start log"
        rewind_line = rewind_lines[-1]
        assert "bad-version(0x20000000)" in rewind_line, (
            f"Expected bad-version(0x20000000) in rewind log line, got: {rewind_line}"
        )
        assert "missing overflow fix signal" in rewind_line, (
            f"Expected missing overflow fix signal in rewind log line, got: {rewind_line}"
        )
        assert "This can take a long time. Do not stop the node." in rewind_line, "Missing do-not-stop warning in rewind log"
        assert "Masternode version gate: finished rewinding 126 block(s) to height 204 and flushed state to disk." in rewind_log, "Missing rewind completion/flush log"
        assert "Masternode version gate: cleared the mempool after rewinding 126 blocks." in rewind_log, "Missing mempool clear log"

        # 7. Mine a new block at ACTIVATION_HEIGHT with the upgraded node
        hash_new = node.generate(1)[0]
        assert_equal(node.getblockcount(), ACTIVATION_HEIGHT)

        # Verify the new block carries bit 24 (VERSION_BIT_BALANCE_OVERFLOW)
        block_new = node.getblock(hash_new)
        assert (
            block_new["version"] & VERSION_BIT_BALANCE_OVERFLOW
        ) != 0, f"Expected bit 24 in new block version {hex(block_new['version'])}"

        # 8. Verify restart with clean chain does NOT rewind again and emits no fork/corruption warning
        self.stop_node(0)
        self.start_node(
            0,
            extra_args=[
                f"-mnversiongateheight={ACTIVATION_HEIGHT}",
                f"-balanceoverflowheight={ACTIVATION_HEIGHT}",
                "-autoreset=1",
            ],
        )
        assert_equal(node.getblockcount(), ACTIVATION_HEIGHT)

        # Mine one more upgraded block to trigger CheckForkWarningConditions() after restart
        node.generate(1)
        assert_equal(node.getblockcount(), ACTIVATION_HEIGHT + 1)

        assert FORK_WARNING_TEXT not in node.getblockchaininfo()["warnings"], (
            f"Unexpected fork warning in getblockchaininfo: {node.getblockchaininfo()['warnings']}"
        )
        assert FORK_WARNING_TEXT not in node.getnetworkinfo()["warnings"], (
            f"Unexpected fork warning in getnetworkinfo: {node.getnetworkinfo()['warnings']}"
        )
        debug_log_path = os.path.join(node.datadir, "regtest", "debug.log")
        with open(debug_log_path, "r", encoding="utf-8") as f:
            debug_log = f.read()
        assert FORK_WARNING_LOG not in debug_log, (
            "Unexpected CheckForkWarningConditions log for auto-reset legacy chain"
        )

        # 9. Positive regression check: an invalidated *upgraded* chain (>120 blocks)
        # must still trigger the fork/corruption warning and not be shadowed by the legacy chain.
        node.generate(125)
        assert_equal(node.getblockcount(), ACTIVATION_HEIGHT + 126)
        node.invalidateblock(hash_new)
        assert_equal(node.getblockcount(), ACTIVATION_HEIGHT - 1)
        # Restart so LoadBlockIndex() populates pindexBestInvalid from disk (skipping the
        # legacy chain but picking up the invalidated upgraded chain), then mine one block
        # to trigger CheckForkWarningConditions().
        self.stop_node(0)
        self.start_node(
            0,
            extra_args=[
                f"-mnversiongateheight={ACTIVATION_HEIGHT}",
                f"-balanceoverflowheight={ACTIVATION_HEIGHT}",
                "-autoreset=1",
            ],
        )
        node.generate(1)
        assert_equal(node.getblockcount(), ACTIVATION_HEIGHT)
        assert FORK_WARNING_TEXT in node.getblockchaininfo()["warnings"], (
            f"Expected fork warning for invalidated upgraded chain, got: {node.getblockchaininfo()['warnings']}"
        )
        assert FORK_WARNING_TEXT in node.getnetworkinfo()["warnings"], (
            f"Expected fork warning in getnetworkinfo, got: {node.getnetworkinfo()['warnings']}"
        )


if __name__ == "__main__":
    AutoResetTest().main()
