#include "ndis_capture.h"
#include <algorithm>

// ============================================================
// 纯函数：帧解析 / 伪 PID（无 DLL 内依赖，plugin/tests/ndis_parse_test.cpp 单独链接）
// ============================================================
static const uint8_t kSnap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };

static bool IsEtherType(uint16_t e) {
    return e == 0x0800 || e == 0x86DD || e == 0x0806 || e == 0x8100 || e == 0x88A8;
}
// 在前 48 字节内找 LLC/SNAP 签名，返回 SNAP 起始偏移（EtherType 在 +6），找不到 -1
static int FindSnap(const uint8_t* f, uint32_t n) {
    for (uint32_t i = 0; i + 8 <= n && i < 48; i++)
        if (memcmp(f + i, kSnap, 6) == 0) return (int)i;
    return -1;
}
static bool SortedHas32(const uint32_t* a, uint32_t n, uint32_t v) {
    return a && std::binary_search(a, a + n, v);
}
static bool SortedHas128(const uint8_t* a, uint32_t n, const uint8_t* v) {
    if (!a) return false;
    // n 条 16 字节记录，按字节序排序；手写二分（memcmp 序与排序序一致）
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int c = memcmp(a + (size_t)mid * 16, v, 16);
        if (c == 0) return true;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return false;
}

// Fragment 布局（2026-12-29 Wi-Fi 实测）：整帧 802.11 数据帧——FC(2) DUR(2) Addr1(6) Addr2(6)
// Addr3(6) SEQ(2) [QoS ctl(2)] LLC/SNAP(6) EtherType(2) payload；3 地址帧里 Addr1=DA、Addr2=SA。
// 有线预期两种：DA SA EtherType（裸）或 DA SA LEN(2) LLC/SNAP EtherType（802.3+SNAP），未实测，
// 按以太网处理。判定顺序：MAC 目的为组播/广播 → Drop；非 IP（ARP 等）→ Drop；源或目的 IP
// 属宿主 → Host（TcpIp 已统计，本支路不重复计）；其余 → Other（桥接/转发）。
NdisVerdict NdisClassifyFrame(const uint8_t* frag, uint32_t len, bool tx, NdisFrame& out,
                              const uint32_t* host_v4, uint32_t n_v4,
                              const uint8_t* host_v6, uint32_t n_v6) {
    out = NdisFrame{};
    out.tx = tx;
    if (!frag || len < 14) return NdisVerdict::Drop;
    const int snap = FindSnap(frag, len);
    const uint8_t* p = nullptr;      // EtherType 位置
    if ((frag[0] & 0x03) == 0 && (frag[0] & 0x0C) == 0x08) {         // 802.11 data frame
        out.layout = 1; out.da = frag + 4; out.sa = frag + 10;
        if (snap >= 24 && snap <= 32) p = frag + snap + 6;
    } else if (snap == 14) {                                          // 802.3 + SNAP
        out.layout = 3; out.da = frag; out.sa = frag + 6; p = frag + 20;
    } else if (IsEtherType((uint16_t)((frag[12] << 8) | frag[13]))) {   // 以太网 II
        out.layout = 2; out.da = frag; out.sa = frag + 6; p = frag + 12;
    }
    if (!p || p + 2 > frag + len) return NdisVerdict::Drop;
    if (out.da && (out.da[0] & 1)) return NdisVerdict::Drop;          // 广播/组播目的
    uint16_t et = (uint16_t)((p[0] << 8) | p[1]);
    p += 2;
    for (int q = 0; q < 2 && (et == 0x8100 || et == 0x88A8); q++) {  // VLAN / QinQ：跳过 2 字节 TCI 再读内层
        if (p + 4 > frag + len) return NdisVerdict::Drop;
        p += 2;
        et = (uint16_t)((p[0] << 8) | p[1]);
        p += 2;
    }
    if (et == 0x0800) {
        if (p + 20 > frag + len) return NdisVerdict::Drop;
        out.has_ip = true; out.ip6 = false; out.sip = p + 12; out.dip = p + 16;
        if (out.dip[0] >= 224) return NdisVerdict::Drop;
        uint32_t s, d; memcpy(&s, out.sip, 4); memcpy(&d, out.dip, 4);
        const bool sh = SortedHas32(host_v4, n_v4, s), dh = SortedHas32(host_v4, n_v4, d);
        return (sh || dh) ? NdisVerdict::Host : NdisVerdict::Other;
    }
    if (et == 0x86DD) {
        if (p + 40 > frag + len) return NdisVerdict::Drop;
        out.has_ip = true; out.ip6 = true; out.sip = p + 8; out.dip = p + 24;
        if (out.dip[0] == 0xFF) return NdisVerdict::Drop;
        const bool sh = SortedHas128(host_v6, n_v6, out.sip), dh = SortedHas128(host_v6, n_v6, out.dip);
        return (sh || dh) ? NdisVerdict::Host : NdisVerdict::Other;
    }
    return NdisVerdict::Drop;     // ARP / 非 IP
}

DWORD NdisPseudoPid(const uint8_t* key) {
    uint32_t h = 0x811C9DC5u;
    for (int i = 0; i < 16; i++) { h ^= key[i]; h *= 0x01000193u; }
    return 0x7E000001u + (h & 0x00FFFFFCu);
}

// 地址键：IPv4 以 v4-mapped 形式存 16 字节，IPv6 原样
void NdisAddrKey(const uint8_t* ip, bool ip6, uint8_t out16[16]) {
    if (ip6) memcpy(out16, ip, 16);
    else { memset(out16, 0, 10); out16[10] = 0xFF; out16[11] = 0xFF; memcpy(out16 + 12, ip, 4); }
}
