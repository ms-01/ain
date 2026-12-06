#!/usr/bin/env python3
# Copyright (c) 2026 The DeFiChain developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test DF25 DVM SIGHASH_FORKID replay protection across its full lifecycle."""

import calendar
import time
from decimal import Decimal

from test_framework.address import key_to_p2pkh, key_to_p2wpkh
from test_framework.key import ECKey
from test_framework.messages import (
    COIN,
    COutPoint,
    CTransaction,
    CTxIn,
    CTxInWitness,
    CTxOut,
)
from test_framework.script import (
    CScript,
    OP_0,
    OP_CHECKSIG,
    OP_DUP,
    OP_EQUALVERIFY,
    OP_HASH160,
    SIGHASH_ALL,
    SIGHASH_ANYONECANPAY,
    SIGHASH_FORKID,
    SIGHASH_SINGLE,
    SegwitVersion1SignatureHash,
    SignatureHash,
    hash160,
)
from test_framework.test_framework import DefiTestFramework
from test_framework.util import (
    assert_equal,
    assert_greater_than_or_equal,
    assert_raises_rpc_error,
    disconnect_nodes,
)

EARLY_DF25_HEIGHT = 135
DF25_HEIGHT = 160
LEGACY_DF25_HEIGHT = 999999

LEGACY_SIGHASH_TYPES = [
    "ALL",
    "NONE",
    "SINGLE",
    "ALL|ANYONECANPAY",
    "NONE|ANYONECANPAY",
    "SINGLE|ANYONECANPAY",
]

FORKID_SIGHASH_TYPES = [
    "ALL|FORKID",
    "NONE|FORKID",
    "SINGLE|FORKID",
    "ALL|FORKID|ANYONECANPAY",
    "NONE|FORKID|ANYONECANPAY",
    "SINGLE|FORKID|ANYONECANPAY",
]


def make_p2pkh_script(pubkeyhash):
    return CScript([OP_DUP, OP_HASH160, pubkeyhash, OP_EQUALVERIFY, OP_CHECKSIG])


def make_p2wpkh_script(pubkeyhash):
    return CScript([OP_0, pubkeyhash])


class DvmReplayProtectionDF25Test(DefiTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 3
        common_args = [
            "-txindex=1",
            "-txnotokens=0",
            "-amkheight=1",
            "-bayfrontheight=1",
            "-bayfrontmarinaheight=1",
            "-bayfrontgardensheight=1",
            "-clarkequayheight=1",
            "-dakotaheight=1",
            "-dakotacrescentheight=1",
            "-eunosheight=1",
            "-eunospayaheight=1",
            "-fortcanningheight=1",
            "-fortcanningmuseumheight=1",
            "-fortcanningparkheight=1",
            "-fortcanninghillheight=1",
            "-fortcanningroadheight=1",
            "-fortcanningcrunchheight=1",
            "-fortcanningspringheight=1",
            "-fortcanninggreatworldheight=1",
            "-fortcanningepilogueheight=1",
            "-grandcentralheight=1",
            "-grandcentralepilogueheight=1",
            "-metachainheight=1",
            "-df23height=1",
            "-df24height=1",
            "-jellyfish_regtest=1",
        ]
        self.extra_args = [
            common_args + [f"-df25height={DF25_HEIGHT}"],
            common_args + [f"-df25height={LEGACY_DF25_HEIGHT}", "-spendzeroconfchange=0"],
            common_args + [f"-df25height={EARLY_DF25_HEIGHT}"],
        ]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def _fund_address(self, node, addr, amount_dfi=Decimal("1.0")):
        """Send amount_dfi to addr, mine 1 block, and return (txid, vout, satoshis)."""
        txid = node.sendtoaddress(addr, amount_dfi)
        node.generate(1)
        tx_info = node.getrawtransaction(txid, True)
        for out in tx_info["vout"]:
            addrs = out.get("scriptPubKey", {}).get("addresses", [])
            if addr in addrs:
                return txid, out["n"], int(round(out["value"] * COIN))
        raise AssertionError(f"Output for {addr} not found in {txid}")

    def _craft_python_p2pkh_spend(self, prev_txid, prev_vout, prev_sat, key, hashtype):
        pubkey = key.get_pubkey().get_bytes()
        pubkeyhash = hash160(pubkey)
        prev_script = make_p2pkh_script(pubkeyhash)
        tx = CTransaction()
        tx.nVersion = 2
        tx.vin.append(CTxIn(COutPoint(int(prev_txid, 16), prev_vout), b""))
        tx.vout.append(CTxOut(prev_sat - 10000, prev_script))
        sighash, err = SignatureHash(prev_script, tx, 0, hashtype)
        assert err is None
        sig = key.sign_ecdsa(sighash) + bytes([hashtype])
        tx.vin[0].scriptSig = CScript([sig, pubkey])
        tx.rehash()
        return tx.serialize().hex()

    def _craft_python_p2wpkh_spend(self, prev_txid, prev_vout, prev_sat, key, hashtype):
        pubkey = key.get_pubkey().get_bytes()
        pubkeyhash = hash160(pubkey)
        script_code = make_p2pkh_script(pubkeyhash)
        dest_script = make_p2wpkh_script(pubkeyhash)
        tx = CTransaction()
        tx.nVersion = 2
        tx.vin.append(CTxIn(COutPoint(int(prev_txid, 16), prev_vout), b""))
        tx.vout.append(CTxOut(prev_sat - 10000, dest_script))
        sighash = SegwitVersion1SignatureHash(script_code, tx, 0, hashtype, prev_sat)
        sig = key.sign_ecdsa(sighash) + bytes([hashtype])
        tx.wit.vtxinwit.append(CTxInWitness())
        tx.wit.vtxinwit[0].scriptWitness.stack = [sig, pubkey]
        tx.rehash()
        return tx.serialize().hex()

    def _assert_tx_sighash(self, node, tx_hex, expect_forkid):
        dec = node.decoderawtransaction(tx_hex)
        vin0 = dec["vin"][0]
        asm = vin0.get("scriptSig", {}).get("asm", "")
        witness = vin0.get("txinwitness", [])
        if expect_forkid:
            if asm and "[ALL|FORKID]" in asm:
                return
            if any(w.endswith("41") for w in witness):
                return
            raise AssertionError(f"Expected FORKID sighash (0x41), got vin[0]={vin0}")
        else:
            if asm and "[ALL]" in asm and "FORKID" not in asm:
                return
            if witness and any(w.endswith("01") for w in witness) and not any(w.endswith("41") for w in witness):
                return
            raise AssertionError(f"Expected pre-DF25 SIGHASH_ALL (0x01), got vin[0]={vin0}")

    def _assert_mempool_sighash_rejected(self, node, tx_hex):
        res = node.testmempoolaccept([tx_hex])[0]
        assert_equal(res["allowed"], False)
        assert "Signature hash type missing or not understood" in res["reject-reason"], (
            f"Unexpected reject reason: {res['reject-reason']}"
        )
        assert_raises_rpc_error(
            -26,
            "Signature hash type missing or not understood",
            node.sendrawtransaction,
            tx_hex,
        )

    def _get_first_utxo(self, node, min_amount=Decimal("2.0")):
        for u in node.listunspent(1):
            if u["amount"] >= min_amount and u["spendable"]:
                return u
        raise AssertionError("No suitable confirmed spendable UTXO found")

    def _create_signed_raw_spend(self, node, utxo, sighash_type=None, expect_complete=True, expected_error_substr=None):
        dest = node.getnewaddress("", "legacy")
        amount = (utxo["amount"] - Decimal("0.001")).quantize(Decimal("0.00000001"))
        raw = node.createrawtransaction(
            [{"txid": utxo["txid"], "vout": utxo["vout"]}],
            {dest: amount},
        )
        if sighash_type is None:
            signed = node.signrawtransactionwithwallet(raw)
        else:
            signed = node.signrawtransactionwithwallet(raw, None, sighash_type)
        assert_equal(signed["complete"], expect_complete)
        if not expect_complete:
            assert any(
                "Signature hash type missing or not understood" in e.get("error", "")
                for e in signed.get("errors", [])
            ), f"Expected sighash error in signrawtransactionwithwallet: {signed}"
            if expected_error_substr is not None:
                assert any(
                    expected_error_substr in e.get("error", "")
                    for e in signed.get("errors", [])
                ), f"Expected '{expected_error_substr}' in signrawtransactionwithwallet errors: {signed}"
        return signed["hex"]

    def _setup_dftx_state(self):
        """Set up tokens, DEX pool, oracle, and vaults on node0 and node1 before EARLY_DF25_HEIGHT."""
        node0, node1, node2 = self.nodes

        node0.generate(105)
        self.sync_blocks()

        # Fund node1 with multiple independent confirmed UTXOs (for non-chained legacy UTXO + DfTx)
        # and fund node2 for early-DF25 block construction
        self.node1_addr = node1.getnewaddress("", "legacy")
        self.node2_addr = node2.getnewaddress("", "legacy")
        self.acct1 = node1.getnewaddress("", "legacy")
        self.acct1_dst = node1.getnewaddress("", "legacy")
        node0.sendtoaddress(self.node1_addr, Decimal("100.0"))
        for _ in range(5):
            node0.sendtoaddress(self.acct1, Decimal("5.0"))
        node0.sendtoaddress(self.node2_addr, Decimal("50.0"))
        node0.generate(1)
        self.sync_blocks()

        # Create TOKENA, pool DFI-TOKENA, oracle, collateral token, loan scheme, and vaults
        self.acct0 = node0.getnewaddress("", "legacy")
        self.acct0_dst = node0.getnewaddress("", "legacy")

        node0.createtoken(
            {
                "symbol": "TOKENA",
                "name": "Token A",
                "isDAT": True,
                "mintable": True,
                "tradeable": True,
                "collateralAddress": self.acct0,
            }
        )
        node0.generate(1)

        node0.minttokens("1000@TOKENA")
        node0.utxostoaccount({self.acct0: "300@DFI"})
        node0.generate(1)

        node0.createpoolpair(
            {
                "tokenA": "DFI",
                "tokenB": "TOKENA",
                "commission": 0.002,
                "status": True,
                "ownerAddress": self.acct0,
            }
        )
        node0.generate(1)

        node0.addpoolliquidity({self.acct0: ["50@DFI", "50@TOKENA"]}, self.acct0)
        node0.generate(1)

        # Fund node1's account with TOKENA (from node0) and DFI (via node1 utxostoaccount) for legacy DfTx generation
        node0.accounttoaccount(self.acct0, {self.acct1: "50@TOKENA"})
        node0.generate(1)
        self.sync_blocks()
        node1.utxostoaccount({self.acct1: "50@DFI"})
        node1.generate(1)
        self.sync_blocks()

        # Oracle & vault setup
        oracle_addr = node0.getnewaddress("", "legacy")
        oracle_id = node0.appointoracle(
            oracle_addr, [{"currency": "USD", "token": "DFI"}], 10
        )
        node0.generate(1)
        node0.setoracledata(
            oracle_id, calendar.timegm(time.gmtime()), [{"currency": "USD", "tokenAmount": "10@DFI"}]
        )
        node0.generate(1)

        node0.setcollateraltoken(
            {"token": "DFI", "factor": 1, "fixedIntervalPriceId": "DFI/USD"}
        )
        node0.createloanscheme(150, 5, "LOAN150")
        node0.generate(1)

        self.vault0 = node0.createvault(self.acct0, "LOAN150")
        node0.generate(1)
        self.sync_blocks()

        self.vault1 = node1.createvault(self.acct1, "LOAN150")
        node1.generate(1)
        self.sync_blocks()

        # Prepare Python-controlled P2PKH and P2WPKH keys and pre-fund outputs
        self.py_key_p2pkh = ECKey()
        self.py_key_p2pkh.generate()
        self.py_key_p2wpkh = ECKey()
        self.py_key_p2wpkh.generate()

        py_p2pkh_addr = key_to_p2pkh(self.py_key_p2pkh.get_pubkey().get_bytes())
        py_p2wpkh_addr = key_to_p2wpkh(self.py_key_p2wpkh.get_pubkey().get_bytes())

        self.py_p2pkh_utxo = self._fund_address(node0, py_p2pkh_addr)
        self.py_p2wpkh_utxo = self._fund_address(node0, py_p2wpkh_addr)
        self.sync_blocks()

    def test_pre_df25(self):
        self.log.info("Phase 1: Testing pre-DF25 behavior (< DF25Height - 1)")
        node0, node1, node2 = self.nodes

        # Verify standard pre-DF25 UTXO and DfTx sign with SIGHASH_ALL (no FORKID) and mine cleanly
        pre_utxo_txid = node0.sendtoaddress(node0.getnewaddress("", "legacy"), Decimal("1.0"))
        self._assert_tx_sighash(node0, node0.getrawtransaction(pre_utxo_txid), expect_forkid=False)

        pre_dftx_txid = node0.accounttoaccount(self.acct0, {self.acct0_dst: "1@TOKENA"})
        node0.generate(1)
        assert_equal(node0.gettransaction(pre_utxo_txid)["confirmations"], 1)
        assert_equal(node0.gettransaction(pre_dftx_txid)["confirmations"], 1)

        # Advance to EARLY_DF25_HEIGHT - 1 (119) so node2's nextHeight == EARLY_DF25_HEIGHT
        cur_height = node0.getblockcount()
        assert cur_height < EARLY_DF25_HEIGHT - 1, f"Setup exceeded height {EARLY_DF25_HEIGHT - 1}: {cur_height}"
        node0.generate(EARLY_DF25_HEIGHT - 1 - cur_height)
        self.sync_blocks()
        assert_equal(node0.getblockcount(), EARLY_DF25_HEIGHT - 1)

        # Pre-DF25 mempool rejection of SIGHASH_FORKID (RPC-signed)
        utxo = self._get_first_utxo(node0)
        forkid_rpc_hex = self._create_signed_raw_spend(
            node0, utxo, "ALL|FORKID", expect_complete=False
        )
        self._assert_mempool_sighash_rejected(node0, forkid_rpc_hex)

        # Pre-DF25 mempool rejection of SIGHASH_FORKID (Python-crafted P2PKH & P2WPKH)
        forkid_py_p2pkh = self._craft_python_p2pkh_spend(
            *self.py_p2pkh_utxo, self.py_key_p2pkh, SIGHASH_ALL | SIGHASH_FORKID
        )
        self._assert_mempool_sighash_rejected(node0, forkid_py_p2pkh)

        forkid_py_p2wpkh = self._craft_python_p2wpkh_spend(
            *self.py_p2wpkh_utxo, self.py_key_p2wpkh, SIGHASH_ALL | SIGHASH_FORKID
        )
        self._assert_mempool_sighash_rejected(node0, forkid_py_p2wpkh)

        # Pre-DF25 block-level rejection via submitblock using early-DF25 node2
        disconnect_nodes(node2, 0)
        disconnect_nodes(node0, 2)
        disconnect_nodes(node2, 1)
        disconnect_nodes(node1, 2)

        # On node2, tip == 119 and DF25Height == 120, so nextHeight == 120 -> signs with FORKID
        node2_txid = node2.sendtoaddress(node2.getnewaddress("", "legacy"), Decimal("1.0"))
        self._assert_tx_sighash(node2, node2.getrawtransaction(node2_txid), expect_forkid=True)
        early_block_hash = node2.generate(1)[0]
        early_block_hex = node2.getblock(early_block_hash, 0)

        # Submit node2's FORKID block to node0 (tip == 119, DF25Height == 160) -> must reject
        submit_res = node0.submitblock(early_block_hex)
        assert submit_res is not None, "Pre-DF25 node0 unexpectedly accepted FORKID block"
        assert_equal(node0.getblockcount(), EARLY_DF25_HEIGHT - 1)

        # Stop node2; no longer needed
        self.stop_node(2)

    def test_boundary_and_mempool_eviction(self):
        self.log.info("Phase 2: Testing mempool eviction across DF25Height and boundary (DF25Height - 1) signing")
        node0, node1 = self.nodes[0], self.nodes[1]

        # Advance node0 & node1 to DF25_HEIGHT - 2 (158)
        cur_height = node0.getblockcount()
        node0.generate(DF25_HEIGHT - 2 - cur_height)
        self.sync_blocks(self.nodes[0:2])
        assert_equal(node0.getblockcount(), DF25_HEIGHT - 2)
        assert_equal(node1.getblockcount(), DF25_HEIGHT - 2)

        # Disconnect node1 so it can mine block DF25_HEIGHT - 1 without node0's mempool txs
        disconnect_nodes(node0, 1)
        disconnect_nodes(node1, 0)

        # At tip == DF25_HEIGHT - 2 (nextHeight == DF25_HEIGHT - 1 < DF25_HEIGHT):
        # submit pre-DF25 UTXO and DfTx into node0's mempool
        evict_utxo_txid = node0.sendtoaddress(node0.getnewaddress("", "legacy"), Decimal("1.0"))
        evict_dftx_txid = node0.accounttoaccount(self.acct0, {self.acct0_dst: "1@TOKENA"})
        mp_before = set(node0.getrawmempool())
        assert evict_utxo_txid in mp_before
        assert evict_dftx_txid in mp_before

        # Mine empty block DF25_HEIGHT - 1 on disconnected node1 and submit it to node0.
        # Connecting block DF25_HEIGHT - 1 advances prospectiveHeight to DF25_HEIGHT,
        # triggering MempoolRulesChangedBetween() and evicting pre-DF25 txs from mempool.
        b_boundary_hash = node1.generate(1)[0]
        b_boundary_hex = node1.getblock(b_boundary_hash, 0)
        assert_equal(node0.submitblock(b_boundary_hex), None)
        assert_equal(node0.getblockcount(), DF25_HEIGHT - 1)

        b_boundary_txs = set(node0.getblock(b_boundary_hash)["tx"])
        assert evict_utxo_txid not in b_boundary_txs
        assert evict_dftx_txid not in b_boundary_txs

        mp_after = set(node0.getrawmempool())
        assert evict_utxo_txid not in mp_after, "Pre-DF25 UTXO tx was not evicted from mempool at DF25 boundary"
        assert evict_dftx_txid not in mp_after, "Pre-DF25 DfTx was not evicted from mempool at DF25 boundary"

        # Before mining block DF25_HEIGHT on node0, test block-level replay rejection at height DF25_HEIGHT
        # using legacy node1 (still at tip == DF25_HEIGHT - 1, -df25height=999999).
        self.legacy_utxo_txid = node1.sendtoaddress(node1.getnewaddress("", "legacy"), Decimal("1.0"))
        self.legacy_utxo_hex = node1.getrawtransaction(self.legacy_utxo_txid)
        self.legacy_a2a_txid = node1.accounttoaccount(self.acct1, {self.acct1_dst: "1@TOKENA"})
        self.legacy_a2a_hex = node1.getrawtransaction(self.legacy_a2a_txid)
        self.legacy_swap_txid = node1.poolswap(
            {
                "from": self.acct1,
                "tokenFrom": "DFI",
                "amountFrom": 1,
                "to": self.acct1_dst,
                "tokenTo": "TOKENA",
            }
        )
        self.legacy_swap_hex = node1.getrawtransaction(self.legacy_swap_txid)
        self.legacy_vault_txid = node1.deposittovault(self.vault1, self.acct1, "1@DFI")
        self.legacy_vault_hex = node1.getrawtransaction(self.legacy_vault_txid)

        legacy_block_hash = node1.generate(1)[0]
        legacy_block_hex = node1.getblock(legacy_block_hash, 0)
        assert_equal(node1.getblockcount(), DF25_HEIGHT)

        # Submit legacy block at height DF25_HEIGHT to node0 -> must be rejected at consensus level
        res = node0.submitblock(legacy_block_hex)
        assert res is not None, "Post-DF25 node0 unexpectedly accepted legacy block at DF25Height"
        assert_equal(node0.getblockcount(), DF25_HEIGHT - 1)

        # Boundary (tip == DF25Height - 1, nextHeight == DF25Height) signing on node0:
        # 1) Wallet sendtoaddress
        bnd_wallet_txid = node0.sendtoaddress(node0.getnewaddress("", "legacy"), Decimal("1.0"))
        self._assert_tx_sighash(node0, node0.getrawtransaction(bnd_wallet_txid), expect_forkid=True)

        # 2) signrawtransactionwithwallet (default sighash)
        utxo = self._get_first_utxo(node0)
        bnd_raw_hex = self._create_signed_raw_spend(node0, utxo)
        self._assert_tx_sighash(node0, bnd_raw_hex, expect_forkid=True)
        assert_equal(node0.testmempoolaccept([bnd_raw_hex])[0]["allowed"], True)
        bnd_raw_txid = node0.sendrawtransaction(bnd_raw_hex)

        # 3) PSBT (walletcreatefundedpsbt -> walletprocesspsbt -> finalizepsbt -> sendrawtransaction)
        psbt_created = node0.walletcreatefundedpsbt(
            [], [{node0.getnewaddress("", "bech32"): Decimal("1.0")}]
        )["psbt"]
        psbt_processed = node0.walletprocesspsbt(psbt_created)
        assert_equal(psbt_processed["complete"], True)
        psbt_final = node0.finalizepsbt(psbt_processed["psbt"])
        assert_equal(psbt_final["complete"], True)
        bnd_psbt_txid = node0.sendrawtransaction(psbt_final["hex"])

        # Mine block DF25_HEIGHT and confirm all three boundary transactions
        df25_block_hash = node0.generate(1)[0]
        assert_equal(node0.getblockcount(), DF25_HEIGHT)
        df25_txs = set(node0.getblock(df25_block_hash)["tx"])
        assert bnd_wallet_txid in df25_txs
        assert bnd_raw_txid in df25_txs
        assert bnd_psbt_txid in df25_txs

    def test_post_df25_replay_rejection(self):
        self.log.info("Phase 3a: Testing post-DF25 replay rejection (UTXO 6 sighash types + DfTx)")
        node0 = self.nodes[0]

        # Reject all 6 legacy sighash variants on UTXO spends
        utxo = self._get_first_utxo(node0)
        for sighash_type in LEGACY_SIGHASH_TYPES:
            legacy_hex = self._create_signed_raw_spend(
                node0, utxo, sighash_type, expect_complete=False, expected_error_substr="ALL|FORKID"
            )
            self._assert_mempool_sighash_rejected(node0, legacy_hex)

        # Verify signrawtransactionwithkey also surfaces actionable FORKID guidance post-DF25
        dest = node0.getnewaddress("", "legacy")
        amount = (utxo["amount"] - Decimal("0.001")).quantize(Decimal("0.00000001"))
        raw_withkey = node0.createrawtransaction(
            [{"txid": utxo["txid"], "vout": utxo["vout"]}],
            {dest: amount},
        )
        privkey = node0.dumpprivkey(utxo["address"])
        prevtxs = [{
            "txid": utxo["txid"],
            "vout": utxo["vout"],
            "scriptPubKey": utxo["scriptPubKey"],
            "amount": utxo["amount"],
        }]
        signed_withkey = node0.signrawtransactionwithkey(raw_withkey, [privkey], prevtxs, "ALL")
        assert_equal(signed_withkey["complete"], False)
        assert any(
            "Signature hash type missing or not understood" in e.get("error", "")
            and "FORKID" in e.get("error", "")
            and "ALL|FORKID" in e.get("error", "")
            for e in signed_withkey.get("errors", [])
        ), f"Expected actionable FORKID error in signrawtransactionwithkey: {signed_withkey}"

        # Reject Python-crafted legacy P2PKH and P2WPKH spends
        legacy_py_p2pkh = self._craft_python_p2pkh_spend(
            *self.py_p2pkh_utxo, self.py_key_p2pkh, SIGHASH_ALL
        )
        self._assert_mempool_sighash_rejected(node0, legacy_py_p2pkh)

        legacy_py_p2wpkh = self._craft_python_p2wpkh_spend(
            *self.py_p2wpkh_utxo, self.py_key_p2wpkh, SIGHASH_ALL
        )
        self._assert_mempool_sighash_rejected(node0, legacy_py_p2wpkh)

        # Reject replayed legacy UTXO and DfTx (accounttoaccount, poolswap, deposittovault) from node1
        for label, tx_hex in [
            ("legacy UTXO", self.legacy_utxo_hex),
            ("legacy accounttoaccount", self.legacy_a2a_hex),
            ("legacy poolswap", self.legacy_swap_hex),
            ("legacy deposittovault", self.legacy_vault_hex),
        ]:
            self.log.info(f"  Verifying mempool replay rejection for {label}")
            self._assert_mempool_sighash_rejected(node0, tx_hex)

    def test_post_df25_valid_spends(self):
        self.log.info("Phase 3b: Testing valid post-DF25 spends across script types, sighash types, DfTx, and PSBT")
        node0 = self.nodes[0]

        # 1) P2PKH, P2SH-P2WPKH, P2WPKH, P2SH Multisig, P2WSH Multisig
        addr_p2pkh = node0.getnewaddress("", "legacy")
        addr_p2sh_segwit = node0.getnewaddress("", "p2sh-segwit")
        addr_p2wpkh = node0.getnewaddress("", "bech32")

        k1 = node0.getaddressinfo(node0.getnewaddress("", "legacy"))["pubkey"]
        k2 = node0.getaddressinfo(node0.getnewaddress("", "legacy"))["pubkey"]
        addr_p2sh_ms = node0.addmultisigaddress(2, [k1, k2], "", "legacy")["address"]
        addr_p2wsh_ms = node0.addmultisigaddress(2, [k1, k2], "", "bech32")["address"]

        script_addrs = [
            ("P2PKH", addr_p2pkh, True),
            ("P2SH-P2WPKH", addr_p2sh_segwit, False),
            ("P2WPKH", addr_p2wpkh, False),
            ("P2SH-Multisig", addr_p2sh_ms, True),
            ("P2WSH-Multisig", addr_p2wsh_ms, False),
        ]
        funded_utxos = {}
        for name, addr, _ in script_addrs:
            txid = node0.sendtoaddress(addr, Decimal("2.0"))
            funded_utxos[name] = (txid, addr)
        node0.generate(1)

        unspent = node0.listunspent(1)
        for name, addr, check_asm in script_addrs:
            txid, _ = funded_utxos[name]
            matches = [u for u in unspent if u["txid"] == txid and u["address"] == addr]
            assert len(matches) == 1, f"Funded UTXO not found for {name}"
            signed_hex = self._create_signed_raw_spend(node0, matches[0])
            dec = node0.decoderawtransaction(signed_hex)
            if check_asm:
                assert "[ALL|FORKID]" in dec["vin"][0]["scriptSig"]["asm"], (
                    f"{name} expected [ALL|FORKID] in scriptSig: {dec['vin'][0]}"
                )
            else:
                witness = dec["vin"][0]["txinwitness"]
                # Witness signature ends with sighash byte 0x41 (SIGHASH_ALL | SIGHASH_FORKID)
                assert any(w.endswith("41") for w in witness), (
                    f"{name} expected 0x41 sighash byte in witness: {witness}"
                )
            spend_txid = node0.sendrawtransaction(signed_hex)
            node0.generate(1)
            assert_equal(node0.gettransaction(spend_txid)["confirmations"], 1)

        # 2) All 6 *|FORKID* sighash variants via RPC
        for sighash_type in FORKID_SIGHASH_TYPES:
            utxo = self._get_first_utxo(node0)
            signed_hex = self._create_signed_raw_spend(node0, utxo, sighash_type)
            txid = node0.sendrawtransaction(signed_hex)
            node0.generate(1)
            assert_equal(node0.gettransaction(txid)["confirmations"], 1)

        # 3) Python-crafted FORKID spends (P2PKH via SignatureHash & P2WPKH via SegwitVersion1SignatureHash)
        py_p2pkh_hex = self._craft_python_p2pkh_spend(
            *self.py_p2pkh_utxo,
            self.py_key_p2pkh,
            SIGHASH_ALL | SIGHASH_FORKID,
        )
        py_p2pkh_txid = node0.sendrawtransaction(py_p2pkh_hex)
        py_p2wpkh_hex = self._craft_python_p2wpkh_spend(
            *self.py_p2wpkh_utxo,
            self.py_key_p2wpkh,
            SIGHASH_SINGLE | SIGHASH_FORKID | SIGHASH_ANYONECANPAY,
        )
        py_p2wpkh_txid = node0.sendrawtransaction(py_p2wpkh_hex)
        node0.generate(1)
        assert_equal(node0.getrawtransaction(py_p2pkh_txid, True)["confirmations"], 1)
        assert_equal(node0.getrawtransaction(py_p2wpkh_txid, True)["confirmations"], 1)

        # 4) Post-DF25 DfTx (accounttoaccount, poolswap, deposittovault)
        dftx_a2a = node0.accounttoaccount(self.acct0, {self.acct0_dst: "1@TOKENA"})
        dftx_swap = node0.poolswap(
            {
                "from": self.acct0,
                "tokenFrom": "DFI",
                "amountFrom": 1,
                "to": self.acct0_dst,
                "tokenTo": "TOKENA",
            }
        )
        dftx_vault = node0.deposittovault(self.vault0, self.acct0, "1@DFI")
        node0.generate(1)
        for txid in (dftx_a2a, dftx_swap, dftx_vault):
            assert_equal(node0.gettransaction(txid)["confirmations"], 1)

        # 5) Post-DF25 PSBT end-to-end
        psbt = node0.walletcreatefundedpsbt(
            [], [{node0.getnewaddress("", "p2sh-segwit"): Decimal("1.0")}]
        )["psbt"]
        processed = node0.walletprocesspsbt(psbt)
        assert_equal(processed["complete"], True)
        finalized = node0.finalizepsbt(processed["psbt"])
        assert_equal(finalized["complete"], True)
        psbt_txid = node0.sendrawtransaction(finalized["hex"])
        node0.generate(1)
        assert_equal(node0.gettransaction(psbt_txid)["confirmations"], 1)

    def test_reorg_rollback(self):
        self.log.info("Phase 4: Testing reorg rollback below DF25Height and restoration")
        node0 = self.nodes[0]

        pre_reorg_height = node0.getblockcount()
        assert_greater_than_or_equal(pre_reorg_height, DF25_HEIGHT + 5)

        block_df25_minus_1 = node0.getblockhash(DF25_HEIGHT - 1)
        node0.invalidateblock(block_df25_minus_1)
        assert_equal(node0.getblockcount(), DF25_HEIGHT - 2)

        # Below DF25Height again (nextHeight == DF25Height - 1 < DF25Height):
        # FORKID must be rejected again, and legacy SIGHASH_ALL must be accepted and mine cleanly.
        utxo = self._get_first_utxo(node0)
        forkid_hex = self._create_signed_raw_spend(
            node0, utxo, "ALL|FORKID", expect_complete=False
        )
        self._assert_mempool_sighash_rejected(node0, forkid_hex)

        legacy_hex = self._create_signed_raw_spend(node0, utxo, "ALL")
        legacy_txid = node0.sendrawtransaction(legacy_hex)
        node0.generate(1)
        assert_equal(node0.getblockcount(), DF25_HEIGHT - 1)
        assert_equal(node0.gettransaction(legacy_txid)["confirmations"], 1)

        # Reconsider invalidated post-DF25 chain (which is longer) and verify restoration
        node0.reconsiderblock(block_df25_minus_1)
        assert_equal(node0.getblockcount(), pre_reorg_height)

        # Post-DF25 FORKID spend works again cleanly
        restored_txid = node0.sendtoaddress(node0.getnewaddress("", "legacy"), Decimal("1.0"))
        self._assert_tx_sighash(node0, node0.getrawtransaction(restored_txid), expect_forkid=True)
        node0.generate(1)
        assert_equal(node0.gettransaction(restored_txid)["confirmations"], 1)

    def run_test(self):
        self._setup_dftx_state()
        self.test_pre_df25()
        self.test_boundary_and_mempool_eviction()
        self.test_post_df25_replay_rejection()
        self.test_post_df25_valid_spends()
        self.test_reorg_rollback()


if __name__ == "__main__":
    DvmReplayProtectionDF25Test().main()
