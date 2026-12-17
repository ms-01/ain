// Copyright (c) 2012-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file LICENSE or http://www.opensource.org/licenses/mit-license.php.

#include <netbase.h>
#include <net_permissions.h>
#include <protocol.h>
#include <streams.h>
#include <test/setup_common.h>
#include <util/strencodings.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <boost/test/unit_test.hpp>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

BOOST_FIXTURE_TEST_SUITE(netbase_tests, BasicTestingSetup)

static CNetAddr ResolveIP(const char* ip)
{
    CNetAddr addr;
    LookupHost(ip, addr, false);
    return addr;
}

static CSubNet ResolveSubNet(const char* subnet)
{
    CSubNet ret;
    LookupSubNet(subnet, ret);
    return ret;
}

static CNetAddr CreateInternal(const char* host)
{
    CNetAddr addr;
    addr.SetInternal(host);
    return addr;
}

BOOST_AUTO_TEST_CASE(netbase_networks)
{
    BOOST_CHECK(ResolveIP("127.0.0.1").GetNetwork()                              == NET_UNROUTABLE);
    BOOST_CHECK(ResolveIP("::1").GetNetwork()                                    == NET_UNROUTABLE);
    BOOST_CHECK(ResolveIP("8.8.8.8").GetNetwork()                                == NET_IPV4);
    BOOST_CHECK(ResolveIP("2001::8888").GetNetwork()                             == NET_IPV6);
    BOOST_CHECK(ResolveIP("FD87:D87E:EB43:edb1:8e4:3588:e546:35ca").GetNetwork() == NET_ONION);
    BOOST_CHECK(CreateInternal("foo.com").GetNetwork()                           == NET_INTERNAL);

}

BOOST_AUTO_TEST_CASE(netbase_properties)
{

    BOOST_CHECK(ResolveIP("127.0.0.1").IsIPv4());
    BOOST_CHECK(ResolveIP("::FFFF:192.168.1.1").IsIPv4());
    BOOST_CHECK(ResolveIP("::1").IsIPv6());
    BOOST_CHECK(ResolveIP("10.0.0.1").IsRFC1918());
    BOOST_CHECK(ResolveIP("192.168.1.1").IsRFC1918());
    BOOST_CHECK(ResolveIP("172.31.255.255").IsRFC1918());
    BOOST_CHECK(ResolveIP("2001:0DB8::").IsRFC3849());
    BOOST_CHECK(ResolveIP("169.254.1.1").IsRFC3927());
    BOOST_CHECK(ResolveIP("2002::1").IsRFC3964());
    BOOST_CHECK(ResolveIP("FC00::").IsRFC4193());
    BOOST_CHECK(ResolveIP("2001::2").IsRFC4380());
    BOOST_CHECK(ResolveIP("2001:10::").IsRFC4843());
    BOOST_CHECK(ResolveIP("2001:20::").IsRFC7343());
    BOOST_CHECK(ResolveIP("FE80::").IsRFC4862());
    BOOST_CHECK(ResolveIP("64:FF9B::").IsRFC6052());
    BOOST_CHECK(ResolveIP("FD87:D87E:EB43:edb1:8e4:3588:e546:35ca").IsTor());
    BOOST_CHECK(ResolveIP("127.0.0.1").IsLocal());
    BOOST_CHECK(ResolveIP("::1").IsLocal());
    BOOST_CHECK(ResolveIP("8.8.8.8").IsRoutable());
    BOOST_CHECK(ResolveIP("2001::1").IsRoutable());
    BOOST_CHECK(ResolveIP("127.0.0.1").IsValid());
    BOOST_CHECK(CreateInternal("FD6B:88C0:8724:edb1:8e4:3588:e546:35ca").IsInternal());
    BOOST_CHECK(CreateInternal("bar.com").IsInternal());

}

bool static TestSplitHost(std::string test, std::string host, int port)
{
    std::string hostOut;
    int portOut = -1;
    SplitHostPort(test, portOut, hostOut);
    return hostOut == host && port == portOut;
}

BOOST_AUTO_TEST_CASE(netbase_splithost)
{
    BOOST_CHECK(TestSplitHost("defichain.io", "defichain.io", -1));
    BOOST_CHECK(TestSplitHost("[defichain.io]", "defichain.io", -1));
    BOOST_CHECK(TestSplitHost("defichain.io:80", "defichain.io", 80));
    BOOST_CHECK(TestSplitHost("[defichain.io]:80", "defichain.io", 80));
    BOOST_CHECK(TestSplitHost("127.0.0.1", "127.0.0.1", -1));
    BOOST_CHECK(TestSplitHost("127.0.0.1:8555", "127.0.0.1", 8555));
    BOOST_CHECK(TestSplitHost("[127.0.0.1]", "127.0.0.1", -1));
    BOOST_CHECK(TestSplitHost("[127.0.0.1]:8555", "127.0.0.1", 8555));
    BOOST_CHECK(TestSplitHost("::ffff:127.0.0.1", "::ffff:127.0.0.1", -1));
    BOOST_CHECK(TestSplitHost("[::ffff:127.0.0.1]:8555", "::ffff:127.0.0.1", 8555));
    BOOST_CHECK(TestSplitHost("[::]:8555", "::", 8555));
    BOOST_CHECK(TestSplitHost("::8555", "::8555", -1));
    BOOST_CHECK(TestSplitHost(":8555", "", 8555));
    BOOST_CHECK(TestSplitHost("[]:8555", "", 8555));
    BOOST_CHECK(TestSplitHost("", "", -1));
}

bool static TestParse(std::string src, std::string canon)
{
    CService addr(LookupNumeric(src.c_str(), 65535));
    return canon == addr.ToString();
}

BOOST_AUTO_TEST_CASE(netbase_lookupnumeric)
{
    BOOST_CHECK(TestParse("127.0.0.1", "127.0.0.1:65535"));
    BOOST_CHECK(TestParse("127.0.0.1:8555", "127.0.0.1:8555"));
    BOOST_CHECK(TestParse("::ffff:127.0.0.1", "127.0.0.1:65535"));
    BOOST_CHECK(TestParse("::", "[::]:65535"));
    BOOST_CHECK(TestParse("[::]:8555", "[::]:8555"));
    BOOST_CHECK(TestParse("[127.0.0.1]", "127.0.0.1:65535"));
    BOOST_CHECK(TestParse(":::", "[::]:0"));

    // verify that an internal address fails to resolve
    BOOST_CHECK(TestParse("[fd6b:88c0:8724:1:2:3:4:5]", "[::]:0"));
    // and that a one-off resolves correctly
    BOOST_CHECK(TestParse("[fd6c:88c0:8724:1:2:3:4:5]", "[fd6c:88c0:8724:1:2:3:4:5]:65535"));
}

BOOST_AUTO_TEST_CASE(onioncat_test)
{

    // values from https://web.archive.org/web/20121122003543/http://www.cypherpunk.at/onioncat/wiki/OnionCat
    CNetAddr addr1(ResolveIP("5wyqrzbvrdsumnok.onion"));
    CNetAddr addr2(ResolveIP("FD87:D87E:EB43:edb1:8e4:3588:e546:35ca"));
    BOOST_CHECK(addr1 == addr2);
    BOOST_CHECK(addr1.IsTor());
    BOOST_CHECK(addr1.ToStringIP() == "5wyqrzbvrdsumnok.onion");
    BOOST_CHECK(addr1.IsRoutable());

}

BOOST_AUTO_TEST_CASE(netbase_torv3_onion)
{
    // Test vector: the Tor v3 onion address of the ed25519 public key
    // 0x010203...20.
    const std::string onion = "aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion";
    CNetAddr addr(ResolveIP(onion.c_str()));

    BOOST_CHECK(addr.IsTor());
    BOOST_CHECK(addr.IsOnion());
    BOOST_CHECK(addr.IsTorV3());
    BOOST_CHECK(!addr.IsIPv4());
    BOOST_CHECK(!addr.IsIPv6());
    BOOST_CHECK(!addr.IsI2P());
    BOOST_CHECK(!addr.IsInternal());
    BOOST_CHECK(addr.IsValid());
    BOOST_CHECK(addr.IsRoutable());
    BOOST_CHECK_EQUAL(addr.GetNetwork(), NET_ONION);
    BOOST_CHECK_EQUAL(addr.GetNetClass(), NET_ONION);
    BOOST_CHECK_EQUAL(addr.ToStringIP(), onion);
    BOOST_CHECK(!addr.IsAddrV1Compatible());

    // The raw address is the 32 byte ed25519 public key.
    const std::vector<unsigned char> bytes = addr.GetAddrBytes();
    BOOST_CHECK_EQUAL(bytes.size(), 32U);
    for (size_t i = 0; i < bytes.size(); ++i) {
        BOOST_CHECK_EQUAL(bytes[i], i + 1);
    }

    // Tor v3 addresses are grouped by the first four bits of the address.
    BOOST_CHECK(addr.GetGroup() == std::vector<unsigned char>({(unsigned char)NET_ONION, (unsigned char)(0x01 | 0x0f)}));

    // The service is printed without brackets, like every other onion address.
    CService service(addr, 8555);
    BOOST_CHECK_EQUAL(service.ToString(), onion + ":8555");
    BOOST_CHECK_EQUAL(service.GetPort(), 8555);

    // The address is case insensitive.
    std::string upper = onion;
    for (size_t i = 0; i + 6 < upper.size(); ++i) {
        if (upper[i] >= 'a' && upper[i] <= 'z') {
            upper[i] = upper[i] - 'a' + 'A';
        }
    }
    CNetAddr upper_addr(ResolveIP(upper.c_str()));
    BOOST_CHECK(upper_addr.IsTorV3());
    BOOST_CHECK(upper_addr == addr);
    BOOST_CHECK_EQUAL(upper_addr.ToStringIP(), onion);
}

BOOST_AUTO_TEST_CASE(netbase_torv3_onion_invalid)
{
    // A modified checksum must be rejected.
    BOOST_CHECK(!ResolveIP("aebagbafayaqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion").IsTorV3());
    // A wrong version byte must be rejected (the checksum is computed over the
    // version byte as well).
    BOOST_CHECK(!ResolveIP("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qipzqc.onion").IsTorV3());
    BOOST_CHECK(!ResolveIP("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qhwlqe.onion").IsTorV3());
    // A wrong length must be rejected.
    BOOST_CHECK(!ResolveIP("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeq.onion").IsTorV3());
    BOOST_CHECK(!ResolveIP("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqdd.onion").IsTorV3());
    // Invalid base32 characters must be rejected.
    BOOST_CHECK(!ResolveIP("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeq1.onion").IsTorV3());
    // The legacy Tor v2 (OnionCat) address is still accepted.
    BOOST_CHECK(ResolveIP("5wyqrzbvrdsumnok.onion").IsTor());
    BOOST_CHECK(!ResolveIP("5wyqrzbvrdsumnok.onion").IsTorV3());
}

BOOST_AUTO_TEST_CASE(netbase_i2p)
{
    // Test vector: the I2P destination of the bytes 0x00..0x1f.
    const std::string i2p = "aaaqeayeaudaocajbifqydiob4ibceqtcqkrmfyydenbwha5dypq.b32.i2p";
    CNetAddr addr(ResolveIP(i2p.c_str()));

    BOOST_CHECK(addr.IsI2P());
    BOOST_CHECK(!addr.IsTor());
    BOOST_CHECK(!addr.IsOnion());
    BOOST_CHECK(!addr.IsTorV3());
    BOOST_CHECK(!addr.IsIPv4());
    BOOST_CHECK(!addr.IsIPv6());
    BOOST_CHECK(addr.IsValid());
    BOOST_CHECK(addr.IsRoutable());
    BOOST_CHECK_EQUAL(addr.GetNetwork(), NET_I2P);
    BOOST_CHECK_EQUAL(addr.GetNetClass(), NET_I2P);
    BOOST_CHECK_EQUAL(addr.ToStringIP(), i2p);
    BOOST_CHECK(!addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.GetAddrBytes().size(), 32U);

    // I2P addresses are grouped by the first four bits of the address.
    BOOST_CHECK(addr.GetGroup() == std::vector<unsigned char>({(unsigned char)NET_I2P, (unsigned char)(0x00 | 0x0f)}));

    // A wrong length or an invalid checksum must be rejected.
    BOOST_CHECK(!ResolveIP("aaaqeayeaudaocajbifqydiob4ibceqtcqkrmfyydenbwha5dyp.b32.i2p").IsI2P());
    BOOST_CHECK(!ResolveIP("aaaqeayeaudaocajbifqydiob4ibceqtcqkrmfyydenbwha5dypqq.b32.i2p").IsI2P());
}

BOOST_AUTO_TEST_CASE(netbase_parsenetwork_i2p)
{
    BOOST_CHECK_EQUAL(ParseNetwork("i2p"), NET_I2P);
    BOOST_CHECK_EQUAL(ParseNetwork("I2P"), NET_I2P);
    BOOST_CHECK_EQUAL(GetNetworkName(NET_I2P), "i2p");
    BOOST_CHECK_EQUAL(GetNetworkName(NET_ONION), "onion");
}

BOOST_AUTO_TEST_CASE(netbase_v1_serialization)
{
    // The legacy (pre-BIP155) serialization and the addrman keys of the
    // networks with a v1 representation must stay byte-identical.
    CDataStream stream(SER_NETWORK, PROTOCOL_VERSION);
    stream << CService(ResolveIP("1.2.3.4"), 1234);
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(stream.begin(), stream.end())), "00000000000000000000ffff0102030404d2");

    CDataStream stream6(SER_NETWORK, PROTOCOL_VERSION);
    stream6 << CService(ResolveIP("2001:db8::1"), 1234);
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(stream6.begin(), stream6.end())), "20010db800000000000000000000000104d2");

    CDataStream stream_onion(SER_NETWORK, PROTOCOL_VERSION);
    stream_onion << CService(ResolveIP("5wyqrzbvrdsumnok.onion"), 1234);
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(stream_onion.begin(), stream_onion.end())), "fd87d87eeb43edb108e43588e54635ca04d2");

    // The addrman key of an IPv4 address is unchanged as well.
    const std::vector<unsigned char> key = CService(ResolveIP("1.2.3.4"), 1234).GetKey();
    BOOST_CHECK_EQUAL(key.size(), 18U);
    BOOST_CHECK_EQUAL(HexStr(key), "00000000000000000000ffff0102030404d2");
}

/**
 * Append a CompactSize encoded number to a byte vector.
 */
static void AppendCompactSize(std::vector<unsigned char>& out, uint64_t n)
{
    if (n < 253) {
        out.push_back(static_cast<unsigned char>(n));
    } else {
        out.push_back(0xfd);
        out.push_back(static_cast<unsigned char>(n & 0xff));
        out.push_back(static_cast<unsigned char>((n >> 8) & 0xff));
    }
}

/**
 * Build the raw bytes of a single entry of an "addrv2" message.
 *
 * The layout of an entry is:
 *   nTime (4 bytes) || nServices (CompactSize) || netid (1 byte) ||
 *   COMPACTSIZE(length) || address bytes || port (2 bytes, big endian)
 */
static std::vector<unsigned char> AddrV2Entry(uint8_t netid, const std::vector<unsigned char>& addr, uint16_t port)
{
    std::vector<unsigned char> entry;
    // nTime = 100000000
    entry.insert(entry.end(), {0x00, 0xe1, 0xf5, 0x05});
    // nServices = 1 (NODE_NETWORK)
    entry.push_back(0x01);
    entry.push_back(netid);
    // The length of the address (CompactSize).
    AppendCompactSize(entry, addr.size());
    entry.insert(entry.end(), addr.begin(), addr.end());
    entry.push_back(static_cast<uint8_t>(port >> 8));
    entry.push_back(static_cast<uint8_t>(port & 0xff));
    return entry;
}

BOOST_AUTO_TEST_CASE(netbase_v2_networks)
{
    // The network identifiers of the BIP155 wire format.
    CNetAddr ipv4(ResolveIP("1.2.3.4"));
    BOOST_CHECK_EQUAL(ipv4.GetBIP155Network(), BIP155_IPV4);
    BOOST_CHECK(ipv4.IsAddrV2Compatible());
    // The IPv4 addresses are stored in the IPv4-mapped IPv6 form, but the
    // BIP155 wire format uses the plain 4 byte form.
    BOOST_CHECK_EQUAL(ipv4.GetAddrV2Bytes().size(), 4U);
    BOOST_CHECK(ipv4.GetAddrV2Bytes() == std::vector<unsigned char>({1, 2, 3, 4}));

    CNetAddr ipv6(ResolveIP("2001:db8::1"));
    BOOST_CHECK_EQUAL(ipv6.GetBIP155Network(), BIP155_IPV6);
    BOOST_CHECK(ipv6.IsAddrV2Compatible());
    BOOST_CHECK_EQUAL(ipv6.GetAddrV2Bytes().size(), 16U);

    CNetAddr onion(ResolveIP("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion"));
    BOOST_CHECK_EQUAL(onion.GetBIP155Network(), BIP155_TORV3);
    BOOST_CHECK(onion.IsAddrV2Compatible());
    BOOST_CHECK_EQUAL(onion.GetAddrV2Bytes().size(), 32U);

    CNetAddr i2p(ResolveIP("aaaqeayeaudaocajbifqydiob4ibceqtcqkrmfyydenbwha5dypq.b32.i2p"));
    BOOST_CHECK_EQUAL(i2p.GetBIP155Network(), BIP155_I2P);
    BOOST_CHECK(i2p.IsAddrV2Compatible());
    BOOST_CHECK_EQUAL(i2p.GetAddrV2Bytes().size(), 32U);

    // The legacy Tor v2 (OnionCat) form has no BIP155 representation.
    CNetAddr onion_v2(ResolveIP("5wyqrzbvrdsumnok.onion"));
    BOOST_CHECK_EQUAL(onion_v2.GetBIP155Network(), BIP155_TORV2);
    BOOST_CHECK(!onion_v2.IsAddrV2Compatible());
    BOOST_CHECK(onion_v2.GetAddrV2Bytes().empty());
}

BOOST_AUTO_TEST_CASE(netbase_v2_unserialize)
{
    // An address is decoded from its BIP155 network identifier and the raw
    // address bytes of that network.
    CNetAddr addr;
    BOOST_CHECK(addr.SetFromBIP155(BIP155_IPV4, (const unsigned char*)"\x01\x02\x03\x04", 4));
    BOOST_CHECK(addr.IsIPv4());
    BOOST_CHECK_EQUAL(addr.ToStringIP(), "1.2.3.4");
    // The address is kept in the IPv4-mapped IPv6 form, so that the addrman
    // keys stay identical to the ones of the legacy wire format.
    BOOST_CHECK(addr.GetAddrBytes() == CNetAddr(ResolveIP("1.2.3.4")).GetAddrBytes());

    BOOST_CHECK(addr.SetFromBIP155(BIP155_IPV6, (const unsigned char*)"\x20\x01\x0d\xb8\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01", 16));
    BOOST_CHECK(addr.IsIPv6());
    BOOST_CHECK_EQUAL(addr.ToStringIP(), "2001:db8::1");

    std::vector<unsigned char> torv3(32);
    for (size_t i = 0; i < torv3.size(); ++i) {
        torv3[i] = i + 1;
    }
    BOOST_CHECK(addr.SetFromBIP155(BIP155_TORV3, torv3.data(), torv3.size()));
    BOOST_CHECK(addr.IsTorV3());
    BOOST_CHECK_EQUAL(addr.ToStringIP(), "aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion");

    std::vector<unsigned char> i2p(32);
    for (size_t i = 0; i < i2p.size(); ++i) {
        i2p[i] = i;
    }
    BOOST_CHECK(addr.SetFromBIP155(BIP155_I2P, i2p.data(), i2p.size()));
    BOOST_CHECK(addr.IsI2P());

    // An unknown network id and a known network with an unexpected size are
    // rejected; the address is left unchanged.
    const CNetAddr before = addr;
    BOOST_CHECK(!addr.SetFromBIP155(7, i2p.data(), i2p.size()));
    BOOST_CHECK(addr == before);
    // The legacy Tor v2 (OnionCat) form is not supported and is skipped.
    BOOST_CHECK(!addr.SetFromBIP155(BIP155_TORV2, i2p.data(), i2p.size()));
    BOOST_CHECK(addr == before);
    BOOST_CHECK(!addr.SetFromBIP155(BIP155_IPV4, i2p.data(), i2p.size()));
    BOOST_CHECK(addr == before);
    BOOST_CHECK(!addr.SetFromBIP155(BIP155_TORV3, torv3.data(), 31));
    BOOST_CHECK(addr == before);
    // The IPv4 and the legacy Tor v2 forms must not be embedded in the IPv6
    // form of the BIP155 wire format.
    BOOST_CHECK(!addr.SetFromBIP155(BIP155_IPV6, (const unsigned char*)"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xff\xff\x01\x02\x03\x04", 16));
    BOOST_CHECK(addr == before);
}

BOOST_AUTO_TEST_CASE(netbase_v2_serialization)
{
    // The golden vectors of the BIP155 (ADDRv2) wire format. The payload of an
    // "addrv2" message starts with the number of entries, followed by the
    // entries themselves.
    CAddress addr4{CService(ResolveIP("1.2.3.4"), 8333), NODE_NETWORK};
    addr4.nTime = 100000000;
    CDataStream stream4(SER_NETWORK, PROTOCOL_VERSION);
    stream4 << CAddrV2Message({addr4});
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(stream4.begin(), stream4.end())), "0100e1f50501010401020304208d");

    CAddress addr6{CService(ResolveIP("2001:db8::1"), 1234), NODE_NETWORK};
    addr6.nTime = 100000000;
    CDataStream stream6(SER_NETWORK, PROTOCOL_VERSION);
    stream6 << CAddrV2Message({addr6});
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(stream6.begin(), stream6.end())), "0100e1f50501021020010db800000000000000000000000104d2");

    CAddress onion{CService(ResolveIP("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion"), 8555), NODE_NETWORK};
    onion.nTime = 100000000;
    CDataStream stream_onion(SER_NETWORK, PROTOCOL_VERSION);
    stream_onion << CAddrV2Message({onion});
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(stream_onion.begin(), stream_onion.end())), "0100e1f5050104200102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20216b");

    CAddress i2p{CService(ResolveIP("aaaqeayeaudaocajbifqydiob4ibceqtcqkrmfyydenbwha5dypq.b32.i2p"), 1234), NODE_NETWORK};
    i2p.nTime = 100000000;
    CDataStream stream_i2p(SER_NETWORK, PROTOCOL_VERSION);
    stream_i2p << CAddrV2Message({i2p});
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(stream_i2p.begin(), stream_i2p.end())), "0100e1f505010520000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f04d2");

    // The legacy (pre-BIP155) wire format is not affected by the v2 format.
    CDataStream stream_v1(SER_NETWORK, PROTOCOL_VERSION);
    stream_v1 << CService(ResolveIP("1.2.3.4"), 1234);
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(stream_v1.begin(), stream_v1.end())), "00000000000000000000ffff0102030404d2");
}

BOOST_AUTO_TEST_CASE(netbase_v2_decode)
{
    CAddress addr4{CService(ResolveIP("1.2.3.4"), 8333), NODE_NETWORK};
    addr4.nTime = 100000000;
    CAddress onion{CService(ResolveIP("aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion"), 8555), NODE_NETWORK};
    onion.nTime = 100000000;

    // All entries are decoded.
    CDataStream stream(SER_NETWORK, PROTOCOL_VERSION);
    stream << CAddrV2Message({addr4, onion});
    std::vector<CAddress> vAddr;
    BOOST_CHECK_EQUAL(DecodeAddrV2Message(stream, vAddr), 2U);
    BOOST_CHECK_EQUAL(vAddr.size(), 2U);
    BOOST_CHECK_EQUAL(vAddr[0].ToStringIPPort(), "1.2.3.4:8333");
    BOOST_CHECK_EQUAL(vAddr[0].nTime, 100000000U);
    BOOST_CHECK_EQUAL(vAddr[0].GetPort(), 8333);
    BOOST_CHECK_EQUAL(vAddr[1].ToStringIPPort(), "aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion:8555");
    BOOST_CHECK(vAddr[1].IsTorV3());

    // An entry with an unknown network id is ignored, the remaining entries are
    // still processed.
    std::vector<unsigned char> payload;
    payload.push_back(0x02); // two entries
    const std::vector<unsigned char> unknown = AddrV2Entry(7, {1, 2, 3, 4}, 8333);
    payload.insert(payload.end(), unknown.begin(), unknown.end());
    const std::vector<unsigned char> valid = AddrV2Entry(BIP155_IPV4, {1, 2, 3, 4}, 8333);
    payload.insert(payload.end(), valid.begin(), valid.end());
    CDataStream stream_unknown(SER_NETWORK, PROTOCOL_VERSION);
    stream_unknown.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    vAddr.clear();
    BOOST_CHECK_EQUAL(DecodeAddrV2Message(stream_unknown, vAddr), 2U);
    BOOST_CHECK_EQUAL(vAddr.size(), 1U);
    BOOST_CHECK_EQUAL(vAddr[0].ToStringIPPort(), "1.2.3.4:8333");

    // An entry with a known network id and an unexpected size is ignored as
    // well.
    payload.clear();
    payload.push_back(0x02);
    const std::vector<unsigned char> wrong_size = AddrV2Entry(BIP155_IPV4, {1, 2, 3, 4, 5, 6, 7, 8}, 8333);
    payload.insert(payload.end(), wrong_size.begin(), wrong_size.end());
    payload.insert(payload.end(), valid.begin(), valid.end());
    CDataStream stream_wrong_size(SER_NETWORK, PROTOCOL_VERSION);
    stream_wrong_size.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    vAddr.clear();
    BOOST_CHECK_EQUAL(DecodeAddrV2Message(stream_wrong_size, vAddr), 2U);
    BOOST_CHECK_EQUAL(vAddr.size(), 1U);
    BOOST_CHECK_EQUAL(vAddr[0].ToStringIPPort(), "1.2.3.4:8333");

    // An address that is longer than the maximum is rejected; the decoding
    // must not throw and must not run into an endless loop.
    payload.clear();
    payload.push_back(0x01);
    payload.insert(payload.end(), {0x00, 0xe1, 0xf5, 0x05, 0x01, BIP155_IPV4, 0xfd, 0x01, 0x03});
    CDataStream stream_too_long(SER_NETWORK, PROTOCOL_VERSION);
    stream_too_long.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    vAddr.clear();
    BOOST_CHECK_EQUAL(DecodeAddrV2Message(stream_too_long, vAddr), 1U);
    BOOST_CHECK(vAddr.empty());

    // A truncated payload is ignored as well.
    payload.clear();
    payload.push_back(0x01);
    payload.insert(payload.end(), {0x00, 0xe1, 0xf5, 0x05, 0x01, BIP155_IPV4, 0x04, 0x01});
    CDataStream stream_truncated(SER_NETWORK, PROTOCOL_VERSION);
    stream_truncated.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    vAddr.clear();
    BOOST_CHECK_EQUAL(DecodeAddrV2Message(stream_truncated, vAddr), 1U);
    BOOST_CHECK(vAddr.empty());

    // An address that is longer than the maximum is skipped completely (the
    // address bytes *and* the port bytes), so that the entries behind it are
    // still decoded.
    payload.clear();
    payload.push_back(0x02); // two entries
    const std::vector<unsigned char> too_long = AddrV2Entry(BIP155_IPV4, std::vector<unsigned char>(513, 0x01), 8333);
    payload.insert(payload.end(), too_long.begin(), too_long.end());
    payload.insert(payload.end(), valid.begin(), valid.end());
    CDataStream stream_too_long_valid(SER_NETWORK, PROTOCOL_VERSION);
    stream_too_long_valid.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    vAddr.clear();
    BOOST_CHECK_EQUAL(DecodeAddrV2Message(stream_too_long_valid, vAddr), 2U);
    BOOST_CHECK_EQUAL(vAddr.size(), 1U);
    BOOST_CHECK_EQUAL(vAddr[0].ToStringIPPort(), "1.2.3.4:8333");

    // The same with the maximum length plus one byte.
    payload.clear();
    payload.push_back(0x02);
    const std::vector<unsigned char> too_long_max = AddrV2Entry(BIP155_IPV4, std::vector<unsigned char>(MAX_ADDRV2_SIZE + 1, 0x02), 8333);
    payload.insert(payload.end(), too_long_max.begin(), too_long_max.end());
    payload.insert(payload.end(), valid.begin(), valid.end());
    CDataStream stream_too_long_max(SER_NETWORK, PROTOCOL_VERSION);
    stream_too_long_max.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    vAddr.clear();
    BOOST_CHECK_EQUAL(DecodeAddrV2Message(stream_too_long_max, vAddr), 2U);
    BOOST_CHECK_EQUAL(vAddr.size(), 1U);
    BOOST_CHECK_EQUAL(vAddr[0].ToStringIPPort(), "1.2.3.4:8333");

    // An address that announces more bytes than the message contains cannot be
    // skipped completely. The decoding of the message is aborted in that case,
    // so that the remaining bytes are not parsed from a shifted position.
    payload.clear();
    payload.push_back(0x02);
    const std::vector<unsigned char> truncated_entry = AddrV2Entry(BIP155_IPV4, std::vector<unsigned char>(64, 0x03), 8333);
    payload.insert(payload.end(), truncated_entry.begin(), truncated_entry.end());
    payload.insert(payload.end(), valid.begin(), valid.end());
    // Cut the address bytes of the first entry in half.
    payload.resize(payload.size() - truncated_entry.size() + truncated_entry.size() / 2);
    CDataStream stream_out_of_sync(SER_NETWORK, PROTOCOL_VERSION);
    stream_out_of_sync.write(reinterpret_cast<const char*>(payload.data()), payload.size());
    vAddr.clear();
    BOOST_CHECK_EQUAL(DecodeAddrV2Message(stream_out_of_sync, vAddr), 2U);
    BOOST_CHECK(vAddr.empty());
}

BOOST_AUTO_TEST_CASE(netbase_onion_subnet)
{
    // Tor v3 onion addresses have no legacy (pre-BIP155) representation and
    // are therefore not supported by the subnet model; they must be rejected
    // explicitly instead of silently matching every onion address.
    const std::string onion = "aebagbafaydqqcikbmga2dqpcaireeyuculbogazdinryhi6d4qcmeqd.onion";
    CSubNet subnet;
    BOOST_CHECK(!LookupSubNet(onion.c_str(), subnet));
    BOOST_CHECK(!subnet.IsValid());
    BOOST_CHECK(!CSubNet(ResolveIP(onion.c_str())).IsValid());
    BOOST_CHECK(!CSubNet(ResolveIP(onion.c_str())).Match(ResolveIP(onion.c_str())));

    // The same holds for I2P addresses.
    const std::string i2p = "aaaqeayeaudaocajbifqydiob4ibceqtcqkrmfyydenbwha5dypq.b32.i2p";
    CSubNet i2p_subnet;
    BOOST_CHECK(!LookupSubNet(i2p.c_str(), i2p_subnet));
    BOOST_CHECK(!CSubNet(ResolveIP(i2p.c_str())).IsValid());
}

BOOST_AUTO_TEST_CASE(subnet_test)
{

    BOOST_CHECK(ResolveSubNet("1.2.3.0/24") == ResolveSubNet("1.2.3.0/255.255.255.0"));
    BOOST_CHECK(ResolveSubNet("1.2.3.0/24") != ResolveSubNet("1.2.4.0/255.255.255.0"));
    BOOST_CHECK(ResolveSubNet("1.2.3.0/24").Match(ResolveIP("1.2.3.4")));
    BOOST_CHECK(!ResolveSubNet("1.2.2.0/24").Match(ResolveIP("1.2.3.4")));
    BOOST_CHECK(ResolveSubNet("1.2.3.4").Match(ResolveIP("1.2.3.4")));
    BOOST_CHECK(ResolveSubNet("1.2.3.4/32").Match(ResolveIP("1.2.3.4")));
    BOOST_CHECK(!ResolveSubNet("1.2.3.4").Match(ResolveIP("5.6.7.8")));
    BOOST_CHECK(!ResolveSubNet("1.2.3.4/32").Match(ResolveIP("5.6.7.8")));
    BOOST_CHECK(ResolveSubNet("::ffff:127.0.0.1").Match(ResolveIP("127.0.0.1")));
    BOOST_CHECK(ResolveSubNet("1:2:3:4:5:6:7:8").Match(ResolveIP("1:2:3:4:5:6:7:8")));
    BOOST_CHECK(!ResolveSubNet("1:2:3:4:5:6:7:8").Match(ResolveIP("1:2:3:4:5:6:7:9")));
    BOOST_CHECK(ResolveSubNet("1:2:3:4:5:6:7:0/112").Match(ResolveIP("1:2:3:4:5:6:7:1234")));
    BOOST_CHECK(ResolveSubNet("192.168.0.1/24").Match(ResolveIP("192.168.0.2")));
    BOOST_CHECK(ResolveSubNet("192.168.0.20/29").Match(ResolveIP("192.168.0.18")));
    BOOST_CHECK(ResolveSubNet("1.2.2.1/24").Match(ResolveIP("1.2.2.4")));
    BOOST_CHECK(ResolveSubNet("1.2.2.110/31").Match(ResolveIP("1.2.2.111")));
    BOOST_CHECK(ResolveSubNet("1.2.2.20/26").Match(ResolveIP("1.2.2.63")));
    // All-Matching IPv6 Matches arbitrary IPv4 and IPv6
    BOOST_CHECK(ResolveSubNet("::/0").Match(ResolveIP("1:2:3:4:5:6:7:1234")));
    BOOST_CHECK(ResolveSubNet("::/0").Match(ResolveIP("1.2.3.4")));
    // All-Matching IPv4 does not Match IPv6
    BOOST_CHECK(!ResolveSubNet("0.0.0.0/0").Match(ResolveIP("1:2:3:4:5:6:7:1234")));
    // Invalid subnets Match nothing (not even invalid addresses)
    BOOST_CHECK(!CSubNet().Match(ResolveIP("1.2.3.4")));
    BOOST_CHECK(!ResolveSubNet("").Match(ResolveIP("4.5.6.7")));
    BOOST_CHECK(!ResolveSubNet("bloop").Match(ResolveIP("0.0.0.0")));
    BOOST_CHECK(!ResolveSubNet("bloop").Match(ResolveIP("hab")));
    // Check valid/invalid
    BOOST_CHECK(ResolveSubNet("1.2.3.0/0").IsValid());
    BOOST_CHECK(!ResolveSubNet("1.2.3.0/-1").IsValid());
    BOOST_CHECK(ResolveSubNet("1.2.3.0/32").IsValid());
    BOOST_CHECK(!ResolveSubNet("1.2.3.0/33").IsValid());
    BOOST_CHECK(ResolveSubNet("1:2:3:4:5:6:7:8/0").IsValid());
    BOOST_CHECK(ResolveSubNet("1:2:3:4:5:6:7:8/33").IsValid());
    BOOST_CHECK(!ResolveSubNet("1:2:3:4:5:6:7:8/-1").IsValid());
    BOOST_CHECK(ResolveSubNet("1:2:3:4:5:6:7:8/128").IsValid());
    BOOST_CHECK(!ResolveSubNet("1:2:3:4:5:6:7:8/129").IsValid());
    BOOST_CHECK(!ResolveSubNet("fuzzy").IsValid());

    //CNetAddr constructor test
    BOOST_CHECK(CSubNet(ResolveIP("127.0.0.1")).IsValid());
    BOOST_CHECK(CSubNet(ResolveIP("127.0.0.1")).Match(ResolveIP("127.0.0.1")));
    BOOST_CHECK(!CSubNet(ResolveIP("127.0.0.1")).Match(ResolveIP("127.0.0.2")));
    BOOST_CHECK(CSubNet(ResolveIP("127.0.0.1")).ToString() == "127.0.0.1/32");

    CSubNet subnet = CSubNet(ResolveIP("1.2.3.4"), 32);
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.4/32");
    subnet = CSubNet(ResolveIP("1.2.3.4"), 8);
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/8");
    subnet = CSubNet(ResolveIP("1.2.3.4"), 0);
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/0");

    subnet = CSubNet(ResolveIP("1.2.3.4"), ResolveIP("255.255.255.255"));
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.4/32");
    subnet = CSubNet(ResolveIP("1.2.3.4"), ResolveIP("255.0.0.0"));
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/8");
    subnet = CSubNet(ResolveIP("1.2.3.4"), ResolveIP("0.0.0.0"));
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/0");

    BOOST_CHECK(CSubNet(ResolveIP("1:2:3:4:5:6:7:8")).IsValid());
    BOOST_CHECK(CSubNet(ResolveIP("1:2:3:4:5:6:7:8")).Match(ResolveIP("1:2:3:4:5:6:7:8")));
    BOOST_CHECK(!CSubNet(ResolveIP("1:2:3:4:5:6:7:8")).Match(ResolveIP("1:2:3:4:5:6:7:9")));
    BOOST_CHECK(CSubNet(ResolveIP("1:2:3:4:5:6:7:8")).ToString() == "1:2:3:4:5:6:7:8/128");

    subnet = ResolveSubNet("1.2.3.4/255.255.255.255");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.4/32");
    subnet = ResolveSubNet("1.2.3.4/255.255.255.254");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.4/31");
    subnet = ResolveSubNet("1.2.3.4/255.255.255.252");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.4/30");
    subnet = ResolveSubNet("1.2.3.4/255.255.255.248");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.0/29");
    subnet = ResolveSubNet("1.2.3.4/255.255.255.240");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.0/28");
    subnet = ResolveSubNet("1.2.3.4/255.255.255.224");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.0/27");
    subnet = ResolveSubNet("1.2.3.4/255.255.255.192");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.0/26");
    subnet = ResolveSubNet("1.2.3.4/255.255.255.128");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.0/25");
    subnet = ResolveSubNet("1.2.3.4/255.255.255.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.3.0/24");
    subnet = ResolveSubNet("1.2.3.4/255.255.254.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.2.0/23");
    subnet = ResolveSubNet("1.2.3.4/255.255.252.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/22");
    subnet = ResolveSubNet("1.2.3.4/255.255.248.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/21");
    subnet = ResolveSubNet("1.2.3.4/255.255.240.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/20");
    subnet = ResolveSubNet("1.2.3.4/255.255.224.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/19");
    subnet = ResolveSubNet("1.2.3.4/255.255.192.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/18");
    subnet = ResolveSubNet("1.2.3.4/255.255.128.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/17");
    subnet = ResolveSubNet("1.2.3.4/255.255.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/16");
    subnet = ResolveSubNet("1.2.3.4/255.254.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/15");
    subnet = ResolveSubNet("1.2.3.4/255.252.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/14");
    subnet = ResolveSubNet("1.2.3.4/255.248.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/13");
    subnet = ResolveSubNet("1.2.3.4/255.240.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/12");
    subnet = ResolveSubNet("1.2.3.4/255.224.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/11");
    subnet = ResolveSubNet("1.2.3.4/255.192.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/10");
    subnet = ResolveSubNet("1.2.3.4/255.128.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/9");
    subnet = ResolveSubNet("1.2.3.4/255.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.0.0.0/8");
    subnet = ResolveSubNet("1.2.3.4/254.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/7");
    subnet = ResolveSubNet("1.2.3.4/252.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/6");
    subnet = ResolveSubNet("1.2.3.4/248.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/5");
    subnet = ResolveSubNet("1.2.3.4/240.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/4");
    subnet = ResolveSubNet("1.2.3.4/224.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/3");
    subnet = ResolveSubNet("1.2.3.4/192.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/2");
    subnet = ResolveSubNet("1.2.3.4/128.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/1");
    subnet = ResolveSubNet("1.2.3.4/0.0.0.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "0.0.0.0/0");

    subnet = ResolveSubNet("1:2:3:4:5:6:7:8/ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1:2:3:4:5:6:7:8/128");
    subnet = ResolveSubNet("1:2:3:4:5:6:7:8/ffff:0000:0000:0000:0000:0000:0000:0000");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1::/16");
    subnet = ResolveSubNet("1:2:3:4:5:6:7:8/0000:0000:0000:0000:0000:0000:0000:0000");
    BOOST_CHECK_EQUAL(subnet.ToString(), "::/0");
    subnet = ResolveSubNet("1.2.3.4/255.255.232.0");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1.2.0.0/255.255.232.0");
    subnet = ResolveSubNet("1:2:3:4:5:6:7:8/ffff:ffff:ffff:fffe:ffff:ffff:ffff:ff0f");
    BOOST_CHECK_EQUAL(subnet.ToString(), "1:2:3:4:5:6:7:8/ffff:ffff:ffff:fffe:ffff:ffff:ffff:ff0f");

}

BOOST_AUTO_TEST_CASE(netbase_getgroup)
{

    BOOST_CHECK(ResolveIP("127.0.0.1").GetGroup() == std::vector<unsigned char>({0})); // Local -> !Routable()
    BOOST_CHECK(ResolveIP("257.0.0.1").GetGroup() == std::vector<unsigned char>({0})); // !Valid -> !Routable()
    BOOST_CHECK(ResolveIP("10.0.0.1").GetGroup() == std::vector<unsigned char>({0})); // RFC1918 -> !Routable()
    BOOST_CHECK(ResolveIP("169.254.1.1").GetGroup() == std::vector<unsigned char>({0})); // RFC3927 -> !Routable()
    BOOST_CHECK(ResolveIP("1.2.3.4").GetGroup() == std::vector<unsigned char>({(unsigned char)NET_IPV4, 1, 2})); // IPv4
    BOOST_CHECK(ResolveIP("::FFFF:0:102:304").GetGroup() == std::vector<unsigned char>({(unsigned char)NET_IPV4, 1, 2})); // RFC6145
    BOOST_CHECK(ResolveIP("64:FF9B::102:304").GetGroup() == std::vector<unsigned char>({(unsigned char)NET_IPV4, 1, 2})); // RFC6052
    BOOST_CHECK(ResolveIP("2002:102:304:9999:9999:9999:9999:9999").GetGroup() == std::vector<unsigned char>({(unsigned char)NET_IPV4, 1, 2})); // RFC3964
    BOOST_CHECK(ResolveIP("2001:0:9999:9999:9999:9999:FEFD:FCFB").GetGroup() == std::vector<unsigned char>({(unsigned char)NET_IPV4, 1, 2})); // RFC4380
    BOOST_CHECK(ResolveIP("FD87:D87E:EB43:edb1:8e4:3588:e546:35ca").GetGroup() == std::vector<unsigned char>({(unsigned char)NET_ONION, 239})); // Tor
    BOOST_CHECK(ResolveIP("2001:470:abcd:9999:9999:9999:9999:9999").GetGroup() == std::vector<unsigned char>({(unsigned char)NET_IPV6, 32, 1, 4, 112, 175})); //he.net
    BOOST_CHECK(ResolveIP("2001:2001:9999:9999:9999:9999:9999:9999").GetGroup() == std::vector<unsigned char>({(unsigned char)NET_IPV6, 32, 1, 32, 1})); //IPv6

    // baz.net sha256 hash: 12929400eb4607c4ac075f087167e75286b179c693eb059a01774b864e8fe505
    std::vector<unsigned char> internal_group = {NET_INTERNAL, 0x12, 0x92, 0x94, 0x00, 0xeb, 0x46, 0x07, 0xc4, 0xac, 0x07};
    BOOST_CHECK(CreateInternal("baz.net").GetGroup() == internal_group);
}

BOOST_AUTO_TEST_CASE(netbase_parsenetwork)
{
    BOOST_CHECK_EQUAL(ParseNetwork("ipv4"), NET_IPV4);
    BOOST_CHECK_EQUAL(ParseNetwork("ipv6"), NET_IPV6);
    BOOST_CHECK_EQUAL(ParseNetwork("onion"), NET_ONION);
    BOOST_CHECK_EQUAL(ParseNetwork("tor"), NET_ONION);

    BOOST_CHECK_EQUAL(ParseNetwork("IPv4"), NET_IPV4);
    BOOST_CHECK_EQUAL(ParseNetwork("IPv6"), NET_IPV6);
    BOOST_CHECK_EQUAL(ParseNetwork("ONION"), NET_ONION);
    BOOST_CHECK_EQUAL(ParseNetwork("TOR"), NET_ONION);

    BOOST_CHECK_EQUAL(ParseNetwork(":)"), NET_UNROUTABLE);
    BOOST_CHECK_EQUAL(ParseNetwork("tÖr"), NET_UNROUTABLE);
    BOOST_CHECK_EQUAL(ParseNetwork("\xfe\xff"), NET_UNROUTABLE);
    BOOST_CHECK_EQUAL(ParseNetwork(""), NET_UNROUTABLE);
}

BOOST_AUTO_TEST_CASE(netpermissions_test)
{
    std::string error;
    NetWhitebindPermissions whitebindPermissions;
    NetWhitelistPermissions whitelistPermissions;

    // Detect invalid white bind
    BOOST_CHECK(!NetWhitebindPermissions::TryParse("", whitebindPermissions, error));
    BOOST_CHECK(error.find("Cannot resolve -whitebind address") != std::string::npos);
    BOOST_CHECK(!NetWhitebindPermissions::TryParse("127.0.0.1", whitebindPermissions, error));
    BOOST_CHECK(error.find("Need to specify a port with -whitebind") != std::string::npos);
    BOOST_CHECK(!NetWhitebindPermissions::TryParse("", whitebindPermissions, error));

    // If no permission flags, assume backward compatibility
    BOOST_CHECK(NetWhitebindPermissions::TryParse("1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK(error.empty());
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_ISIMPLICIT);
    BOOST_CHECK(NetPermissions::HasFlag(whitebindPermissions.m_flags, PF_ISIMPLICIT));
    NetPermissions::ClearFlag(whitebindPermissions.m_flags, PF_ISIMPLICIT);
    BOOST_CHECK(!NetPermissions::HasFlag(whitebindPermissions.m_flags, PF_ISIMPLICIT));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_NONE);
    NetPermissions::AddFlag(whitebindPermissions.m_flags, PF_ISIMPLICIT);
    BOOST_CHECK(NetPermissions::HasFlag(whitebindPermissions.m_flags, PF_ISIMPLICIT));

    // Can set one permission
    BOOST_CHECK(NetWhitebindPermissions::TryParse("bloom@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_BLOOMFILTER);
    BOOST_CHECK(NetWhitebindPermissions::TryParse("@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_NONE);

    // Happy path, can parse flags
    BOOST_CHECK(NetWhitebindPermissions::TryParse("bloom,forcerelay@1.2.3.4:32", whitebindPermissions, error));
    // forcerelay should also activate the relay permission
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_BLOOMFILTER | PF_FORCERELAY | PF_RELAY);
    BOOST_CHECK(NetWhitebindPermissions::TryParse("bloom,relay,noban@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_BLOOMFILTER | PF_RELAY | PF_NOBAN);
    BOOST_CHECK(NetWhitebindPermissions::TryParse("bloom,forcerelay,noban@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK(NetWhitebindPermissions::TryParse("all@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_ALL);

    // Allow dups
    BOOST_CHECK(NetWhitebindPermissions::TryParse("bloom,relay,noban,noban@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_BLOOMFILTER | PF_RELAY | PF_NOBAN);

    // Allow empty
    BOOST_CHECK(NetWhitebindPermissions::TryParse("bloom,relay,,noban@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_BLOOMFILTER | PF_RELAY | PF_NOBAN);
    BOOST_CHECK(NetWhitebindPermissions::TryParse(",@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_NONE);
    BOOST_CHECK(NetWhitebindPermissions::TryParse(",,@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK_EQUAL(whitebindPermissions.m_flags, PF_NONE);

    // Detect invalid flag
    BOOST_CHECK(!NetWhitebindPermissions::TryParse("bloom,forcerelay,oopsie@1.2.3.4:32", whitebindPermissions, error));
    BOOST_CHECK(error.find("Invalid P2P permission") != std::string::npos);

    // Check whitelist error
    BOOST_CHECK(!NetWhitelistPermissions::TryParse("bloom,forcerelay,noban@1.2.3.4:32", whitelistPermissions, error));
    BOOST_CHECK(error.find("Invalid netmask specified in -whitelist") != std::string::npos);

    // Happy path for whitelist parsing
    BOOST_CHECK(NetWhitelistPermissions::TryParse("noban@1.2.3.4", whitelistPermissions, error));
    BOOST_CHECK_EQUAL(whitelistPermissions.m_flags, PF_NOBAN);
    BOOST_CHECK(NetWhitelistPermissions::TryParse("bloom,forcerelay,noban,relay@1.2.3.4/32", whitelistPermissions, error));
    BOOST_CHECK_EQUAL(whitelistPermissions.m_flags, PF_BLOOMFILTER | PF_FORCERELAY | PF_NOBAN | PF_RELAY);
    BOOST_CHECK(error.empty());
    BOOST_CHECK_EQUAL(whitelistPermissions.m_subnet.ToString(), "1.2.3.4/32");
    BOOST_CHECK(NetWhitelistPermissions::TryParse("bloom,forcerelay,noban,relay,mempool@1.2.3.4/32", whitelistPermissions, error));

    const auto strings = NetPermissions::ToStrings(PF_ALL);
    BOOST_CHECK_EQUAL(strings.size(), 5);
    BOOST_CHECK(std::find(strings.begin(), strings.end(), "bloomfilter") != strings.end());
    BOOST_CHECK(std::find(strings.begin(), strings.end(), "forcerelay") != strings.end());
    BOOST_CHECK(std::find(strings.begin(), strings.end(), "relay") != strings.end());
    BOOST_CHECK(std::find(strings.begin(), strings.end(), "noban") != strings.end());
    BOOST_CHECK(std::find(strings.begin(), strings.end(), "mempool") != strings.end());
}

BOOST_AUTO_TEST_CASE(netbase_network_names_and_timeval)
{
    BOOST_CHECK_EQUAL(GetNetworkName(NET_UNROUTABLE), "not_publicly_routable");
    BOOST_CHECK_EQUAL(GetNetworkName(NET_IPV4), "ipv4");
    BOOST_CHECK_EQUAL(GetNetworkName(NET_IPV6), "ipv6");
    BOOST_CHECK_EQUAL(GetNetworkName(NET_ONION), "onion");
    BOOST_CHECK_EQUAL(GetNetworkName(NET_I2P), "i2p");
    BOOST_CHECK_EQUAL(GetNetworkName(NET_INTERNAL), "internal");
    BOOST_CHECK_EQUAL(GetNetworkName(NET_MAX), "not_publicly_routable");

    const auto public_names = GetNetworkNames(false);
    BOOST_CHECK(std::find(public_names.begin(), public_names.end(), "ipv4") != public_names.end());
    BOOST_CHECK(std::find(public_names.begin(), public_names.end(), "ipv6") != public_names.end());
    BOOST_CHECK(std::find(public_names.begin(), public_names.end(), "onion") != public_names.end());
    BOOST_CHECK(std::find(public_names.begin(), public_names.end(), "i2p") != public_names.end());
    BOOST_CHECK(std::find(public_names.begin(), public_names.end(), "not_publicly_routable") == public_names.end());
    BOOST_CHECK(std::find(public_names.begin(), public_names.end(), "internal") == public_names.end());

    const auto all_names = GetNetworkNames(true);
    BOOST_CHECK_EQUAL(all_names.size(), public_names.size() + 1);
    BOOST_CHECK_EQUAL(all_names.back(), "not_publicly_routable");

    const timeval tv0 = MillisToTimeval(0);
    BOOST_CHECK_EQUAL(tv0.tv_sec, 0);
    BOOST_CHECK_EQUAL(tv0.tv_usec, 0);

    const timeval tv500 = MillisToTimeval(500);
    BOOST_CHECK_EQUAL(tv500.tv_sec, 0);
    BOOST_CHECK_EQUAL(tv500.tv_usec, 500000);

    const timeval tv1234 = MillisToTimeval(1234);
    BOOST_CHECK_EQUAL(tv1234.tv_sec, 1);
    BOOST_CHECK_EQUAL(tv1234.tv_usec, 234000);

    const timeval tv5000 = MillisToTimeval(5000);
    BOOST_CHECK_EQUAL(tv5000.tv_sec, 5);
    BOOST_CHECK_EQUAL(tv5000.tv_usec, 0);

    BOOST_CHECK(!NetworkErrorString(0).empty());
    BOOST_CHECK(!NetworkErrorString(ECONNREFUSED).empty());
    BOOST_CHECK(!NetworkErrorString(ETIMEDOUT).empty());
}

BOOST_AUTO_TEST_CASE(netbase_lookup_and_subnet_edge_cases)
{
    std::vector<CNetAddr> ips;
    BOOST_CHECK(!LookupHost("", ips, 1, false));
    BOOST_CHECK(!LookupHost("not-an-ip.invalid", ips, 1, false));
    BOOST_CHECK(LookupHost("192.0.2.1", ips, 1, false));
    BOOST_REQUIRE_EQUAL(ips.size(), 1U);
    BOOST_CHECK_EQUAL(ips[0].ToString(), "192.0.2.1");

    CNetAddr single;
    BOOST_CHECK(!LookupHost("", single, false));
    BOOST_CHECK(LookupHost("2001:db8::1", single, false));
    BOOST_CHECK(single.IsIPv6());

    // Tor v3 and I2P special addresses resolve without DNS
    BOOST_CHECK(LookupHost("pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion", single, false));
    BOOST_CHECK(single.IsTor());
    BOOST_CHECK(LookupHost("udhdrtrcetjm5sxzskjyr5ztpeszydbh4dpl3pl4utgqqw2v4jna.b32.i2p", single, false));
    BOOST_CHECK(single.IsI2P());

    // Lookup with ports (explicit, default, bracketed IPv6, invalid)
    CService svc;
    BOOST_CHECK(!Lookup("", svc, 8555, false));
    BOOST_CHECK(!Lookup("192.0.2.1:99999", svc, 8555, false));
    BOOST_CHECK(!Lookup("192.0.2.1:-1", svc, 8555, false));
    BOOST_CHECK(!Lookup("192.0.2.1:abc", svc, 8555, false));
    BOOST_CHECK(Lookup("192.0.2.1", svc, 8555, false));
    BOOST_CHECK_EQUAL(svc.GetPort(), 8555);
    BOOST_CHECK(Lookup("192.0.2.1:1234", svc, 8555, false));
    BOOST_CHECK_EQUAL(svc.GetPort(), 1234);
    BOOST_CHECK(Lookup("[2001:db8::2]:4321", svc, 8555, false));
    BOOST_CHECK_EQUAL(svc.GetPort(), 4321);

    std::vector<CService> svcs;
    BOOST_CHECK(!Lookup("", svcs, 8555, false, 4));
    BOOST_CHECK(Lookup("192.0.2.5:8555", svcs, 9999, false, 4));
    BOOST_REQUIRE_EQUAL(svcs.size(), 1U);
    BOOST_CHECK_EQUAL(svcs[0].GetPort(), 8555);

    // LookupSubNet edge cases
    CSubNet sub;
    BOOST_CHECK(!LookupSubNet("", sub));
    BOOST_CHECK(!LookupSubNet("192.0.2.0/33", sub));
    BOOST_CHECK(!LookupSubNet("192.0.2.0/-1", sub));
    BOOST_CHECK(!LookupSubNet("192.0.2.0/notamask", sub));
    BOOST_CHECK(!LookupSubNet("2001:db8::/129", sub));
    BOOST_CHECK(LookupSubNet("192.0.2.10", sub));
    BOOST_CHECK(sub.IsValid());
    BOOST_CHECK(sub.Match(ResolveIP("192.0.2.10")));
    BOOST_CHECK(!sub.Match(ResolveIP("192.0.2.11")));
    BOOST_CHECK(LookupSubNet("192.0.2.0/255.255.255.0", sub));
    BOOST_CHECK(sub.Match(ResolveIP("192.0.2.42")));
    BOOST_CHECK(!sub.Match(ResolveIP("192.0.3.42")));
    BOOST_CHECK(LookupSubNet("2001:470::/32", sub));
    BOOST_CHECK(sub.Match(ResolveIP("2001:470::dead:beef")));
    BOOST_CHECK(!sub.Match(ResolveIP("2001:471::1")));
}

BOOST_AUTO_TEST_CASE(netbase_proxy_configuration_and_socket_utils)
{
    proxyType invalid_proxy;
    BOOST_CHECK(!invalid_proxy.IsValid());
    BOOST_CHECK(!SetProxy(NET_INTERNAL, invalid_proxy));
    BOOST_CHECK(!SetNameProxy(invalid_proxy));

    // Use NET_INTERNAL so routable network proxy globals remain untouched for other suites.
    const CService proxy_svc(LookupNumeric("127.0.0.1", 9050));
    const proxyType valid_proxy(proxy_svc, true);
    BOOST_CHECK(valid_proxy.IsValid());
    BOOST_CHECK(SetProxy(NET_INTERNAL, valid_proxy));
    proxyType fetched;
    BOOST_CHECK(GetProxy(NET_INTERNAL, fetched));
    BOOST_CHECK(fetched.proxy == proxy_svc);
    BOOST_CHECK(fetched.randomize_credentials);
    BOOST_CHECK(IsProxy(proxy_svc));
    BOOST_CHECK(!IsProxy(ResolveIP("198.51.100.7")));

    // Socket utility lifecycle on a local IPv4 socket
    SOCKET sock = CreateSocket(LookupNumeric("127.0.0.1", 1));
    BOOST_REQUIRE(sock != INVALID_SOCKET);
    BOOST_CHECK(SetSocketNonBlocking(sock, true));
    BOOST_CHECK(SetSocketNonBlocking(sock, false));
    BOOST_CHECK(SetSocketNoDelay(sock));
    BOOST_CHECK(CloseSocket(sock));
    BOOST_CHECK_EQUAL(sock, INVALID_SOCKET);
    BOOST_CHECK(!CloseSocket(sock));
    BOOST_CHECK(!SetSocketNoDelay(INVALID_SOCKET));
}

namespace {

// Minimal deterministic loopback mock SOCKS5 server for single-connection tests.
struct LoopbackSocksServer {
    SOCKET listen_sock{INVALID_SOCKET};
    uint16_t port{0};
    std::thread worker;

    explicit LoopbackSocksServer(std::function<void(SOCKET)> handler)
    {
        listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        BOOST_REQUIRE(listen_sock != INVALID_SOCKET);
        int opt = 1;
        setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        BOOST_REQUIRE_EQUAL(bind(listen_sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)), 0);
        BOOST_REQUIRE_EQUAL(listen(listen_sock, 1), 0);

        socklen_t len = sizeof(addr);
        BOOST_REQUIRE_EQUAL(getsockname(listen_sock, reinterpret_cast<struct sockaddr*>(&addr), &len), 0);
        port = ntohs(addr.sin_port);

        worker = std::thread([this, fn = std::move(handler)]() {
            struct sockaddr_in peer{};
            socklen_t peer_len = sizeof(peer);
            SOCKET client = accept(listen_sock, reinterpret_cast<struct sockaddr*>(&peer), &peer_len);
            if (client != INVALID_SOCKET) {
                fn(client);
                CloseSocket(client);
            }
        });
    }

    ~LoopbackSocksServer()
    {
        if (worker.joinable()) {
            worker.join();
        }
        CloseSocket(listen_sock);
    }

    static bool RecvExact(SOCKET s, size_t n)
    {
        std::vector<uint8_t> buf(n);
        size_t got = 0;
        while (got < n) {
            ssize_t r = recv(s, reinterpret_cast<char*>(buf.data() + got), n - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    }

    static void SendBytes(SOCKET s, const std::vector<uint8_t>& data)
    {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t r = send(s, reinterpret_cast<const char*>(data.data() + sent), data.size() - sent, MSG_NOSIGNAL);
            if (r <= 0) break;
            sent += static_cast<size_t>(r);
        }
    }
};

bool RunProxyTest(const std::string& dest, int dest_port, bool randomize_creds,
                  std::function<void(SOCKET)> server_handler, bool* proxy_conn_failed = nullptr)
{
    LoopbackSocksServer srv(std::move(server_handler));
    const proxyType proxy(LookupNumeric("127.0.0.1", srv.port), randomize_creds);
    SOCKET s = CreateSocket(proxy.proxy);
    BOOST_REQUIRE(s != INVALID_SOCKET);
    const bool ok = ConnectThroughProxy(proxy, dest, dest_port, s, 2000, proxy_conn_failed);
    CloseSocket(s);
    return ok;
}

} // namespace

BOOST_AUTO_TEST_CASE(netbase_connect_through_proxy_socks5)
{
    // Reset global interrupt flag (may have been set by CConnman::Interrupt in earlier suites).
    InterruptSocks5(false);

    // 1. Success: NOAUTH + IPv4 reply
    BOOST_CHECK(RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 3)) return; // 05 01 00
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00});
        if (!LoopbackSocksServer::RecvExact(c, 4 + 1 + 11 + 2)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00, 0x00, 0x01, 127, 0, 0, 1, 0x21, 0x6b});
    }));

    // 2. Success: NOAUTH + IPv6 reply
    BOOST_CHECK(RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 3)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00});
        if (!LoopbackSocksServer::RecvExact(c, 4 + 1 + 11 + 2)) return;
        std::vector<uint8_t> reply = {0x05, 0x00, 0x00, 0x04};
        reply.insert(reply.end(), 16, 0x00);
        reply.push_back(0x21);
        reply.push_back(0x6b);
        LoopbackSocksServer::SendBytes(c, reply);
    }));

    // 3. Success: NOAUTH + DOMAINNAME reply
    BOOST_CHECK(RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 3)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00});
        if (!LoopbackSocksServer::RecvExact(c, 4 + 1 + 11 + 2)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00, 0x00, 0x03, 0x04, 't', 'e', 's', 't', 0x21, 0x6b});
    }));

    // 4. Success: USER_PASS auth with randomized credentials
    BOOST_CHECK(RunProxyTest("example.com", 8555, true, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 4)) return; // 05 02 00 02
        LoopbackSocksServer::SendBytes(c, {0x05, 0x02});
        uint8_t hdr[2];
        if (recv(c, reinterpret_cast<char*>(hdr), 2, MSG_WAITALL) != 2) return;
        if (!LoopbackSocksServer::RecvExact(c, hdr[1])) return;
        uint8_t plen = 0;
        if (recv(c, reinterpret_cast<char*>(&plen), 1, MSG_WAITALL) != 1) return;
        if (!LoopbackSocksServer::RecvExact(c, plen)) return;
        LoopbackSocksServer::SendBytes(c, {0x01, 0x00});
        if (!LoopbackSocksServer::RecvExact(c, 4 + 1 + 11 + 2)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00, 0x00, 0x01, 127, 0, 0, 1, 0x21, 0x6b});
    }));

    // 5. Failure: USER_PASS auth rejected (status != 0x00)
    BOOST_CHECK(!RunProxyTest("example.com", 8555, true, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 4)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x02});
        uint8_t hdr[2];
        if (recv(c, reinterpret_cast<char*>(hdr), 2, MSG_WAITALL) != 2) return;
        if (!LoopbackSocksServer::RecvExact(c, hdr[1])) return;
        uint8_t plen = 0;
        if (recv(c, reinterpret_cast<char*>(&plen), 1, MSG_WAITALL) != 1) return;
        if (!LoopbackSocksServer::RecvExact(c, plen)) return;
        LoopbackSocksServer::SendBytes(c, {0x01, 0x01});
    }));

    // 6. Failure: Hostname > 255 bytes rejected before handshake
    BOOST_CHECK(!RunProxyTest(std::string(256, 'a'), 8555, false, [](SOCKET) {}));

    // 7. Failure: Wrong SOCKS version in greeting
    BOOST_CHECK(!RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 3)) return;
        LoopbackSocksServer::SendBytes(c, {0x04, 0x00});
    }));

    // 8. Failure: Unsupported auth method (0xFF)
    BOOST_CHECK(!RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 3)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0xFF});
    }));

    // 9. Failure: Wrong SOCKS version in connect reply
    BOOST_CHECK(!RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 3)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00});
        if (!LoopbackSocksServer::RecvExact(c, 4 + 1 + 11 + 2)) return;
        LoopbackSocksServer::SendBytes(c, {0x04, 0x00, 0x00, 0x01});
    }));

    // 10. Failure: Non-zero RSV byte in connect reply
    BOOST_CHECK(!RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 3)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00});
        if (!LoopbackSocksServer::RecvExact(c, 4 + 1 + 11 + 2)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00, 0x01, 0x01});
    }));

    // 11. Failure: Unknown ATYP in connect reply
    BOOST_CHECK(!RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        if (!LoopbackSocksServer::RecvExact(c, 3)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00});
        if (!LoopbackSocksServer::RecvExact(c, 4 + 1 + 11 + 2)) return;
        LoopbackSocksServer::SendBytes(c, {0x05, 0x00, 0x00, 0x99});
    }));

    // 12. Failure: Exercise all SOCKS5Reply error codes (0x01..0x08 + unknown 0x09)
    for (uint8_t code : std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09}) {
        BOOST_CHECK(!RunProxyTest("example.com", 8555, false, [code](SOCKET c) {
            if (!LoopbackSocksServer::RecvExact(c, 3)) return;
            LoopbackSocksServer::SendBytes(c, {0x05, 0x00});
            if (!LoopbackSocksServer::RecvExact(c, 4 + 1 + 11 + 2)) return;
            LoopbackSocksServer::SendBytes(c, {0x05, code, 0x00, 0x01});
        }));
    }

    // 13. Failure: Premature EOF during greeting / reply
    BOOST_CHECK(!RunProxyTest("example.com", 8555, false, [](SOCKET) {}));

    // 14. Failure: InterruptSocks5 aborts recv cleanly
    InterruptSocks5(true);
    BOOST_CHECK(!RunProxyTest("example.com", 8555, false, [](SOCKET c) {
        LoopbackSocksServer::RecvExact(c, 3);
    }));
    InterruptSocks5(false);

    // 15. Failure: Unreachable proxy port sets outProxyConnectionFailed = true
    SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOST_REQUIRE(probe != INVALID_SOCKET);
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    BOOST_REQUIRE_EQUAL(bind(probe, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)), 0);
    socklen_t len = sizeof(addr);
    BOOST_REQUIRE_EQUAL(getsockname(probe, reinterpret_cast<struct sockaddr*>(&addr), &len), 0);
    const uint16_t unused_port = ntohs(addr.sin_port);
    CloseSocket(probe);

    bool proxy_failed = false;
    const proxyType dead_proxy(LookupNumeric("127.0.0.1", unused_port), false);
    SOCKET s = CreateSocket(dead_proxy.proxy);
    BOOST_REQUIRE(s != INVALID_SOCKET);
    BOOST_CHECK(!ConnectThroughProxy(dead_proxy, "example.com", 8555, s, 500, &proxy_failed));
    BOOST_CHECK(proxy_failed);
    CloseSocket(s);
}

BOOST_AUTO_TEST_SUITE_END()
