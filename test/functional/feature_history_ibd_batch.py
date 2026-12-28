#!/usr/bin/env python3
# Copyright (c) 2014-2019 The Bitcoin Core developers
# Copyright (c) DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test batched history DB flushing during IBD, reorg, restart, and post-IBD."""

from test_framework.test_framework import DefiTestFramework
from test_framework.util import assert_equal, connect_nodes, disconnect_nodes

import time


class HistoryIBDBatchTest(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.setup_clean_chain = True
        common_args = [
            "-txnotokens=0",
            "-amkheight=50",
            "-bayfrontheight=50",
            "-bayfrontgardensheight=50",
            "-dakotaheight=100",
            "-eunosheight=100",
            "-eunospayaheight=100",
            "-fortcanningheight=100",
            "-fortcanninghillheight=110",
            "-fortcanningepilogueheight=110",
            "-acindex=1",
            "-vaultindex=1",
        ]
        self.extra_args = [common_args, common_args]

    def _account_db_history(self, node):
        # Filter out local-wallet UTXO entries (blockReward/sent/receive) so node 0
        # (mining wallet) and node 1 (syncing node) are compared on paccountHistoryDB.
        return [
            e
            for e in node.listaccounthistory("all", {"limit": 1000})
            if e["type"] not in ("blockReward", "sent", "receive")
        ]

    def _assert_history_equal(self, vault_id):
        n1_acct = self._account_db_history(self.nodes[1])
        n0_acct = self._account_db_history(self.nodes[0])
        assert len(n1_acct) > 0
        assert_equal(n1_acct, n0_acct)
        assert_equal(
            self.nodes[1].listburnhistory({"limit": 1000}),
            self.nodes[0].listburnhistory({"limit": 1000}),
        )
        assert_equal(
            self.nodes[1].getburninfo(),
            self.nodes[0].getburninfo(),
        )
        n1_vault = self.nodes[1].listvaulthistory(vault_id, {"limit": 1000})
        n0_vault = self.nodes[0].listvaulthistory(vault_id, {"limit": 1000})
        assert len(n1_vault) > 0
        assert_equal(n1_vault, n0_vault)

    def run_test(self):
        # Disconnect node 1 so it later syncs the full chain in IBD.
        disconnect_nodes(self.nodes[0], 1)
        disconnect_nodes(self.nodes[1], 0)

        # Mine all initial blocks on node 0 with an old mocktime (> 24h in the past)
        # so node 1 (running at real wall-clock time) stays in IBD while connecting them.
        old_time = int(time.time()) - 200000
        self.nodes[0].setmocktime(old_time)

        self.nodes[0].generate(115)

        # Account & burn history activity
        addr_a = self.nodes[0].getnewaddress("", "legacy")
        addr_b = self.nodes[0].getnewaddress("", "legacy")
        burn_address = "mfburnZSAM7Gs1hpDeNaMotJXSGA7edosG"

        self.nodes[0].utxostoaccount({addr_a: "50@DFI"})
        self.nodes[0].generate(1)

        self.nodes[0].accounttoaccount(addr_a, {addr_b: "10@DFI"})
        self.nodes[0].generate(1)

        # Fee burn (masternode creation) + UTXO burn
        mn_collateral = self.nodes[0].getnewaddress("", "legacy")
        self.nodes[0].createmasternode(mn_collateral)
        self.nodes[0].sendtoaddress(burn_address, 1)
        self.nodes[0].generate(1)

        # Vault & loan scheme history (including scheme update to exercise ForEachGlobalScheme)
        oracle_addr = self.nodes[0].getnewaddress("", "legacy")
        oracle_tx = self.nodes[0].appointoracle(
            oracle_addr,
            [{"currency": "USD", "token": "DFI"}, {"currency": "USD", "token": "DUSD"}],
            10,
        )
        self.nodes[0].generate(1)

        self.nodes[0].setoracledata(
            oracle_tx,
            old_time,
            [
                {"currency": "USD", "tokenAmount": "100.00000000@DFI"},
                {"currency": "USD", "tokenAmount": "1.00000000@DUSD"},
            ],
        )
        self.nodes[0].generate(1)

        self.nodes[0].createloanscheme(150, 5, "LOAN0001")
        self.nodes[0].generate(1)

        update_height = self.nodes[0].getblockcount() + 2
        self.nodes[0].updateloanscheme(160, 4, "LOAN0001", update_height)
        self.nodes[0].generate(2)

        self.nodes[0].setcollateraltoken(
            {
                "token": "DFI",
                "factor": 1,
                "fixedIntervalPriceId": "DFI/USD",
            }
        )
        self.nodes[0].setloantoken(
            {
                "symbol": "DUSD",
                "name": "DUSD",
                "fixedIntervalPriceId": "DUSD/USD",
                "mintable": True,
                "interest": 1,
            }
        )
        self.nodes[0].generate(6)

        vault_owner = self.nodes[0].getnewaddress("", "legacy")
        vault_id = self.nodes[0].createvault(vault_owner, "LOAN0001")
        self.nodes[0].generate(1)

        self.nodes[0].deposittovault(vault_id, addr_a, "20@DFI")
        self.nodes[0].generate(1)

        self.nodes[0].takeloan({"vaultId": vault_id, "amounts": "10@DUSD"})
        self.nodes[0].generate(1)

        self.nodes[0].withdrawfromvault(vault_id, addr_a, "1@DFI")
        self.nodes[0].generate(1)

        # Extra post-vault account transfer so the last blocks have distinct history entries.
        self.nodes[0].accounttoaccount(addr_a, {addr_b: "3@DFI"})
        self.nodes[0].generate(1)

        tip_height = self.nodes[0].getblockcount()

        # Connect node 1 and sync all blocks while node 1 is in IBD.
        connect_nodes(self.nodes[0], 1)
        self.sync_blocks()

        # Verify node 1 actually connected those blocks in IBD.
        assert_equal(self.nodes[1].getblockchaininfo()["initialblockdownload"], True)

        # 1. RPC reads while STILL in IBD must match node 0 identically (flush-before-read).
        self._assert_history_equal(vault_id)

        # 2. Reorg while in IBD: disconnect last 4 blocks, check rollback, then reconsider.
        reorg_height = tip_height - 3
        reorg_hash = self.nodes[1].getblockhash(reorg_height)
        self.nodes[1].invalidateblock(reorg_hash)
        assert_equal(self.nodes[1].getblockcount(), reorg_height - 1)
        assert_equal(self.nodes[1].getblockchaininfo()["initialblockdownload"], True)

        # Ensure no stale history entries remain above the rolled-back height.
        for entry in self.nodes[1].listaccounthistory("all", {"limit": 1000}):
            assert entry["blockHeight"] < reorg_height
        for entry in self.nodes[1].listvaulthistory(vault_id, {"limit": 1000}):
            assert entry["blockHeight"] < reorg_height

        self.nodes[1].reconsiderblock(reorg_hash)
        assert_equal(self.nodes[1].getblockcount(), tip_height)
        assert_equal(self.nodes[1].getblockchaininfo()["initialblockdownload"], True)
        self._assert_history_equal(vault_id)

        # 3. Clean restart while still in IBD must persist all buffered history writes.
        # Clear TestNode.Mocktime (set by node 0's generate()) so start_node(1) restarts
        # at wall-clock time and remains in IBD.
        self.nodes[1].reset_mocktime()
        self.stop_node(1)
        self.start_node(1, self.extra_args[1])
        assert_equal(self.nodes[1].getblockcount(), tip_height)
        assert_equal(self.nodes[1].getblockchaininfo()["initialblockdownload"], True)
        self._assert_history_equal(vault_id)

        # 4. Exit IBD (current block timestamp) and verify post-IBD per-block flushing.
        connect_nodes(self.nodes[0], 1)
        self.nodes[0].setmocktime(int(time.time()))
        self.nodes[0].accounttoaccount(addr_a, {addr_b: "1@DFI"})
        self.nodes[0].generate(1)
        self.sync_blocks()

        assert_equal(self.nodes[1].getblockchaininfo()["initialblockdownload"], False)
        self._assert_history_equal(vault_id)


if __name__ == "__main__":
    HistoryIBDBatchTest().main()
