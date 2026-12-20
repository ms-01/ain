#!/usr/bin/env python3
# Copyright (c) 2015-2018 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file LICENSE or http://www.opensource.org/licenses/mit-license.php.
"""Test multiple RPC users."""

from test_framework.test_framework import DefiTestFramework
from test_framework.util import (
    assert_equal,
    get_datadir_path,
    str_to_b64str,
)

import os
import http.client
import urllib.parse
import subprocess
from random import SystemRandom
import string
import configparser
import sys


def call_with_auth(node, user, password):
    url = urllib.parse.urlparse(node.url)
    headers = {
        "Authorization": "Basic " + str_to_b64str("{}:{}".format(user, password))
    }

    conn = http.client.HTTPConnection(url.hostname, url.port)
    conn.connect()
    conn.request("POST", "/", '{"method": "getbestblockhash"}', headers)
    resp = conn.getresponse()
    conn.close()
    return resp


class HTTPBasicsTest(DefiTestFramework):
    def set_test_params(self):
        self.num_nodes = 2

    def setup_chain(self):
        super().setup_chain()
        # Append rpcauth to defi.conf before initialization
        self.rtpassword = "cA773lm788buwYe4g4WT+05pKyNruVKjQ25x3n0DQcM="
        rpcauth = "rpcauth=rt:93648e835a54c573682c2eb19f882535$7681e9c5b74bdd85e78166031d2058e1069b3ed7ed967c93fc63abba06f31144"

        self.rpcuser = "rpcuser💻"
        self.rpcpassword = "rpcpassword🔑"

        config = configparser.ConfigParser()
        config.read_file(open(self.options.configfile))
        gen_rpcauth = config["environment"]["RPCAUTH"]

        # Generate RPCAUTH with specified password
        self.rt2password = "8/F3uMDw4KSEbw96U3CA1C4X05dkHDN2BPFjTgZW4KI="
        p = subprocess.Popen(
            [sys.executable, gen_rpcauth, "rt2", self.rt2password],
            stdout=subprocess.PIPE,
            universal_newlines=True,
        )
        lines = p.stdout.read().splitlines()
        rpcauth2 = lines[1]

        # Generate RPCAUTH without specifying password
        self.user = "".join(
            SystemRandom().choice(string.ascii_letters + string.digits)
            for _ in range(10)
        )
        p = subprocess.Popen(
            [sys.executable, gen_rpcauth, self.user],
            stdout=subprocess.PIPE,
            universal_newlines=True,
        )
        lines = p.stdout.read().splitlines()
        rpcauth3 = lines[1]
        self.password = lines[3]

        with open(
            os.path.join(get_datadir_path(self.options.tmpdir, 0), "defi.conf"),
            "a",
            encoding="utf8",
        ) as f:
            f.write(rpcauth + "\n")
            f.write(rpcauth2 + "\n")
            f.write(rpcauth3 + "\n")
        with open(
            os.path.join(get_datadir_path(self.options.tmpdir, 1), "defi.conf"),
            "a",
            encoding="utf8",
        ) as f:
            f.write("rpcuser={}\n".format(self.rpcuser))
            f.write("rpcpassword={}\n".format(self.rpcpassword))

    def test_auth(self, node, user, password):
        self.log.info("Correct...")
        assert_equal(200, call_with_auth(node, user, password).status)

        self.log.info("Wrong...")
        assert_equal(401, call_with_auth(node, user, password + "wrong").status)

        self.log.info("Wrong...")
        assert_equal(401, call_with_auth(node, user + "wrong", password).status)

        self.log.info("Wrong...")
        assert_equal(
            401, call_with_auth(node, user + "wrong", password + "wrong").status
        )

    def run_test(self):
        ##################################################
        # Check correctness of the rpcauth config option #
        ##################################################
        url = urllib.parse.urlparse(self.nodes[0].url)

        self.test_auth(self.nodes[0], url.username, url.password)
        self.test_auth(self.nodes[0], "rt", self.rtpassword)
        self.test_auth(self.nodes[0], "rt2", self.rt2password)
        self.test_auth(self.nodes[0], self.user, self.password)

        ###############################################################
        # Check correctness of the rpcuser/rpcpassword config options #
        ###############################################################
        url = urllib.parse.urlparse(self.nodes[1].url)

        self.test_auth(self.nodes[1], self.rpcuser, self.rpcpassword)

        ######################################################################
        # Check that malformed / legacy plaintext -rpcauth warns and ignores #
        ######################################################################
        self.log.info(
            "Check that malformed and legacy plaintext -rpcauth warn without aborting startup"
        )
        self.stop_node(1)
        legacy_user = "legacyuser"
        legacy_pass = "supersecretpw"
        debug_log_path = os.path.join(self.nodes[1].datadir, self.chain, "debug.log")
        log_offset = os.path.getsize(debug_log_path)

        self.start_node(
            1,
            extra_args=[
                "-rpcauth=foo",
                "-rpcauth={}:{}".format(legacy_user, legacy_pass),
            ],
        )
        # Ignored legacy plaintext entry must not authenticate
        assert_equal(401, call_with_auth(self.nodes[1], legacy_user, legacy_pass).status)
        # Existing rpcuser/rpcpassword must still authenticate
        assert_equal(200, call_with_auth(self.nodes[1], self.rpcuser, self.rpcpassword).status)
        self.stop_node(1)

        with open(debug_log_path, "r", encoding="utf8") as f:
            f.seek(log_offset)
            new_log = f.read()
        assert "Invalid -rpcauth argument" in new_log, (
            "Expected warning for invalid -rpcauth argument in debug.log"
        )
        assert legacy_pass not in new_log, (
            "Legacy plaintext rpcauth password leaked into debug.log"
        )

        self.log.info("Check that an empty -rpcauth is still accepted")
        self.start_node(1, extra_args=["-rpcauth="])
        self.stop_node(1)


if __name__ == "__main__":
    HTTPBasicsTest().main()
