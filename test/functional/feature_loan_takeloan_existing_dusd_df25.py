#!/usr/bin/env python3
# Copyright (c) DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test DF25 existing vault DUSD debt check in TakeLoan CollateralPctCheck."""

from test_framework.test_framework import DefiTestFramework
from test_framework.util import (
    assert_equal,
    assert_raises_rpc_error,
)

import calendar
import time


ERR_STRING_MIN_COLLATERAL_DFI_PCT = (
    "At least 50% of the minimum required collateral must be in DFI"
)


class TakeLoanExistingDUSDDebtDF25Test(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.df25height = 200
        self.extra_args = [
            [
                "-txnotokens=0",
                "-amkheight=1",
                "-bayfrontheight=1",
                "-eunosheight=1",
                "-fortcanningheight=1",
                "-fortcanningmuseumheight=1",
                "-fortcanningparkheight=1",
                "-fortcanninghillheight=1",
                "-fortcanningcrunchheight=1",
                "-fortcanningroadheight=1",
                "-fortcanninggreatworldheight=1",
                "-fortcanningepilogueheight=1",
                "-grandcentralheight=1",
                "-grandcentralepilogueheight=1",
                "-metachainheight=1",
                f"-df25height={self.df25height}",
            ]
        ]

    def new_vault(self, loan_scheme, amounts):
        vault_id = self.nodes[0].createvault(self.account0, loan_scheme)
        self.nodes[0].generate(1)
        for amount in amounts:
            self.nodes[0].deposittovault(vault_id, self.account0, amount)
            self.nodes[0].generate(1)
        vault = self.nodes[0].getvault(vault_id)
        assert_equal(vault["collateralAmounts"], amounts)
        return vault_id

    def update_oracle_price(self):
        oracle_prices = [
            {"currency": "USD", "tokenAmount": "10@TSLA"},
            {"currency": "USD", "tokenAmount": "1@DUSD"},
            {"currency": "USD", "tokenAmount": "1@BTC"},
            {"currency": "USD", "tokenAmount": "10@DFI"},
        ]
        timestamp = calendar.timegm(time.gmtime())
        self.nodes[0].setoracledata(self.oracle_id1, timestamp, oracle_prices)
        self.nodes[0].setoracledata(self.oracle_id2, timestamp, oracle_prices)
        self.nodes[0].generate(10)

    def setup(self):
        self.nodes[0].generate(115)
        self.account0 = self.nodes[0].get_genesis_keys().ownerAuthAddress

        price_feeds = [
            {"currency": "USD", "token": "DFI"},
            {"currency": "USD", "token": "DUSD"},
            {"currency": "USD", "token": "BTC"},
            {"currency": "USD", "token": "TSLA"},
        ]
        oracle_addr1 = self.nodes[0].getnewaddress("", "legacy")
        self.oracle_id1 = self.nodes[0].appointoracle(oracle_addr1, price_feeds, 10)
        oracle_addr2 = self.nodes[0].getnewaddress("", "legacy")
        self.oracle_id2 = self.nodes[0].appointoracle(oracle_addr2, price_feeds, 10)
        self.nodes[0].generate(1)
        self.update_oracle_price()

        self.nodes[0].createtoken(
            {
                "symbol": "BTC",
                "name": "Token BTC",
                "isDAT": True,
                "collateralAddress": self.account0,
            }
        )
        self.nodes[0].generate(1)

        self.nodes[0].setcollateraltoken(
            {"token": "DFI", "factor": 1, "fixedIntervalPriceId": "DFI/USD"}
        )
        self.nodes[0].setcollateraltoken(
            {"token": "BTC", "factor": 1, "fixedIntervalPriceId": "BTC/USD"}
        )
        self.nodes[0].setloantoken(
            {
                "symbol": "DUSD",
                "name": "DUSD stable token",
                "fixedIntervalPriceId": "DUSD/USD",
                "mintable": True,
                "interest": 0,
            }
        )
        self.nodes[0].setloantoken(
            {
                "symbol": "TSLA",
                "name": "TSLA token",
                "fixedIntervalPriceId": "TSLA/USD",
                "mintable": True,
                "interest": 0,
            }
        )
        self.nodes[0].generate(1)

        self.nodes[0].setcollateraltoken(
            {"token": "DUSD", "factor": 0.99, "fixedIntervalPriceId": "DUSD/USD"}
        )
        self.nodes[0].generate(1)

        self.nodes[0].minttokens({"amounts": ["1000@TSLA", "10000@DUSD", "10000@BTC"], "to": self.account0})
        self.nodes[0].generate(1)
        self.nodes[0].utxostoaccount({self.account0: "200@0"})
        self.nodes[0].generate(1)

        self.nodes[0].createpoolpair(
            {
                "tokenA": "DFI",
                "tokenB": "DUSD",
                "commission": 0,
                "status": True,
                "ownerAddress": self.account0,
                "pairSymbol": "DFI-DUSD",
            }
        )
        self.nodes[0].generate(1)
        self.nodes[0].addpoolliquidity(
            {self.account0: ["100@DFI", "1000@DUSD"]}, self.account0
        )
        self.nodes[0].generate(1)

        self.nodes[0].createloanscheme(150, 1, "LOAN1")
        self.nodes[0].generate(10)

    def run_test(self):
        self.setup()
        self.update_oracle_price()

        # Pre-DF25 (height < df25height):
        # Vault with mixed collateral: 1 DFI ($10), 200 BTC ($200), 40 DUSD ($39.60).
        # Taking 1 DUSD ($1) then 5 TSLA ($50) yields $51 total debt -> 50% required
        # collateral = $38.25. DFI ($10) < $38.25, while DFI + DUSD ($49.60) >= $38.25.
        assert self.nodes[0].getblockcount() < self.df25height
        vault_pre = self.new_vault(
            "LOAN1",
            ["1.00000000@DFI", "200.00000000@BTC", "40.00000000@DUSD"],
        )
        self.nodes[0].takeloan({"vaultId": vault_pre, "amounts": "1.00000000@DUSD"})
        self.nodes[0].generate(1)
        self.nodes[0].takeloan({"vaultId": vault_pre, "amounts": "5.00000000@TSLA"})
        self.nodes[0].generate(1)
        assert_equal(
            sorted(x.split("@")[1] for x in self.nodes[0].getvault(vault_pre)["loanAmounts"]),
            ["DUSD", "TSLA"],
        )

        # Control pre-DF25: taking DUSD + TSLA in a single TakeLoan is rejected.
        vault_pre_combined = self.new_vault(
            "LOAN1",
            ["1.00000000@DFI", "200.00000000@BTC", "40.00000000@DUSD"],
        )
        assert_raises_rpc_error(
            -32600,
            ERR_STRING_MIN_COLLATERAL_DFI_PCT,
            self.nodes[0].takeloan,
            {
                "vaultId": vault_pre_combined,
                "amounts": ["1.00000000@DUSD", "5.00000000@TSLA"],
            },
        )

        # Advance across DF25Height.
        height = self.nodes[0].getblockcount()
        self.nodes[0].generate(self.df25height - height + 2)
        self.update_oracle_price()
        assert self.nodes[0].getblockcount() >= self.df25height

        # Post-DF25: existing DUSD debt enforces the DFI-only 50% collateral check
        # on subsequent non-DUSD-only TakeLoan calls.
        vault_post = self.new_vault(
            "LOAN1",
            ["1.00000000@DFI", "200.00000000@BTC", "40.00000000@DUSD"],
        )
        self.nodes[0].takeloan({"vaultId": vault_post, "amounts": "1.00000000@DUSD"})
        self.nodes[0].generate(1)
        assert_raises_rpc_error(
            -32600,
            ERR_STRING_MIN_COLLATERAL_DFI_PCT,
            self.nodes[0].takeloan,
            {"vaultId": vault_post, "amounts": "5.00000000@TSLA"},
        )

        # Control post-DF25: single-tx combined DUSD + TSLA fails with the same error.
        vault_post_combined = self.new_vault(
            "LOAN1",
            ["1.00000000@DFI", "200.00000000@BTC", "40.00000000@DUSD"],
        )
        assert_raises_rpc_error(
            -32600,
            ERR_STRING_MIN_COLLATERAL_DFI_PCT,
            self.nodes[0].takeloan,
            {
                "vaultId": vault_post_combined,
                "amounts": ["1.00000000@DUSD", "5.00000000@TSLA"],
            },
        )

        # Post-DF25 sufficient DFI control: depositing 3 more DFI ($40 total >= $38.25)
        # allows the subsequent TSLA loan to succeed.
        self.nodes[0].deposittovault(vault_post, self.account0, "3.00000000@DFI")
        self.nodes[0].generate(1)
        self.nodes[0].takeloan({"vaultId": vault_post, "amounts": "5.00000000@TSLA"})
        self.nodes[0].generate(1)
        assert_equal(
            sorted(x.split("@")[1] for x in self.nodes[0].getvault(vault_post)["loanAmounts"]),
            ["DUSD", "TSLA"],
        )

        # Post-DF25 repayment control: repaying all DUSD debt allows a subsequent
        # TSLA-only loan backed by DFI + DUSD collateral.
        vault_repay = self.new_vault(
            "LOAN1",
            ["1.00000000@DFI", "200.00000000@BTC", "40.00000000@DUSD"],
        )
        self.nodes[0].takeloan({"vaultId": vault_repay, "amounts": "1.00000000@DUSD"})
        self.nodes[0].generate(1)
        assert_raises_rpc_error(
            -32600,
            ERR_STRING_MIN_COLLATERAL_DFI_PCT,
            self.nodes[0].takeloan,
            {"vaultId": vault_repay, "amounts": "5.00000000@TSLA"},
        )
        self.nodes[0].paybackloan(
            {
                "vaultId": vault_repay,
                "from": self.account0,
                "amounts": "1.10000000@DUSD",
            }
        )
        self.nodes[0].generate(1)
        assert_equal(self.nodes[0].getvault(vault_repay)["loanAmounts"], [])
        self.nodes[0].takeloan({"vaultId": vault_repay, "amounts": "5.00000000@TSLA"})
        self.nodes[0].generate(1)
        assert_equal(
            [x.split("@")[1] for x in self.nodes[0].getvault(vault_repay)["loanAmounts"]],
            ["TSLA"],
        )

        # Post-DF25 100% DUSD looped vault control: remains unaffected when
        # v0/vaults/dusd-vault/enabled is true.
        self.nodes[0].setgov({"ATTRIBUTES": {"v0/vaults/dusd-vault/enabled": "true"}})
        self.nodes[0].generate(1)
        vault_looped = self.new_vault("LOAN1", ["100.00000000@DUSD"])
        self.nodes[0].takeloan({"vaultId": vault_looped, "amounts": "1.00000000@DUSD"})
        self.nodes[0].generate(1)
        self.nodes[0].takeloan({"vaultId": vault_looped, "amounts": "5.00000000@TSLA"})
        self.nodes[0].generate(1)
        assert_equal(
            sorted(x.split("@")[1] for x in self.nodes[0].getvault(vault_looped)["loanAmounts"]),
            ["DUSD", "TSLA"],
        )


if __name__ == "__main__":
    TakeLoanExistingDUSDDebtDF25Test().main()
