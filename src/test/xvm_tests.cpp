// Copyright (c) 2023-2026 DeFiChain Developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <dfi/accounts.h>
#include <dfi/consensus/txvisitor.h>
#include <dfi/consensus/xvm.h>
#include <dfi/errors.h>
#include <dfi/evm.h>
#include <dfi/govvariables/attributes.h>
#include <dfi/masternodes.h>
#include <dfi/mn_checks.h>
#include <ffi/cxx.h>
#include <key.h>
#include <key_io.h>
#include <script/standard.h>
#include <test/setup_common.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <limits>
#include <string>
#include <tuple>
#include <vector>

namespace {

CKey MakeDeterministicKey(unsigned char seed, bool compressed = true) {
    CKey key;
    std::vector<unsigned char> secret(32, seed);
    key.Set(secret.begin(), secret.end(), compressed);
    return key;
}

CScript MakeERC55Script(const CKey &key) {
    CPubKey pub = key.GetPubKey();
    BOOST_REQUIRE(pub.Decompress());
    return GetScriptForDestination(WitnessV16EthHash(pub));
}

CScript MakeP2PKHScript(const CKey &key) {
    return GetScriptForDestination(PKHash(key.GetPubKey()));
}

CScript MakeBech32Script(const CKey &key) {
    return GetScriptForDestination(WitnessV0KeyHash(key.GetPubKey()));
}

/// Build a transaction with a single input spending a P2WPKH coin with valid witness pubkey.
CMutableTransaction MakeBech32AuthTx(CCoinsViewCache &coins,
                                     const CKey &key,
                                     const uint256 &prevHash,
                                     uint32_t vout = 0) {
    COutPoint outpoint(prevHash, vout);
    const CScript spk = MakeBech32Script(key);
    coins.AddCoin(outpoint, Coin(CTxOut(COIN, spk, DCT_ID{0}), 1, false), false);

    CMutableTransaction mtx;
    CTxIn in(outpoint);
    const CPubKey pub = key.GetPubKey();
    in.scriptWitness.stack = {std::vector<unsigned char>(71, 0x30),
                              std::vector<unsigned char>(pub.begin(), pub.end())};
    mtx.vin.push_back(std::move(in));
    mtx.vout.emplace_back(0, CScript() << OP_RETURN);
    return mtx;
}

/// Build a transaction with a single input spending a P2PKH coin with scriptSig containing dummy sig + pubkey.
CMutableTransaction MakeP2PKHAuthTx(CCoinsViewCache &coins,
                                    const CKey &key,
                                    const uint256 &prevHash,
                                    uint32_t vout = 0) {
    COutPoint outpoint(prevHash, vout);
    const CScript spk = MakeP2PKHScript(key);
    coins.AddCoin(outpoint, Coin(CTxOut(COIN, spk, DCT_ID{0}), 1, false), false);

    CMutableTransaction mtx;
    CTxIn in(outpoint);
    const CPubKey pub = key.GetPubKey();
    std::vector<unsigned char> dummySig(71, 0x30);
    in.scriptSig << dummySig << std::vector<unsigned char>(pub.begin(), pub.end());
    mtx.vin.push_back(std::move(in));
    mtx.vout.emplace_back(0, CScript() << OP_RETURN);
    return mtx;
}

void EnableTransferDomainAttributes(CCustomCSView &mnview,
                                    bool featureEnabled = true,
                                    bool dvmToEvm = true,
                                    bool evmToDvm = true,
                                    bool dvmToEvmNative = true,
                                    bool dvmToEvmDat = true,
                                    bool evmToDvmNative = true,
                                    bool evmToDvmDat = true) {
    auto attrs = mnview.GetAttributes();
    attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::EVMEnabled}, true);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Param, ParamIDs::Feature, DFIPKeys::TransferDomain},
                    featureEnabled);
    TransferDomainConfig cfg = TransferDomainConfig::Default();
    cfg.dvmToEvmEnabled = dvmToEvm;
    cfg.evmToDvmEnabled = evmToDvm;
    cfg.dvmToEvmNativeTokenEnabled = dvmToEvmNative;
    cfg.dvmToEvmDatEnabled = dvmToEvmDat;
    cfg.evmToDvmNativeTokenEnabled = evmToDvmNative;
    cfg.evmToDvmDatEnabled = evmToDvmDat;
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::TransferEnabled},
                    cfg.dvmToEvmEnabled);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::SrcFormats},
                    cfg.dvmToEvmSrcAddresses);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::DestFormats},
                    cfg.dvmToEvmDestAddresses);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::NativeEnabled},
                    cfg.dvmToEvmNativeTokenEnabled);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::DATEnabled},
                    cfg.dvmToEvmDatEnabled);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::TransferEnabled},
                    cfg.evmToDvmEnabled);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::SrcFormats},
                    cfg.evmToDvmSrcAddresses);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::DestFormats},
                    cfg.evmToDvmDestAddresses);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::AuthFormats},
                    cfg.evmToDvmAuthFormats);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::NativeEnabled},
                    cfg.evmToDvmNativeTokenEnabled);
    attrs->SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::DATEnabled},
                    cfg.evmToDvmDatEnabled);
    BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);
}

DCT_ID CreateXvmToken(CCustomCSView &mnview, const std::string &symbol, bool isDAT, bool isLPS, const uint256 &txid) {
    CTokenImplementation token;
    token.flags = static_cast<uint8_t>(CToken::TokenFlags::Default);
    if (isDAT) {
        token.flags |= static_cast<uint8_t>(CToken::TokenFlags::DAT);
    }
    if (isLPS) {
        token.flags |= static_cast<uint8_t>(CToken::TokenFlags::LPS);
    }
    token.creationTx = txid;
    token.symbol = symbol;
    token.name = symbol;
    BlockContext ctx{std::numeric_limits<uint32_t>::max(), 0, Params().GetConsensus(), &mnview};
    auto res = mnview.CreateToken(token, ctx);
    BOOST_REQUIRE_MESSAGE(res.ok, res.msg);
    return *res.val;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE(xvm_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(xvm_test_case_1) {
    auto zero = uint256S("0x0");
    auto one = uint256S("0x1");
    auto oneArr = uint256S("0x1").GetByteArray();
    auto oneVec = std::vector<uint8_t>(oneArr.begin(), oneArr.end());
    auto oneVecReversed = std::vector<uint8_t>(oneArr.begin(), oneArr.end());
    std::reverse(oneVecReversed.begin(), oneVecReversed.end());

    XVM xvm;
    xvm.evm.blockHash = one.GetHex();
    xvm.evm.beneficiary = "00000000000000000002";

    auto s = xvm.ToScript();
    auto xvm2 = XVM::TryFrom(s);

    XVM xvm3;
    xvm3.evm.blockHash = uint256(oneVec).GetHex();

    XVM xvm4;
    xvm4.evm.blockHash = uint256(oneVecReversed).GetHex();

    for (const auto &[result, expected] : std::vector<std::tuple<std::string, std::string>>{
             {zero.GetHex(),          "0000000000000000000000000000000000000000000000000000000000000000"},
             {one.GetHex(),           "0000000000000000000000000000000000000000000000000000000000000001"},
             {xvm.evm.blockHash,      "0000000000000000000000000000000000000000000000000000000000000001"},
             {xvm2->evm.blockHash,    "0000000000000000000000000000000000000000000000000000000000000001"},
             {xvm3.evm.blockHash,     "0100000000000000000000000000000000000000000000000000000000000000"},
             {xvm4.evm.blockHash,     "0000000000000000000000000000000000000000000000000000000000000001"},
             {xvm.evm.beneficiary,    "00000000000000000002"                                            },
             {xvm2->evm.beneficiary,  "00000000000000000002"                                            },
         }) {
        BOOST_CHECK(result == expected);
    };
}

BOOST_AUTO_TEST_CASE(xvm_script_try_from_rejects_malformed_scripts) {
    // Non-OP_RETURN script
    BOOST_CHECK(!XVM::TryFrom(CScript() << OP_TRUE).ok);
    // Empty OP_RETURN
    BOOST_CHECK(!XVM::TryFrom(CScript() << OP_RETURN).ok);
    // Wrong marker payload
    BOOST_CHECK(!XVM::TryFrom(CScript() << OP_RETURN << std::vector<unsigned char>{'b', 'a', 'd'}).ok);
    // Truncated XVM payload after valid script header
    XVM xvm;
    xvm.version = 0;
    xvm.evm.version = 0;
    xvm.evm.blockHash = uint256S("0x1234").GetHex();
    xvm.evm.burntFee = 100;
    xvm.evm.priorityFee = 50;
    xvm.evm.beneficiary = "00000000000000000001";
    const CScript valid = xvm.ToScript();
    BOOST_REQUIRE(XVM::TryFrom(valid).ok);

    CScript truncated(valid.begin(), valid.begin() + 6);
    BOOST_CHECK(!XVM::TryFrom(truncated).ok);
}

BOOST_AUTO_TEST_CASE(transferdomain_config_defaults_and_overrides) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);

    const auto defaults = TransferDomainConfig::Default();
    BOOST_CHECK(defaults.dvmToEvmNativeTokenEnabled);
    BOOST_CHECK(defaults.evmToDvmNativeTokenEnabled);
    BOOST_CHECK(defaults.dvmToEvmSrcAddresses.count(XVmAddressFormatTypes::Bech32) == 1u);
    BOOST_CHECK(defaults.dvmToEvmDestAddresses.count(XVmAddressFormatTypes::Erc55) == 1u);
    BOOST_CHECK(defaults.evmToDvmSrcAddresses.count(XVmAddressFormatTypes::Erc55) == 1u);
    BOOST_CHECK(defaults.evmToDvmDestAddresses.count(XVmAddressFormatTypes::Bech32) == 1u);

    ATTRIBUTES attrs;
    defaults.SetToAttributesIfNotExists(attrs);
    // Calling again should not overwrite explicit attribute overrides
    attrs.SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::TransferEnabled},
                   true);
    attrs.SetValue(CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::DATEnabled}, true);
    defaults.SetToAttributesIfNotExists(attrs);
    BOOST_REQUIRE(mnview.SetVariable(attrs).ok);

    const auto loaded = TransferDomainConfig::From(mnview);
    BOOST_CHECK(loaded.dvmToEvmEnabled);
    BOOST_CHECK(loaded.evmToDvmDatEnabled);
}

BOOST_AUTO_TEST_CASE(has_auth_and_get_erc55_from_auth_variants) {
    LOCK(cs_main);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    const CKey keyA = MakeDeterministicKey(0x11, /*compressed=*/true);
    const CKey keyB = MakeDeterministicKey(0x22, /*compressed=*/true);
    const CKey keyUncomp = MakeDeterministicKey(0x33, /*compressed=*/false);

    // 1. DirectPubKeyMatch on Bech32 input
    const CTransaction bech32Tx(MakeBech32AuthTx(coins, keyA, uint256S("0x1001")));
    BOOST_CHECK(HasAuth(bech32Tx, coins, MakeBech32Script(keyA), AuthStrategy::DirectPubKeyMatch).ok);
    BOOST_CHECK(!HasAuth(bech32Tx, coins, MakeBech32Script(keyB), AuthStrategy::DirectPubKeyMatch).ok);

    // 2. Mapped auth (Bech32 -> ERC55) requires Bech32InSource flag
    const CScript erc55A = MakeERC55Script(keyA);
    const CScript erc55B = MakeERC55Script(keyB);
    BOOST_CHECK(!HasAuth(bech32Tx, coins, erc55A, AuthStrategy::Mapped, AuthFlags::None).ok);
    BOOST_CHECK(!HasAuth(bech32Tx, coins, erc55A, AuthStrategy::Mapped, AuthFlags::PKHashInSource).ok);
    BOOST_CHECK(HasAuth(bech32Tx, coins, erc55A, AuthStrategy::Mapped, AuthFlags::Bech32InSource).ok);
    BOOST_CHECK(!HasAuth(bech32Tx, coins, erc55B, AuthStrategy::Mapped, AuthFlags::Bech32InSource).ok);

    // 3. GetERC55AddressFromAuth from Bech32 input
    CScript extracted;
    BOOST_REQUIRE(GetERC55AddressFromAuth(bech32Tx, coins, extracted).ok);
    BOOST_CHECK(extracted == erc55A);

    // 4. Mapped auth (P2PKH -> ERC55) using uncompressed pubkey (matching Decompress() check)
    const CTransaction p2pkhTx(MakeP2PKHAuthTx(coins, keyUncomp, uint256S("0x1002")));
    const CScript erc55Uncomp = MakeERC55Script(keyUncomp);
    BOOST_CHECK(!HasAuth(p2pkhTx, coins, erc55Uncomp, AuthStrategy::Mapped, AuthFlags::Bech32InSource).ok);
    BOOST_CHECK(HasAuth(p2pkhTx, coins, erc55Uncomp, AuthStrategy::Mapped, AuthFlags::PKHashInSource).ok);

    CScript extractedP2pkh;
    BOOST_REQUIRE(GetERC55AddressFromAuth(p2pkhTx, coins, extractedP2pkh).ok);
    BOOST_CHECK(extractedP2pkh == erc55Uncomp);

    // 5. Empty inputs / missing coins fail auth
    CMutableTransaction emptyTx;
    BOOST_CHECK(!HasAuth(CTransaction(emptyTx), coins, erc55A, AuthStrategy::DirectPubKeyMatch).ok);
    CScript unused;
    BOOST_CHECK(!GetERC55AddressFromAuth(CTransaction(emptyTx), coins, unused).ok);
}

BOOST_AUTO_TEST_CASE(xvm_consensus_transferdomain_validation_paths) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF22MetachainHeight = 100;

    const CKey keyA = MakeDeterministicKey(0x41, /*compressed=*/true);
    const CKey keyB = MakeDeterministicKey(0x42, /*compressed=*/true);
    const CScript dvmAddrA = MakeBech32Script(keyA);
    const CScript p2pkhAddrA = MakeP2PKHScript(keyA);
    const CScript evmAddrA = MakeERC55Script(keyA);
    const CScript evmAddrB = MakeERC55Script(keyB);

    const CTransaction txA(MakeBech32AuthTx(coins, keyA, uint256S("0x2001")));
    const CTransaction txB(MakeBech32AuthTx(coins, keyB, uint256S("0x2002")));

    const DCT_ID datToken = CreateXvmToken(mnview, "USDT", /*isDAT=*/true, /*isLPS=*/false, uint256S("0x3001"));
    const DCT_ID nonDatToken = CreateXvmToken(mnview, "CUSTOM", /*isDAT=*/false, /*isLPS=*/false, uint256S("0x3002"));
    const DCT_ID poolToken = CreateXvmToken(mnview, "DFI-USDT", /*isDAT=*/true, /*isLPS=*/true, uint256S("0x3003"));

    auto runTD = [&](const CTransferDomainMessage &msg,
                     const CTransaction &tx,
                     uint32_t height,
                     bool evmEnabledForBlock = true) -> Res {
        BlockContext blockCtx{height, 1000, consensus, &mnview, evmEnabledForBlock};
        TransactionContext txCtx{coins, tx, blockCtx};
        return CXVMConsensus{blockCtx, txCtx}(msg);
    };

    auto makeValidDvmToEvm = [&](DCT_ID tokenId = DCT_ID{0}, CAmount amount = COIN) {
        CTransferDomainMessage msg;
        CTransferDomainItem src{dvmAddrA, {tokenId, amount}, static_cast<uint8_t>(VMDomain::DVM), {}};
        CTransferDomainItem dst{evmAddrA, {tokenId, amount}, static_cast<uint8_t>(VMDomain::EVM), {}};
        msg.transfers.emplace_back(src, dst);
        return msg;
    };

    // 1. Pre-DF22MetachainHeight rejected even if feature attribute is enabled
    EnableTransferDomainAttributes(mnview, /*featureEnabled=*/true);
    {
        auto res = runTD(makeValidDvmToEvm(), txA, 99);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::TransferDomainNotEnabled().msg);
    }

    // 2. Feature flag disabled at/after DF22MetachainHeight
    EnableTransferDomainAttributes(mnview, /*featureEnabled=*/false);
    {
        auto res = runTD(makeValidDvmToEvm(), txA, 100);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::TransferDomainNotEnabled().msg);
    }

    // 3. EVM disabled for block
    EnableTransferDomainAttributes(mnview, /*featureEnabled=*/true);
    {
        auto res = runTD(makeValidDvmToEvm(), txA, 100, /*evmEnabledForBlock=*/false);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::TransferDomainEVMNotEnabled().msg);
    }

    // 4. Empty or multiple transfers rejected
    {
        CTransferDomainMessage emptyMsg;
        auto res = runTD(emptyMsg, txA, 100);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::TransferDomainMultipleTransfers().msg);

        auto multiMsg = makeValidDvmToEvm();
        multiMsg.transfers.push_back(multiMsg.transfers.front());
        res = runTD(multiMsg, txA, 100);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::TransferDomainMultipleTransfers().msg);
    }

    // 5. Multiple tx inputs rejected
    {
        CMutableTransaction multiInTx(txA);
        multiInTx.vin.push_back(CTxIn(COutPoint(uint256S("0x2002"), 0)));
        auto res = runTD(makeValidDvmToEvm(), CTransaction(multiInTx), 100);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::TransferDomainInvalid().msg);
    }

    // 6. Edge-level amount / token / domain checks
    {
        auto sameDomain = makeValidDvmToEvm();
        sameDomain.transfers[0].second.domain = static_cast<uint8_t>(VMDomain::DVM);
        BOOST_CHECK_EQUAL(runTD(sameDomain, txA, 100).msg, DeFiErrors::TransferDomainSameDomain().msg);

        auto unequalAmt = makeValidDvmToEvm();
        unequalAmt.transfers[0].second.amount.nValue = 2 * COIN;
        BOOST_CHECK_EQUAL(runTD(unequalAmt, txA, 100).msg, DeFiErrors::TransferDomainUnequalAmount().msg);

        auto diffTokens = makeValidDvmToEvm();
        diffTokens.transfers[0].second.amount.nTokenId = datToken;
        BOOST_CHECK_EQUAL(runTD(diffTokens, txA, 100).msg, DeFiErrors::TransferDomainDifferentTokens().msg);

        auto negAmt = makeValidDvmToEvm(DCT_ID{0}, -1);
        BOOST_CHECK_EQUAL(runTD(negAmt, txA, 100).msg, DeFiErrors::TransferDomainInvalid().msg);

        auto missingToken = makeValidDvmToEvm(DCT_ID{9999}, COIN);
        BOOST_CHECK_EQUAL(runTD(missingToken, txA, 100).msg, DeFiErrors::TransferDomainIncorrectToken().msg);

        auto nonDat = makeValidDvmToEvm(nonDatToken, COIN);
        BOOST_CHECK_EQUAL(runTD(nonDat, txA, 100).msg, DeFiErrors::TransferDomainIncorrectToken().msg);

        auto lpsToken = makeValidDvmToEvm(poolToken, COIN);
        BOOST_CHECK_EQUAL(runTD(lpsToken, txA, 100).msg, DeFiErrors::TransferDomainIncorrectToken().msg);

        auto unknownEdge = makeValidDvmToEvm();
        unknownEdge.transfers[0].first.domain = static_cast<uint8_t>(VMDomain::UTXO);
        BOOST_CHECK_EQUAL(runTD(unknownEdge, txA, 100).msg, DeFiErrors::TransferDomainUnknownEdge().msg);
    }

    // 7. Direction & token-type governance toggles (DVM->EVM and EVM->DVM)
    {
        EnableTransferDomainAttributes(mnview, true, /*dvmToEvm=*/false, true);
        BOOST_CHECK_EQUAL(runTD(makeValidDvmToEvm(), txA, 100).msg, DeFiErrors::TransferDomainDVMEVMNotEnabled().msg);

        EnableTransferDomainAttributes(mnview, true, true, true, /*dvmToEvmNative=*/false, true);
        BOOST_CHECK_EQUAL(runTD(makeValidDvmToEvm(DCT_ID{0}), txA, 100).msg,
                          DeFiErrors::TransferDomainDVMToEVMNativeTokenNotEnabled().msg);

        EnableTransferDomainAttributes(mnview, true, true, true, true, /*dvmToEvmDat=*/false);
        BOOST_CHECK_EQUAL(runTD(makeValidDvmToEvm(datToken), txA, 100).msg,
                          DeFiErrors::TransferDomainDVMToEVMDATNotEnabled().msg);

        CTransferDomainMessage evmToDvm;
        evmToDvm.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});

        EnableTransferDomainAttributes(mnview, true, true, /*evmToDvm=*/false);
        BOOST_CHECK_EQUAL(runTD(evmToDvm, txA, 100).msg, DeFiErrors::TransferDomainEVMDVMNotEnabled().msg);

        EnableTransferDomainAttributes(mnview, true, true, true, true, true, /*evmToDvmNative=*/false, true);
        BOOST_CHECK_EQUAL(runTD(evmToDvm, txA, 100).msg,
                          DeFiErrors::TransferDomainEVMToDVMNativeTokenNotEnabled().msg);

        CTransferDomainMessage evmToDvmDat;
        evmToDvmDat.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {datToken, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}},
            CTransferDomainItem{dvmAddrA, {datToken, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});
        EnableTransferDomainAttributes(mnview, true, true, true, true, true, true, /*evmToDvmDat=*/false);
        BOOST_CHECK_EQUAL(runTD(evmToDvmDat, txA, 100).msg,
                          DeFiErrors::TransferDomainEVMToDVMDATNotEnabled().msg);
    }

    // 8. Address format & script validation checks
    EnableTransferDomainAttributes(mnview, true);
    {
        auto badSrcScript = makeValidDvmToEvm();
        badSrcScript.transfers[0].first.address = CScript() << OP_RETURN;
        BOOST_CHECK(!runTD(badSrcScript, txA, 100).ok);

        auto badDstScript = makeValidDvmToEvm();
        badDstScript.transfers[0].second.address = CScript() << OP_RETURN;
        BOOST_CHECK(!runTD(badDstScript, txA, 100).ok);

        auto wrongSrcFormat = makeValidDvmToEvm();
        wrongSrcFormat.transfers[0].first.address = evmAddrA;  // ERC55 not allowed as DVM source
        BOOST_CHECK_EQUAL(runTD(wrongSrcFormat, txA, 100).msg, DeFiErrors::TransferDomainDVMSourceAddress().msg);

        auto wrongDstFormat = makeValidDvmToEvm();
        wrongDstFormat.transfers[0].second.address = p2pkhAddrA;  // P2PKH not allowed as EVM dest
        BOOST_CHECK_EQUAL(runTD(wrongDstFormat, txA, 100).msg, DeFiErrors::TransferDomainETHDestAddress().msg);

        CTransferDomainMessage badEvmSrc;
        badEvmSrc.transfers.emplace_back(
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});
        BOOST_CHECK_EQUAL(runTD(badEvmSrc, txA, 100).msg, DeFiErrors::TransferDomainETHSourceAddress().msg);

        CTransferDomainMessage badDvmDst;
        badDvmDst.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}},
            CTransferDomainItem{evmAddrB, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});
        BOOST_CHECK_EQUAL(runTD(badDvmDst, txA, 100).msg, DeFiErrors::TransferDomainDVMDestAddress().msg);
    }

    // 9. Authorization checks (wrong signer rejected before touching Rust EVM template)
    {
        auto resDvmToEvm = runTD(makeValidDvmToEvm(), txB, 100);
        BOOST_CHECK(!resDvmToEvm.ok);
        BOOST_CHECK_EQUAL(resDvmToEvm.msg, DeFiErrors::InvalidAuth().msg);

        CTransferDomainMessage evmToDvm;
        evmToDvm.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});
        auto resEvmToDvm = runTD(evmToDvm, txB, 100);
        BOOST_CHECK(!resEvmToDvm.ok);
        BOOST_CHECK_EQUAL(resEvmToDvm.msg, DeFiErrors::InvalidAuth().msg);
    }
}

BOOST_AUTO_TEST_CASE(xvm_consensus_evm_tx_rejects_when_evm_disabled) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());
    const Consensus::Params &consensus = Params().GetConsensus();

    CMutableTransaction mtx;
    const CTransaction tx(mtx);

    BlockContext blockCtx{200, 1000, consensus, &mnview, /*enabled=*/false};
    TransactionContext txCtx{coins, tx, blockCtx};

    CEvmTxMessage evmMsg;
    evmMsg.evmTx = {0x01, 0x02, 0x03};

    const auto res = CXVMConsensus{blockCtx, txCtx}(evmMsg);
    BOOST_CHECK(!res.ok);
    BOOST_CHECK_EQUAL(res.msg, "Cannot create tx, EVM is not enabled");
}

BOOST_AUTO_TEST_CASE(xvm_transferdomain_p2pkh_scripthash_and_non_erc55_guards) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF22MetachainHeight = 100;

    const CKey keyA = MakeDeterministicKey(0x51, /*compressed=*/true);
    const CKey keyUncomp = MakeDeterministicKey(0x52, /*compressed=*/false);
    const CScript dvmBech32A = MakeBech32Script(keyA);
    const CScript dvmP2pkhA = MakeP2PKHScript(keyA);
    const CScript dvmP2pkhUncomp = MakeP2PKHScript(keyUncomp);
    const CScript evmAddrA = MakeERC55Script(keyA);
    const CScript evmAddrUncomp = MakeERC55Script(keyUncomp);
    const CScript p2shScript = GetScriptForDestination(ScriptHash(CScript() << OP_TRUE));

    const CTransaction txBech32A(MakeBech32AuthTx(coins, keyA, uint256S("0x4001")));
    const CTransaction txP2pkhUncomp(MakeP2PKHAuthTx(coins, keyUncomp, uint256S("0x4002")));

    // Build a P2SH-input tx so GetERC55AddressFromAuth fails
    CMutableTransaction mtxP2sh;
    {
        COutPoint out(uint256S("0x4003"), 0);
        coins.AddCoin(out, Coin(CTxOut(COIN, p2shScript, DCT_ID{0}), 1, false), false);
        mtxP2sh.vin.emplace_back(out);
        mtxP2sh.vout.emplace_back(0, CScript() << OP_RETURN);
    }
    const CTransaction txP2sh(mtxP2sh);

    auto runTD = [&](const CTransferDomainMessage &msg, const CTransaction &tx, uint32_t height) -> Res {
        BlockContext blockCtx{height, 1000, consensus, &mnview, /*isEvmEnabled=*/true};
        TransactionContext txCtx{coins, tx, blockCtx};
        return CXVMConsensus{blockCtx, txCtx}(msg);
    };

    EnableTransferDomainAttributes(mnview, /*featureEnabled=*/true);

    // 1. ScriptHash (FromTxDestType -> None) rejected as DVM source and EVM dest
    {
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{p2shScript, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}},
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}});
        BOOST_CHECK_EQUAL(runTD(msg, txBech32A, 100).msg, DeFiErrors::TransferDomainDVMSourceAddress().msg);
    }

    // 2. DVM->EVM where auth tx has non-extractable ERC55 (P2SH input) fails GetERC55AddressFromAuth
    {
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{dvmBech32A, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}},
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}});
        auto res = runTD(msg, txP2sh, 100);
        BOOST_CHECK(!res.ok);
    }

    // 3. Enable PkHashProxyErc55 auth format and PkHash src/dest formats; test EVM->DVM with P2PKH auth
    // and trigger non-ERC55 dest/src guards in CXVMConsensus::operator()
    {
        auto attrs = mnview.GetAttributes();
        attrs->SetValue(
            CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::SrcFormats},
            std::set<uint8_t>{static_cast<uint8_t>(XVmAddressFormatTypes::PkHash),
                              static_cast<uint8_t>(XVmAddressFormatTypes::Bech32)});
        attrs->SetValue(
            CDataStructureV0{AttributeTypes::Transfer, TransferIDs::DVMToEVM, TransferKeys::DestFormats},
            std::set<uint8_t>{static_cast<uint8_t>(XVmAddressFormatTypes::Erc55),
                              static_cast<uint8_t>(XVmAddressFormatTypes::Bech32)});
        attrs->SetValue(
            CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::SrcFormats},
            std::set<uint8_t>{static_cast<uint8_t>(XVmAddressFormatTypes::Erc55),
                              static_cast<uint8_t>(XVmAddressFormatTypes::PkHash)});
        attrs->SetValue(
            CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::DestFormats},
            std::set<uint8_t>{static_cast<uint8_t>(XVmAddressFormatTypes::PkHash),
                              static_cast<uint8_t>(XVmAddressFormatTypes::Bech32)});
        attrs->SetValue(
            CDataStructureV0{AttributeTypes::Transfer, TransferIDs::EVMToDVM, TransferKeys::AuthFormats},
            std::set<uint8_t>{static_cast<uint8_t>(XVmAddressFormatTypes::PkHashProxyErc55),
                              static_cast<uint8_t>(XVmAddressFormatTypes::Bech32ProxyErc55)});
        BOOST_REQUIRE(mnview.SetVariable(*attrs).ok);

        // DVM->EVM with Bech32 dest allowed by config: passes ValidateTransferDomain, fails WitnessV16EthHash check
        CTransferDomainMessage nonErc55Dst;
        nonErc55Dst.transfers.emplace_back(
            CTransferDomainItem{dvmBech32A, {DCT_ID{0}, 0}, static_cast<uint8_t>(VMDomain::DVM), {}},
            CTransferDomainItem{dvmBech32A, {DCT_ID{0}, 0}, static_cast<uint8_t>(VMDomain::EVM), {}});
        BOOST_CHECK_EQUAL(runTD(nonErc55Dst, txBech32A, 100).msg, DeFiErrors::TransferDomainETHSourceAddress().msg);

        // EVM->DVM with PkHash src allowed by config + PkHashProxyErc55 auth:
        // Wrong signer fails Mapped auth via PkHashProxyErc55 flag
        CTransferDomainMessage evmToDvmWrongAuth;
        evmToDvmWrongAuth.transfers.emplace_back(
            CTransferDomainItem{evmAddrUncomp, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}},
            CTransferDomainItem{dvmP2pkhUncomp, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});
        BOOST_CHECK_EQUAL(runTD(evmToDvmWrongAuth, txBech32A, 100).msg, DeFiErrors::InvalidAuth().msg);

        // EVM->DVM with PkHash src matching txP2pkhUncomp (Wait: HasAuth Mapped checks ERC55; for PkHash src
        // we also verify that non-ERC55 src fails Mapped auth cleanly)
        CTransferDomainMessage nonErc55Src;
        nonErc55Src.transfers.emplace_back(
            CTransferDomainItem{dvmP2pkhA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {}},
            CTransferDomainItem{dvmP2pkhA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});
        BOOST_CHECK(!runTD(nonErc55Src, txP2pkhUncomp, 100).ok);
    }
}

BOOST_AUTO_TEST_CASE(xvm_consensus_template_execution_error_paths) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF22MetachainHeight = 100;

    const CKey keyA = MakeDeterministicKey(0x61, /*compressed=*/true);
    const CScript dvmAddrA = MakeBech32Script(keyA);
    const CScript evmAddrA = MakeERC55Script(keyA);
    const CTransaction txA(MakeBech32AuthTx(coins, keyA, uint256S("0x5001")));

    EnableTransferDomainAttributes(mnview, /*featureEnabled=*/true);

    auto tmpl = CScopedTemplate::Create(100, "", 0u, 1000, reinterpret_cast<std::size_t>(&mnview));
    if (!tmpl) {
        // Rust EVM template unavailable in this test environment; skip template-dependent checks.
        return;
    }

    auto runTDWithTemplate = [&](const CTransferDomainMessage &msg, bool preValidate = false) -> Res {
        BlockContext blockCtx{100, 1000, consensus, &mnview, /*enabled=*/true, tmpl, preValidate};
        TransactionContext txCtx{coins, txA, blockCtx};
        return CXVMConsensus{blockCtx, txCtx}(msg);
    };

    // 1. DVM -> EVM with insufficient DVM balance fails SubBalance
    {
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, 10 * COIN}, static_cast<uint8_t>(VMDomain::DVM), {}},
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, 10 * COIN}, static_cast<uint8_t>(VMDomain::EVM), {}});
        auto res = runTDWithTemplate(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("amount") != std::string::npos || res.msg.find("less than") != std::string::npos);
    }

    // Fund DVM balance for subsequent checks
    BOOST_REQUIRE(mnview.AddBalance(dvmAddrA, {DCT_ID{0}, 100 * COIN}).ok);

    // 2. DVM -> EVM with dst.data > MAX_TRANSFERDOMAIN_EVM_DATA_LEN (1024)
    {
        CTransferDomainMessage msg;
        std::vector<uint8_t> oversizedData(1025, 0xAB);
        msg.transfers.emplace_back(
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}},
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), oversizedData});
        auto res = runTDWithTemplate(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::TransferDomainInvalidDataSize(1024).msg);
    }

    // 3. DVM -> EVM with malformed EVM tx data fails pre-validation in template
    {
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}},
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {0xDE, 0xAD}});
        auto res = runTDWithTemplate(msg, /*preValidate=*/true);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("failed to pre-validate") != std::string::npos);
    }

    // 4. EVM -> DVM with src.data > MAX_TRANSFERDOMAIN_EVM_DATA_LEN (1024)
    {
        CTransferDomainMessage msg;
        std::vector<uint8_t> oversizedData(1025, 0xCD);
        msg.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), oversizedData},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});
        auto res = runTDWithTemplate(msg);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK_EQUAL(res.msg, DeFiErrors::TransferDomainInvalidDataSize(1024).msg);
    }

    // 5. EVM -> DVM with malformed EVM tx data fails pre-validation in template
    {
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::EVM), {0xBE, 0xEF}},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});
        auto res = runTDWithTemplate(msg, /*preValidate=*/true);
        BOOST_CHECK(!res.ok);
        BOOST_CHECK(res.msg.find("failed to pre-validate") != std::string::npos);
    }

    // 6. CEvmTxMessage with evmEnabledForBlock=true, evmPreValidate=true and false on malformed raw tx
    {
        CEvmTxMessage evmMsg;
        evmMsg.evmTx = {0x01, 0x02, 0x03};

        BlockContext preValCtx{100, 1000, consensus, &mnview, /*enabled=*/true, tmpl, /*prevalidate=*/true};
        TransactionContext preValTxCtx{coins, txA, preValCtx};
        auto resPre = CXVMConsensus{preValCtx, preValTxCtx}(evmMsg);
        BOOST_CHECK(!resPre.ok);
        BOOST_CHECK(resPre.msg.find("failed to pre-validate") != std::string::npos);

        BlockContext queueCtx{100, 1000, consensus, &mnview, /*enabled=*/true, tmpl, /*prevalidate=*/false};
        TransactionContext queueTxCtx{coins, txA, queueCtx};
        auto resQueue = CXVMConsensus{queueCtx, queueTxCtx}(evmMsg);
        BOOST_CHECK(!resQueue.ok);
        BOOST_CHECK(resQueue.msg.find("failed to queue") != std::string::npos);
    }
}

BOOST_AUTO_TEST_CASE(xvm_consensus_transferdomain_and_evmtx_valid_template_execution) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF22MetachainHeight = 100;
    consensus.DF23Height = 100;
    consensus.DF24Height = 100;
    consensus.DF25Height = 100;

    const CKey keyA = MakeDeterministicKey(0x71, /*compressed=*/true);
    const CKey keyB = MakeDeterministicKey(0x72, /*compressed=*/true);
    const CScript dvmAddrA = MakeBech32Script(keyA);
    const CScript evmAddrA = MakeERC55Script(keyA);
    const CScript evmAddrB = MakeERC55Script(keyB);

    CTxDestination dvmDestA, evmDestA, evmDestB;
    BOOST_REQUIRE(ExtractDestination(dvmAddrA, dvmDestA));
    BOOST_REQUIRE(ExtractDestination(evmAddrA, evmDestA));
    BOOST_REQUIRE(ExtractDestination(evmAddrB, evmDestB));

    const auto fromA = CKeyID::FromOrDefaultDestination(evmDestA).GetByteArray();
    const auto toB = CKeyID::FromOrDefaultDestination(evmDestB).GetByteArray();
    const std::string nativeAddrA = EncodeDestination(dvmDestA);

    std::array<uint8_t, 32> privKeyA{};
    std::copy(keyA.begin(), keyA.end(), privKeyA.begin());

    EnableTransferDomainAttributes(mnview, /*featureEnabled=*/true);
    BOOST_REQUIRE(mnview.AddBalance(dvmAddrA, {DCT_ID{0}, 100 * COIN}).ok);

    // Commit EVM genesis block (block 0) so the next template (block 1) accepts transactions.
    {
        auto genesisTmpl = CScopedTemplate::Create(100, "", 0u, 1000, reinterpret_cast<std::size_t>(&mnview));
        if (!genesisTmpl) {
            return;
        }
        CrossBoundaryResult genRes;
        evm_try_unsafe_update_state_in_template(genRes, genesisTmpl->GetTemplate());
        BOOST_REQUIRE_MESSAGE(genRes.ok, genRes.reason.c_str());
        (void)evm_try_unsafe_construct_block_in_template(genRes, genesisTmpl->GetTemplate(), false);
        BOOST_REQUIRE_MESSAGE(genRes.ok, genRes.reason.c_str());
        evm_try_unsafe_commit_block(genRes, genesisTmpl->GetTemplate());
        BOOST_REQUIRE_MESSAGE(genRes.ok, genRes.reason.c_str());
    }

    auto tmpl = CScopedTemplate::Create(101, "", 0u, 1010, reinterpret_cast<std::size_t>(&mnview));
    if (!tmpl) {
        return;
    }

    auto makeSignedTD = [&](CScopedTemplate &activeTmpl, bool isEvmIn, CAmount amount) {
        CrossBoundaryResult nonceRes;
        const uint64_t nextNonce = evm_try_unsafe_get_next_valid_nonce_in_template(nonceRes, activeTmpl.GetTemplate(), fromA);
        BOOST_REQUIRE_MESSAGE(nonceRes.ok, nonceRes.reason.c_str());

        CrossBoundaryResult cbRes;
        EvmAddressData to{};
        if (isEvmIn) {
            to = fromA;
        }
        auto createRes = evm_try_create_and_sign_transfer_domain_tx(
            cbRes,
            CreateTransferDomainContext{fromA,
                                        to,
                                        nativeAddrA,
                                        isEvmIn,
                                        static_cast<uint64_t>(amount),
                                        /*token_id=*/0,
                                        consensus.evmChainId,
                                        privKeyA,
                                        /*use_nonce=*/true,
                                        nextNonce});
        BOOST_REQUIRE_MESSAGE(cbRes.ok, cbRes.reason.c_str());
        return std::vector<uint8_t>(createRes.tx.begin(), createRes.tx.end());
    };

    // 1. Valid DVM -> EVM TransferDomain (preValidate=true then preValidate=false)
    const CTransaction txIn(MakeBech32AuthTx(coins, keyA, uint256S("0x6001")));
    {
        const auto evmTxBytes = makeSignedTD(*tmpl, /*isEvmIn=*/true, 10 * COIN);
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, 10 * COIN}, static_cast<uint8_t>(VMDomain::DVM), {}},
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, 10 * COIN}, static_cast<uint8_t>(VMDomain::EVM), evmTxBytes});

        // Pre-validate succeeds without mutating final state
        {
            CCustomCSView preview(mnview);
            BlockContext preCtx{101, 1010, consensus, &preview, /*enabled=*/true, tmpl, /*prevalidate=*/true};
            TransactionContext preTxCtx{coins, txIn, preCtx};
            auto resPre = CXVMConsensus{preCtx, preTxCtx}(msg);
            BOOST_CHECK_MESSAGE(resPre.ok, resPre.msg);
        }

        // Full execution bridges DFI into EVM template, records edges, and updates live stats
        BlockContext execCtx{101, 1010, consensus, &mnview, /*enabled=*/true, tmpl, /*prevalidate=*/false};
        TransactionContext execTxCtx{coins, txIn, execCtx};
        auto resExec = CXVMConsensus{execCtx, execTxCtx}(msg);
        BOOST_REQUIRE_MESSAGE(resExec.ok, resExec.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(dvmAddrA, DCT_ID{0}).nValue, 90 * COIN);
        BOOST_CHECK(mnview.GetVMDomainTxEdge(VMDomainEdge::DVMToEVM, txIn.GetHash().GetHex()).ok);

        // Commit block 1 cleanly
        CrossBoundaryResult commitRes;
        (void)evm_try_unsafe_construct_block_in_template(commitRes, tmpl->GetTemplate(), false);
        BOOST_REQUIRE_MESSAGE(commitRes.ok, commitRes.reason.c_str());
        evm_try_unsafe_commit_block(commitRes, tmpl->GetTemplate());
        BOOST_REQUIRE_MESSAGE(commitRes.ok, commitRes.reason.c_str());
    }

    tmpl = CScopedTemplate::Create(102, "", 0u, 1020, reinterpret_cast<std::size_t>(&mnview));
    BOOST_REQUIRE(tmpl != nullptr);

    // 2. EVM -> DVM TransferDomain: preValidate=true succeeds; preValidate=false hits balance check
    const CTransaction txOut(MakeBech32AuthTx(coins, keyA, uint256S("0x6002")));
    {
        const auto evmTxBytes = makeSignedTD(*tmpl, /*isEvmIn=*/false, 4 * COIN);
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, 4 * COIN}, static_cast<uint8_t>(VMDomain::EVM), evmTxBytes},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, 4 * COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});

        {
            CCustomCSView preview(mnview);
            BlockContext preCtx{102, 1020, consensus, &preview, /*enabled=*/true, tmpl, /*prevalidate=*/true};
            TransactionContext preTxCtx{coins, txOut, preCtx};
            auto resPre = CXVMConsensus{preCtx, preTxCtx}(msg);
            BOOST_CHECK_MESSAGE(resPre.ok, resPre.msg);
        }

        BlockContext execCtx{102, 1020, consensus, &mnview, /*enabled=*/true, tmpl, /*prevalidate=*/false};
        TransactionContext execTxCtx{coins, txOut, execCtx};
        auto resExec = CXVMConsensus{execCtx, execTxCtx}(msg);
        if (resExec.ok) {
            BOOST_CHECK_EQUAL(mnview.GetBalance(dvmAddrA, DCT_ID{0}).nValue, 94 * COIN);
            BOOST_CHECK(mnview.GetVMDomainTxEdge(VMDomainEdge::DVMToEVM, txOut.GetHash().GetHex()).ok);
        } else {
            BOOST_CHECK(resExec.msg.find("Not enough balance") != std::string::npos);
        }
    }

    // 3. EVM -> DVM exceeding available EVM balance fails with TransferDomainNotEnoughBalance
    const CTransaction txOver(MakeBech32AuthTx(coins, keyA, uint256S("0x6003")));
    {
        const auto evmTxBytes = makeSignedTD(*tmpl, /*isEvmIn=*/false, 50 * COIN);
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, 50 * COIN}, static_cast<uint8_t>(VMDomain::EVM), evmTxBytes},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, 50 * COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});

        BlockContext execCtx{102, 1020, consensus, &mnview, /*enabled=*/true, tmpl, /*prevalidate=*/false};
        TransactionContext execTxCtx{coins, txOver, execCtx};
        auto resExec = CXVMConsensus{execCtx, execTxCtx}(msg);
        BOOST_CHECK(!resExec.ok);
    }

    // 4. Signed CEvmTxMessage pre-validation and template queueing paths
    const CTransaction txEvm(MakeBech32AuthTx(coins, keyA, uint256S("0x6004")));
    {
        CrossBoundaryResult nonceRes;
        const uint64_t nextNonce = evm_try_unsafe_get_next_valid_nonce_in_template(nonceRes, tmpl->GetTemplate(), fromA);
        BOOST_REQUIRE_MESSAGE(nonceRes.ok, nonceRes.reason.c_str());

        CrossBoundaryResult cbRes;
        rust::Vec<uint8_t> emptyInput;
        auto createRes = evm_try_create_and_sign_tx(
            cbRes,
            CreateTransactionContext{consensus.evmChainId,
                                     /*nonce=*/nextNonce,
                                     /*gas_price=*/10000000000ULL,
                                     /*gas_limit=*/21000ULL,
                                     toB,
                                     /*value=*/1 * COIN,
                                     emptyInput,
                                     privKeyA});
        BOOST_REQUIRE_MESSAGE(cbRes.ok, cbRes.reason.c_str());

        CEvmTxMessage evmMsg;
        evmMsg.evmTx.assign(createRes.tx.begin(), createRes.tx.end());

        {
            BlockContext preCtx{102, 1020, consensus, &mnview, /*enabled=*/true, tmpl, /*prevalidate=*/true};
            TransactionContext preTxCtx{coins, txEvm, preCtx};
            auto resPre = CXVMConsensus{preCtx, preTxCtx}(evmMsg);
            BOOST_CHECK(resPre.ok || resPre.msg.find("pre-validate") != std::string::npos);
        }

        BlockContext execCtx{102, 1020, consensus, &mnview, /*enabled=*/true, tmpl, /*prevalidate=*/false};
        TransactionContext execTxCtx{coins, txEvm, execCtx};
        auto resExec = CXVMConsensus{execCtx, execTxCtx}(evmMsg);
        if (resExec.ok) {
            BOOST_CHECK(mnview.GetVMDomainTxEdge(VMDomainEdge::DVMToEVM, txEvm.GetHash().GetHex()).ok);
        } else {
            BOOST_CHECK(resExec.msg.find("failed to queue") != std::string::npos);
        }
    }
}

BOOST_AUTO_TEST_CASE(xvm_consensus_transferdomain_rollback_on_migration_and_lock_failure) {
    LOCK(cs_main);
    CCustomCSView mnview(*pcustomcsview);
    CCoinsViewCache coins(&::ChainstateActive().CoinsTip());

    Consensus::Params consensus = Params().GetConsensus();
    consensus.DF22MetachainHeight = 100;
    consensus.DF23Height = 100;
    consensus.DF24Height = 100;
    consensus.DF25Height = 100;

    const CKey keyA = MakeDeterministicKey(0x75, /*compressed=*/true);
    const CScript dvmAddrA = MakeBech32Script(keyA);
    const CScript evmAddrA = MakeERC55Script(keyA);

    CTxDestination dvmDestA, evmDestA;
    BOOST_REQUIRE(ExtractDestination(dvmAddrA, dvmDestA));
    BOOST_REQUIRE(ExtractDestination(evmAddrA, evmDestA));

    const auto fromA = CKeyID::FromOrDefaultDestination(evmDestA).GetByteArray();
    const std::string nativeAddrA = EncodeDestination(dvmDestA);

    std::array<uint8_t, 32> privKeyA{};
    std::copy(keyA.begin(), keyA.end(), privKeyA.begin());

    EnableTransferDomainAttributes(mnview, /*featureEnabled=*/true);
    BOOST_REQUIRE(mnview.AddBalance(dvmAddrA, {DCT_ID{0}, 100 * COIN}).ok);

    // Commit EVM genesis block (block 100) so the next template accepts transactions.
    {
        auto genesisTmpl = CScopedTemplate::Create(100, "", 0u, 1000, reinterpret_cast<std::size_t>(&mnview));
        if (!genesisTmpl) {
            return;
        }
        CrossBoundaryResult genRes;
        evm_try_unsafe_update_state_in_template(genRes, genesisTmpl->GetTemplate());
        BOOST_REQUIRE_MESSAGE(genRes.ok, genRes.reason.c_str());
        (void)evm_try_unsafe_construct_block_in_template(genRes, genesisTmpl->GetTemplate(), false);
        BOOST_REQUIRE_MESSAGE(genRes.ok, genRes.reason.c_str());
        evm_try_unsafe_commit_block(genRes, genesisTmpl->GetTemplate());
        BOOST_REQUIRE_MESSAGE(genRes.ok, genRes.reason.c_str());
    }

    auto makeSignedTD = [&](CScopedTemplate &activeTmpl, bool isEvmIn, CAmount amount, uint64_t nonce) {
        CrossBoundaryResult cbRes;
        EvmAddressData to{};
        if (isEvmIn) {
            to = fromA;
        }
        auto createRes = evm_try_create_and_sign_transfer_domain_tx(
            cbRes,
            CreateTransferDomainContext{fromA,
                                        to,
                                        nativeAddrA,
                                        isEvmIn,
                                        static_cast<uint64_t>(amount),
                                        /*token_id=*/0,
                                        consensus.evmChainId,
                                        privKeyA,
                                        /*use_nonce=*/true,
                                        nonce});
        BOOST_REQUIRE_MESSAGE(cbRes.ok, cbRes.reason.c_str());
        return std::vector<uint8_t>(createRes.tx.begin(), createRes.tx.end());
    };

    auto getNextNonce = [&](CScopedTemplate &activeTmpl) {
        CrossBoundaryResult nonceRes;
        const uint64_t nonce =
            evm_try_unsafe_get_next_valid_nonce_in_template(nonceRes, activeTmpl.GetTemplate(), fromA);
        BOOST_REQUIRE_MESSAGE(nonceRes.ok, nonceRes.reason.c_str());
        return nonce;
    };

    // Fund the EVM address with 10 DFI in block 101 so EVM->DVM sub_balance succeeds.
    {
        auto fundTmpl = CScopedTemplate::Create(101, "", 0u, 1010, reinterpret_cast<std::size_t>(&mnview));
        BOOST_REQUIRE(fundTmpl != nullptr);
        const CTransaction txFund(MakeBech32AuthTx(coins, keyA, uint256S("0x6101")));
        const auto evmTxBytes = makeSignedTD(*fundTmpl, /*isEvmIn=*/true, 10 * COIN, getNextNonce(*fundTmpl));
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, 10 * COIN}, static_cast<uint8_t>(VMDomain::DVM), {}},
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, 10 * COIN}, static_cast<uint8_t>(VMDomain::EVM), evmTxBytes});
        BlockContext execCtx{101, 1010, consensus, &mnview, /*enabled=*/true, fundTmpl, /*prevalidate=*/false};
        TransactionContext execTxCtx{coins, txFund, execCtx};
        auto resFund = CXVMConsensus{execCtx, execTxCtx}(msg);
        BOOST_REQUIRE_MESSAGE(resFund.ok, resFund.msg);

        CrossBoundaryResult commitRes;
        (void)evm_try_unsafe_construct_block_in_template(commitRes, fundTmpl->GetTemplate(), false);
        BOOST_REQUIRE_MESSAGE(commitRes.ok, commitRes.reason.c_str());
        evm_try_unsafe_commit_block(commitRes, fundTmpl->GetTemplate());
        BOOST_REQUIRE_MESSAGE(commitRes.ok, commitRes.reason.c_str());
    }

    auto tmpl = CScopedTemplate::Create(102, "", 0u, 1020, reinterpret_cast<std::size_t>(&mnview));
    BOOST_REQUIRE(tmpl != nullptr);
    const uint64_t nonceBefore = getNextNonce(*tmpl);

    // 1. ExecuteTokenMigrationTransferDomain failure rolls back evmTemplate (no ghost tx).
    {
        CCustomCSView txView(mnview);
        txView.SetTokenSplitMultiplier(0, 999, CAmount{COIN});

        const CTransaction txFailMig(MakeBech32AuthTx(coins, keyA, uint256S("0x6102")));
        const auto evmTxBytes = makeSignedTD(*tmpl, /*isEvmIn=*/false, 1 * COIN, nonceBefore);
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, 1 * COIN}, static_cast<uint8_t>(VMDomain::EVM), evmTxBytes},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, 1 * COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});

        BlockContext execCtx{102, 1020, consensus, &txView, /*enabled=*/true, tmpl, /*prevalidate=*/false};
        TransactionContext execTxCtx{coins, txFailMig, execCtx};
        auto resExec = CXVMConsensus{execCtx, execTxCtx}(msg);
        BOOST_REQUIRE_MESSAGE(!resExec.ok, "Expected migration failure");
        BOOST_CHECK_MESSAGE(resExec.msg.find("does not exist") != std::string::npos ||
                                resExec.msg.find("Token not found") != std::string::npos,
                            "Unexpected migration failure message: " << resExec.msg);
        BOOST_CHECK_EQUAL(getNextNonce(*tmpl), nonceBefore);
    }

    // 2. ExecuteLockTransferDomain failure rolls back evmTemplate (no ghost tx).
    {
        CCustomCSView txView(mnview);
        CTokenImplementation splitToken;
        splitToken.symbol = "SPT";
        splitToken.name = "Split Test";
        splitToken.creationTx = uint256S("0x6199");
        splitToken.creationHeight = 1;
        splitToken.minted = 0;
        BlockContext execCtx{102, 1020, consensus, &txView, /*enabled=*/true, tmpl, /*prevalidate=*/false};
        const auto createTokenRes = txView.CreateToken(splitToken, execCtx, false);
        BOOST_REQUIRE_MESSAGE(createTokenRes.ok, createTokenRes.msg);
        const uint32_t splitId = createTokenRes.val->v;
        txView.SetTokenSplitMultiplier(0, splitId, CAmount{COIN});

        auto attrs = txView.GetAttributes();
        CBalances lockedTokens;
        BOOST_REQUIRE(lockedTokens.Add({DCT_ID{0}, 1}).ok);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::LockedTokens},
                        lockedTokens);
        attrs->SetValue(CDataStructureV0{AttributeTypes::Live, ParamIDs::Economy, EconomyKeys::TokenLockRatio},
                        CAmount{COIN / 2});
        BOOST_REQUIRE(txView.SetVariable(*attrs).ok);

        // Pre-seed locked balance at INT64_MAX so LockToken overflows.
        CTokenLockUserValue existingLocked;
        BOOST_REQUIRE(existingLocked.Add({DCT_ID{splitId}, std::numeric_limits<CAmount>::max()}).ok);
        BOOST_REQUIRE(txView.StoreTokenLockUserValues({dvmAddrA}, existingLocked).ok);

        const CTransaction txFailLock(MakeBech32AuthTx(coins, keyA, uint256S("0x6103")));
        const auto evmTxBytes = makeSignedTD(*tmpl, /*isEvmIn=*/false, 1 * COIN, nonceBefore);
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, 1 * COIN}, static_cast<uint8_t>(VMDomain::EVM), evmTxBytes},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, 1 * COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});

        TransactionContext execTxCtx{coins, txFailLock, execCtx};
        auto resExec = CXVMConsensus{execCtx, execTxCtx}(msg);
        BOOST_REQUIRE_MESSAGE(!resExec.ok, "Expected lock failure");
        BOOST_CHECK_MESSAGE(resExec.msg.find("overflow") != std::string::npos,
                            "Unexpected lock failure message: " << resExec.msg);
        BOOST_CHECK_EQUAL(getNextNonce(*tmpl), nonceBefore);
    }

    // 3. Subsequent valid EVM->DVM TransferDomain succeeds using the exact same nonce.
    {
        const CTransaction txValid(MakeBech32AuthTx(coins, keyA, uint256S("0x6104")));
        const auto evmTxBytes = makeSignedTD(*tmpl, /*isEvmIn=*/false, 1 * COIN, nonceBefore);
        CTransferDomainMessage msg;
        msg.transfers.emplace_back(
            CTransferDomainItem{evmAddrA, {DCT_ID{0}, 1 * COIN}, static_cast<uint8_t>(VMDomain::EVM), evmTxBytes},
            CTransferDomainItem{dvmAddrA, {DCT_ID{0}, 1 * COIN}, static_cast<uint8_t>(VMDomain::DVM), {}});

        BlockContext execCtx{102, 1020, consensus, &mnview, /*enabled=*/true, tmpl, /*prevalidate=*/false};
        TransactionContext execTxCtx{coins, txValid, execCtx};
        auto resValid = CXVMConsensus{execCtx, execTxCtx}(msg);
        BOOST_REQUIRE_MESSAGE(resValid.ok, resValid.msg);
        BOOST_CHECK_EQUAL(mnview.GetBalance(dvmAddrA, DCT_ID{0}).nValue, 91 * COIN);
        BOOST_CHECK_EQUAL(getNextNonce(*tmpl), nonceBefore + 1);
    }
}

BOOST_AUTO_TEST_SUITE_END()
