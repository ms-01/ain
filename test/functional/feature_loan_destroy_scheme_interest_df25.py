#!/usr/bin/env python3
# Copyright (c) DeFi Blockchain Developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test DF25 vault loan interest rebasing on loan scheme destruction migration."""

from decimal import Decimal
import calendar
import time

from test_framework.test_framework import DefiTestFramework
from test_framework.util import assert_equal


class LoanDestroySchemeInterestDF25Test(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.df25height = 250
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

    def update_oracle_price(self):
        oracle_prices = [
            {"currency": "USD", "tokenAmount": "100@DFI"},
            {"currency": "USD", "tokenAmount": "1@DUSD"},
            {"currency": "USD", "tokenAmount": "10@TSLA"},
        ]
        timestamp = calendar.timegm(time.gmtime())
        self.nodes[0].setoracledata(self.oracle_id1, timestamp, oracle_prices)
        self.nodes[0].setoracledata(self.oracle_id2, timestamp, oracle_prices)
        self.nodes[0].generate(6)

    def create_vault_with_loans(self, scheme_id, collateral_amount, loan_amounts):
        vault_id = self.nodes[0].createvault(self.account0, scheme_id)
        self.nodes[0].generate(1)
        self.nodes[0].deposittovault(vault_id, self.account0, collateral_amount)
        self.nodes[0].generate(1)
        if loan_amounts:
            self.nodes[0].takeloan({"vaultId": vault_id, "amounts": loan_amounts})
            self.nodes[0].generate(1)
        return vault_id

    @staticmethod
    def get_interest_amount(vault_info, symbol):
        for entry in vault_info["interestAmounts"]:
            amount, sym = entry.split("@")
            if sym == symbol:
                return Decimal(amount)
        return Decimal("0")

    def setup(self):
        self.nodes[0].generate(115)
        self.account0 = self.nodes[0].get_genesis_keys().ownerAuthAddress

        price_feeds = [
            {"currency": "USD", "token": "DFI"},
            {"currency": "USD", "token": "DUSD"},
            {"currency": "USD", "token": "TSLA"},
        ]
        oracle_addr1 = self.nodes[0].getnewaddress("", "legacy")
        self.oracle_id1 = self.nodes[0].appointoracle(oracle_addr1, price_feeds, 10)
        oracle_addr2 = self.nodes[0].getnewaddress("", "legacy")
        self.oracle_id2 = self.nodes[0].appointoracle(oracle_addr2, price_feeds, 10)
        self.nodes[0].generate(1)
        self.update_oracle_price()

        self.nodes[0].setcollateraltoken(
            {"token": "DFI", "factor": 1, "fixedIntervalPriceId": "DFI/USD"}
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
                "interest": 0.5,
            }
        )
        self.nodes[0].generate(1)

        self.nodes[0].utxostoaccount({self.account0: "200@0"})
        self.nodes[0].generate(1)

        # Default scheme at 1%, control scheme at 2%, and four 0.01% schemes
        # (distinct mincolratio values so creation does not collide).
        self.nodes[0].createloanscheme(150, 1, "DEF1")
        self.nodes[0].createloanscheme(175, 2, "KEEP")
        self.nodes[0].createloanscheme(150, 0.01, "PREIMM")
        self.nodes[0].createloanscheme(155, 0.01, "PREDEL")
        self.nodes[0].createloanscheme(160, 0.01, "POSTIMM")
        self.nodes[0].createloanscheme(165, 0.01, "POSTDEL")
        self.nodes[0].generate(1)

        # Reference vault on the default scheme (1%) with identical debt amounts
        self.vault_ref = self.create_vault_with_loans(
            "DEF1", "20@DFI", ["100@DUSD", "10@TSLA"]
        )
        self.ref_dusd = self.nodes[0].getstoredinterest(self.vault_ref, "DUSD")
        self.ref_tsla = self.nodes[0].getstoredinterest(self.vault_ref, "TSLA")

        # Control vault on KEEP scheme (must never be touched)
        self.vault_keep = self.create_vault_with_loans("KEEP", "20@DFI", ["100@DUSD"])
        self.keep_before = self.nodes[0].getstoredinterest(self.vault_keep, "DUSD")

    def test_pre_df25_immediate_destroy(self):
        vault_id = self.create_vault_with_loans(
            "PREIMM", "20@DFI", ["100@DUSD", "10@TSLA"]
        )
        before_dusd = self.nodes[0].getstoredinterest(vault_id, "DUSD")
        before_tsla = self.nodes[0].getstoredinterest(vault_id, "TSLA")
        assert Decimal(before_dusd["interestPerBlock"]) < Decimal(
            self.ref_dusd["interestPerBlock"]
        )
        assert Decimal(before_tsla["interestPerBlock"]) < Decimal(
            self.ref_tsla["interestPerBlock"]
        )

        self.nodes[0].generate(5)
        self.nodes[0].destroyloanscheme("PREIMM")
        self.nodes[0].generate(1)

        assert self.nodes[0].getblockcount() < self.df25height
        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "DEF1")

        # Pre-DF25: legacy behavior leaves stored interest snapshot untouched
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "DUSD"), before_dusd)
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "TSLA"), before_tsla)

    def test_pre_df25_delayed_destroy(self):
        vault_id = self.create_vault_with_loans("PREDEL", "20@DFI", ["100@DUSD"])
        before_dusd = self.nodes[0].getstoredinterest(vault_id, "DUSD")
        assert Decimal(before_dusd["interestPerBlock"]) < Decimal(
            self.ref_dusd["interestPerBlock"]
        )

        target_height = self.nodes[0].getblockcount() + 5
        assert target_height < self.df25height
        self.nodes[0].destroyloanscheme("PREDEL", target_height)
        self.nodes[0].generate(target_height - self.nodes[0].getblockcount())

        assert_equal(self.nodes[0].getblockcount(), target_height)
        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "DEF1")

        # Pre-DF25: legacy behavior leaves stored interest snapshot untouched
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "DUSD"), before_dusd)

    def test_post_df25_immediate_destroy(self):
        vault_id = self.create_vault_with_loans(
            "POSTIMM", "20@DFI", ["100@DUSD", "10@TSLA"]
        )
        vault_empty = self.create_vault_with_loans("POSTIMM", "10@DFI", [])

        before_dusd = self.nodes[0].getstoredinterest(vault_id, "DUSD")
        before_tsla = self.nodes[0].getstoredinterest(vault_id, "TSLA")
        assert Decimal(before_dusd["interestPerBlock"]) < Decimal(
            self.ref_dusd["interestPerBlock"]
        )
        assert Decimal(before_tsla["interestPerBlock"]) < Decimal(
            self.ref_tsla["interestPerBlock"]
        )

        self.nodes[0].generate(5)
        self.nodes[0].destroyloanscheme("POSTIMM")
        self.nodes[0].generate(1)

        destroy_height = self.nodes[0].getblockcount()
        destroy_hash = self.nodes[0].getbestblockhash()
        assert destroy_height >= self.df25height

        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "DEF1")
        assert_equal(self.nodes[0].getvault(vault_empty)["loanSchemeId"], "DEF1")

        # Post-DF25: interest snapshots immediately rebased to DEF1 rate
        after_dusd = self.nodes[0].getstoredinterest(vault_id, "DUSD")
        after_tsla = self.nodes[0].getstoredinterest(vault_id, "TSLA")

        assert_equal(after_dusd["height"], destroy_height)
        assert_equal(after_dusd["interestPerBlock"], self.ref_dusd["interestPerBlock"])
        expected_dusd_to_height = Decimal(before_dusd["interestToHeight"]) + Decimal(
            before_dusd["interestPerBlock"]
        ) * (destroy_height - before_dusd["height"])
        assert_equal(Decimal(after_dusd["interestToHeight"]), expected_dusd_to_height)

        assert_equal(after_tsla["height"], destroy_height)
        assert_equal(after_tsla["interestPerBlock"], self.ref_tsla["interestPerBlock"])
        expected_tsla_to_height = Decimal(before_tsla["interestToHeight"]) + Decimal(
            before_tsla["interestPerBlock"]
        ) * (destroy_height - before_tsla["height"])
        assert_equal(Decimal(after_tsla["interestToHeight"]), expected_tsla_to_height)

        # Control vault on KEEP scheme is unaffected
        assert_equal(self.nodes[0].getvault(self.vault_keep)["loanSchemeId"], "KEEP")
        assert_equal(
            self.nodes[0].getstoredinterest(self.vault_keep, "DUSD"), self.keep_before
        )

        # Subsequent blocks accrue at the new rate without any borrower debt action
        interest_at_destroy = self.get_interest_amount(
            self.nodes[0].getvault(vault_id), "DUSD"
        )
        self.nodes[0].generate(10)
        interest_after_10 = self.get_interest_amount(
            self.nodes[0].getvault(vault_id), "DUSD"
        )
        new_ipb = Decimal(after_dusd["interestPerBlock"])
        old_ipb = Decimal(before_dusd["interestPerBlock"])
        delta = interest_after_10 - interest_at_destroy
        assert delta > old_ipb * 10
        assert abs(delta - (new_ipb * 10)) <= Decimal("0.00000001")

        # Reorg rollback restores prior scheme and interest snapshots cleanly
        self.nodes[0].invalidateblock(destroy_hash)
        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "POSTIMM")
        assert_equal(self.nodes[0].getvault(vault_empty)["loanSchemeId"], "POSTIMM")
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "DUSD"), before_dusd)
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "TSLA"), before_tsla)

        # Reconsidering restores migrated scheme and rebased interest snapshots
        self.nodes[0].reconsiderblock(destroy_hash)
        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "DEF1")
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "DUSD"), after_dusd)
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "TSLA"), after_tsla)

    def test_post_df25_delayed_destroy(self):
        vault_id = self.create_vault_with_loans(
            "POSTDEL", "20@DFI", ["100@DUSD", "10@TSLA"]
        )
        before_dusd = self.nodes[0].getstoredinterest(vault_id, "DUSD")
        before_tsla = self.nodes[0].getstoredinterest(vault_id, "TSLA")
        assert Decimal(before_dusd["interestPerBlock"]) < Decimal(
            self.ref_dusd["interestPerBlock"]
        )
        assert Decimal(before_tsla["interestPerBlock"]) < Decimal(
            self.ref_tsla["interestPerBlock"]
        )

        target_height = self.nodes[0].getblockcount() + 6
        assert target_height >= self.df25height
        self.nodes[0].destroyloanscheme("POSTDEL", target_height)

        # Before target_height: scheme and interest snapshot must remain unchanged
        self.nodes[0].generate(target_height - 1 - self.nodes[0].getblockcount())
        assert_equal(self.nodes[0].getblockcount(), target_height - 1)
        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "POSTDEL")
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "DUSD"), before_dusd)
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "TSLA"), before_tsla)

        # At target_height: delayed destruction migrates vault and rebases interest
        self.nodes[0].generate(1)
        destroy_hash = self.nodes[0].getbestblockhash()
        assert_equal(self.nodes[0].getblockcount(), target_height)
        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "DEF1")

        after_dusd = self.nodes[0].getstoredinterest(vault_id, "DUSD")
        after_tsla = self.nodes[0].getstoredinterest(vault_id, "TSLA")

        assert_equal(after_dusd["height"], target_height)
        assert_equal(after_dusd["interestPerBlock"], self.ref_dusd["interestPerBlock"])
        expected_dusd_to_height = Decimal(before_dusd["interestToHeight"]) + Decimal(
            before_dusd["interestPerBlock"]
        ) * (target_height - before_dusd["height"])
        assert_equal(Decimal(after_dusd["interestToHeight"]), expected_dusd_to_height)

        assert_equal(after_tsla["height"], target_height)
        assert_equal(after_tsla["interestPerBlock"], self.ref_tsla["interestPerBlock"])
        expected_tsla_to_height = Decimal(before_tsla["interestToHeight"]) + Decimal(
            before_tsla["interestPerBlock"]
        ) * (target_height - before_tsla["height"])
        assert_equal(Decimal(after_tsla["interestToHeight"]), expected_tsla_to_height)

        # Control vault on KEEP scheme is unaffected
        assert_equal(self.nodes[0].getvault(self.vault_keep)["loanSchemeId"], "KEEP")
        assert_equal(
            self.nodes[0].getstoredinterest(self.vault_keep, "DUSD"), self.keep_before
        )

        # Subsequent blocks accrue at the new rate without any borrower debt action
        interest_at_destroy = self.get_interest_amount(
            self.nodes[0].getvault(vault_id), "DUSD"
        )
        self.nodes[0].generate(10)
        interest_after_10 = self.get_interest_amount(
            self.nodes[0].getvault(vault_id), "DUSD"
        )
        new_ipb = Decimal(after_dusd["interestPerBlock"])
        old_ipb = Decimal(before_dusd["interestPerBlock"])
        delta = interest_after_10 - interest_at_destroy
        assert delta > old_ipb * 10
        assert abs(delta - (new_ipb * 10)) <= Decimal("0.00000001")

        # Reorg rollback restores prior scheme and interest snapshots cleanly
        self.nodes[0].invalidateblock(destroy_hash)
        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "POSTDEL")
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "DUSD"), before_dusd)
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "TSLA"), before_tsla)

        # Reconsidering restores migrated scheme and rebased interest snapshots
        self.nodes[0].reconsiderblock(destroy_hash)
        assert_equal(self.nodes[0].getvault(vault_id)["loanSchemeId"], "DEF1")
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "DUSD"), after_dusd)
        assert_equal(self.nodes[0].getstoredinterest(vault_id, "TSLA"), after_tsla)

    def run_test(self):
        self.setup()
        self.test_pre_df25_immediate_destroy()
        self.test_pre_df25_delayed_destroy()

        # Advance past DF25Height and refresh oracle prices
        blocks_needed = self.df25height - self.nodes[0].getblockcount()
        if blocks_needed > 0:
            self.nodes[0].generate(blocks_needed)
        self.update_oracle_price()
        assert self.nodes[0].getblockcount() >= self.df25height

        self.test_post_df25_immediate_destroy()
        self.test_post_df25_delayed_destroy()


if __name__ == "__main__":
    LoanDestroySchemeInterestDF25Test().main()
