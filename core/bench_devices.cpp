/* bench_devices.cpp: what else somebody may plug into the calculator than USB-C EarPods. "device NAME [SEED]" chooses it, "plug audio" plugs it in.
 *
 *  - earpods     bench.cpp's own; "earpods 1": they do not answer GET_INTERFACE
 *  - dongle      a USB-C headphone adapter: UAC 2, a microphone too, 24 and 16 bits, 44.1 / 48 / 96 kHz
 *  - hidac       a high-speed UAC 2 converter: 32, 24 and 16 bits, 44.1 to 384 kHz in ranges, one packet per microframe
 *  - headset     a USB headset (UAC 1): 44.1 / 48 kHz, chosen at the endpoint
 *  - fixed       UAC 1, 48 kHz and nothing else: it refuses to be told the rate
 *  - range       UAC 1, any rate from 8 to 48 kHz
 *  - mono        UAC 1, one channel, 16 kHz
 *  - stick, keyboard, hub, phone    no sound at all
 *  - mute        it is there and never answers
 *  - endless     its configuration claims to be 65535 bytes long
 *  - odd         with SEED: one of these or the EarPods, damaged: bytes of its descriptors changed, pieces missing, doubled or cut off; and it
 *                refuses, ignores, cuts short or overdoes some of its answers, or says nonsense
 *
 * Not part of upstream Firebird. */
#include "bench_devices.h"
#include <cstring>
#include <map>
#include <algorithm>

typedef std::vector<uint8_t> Bytes;
struct Format { uint8_t iface, alt, ep, channels, subslot; uint16_t maxpkt; };
static struct Device {
    bool chosen;
    std::string name;
    unsigned speed;
    Bytes dev, cfg[4];
    std::string product;
    std::vector<uint32_t> rates, ranges;            /* ranges: pairs */
    bool fixed;                                     /* does not take a rate */
    bool uac2;
    /* how it behaves: one answer in so many, 0 never */
    unsigned refuses, ignores, cuts, overdoes, nonsense;
    /* its state */
    uint8_t config, alt[8];
    uint32_t rate, rnd;
} D;

static uint32_t rnd(void) { D.rnd ^= D.rnd << 13; D.rnd ^= D.rnd >> 17; D.rnd ^= D.rnd << 5; return D.rnd; }
static bool one_in(unsigned n) { return n && rnd() % n == 0; }
static void put(Bytes &d, std::initializer_list<int> v) { for (int x : v) d.push_back((uint8_t)x); }
static void close_cfg(Bytes &d) { d[2] = (uint8_t)d.size(); d[3] = (uint8_t)(d.size() >> 8); }
static void device(int cls, int sub, int proto, int mps, int vid, int pid, int configs)
{
    D.dev = {18, 1, 0, 2, (uint8_t)cls, (uint8_t)sub, (uint8_t)proto, (uint8_t)mps, (uint8_t)vid, (uint8_t)(vid >> 8), (uint8_t)pid, (uint8_t)(pid >> 8), 0, 1, 1, 2, 0, (uint8_t)configs};
}
static void hid(Bytes &c, int iface, int ep, int proto) { put(c, {9, 4, iface, 0, 1, 3, proto ? 1 : 0, proto, 0}); put(c, {9, 0x21, 0x11, 1, 0, 1, 0x22, 40, 0}); put(c, {7, 5, 0x80 | ep, 3, 8, 0, 10}); }
static void out2(Bytes &c, int alt, int subslot, int bits, int maxpkt, int interval)
{
    put(c, {9, 4, 1, alt, 1, 1, 2, 0x20, 0});
    put(c, {16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0});
    put(c, {6, 0x24, 2, 1, subslot, bits});
    put(c, {7, 5, 0x01, 0x0D, maxpkt & 0xFF, maxpkt >> 8, interval});
    put(c, {8, 0x25, 1, 0, 0, 0, 0, 0});
}
static void uac2(bool high)
{
    D.uac2 = true;
    D.speed = high ? 2 : 0;
    device(0, 0, 0, 64, high ? 0x152A : 0x05AC, high ? 0x8750 : 0x110A, 1);
    D.product = high ? "USB DAC" : "USB-C to 3.5mm Headphone Jack Adapter";
    Bytes &c = D.cfg[0];
    put(c, {9, 2, 0, 0, high ? 2 : 4, 1, 0, 0x80, 50});
    put(c, {8, 0x0B, 0, high ? 2 : 3, 1, 0, 0x20, 0});
    put(c, {9, 4, 0, 0, 0, 1, 1, 0x20, 0});
    put(c, {9, 0x24, 1, 0, 2, 4, 94, 0, 0});
    put(c, {8, 0x24, 0x0A, 9, 3, 7, 0, 0});
    if (!high) put(c, {8, 0x24, 0x0A, 10, 3, 7, 0, 0});                                  /* the microphone's own clock */
    put(c, {17, 0x24, 2, 1, 1, 1, 0, 9, 2, 3, 0, 0, 0, 0, 0, 0, 0});
    put(c, {18, 0x24, 6, 4, 1, 15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});                  /* its volume */
    put(c, {12, 0x24, 3, 2, 2, 3, 0, 4, 9, 0, 0, 0});
    if (!high) { put(c, {17, 0x24, 2, 5, 1, 2, 0, 10, 1, 0, 0, 0, 0, 0, 0, 0, 0}); put(c, {12, 0x24, 3, 6, 1, 1, 0, 5, 10, 0, 0, 0}); }
    put(c, {9, 4, 1, 0, 0, 1, 2, 0x20, 0});
    if (high) { out2(c, 1, 4, 32, 392, 1); out2(c, 2, 3, 24, 294, 1); out2(c, 3, 2, 16, 196, 1); D.ranges = {44100, 384000}; }
    else {
        out2(c, 1, 3, 24, 576, 1); out2(c, 2, 2, 16, 192, 1); D.rates = {44100, 48000, 96000};
        put(c, {9, 4, 2, 0, 0, 1, 2, 0x20, 0});
        put(c, {9, 4, 2, 1, 1, 1, 2, 0x20, 0}); put(c, {16, 0x24, 1, 6, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0}); put(c, {6, 0x24, 2, 1, 2, 16});
        put(c, {7, 5, 0x82, 0x05, 96, 0, 1}); put(c, {8, 0x25, 1, 0, 0, 0, 0, 0});
        hid(c, 3, 3, 0);
    }
    close_cfg(c);
}
static void uac1(int channels, std::initializer_list<int> rates, bool range)
{
    device(0, 0, 0, 8, 0x0D8C, 0x0014, 1);
    D.product = "USB Audio Device";
    Bytes &c = D.cfg[0];
    int most = 0;
    for (int r : rates) most = std::max(most, r);
    int maxpkt = (most + 999) / 1000 * channels * 2;
    put(c, {9, 2, 0, 0, 3, 1, 0, 0x80, 50});
    put(c, {9, 4, 0, 0, 0, 1, 1, 0, 0});
    put(c, {10, 0x24, 1, 0, 1, 40, 0, 2, 1, 2});
    put(c, {12, 0x24, 2, 1, 1, 1, 0, channels, channels == 2 ? 3 : 0, 0, 0, 0});
    put(c, {9, 0x24, 3, 3, 2, 3, 0, 1, 0});
    put(c, {9, 4, 1, 0, 0, 1, 2, 0, 0});
    put(c, {9, 4, 1, 1, 1, 1, 2, 0, 0});
    put(c, {7, 0x24, 1, 1, 1, 1, 0});
    put(c, {8 + 3 * (int)rates.size(), 0x24, 2, 1, channels, 2, 16, range ? 0 : (int)rates.size()});
    for (int r : rates) put(c, {r & 0xFF, r >> 8 & 0xFF, r >> 16});
    put(c, {9, 5, 1, 9, maxpkt & 0xFF, maxpkt >> 8, 1, 0, 0});
    put(c, {7, 0x25, 1, 1, 0, 0, 0});
    hid(c, 2, 3, 0);
    close_cfg(c);
    if (range) D.ranges.assign(rates.begin(), rates.end()); else D.rates.assign(rates.begin(), rates.end());
}
static void silent(int cls, int sub, int proto, const char *product)
{
    device(cls == 9 ? 9 : 0, 0, 0, cls == 3 ? 8 : 64, 0x0781, 0x5567, 1);
    D.product = product;
    Bytes &c = D.cfg[0];
    put(c, {9, 2, 0, 0, 1, 1, 0, 0x80, 50});
    if (cls == 3) { hid(c, 0, 1, 1); D.speed = 1; }
    else {
        put(c, {9, 4, 0, 0, cls == 9 ? 1 : cls == 6 ? 3 : 2, cls, sub, proto, 0});
        if (cls != 9) { put(c, {7, 5, 0x81, 2, 64, 0, 0}); put(c, {7, 5, 0x02, 2, 64, 0, 0}); }
        if (cls != 8) put(c, {7, 5, 0x83, 3, 8, 0, 10});
    }
    close_cfg(c);
}

static bool make(const std::string &n)
{
    if (n == "dongle") uac2(false);
    else if (n == "hidac") uac2(true);
    else if (n == "headset") uac1(2, {44100, 48000}, false);
    else if (n == "fixed") { uac1(2, {48000}, false); D.fixed = true; }
    else if (n == "range") uac1(2, {8000, 48000}, true);
    else if (n == "mono") uac1(1, {16000}, false);
    else if (n == "stick") silent(8, 6, 0x50, "USB Flash Drive");
    else if (n == "keyboard") silent(3, 0, 0, "USB Keyboard");
    else if (n == "hub") silent(9, 0, 0, "USB2.0 Hub");
    else if (n == "phone") silent(6, 1, 1, "Phone");
    else if (n == "mute") { uac2(false); D.ignores = 1; }
    else if (n == "endless") { uac2(false); D.cfg[0][2] = D.cfg[0][3] = 0xFF; }
    else return false;
    return true;
}
const char *bench_device_names(void) { return "earpods dongle hidac headset fixed range mono stick keyboard hub phone mute endless odd"; }

static void damage(Bytes &c)
{
    /* its pieces, some of them missing, doubled or somewhere else */
    std::vector<Bytes> p;
    for (size_t i = 0; i + 1 < c.size() && c[i] >= 2;) { size_t n = std::min<size_t>(c[i], c.size() - i); p.emplace_back(c.begin() + (long)i, c.begin() + (long)(i + n)); i += n; }
    for (unsigned k = rnd() % 4; k-- && p.size() > 2;) {
        size_t at = 1 + rnd() % (p.size() - 1), to = 1 + rnd() % (p.size() - 1);
        Bytes b = p[at];
        switch (rnd() % 3) {
        case 0: p.erase(p.begin() + (long)at); break;
        case 1: for (unsigned m = rnd() % 5 ? 1 : 30; m--;) p.insert(p.begin() + (long)to, b); break;
        default: p.erase(p.begin() + (long)at); p.insert(p.begin() + (long)std::min(to, p.size()), b);
        }
    }
    c.clear();
    for (auto &b : p) c.insert(c.end(), b.begin(), b.end());
    if (c.size() > 60000) c.resize(60000);
    if (c.size() >= 4 && rnd() % 4) close_cfg(c);
    for (unsigned k = rnd() % 3 ? rnd() % 6 : 0; k--;) c[rnd() % c.size()] = rnd() % 3 ? (uint8_t)rnd() : rnd() & 1 ? 255 : 0;
    if (rnd() % 8 == 0) c.resize(1 + rnd() % c.size());
    if (rnd() % 8 == 0 && c.size() >= 4) { c[2] = (uint8_t)rnd(); c[3] = (uint8_t)(rnd() % 4 ? rnd() % 3 : rnd()); }
}

bool bench_device_choose(const char *name, uint32_t seed)
{
    D = Device();
    D.name = name;
    if (D.name == "earpods") return true;
    D.rnd = seed * 2654435761u + 12345;
    if (!D.rnd) D.rnd = 1;
    for (int k = 0; k < 8; ++k) rnd();
    if (D.name == "odd") {
        static const char *const base[] = {"dongle", "hidac", "headset", "fixed", "range", "mono", "dongle", "headset", "stick", "keyboard"};
        make(base[rnd() % 10]);
        if (rnd() % 4) damage(D.cfg[0]);
        if (rnd() % 5 == 0) D.dev[rnd() % 18] = (uint8_t)rnd();
        if (rnd() % 6 == 0) { D.dev[17] = (uint8_t)(1 + rnd() % 255); for (int k = 1; k < 4; ++k) { D.cfg[k] = D.cfg[0]; damage(D.cfg[k]); } }
        if (rnd() % 6 == 0) D.speed = rnd() % 4;
        if (rnd() % 6 == 0) { D.rates.clear(); D.ranges.clear(); for (unsigned k = rnd() % 40; k--;) D.rates.push_back(rnd() % 3 ? rnd() % 200000 : rnd()); }
        if (rnd() % 4 == 0) D.refuses = 1 + rnd() % 12;
        if (rnd() % 6 == 0) D.ignores = 2 + rnd() % 12;
        if (rnd() % 4 == 0) D.cuts = 1 + rnd() % 12;
        if (rnd() % 6 == 0) D.overdoes = 1 + rnd() % 12;
        if (rnd() % 6 == 0) D.nonsense = 1 + rnd() % 12;
        if (rnd() % 8 == 0) D.fixed = !D.fixed;
    } else if (!make(D.name)) { D = Device(); return false; }
    D.chosen = true;
    bench_device_plugged();
    return true;
}
bool bench_device_odd(void) { return D.chosen; }
unsigned bench_device_speed(void) { return D.chosen ? D.speed : 0; }
unsigned bench_device_rate(void) { return D.rate; }
void bench_device_plugged(void)
{
    D.config = 0;
    memset(D.alt, 0, sizeof D.alt);
    D.rate = !D.rates.empty() ? D.rates.back() : !D.ranges.empty() ? D.ranges.back() : 48000;
}

static bool knows(uint32_t r)
{
    for (uint32_t x : D.rates) if (x == r) return true;
    for (size_t k = 0; k + 1 < D.ranges.size(); k += 2) if (r >= D.ranges[k] && r <= D.ranges[k + 1]) return true;
    return false;
}
static void u32(Bytes &d, uint32_t v) { for (int k = 0; k < 4; ++k) d.push_back((uint8_t)(v >> (8 * k))); }

static bool answer(const uint8_t *s, Bytes &in, const Bytes &out)
{
    unsigned type = s[0], req = s[1], value = s[2] | s[3] << 8, index = s[4] | s[5] << 8;
    if (type == 0x80 && req == 6) {
        unsigned k = value & 0xFF;
        if (value >> 8 == 1) { in = D.dev; return true; }
        if (value >> 8 == 2) { if (k > 3 || D.cfg[k].empty()) return false; in = D.cfg[k]; return true; }
        if (value >> 8 == 3) {
            if (!k) { in = {4, 3, 9, 4}; return true; }
            if (k != 2) { in = {8, 3, 'A', 0, 'B', 0, 'C', 0}; return true; }
            in = {(uint8_t)(2 + 2 * D.product.size()), 3};
            for (char ch : D.product) { in.push_back((uint8_t)ch); in.push_back(0); }
            return true;
        }
        return false;
    }
    if (type == 0x00 && req == 5) return true;                              /* bench.cpp keeps the address */
    if (type == 0x00 && req == 9) { D.config = (uint8_t)value; memset(D.alt, 0, sizeof D.alt); return true; }
    if (type == 0x01 && req == 11) { D.alt[index & 7] = (uint8_t)value; return true; }
    if (type == 0x81 && req == 10) { in = {D.alt[index & 7]}; return true; }
    if (type == 0x80 && req == 0) { in = {0, 0}; return true; }
    if (D.uac2 && (value >> 8) == 1 && ((index >> 8) == 9 || (index >> 8) == 10)) {
        if (type == 0xA1 && req == 1) { u32(in, D.rate); return true; }
        if (type == 0xA1 && req == 2) {
            unsigned n = (unsigned)(D.rates.size() + D.ranges.size() / 2);
            in = {(uint8_t)n, (uint8_t)(n >> 8)};
            for (uint32_t r : D.rates) { u32(in, r); u32(in, r); u32(in, 0); }
            for (size_t k = 0; k + 1 < D.ranges.size(); k += 2) { u32(in, D.ranges[k]); u32(in, D.ranges[k + 1]); u32(in, 1); }
            return true;
        }
        if (type == 0x21 && req == 1 && out.size() >= 4) {
            uint32_t r = out[0] | out[1] << 8 | (uint32_t)out[2] << 16 | (uint32_t)out[3] << 24;
            if (D.fixed || !knows(r)) return false;
            D.rate = r;
            return true;
        }
    }
    if (!D.uac2 && type == 0x22 && req == 1 && value == 0x0100 && out.size() >= 3) {
        uint32_t r = out[0] | out[1] << 8 | (uint32_t)out[2] << 16;
        if (D.fixed || !knows(r)) return false;
        D.rate = r;
        return true;
    }
    if ((type & 0x1F) == 1 && (type & 0x60) == 0x20 && (type & 0x80)) { in.assign(s[6] | s[7] << 8, 0); return true; }
    return false;
}
DevAnswer bench_device_control(const uint8_t *s, Bytes &in, const Bytes &out)
{
    if (one_in(D.ignores)) return DEV_SILENT;
    if (one_in(D.refuses)) return DEV_STALL;
    if (!answer(s, in, out)) return DEV_STALL;
    size_t want = s[6] | s[7] << 8;
    if (in.size() > want) in.resize(want);
    if ((s[0] & 0x80) && one_in(D.nonsense)) for (auto &b : in) if (rnd() % 3 == 0) b = (uint8_t)rnd();
    if ((s[0] & 0x80) && !in.empty() && one_in(D.cuts)) in.resize(rnd() % in.size());
    return one_in(D.overdoes) ? DEV_BABBLE : DEV_OK;
}

/* the format that is set at endpoint EP, as its descriptors have it */
static bool format(unsigned ep, Format &f)
{
    for (const Bytes &c : D.cfg) {
        if (c.size() < 6 || c[5] != D.config) continue;
        memset(&f, 0, sizeof f);
        int cls = 0, sub = 0, proto = 0;
        for (size_t i = 0; i + 1 < c.size() && c[i] >= 2 && i + c[i] <= c.size(); i += c[i]) {
            const uint8_t *e = &c[i];
            if (e[1] == 4 && e[0] >= 9) { memset(&f, 0, sizeof f); f.iface = e[2]; f.alt = e[3]; cls = e[5]; sub = e[6]; proto = e[7]; }
            else if (e[1] == 0x24 && cls == 1 && sub == 2) {
                if (proto == 0x20) { if (e[2] == 1 && e[0] >= 11) f.channels = e[10]; if (e[2] == 2 && e[0] >= 6) f.subslot = e[4]; }
                else if (e[2] == 2 && e[0] >= 8) { f.channels = e[4]; f.subslot = e[5]; }
            } else if (e[1] == 5 && e[0] >= 7 && cls == 1 && sub == 2 && f.alt && D.alt[f.iface & 7] == f.alt && (e[2] & 15) == ep && !(e[2] & 0x80)) {
                f.ep = e[2];
                f.maxpkt = (uint16_t)((e[4] | e[5] << 8) & 0x7FF);
                return f.channels && f.subslot;
            }
        }
    }
    return false;
}
bool bench_device_packet(unsigned ep, const Bytes &d, std::vector<int16_t> &pcm)
{
    Format f;
    if (!format(ep, f)) return false;
    size_t size = (size_t)f.channels * f.subslot, n = d.size() / size;
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < 2; ++c) {
            const uint8_t *p = &d[i * size + (size_t)(c < f.channels ? c : 0) * f.subslot + f.subslot - (f.subslot > 1 ? 2 : 1)];
            pcm.push_back((int16_t)(f.subslot > 1 ? p[0] | p[1] << 8 : p[0] << 8));
        }
    unsigned per = D.rate / 1000;
    return d.size() % size == 0 && d.size() <= f.maxpkt && n >= per && n <= per + 1;
}
