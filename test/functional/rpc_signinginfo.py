#!/usr/bin/env python3
# Copyright (c) 2026 The DeFi Blockchain developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test the getsigninginfo RPC across DF25 boundary, reorgs, and network configs.

Test the following RPCs:
    - getsigninginfo

Tests correspond to code in rpc/blockchain.cpp.
"""

from test_framework.script import DF25_FORK_ID
from test_framework.test_framework import DefiTestFramework
from test_framework.util import (
    assert_equal,
    assert_raises_rpc_error,
)

INT32_MAX = 2147483647
EXPECTED_FORK_ID = f"0x{DF25_FORK_ID:06x}"

PRE_DF25_SIGHASH = {
    "ALL": "0x01",
    "NONE": "0x02",
    "SINGLE": "0x03",
    "ALL_ANYONECANPAY": "0x81",
    "NONE_ANYONECANPAY": "0x82",
    "SINGLE_ANYONECANPAY": "0x83",
    "fork_id": "0x000000",
}

POST_DF25_SIGHASH = {
    "ALL": "0x41",
    "NONE": "0x42",
    "SINGLE": "0x43",
    "ALL_ANYONECANPAY": "0xc1",
    "NONE_ANYONECANPAY": "0xc2",
    "SINGLE_ANYONECANPAY": "0xc3",
    "fork_id": EXPECTED_FORK_ID,
}


def expected_signing_info(blocks, df25_height, forkid_active):
    """Build the exact expected JSON object returned by getsigninginfo."""
    return {
        "blocks": blocks,
        "next_block_height": blocks + 1,
        "df25_height": df25_height,
        "forkid_active": forkid_active,
        "dvm_sighash": POST_DF25_SIGHASH if forkid_active else PRE_DF25_SIGHASH,
    }


class SigningInfoTest(DefiTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 3
        self.extra_args = [
            ["-df25height=10", "-rpccache=1"],
            [],
            ["-df25height=-1"],
        ]

    def setup_network(self):
        # Keep nodes unconnected so each tests an independent -df25height config.
        self.setup_nodes()

    def run_test(self):
        node0, node1, node2 = self.nodes

        # 1. Pre-DF25 on node0 (-df25height=10, -rpccache=1)
        self.log.info("Testing pre-DF25 signing info at genesis and height 8")
        assert_equal(
            node0.getsigninginfo(),
            expected_signing_info(blocks=0, df25_height=10, forkid_active=False),
        )

        node0.generate(8)
        expected_h8 = expected_signing_info(blocks=8, df25_height=10, forkid_active=False)
        assert_equal(node0.getsigninginfo(), expected_h8)
        # Repeat call to exercise RPC result cache hit path
        assert_equal(node0.getsigninginfo(), expected_h8)

        # 2. Exact boundary: tip == DF25Height - 1 (blocks == 9, next_block_height == 10)
        self.log.info("Testing exact DF25Height - 1 activation boundary at height 9")
        node0.generate(1)
        assert_equal(
            node0.getsigninginfo(),
            expected_signing_info(blocks=9, df25_height=10, forkid_active=True),
        )
        block9_hash = node0.getblockhash(9)

        # 3. Post-DF25 at heights 10 and 11 (populate RPC result cache post-DF25)
        self.log.info("Testing post-DF25 signing info at heights 10 and 11")
        node0.generate(1)
        assert_equal(
            node0.getsigninginfo(),
            expected_signing_info(blocks=10, df25_height=10, forkid_active=True),
        )

        node0.generate(1)
        expected_h11 = expected_signing_info(blocks=11, df25_height=10, forkid_active=True)
        assert_equal(node0.getsigninginfo(), expected_h11)
        # Repeat call to ensure GetRPCResultCache() holds the post-DF25 entry
        assert_equal(node0.getsigninginfo(), expected_h11)

        # 4. Reorg & cache invalidation across the DF25 boundary
        self.log.info("Testing invalidateblock reorg across DF25 boundary and cache invalidation")
        node0.invalidateblock(block9_hash)
        assert_equal(node0.getblockcount(), 8)
        assert_equal(node0.getsigninginfo(), expected_h8)

        # Re-mine replacement block at height 9 using a distinct address to avoid
        # any same-second regtest block-hash collision with the invalidated block.
        node0.generate(1, address=node0.get_genesis_keys().operatorAuthAddress)
        new_block9_hash = node0.getblockhash(9)
        assert new_block9_hash != block9_hash
        assert_equal(
            node0.getsigninginfo(),
            expected_signing_info(blocks=9, df25_height=10, forkid_active=True),
        )

        node0.generate(1)
        assert_equal(
            node0.getsigninginfo(),
            expected_signing_info(blocks=10, df25_height=10, forkid_active=True),
        )

        # 5. Default regtest DF25Height = 1 active immediately at genesis (node1)
        self.log.info("Testing default regtest DF25Height = 1 at genesis")
        assert_equal(
            node1.getsigninginfo(),
            expected_signing_info(blocks=0, df25_height=1, forkid_active=True),
        )

        # 6. Unscheduled network (-df25height=-1 -> INT32_MAX) on node2
        self.log.info("Testing unscheduled DF25Height (-df25height=-1 -> INT_MAX)")
        assert_equal(
            node2.getsigninginfo(),
            expected_signing_info(blocks=0, df25_height=INT32_MAX, forkid_active=False),
        )
        node2.generate(2)
        assert_equal(
            node2.getsigninginfo(),
            expected_signing_info(blocks=2, df25_height=INT32_MAX, forkid_active=False),
        )

        # 7. Help output and invalid argument handling
        self.log.info("Testing help output and rejection of unexpected arguments")
        help_text = node0.help("getsigninginfo")
        for expected_field in (
            "getsigninginfo",
            "next_block_height",
            "df25_height",
            "forkid_active",
            "dvm_sighash",
            "fork_id",
        ):
            assert expected_field in help_text, f"Missing {expected_field!r} in help output"

        assert_raises_rpc_error(-1, "getsigninginfo", node0.getsigninginfo, 1)
        assert_raises_rpc_error(-1, "getsigninginfo", node0.getsigninginfo, "extra", 2)


if __name__ == "__main__":
    SigningInfoTest().main()
