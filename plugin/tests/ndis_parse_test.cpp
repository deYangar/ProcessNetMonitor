// NDIS 帧解析 golden 测试：真实抓到的 Fragment（n7/n8，2026-12-29，Win11 26300 + Intel AX211 Wi-Fi）
// 加手工构造的有线/异常样本，断言 NdisClassifyFrame 的分类、方向、MAC 位置与 NdisPseudoPid 的性质。
// 只链接 src/ndis_frame.cpp，不依赖 DLL 其他部分。
// 用法：cl /EHsc /std:c++17 tests/ndis_parse_test.cpp src/ndis_frame.cpp && ndis_parse_test.exe
#include "../src/ndis_capture.h"
#include <stdio.h>
#include <algorithm>
#include <string>
#include <vector>

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) g_pass++; else { g_fail++; printf("  FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static std::vector<uint8_t> Hex(const char* s) {
    std::vector<uint8_t> v;
    for (const char* p = s; *p;) {
        while (*p == ' ' || *p == '\t' || *p == '\n') p++;
        if (!*p) break;
        unsigned x = 0; sscanf_s(p, "%2x", &x);
        v.push_back((uint8_t)x);
        p += 2;
    }
    return v;
}
// 真实样本是 UserData 全量（12 字节属性头 + Fragment）；取 Fragment 与 FragmentSize
static void Split(const std::vector<uint8_t>& ud, const uint8_t*& frag, uint32_t& size, uint32_t& actual) {
    size = (uint32_t)ud[8] | ((uint32_t)ud[9] << 8) | ((uint32_t)ud[10] << 16) | ((uint32_t)ud[11] << 24);
    frag = ud.data() + 12;
    actual = (uint32_t)ud.size() - 12;
}
static bool MacEq(const uint8_t* a, const uint8_t* b) { return a && memcmp(a, b, 6) == 0; }

int main() {
    // 宿主地址集合（n7 时刻的实测值）：WLAN IPv4 192.168.0.115、公网 IPv6 3af7:bb2d:ec02:33e2:8769:e0de:eb70:cbe、
    // ULA fc25:8769:e0de::（排序后）
    std::vector<uint32_t> v4 = { 0x7300A8C0u };   // 192.168.0.115 network order = C0 A8 00 73 → 小端 uint32 0x7300A8C0
    std::sort(v4.begin(), v4.end());
    std::vector<uint8_t> v6;
    auto add6 = [&](const char* h) { auto b = Hex(h); v6.insert(v6.end(), b.begin(), b.end()); };
    add6("FC 25 87 69 E0 DE 00 00 00 00 00 00 00 00 00 00");
    add6("3A F7 BB 2D EC 02 33 E2 87 69 E0 DE EB 70 0C BE");
    for (size_t i = 0; i + 16 <= v6.size(); i += 16)     // 按 memcmp 序插入排序（记录数少，直接做）
        for (size_t j = i + 16; j + 16 <= v6.size(); j += 16)
            if (memcmp(&v6[j], &v6[i], 16) < 0) for (size_t k = 0; k < 16; k++) std::swap(v6[i + k], v6[j + k]);
    const uint32_t* hv4 = v4.data(); const uint8_t* hv6 = v6.data();
    const uint32_t n4 = (uint32_t)v4.size(), n6 = (uint32_t)(v6.size() / 16);

    const uint8_t hostMac[6] = { 0x4C, 0x0F, 0x3E, 0x5A, 0xA6, 0x54 };
    const uint8_t apMac[6] = { 0x14, 0xD8, 0x64, 0x31, 0xED, 0xEB };
    NdisFrame f;

    puts("1. n7 Rx IPv4 dst=host 192.168.0.115 (host)");
    {
        auto ud = Hex("17 00 00 00 17 00 00 00 97 00 00 00 88 02 24 00 4C 0F 3E 5A A6 54 14 D8 64 31 ED EB 14 D8 64 31 ED E9 10 1F 00 00 AA AA 03 00 00 00 08 00 45 00 00 75 9A 03 40 00 37 06 F2 3F 3A F7 BB 2D C0 A8 00 73 33 E2 EC 02 EB 6F FC 25 87 69 E0 DE 50 18 00 40 57 77 00 00 48 54 54 50");
        const uint8_t* fr; uint32_t sz, ac; Split(ud, fr, sz, ac);
        uint32_t plen = sz < ac ? sz : ac;
        CHECK(NdisClassifyFrame(fr, plen, false, f, hv4, n4, hv6, n6) == NdisVerdict::Host);
        CHECK(f.layout == 1 && !f.ip6 && !f.tx);
        CHECK(MacEq(f.da, hostMac) && MacEq(f.sa, apMac));
        CHECK(f.dip && f.dip[0] == 192 && f.dip[1] == 168 && f.dip[2] == 0 && f.dip[3] == 115);
        CHECK(f.sip && f.sip[0] == 0x3A && f.sip[1] == 0xF7 && f.sip[2] == 0xBB && f.sip[3] == 0x2D);
    }
    puts("2. n7 Tx IPv4 ACK src=host 192.168.0.115 (host)");
    {
        auto ud = Hex("17 00 00 00 17 00 00 00 48 00 00 00 08 01 00 80 14 D8 64 31 ED EB 4C 0F 3E 5A A6 54 14 D8 64 31 ED E9 00 00 AA AA 03 00 00 00 08 00 45 00 00 28 67 F6 40 00 80 06 00 00 C0 A8 00 73 3A F7 BB 2D EC 02 33 E2 87 69 E0 DE EB 70 01 A6 50 10 00 FF B7 5A 00 00");
        const uint8_t* fr; uint32_t sz, ac; Split(ud, fr, sz, ac);
        CHECK(NdisClassifyFrame(fr, sz < ac ? sz : ac, true, f, hv4, n4, hv6, n6) == NdisVerdict::Host);
        CHECK(f.layout == 1 && !f.ip6 && f.tx);
        CHECK(MacEq(f.sa, hostMac));
        CHECK(f.sip && f.sip[0] == 192 && f.sip[1] == 168 && f.sip[2] == 0 && f.sip[3] == 115);
    }
    puts("3. n8 bridged VM Tx ARP reply (sender MAC = host MAC, IP = VM) -> Drop");
    {
        auto ud = Hex("17 00 00 00 17 00 00 00 3C 00 00 00 08 01 00 80 5C 4D BF B4 D6 09 4C 0F 3E 5A A6 54 5C 4D BF AC D6 09 00 00 AA AA 03 00 00 00 08 06 00 01 08 00 06 04 00 02 4C 0F 3E 5A A6 54 C0 A8 00 3C 5C 4D BF AC D6 09 C0 A8 00 01 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00");
        const uint8_t* fr; uint32_t sz, ac; Split(ud, fr, sz, ac);
        CHECK(NdisClassifyFrame(fr, sz < ac ? sz : ac, true, f, hv4, n4, hv6, n6) == NdisVerdict::Drop);
        CHECK(!f.has_ip);
    }
    puts("4. n8 bridged VM Tx IPv6 2409:895b:..:6540 -> 2408:4003:..:acaa (other, src MAC = host MAC)");
    {
        auto ud = Hex("17 00 00 00 17 00 00 00 70 05 00 00 08 01 00 80 5C 4D BF B4 D6 09 4C 0F 3E 5A A6 54 5C 4D BF AC D6 09 00 00 AA AA 03 00 00 00 86 DD 60 0F 58 C8 05 28 06 40 24 09 89 5B 38 00 FF FB 00 00 72 2F 10 A7 65 40 24 08 40 03 10 2D 80 02 7E EA BA FE 22 2C AC AA E8 99 01 BB 4E FA 7C 23 58");
        const uint8_t* fr; uint32_t sz, ac; Split(ud, fr, sz, ac);
        CHECK(NdisClassifyFrame(fr, sz < ac ? sz : ac, true, f, hv4, n4, hv6, n6) == NdisVerdict::Other);
        CHECK(f.layout == 1 && f.ip6 && f.tx);
        CHECK(MacEq(f.sa, hostMac));      // Wi-Fi 桥接做 MAC 改写：VM 的帧源 MAC 是宿主的，所以不能按 MAC 聚合
        CHECK(f.sip && memcmp(f.sip, Hex("24 09 89 5B 38 00 FF FB 00 00 72 2F 10 A7 65 40").data(), 16) == 0);
        CHECK(f.dip && memcmp(f.dip, Hex("24 08 40 03 10 2D 80 02 7E EA BA FE 22 2C AC AA").data(), 16) == 0);
    }
    puts("5. Ethernet II IPv4 src=host (host, layout 2)");
    {
        auto fr = Hex("00 11 22 33 44 55 4C 0F 3E 5A A6 54 08 00 45 00 00 28 00 01 40 00 80 06 00 00 C0 A8 00 73 01 02 03 04 00 50 01 BB 00 00 00 00 00 00 00 00 50 10 00 00 00 00 00 00");
        CHECK(NdisClassifyFrame(fr.data(), (uint32_t)fr.size(), true, f, hv4, n4, hv6, n6) == NdisVerdict::Host);
        CHECK(f.layout == 2 && !f.ip6);
        CHECK(MacEq(f.da, Hex("00 11 22 33 44 55").data()) && MacEq(f.sa, hostMac));
    }
    puts("6. 802.3 + SNAP IPv6 neither side host (other, layout 3)");
    {
        auto fr = Hex("00 0C 29 AA BB CC 00 11 22 33 44 55 00 3E AA AA 03 00 00 00 86 DD 60 00 00 00 00 00 3B FF FE 80 00 00 00 00 00 00 02 14 4F 00 00 00 00 00 FE 80 00 00 00 00 00 00 02 14 4F 00 00 00 00 01");
        CHECK(NdisClassifyFrame(fr.data(), (uint32_t)fr.size(), false, f, hv4, n4, hv6, n6) == NdisVerdict::Other);
        CHECK(f.layout == 3 && f.ip6);
        CHECK(MacEq(f.da, Hex("00 0C 29 AA BB CC").data()));
    }
    puts("7. multicast dst MAC -> Drop; IPv4 dst 224/4 -> Drop; IPv6 dst ff00::/8 -> Drop");
    {
        auto mc = Hex("01 00 5E 00 00 FB 4C 0F 3E 5A A6 54 08 00 45 00 00 28 00 01 40 00 80 06 00 00 C0 A8 00 73 E0 00 00 FB 00 50 01 BB 00 00 00 00 00 00 00 00 50 10 00 00 00 00 00 00");
        CHECK(NdisClassifyFrame(mc.data(), (uint32_t)mc.size(), true, f, hv4, n4, hv6, n6) == NdisVerdict::Drop);
        auto bc = Hex("00 11 22 33 44 55 4C 0F 3E 5A A6 54 08 00 45 00 00 28 00 01 40 00 80 06 00 00 C0 A8 00 73 FF FF FF FF 00 50 01 BB 00 00 00 00 00 00 00 00 50 10 00 00 00 00 00 00");
        CHECK(NdisClassifyFrame(bc.data(), (uint32_t)bc.size(), true, f, hv4, n4, hv6, n6) == NdisVerdict::Drop);
        auto ff6 = Hex("00 11 22 33 44 55 4C 0F 3E 5A A6 54 86 DD 60 00 00 00 00 00 3B FF FE 80 00 00 00 00 00 00 02 14 4F 00 00 00 00 00 FF 02 00 00 00 00 00 00 00 00 00 00 00 00 00 01");
        CHECK(NdisClassifyFrame(ff6.data(), (uint32_t)ff6.size(), true, f, hv4, n4, hv6, n6) == NdisVerdict::Drop);
    }
    puts("8. VLAN tagged IPv4 src=host -> Host");
    {
        auto fr = Hex("00 11 22 33 44 55 4C 0F 3E 5A A6 54 81 00 00 64 08 00 45 00 00 28 00 01 40 00 80 06 00 00 C0 A8 00 73 01 02 03 04 00 50 01 BB 00 00 00 00 00 00 00 00 50 10 00 00 00 00 00 00");
        CHECK(NdisClassifyFrame(fr.data(), (uint32_t)fr.size(), true, f, hv4, n4, hv6, n6) == NdisVerdict::Host);
        CHECK(f.layout == 2);
    }
    puts("9. short frame / null / non-IP (LLDP multicast) -> Drop");
    {
        CHECK(NdisClassifyFrame(nullptr, 0, false, f, hv4, n4, hv6, n6) == NdisVerdict::Drop);
        uint8_t tiny[10] = { 0 };
        CHECK(NdisClassifyFrame(tiny, 10, false, f, hv4, n4, hv6, n6) == NdisVerdict::Drop);
        auto lldp = Hex("01 80 C2 00 00 0E 00 11 22 33 44 55 88 CC 02 07 04 4C 0F 3E 5A A6 54");
        CHECK(NdisClassifyFrame(lldp.data(), (uint32_t)lldp.size(), true, f, hv4, n4, hv6, n6) == NdisVerdict::Drop);
        CHECK(!f.has_ip);
    }
    puts("10. truncated IPv4 header -> Drop, no over-read");
    {
        auto fr = Hex("00 11 22 33 44 55 4C 0F 3E 5A A6 54 08 00 45 00 00 28");
        CHECK(NdisClassifyFrame(fr.data(), (uint32_t)fr.size(), true, f, hv4, n4, hv6, n6) == NdisVerdict::Drop);
    }
    puts("11. NdisPseudoPid / NdisMacKey");
    {
        uint8_t k[16]; NdisMacKey(Hex("00 0C 29 AA BB CC").data(), k);
        CHECK(memcmp(k, Hex("00 0C 29 AA BB CC 00 00 00 00 00 00 00 00 00 00").data(), 16) == 0);
        for (int i = 0; i < 16; i++) {
            uint8_t z[16] = { 0 }; z[0] = (uint8_t)i;
            DWORD p = NdisPseudoPid(z);
            CHECK((p & 3) == 1);                       // 非 4 的倍数
            CHECK(p >= 0x7E000001u && p <= 0x7EFFFFFDu);
            CHECK(p == NdisPseudoPid(z));              // 确定
        }
        // 不同设备 MAC → 不同伪 pid；同一 MAC 的 IPv4/IPv6 帧落同一键（一台设备一个槽）
        uint8_t k2[16]; NdisMacKey(Hex("00 0C 29 AA BB CD").data(), k2);
        CHECK(NdisPseudoPid(k) != NdisPseudoPid(k2));
        uint8_t h[16]; NdisMacKey(Hex("4C 0F 3E 5A A6 54").data(), h);
        CHECK(NdisPseudoPid(h) != NdisPseudoPid(k));
    }
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
