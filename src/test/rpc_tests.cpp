// Copyright (c) 2012-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <rpc/blockchain.h>
#include <rpc/client.h>
#include <rpc/rawtransaction_util.h>
#include <rpc/request.h>
#include <rpc/resultcache.h>
#include <rpc/server.h>
#include <rpc/util.h>

#include <consensus/params.h>
#include <core_io.h>
#include <dfi/accounts.h>
#include <dfi/mn_rpc.h>
#include <init.h>
#include <interfaces/chain.h>
#include <key.h>
#include <key_io.h>
#include <primitives/transaction.h>
#include <undo.h>
#include <util/rbf.h>
#include <script/interpreter.h>
#include <script/signingprovider.h>
#include <test/setup_common.h>
#include <tinyformat.h>
#include <util/time.h>
#include <validation.h>
#ifdef ENABLE_WALLET
#include <wallet/wallet.h>
#endif

#include <limits>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/test/unit_test.hpp>

#include <univalue.h>

namespace {

struct ScopedRpcInterfaces {
    InitInterfaces interfaces;
    InitInterfaces* prev;
    ScopedRpcInterfaces() : prev(g_rpc_interfaces) {
        interfaces.chain = interfaces::MakeChain();
        g_rpc_interfaces = &interfaces;
    }
    ~ScopedRpcInterfaces() {
        g_rpc_interfaces = prev;
    }
};

#ifdef ENABLE_WALLET
struct ScopedMockWallet {
    std::shared_ptr<CWallet> wallet;
    explicit ScopedMockWallet(interfaces::Chain* chain)
        : wallet(std::make_shared<CWallet>(chain, WalletLocation(), WalletDatabase::CreateMock()))
    {
        bool fFirstRun = true;
        wallet->LoadWallet(fFirstRun);
        AddWallet(wallet);
    }
    ~ScopedMockWallet() {
        RemoveWallet(wallet);
        wallet->NotifyUnload();
    }
};
#endif

UniValue CallRPCRaw(const std::string& method, const UniValue& params = UniValue(UniValue::VARR), bool fHelp = false)
{
    JSONRPCRequest request;
    request.strMethod = method;
    request.params = params;
    request.fHelp = fHelp;
    if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
    return tableRPC.execute(request);
}

void CheckRPCThrowsCode(const std::string& method, const UniValue& params, int expectedCode)
{
    try {
        CallRPCRaw(method, params);
        BOOST_ERROR("Expected JSONRPCError for method " + method);
    } catch (const UniValue& err) {
        BOOST_CHECK(err.isObject());
        BOOST_CHECK_EQUAL(err["code"].getInt<int>(), expectedCode);
    }
}

void CheckRPCThrowsAny(const std::string& method, const UniValue& params = UniValue(UniValue::VARR))
{
    bool threw = false;
    try {
        CallRPCRaw(method, params);
    } catch (const UniValue&) {
        threw = true;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    BOOST_CHECK_MESSAGE(threw, "Expected RPC exception for method " + method);
}

UniValue MakeParams(std::initializer_list<UniValue> items)
{
    UniValue arr(UniValue::VARR);
    for (const auto& item : items) {
        arr.push_back(item);
    }
    return arr;
}

} // namespace

UniValue CallRPC(std::string args)
{
    std::vector<std::string> vArgs;
    boost::split(vArgs, args, boost::is_any_of(" \t"));
    std::string strMethod = vArgs[0];
    vArgs.erase(vArgs.begin());
    JSONRPCRequest request;
    request.strMethod = strMethod;
    request.params = RPCConvertValues(strMethod, vArgs);
    request.fHelp = false;
    if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
    try {
        UniValue result = tableRPC.execute(request);
        return result;
    }
    catch (const UniValue& objError) {
        throw std::runtime_error(objError.find_value("message").get_str());
    }
}


BOOST_FIXTURE_TEST_SUITE(rpc_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(rpc_rawparams)
{
    InitInterfaces interfaces;
    interfaces.chain = interfaces::MakeChain();
    g_rpc_interfaces = &interfaces;

    // Test raw transaction API argument handling
    UniValue r;

    BOOST_CHECK_THROW(CallRPC("getrawtransaction"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("getrawtransaction not_hex"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("getrawtransaction a3b807410df0b60fcb9736768df5823938b2f838694939ba45f3c0a1bff150ed not_int"), std::runtime_error);

    BOOST_CHECK_THROW(CallRPC("createrawtransaction"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("createrawtransaction null null"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("createrawtransaction not_array"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("createrawtransaction {} {}"), std::runtime_error);
    BOOST_CHECK_NO_THROW(CallRPC("createrawtransaction [] {}"));
    BOOST_CHECK_THROW(CallRPC("createrawtransaction [] {} extra"), std::runtime_error);

    BOOST_CHECK_THROW(CallRPC("decoderawtransaction"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("decoderawtransaction null"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("decoderawtransaction DEADBEEF"), std::runtime_error);
    std::string rawtx = "0100000001a15d57094aa7a21a28cb20b59aab8fc7d1149a3bdbcddba9c622e4f5f6a99ece010000006c493046022100f93bb0e7d8db7bd46e40132d1f8242026e045f03a0efe71bbb8e3f475e970d790221009337cd7f1f929f00cc6ff01f03729b069a7c21b59b1736ddfee5db5946c5da8c0121033b9b137ee87d5a812d6f506efdd37f0affa7ffc310711c06c7f3e097c9447c52ffffffff0100e1f505000000001976a9140389035a9225b3839e2bbf32d826a1e222031fd888ac00000000";
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("decoderawtransaction ")+rawtx));
    BOOST_CHECK_EQUAL(r.get_obj().find_value("size").getInt<int>(), 193);
    BOOST_CHECK_EQUAL(r.get_obj().find_value("version").getInt<int>(), 1);
    BOOST_CHECK_EQUAL(r.get_obj().find_value("locktime").getInt<int>(), 0);
    BOOST_CHECK_THROW(CallRPC(std::string("decoderawtransaction ")+rawtx+" extra"), std::runtime_error);
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("decoderawtransaction ")+rawtx+" false"));
    BOOST_CHECK_THROW(r = CallRPC(std::string("decoderawtransaction ")+rawtx+" false extra"), std::runtime_error);

    // Only check failure cases for sendrawtransaction, there's no network to send to...
    BOOST_CHECK_THROW(CallRPC("sendrawtransaction"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("sendrawtransaction null"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("sendrawtransaction DEADBEEF"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC(std::string("sendrawtransaction ")+rawtx+" extra"), std::runtime_error);

    // decodecustomtx
    BOOST_CHECK_THROW(CallRPC("decodecustomtx"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("decodecustomtx null"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("decodecustomtx DEADBEEF"), std::runtime_error);
    std::string txHexString = "02000000000102451e06ae0c9849f7e225cc5c955c40ac227e85e237f739c5b47edeae3cebed5f01000000171600142fb061e87e925d30269f47403567003470b52e90ffffffff451e06ae0c9849f7e225cc5c955c40ac227e85e237f739c5b47edeae3cebed5f020000001716001474a10535114fc2557fd1ed797763e51830e648c6ffffffff030000000000000000526a4c4f446654787317a914424695dc36783457935a11e35c3effab7bf8a838870000c2eb0b0000000017a914424695dc36783457935a11e35c3effab7bf8a8388701a933ddec00000000000000000000000020cbab2f0000000017a9140f86611d6aa52b91642e6e4f214a67370673a29087400d03000000000017a914424695dc36783457935a11e35c3effab7bf8a8388702473044022041b75640d5f2eaa68343499642365a1b60b78ed09fdc8e00daf6d3641374508e022028d6ebf96314f3faefc80a504ab2f62d973053d5c75957f4ee0c16e39d39d6fb0121025e2d64209d4152a105f54cf692b501a0f977902d865a9890181fa4f7e74da86e02483045022100d672be7e857101ef4e98e66e2005965e4e58fe769dc541e595efb355f8a4f8cf022027ac5214b5d78cc1a177b087c57699b89a8e83183f23fb457df19d18cce3b9700121023756485f970b02af74180fe132d3551b454578ce305c0d6d511ceb73f7d145e800000000";
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("decodecustomtx ")+txHexString));
    // r should be {"txid":"cc0f352bc55c835892b22c670ead2a9082247e18ba3c258c6b4dc8f37cade693","type":"PoolSwap","valid":true,"results":{"fromAddress":"dKTimnyUteWgQCGaFe2m49MzYuU7sSVv2N","fromToken":"0","fromAmount":2.00000000,"toAddress":"dKTimnyUteWgQCGaFe2m49MzYuU7sSVv2N","toToken":"1","maxPrice": 1200000000.00000000}}
    //Check for the details
    BOOST_CHECK_EQUAL(r.get_obj().find_value("txid").get_str(), "cc0f352bc55c835892b22c670ead2a9082247e18ba3c258c6b4dc8f37cade693");
    BOOST_CHECK_EQUAL(r.get_obj().find_value("type").get_str(), "PoolSwap");
    BOOST_CHECK_EQUAL(r.get_obj().find_value("valid").get_bool(), true);
    UniValue resultsObj;
    BOOST_CHECK_NO_THROW(resultsObj = r.get_obj().find_value("results").get_obj());
    BOOST_CHECK_EQUAL(resultsObj.find_value("fromAddress").get_str(), "dKTimnyUteWgQCGaFe2m49MzYuU7sSVv2N");
    BOOST_CHECK_EQUAL(resultsObj.find_value("fromToken").get_str(), "0");
    BOOST_CHECK_EQUAL(resultsObj.find_value("fromAmount").get_real(), 2.0);
    BOOST_CHECK_EQUAL(resultsObj.find_value("toAddress").get_str(), "dKTimnyUteWgQCGaFe2m49MzYuU7sSVv2N");
    BOOST_CHECK_EQUAL(resultsObj.find_value("toToken").get_str(), "1");
    // After https://github.com/DeFiCh/ain/commit/307574033894dd4c889c0b39e7ac5f3833182145, 
    // max value is now capped at PoolPrice::getMaxValid()
    BOOST_CHECK_EQUAL(resultsObj.find_value("maxPrice").get_real(), 1200000000.00000000);

    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("decodecustomtx ")+txHexString + " true"));
    BOOST_CHECK_THROW(CallRPC(std::string("decodecustomtx ")+txHexString+" extra"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC(std::string("decodecustomtx ")+txHexString+" true extra"), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(rpc_togglenetwork)
{
    UniValue r;

    r = CallRPC("getnetworkinfo");
    bool netState = r.get_obj().find_value("networkactive").get_bool();
    BOOST_CHECK_EQUAL(netState, true);

    BOOST_CHECK_NO_THROW(CallRPC("setnetworkactive false"));
    r = CallRPC("getnetworkinfo");
    int numConnection = r.get_obj().find_value("connections").getInt<int>();
    BOOST_CHECK_EQUAL(numConnection, 0);

    netState = r.get_obj().find_value("networkactive").get_bool();
    BOOST_CHECK_EQUAL(netState, false);

    BOOST_CHECK_NO_THROW(CallRPC("setnetworkactive true"));
    r = CallRPC("getnetworkinfo");
    netState = r.get_obj().find_value("networkactive").get_bool();
    BOOST_CHECK_EQUAL(netState, true);
}

BOOST_AUTO_TEST_CASE(rpc_rawsign)
{
    /// @todo temporary off.. need to recreate binaries
//    UniValue r;
//    // input is a 1-of-2 multisig (so is output):
//    std::string prevout =
//      "[{\"txid\":\"b4cc287e58f87cdae59417329f710f3ecd75a4ee1d2872b7248f50977c8493f3\","
//      "\"vout\":1,\"scriptPubKey\":\"a914b10c9df5f7edf436c697f02f1efdba4cf399615187\","
//      "\"redeemScript\":\"512103debedc17b3df2badbcdd86d5feb4562b86fe182e5998abd8bcd4f122c6155b1b21027e940bb73ab8732bfdf7f9216ecefca5b94d6df834e77e108f68e66f126044c052ae\"}]";
//    r = CallRPC(std::string("createrawtransaction ")+prevout+" "+
//      "{\"3HqAe9LtNBjnsfM4CyYaWTnvCaUYT7v4oZ\":11}");
//    std::string notsigned = r.get_str();
//    std::string privkey1 = "\"KzsXybp9jX64P5ekX1KUxRQ79Jht9uzW7LorgwE65i5rWACL6LQe\"";
//    std::string privkey2 = "\"Kyhdf5LuKTRx4ge69ybABsiUAWjVRK4XGxAKk2FQLp2HjGMy87Z4\"";
//    InitInterfaces interfaces;
//    interfaces.chain = interfaces::MakeChain();
//    g_rpc_interfaces = &interfaces;
//    r = CallRPC(std::string("signrawtransactionwithkey ")+notsigned+" [] "+prevout);
//    BOOST_CHECK(r.get_obj().find_value("complete").get_bool() == false);
//    r = CallRPC(std::string("signrawtransactionwithkey ")+notsigned+" ["+privkey1+","+privkey2+"] "+prevout);
//    BOOST_CHECK(r.get_obj().find_value("complete").get_bool() == true);
//    g_rpc_interfaces = nullptr;
}

BOOST_AUTO_TEST_CASE(rpc_createraw_op_return)
{
    InitInterfaces interfaces;
    interfaces.chain = interfaces::MakeChain();
    g_rpc_interfaces = &interfaces;

    BOOST_CHECK_NO_THROW(CallRPC("createrawtransaction [{\"txid\":\"a3b807410df0b60fcb9736768df5823938b2f838694939ba45f3c0a1bff150ed\",\"vout\":0}] {\"data\":\"68656c6c6f776f726c64\"}"));

    // Key not "data" (bad address)
    BOOST_CHECK_THROW(CallRPC("createrawtransaction [{\"txid\":\"a3b807410df0b60fcb9736768df5823938b2f838694939ba45f3c0a1bff150ed\",\"vout\":0}] {\"somedata\":\"68656c6c6f776f726c64\"}"), std::runtime_error);

    // Bad hex encoding of data output
    BOOST_CHECK_THROW(CallRPC("createrawtransaction [{\"txid\":\"a3b807410df0b60fcb9736768df5823938b2f838694939ba45f3c0a1bff150ed\",\"vout\":0}] {\"data\":\"12345\"}"), std::runtime_error);
    BOOST_CHECK_THROW(CallRPC("createrawtransaction [{\"txid\":\"a3b807410df0b60fcb9736768df5823938b2f838694939ba45f3c0a1bff150ed\",\"vout\":0}] {\"data\":\"12345g\"}"), std::runtime_error);

    // Data 81 bytes long
    BOOST_CHECK_NO_THROW(CallRPC("createrawtransaction [{\"txid\":\"a3b807410df0b60fcb9736768df5823938b2f838694939ba45f3c0a1bff150ed\",\"vout\":0}] {\"data\":\"010203040506070809101112131415161718192021222324252627282930313233343536373839404142434445464748495051525354555657585960616263646566676869707172737475767778798081\"}"));
}

BOOST_AUTO_TEST_CASE(rpc_format_monetary_values)
{
    BOOST_CHECK(ValueFromAmount(0LL).write() == "0.00000000");
    BOOST_CHECK(ValueFromAmount(1LL).write() == "0.00000001");
    BOOST_CHECK(ValueFromAmount(17622195LL).write() == "0.17622195");
    BOOST_CHECK(ValueFromAmount(50000000LL).write() == "0.50000000");
    BOOST_CHECK(ValueFromAmount(89898989LL).write() == "0.89898989");
    BOOST_CHECK(ValueFromAmount(100000000LL).write() == "1.00000000");
    BOOST_CHECK(ValueFromAmount(2099999999999990LL).write() == "20999999.99999990");
    BOOST_CHECK(ValueFromAmount(2099999999999999LL).write() == "20999999.99999999");

    BOOST_CHECK_EQUAL(ValueFromAmount(0).write(), "0.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount((COIN/10000)*123456789).write(), "12345.67890000");
    BOOST_CHECK_EQUAL(ValueFromAmount(-COIN).write(), "-1.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(-COIN/10).write(), "-0.10000000");

    BOOST_CHECK_EQUAL(ValueFromAmount(COIN*100000000).write(), "100000000.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN*10000000).write(), "10000000.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN*1000000).write(), "1000000.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN*100000).write(), "100000.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN*10000).write(), "10000.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN*1000).write(), "1000.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN*100).write(), "100.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN*10).write(), "10.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN).write(), "1.00000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN/10).write(), "0.10000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN/100).write(), "0.01000000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN/1000).write(), "0.00100000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN/10000).write(), "0.00010000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN/100000).write(), "0.00001000");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN/1000000).write(), "0.00000100");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN/10000000).write(), "0.00000010");
    BOOST_CHECK_EQUAL(ValueFromAmount(COIN/100000000).write(), "0.00000001");
}

static UniValue ValueFromString(const std::string &str)
{
    UniValue value;
    value.setNumStr(str);
    return value;
}

BOOST_AUTO_TEST_CASE(rpc_parse_monetary_values)
{
    BOOST_CHECK_THROW(AmountFromValue(ValueFromString("-0.00000001")), UniValue);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0")), 0LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.00000000")), 0LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.00000001")), 1LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.17622195")), 17622195LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.5")), 50000000LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.50000000")), 50000000LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.89898989")), 89898989LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("1.00000000")), 100000000LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("20999999.9999999")), 2099999999999990LL);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("20999999.99999999")), 2099999999999999LL);

    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("1e-8")), COIN/100000000);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.1e-7")), COIN/100000000);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.01e-6")), COIN/100000000);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.0000000000000000000000000000000000000000000000000000000000000000000000000001e+68")), COIN/100000000);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("10000000000000000000000000000000000000000000000000000000000000000e-64")), COIN);
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.000000000000000000000000000000000000000000000000000000000000000100000000000000000000000000000000000000000000000000000e64")), COIN);

    BOOST_CHECK_THROW(AmountFromValue(ValueFromString("1e-9")), UniValue); //should fail
    BOOST_CHECK_THROW(AmountFromValue(ValueFromString("0.000000019")), UniValue); //should fail
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.00000001000000")), 1LL); //should pass, cut trailing 0
    BOOST_CHECK_THROW(AmountFromValue(ValueFromString("19e-9")), UniValue); //should fail
    BOOST_CHECK_EQUAL(AmountFromValue(ValueFromString("0.19e-6")), 19); //should pass, leading 0 is present

    BOOST_CHECK_THROW(AmountFromValue(ValueFromString("92233720368.54775808")), UniValue); //overflow error
    BOOST_CHECK_THROW(AmountFromValue(ValueFromString("1e+11")), UniValue); //overflow error
    BOOST_CHECK_THROW(AmountFromValue(ValueFromString("1e11")), UniValue); //overflow error signless
    BOOST_CHECK_THROW(AmountFromValue(ValueFromString("93e+9")), UniValue); //overflow error
}

BOOST_AUTO_TEST_CASE(json_parse_errors)
{
    // Valid
    BOOST_CHECK_EQUAL(ParseNonRFCJSONValue("1.0").get_real(), 1.0);
    // Valid, with leading or trailing whitespace
    BOOST_CHECK_EQUAL(ParseNonRFCJSONValue(" 1.0").get_real(), 1.0);
    BOOST_CHECK_EQUAL(ParseNonRFCJSONValue("1.0 ").get_real(), 1.0);

    BOOST_CHECK_THROW(AmountFromValue(ParseNonRFCJSONValue(".19e-6")), std::runtime_error); //should fail, missing leading 0, therefore invalid JSON
    BOOST_CHECK_EQUAL(AmountFromValue(ParseNonRFCJSONValue("0.00000000000000000000000000000000000001e+30 ")), 1);
    // Invalid, initial garbage
    BOOST_CHECK_THROW(ParseNonRFCJSONValue("[1.0"), std::runtime_error);
    BOOST_CHECK_THROW(ParseNonRFCJSONValue("a1.0"), std::runtime_error);
    // Invalid, trailing garbage
    BOOST_CHECK_THROW(ParseNonRFCJSONValue("1.0sds"), std::runtime_error);
    BOOST_CHECK_THROW(ParseNonRFCJSONValue("1.0]"), std::runtime_error);
    // DFI addresses should fail parsing
    BOOST_CHECK_THROW(ParseNonRFCJSONValue("175tWpb8K1S7NmH4Zx6rewF9WQrcZv245W"), std::runtime_error);
    BOOST_CHECK_THROW(ParseNonRFCJSONValue("3J98t1WpEZ73CNmQviecrnyiWrnqRhWNL"), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(rpc_ban)
{
    BOOST_CHECK_NO_THROW(CallRPC(std::string("clearbanned")));

    UniValue r;
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("setban 127.0.0.0 add")));
    BOOST_CHECK_THROW(r = CallRPC(std::string("setban 127.0.0.0:8334")), std::runtime_error); //portnumber for setban not allowed
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    UniValue ar = r.get_array();
    UniValue o1 = ar[0].get_obj();
    UniValue adr = o1.find_value("address");
    BOOST_CHECK_EQUAL(adr.get_str(), "127.0.0.0/32");
    BOOST_CHECK_NO_THROW(CallRPC(std::string("setban 127.0.0.0 remove")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    ar = r.get_array();
    BOOST_CHECK_EQUAL(ar.size(), 0U);

    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("setban 127.0.0.0/24 add 9907731200 true")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    ar = r.get_array();
    o1 = ar[0].get_obj();
    adr = o1.find_value("address");
    UniValue banned_until = o1.find_value("banned_until");
    BOOST_CHECK_EQUAL(adr.get_str(), "127.0.0.0/24");
    BOOST_CHECK_EQUAL(banned_until.getInt<int64_t>(), 9907731200); // absolute time check

    BOOST_CHECK_NO_THROW(CallRPC(std::string("clearbanned")));

    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("setban 127.0.0.0/24 add 200")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    ar = r.get_array();
    o1 = ar[0].get_obj();
    adr = o1.find_value("address");
    banned_until = o1.find_value("banned_until");
    BOOST_CHECK_EQUAL(adr.get_str(), "127.0.0.0/24");
    int64_t now = GetTime();
    BOOST_CHECK(banned_until.getInt<int64_t>() > now);
    BOOST_CHECK(banned_until.getInt<int64_t>()-now <= 200);

    // must throw an exception because 127.0.0.1 is in already banned subnet range
    BOOST_CHECK_THROW(r = CallRPC(std::string("setban 127.0.0.1 add")), std::runtime_error);

    BOOST_CHECK_NO_THROW(CallRPC(std::string("setban 127.0.0.0/24 remove")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    ar = r.get_array();
    BOOST_CHECK_EQUAL(ar.size(), 0U);

    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("setban 127.0.0.0/255.255.0.0 add")));
    BOOST_CHECK_THROW(r = CallRPC(std::string("setban 127.0.1.1 add")), std::runtime_error);

    BOOST_CHECK_NO_THROW(CallRPC(std::string("clearbanned")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    ar = r.get_array();
    BOOST_CHECK_EQUAL(ar.size(), 0U);


    BOOST_CHECK_THROW(r = CallRPC(std::string("setban test add")), std::runtime_error); //invalid IP

    //IPv6 tests
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("setban FE80:0000:0000:0000:0202:B3FF:FE1E:8329 add")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    ar = r.get_array();
    o1 = ar[0].get_obj();
    adr = o1.find_value("address");
    BOOST_CHECK_EQUAL(adr.get_str(), "fe80::202:b3ff:fe1e:8329/128");

    BOOST_CHECK_NO_THROW(CallRPC(std::string("clearbanned")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("setban 2001:db8::/ffff:fffc:0:0:0:0:0:0 add")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    ar = r.get_array();
    o1 = ar[0].get_obj();
    adr = o1.find_value("address");
    BOOST_CHECK_EQUAL(adr.get_str(), "2001:db8::/30");

    BOOST_CHECK_NO_THROW(CallRPC(std::string("clearbanned")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("setban 2001:4d48:ac57:400:cacf:e9ff:fe1d:9c63/128 add")));
    BOOST_CHECK_NO_THROW(r = CallRPC(std::string("listbanned")));
    ar = r.get_array();
    o1 = ar[0].get_obj();
    adr = o1.find_value("address");
    BOOST_CHECK_EQUAL(adr.get_str(), "2001:4d48:ac57:400:cacf:e9ff:fe1d:9c63/128");
}

BOOST_AUTO_TEST_CASE(rpc_convert_values_generatetoaddress)
{
    UniValue result;

    BOOST_CHECK_NO_THROW(result = RPCConvertValues("generatetoaddress", {"101", "mkESjLZW66TmHhiFX8MCaBjrhZ543PPh9a"}));
    BOOST_CHECK_EQUAL(result[0].getInt<int>(), 101);
    BOOST_CHECK_EQUAL(result[1].get_str(), "mkESjLZW66TmHhiFX8MCaBjrhZ543PPh9a");

    BOOST_CHECK_NO_THROW(result = RPCConvertValues("generatetoaddress", {"101", "mhMbmE2tE9xzJYCV9aNC8jKWN31vtGrguU"}));
    BOOST_CHECK_EQUAL(result[0].getInt<int>(), 101);
    BOOST_CHECK_EQUAL(result[1].get_str(), "mhMbmE2tE9xzJYCV9aNC8jKWN31vtGrguU");

    BOOST_CHECK_NO_THROW(result = RPCConvertValues("generatetoaddress", {"1", "mkESjLZW66TmHhiFX8MCaBjrhZ543PPh9a", "9"}));
    BOOST_CHECK_EQUAL(result[0].getInt<int>(), 1);
    BOOST_CHECK_EQUAL(result[1].get_str(), "mkESjLZW66TmHhiFX8MCaBjrhZ543PPh9a");
    BOOST_CHECK_EQUAL(result[2].getInt<int>(), 9);

    BOOST_CHECK_NO_THROW(result = RPCConvertValues("generatetoaddress", {"1", "mhMbmE2tE9xzJYCV9aNC8jKWN31vtGrguU", "9"}));
    BOOST_CHECK_EQUAL(result[0].getInt<int>(), 1);
    BOOST_CHECK_EQUAL(result[1].get_str(), "mhMbmE2tE9xzJYCV9aNC8jKWN31vtGrguU");
    BOOST_CHECK_EQUAL(result[2].getInt<int>(), 9);
}

BOOST_AUTO_TEST_CASE(rpc_getblockstats_calculate_percentiles_by_weight)
{
    int64_t total_weight = 200;
    std::vector<std::pair<CAmount, int64_t>> feerates;
    CAmount result[NUM_GETBLOCKSTATS_PERCENTILES] = { 0 };

    for (int64_t i = 0; i < 100; i++) {
        feerates.emplace_back(std::make_pair(1 ,1));
    }

    for (int64_t i = 0; i < 100; i++) {
        feerates.emplace_back(std::make_pair(2 ,1));
    }

    CalculatePercentilesByWeight(result, feerates, total_weight);
    BOOST_CHECK_EQUAL(result[0], 1);
    BOOST_CHECK_EQUAL(result[1], 1);
    BOOST_CHECK_EQUAL(result[2], 1);
    BOOST_CHECK_EQUAL(result[3], 2);
    BOOST_CHECK_EQUAL(result[4], 2);

    // Test with more pairs, and two pairs overlapping 2 percentiles.
    total_weight = 100;
    CAmount result2[NUM_GETBLOCKSTATS_PERCENTILES] = { 0 };
    feerates.clear();

    feerates.emplace_back(std::make_pair(1, 9));
    feerates.emplace_back(std::make_pair(2 , 16)); //10th + 25th percentile
    feerates.emplace_back(std::make_pair(4 ,50)); //50th + 75th percentile
    feerates.emplace_back(std::make_pair(5 ,10));
    feerates.emplace_back(std::make_pair(9 ,15));  // 90th percentile

    CalculatePercentilesByWeight(result2, feerates, total_weight);

    BOOST_CHECK_EQUAL(result2[0], 2);
    BOOST_CHECK_EQUAL(result2[1], 2);
    BOOST_CHECK_EQUAL(result2[2], 4);
    BOOST_CHECK_EQUAL(result2[3], 4);
    BOOST_CHECK_EQUAL(result2[4], 9);

    // Same test as above, but one of the percentile-overlapping pairs is split in 2.
    total_weight = 100;
    CAmount result3[NUM_GETBLOCKSTATS_PERCENTILES] = { 0 };
    feerates.clear();

    feerates.emplace_back(std::make_pair(1, 9));
    feerates.emplace_back(std::make_pair(2 , 11)); // 10th percentile
    feerates.emplace_back(std::make_pair(2 , 5)); // 25th percentile
    feerates.emplace_back(std::make_pair(4 ,50)); //50th + 75th percentile
    feerates.emplace_back(std::make_pair(5 ,10));
    feerates.emplace_back(std::make_pair(9 ,15)); // 90th percentile

    CalculatePercentilesByWeight(result3, feerates, total_weight);

    BOOST_CHECK_EQUAL(result3[0], 2);
    BOOST_CHECK_EQUAL(result3[1], 2);
    BOOST_CHECK_EQUAL(result3[2], 4);
    BOOST_CHECK_EQUAL(result3[3], 4);
    BOOST_CHECK_EQUAL(result3[4], 9);

    // Test with one transaction spanning all percentiles.
    total_weight = 104;
    CAmount result4[NUM_GETBLOCKSTATS_PERCENTILES] = { 0 };
    feerates.clear();

    feerates.emplace_back(std::make_pair(1, 100));
    feerates.emplace_back(std::make_pair(2, 1));
    feerates.emplace_back(std::make_pair(3, 1));
    feerates.emplace_back(std::make_pair(3, 1));
    feerates.emplace_back(std::make_pair(999999, 1));

    CalculatePercentilesByWeight(result4, feerates, total_weight);

    for (int64_t i = 0; i < NUM_GETBLOCKSTATS_PERCENTILES; i++) {
        BOOST_CHECK_EQUAL(result4[i], 1);
    }
}

BOOST_AUTO_TEST_CASE(rpc_getsigninginfo)
{
    const std::string expectedForkId = strprintf("0x%06x", DF25_FORK_ID & 0xFFFFFFU);

    auto checkPreDF25 = [](const UniValue& info, int expectedBlocks, int64_t expectedNext, int expectedDF25Height) {
        BOOST_CHECK_EQUAL(info["blocks"].getInt<int>(), expectedBlocks);
        BOOST_CHECK_EQUAL(info["next_block_height"].getInt<int64_t>(), expectedNext);
        BOOST_CHECK_EQUAL(info["df25_height"].getInt<int>(), expectedDF25Height);
        BOOST_CHECK_EQUAL(info["forkid_active"].get_bool(), false);

        const UniValue& sighash = info["dvm_sighash"];
        BOOST_CHECK(sighash.isObject());
        BOOST_CHECK_EQUAL(sighash["ALL"].get_str(), "0x01");
        BOOST_CHECK_EQUAL(sighash["NONE"].get_str(), "0x02");
        BOOST_CHECK_EQUAL(sighash["SINGLE"].get_str(), "0x03");
        BOOST_CHECK_EQUAL(sighash["ALL_ANYONECANPAY"].get_str(), "0x81");
        BOOST_CHECK_EQUAL(sighash["NONE_ANYONECANPAY"].get_str(), "0x82");
        BOOST_CHECK_EQUAL(sighash["SINGLE_ANYONECANPAY"].get_str(), "0x83");
        BOOST_CHECK_EQUAL(sighash["fork_id"].get_str(), "0x000000");
    };

    auto checkPostDF25 = [&expectedForkId](const UniValue& info, int expectedBlocks, int64_t expectedNext, int expectedDF25Height) {
        BOOST_CHECK_EQUAL(info["blocks"].getInt<int>(), expectedBlocks);
        BOOST_CHECK_EQUAL(info["next_block_height"].getInt<int64_t>(), expectedNext);
        BOOST_CHECK_EQUAL(info["df25_height"].getInt<int>(), expectedDF25Height);
        BOOST_CHECK_EQUAL(info["forkid_active"].get_bool(), true);

        const UniValue& sighash = info["dvm_sighash"];
        BOOST_CHECK(sighash.isObject());
        BOOST_CHECK_EQUAL(sighash["ALL"].get_str(), "0x41");
        BOOST_CHECK_EQUAL(sighash["NONE"].get_str(), "0x42");
        BOOST_CHECK_EQUAL(sighash["SINGLE"].get_str(), "0x43");
        BOOST_CHECK_EQUAL(sighash["ALL_ANYONECANPAY"].get_str(), "0xc1");
        BOOST_CHECK_EQUAL(sighash["NONE_ANYONECANPAY"].get_str(), "0xc2");
        BOOST_CHECK_EQUAL(sighash["SINGLE_ANYONECANPAY"].get_str(), "0xc3");
        BOOST_CHECK_EQUAL(sighash["fork_id"].get_str(), expectedForkId);
    };

    Consensus::Params consensus{};
    consensus.DF25Height = 10;

    // Pre-DF25 heights
    checkPreDF25(BuildSigningInfo(0, consensus), 0, 1, 10);
    checkPreDF25(BuildSigningInfo(8, consensus), 8, 9, 10);

    // Exact boundary: tip == DF25Height - 1 => next_block_height == DF25Height
    checkPostDF25(BuildSigningInfo(9, consensus), 9, 10, 10);

    // Post-DF25 heights
    checkPostDF25(BuildSigningInfo(10, consensus), 10, 11, 10);
    checkPostDF25(BuildSigningInfo(100, consensus), 100, 101, 10);

    // Empty chain (tipHeight == -1)
    checkPreDF25(BuildSigningInfo(-1, consensus), -1, 0, 10);

    // Regtest default: DF25Height == 1 at genesis (tip == 0 => next_block_height == 1)
    consensus.DF25Height = 1;
    checkPostDF25(BuildSigningInfo(0, consensus), 0, 1, 1);

    // Unscheduled network: DF25Height == INT_MAX (including INT_MAX tip without signed overflow)
    consensus.DF25Height = std::numeric_limits<int>::max();
    checkPreDF25(BuildSigningInfo(1000, consensus), 1000, 1001, std::numeric_limits<int>::max());
    checkPreDF25(
        BuildSigningInfo(std::numeric_limits<int>::max(), consensus),
        std::numeric_limits<int>::max(),
        static_cast<int64_t>(std::numeric_limits<int>::max()) + 1,
        std::numeric_limits<int>::max());

    // RPC dispatch, help text, and extra-argument rejection
    const UniValue rpcRes = CallRPC("getsigninginfo");
    BOOST_CHECK(rpcRes.isObject());
    BOOST_CHECK(rpcRes.exists("blocks"));
    BOOST_CHECK(rpcRes.exists("next_block_height"));
    BOOST_CHECK(rpcRes.exists("df25_height"));
    BOOST_CHECK(rpcRes.exists("forkid_active"));
    BOOST_CHECK(rpcRes.exists("dvm_sighash"));
    const UniValue& rpcSighash = rpcRes["dvm_sighash"];
    BOOST_CHECK(rpcSighash.isObject());
    BOOST_CHECK(rpcSighash.exists("ALL"));
    BOOST_CHECK(rpcSighash.exists("NONE"));
    BOOST_CHECK(rpcSighash.exists("SINGLE"));
    BOOST_CHECK(rpcSighash.exists("ALL_ANYONECANPAY"));
    BOOST_CHECK(rpcSighash.exists("NONE_ANYONECANPAY"));
    BOOST_CHECK(rpcSighash.exists("SINGLE_ANYONECANPAY"));
    BOOST_CHECK(rpcSighash.exists("fork_id"));

    BOOST_CHECK_THROW(CallRPC("getsigninginfo extra"), std::runtime_error);

    const UniValue helpRes = CallRPC("help getsigninginfo");
    BOOST_CHECK(helpRes.isStr());
    const std::string helpText = helpRes.get_str();
    BOOST_CHECK(helpText.find("getsigninginfo") != std::string::npos);
    BOOST_CHECK(helpText.find("dvm_sighash") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(rpc_util_helpers)
{
    // RPCTypeCheck & RPCTypeCheckArgument
    {
        UniValue params = MakeParams({UniValue("abc"), UniValue(42), UniValue(true), NullUniValue});
        BOOST_CHECK_NO_THROW(RPCTypeCheck(params, {UniValue::VSTR, UniValue::VNUM, UniValue::VBOOL}));
        BOOST_CHECK_NO_THROW(RPCTypeCheck(params, {UniValue::VSTR, UniValue::VNUM, UniValue::VBOOL, UniValue::VSTR}, true));
        BOOST_CHECK_THROW(RPCTypeCheck(params, {UniValue::VSTR, UniValue::VNUM, UniValue::VBOOL, UniValue::VSTR}, false), UniValue);
        BOOST_CHECK_THROW(RPCTypeCheck(params, {UniValue::VNUM}), UniValue);
        BOOST_CHECK_NO_THROW(RPCTypeCheck(params, {UniValueType(), UniValue::VNUM}));

        BOOST_CHECK_NO_THROW(RPCTypeCheckArgument(UniValue("ok"), UniValue::VSTR));
        BOOST_CHECK_NO_THROW(RPCTypeCheckArgument(UniValue(123), UniValueType()));
        BOOST_CHECK_THROW(RPCTypeCheckArgument(UniValue(123), UniValue::VSTR), UniValue);
    }

    // RPCTypeCheckObj
    {
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("str", "hello");
        obj.pushKV("num", 10);
        obj.pushKV("nil", NullUniValue);

        const std::map<std::string, UniValueType> expected{
            {"str", UniValue::VSTR},
            {"num", UniValue::VNUM},
            {"nil", UniValue::VBOOL},
        };
        BOOST_CHECK_NO_THROW(RPCTypeCheckObj(obj, expected, /*fAllowNull=*/true, /*fStrict=*/true));
        BOOST_CHECK_THROW(RPCTypeCheckObj(obj, expected, /*fAllowNull=*/false, /*fStrict=*/true), UniValue);

        UniValue objExtra = obj;
        objExtra.pushKV("extra", "val");
        BOOST_CHECK_NO_THROW(RPCTypeCheckObj(objExtra, expected, /*fAllowNull=*/true, /*fStrict=*/false));
        BOOST_CHECK_THROW(RPCTypeCheckObj(objExtra, expected, /*fAllowNull=*/true, /*fStrict=*/true), UniValue);

        UniValue objWrongType(UniValue::VOBJ);
        objWrongType.pushKV("str", 99);
        BOOST_CHECK_THROW(RPCTypeCheckObj(objWrongType, {{"str", UniValue::VSTR}}, false, false), UniValue);
    }

    // ParseHashV / ParseHashO / ParseHexV / ParseHexO
    {
        const std::string validHash = "a3b807410df0b60fcb9736768df5823938b2f838694939ba45f3c0a1bff150ed";
        BOOST_CHECK_EQUAL(ParseHashV(UniValue(validHash), "hash").GetHex(), validHash);
        BOOST_CHECK_THROW(ParseHashV(UniValue("deadbeef"), "hash"), UniValue);
        BOOST_CHECK_THROW(ParseHashV(UniValue(std::string(64, 'g')), "hash"), UniValue);
        BOOST_CHECK_THROW(ParseHashV(UniValue(123), "hash"), std::runtime_error);

        UniValue obj(UniValue::VOBJ);
        obj.pushKV("txid", validHash);
        obj.pushKV("bad", "xyz");
        obj.pushKV("hex", "01020a0f");
        obj.pushKV("oddhex", "123");
        BOOST_CHECK_EQUAL(ParseHashO(obj, "txid").GetHex(), validHash);
        BOOST_CHECK_THROW(ParseHashO(obj, "bad"), UniValue);
        BOOST_CHECK_THROW(ParseHashO(obj, "missing"), std::runtime_error);

        auto bytes = ParseHexV(UniValue("01020a0f"), "hex");
        BOOST_CHECK_EQUAL(bytes.size(), 4U);
        BOOST_CHECK_EQUAL(bytes[0], 0x01);
        BOOST_CHECK_EQUAL(bytes[3], 0x0f);
        BOOST_CHECK_THROW(ParseHexV(UniValue("123"), "hex"), UniValue);
        BOOST_CHECK_THROW(ParseHexV(UniValue("zzzz"), "hex"), UniValue);
        BOOST_CHECK_THROW(ParseHexV(UniValue(42), "hex"), UniValue);

        BOOST_CHECK_EQUAL(ParseHexO(obj, "hex").size(), 4U);
        BOOST_CHECK_THROW(ParseHexO(obj, "oddhex"), UniValue);
        BOOST_CHECK_THROW(ParseHexO(obj, "missing"), UniValue);
    }

    // AmountFromValue overloads and edge cases
    {
        CAmount out = -1;
        BOOST_CHECK(AmountFromValue(UniValue("1.5"), out));
        BOOST_CHECK_EQUAL(out, 150000000LL);
        BOOST_CHECK(!AmountFromValue(UniValue(true), out));
        BOOST_CHECK(!AmountFromValue(UniValue("notanumber"), out));
        BOOST_CHECK(!AmountFromValue(UniValue("-1"), out));

        BOOST_CHECK_THROW(AmountFromValue(UniValue(true)), UniValue);
        BOOST_CHECK_THROW(AmountFromValue(UniValue(UniValue::VARR)), UniValue);
        BOOST_CHECK_EQUAL(AmountFromValue(UniValue("2500000000"), /*skipMoneyRange=*/true), 2500000000LL * COIN);
    }

    // HelpExampleCli / HelpExampleRpc
    {
        BOOST_CHECK(HelpExampleCli("getblockcount", "").find("defi-cli getblockcount") != std::string::npos);
        BOOST_CHECK(HelpExampleRpc("getblockhash", "0").find("curl") != std::string::npos);
    }

    // HexToPubKey & DescribeAddress
    {
        CKey key;
        key.MakeNewKey(true);
        CPubKey pubkey = key.GetPubKey();
        BOOST_CHECK(HexToPubKey(HexStr(pubkey)) == pubkey);
        BOOST_CHECK_THROW(HexToPubKey("not_hex"), UniValue);
        BOOST_CHECK_THROW(HexToPubKey("0200"), UniValue);

        UniValue descPkh = DescribeAddress(PKHash(pubkey));
        BOOST_CHECK_EQUAL(descPkh["isscript"].get_bool(), false);
        BOOST_CHECK_EQUAL(descPkh["iswitness"].get_bool(), false);

        UniValue descWpkh = DescribeAddress(WitnessV0KeyHash(pubkey));
        BOOST_CHECK_EQUAL(descWpkh["isscript"].get_bool(), false);
        BOOST_CHECK_EQUAL(descWpkh["iswitness"].get_bool(), true);
        BOOST_CHECK_EQUAL(descWpkh["witness_version"].getInt<int>(), 0);

        CScript redeem = GetScriptForRawPubKey(pubkey);
        UniValue descSh = DescribeAddress(ScriptHash(redeem));
        BOOST_CHECK_EQUAL(descSh["isscript"].get_bool(), true);
        BOOST_CHECK_EQUAL(descSh["iswitness"].get_bool(), false);

        UniValue descWsh = DescribeAddress(WitnessV0ScriptHash(redeem));
        BOOST_CHECK_EQUAL(descWsh["isscript"].get_bool(), true);
        BOOST_CHECK_EQUAL(descWsh["iswitness"].get_bool(), true);

        UniValue descNone = DescribeAddress(CNoDestination());
        BOOST_CHECK(descNone.empty());
    }

    // ParseConfirmTarget & ParsePSBTVersion
    {
        BOOST_CHECK_EQUAL(ParseConfirmTarget(UniValue(6), 1008), 6U);
        BOOST_CHECK_THROW(ParseConfirmTarget(UniValue(0), 1008), UniValue);
        BOOST_CHECK_THROW(ParseConfirmTarget(UniValue(-1), 1008), UniValue);
        BOOST_CHECK_THROW(ParseConfirmTarget(UniValue(1009), 1008), UniValue);

        BOOST_CHECK_EQUAL(ParsePSBTVersion(UniValue(0)), 0U);
        BOOST_CHECK_EQUAL(ParsePSBTVersion(UniValue(2)), 2U);
        BOOST_CHECK_THROW(ParsePSBTVersion(UniValue(1)), UniValue);
        BOOST_CHECK_THROW(ParsePSBTVersion(UniValue(-1)), UniValue);
        BOOST_CHECK_THROW(ParsePSBTVersion(UniValue(3)), UniValue);
    }

    // RPCErrorFromTransactionError & JSONRPCTransactionError
    {
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::MISSING_INPUTS), RPC_TRANSACTION_ERROR);
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::ALREADY_IN_CHAIN), RPC_TRANSACTION_ALREADY_IN_CHAIN);
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::P2P_DISABLED), RPC_CLIENT_P2P_DISABLED);
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::MEMPOOL_REJECTED), RPC_TRANSACTION_REJECTED);
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::MEMPOOL_ERROR), RPC_TRANSACTION_ERROR);
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::INVALID_PSBT), RPC_INVALID_PARAMETER);
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::PSBT_MISMATCH), RPC_INVALID_PARAMETER);
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::SIGHASH_MISMATCH), RPC_DESERIALIZATION_ERROR);
        BOOST_CHECK_EQUAL(RPCErrorFromTransactionError(TransactionError::OK), RPC_TRANSACTION_ERROR);

        UniValue txErr = JSONRPCTransactionError(TransactionError::MEMPOOL_REJECTED, "bad tx");
        BOOST_CHECK_EQUAL(txErr["code"].getInt<int>(), RPC_TRANSACTION_REJECTED);
        BOOST_CHECK_EQUAL(txErr["message"].get_str(), "bad tx");
    }

    // ParseDescriptorRange & EvalDescriptorStringOrObject
    {
        auto r1 = ParseDescriptorRange(UniValue(100));
        BOOST_CHECK_EQUAL(r1.first, 0);
        BOOST_CHECK_EQUAL(r1.second, 100);

        auto r2 = ParseDescriptorRange(MakeParams({UniValue(10), UniValue(50)}));
        BOOST_CHECK_EQUAL(r2.first, 10);
        BOOST_CHECK_EQUAL(r2.second, 50);

        BOOST_CHECK_THROW(ParseDescriptorRange(UniValue(-1)), UniValue);
        BOOST_CHECK_THROW(ParseDescriptorRange(UniValue("bad")), UniValue);
        BOOST_CHECK_THROW(ParseDescriptorRange(MakeParams({UniValue(10)})), UniValue);
        BOOST_CHECK_THROW(ParseDescriptorRange(MakeParams({UniValue(10), UniValue(20), UniValue(30)})), UniValue);
        BOOST_CHECK_THROW(ParseDescriptorRange(MakeParams({UniValue(-5), UniValue(10)})), UniValue);
        BOOST_CHECK_THROW(ParseDescriptorRange(MakeParams({UniValue(20), UniValue(10)})), UniValue);
        BOOST_CHECK_THROW(ParseDescriptorRange(MakeParams({UniValue("a"), UniValue(10)})), UniValue);

        CKey key;
        key.MakeNewKey(true);
        const std::string desc = "pk(" + HexStr(key.GetPubKey()) + ")";
        FlatSigningProvider provider;
        auto scripts = EvalDescriptorStringOrObject(UniValue(desc), provider);
        BOOST_CHECK_EQUAL(scripts.size(), 1U);

        UniValue descObj(UniValue::VOBJ);
        descObj.pushKV("desc", desc);
        auto scriptsObj = EvalDescriptorStringOrObject(descObj, provider);
        BOOST_CHECK_EQUAL(scriptsObj.size(), 1U);

        BOOST_CHECK_THROW(EvalDescriptorStringOrObject(UniValue("invalid_desc()"), provider), UniValue);
        BOOST_CHECK_THROW(EvalDescriptorStringOrObject(UniValue(123), provider), UniValue);

        UniValue badObj(UniValue::VOBJ);
        badObj.pushKV("range", 10);
        BOOST_CHECK_THROW(EvalDescriptorStringOrObject(badObj, provider), UniValue);
    }

    // RPCHelpMan & RPCArg formatting and arity checks
    {
        RPCHelpMan help{
            "testmethod",
            "\nTest RPC help formatting.\n",
            {
                {"req_str", RPCArg::Type::STR, RPCArg::Optional::NO, "Required string"},
                {"opt_num", RPCArg::Type::NUM, /* default */ "10", "Optional number"},
                {"opt_arr", RPCArg::Type::ARR, RPCArg::Optional::OMITTED, "Optional array",
                    {
                        {"item", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, "Hex item"},
                    }},
                {"opt_obj", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED_NAMED_ARG, "Optional object",
                    {
                        {"amt", RPCArg::Type::AMOUNT, RPCArg::Optional::OMITTED, "Amount field"},
                        {"rng", RPCArg::Type::RANGE, RPCArg::Optional::OMITTED, "Range field"},
                        {"flag", RPCArg::Type::BOOL, /* default */ "false", "Bool field"},
                    }},
                {"user_map", RPCArg::Type::OBJ_USER_KEYS, RPCArg::Optional::OMITTED, "User keys"},
            },
            RPCResults{
                RPCResult{"for mode 1", "\"ok\" (string)\n"},
                RPCResult{"for mode 2", "true (boolean)\n"},
            },
            RPCExamples{
                HelpExampleCli("testmethod", "\"abc\"")
            },
        };

        BOOST_CHECK(!help.IsValidNumArgs(0));
        BOOST_CHECK(help.IsValidNumArgs(1));
        BOOST_CHECK(help.IsValidNumArgs(5));
        BOOST_CHECK(!help.IsValidNumArgs(6));

        const std::string helpStr = help.ToString();
        BOOST_CHECK(helpStr.find("testmethod") != std::string::npos);
        BOOST_CHECK(helpStr.find("req_str") != std::string::npos);
        BOOST_CHECK(helpStr.find("opt_num") != std::string::npos);
        BOOST_CHECK(helpStr.find("for mode 1") != std::string::npos);

        JSONRPCRequest req;
        req.params = UniValue(UniValue::VARR);
        req.fHelp = false;
        BOOST_CHECK_THROW(help.Check(req), std::runtime_error);
        req.params.push_back("abc");
        BOOST_CHECK_NO_THROW(help.Check(req));
        req.fHelp = true;
        BOOST_CHECK_THROW(help.Check(req), std::runtime_error);
    }
}

BOOST_AUTO_TEST_CASE(rpc_request_server_client_and_cache)
{
    // JSONRPCRequestObj / JSONRPCReplyObj / JSONRPCReply / JSONRPCError
    {
        UniValue reqObj = JSONRPCRequestObj("getblockcount", UniValue(UniValue::VARR), UniValue(1));
        BOOST_CHECK_EQUAL(reqObj["method"].get_str(), "getblockcount");
        BOOST_CHECK_EQUAL(reqObj["jsonrpc"].get_str(), "2.0");
        BOOST_CHECK_EQUAL(reqObj["id"].getInt<int>(), 1);

        UniValue okReply = JSONRPCReplyObj(UniValue(42), NullUniValue, UniValue(1));
        BOOST_CHECK_EQUAL(okReply["result"].getInt<int>(), 42);
        BOOST_CHECK(okReply["error"].isNull());

        UniValue errObj = JSONRPCError(RPC_INVALID_PARAMS, "bad param");
        UniValue errReply = JSONRPCReplyObj(UniValue(42), errObj, UniValue(1));
        BOOST_CHECK(errReply["result"].isNull());
        BOOST_CHECK_EQUAL(errReply["error"]["code"].getInt<int>(), RPC_INVALID_PARAMS);

        const std::string replyStr = JSONRPCReply(UniValue("ok"), NullUniValue, UniValue("id1"));
        BOOST_CHECK(!replyStr.empty() && replyStr.back() == '\n');
    }

    // JSONRPCProcessBatchReply
    {
        UniValue batch(UniValue::VARR);
        batch.push_back(JSONRPCReplyObj(UniValue("second"), NullUniValue, UniValue(1)));
        batch.push_back(JSONRPCReplyObj(UniValue("first"), NullUniValue, UniValue(0)));
        auto processed = JSONRPCProcessBatchReply(batch, 2);
        BOOST_CHECK_EQUAL(processed.size(), 2U);
        BOOST_CHECK_EQUAL(processed[0]["result"].get_str(), "first");
        BOOST_CHECK_EQUAL(processed[1]["result"].get_str(), "second");

        BOOST_CHECK_THROW(JSONRPCProcessBatchReply(UniValue(UniValue::VOBJ), 1), std::runtime_error);

        UniValue badIdBatch(UniValue::VARR);
        badIdBatch.push_back(JSONRPCReplyObj(UniValue("x"), NullUniValue, UniValue("not_int")));
        BOOST_CHECK_THROW(JSONRPCProcessBatchReply(badIdBatch, 1), std::runtime_error);

        UniValue outOfRangeBatch(UniValue::VARR);
        outOfRangeBatch.push_back(JSONRPCReplyObj(UniValue("x"), NullUniValue, UniValue(5)));
        BOOST_CHECK_THROW(JSONRPCProcessBatchReply(outOfRangeBatch, 1), std::runtime_error);
    }

    // JSONRPCRequest::parse
    {
        JSONRPCRequest req;
        UniValue raw(UniValue::VOBJ);
        raw.pushKV("id", 7);
        raw.pushKV("method", "getblockcount");
        raw.pushKV("params", UniValue(UniValue::VARR));
        BOOST_CHECK_NO_THROW(req.parse(raw));
        BOOST_CHECK_EQUAL(req.strMethod, "getblockcount");
        BOOST_CHECK(req.params.isArray());

        // Named params object
        UniValue rawNamed(UniValue::VOBJ);
        rawNamed.pushKV("method", "getblockhash");
        UniValue namedObj(UniValue::VOBJ);
        namedObj.pushKV("height", 0);
        rawNamed.pushKV("params", namedObj);
        BOOST_CHECK_NO_THROW(req.parse(rawNamed));
        BOOST_CHECK(req.params.isObject());

        // Omitted params defaults to empty array
        UniValue rawNoParams(UniValue::VOBJ);
        rawNoParams.pushKV("method", "getblockcount");
        BOOST_CHECK_NO_THROW(req.parse(rawNoParams));
        BOOST_CHECK(req.params.isArray());

        // Invalid request shapes
        BOOST_CHECK_THROW(req.parse(UniValue(UniValue::VARR)), UniValue);

        UniValue missingMethod(UniValue::VOBJ);
        BOOST_CHECK_THROW(req.parse(missingMethod), UniValue);

        UniValue nonStrMethod(UniValue::VOBJ);
        nonStrMethod.pushKV("method", 123);
        BOOST_CHECK_THROW(req.parse(nonStrMethod), UniValue);

        UniValue badParams(UniValue::VOBJ);
        badParams.pushKV("method", "getblockcount");
        badParams.pushKV("params", "not_array_or_object");
        BOOST_CHECK_THROW(req.parse(badParams), UniValue);
    }

    // RPCConvertValues & RPCConvertNamedValues
    {
        UniValue named = RPCConvertNamedValues("getblockhash", {"height=0"});
        BOOST_CHECK(named.isObject());
        BOOST_CHECK_EQUAL(named["height"].getInt<int>(), 0);

        BOOST_CHECK_THROW(RPCConvertNamedValues("getblockhash", {"no_equals_sign"}), std::runtime_error);

        UniValue conv = RPCConvertValues("getblock", {"0000000000000000000000000000000000000000000000000000000000000000", "2"});
        BOOST_CHECK_EQUAL(conv.size(), 2U);
        BOOST_CHECK_EQUAL(conv[1].getInt<int>(), 2);
    }

    // CRPCTable dispatch, named args transform, warmup handling, unknown method, JSONRPCExecBatch
    {
        CheckRPCThrowsCode("nonexistent_rpc_method_xyz", UniValue(UniValue::VARR), RPC_METHOD_NOT_FOUND);

        // Named parameters dispatch via tableRPC.execute
        UniValue namedParams(UniValue::VOBJ);
        namedParams.pushKV("height", 0);
        UniValue genesisHash = CallRPCRaw("getblockhash", namedParams);
        BOOST_CHECK(genesisHash.isStr());
        BOOST_CHECK_EQUAL(genesisHash.get_str().size(), 64U);

        // Unknown named parameter should throw RPC_INVALID_PARAMETER
        UniValue badNamed(UniValue::VOBJ);
        badNamed.pushKV("unknown_arg", 123);
        CheckRPCThrowsCode("getblockhash", badNamed, RPC_INVALID_PARAMETER);

        // Warmup state check (warmup was already completed in earlier test setup)
        if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
        BOOST_CHECK(!RPCIsInWarmup(nullptr));
        SetRPCWarmupStatus("Post-warmup status");
        BOOST_CHECK(!RPCIsInWarmup(nullptr));

        // JSONRPCExecBatch with mixed valid/error/malformed requests
        UniValue batchReq(UniValue::VARR);
        batchReq.push_back(JSONRPCRequestObj("getblockcount", UniValue(UniValue::VARR), UniValue(1)));
        batchReq.push_back(JSONRPCRequestObj("no_such_method", UniValue(UniValue::VARR), UniValue(2)));
        batchReq.push_back(UniValue("not_an_object"));
        JSONRPCRequest baseReq;
        std::string batchReplyStr = JSONRPCExecBatch(baseReq, batchReq);
        UniValue batchReply;
        BOOST_CHECK(batchReply.read(batchReplyStr));
        BOOST_CHECK(batchReply.isArray());
        BOOST_CHECK_EQUAL(batchReply.size(), 3U);
        BOOST_CHECK(batchReply[0]["error"].isNull());
        BOOST_CHECK_EQUAL(batchReply[1]["error"]["code"].getInt<int>(), RPC_METHOD_NOT_FOUND);
        BOOST_CHECK_EQUAL(batchReply[2]["error"]["code"].getInt<int>(), RPC_INVALID_REQUEST);

        // tableRPC.help for unknown command
        JSONRPCRequest hreq;
        BOOST_CHECK(tableRPC.help("unknown_cmd_xyz", hreq).find("unknown command") != std::string::npos);
        BOOST_CHECK(!tableRPC.help("", hreq).empty());
    }

    // RPCResultCache & LastValidatedHeight
    {
        const int prevHeight = GetLastValidatedHeight();
        RPCResultCache cache;
        JSONRPCRequest req;
        req.strMethod = "getblockcount";
        req.params = UniValue(UniValue::VARR);

        // Mode None -> Set() must not store entries
        cache.Init(RPCResultCache::RPCCacheMode::None);
        cache.Set(req, UniValue(10));
        BOOST_CHECK_EQUAL(cache.Size(), 0U);
        BOOST_CHECK(!cache.TryGet(req).has_value());

        // Mode Smart -> unlisted method is neither stored nor returned
        cache.Init(RPCResultCache::RPCCacheMode::Smart);
        cache.Set(req, UniValue(10));
        BOOST_CHECK_EQUAL(cache.Size(), 0U);
        BOOST_CHECK(!cache.TryGet(req).has_value());

        // Mode All -> previous None/Smart writes must still miss; Set() stores and hits until invalidated
        cache.Init(RPCResultCache::RPCCacheMode::All);
        BOOST_CHECK(!cache.TryGet(req).has_value());
        cache.Set(req, UniValue(10));
        BOOST_CHECK_EQUAL(cache.Size(), 1U);
        auto hit = cache.TryGet(req);
        BOOST_REQUIRE(hit.has_value());
        BOOST_CHECK_EQUAL(hit->getInt<int>(), 10);

        BOOST_CHECK(cache.InvalidateCaches(/*force=*/true));
        BOOST_CHECK_EQUAL(cache.Size(), 0U);
        BOOST_CHECK(!cache.TryGet(req).has_value());

        // Bounded LRU eviction
        RPCResultCache bounded(2);
        bounded.Init(RPCResultCache::RPCCacheMode::All);
        JSONRPCRequest reqA, reqB, reqC;
        reqA.strMethod = "a"; reqA.params = UniValue(UniValue::VARR);
        reqB.strMethod = "b"; reqB.params = UniValue(UniValue::VARR);
        reqC.strMethod = "c"; reqC.params = UniValue(UniValue::VARR);
        bounded.Set(reqA, UniValue(1));
        bounded.Set(reqB, UniValue(2));
        BOOST_CHECK_EQUAL(bounded.Size(), 2U);
        // Touch A so B becomes least-recently-used
        BOOST_REQUIRE(bounded.TryGet(reqA).has_value());
        bounded.Set(reqC, UniValue(3));
        BOOST_CHECK_EQUAL(bounded.Size(), 2U);
        BOOST_CHECK(bounded.TryGet(reqA).has_value());
        BOOST_CHECK(!bounded.TryGet(reqB).has_value());
        BOOST_CHECK(bounded.TryGet(reqC).has_value());

        // MemoizedResultCache: mode None leak fix, LRU cap, and null/lock-order-safe active chain check
        MemoizedResultCache memo(2);
        memo.Init(RPCResultCache::RPCCacheMode::None);
        memo.Set(reqA, CMemoizedResultValue{1, uint256{}, CGetBurnInfoResult{}});
        BOOST_CHECK_EQUAL(memo.Size(), 0U);

        memo.Init(RPCResultCache::RPCCacheMode::All);
        BOOST_CHECK_EQUAL(memo.GetOrDefault(reqA).height, 0);

        memo.Set(reqA, CMemoizedResultValue{10, uint256{}, CGetBurnInfoResult{}});
        memo.Set(reqB, CMemoizedResultValue{20, uint256{}, CGetBurnInfoResult{}});
        memo.Set(reqC, CMemoizedResultValue{30, uint256{}, CGetBurnInfoResult{}});
        BOOST_CHECK_EQUAL(memo.Size(), 2U);
        // Unknown block hash (LookupBlockIndex returns nullptr) must not crash and returns default
        BOOST_CHECK_EQUAL(memo.GetOrDefault(reqC).height, 0);

        SetLastValidatedHeight(prevHeight + 1);
        BOOST_CHECK_EQUAL(GetLastValidatedHeight(), prevHeight + 1);
        SetLastValidatedHeight(prevHeight);
    }

    // Serialization flags & deprecated RPC check
    {
        BOOST_CHECK(!IsDeprecatedRPCEnabled("definitely_not_enabled"));
        BOOST_CHECK_EQUAL(RPCSerializationFlags(), 0);
    }
}

BOOST_AUTO_TEST_CASE(rpc_rawtransaction_util_helpers)
{
    ScopedRpcInterfaces scopedInterfaces;

    // SplitAmount
    {
        auto [amt, token] = SplitAmount("10.5@DFI");
        BOOST_CHECK_EQUAL(amt, "10.5");
        BOOST_CHECK_EQUAL(token, "DFI");

        auto [amt2, token2] = SplitAmount("100");
        BOOST_CHECK_EQUAL(amt2, "100");
        BOOST_CHECK_EQUAL(token2, "");
    }

    // ParseTokenAmount
    {
        auto resOk = ParseTokenAmount("1.25@DFI");
        BOOST_REQUIRE(resOk.ok);
        BOOST_CHECK_EQUAL(resOk.val->first, 125000000LL);
        BOOST_CHECK_EQUAL(resOk.val->second, "DFI");

        auto resNoToken = ParseTokenAmount("1.25");
        BOOST_REQUIRE(resNoToken.ok);
        BOOST_CHECK_EQUAL(resNoToken.val->first, 125000000LL);
        BOOST_CHECK_EQUAL(resNoToken.val->second, "");

        auto resZero = ParseTokenAmount("0@DFI");
        BOOST_CHECK(!resZero.ok);

        auto resNeg = ParseTokenAmount("-1@DFI");
        BOOST_CHECK(!resNeg.ok);

        auto resBadNum = ParseTokenAmount("abc@DFI");
        BOOST_CHECK(!resBadNum.ok);
    }

    // DecodeScript
    {
        BOOST_CHECK_THROW(DecodeScript(""), UniValue);
        BOOST_CHECK_THROW(DecodeScript("not_a_valid_address_or_hex"), UniValue);

        CKey key;
        key.MakeNewKey(true);
        const std::string addr = EncodeDestination(PKHash(key.GetPubKey()));
        CScript scriptFromAddr = DecodeScript(addr);
        BOOST_CHECK(!scriptFromAddr.empty());

        CScript scriptFromHex = DecodeScript(HexStr(scriptFromAddr));
        BOOST_CHECK(scriptFromHex == scriptFromAddr);
    }

    // DecodeAmount / DecodeAmounts / DecodeRecipients error handling
    {
        BOOST_CHECK_THROW(DecodeAmount(*g_rpc_interfaces->chain, UniValue(true), "amount"), std::runtime_error);
        BOOST_CHECK_THROW(DecodeAmount(*g_rpc_interfaces->chain, UniValue("badformat"), "amount"), UniValue);
        BOOST_CHECK_THROW(DecodeAmount(*g_rpc_interfaces->chain, UniValue("1@NONEXISTENT_TOKEN_XYZ"), "amount"), UniValue);

        BOOST_CHECK_THROW(DecodeAmounts(*g_rpc_interfaces->chain, UniValue(true), "amounts"), std::runtime_error);
        BOOST_CHECK_THROW(DecodeAmounts(*g_rpc_interfaces->chain, MakeParams({UniValue("badformat")}), "amounts"), UniValue);

        BOOST_CHECK_THROW(DecodeRecipients(*g_rpc_interfaces->chain, UniValue(UniValue::VARR)), std::runtime_error);
        UniValue badRecip(UniValue::VOBJ);
        badRecip.pushKV("invalid_addr", "1@DFI");
        BOOST_CHECK_THROW(DecodeRecipients(*g_rpc_interfaces->chain, badRecip), UniValue);
    }

    // ConstructTransaction validation & error paths
    {
        const std::string txid = "a3b807410df0b60fcb9736768df5823938b2f838694939ba45f3c0a1bff150ed";
        UniValue inputs(UniValue::VARR);
        UniValue in0(UniValue::VOBJ);
        in0.pushKV("txid", txid);
        in0.pushKV("vout", 0);
        inputs.push_back(in0);

        UniValue outputs(UniValue::VOBJ);
        outputs.pushKV("data", "68656c6c6f");

        // Valid with locktime and RBF
        CMutableTransaction mtx = ConstructTransaction(inputs, outputs, UniValue(100), /*rbf=*/true, *g_rpc_interfaces->chain);
        BOOST_CHECK_EQUAL(mtx.nLockTime, 100U);
        BOOST_CHECK_EQUAL(mtx.vin.size(), 1U);
        BOOST_CHECK_EQUAL(mtx.vin[0].nSequence, MAX_BIP125_RBF_SEQUENCE);

        // Negative locktime
        BOOST_CHECK_THROW(ConstructTransaction(inputs, outputs, UniValue(-1), false, *g_rpc_interfaces->chain), UniValue);
        // Locktime overflow (> UINT32_MAX)
        BOOST_CHECK_THROW(ConstructTransaction(inputs, outputs, UniValue(int64_t{5000000000LL}), false, *g_rpc_interfaces->chain), UniValue);

        // Negative vout
        UniValue badVoutInputs(UniValue::VARR);
        UniValue badIn(UniValue::VOBJ);
        badIn.pushKV("txid", txid);
        badIn.pushKV("vout", -1);
        badVoutInputs.push_back(badIn);
        BOOST_CHECK_THROW(ConstructTransaction(badVoutInputs, outputs, NullUniValue, false, *g_rpc_interfaces->chain), UniValue);

        // Invalid sequence
        UniValue badSeqInputs(UniValue::VARR);
        UniValue badSeqIn(UniValue::VOBJ);
        badSeqIn.pushKV("txid", txid);
        badSeqIn.pushKV("vout", 0);
        badSeqIn.pushKV("sequence", -5);
        badSeqInputs.push_back(badSeqIn);
        BOOST_CHECK_THROW(ConstructTransaction(badSeqInputs, outputs, NullUniValue, false, *g_rpc_interfaces->chain), UniValue);

        // Duplicate output address in array form
        CKey key;
        key.MakeNewKey(true);
        const std::string addr = EncodeDestination(PKHash(key.GetPubKey()));
        UniValue dupOutputs(UniValue::VARR);
        UniValue out1(UniValue::VOBJ);
        out1.pushKV(addr, 1);
        dupOutputs.push_back(out1);
        dupOutputs.push_back(out1);
        BOOST_CHECK_THROW(ConstructTransaction(inputs, dupOutputs, NullUniValue, false, *g_rpc_interfaces->chain), UniValue);
    }
}

BOOST_AUTO_TEST_CASE(rpc_all_commands_help_dispatch)
{
    ScopedRpcInterfaces scopedInterfaces;
    const std::vector<std::string> cmds = tableRPC.listCommands();
    BOOST_CHECK_GT(cmds.size(), 100U);

    JSONRPCRequest helpreq;
    helpreq.fHelp = true;
    helpreq.params = UniValue(UniValue::VARR);

    for (const std::string& cmd : cmds) {
        std::string helpText;
        BOOST_CHECK_NO_THROW(helpText = tableRPC.help(cmd, helpreq));
        BOOST_CHECK_MESSAGE(!helpText.empty(), "Empty help text for command: " + cmd);
    }
}

BOOST_AUTO_TEST_CASE(rpc_core_validation_and_errors)
{
    ScopedRpcInterfaces scopedInterfaces;

    // Blockchain RPCs (src/rpc/blockchain.cpp)
    {
        UniValue info = CallRPCRaw("getblockchaininfo");
        BOOST_CHECK(info.isObject());
        BOOST_CHECK(info.exists("chain"));
        BOOST_CHECK(info.exists("blocks"));

        BOOST_CHECK_EQUAL(CallRPCRaw("getblockcount").getInt<int>(), 0);
        UniValue bestHash = CallRPCRaw("getbestblockhash");
        BOOST_CHECK(bestHash.isStr());
        BOOST_CHECK_EQUAL(CallRPCRaw("getblockhash", MakeParams({UniValue(0)})).get_str(), bestHash.get_str());
        BOOST_CHECK(CallRPCRaw("getdifficulty").isNum());
        BOOST_CHECK(CallRPCRaw("getchaintips").isArray());
        BOOST_CHECK(CallRPCRaw("getblockheader", MakeParams({bestHash, UniValue(true)})).isObject());
        BOOST_CHECK(CallRPCRaw("getblockheader", MakeParams({bestHash, UniValue(false)})).isStr());
        BOOST_CHECK(CallRPCRaw("getblock", MakeParams({bestHash, UniValue(0)})).isStr());
        BOOST_CHECK(CallRPCRaw("getblock", MakeParams({bestHash, UniValue(1)})).isObject());
        BOOST_CHECK(CallRPCRaw("getblock", MakeParams({bestHash, UniValue(2)})).isObject());
        BOOST_CHECK(CallRPCRaw("getchaintxstats").isObject());
        BOOST_CHECK(CallRPCRaw("verifychain", MakeParams({UniValue(1), UniValue(1)})).isBool());

        // Error paths
        CheckRPCThrowsAny("getblockhash");
        CheckRPCThrowsCode("getblockhash", MakeParams({UniValue(-1)}), RPC_INVALID_PARAMETER);
        CheckRPCThrowsCode("getblockhash", MakeParams({UniValue(999999)}), RPC_INVALID_PARAMETER);
        CheckRPCThrowsAny("getblockheader");
        CheckRPCThrowsAny("getblockheader", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsCode("getblockheader", MakeParams({UniValue(std::string(64, '0'))}), RPC_INVALID_ADDRESS_OR_KEY);
        CheckRPCThrowsAny("getblock");
        CheckRPCThrowsAny("getblock", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsCode("getblock", MakeParams({UniValue(std::string(64, '0'))}), RPC_INVALID_ADDRESS_OR_KEY);
        CheckRPCThrowsAny("getblockstats");
        CheckRPCThrowsAny("getblockstats", MakeParams({UniValue(999999)}));
        CheckRPCThrowsAny("getblockstats", MakeParams({UniValue(0), MakeParams({UniValue("not_a_stat")})}));
        CheckRPCThrowsAny("gettxout");
        CheckRPCThrowsAny("gettxout", MakeParams({UniValue("bad_hash"), UniValue(0)}));
        CheckRPCThrowsAny("gettxoutproof");
        CheckRPCThrowsAny("verifytxoutproof");
        CheckRPCThrowsAny("verifytxoutproof", MakeParams({UniValue("deadbeef")}));
        CheckRPCThrowsAny("preciousblock");
        CheckRPCThrowsAny("preciousblock", MakeParams({UniValue("bad_hash")}));
        CheckRPCThrowsAny("invalidateblock");
        CheckRPCThrowsCode("invalidateblock", MakeParams({UniValue(std::string(64, '0'))}), RPC_INVALID_ADDRESS_OR_KEY);
        CheckRPCThrowsAny("reconsiderblock");
        CheckRPCThrowsCode("reconsiderblock", MakeParams({UniValue(std::string(64, '0'))}), RPC_INVALID_ADDRESS_OR_KEY);
        CheckRPCThrowsAny("pruneblockchain");
        CheckRPCThrowsAny("pruneblockchain", MakeParams({UniValue(1)}));
        CheckRPCThrowsAny("scantxoutset");
        CheckRPCThrowsAny("scantxoutset", MakeParams({UniValue("invalid_action")}));
        CheckRPCThrowsAny("getchaintxstats", MakeParams({UniValue(-1)}));
        CheckRPCThrowsAny("getblockfilter");
        CheckRPCThrowsAny("getblockfilter", MakeParams({UniValue("bad_hash")}));
    }

    // Rawtransaction & PSBT RPCs (src/rpc/rawtransaction.cpp)
    {
        CKey key;
        key.MakeNewKey(true);
        CScript p2pkh = GetScriptForDestination(PKHash(key.GetPubKey()));
        UniValue decoded = CallRPCRaw("decodescript", MakeParams({UniValue(HexStr(p2pkh))}));
        BOOST_CHECK(decoded.isObject());
        BOOST_CHECK_EQUAL(decoded["type"].get_str(), "pubkeyhash");

        // Create & decode/analyze empty PSBT
        UniValue psbt = CallRPCRaw("createpsbt", MakeParams({UniValue(UniValue::VARR), UniValue(UniValue::VARR)}));
        BOOST_CHECK(psbt.isStr());
        UniValue decPsbt = CallRPCRaw("decodepsbt", MakeParams({psbt}));
        BOOST_CHECK(decPsbt.isObject());
        BOOST_CHECK(decPsbt.exists("tx"));
        UniValue anaPsbt = CallRPCRaw("analyzepsbt", MakeParams({psbt}));
        BOOST_CHECK(anaPsbt.isObject());

        // Error paths
        CheckRPCThrowsAny("decodescript");
        CheckRPCThrowsAny("decodescript", MakeParams({UniValue("zz")}));
        CheckRPCThrowsAny("createpsbt");
        CheckRPCThrowsAny("decodepsbt");
        CheckRPCThrowsAny("decodepsbt", MakeParams({UniValue("not_base64_psbt!!!")}));
        CheckRPCThrowsAny("analyzepsbt");
        CheckRPCThrowsAny("analyzepsbt", MakeParams({UniValue("not_base64_psbt!!!")}));
        CheckRPCThrowsAny("combinepsbt");
        CheckRPCThrowsAny("combinepsbt", MakeParams({UniValue(UniValue::VARR)}));
        CheckRPCThrowsAny("finalizepsbt");
        CheckRPCThrowsAny("finalizepsbt", MakeParams({UniValue("bad_psbt")}));
        CheckRPCThrowsAny("joinpsbts");
        CheckRPCThrowsAny("joinpsbts", MakeParams({UniValue(UniValue::VARR)}));
        CheckRPCThrowsAny("utxoupdatepsbt");
        CheckRPCThrowsAny("utxoupdatepsbt", MakeParams({UniValue("bad_psbt")}));
        CheckRPCThrowsAny("converttopsbt");
        CheckRPCThrowsAny("converttopsbt", MakeParams({UniValue("deadbeef")}));
        CheckRPCThrowsAny("combinerawtransaction");
        CheckRPCThrowsAny("combinerawtransaction", MakeParams({UniValue(UniValue::VARR)}));
        CheckRPCThrowsAny("signrawtransactionwithkey");
        CheckRPCThrowsAny("signrawtransactionwithkey", MakeParams({UniValue("deadbeef"), UniValue(UniValue::VARR)}));
        CheckRPCThrowsAny("testmempoolaccept");
        CheckRPCThrowsAny("testmempoolaccept", MakeParams({UniValue(UniValue::VARR)}));
        CheckRPCThrowsAny("testmempoolaccept", MakeParams({MakeParams({UniValue("deadbeef")})}));
    }

    // Mining RPCs (src/rpc/mining.cpp)
    {
        BOOST_CHECK(CallRPCRaw("getmininginfo").isObject());
        BOOST_CHECK(CallRPCRaw("getnetworkhashps").isNum());
        CheckRPCThrowsAny("prioritisetransaction");
        CheckRPCThrowsAny("prioritisetransaction", MakeParams({UniValue("bad_hash"), UniValue(0), UniValue(100)}));
        CheckRPCThrowsAny("prioritisetransaction", MakeParams({UniValue(std::string(64, '1')), UniValue(1.0), UniValue(100)}));
        CheckRPCThrowsAny("submitblock");
        CheckRPCThrowsAny("submitblock", MakeParams({UniValue("deadbeef")}));
        CheckRPCThrowsAny("submitheader");
        CheckRPCThrowsAny("submitheader", MakeParams({UniValue("deadbeef")}));
        CheckRPCThrowsAny("getblocktemplate", MakeParams({UniValue("not_an_object")}));
        CheckRPCThrowsAny("estimatesmartfee");
        CheckRPCThrowsAny("estimatesmartfee", MakeParams({UniValue(0)}));
        CheckRPCThrowsAny("estimatesmartfee", MakeParams({UniValue(6), UniValue("INVALID_MODE")}));
    }

    // Net & Mempool & Misc RPCs (src/rpc/net.cpp, mempool.cpp, misc.cpp)
    {
        BOOST_CHECK(CallRPCRaw("getnetworkinfo").isObject());
        BOOST_CHECK(CallRPCRaw("getpeerinfo").isArray());
        BOOST_CHECK(CallRPCRaw("getconnectioncount").isNum());
        BOOST_CHECK(CallRPCRaw("getnettotals").isObject());
        BOOST_CHECK(CallRPCRaw("getaddednodeinfo").isArray());
        BOOST_CHECK(CallRPCRaw("getnodeaddresses").isArray());
        CheckRPCThrowsAny("getnodeaddresses", MakeParams({UniValue(-1)}));
        CheckRPCThrowsAny("addnode");
        CheckRPCThrowsAny("addnode", MakeParams({UniValue("127.0.0.1"), UniValue("invalid_cmd")}));
        CheckRPCThrowsAny("disconnectnode");
        CheckRPCThrowsAny("disconnectnode", MakeParams({UniValue("127.0.0.1:9999")}));
        CheckRPCThrowsAny("setban");
        CheckRPCThrowsAny("setban", MakeParams({UniValue("127.0.0.1"), UniValue("bad_action")}));

        BOOST_CHECK(CallRPCRaw("getmempoolinfo").isObject());
        BOOST_CHECK(CallRPCRaw("getrawmempool", MakeParams({UniValue(false)})).isArray());
        BOOST_CHECK(CallRPCRaw("getrawmempool", MakeParams({UniValue(true)})).isObject());
        CheckRPCThrowsAny("getmempoolentry");
        CheckRPCThrowsCode("getmempoolentry", MakeParams({UniValue(std::string(64, '1'))}), RPC_INVALID_ADDRESS_OR_KEY);
        CheckRPCThrowsAny("getmempoolancestors");
        CheckRPCThrowsCode("getmempoolancestors", MakeParams({UniValue(std::string(64, '1'))}), RPC_INVALID_ADDRESS_OR_KEY);
        CheckRPCThrowsAny("getmempooldescendants");
        CheckRPCThrowsCode("getmempooldescendants", MakeParams({UniValue(std::string(64, '1'))}), RPC_INVALID_ADDRESS_OR_KEY);

        CKey key;
        key.MakeNewKey(true);
        const std::string addr = EncodeDestination(PKHash(key.GetPubKey()));
        UniValue valAddr = CallRPCRaw("validateaddress", MakeParams({UniValue(addr)}));
        BOOST_CHECK_EQUAL(valAddr["isvalid"].get_bool(), true);
        UniValue invAddr = CallRPCRaw("validateaddress", MakeParams({UniValue("not_an_address")}));
        BOOST_CHECK_EQUAL(invAddr["isvalid"].get_bool(), false);
        CheckRPCThrowsAny("validateaddress");

        UniValue msig = CallRPCRaw("createmultisig", MakeParams({UniValue(1), MakeParams({UniValue(HexStr(key.GetPubKey()))})}));
        BOOST_CHECK(msig.isObject());
        BOOST_CHECK(msig.exists("address"));
        CheckRPCThrowsAny("createmultisig");
        CheckRPCThrowsAny("createmultisig", MakeParams({UniValue(0), MakeParams({UniValue(HexStr(key.GetPubKey()))})}));
        CheckRPCThrowsAny("createmultisig", MakeParams({UniValue(2), MakeParams({UniValue(HexStr(key.GetPubKey()))})}));
        CheckRPCThrowsAny("createmultisig", MakeParams({UniValue(1), MakeParams({UniValue("not_a_pubkey")})}));

        const std::string desc = "pk(" + HexStr(key.GetPubKey()) + ")";
        UniValue descInfo = CallRPCRaw("getdescriptorinfo", MakeParams({UniValue(desc)}));
        BOOST_CHECK(descInfo.isObject());
        BOOST_CHECK(descInfo.exists("checksum"));
        CheckRPCThrowsAny("getdescriptorinfo");
        CheckRPCThrowsAny("getdescriptorinfo", MakeParams({UniValue("bad_desc()")}));
        CheckRPCThrowsAny("deriveaddresses");
        CheckRPCThrowsAny("deriveaddresses", MakeParams({UniValue("bad_desc()")}));

        BOOST_CHECK(CallRPCRaw("getmemoryinfo").isObject());
        CheckRPCThrowsAny("getmemoryinfo", MakeParams({UniValue("invalid_mode")}));
        BOOST_CHECK(CallRPCRaw("logging").isObject());
        BOOST_CHECK(CallRPCRaw("uptime").isNum());
        BOOST_CHECK(CallRPCRaw("getrpcinfo").isObject());
        BOOST_CHECK(CallRPCRaw("echo", MakeParams({UniValue("a"), UniValue("b")})).isArray());
        CheckRPCThrowsAny("verifymessage");
        CheckRPCThrowsAny("verifymessage", MakeParams({UniValue("bad_addr"), UniValue("sig"), UniValue("msg")}));
        CheckRPCThrowsAny("signmessagewithprivkey");
        CheckRPCThrowsAny("signmessagewithprivkey", MakeParams({UniValue("bad_privkey"), UniValue("msg")}));
        CheckRPCThrowsAny("setmocktime");
        CheckRPCThrowsAny("setmocktime", MakeParams({UniValue(-1)}));
    }
}

BOOST_AUTO_TEST_CASE(rpc_dfi_validation_and_errors)
{
    ScopedRpcInterfaces scopedInterfaces;
#ifdef ENABLE_WALLET
    ScopedMockWallet scopedWallet(scopedInterfaces.interfaces.chain.get());
#endif

    CKey key;
    key.MakeNewKey(true);
    const std::string validAddr = EncodeDestination(PKHash(key.GetPubKey()));
    const std::string zeroHash(64, '0');

    // Accounts RPCs (src/dfi/rpc_accounts.cpp)
    {
        BOOST_CHECK(CallRPCRaw("listaccounts").isArray());
        UniValue accPagination(UniValue::VOBJ);
        accPagination.pushKV("limit", 10);
        BOOST_CHECK(CallRPCRaw("listaccounts", MakeParams({accPagination, UniValue(true), UniValue(false), UniValue(false)})).isArray());
        BOOST_CHECK(CallRPCRaw("getaccount", MakeParams({UniValue(validAddr)})).isArray());
        BOOST_CHECK(CallRPCRaw("gettokenbalances").isArray());
        BOOST_CHECK(CallRPCRaw("gettokenbalances", MakeParams({UniValue(UniValue::VOBJ), UniValue(true), UniValue(true)})).isObject());
        BOOST_CHECK(CallRPCRaw("listcommunitybalances").isObject());
        BOOST_CHECK(CallRPCRaw("listpendingfutureswaps").isArray());
        BOOST_CHECK(CallRPCRaw("listpendingdusdswaps").isArray());
        BOOST_CHECK(CallRPCRaw("listlockedtokens").isArray());
        BOOST_CHECK(CallRPCRaw("getpendingfutureswaps", MakeParams({UniValue(validAddr)})).isObject());
        BOOST_CHECK(CallRPCRaw("getpendingdusdswaps", MakeParams({UniValue(validAddr)})).isObject());

        // Error & validation paths
        CheckRPCThrowsAny("getaccount");
        CheckRPCThrowsAny("getaccount", MakeParams({UniValue("invalid_address")}));
        CheckRPCThrowsAny("getpendingfutureswaps");
        CheckRPCThrowsAny("getpendingfutureswaps", MakeParams({UniValue("invalid_address")}));
        CheckRPCThrowsAny("getpendingdusdswaps");
        CheckRPCThrowsAny("getpendingdusdswaps", MakeParams({UniValue("invalid_address")}));
        CheckRPCThrowsAny("getlockedtokens");
        CheckRPCThrowsAny("getlockedtokens", MakeParams({UniValue("invalid_address")}));
        CheckRPCThrowsAny("listaccounthistory", MakeParams({UniValue("invalid_owner")}));
        CheckRPCThrowsAny("getaccounthistory");
        CheckRPCThrowsAny("getaccounthistory", MakeParams({UniValue("invalid_owner"), UniValue(0), UniValue(0)}));
        CheckRPCThrowsAny("accounthistorycount", MakeParams({UniValue("invalid_owner")}));
        CheckRPCThrowsAny("utxostoaccount");
        CheckRPCThrowsAny("utxostoaccount", MakeParams({UniValue("not_an_object")}));
        CheckRPCThrowsAny("accounttoaccount");
        CheckRPCThrowsAny("accounttoaccount", MakeParams({UniValue("bad_addr"), UniValue(UniValue::VOBJ)}));
        CheckRPCThrowsAny("accounttoutxos");
        CheckRPCThrowsAny("accounttoutxos", MakeParams({UniValue("bad_addr"), UniValue(UniValue::VOBJ)}));
        CheckRPCThrowsAny("sendutxosfrom");
        CheckRPCThrowsAny("sendutxosfrom", MakeParams({UniValue("bad_from"), UniValue("bad_to"), UniValue(1)}));
        CheckRPCThrowsAny("sendtokenstoaddress");
        CheckRPCThrowsAny("sendtokenstoaddress", MakeParams({UniValue(UniValue::VOBJ), UniValue(UniValue::VOBJ)}));
        CheckRPCThrowsAny("transferdomain");
        CheckRPCThrowsAny("transferdomain", MakeParams({UniValue("not_an_array")}));
        CheckRPCThrowsAny("futureswap");
        CheckRPCThrowsAny("futureswap", MakeParams({UniValue("bad_addr"), UniValue("bad_amt")}));
        CheckRPCThrowsAny("withdrawfutureswap");
        CheckRPCThrowsAny("withdrawfutureswap", MakeParams({UniValue("bad_addr"), UniValue("bad_amt")}));
        CheckRPCThrowsAny("executesmartcontract");
        CheckRPCThrowsAny("executesmartcontract", MakeParams({UniValue("unknown_sc"), UniValue("1@DFI")}));
    }

    // Vault RPCs (src/dfi/rpc_vault.cpp)
    {
        BOOST_CHECK(CallRPCRaw("listvaults").isArray());
        BOOST_CHECK(CallRPCRaw("listauctions").isArray());
        BOOST_CHECK(CallRPCRaw("getloantokens", MakeParams({UniValue(zeroHash)})).isArray());

        CheckRPCThrowsAny("getvault");
        CheckRPCThrowsAny("getvault", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsAny("getvault", MakeParams({UniValue(zeroHash)}));
        CheckRPCThrowsAny("listvaulthistory");
        CheckRPCThrowsAny("listvaulthistory", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsAny("createvault");
        CheckRPCThrowsAny("createvault", MakeParams({UniValue("invalid_addr")}));
        CheckRPCThrowsAny("closevault");
        CheckRPCThrowsAny("closevault", MakeParams({UniValue("not_a_hash"), UniValue(validAddr)}));
        CheckRPCThrowsAny("updatevault");
        CheckRPCThrowsAny("updatevault", MakeParams({UniValue("not_a_hash"), UniValue(UniValue::VOBJ)}));
        CheckRPCThrowsAny("deposittovault");
        CheckRPCThrowsAny("deposittovault", MakeParams({UniValue("not_a_hash"), UniValue(validAddr), UniValue("1@DFI")}));
        CheckRPCThrowsAny("withdrawfromvault");
        CheckRPCThrowsAny("withdrawfromvault", MakeParams({UniValue("not_a_hash"), UniValue(validAddr), UniValue("1@DFI")}));
        CheckRPCThrowsAny("placeauctionbid");
        CheckRPCThrowsAny("placeauctionbid", MakeParams({UniValue("not_a_hash"), UniValue(0), UniValue(validAddr), UniValue("1@DFI")}));
        CheckRPCThrowsAny("estimateloan");
        CheckRPCThrowsAny("estimateloan", MakeParams({UniValue("not_a_hash"), UniValue(UniValue::VOBJ)}));
        CheckRPCThrowsAny("estimatecollateral");
        CheckRPCThrowsAny("estimatecollateral", MakeParams({UniValue("bad"), UniValue(150)}));
        CheckRPCThrowsAny("estimatevault");
        CheckRPCThrowsAny("estimatevault", MakeParams({MakeParams({UniValue("bad")}), MakeParams({UniValue("bad")})}));
        CheckRPCThrowsAny("getstoredinterest");
        CheckRPCThrowsAny("getstoredinterest", MakeParams({UniValue("not_a_hash"), UniValue("DUSD")}));
        CheckRPCThrowsAny("getloantokens");
        CheckRPCThrowsAny("getloantokens", MakeParams({UniValue("not_a_hash")}));
    }

    // Loan RPCs (src/dfi/rpc_loan.cpp)
    {
        BOOST_CHECK(CallRPCRaw("listloanschemes").isArray());
        BOOST_CHECK(CallRPCRaw("listloantokens").isArray());
        BOOST_CHECK(CallRPCRaw("listcollateraltokens").isArray());
        CheckRPCThrowsAny("getloaninfo", MakeParams({UniValue("extra")}));

        CheckRPCThrowsAny("getloanscheme");
        CheckRPCThrowsAny("getloanscheme", MakeParams({UniValue("NONEXISTENT")}));
        CheckRPCThrowsAny("getloantoken");
        CheckRPCThrowsAny("getloantoken", MakeParams({UniValue("NONEXISTENT")}));
        CheckRPCThrowsAny("getcollateraltoken");
        CheckRPCThrowsAny("getcollateraltoken", MakeParams({UniValue("NONEXISTENT")}));
        CheckRPCThrowsAny("getinterest");
        CheckRPCThrowsAny("getinterest", MakeParams({UniValue("NONEXISTENT")}));
        CheckRPCThrowsAny("createloanscheme");
        CheckRPCThrowsAny("createloanscheme", MakeParams({UniValue(100), UniValue(1), UniValue("LOAN1")}));
        CheckRPCThrowsAny("updateloanscheme");
        CheckRPCThrowsAny("setdefaultloanscheme");
        CheckRPCThrowsAny("destroyloanscheme");
        CheckRPCThrowsAny("setcollateraltoken");
        CheckRPCThrowsAny("setloantoken");
        CheckRPCThrowsAny("updateloantoken");
        CheckRPCThrowsAny("takeloan");
        CheckRPCThrowsAny("paybackloan");
        CheckRPCThrowsAny("paybackwithcollateral");
    }

    // ICX Orderbook RPCs (src/dfi/rpc_icxorderbook.cpp)
    {
        BOOST_CHECK(CallRPCRaw("icx_listorders").isObject());
        CheckRPCThrowsAny("icx_getorder");
        CheckRPCThrowsAny("icx_getorder", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsAny("icx_getorder", MakeParams({UniValue(zeroHash)}));
        CheckRPCThrowsAny("icx_listhtlcs");
        CheckRPCThrowsAny("icx_listhtlcs", MakeParams({UniValue("not_an_object")}));
        CheckRPCThrowsAny("icx_createorder");
        CheckRPCThrowsAny("icx_makeoffer");
        CheckRPCThrowsAny("icx_closeoffer");
        CheckRPCThrowsAny("icx_submitdfchtlc");
        CheckRPCThrowsAny("icx_submitexthtlc");
        CheckRPCThrowsAny("icx_claimdfchtlc");
        CheckRPCThrowsAny("icx_closeorder");
    }

    // Additional DFI RPCs (tokens, poolpair, oracles, proposals, masternodes, customtx, evm)
    {
        BOOST_CHECK(CallRPCRaw("listtokens").isObject());
        BOOST_CHECK(CallRPCRaw("listpoolpairs").isObject());
        BOOST_CHECK(CallRPCRaw("listpoolshares").isObject());
        BOOST_CHECK(CallRPCRaw("listoracles").isArray());
        CheckRPCThrowsAny("listprices", MakeParams({UniValue("invalid_pagination")}));
        CheckRPCThrowsAny("listproposals", MakeParams({UniValue("invalid_type")}));
        BOOST_CHECK(CallRPCRaw("listmasternodes").isObject());
        BOOST_CHECK(CallRPCRaw("listgovs").isArray());

        CheckRPCThrowsAny("gettoken");
        CheckRPCThrowsAny("gettoken", MakeParams({UniValue("NONEXISTENT_TOKEN")}));
        CheckRPCThrowsAny("getpoolpair");
        CheckRPCThrowsAny("getpoolpair", MakeParams({UniValue("NONEXISTENT_POOL")}));
        CheckRPCThrowsAny("testpoolswap");
        CheckRPCThrowsAny("getoracledata");
        CheckRPCThrowsAny("getoracledata", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsAny("getprice");
        CheckRPCThrowsAny("getproposal");
        CheckRPCThrowsAny("getproposal", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsAny("getmasternode");
        CheckRPCThrowsAny("getmasternode", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsAny("getgov");
        CheckRPCThrowsAny("getgov", MakeParams({UniValue("UNKNOWN_GOV")}));
        CheckRPCThrowsAny("getcustomtx");
        CheckRPCThrowsAny("getcustomtx", MakeParams({UniValue("not_a_hash")}));
        CheckRPCThrowsAny("evmtx");
        CheckRPCThrowsAny("evmtx", MakeParams({UniValue("bad_addr"), UniValue(0), UniValue(1), UniValue(21000), UniValue("bad_to"), UniValue(1)}));
    }
}

BOOST_AUTO_TEST_CASE(rpc_pagination_limit_validation)
{
    struct ArgGuard {
        const std::string key;
        const int64_t prevVal;
        explicit ArgGuard(std::string k, int64_t defVal)
            : key(std::move(k)), prevVal(gArgs.GetArg(key, defVal)) {}
        ~ArgGuard() {
            gArgs.ForceSetArg(key, std::to_string(prevVal));
        }
    };

    ArgGuard guard("-rpcmaxpaginationlimit", DEFAULT_RPC_MAX_PAGINATION_LIMIT);

    auto checkInvalidParam = [](auto &&fn) {
        BOOST_CHECK_EXCEPTION(fn(), UniValue, [](const UniValue &e) {
            return e.isObject() && e["code"].getInt<int>() == RPC_INVALID_PARAMETER;
        });
    };

    // Default cap (1000000) before any ForceSetArg override
    BOOST_CHECK_EQUAL(GetMaxRPCPaginationLimit(), static_cast<size_t>(DEFAULT_RPC_MAX_PAGINATION_LIMIT));
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue{}, 100), 100U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue{}, 1000000), 1000000U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue(0), 100, true), 1000000U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue(0), 50, false), 0U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue(25), 100), 25U);
    checkInvalidParam([] { ParseRPCPaginationLimit<size_t>(UniValue(-1), 100); });
    checkInvalidParam([] { ParseRPCPaginationLimit<size_t>(UniValue(std::numeric_limits<int64_t>::min()), 100); });
    checkInvalidParam([] { ParseRPCPaginationLimit<size_t>(UniValue(1000001), 100); });

    // Custom lower cap
    gArgs.ForceSetArg("-rpcmaxpaginationlimit", "50");
    BOOST_CHECK_EQUAL(GetMaxRPCPaginationLimit(), 50U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue{}, 100), 50U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue{}, 1000000), 50U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue(0), 100, true), 50U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue(0), 20, false), 0U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue(50), 100), 50U);
    checkInvalidParam([] { ParseRPCPaginationLimit<size_t>(UniValue(51), 100); });

    // Disabled cap (0 = unlimited) and uint32_t range check
    gArgs.ForceSetArg("-rpcmaxpaginationlimit", "0");
    BOOST_CHECK_EQUAL(GetMaxRPCPaginationLimit(), 0U);
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<size_t>(UniValue(0), 100, true), std::numeric_limits<size_t>::max());
    BOOST_CHECK_EQUAL(ParseRPCPaginationLimit<uint32_t>(UniValue(0), 100, true), std::numeric_limits<uint32_t>::max());
    checkInvalidParam([] {
        ParseRPCPaginationLimit<uint32_t>(
            UniValue(static_cast<int64_t>(std::numeric_limits<uint32_t>::max()) + 1), 100);
    });

    // Negative configured cap
    gArgs.ForceSetArg("-rpcmaxpaginationlimit", "-5");
    checkInvalidParam([] { GetMaxRPCPaginationLimit(); });
}

BOOST_AUTO_TEST_CASE(rpc_getblockstats_dfi_fee_accounting)
{
    constexpr int64_t per_utxo_overhead = sizeof(COutPoint) + sizeof(uint32_t) + sizeof(bool);
    const CScript script = CScript() << OP_TRUE;
    const uint256 prevhash = uint256S("01");

    // 1. Non-DFI outputs exceeding DFI inputs and non-DFI inputs must be ignored for fee/total_out,
    //    while still counting toward utxo_size_inc.
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(COutPoint(prevhash, 0));
        mtx.vin.emplace_back(COutPoint(prevhash, 1));
        mtx.vout.emplace_back(90 * COIN, script, DCT_ID{0});
        mtx.vout.emplace_back(5000 * COIN, script, DCT_ID{1});

        CTxUndo txundo;
        txundo.vprevout.emplace_back(CTxOut(100 * COIN, script, DCT_ID{0}), 1, false);
        txundo.vprevout.emplace_back(CTxOut(20 * COIN, script, DCT_ID{2}), 1, false);

        int64_t expected_utxo_size_inc = 0;
        for (const auto& out : mtx.vout) {
            expected_utxo_size_inc += GetSerializeSize(out, PROTOCOL_VERSION) + per_utxo_overhead;
        }
        for (const auto& coin : txundo.vprevout) {
            expected_utxo_size_inc -= GetSerializeSize(coin.out, PROTOCOL_VERSION) + per_utxo_overhead;
        }

        CAmount tx_total_out = 0;
        CAmount txfee = 0;
        int64_t utxo_size_inc = 0;
        std::string err;
        BOOST_CHECK(CalculateBlockStatsTxDfi(CTransaction(mtx), &txundo, true, true, tx_total_out, txfee, utxo_size_inc, err));
        BOOST_CHECK(err.empty());
        BOOST_CHECK_EQUAL(tx_total_out, 90 * COIN);
        BOOST_CHECK_EQUAL(txfee, 10 * COIN);
        BOOST_CHECK_EQUAL(utxo_size_inc, expected_utxo_size_inc);
    }

    // 2. AccountToUtxos minted DFI outputs (index >= mintingOutputsStart) stay excluded.
    {
        CAccountToUtxosMessage msg;
        msg.mintingOutputsStart = 1;
        CDataStream metadata(DfTxMarker, SER_NETWORK, PROTOCOL_VERSION);
        metadata << static_cast<unsigned char>(CustomTxType::AccountToUtxos) << msg;
        CScript metadata_script;
        metadata_script << OP_RETURN << ToByteVector(metadata);

        CMutableTransaction mtx;
        mtx.vin.emplace_back(COutPoint(prevhash, 0));
        mtx.vout.emplace_back(0, metadata_script, DCT_ID{0});
        mtx.vout.emplace_back(50 * COIN, script, DCT_ID{0});

        CTxUndo txundo;
        txundo.vprevout.emplace_back(CTxOut(1 * COIN, script, DCT_ID{0}), 1, false);

        CAmount tx_total_out = 0;
        CAmount txfee = 0;
        int64_t utxo_size_inc = 0;
        std::string err;
        BOOST_CHECK(CalculateBlockStatsTxDfi(CTransaction(mtx), &txundo, true, true, tx_total_out, txfee, utxo_size_inc, err));
        BOOST_CHECK(err.empty());
        BOOST_CHECK_EQUAL(tx_total_out, 0);
        BOOST_CHECK_EQUAL(txfee, 1 * COIN);
    }

    // 3. Negative DFI fee returns error instead of aborting via assert.
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(COutPoint(prevhash, 0));
        mtx.vout.emplace_back(11 * COIN, script, DCT_ID{0});

        CTxUndo txundo;
        txundo.vprevout.emplace_back(CTxOut(10 * COIN, script, DCT_ID{0}), 1, false);

        CAmount tx_total_out = 0;
        CAmount txfee = 0;
        int64_t utxo_size_inc = 0;
        std::string err;
        BOOST_CHECK(!CalculateBlockStatsTxDfi(CTransaction(mtx), &txundo, true, true, tx_total_out, txfee, utxo_size_inc, err));
        BOOST_CHECK(!err.empty());
    }

    // 4. Signed int64_t overflow on DFI outputs is rejected safely.
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(COutPoint(prevhash, 0));
        mtx.vout.emplace_back(MAX_MONEY, script, DCT_ID{0});
        mtx.vout.emplace_back(1, script, DCT_ID{0});

        CAmount tx_total_out = 0;
        CAmount txfee = 0;
        int64_t utxo_size_inc = 0;
        std::string err;
        BOOST_CHECK(!CalculateBlockStatsTxDfi(CTransaction(mtx), nullptr, true, false, tx_total_out, txfee, utxo_size_inc, err));
        BOOST_CHECK(!err.empty());
    }

    // 5. Signed int64_t overflow on DFI inputs is rejected safely.
    {
        CMutableTransaction mtx;
        mtx.vin.emplace_back(COutPoint(prevhash, 0));
        mtx.vin.emplace_back(COutPoint(prevhash, 1));
        mtx.vout.emplace_back(1, script, DCT_ID{0});

        CTxUndo txundo;
        txundo.vprevout.emplace_back(CTxOut(MAX_MONEY, script, DCT_ID{0}), 1, false);
        txundo.vprevout.emplace_back(CTxOut(1, script, DCT_ID{0}), 1, false);

        CAmount tx_total_out = 0;
        CAmount txfee = 0;
        int64_t utxo_size_inc = 0;
        std::string err;
        BOOST_CHECK(!CalculateBlockStatsTxDfi(CTransaction(mtx), &txundo, true, true, tx_total_out, txfee, utxo_size_inc, err));
        BOOST_CHECK(!err.empty());
    }
}

BOOST_AUTO_TEST_CASE(rpc_setinterruptblock_empty_chain)
{
    struct InterruptAndChainGuard {
        bool prevInterrupt;
        int prevHeight;
        CBlockIndex* prevTip;
        InterruptAndChainGuard()
        {
            LOCK(cs_main);
            prevInterrupt = fInterrupt;
            prevHeight = fInterruptBlockHeight;
            prevTip = ::ChainActive().Tip();
        }
        ~InterruptAndChainGuard()
        {
            LOCK(cs_main);
            ::ChainActive().SetTip(prevTip);
            fInterrupt = prevInterrupt;
            fInterruptBlockHeight = prevHeight;
        }
    };

    InterruptAndChainGuard guard;
    {
        LOCK(cs_main);
        ::ChainActive().SetTip(nullptr);
        BOOST_REQUIRE_EQUAL(::ChainActive().Height(), -1);
        BOOST_REQUIRE(::ChainActive().Tip() == nullptr);
        fInterrupt = false;
        fInterruptBlockHeight = 0;
    }

    const UniValue res = CallRPCRaw("setinterruptblock", MakeParams({UniValue(10)}));
    BOOST_CHECK(res.isNull());
    {
        LOCK(cs_main);
        BOOST_CHECK(fInterrupt);
        BOOST_CHECK_EQUAL(fInterruptBlockHeight, 10);
    }

    // Negative height remains valid in setinterruptblock to disable interruption.
    const UniValue resDisable = CallRPCRaw("setinterruptblock", MakeParams({UniValue(-1)}));
    BOOST_CHECK(resDisable.isNull());
    {
        LOCK(cs_main);
        BOOST_CHECK(fInterrupt);
        BOOST_CHECK_EQUAL(fInterruptBlockHeight, -1);
    }
}

#ifdef ENABLE_WALLET
BOOST_FIXTURE_TEST_CASE(rpc_govheight_rejects_negative_height, TestChain100Setup)
{
    ScopedRpcInterfaces scopedInterfaces;
    ScopedMockWallet scopedWallet(scopedInterfaces.interfaces.chain.get());

    // Ensure chain is not considered to be in Initial Block Download.
    {
        LOCK(cs_main);
        BOOST_REQUIRE(!::ChainstateActive().IsInitialBlockDownload());
    }

    CheckRPCThrowsCode("setgovheight", MakeParams({UniValue(UniValue::VOBJ), UniValue(-1)}), RPC_INVALID_PARAMETER);
    CheckRPCThrowsCode("setgovheight", MakeParams({UniValue(UniValue::VOBJ), UniValue(-100)}), RPC_INVALID_PARAMETER);
    CheckRPCThrowsCode("unsetgovheight", MakeParams({UniValue(UniValue::VOBJ), UniValue(-1)}), RPC_INVALID_PARAMETER);
    CheckRPCThrowsCode("unsetgovheight", MakeParams({UniValue(UniValue::VOBJ), UniValue(-100)}), RPC_INVALID_PARAMETER);
}
#endif

BOOST_AUTO_TEST_SUITE_END()
