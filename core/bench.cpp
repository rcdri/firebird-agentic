/* bench.cpp: a test bench around Firebird's TI-Nspire CX II, driven by fbctl.
 *
 *  - The top USB port with something real plugged in. "plug audio" is a USB-C
 *    headset behind a passive adapter: the controller (FOTG210) can switch its
 *    5 V on through GPIO 2, take the host role through HNP and run an EHCI
 *    schedule (control transfers on the async list, isochronous OUT on the
 *    periodic list) against a USB Audio Class 2 device modelled on Apple's
 *    USB-C EarPods. The register values, delays and failures follow the logs
 *    of a real CX II-T: the 5 V line coming up in steps, the role change about
 *    0.1 s after HNP, the power controller latching the cable event, and an
 *    over-current that ends the session if TI-OS switches its charger on while
 *    the calculator powers the port itself.
 *  - What the headset played, sample by sample, with every 1 ms frame that
 *    arrived without audio ("audio stat", "audio file").
 *  - CPU exceptions with registers, TI-OS task and stack; resets; tracepoints;
 *    write watchpoints; a slower CPU; touchpad reads that take I2C bus time.
 *
 * Not part of upstream Firebird. */
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include <zlib.h>

#include "emu.h"
#include "cpu.h"
#include "cpudefs.h"
#include "mem.h"
#include "mmu.h"
#include "misc.h"
#include "cx2.h"
#include "debug.h"
#include "disasm.h"
#include "interrupt.h"
#include "schedule.h"
#include "keypad.h"
#include "usb.h"
#include "usb_cx2.h"
#include "usblink.h"
#include "usblink_cx2.h"
#include "usblink_queue.h"
#include "translate.h"
#include "bench.h"
#include "cpucost.h"
#include "flash.h"
#include "bench_devices.h"

/* ------------------------------------------------------------------ time */
extern struct aladdin_pmu_state aladdin_pmu;
static uint64_t ticks32;                     /* 32 kHz ticks since the start */
uint64_t bench_now_ns(void)
{
    extern long long fb_now_us(void);
    return (uint64_t)fb_now_us() * 1000u;
}
/* fbctl has its own, emulated time to the microsecond; for the other front ends, which run as fast as the calculator, a clock will do */
__attribute__((weak)) long long fb_now_us(void)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static double now_ms(void) { extern long long fb_now_us(void); return (double)fb_now_us() / 1000.0; }

static void say(const char *fmt, ...)
{
    printf("[bench %.3f ms: ", now_ms());
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("]\n");
    fflush(stdout);
}

/* ------------------------------------------------------------- CPU speed */
uint32_t bench_cpu_hz;
/* Not from within an event: the scheduler would handle that one twice, and rush through a second
 * without running the processor. So the main loop does it, see emu_loop. */
bool bench_clock_due;
void bench_apply_cpu_hz(void)
{
    bench_clock_due = false;
    uint32_t hz = bench_cpu_hz ? bench_cpu_hz : 396000000u;
    uint32_t r[3] = {hz, hz / 2, hz / 4};
    if (sched.clock_rates[CLOCK_CPU] != hz) sched_set_clocks(3, r);
}
uint32_t bench_i2c_byte_ns;
unsigned bench_flash_ns[4] = {70000, 300000, 2000000, 40};      /* Micron MT29F1G01, error correction on, 50 MHz */
unsigned bench_flash_did[3];

/* ------------------------------------------------------------- I/O trace */
uint32_t bench_io_base, bench_io_mask;
static uint32_t io_pc, io_pc_mask;          /* only accesses from code there */
static uint32_t io_left;
void bench_io(bool write, uint32_t addr, uint32_t v)
{
    if ((arm.reg[15] ^ io_pc) & io_pc_mask) return;
    if (!io_left) { bench_io_mask = 0; return; }
    --io_left;
    printf("[io %.3f %s %08x = %08x pc %08x lr %08x]\n", now_ms(), write ? "w" : "r", addr, v, arm.reg[15], arm.reg[14]);
}

/* ================================================================== USB */
bool bench_port;
enum Plug { PLUG_NONE, PLUG_AUDIO };
static Plug plug = PLUG_NONE;
/* "portoff" while a program still is the host here or its 5 V are there: a computer sees no device on such a port, and the
 * program sees none either. The port becomes Firebird's as soon as the voltage has gone. */
static bool port_waits;

enum { CSR_B_BUS_REQ = 1, CSR_B_HNP_EN = 2 };
static struct {
    uint32_t csr_low;                        /* the bits software owns */
    uint32_t cmd, sts, intr, async, periodic, portsc;
    uint32_t uframe;                         /* FRINDEX */
    uint32_t acc;
    bool host;
    double vbus_on_at, vbus_off_at, hnp_at, reset_done_at, overcurrent_at;
    bool vbus;                               /* our own 5 V */
    bool attached;                           /* the device is seen on the bus */
    uint32_t pmu08;
    bool dead;                               /* over-current: session over */
} H;

static bool charger_on(void)
{
    /* GPIO 6 low as an output: the charger is enabled */
    return !(gpio.direction.b[0] & 0x40) && !(gpio.output.b[0] & 0x40);
}
static bool vbus_driven(void)
{
    return !(gpio.direction.b[0] & 4) && !(gpio.output.b[0] & 4);
}
static bool usb_powered(void)
{
    /* 0x90140050 bit 5 is not looked at: TI-OS sets it again about a second
     * after a program cleared it, and the logs of the real calculator show the
     * controller running and answering with it set (pmu50=ffffffbf) */
    return (H.pmu08 & 0xC00) == 0xC00;
}

static void raise_port_irq(void)
{
    /* let Firebird's model work the interrupt out from its own copy */
    usb_cx2.usbsts = (usb_cx2.usbsts & ~0x3Fu) | (H.sts & 0x3F);
}

void bench_gpio_changed(void)
{
    if (!bench_port) return;
    bool v = vbus_driven();
    if (v == H.vbus) return;
    H.vbus = v;
    if (v) {
        H.vbus_on_at = now_ms();
        H.dead = false;
        H.overcurrent_at = 0;
        /* the power controller latches the cable event for our own 5 V too */
        aladdin_pmu.int_state |= 1u << 28;
        say("5 V on");
    } else {
        H.vbus_off_at = now_ms();
        say("5 V off");
    }
}

static unsigned bus_speed(void);
static uint32_t csr(void)
{
    uint32_t v = (1u << 21) | (H.csr_low & 0x3F) | 0x20;      /* ID: B device (passive adapter) */
    double t = now_ms();
    bool a = false, as = false, bs = false, end = false;
    if (H.vbus && !H.dead) {
        double e = t - H.vbus_on_at;                          /* the line rises in steps over ~5 ms */
        as = e > 4.6; bs = e > 4.9; a = e > 5.2;
        end = e < 4.2;
    } else if (H.vbus && H.dead) {
        as = bs = true;
    } else if (H.vbus_off_at > 0) {
        double e = t - H.vbus_off_at;                         /* and falls over ~0.4 s */
        as = bs = e < 200;
        end = e > 430;
    } else end = true;
    if (as) v |= 1u << 18;
    if (bs) v |= 1u << 17;
    if (a) v |= 1u << 19;
    if (end) v |= 1u << 16;
    if (!H.host) v |= 1u << 20;                               /* device role */
    if (H.host && H.attached) v |= bus_speed() << 22;     /* 0: full speed */
    return v;
}

static void port_disconnect(const char *why, uint32_t isr)
{
    if (H.attached || H.host) say("port lost: %s", why);
    H.attached = false;
    H.host = false;
    H.portsc = (H.portsc & ~(1u | 4u)) | 2u | 0x800u;
    H.sts |= 4;
    usb_cx2.otgisr |= isr;
}

/* ---------------------------------------------------------- audio device */
static struct {
    uint8_t addr, config;
    int next_addr;                                            /* SET_ADDRESS, until its status stage */
    uint8_t alt[8];
    uint32_t rate;
    /* capture */
    std::vector<int16_t> pcm;
    std::vector<std::pair<uint32_t, uint32_t>> gaps;          /* first frame without audio, how many */
    uint64_t frames, packets, bytes, bad;
    uint32_t frame_no;
    uint32_t last_audio;                                      /* frame_no of the last packet */
    bool streaming;                                           /* periodic schedule on, alt set, audio seen */
    bool wordless;                                            /* they do not say which setting they are at (GET_INTERFACE): "device earpods 1" */
    uint32_t starts, stops;
    FILE *file;
    uint32_t rejected;
} A;

static const uint8_t dev_desc[18] = {18, 1, 0x01, 0x02, 0, 0, 0, 64, 0xAC, 0x05, 0x0B, 0x11, 0x00, 0x03, 1, 2, 3, 3};
static std::vector<uint8_t> cfg_desc[3];

static void put(std::vector<uint8_t> &d, std::initializer_list<int> v) { for (int x : v) d.push_back((uint8_t)x); }
static void finish_cfg(std::vector<uint8_t> &d, size_t total)
{
    while (d.size() + 2 <= total) {                           /* pad with class descriptors, as long as the real ones */
        size_t n = total - d.size() < 60 ? total - d.size() : 60;
        if (n == 1) break;
        if (total - d.size() - n == 1) --n;
        size_t at = d.size();
        d.resize(at + n, 0);
        d[at] = (uint8_t)n;
        d[at + 1] = 0x21;
    }
    d[2] = (uint8_t)d.size();
    d[3] = (uint8_t)(d.size() >> 8);
}
static void build_descriptors(void)
{
    if (!cfg_desc[0].empty()) return;
    auto as_alt = [](std::vector<uint8_t> &d, int iface, int alt, int proto, int sub, int bits, int maxpkt) {
        put(d, {9, 4, iface, alt, 1, 1, 2, proto, 0});
        if (proto == 0x20) {
            put(d, {16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0});    /* AS_GENERAL: terminal 1, 2 channels */
            put(d, {6, 0x24, 2, 1, sub, bits});                                 /* FORMAT_TYPE I */
        } else put(d, {23, 0x24, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, sub, bits, 0, 0});
        put(d, {7, 5, 0x02, 0x0D, maxpkt & 0xFF, maxpkt >> 8, 1});            /* isochronous, synchronous, OUT 2 */
        if (proto == 0x20) put(d, {8, 0x25, 1, 0, 0, 0, 0, 0});
    };
    std::vector<uint8_t> &c = cfg_desc[0];
    put(c, {9, 2, 0, 0, 3, 1, 0, 0x80, 50});
    put(c, {8, 0x0B, 0, 2, 1, 0, 0x20, 0});
    put(c, {9, 4, 0, 0, 0, 1, 1, 0x20, 0});
    put(c, {9, 0x24, 1, 0, 2, 4, 64, 0, 0});                                  /* AC header, UAC 2.0 */
    put(c, {8, 0x24, 0x0A, 9, 3, 7, 0, 0});                                   /* clock source 9 */
    put(c, {17, 0x24, 2, 1, 1, 1, 0, 9, 2, 3, 0, 0, 0, 0, 0, 0, 0});          /* input terminal 1: USB streaming, clock 9 */
    put(c, {12, 0x24, 3, 2, 2, 3, 0, 1, 9, 0, 0, 0});                         /* output terminal: headphones */
    put(c, {9, 4, 1, 0, 0, 1, 2, 0x20, 0});
    as_alt(c, 1, 1, 0x20, 3, 24, 288);
    as_alt(c, 1, 2, 0x20, 2, 16, 192);
    put(c, {9, 4, 2, 0, 1, 3, 0, 0, 0});
    put(c, {9, 0x21, 0x11, 1, 0, 1, 0x22, 40, 0});
    put(c, {7, 5, 0x81, 3, 4, 0, 10});
    finish_cfg(c, 430);
    for (int k = 1; k < 3; ++k) {                                              /* UAC 3 configurations */
        std::vector<uint8_t> &d = cfg_desc[k];
        put(d, {9, 2, 0, 0, 3, k + 1, 0, 0x80, 50});
        put(d, {9, 4, 0, 0, 0, 1, 1, 0x30, 0});
        put(d, {9, 4, 1, 0, 0, 1, 2, 0x30, 0});
        as_alt(d, 1, 1, 0x30, 3, 24, 288);
        as_alt(d, 1, 2, 0x30, 2, 16, 192);
        finish_cfg(d, k == 1 ? 165 : 500);
    }
}

/* one control request; returns false to stall */
static bool dev_babbles, dev_silent;                          /* another device than the EarPods: more than it was asked for, or no answer at all */
static bool dev_control(const uint8_t *s, std::vector<uint8_t> &in, const std::vector<uint8_t> &out)
{
    unsigned type = s[0], req = s[1], value = s[2] | s[3] << 8, index = s[4] | s[5] << 8;
    dev_babbles = dev_silent = false;
    if (bench_device_odd()) {
        DevAnswer a = bench_device_control(s, in, out);
        if (type == 0x00 && req == 5 && a == DEV_OK) A.next_addr = (int)value;
        dev_babbles = a == DEV_BABBLE;
        dev_silent = a == DEV_SILENT;
        A.rate = bench_device_rate();
        return a != DEV_STALL;
    }
    if (type == 0x80 && req == 6) {
        switch (value >> 8) {
        case 1: in.assign(dev_desc, dev_desc + 18); return true;
        case 2:
            if ((value & 0xFF) > 2) return false;
            in = cfg_desc[value & 0xFF];
            return true;
        case 3: {
            static const char *const str[4] = {"", "Apple", "EarPods", "SIM0001"};
            unsigned i = value & 0xFF;
            if (i > 3) return false;
            if (!i) { in = {4, 3, 9, 4}; return true; }
            in = {(uint8_t)(2 + 2 * strlen(str[i])), 3};
            for (const char *p = str[i]; *p; ++p) { in.push_back((uint8_t)*p); in.push_back(0); }
            return true;
        }
        }
        return false;
    }
    if (type == 0x00 && req == 5) { A.next_addr = (int)value; return true; }
    if (type == 0x00 && req == 9) { A.config = (uint8_t)value; memset(A.alt, 0, sizeof A.alt); return value <= 3; }
    if (type == 0x01 && req == 11) { A.alt[index & 7] = (uint8_t)value; return true; }
    if (type == 0x81 && req == 10 && !A.wordless) { in = {A.alt[index & 7]}; return true; }
    if (type == 0x80 && req == 0) { in = {0, 0}; return true; }
    if (type == 0xA1 && index == 0x0900 && (value >> 8) == 1) {                 /* clock source 9: sampling frequency */
        if (req == 1) { for (int k = 0; k < 4; ++k) in.push_back((uint8_t)(A.rate >> (8 * k))); return true; }
        if (req == 2) {
            put(in, {2, 0});
            for (uint32_t r : {44100u, 48000u})
                for (uint32_t v : {r, r, 0u}) for (int k = 0; k < 4; ++k) in.push_back((uint8_t)(v >> (8 * k)));
            return true;
        }
    }
    if (type == 0x21 && req == 1 && index == 0x0900 && out.size() >= 4) {
        uint32_t r = out[0] | out[1] << 8 | (uint32_t)out[2] << 16 | (uint32_t)out[3] << 24;
        if (r != 44100 && r != 48000) return false;
        A.rate = r;
        return true;
    }
    if ((type & 0x1F) == 1 && (type & 0x60) == 0x20) { in.assign(s[6] | s[7] << 8, 0); return true; }   /* HID */
    return false;
}

static void audio_goes_on(void)
{
    if (A.streaming && A.frame_no - A.last_audio > 1) {
        A.gaps.push_back({A.last_audio + 1, A.frame_no - A.last_audio - 1});
        say("audio gap of %u ms", A.frame_no - A.last_audio - 1);
    }
    if (!A.streaming) { A.streaming = true; ++A.starts; say("audio starts, %u Hz", A.rate); }
    A.last_audio = A.frame_no;
}
static void audio_packet(const std::vector<uint8_t> &d)
{
    ++A.packets;
    A.bytes += d.size();
    if (bench_device_odd()) {
        std::vector<int16_t> pcm;
        if (!bench_device_packet(2, d, pcm) && !bench_device_packet(1, d, pcm)) ++A.bad;
        for (int16_t v : pcm) if (A.file) fwrite(&v, 2, 1, A.file); else A.pcm.push_back(v);
        audio_goes_on();
        return;
    }
    unsigned alt = A.alt[1];
    if (A.config != 1 || !alt || d.size() > (alt == 1 ? 288u : 192u)) { ++A.bad; return; }
    unsigned per = A.rate / 1000;
    unsigned size = alt == 1 ? 6 : 4;
    if (d.size() % size || d.size() / size < per || d.size() / size > per + 1) ++A.bad;
    size_t n = d.size() / size;
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < 2; ++c) {
            const uint8_t *p = &d[i * size + c * size / 2];
            int16_t v = (int16_t)(size == 6 ? p[1] | p[2] << 8 : p[0] | p[1] << 8);
            if (A.file) fwrite(&v, 2, 1, A.file);
            else A.pcm.push_back(v);
        }
    audio_goes_on();
}

/* ---------------------------------------------------------------- a hub
 * "hub PORT [full]": from now on what is plugged in is a hub with four ports, as the one of WCH (1a86:8098) in the log of a real CX II-T, with
 * the device at PORT and a keyboard at another; "full": a hub that is only full speed. A high-speed hub's full-speed devices are reached
 * through its translator, and only so: the transfers must name the hub and the port, and sound has to come as siTDs. "hub out", "hub in":
 * the device is pulled out of the hub, and put back. "hub 0": no hub. */
static struct {
    uint32_t port, full, in;
    uint32_t addr, config;
    int next_addr;
    struct { uint32_t status, change; double reset_at; } p[5];
    double power_at;
} B;
static bool hub_there(void) { return B.port != 0; }
static unsigned bus_speed(void) { return hub_there() ? (B.full ? 0 : 2) : bench_device_speed(); }
static uint32_t hub_speed_bits(unsigned port) { unsigned sp = port == B.port ? bench_device_speed() : 1; return sp == 1 ? 0x200 : sp == 2 && !B.full ? 0x400 : 0; }
static bool hub_has(unsigned port) { return port == B.port ? B.in != 0 : port == (B.port == 2 ? 3u : 2u); }
static void device_reset(void)
{
    A.addr = 0; A.config = 0; A.next_addr = -1;
    memset(A.alt, 0, sizeof A.alt);
    bench_device_plugged();
}
static void hub_reset(void)
{
    B.addr = B.config = 0; B.next_addr = -1; B.power_at = 0;
    memset(B.p, 0, sizeof B.p);
}
static void hub_tick(double t)
{
    if (!hub_there() || !H.attached) return;
    for (unsigned n = 1; n <= 4; ++n) {
        bool there = hub_has(n) && (B.p[n].status & 0x100) && t - B.power_at > 60;
        if (there != (bool)(B.p[n].status & 1)) {
            B.p[n].status = (B.p[n].status & 0x100) | (there ? 1 | hub_speed_bits(n) : 0);
            B.p[n].change |= 1;
            if (n == B.port && !there) A.addr = 0xFF;                 /* nobody answers any more */
        }
        if ((B.p[n].status & 0x10) && t >= B.p[n].reset_at) {
            B.p[n].status = (B.p[n].status & ~0x10u) | 2;
            B.p[n].change |= 0x10;
            if (n == B.port) device_reset();
        }
    }
}
static bool hub_control(const uint8_t *s, std::vector<uint8_t> &in)
{
    unsigned type = s[0], req = s[1], value = s[2] | s[3] << 8, index = s[4] | s[5] << 8;
    if (type == 0x80 && req == 6) {
        if (value >> 8 == 1) { in = {18, 1, 0, 2, 9, 0, (uint8_t)(B.full ? 0 : 1), 64, 0x86, 0x1A, 0x98, 0x80, 0, 1, 0, 1, 0, 1}; return true; }
        if (value == 0x200) { in = {9, 2, 25, 0, 1, 1, 0, 0xE0, 50, 9, 4, 0, 0, 1, 9, 0, 0, 0, 7, 5, 0x81, 3, 1, 0, 12}; return true; }
        if (value == 0x300) { in = {4, 3, 9, 4}; return true; }
        if (value == 0x301) { in = {2, 3}; for (const char *p = "USB Hub"; *p; ++p) { in.push_back((uint8_t)*p); in.push_back(0); } in[0] = (uint8_t)in.size(); return true; }
        return false;
    }
    if (type == 0x00 && req == 5) { B.next_addr = (int)value; return true; }
    if (type == 0x00 && req == 9) { B.config = value; return true; }
    if (type == 0xA0 && req == 6 && value == 0x2900) { in = {9, 0x29, 4, 0, 0, 50, 100, 0, 0xFF}; return true; }
    if (type == 0xA0 && req == 0 && !index) { in = {0, 0, 0, 0}; return true; }
    if (!B.config) return false;
    if (type == 0x23 && req == 8) return !B.full;                    /* CLEAR_TT_BUFFER */
    if (index < 1 || index > 4) return false;
    auto &q = B.p[index];
    if (type == 0xA3 && req == 0) { in = {(uint8_t)q.status, (uint8_t)(q.status >> 8), (uint8_t)q.change, (uint8_t)(q.change >> 8)}; return true; }
    if (type == 0x23 && req == 3) {
        if (value == 8) { if (!B.power_at) B.power_at = now_ms(); q.status |= 0x100; return true; }
        if (value == 4) { if (q.status & 1) { q.status = (q.status & ~2u) | 0x10; q.reset_at = now_ms() + 11; if (index == B.port) A.addr = 0xFF; } return true; }
        return false;
    }
    if (type == 0x23 && req == 1) {
        if (value >= 16 && value <= 20) q.change &= ~(1u << (value - 16));
        else if (value == 1) { q.status &= ~2u; if (index == B.port) A.addr = 0xFF; }
        return true;
    }
    return false;
}
/* ROUTE: a queue head's info2 or a siTD's word with hub and port moved to the same place: is this how the device is reached? */
static bool right_way(unsigned hub, unsigned port)
{
    if (!hub_there() || B.full || bench_device_speed() == 2) return !hub;
    return hub == B.addr && port == B.port;
}
/* ----------------------------------------------------------- EHCI engine */
static uint32_t *pm(uint32_t a, size_t n = 4) { return (uint32_t *)phys_mem_ptr(a & ~3u, n); }

static void run_periodic(void)
{
    ++A.frame_no;
    bool on = (H.cmd & 1) && (H.cmd & 0x10) && H.host && H.attached;
    if (!on) {
        if (A.streaming) { A.streaming = false; ++A.stops; say("audio schedule off"); }
        return;
    }
    uint32_t *list = pm(H.periodic + (((H.uframe >> 3) & 1023) << 2));
    bench_dma(H.periodic + (((H.uframe >> 3) & 1023) << 2), 4, false);
    uint32_t link = list ? *list : 1;
    for (int guard = 0; !(link & 1) && guard < 32; ++guard) {
        if ((link >> 1 & 3) == 2) {                           /* a siTD: OUT, through a hub's translator */
            uint32_t *si = pm(link & ~31u, 28);
            if (!si) { H.sts |= 0x10; say("periodic list points outside memory: %08x", link); break; }
            bench_dma(link & ~31u, 28, false);
            uint32_t next = si[0];
            if (si[3] & 0x80) {
                unsigned addr = si[1] & 0x7F, ep = si[1] >> 8 & 15, len = si[3] >> 16 & 0x3FF, parts = len ? (len + 187) / 188 : 1;
                bool ok = !(si[1] & 0x80000000u) && right_way(si[1] >> 16 & 0x7F, si[1] >> 24 & 0x7F) && hub_there() && !B.full && bench_device_speed() == 0
                    && (si[2] & 0xFF) == (1u << parts) - 1 && (si[5] & 7) == parts && (si[5] >> 3 & 3) == (parts > 1 ? 1u : 0u) && si[6] == 1;
                std::vector<uint8_t> d(len);
                uint32_t a = si[4];
                bench_dma(a, std::min(len, 0x1000u - (a & 0xFFF)), false);
                for (unsigned k = 0; ok && k < len; ++k) {
                    uint32_t at = (a & 0xFFF) + k < 0x1000 ? a + k : (si[5] & ~0xFFFu) + ((a & 0xFFF) + k - 0x1000);
                    uint8_t *q = (uint8_t *)phys_mem_ptr(at, 1);
                    if (!q) ok = false; else d[k] = *q;
                }
                if (!ok) { ++A.rejected; if (A.rejected < 8) say("split transaction refused: %08x %08x %08x %08x %08x %08x", si[1], si[2], si[3], si[4], si[5], si[6]); }
                else if (addr == A.addr && (ep == 2 || bench_device_odd())) audio_packet(d);     /* nobody there: the controller does not hear of it */
                bench_dma((link & ~31u) + 12, 12, true);
                si[3] = ok ? 0 : (si[3] & ~0x80u) | 0x40;
                si[4] += len;
                si[5] &= ~0x1Fu;
            }
            link = next;
            continue;
        }
        if ((link >> 1 & 3) != 0) break;
        uint32_t *it = pm(link & ~31u, 64);
        if (!it) { H.sts |= 0x10; say("periodic list points outside memory: %08x", link); break; }
        bench_dma(link & ~31u, 64, false);
        unsigned addr = it[9] & 0x7F, ep = it[9] >> 8 & 15, maxpkt = it[10] & 0x7FF;
        bool dir_in = it[10] >> 11 & 1;
        for (int u = 0; u < 8; ++u) {
            uint32_t t = it[1 + u];
            if (!(t & 0x80000000u)) continue;
            unsigned len = t >> 16 & 0xFFF, pg = t >> 12 & 7, off = t & 0xFFF;
            for (unsigned o = off, left = len; left;) {
                unsigned k = std::min(left, 0x1000u - (o & 0xFFF));
                bench_dma((it[9 + pg + (o >> 12)] & ~0xFFFu) + (o & 0xFFF), k, dir_in);
                o += k; left -= k;
            }
            std::vector<uint8_t> d(len);
            bool ok = true;
            for (unsigned k = 0; k < len; ++k) {
                unsigned o = off + k;
                uint32_t base = it[9 + pg + (o >> 12)] & ~0xFFFu;
                uint8_t *p = (uint8_t *)phys_mem_ptr(base + (o & 0xFFF), 1);
                if (!p) { ok = false; break; }
                d[k] = *p;
            }
            if (ok && !dir_in && addr == A.addr && right_way(0, 0) && (ep == 2 || bench_device_odd()) && len <= maxpkt) audio_packet(d);
            else { ++A.rejected; if (A.rejected < 8) say("iso transaction refused: addr %u ep %u len %u max %u", addr, ep, len, maxpkt); }
            bench_dma((link & ~31u) + 4 + 4 * u, 4, true);
            it[1 + u] = t & ~0xF0000000u;
        }
        link = it[0];
    }
}

/* the current control transfer */
static struct { std::vector<uint8_t> in, out; uint8_t setup[8]; size_t at; bool stall, have; } X;
static bool at_hub;                                           /* this transfer is the hub's own */
static bool any_control(const uint8_t *s, std::vector<uint8_t> &in, const std::vector<uint8_t> &out)
{
    if (!at_hub) return dev_control(s, in, out);
    dev_babbles = dev_silent = false;
    return hub_control(s, in);
}

static bool qtd_data(uint32_t *q, unsigned len, bool in, std::vector<uint8_t> &d)
{
    uint32_t off = q[3] & 0xFFF;
    for (unsigned k = 0; k < len; ++k) {
        unsigned o = off + k;
        if ((o >> 12) > 4) return false;
        if (!k || !(o & 0xFFF)) bench_dma((q[3 + (o >> 12)] & ~0xFFFu) + (o & 0xFFF), std::min(len - k, 0x1000u - (o & 0xFFF)), in);
        uint8_t *p = (uint8_t *)phys_mem_ptr((q[3 + (o >> 12)] & ~0xFFFu) + (o & 0xFFF), 1);
        if (!p) return false;
        if (in) *p = d[k]; else d.push_back(*p);
    }
    return true;
}

static void run_async(void)
{
    bool on = (H.cmd & 1) && (H.cmd & 0x20) && H.host;
    if (!on) { H.sts &= ~(1u << 15); return; }
    H.sts |= 1u << 15;
    if (!H.attached || (H.uframe & 3)) return;                /* one stage every half millisecond */
    uint32_t *qh = pm(H.async & ~31u, 48);
    if (!qh) { H.sts |= 0x10; return; }
    bench_dma(H.async & ~31u, 48, false);
    if (qh[6] & 0x40) return;                                 /* halted */
    unsigned addr = qh[1] & 0x7F;
    if (!(qh[6] & 0x80)) {                                    /* fetch the next qTD */
        uint32_t next = qh[4];
        if (next & 1) return;
        uint32_t *q = pm(next & ~31u, 32);
        if (!q) { H.sts |= 0x10; say("async list points outside memory: %08x", next); return; }
        bench_dma(next & ~31u, 32, false);
        if (!(q[2] & 0x80)) return;
        bench_dma((H.async & ~31u) + 12, 36, true);
        qh[3] = next & ~31u;
        for (int k = 0; k < 8; ++k) qh[4 + k] = q[k];
    }
    uint32_t cur = qh[3];
    uint32_t *q = pm(cur, 32);
    if (!q) return;
    unsigned pid = q[2] >> 8 & 3, len = q[2] >> 16 & 0x7FFF;
    uint32_t tok = q[2] & ~0x80u;
    at_hub = hub_there() && addr == B.addr;
    if (!at_hub && (addr != A.addr || !right_way(qh[2] >> 16 & 0x7F, qh[2] >> 23 & 0x7F))) { tok |= 0x40 | 0x08; }    /* nobody answers: transaction error */
    else if (dev_silent && pid != 2) return;                  /* it says "not yet", for ever */
    else if (pid == 2) {
        X.in.clear(); X.out.clear(); X.at = 0; X.stall = false; X.have = false;
        std::vector<uint8_t> s;
        if (len == 8 && qtd_data(q, 8, false, s)) {
            memcpy(X.setup, s.data(), 8);
            if ((X.setup[0] & 0x80) || !(X.setup[6] | X.setup[7])) {
                X.stall = !any_control(X.setup, X.in, X.out);
                X.have = true;
                size_t want = X.setup[6] | X.setup[7] << 8;
                if (X.in.size() > want) X.in.resize(want);
            }
            tok &= ~(0x7FFFu << 16);
        } else tok |= 0x40;
    } else if (X.stall) tok |= 0x40;
    else if (pid == 1) {
        size_t n = X.in.size() - X.at;
        if (n > len) n = len;
        std::vector<uint8_t> d(X.in.begin() + (long)X.at, X.in.begin() + (long)(X.at + n));
        if (!qtd_data(q, (unsigned)n, true, d)) tok |= 0x40;
        if (dev_babbles && len) tok |= 0x40 | 0x10;
        X.at += n;
        tok = (tok & ~(0x7FFFu << 16)) | (uint32_t)(len - n) << 16;
        if (!len && !at_hub && A.next_addr >= 0) { A.addr = (uint8_t)A.next_addr; A.next_addr = -1; }   /* its status stage */
        if (!len && at_hub && B.next_addr >= 0) { B.addr = (uint32_t)B.next_addr; B.next_addr = -1; }
    } else {
        if (len) {
            qtd_data(q, len, false, X.out);
            if (!X.have) { X.stall = !any_control(X.setup, X.in, X.out); X.have = true; }
            if (X.stall) tok |= 0x40;
        }
        tok &= ~(0x7FFFu << 16);
    }
    bench_dma(cur + 8, 4, true);
    bench_dma((H.async & ~31u) + 16, 12, true);
    q[2] = tok;
    qh[6] = tok;
    if (!(tok & 0x40)) {
        uint32_t next = (pid == 1 && (tok >> 16 & 0x7FFF)) ? q[1] : q[0];   /* short packet: alternate */
        if (next & 1) next = q[0];
        qh[4] = next;
        qh[6] &= ~0x80u;
    }
    if (tok & (1u << 15)) H.sts |= 1;
}

static void uframe(void)
{
    double t = now_ms();
    if (!bench_port) return;
    if (port_waits && !H.host && !H.vbus && t - H.vbus_off_at > 430) { port_waits = bench_port = false; return; }
    if (H.vbus && plug == PLUG_AUDIO && charger_on() && !H.dead) {
        /* TI-OS charges from "the computer" that is our own 5 V */
        if (!H.overcurrent_at) { H.overcurrent_at = t + 60; say("charger on while the calculator powers the port"); }
        else if (t >= H.overcurrent_at) {
            H.dead = true;
            port_disconnect("over-current, charger on", (1u << 10) | (1u << 8) | (1u << 5));
        }
    } else H.overcurrent_at = 0;
    if (!H.vbus && H.host) port_disconnect("5 V off", 1u << 8);
    if (H.hnp_at && !H.host && plug == PLUG_AUDIO && H.vbus && !H.dead && t - H.hnp_at > 104 && t - H.vbus_on_at > 104) {
        H.host = true;
        H.attached = true;
        device_reset();
        if (hub_there()) { hub_reset(); A.addr = 0xFF; }
        dev_babbles = dev_silent = false;
        H.portsc = 0x803;
        H.sts |= 4;
        usb_cx2.otgisr |= 1u << 8;
        say("host role, device attached");
    }
    hub_tick(t);
    if (H.cmd & 1) {
        H.sts &= ~(1u << 12);
        ++H.uframe;
        if (H.cmd & 0x10) H.sts |= 1u << 14; else H.sts &= ~(1u << 14);
        run_async();
        if (!(H.uframe & 7)) run_periodic();
    } else {
        H.sts |= 1u << 12;
        H.sts &= ~((1u << 14) | (1u << 15));
        if (!(++H.acc & 7)) { ++A.frame_no; if (A.streaming) { A.streaming = false; ++A.stops; } }
    }
}

void bench_finger_tick(void);
void bench_tick_32k(void)
{
    static uint32_t acc;
    ++ticks32;
    bench_finger_tick();
    usb_cx2_tick();
    if (!(ticks32 & 255)) usblink_cx2_tick();
    if (!bench_port) return;
    acc += 8000;
    while (acc >= 32768) { acc -= 32768; uframe(); }
}

bool bench_usb_read(uint32_t off, uint32_t *v)
{
    if (!bench_port) return false;
    if (!usb_powered()) { *v = 0; return true; }
    switch (off) {
    case 0x000: *v = 0x01000010; return true;
    case 0x010: *v = H.cmd; return true;
    case 0x014: *v = H.sts; return true;
    case 0x018: *v = H.intr; return true;
    case 0x01C: *v = H.uframe & 0x3FFF; return true;
    case 0x020: *v = 0; return true;
    case 0x024: *v = H.periodic; return true;
    case 0x028: *v = H.async; return true;
    case 0x030: *v = H.portsc; return true;
    case 0x080: *v = csr(); return true;
    }
    return false;
}

bool bench_usb_write(uint32_t off, uint32_t v)
{
    if (!bench_port) return false;
    if (!usb_powered()) return true;
    switch (off) {
    case 0x010:
        if (v & 2) {                                          /* host controller reset */
            say("host controller reset");
            H.cmd = 0x00080B00;
            H.sts = 0x1000;
            H.uframe = 0;
            return true;
        }
        H.cmd = v;
        return true;
    case 0x014: H.sts &= ~(v & 0x3F); raise_port_irq(); return true;
    case 0x018: H.intr = v; return true;
    case 0x01C: H.uframe = v & 0x3FFF; return true;
    case 0x020: return true;
    case 0x024: H.periodic = v & ~0xFFFu; return true;
    case 0x028: H.async = v & ~31u; return true;
    case 0x030: {
        uint32_t old = H.portsc;
        H.portsc &= ~(v & 0xA);                               /* change bits: write 1 to clear */
        if (!(v & 4)) H.portsc &= ~4u;
        if ((v & 0x100) && !(old & 0x100)) {
            H.portsc |= 0x100;
            H.portsc &= ~4u;
            A.addr = 0; A.config = 0; A.next_addr = -1;
            if (hub_there()) { hub_reset(); A.addr = 0xFF; }
        } else if (!(v & 0x100) && (old & 0x100)) {
            H.portsc &= ~0x100u;
            if (H.attached) H.portsc |= 4 | 8 | 2;            /* enabled, as logged on the real one (80f) */
        }
        return true;
    }
    case 0x080:
        H.csr_low = v & 0x3F;
        if ((v & 3) == 3) { if (!H.hnp_at) H.hnp_at = now_ms(); }
        else {
            H.hnp_at = 0;
            if (H.host && !(v & 1)) port_disconnect("host role given up", 1u << 8);
        }
        return true;
    }
    return false;
}

bool bench_pmu_read(uint32_t off, uint32_t *v)
{
    if (!bench_port) return false;
    if (off == 0x08) { *v = H.pmu08; return true; }
    if (off == 0x858) { *v = ((H.pmu08 & 0xC00) == 0xC00 ? 0xC : 0) | 0x30; return true; }
    return false;
}
bool bench_pmu_write(uint32_t off, uint32_t v)
{
    if (!bench_port) return false;
    if (off == 0x08) {
        if ((v ^ H.pmu08) & 0xC00) say("USB controller power %s", (v & 0xC00) == 0xC00 ? "on" : "off");
        H.pmu08 = v;
        return true;
    }
    return false;
}

/* -------------------------------------------------------------- cable
 * A computer's or a charger's cable in the port. What happens when is from the log of a real CX II-T; TI-OS's word for it in
 * brackets, and what it reads in the OTG register:
 *     0 ms  5 V are there (DEVICE_ENABLE, 3e0020), and TI-OS connects its pull-up: this is where the time starts
 *     100   nobody speaks on the bus: suspend (DEVICE_SUSPEND). After 5 s of that TI-OS takes it for a charger.
 *     170   the computer resets the bus (CONNECT, RESUME, RESUME_COMPLETED)
 *     250   and once more (CONNECT)
 *     330   it gives an address and a configuration (CONFIGURED, be0020)
 *   and out: suspend at once, after 210 ms no 5 V any more (UNCONFIGURED, DISABLE, 300020), after 430 ms the end of the
 *   session (310020). A calculator that sleeps is woken by the 5 V. */
static struct { uint32_t kind, step; double at, out_at; bool fast; int refused; } C = {0, 0, 0, -1e9, false, 0};
enum { RESET = 1, SUSPEND = 2, RESUME = 4 };                  /* in the controller's third interrupt group */

/* -------------------------------------------------------------- sleep
 * TI-OS sleeps for real when nothing keeps it awake: the processor is switched off, the memory refreshes itself. The On key
 * ends that, and what TI-OS has allowed in 90140004: the clock's alarm (it sets one 10 minutes ahead to save an open document,
 * and then a day ahead to look at the battery) and a cable with power. Then the boot ROM runs, finds the reason in 90140000 and
 * lets TI-OS go on where it was. */
static struct { uint32_t size, match, control, mask, raw, last, wake_mask, wake_reason, battery_mv, cable, cable_step, cable_ms, cable_out_ms, spare[3]; } W;
uint32_t bench_wake_mask, bench_wake_reason = WAKE_ON;
static uint32_t battery_mv = 4100;
#define INT_RTC 4

static void rtc_int(void) { int_set(INT_RTC, W.raw & W.mask & 1); }
bool bench_rtc_read(uint32_t off, uint32_t *v)
{
    switch (off) {
    case 0x04: *v = W.match; return true;
    case 0x0C: *v = W.control; return true;
    case 0x10: *v = W.mask; return true;
    case 0x14: *v = W.raw; return true;
    case 0x18: *v = W.raw & W.mask; return true;
    }
    return false;
}
bool bench_rtc_write(uint32_t off, uint32_t v)
{
    switch (off) {
    case 0x04: W.match = v; return true;
    case 0x0C: W.control = v; return true;
    case 0x10: W.mask = v & 1; rtc_int(); return true;
    case 0x1C: W.raw &= ~v; rtc_int(); return true;
    }
    return false;
}
static double slept_at, flash_idle_then;
void bench_falls_asleep(void)
{
    slept_at = now_ms();
    flash_idle_then = flash_idle_ms();
    if (flash_ctrl_busy()) printf("[SLEEP %.3f ms: the flash chip is still working]\n", slept_at);
}
bool bench_wake(uint32_t why)
{
    if (!(cpu_events & EVENT_SLEEP) || (why != WAKE_ON && !(bench_wake_mask & why))) return false;
    bench_wake_reason = why;
    if (why != WAKE_ON) say("woken by %s", why == WAKE_ALARM ? "the clock's alarm" : "a cable with power");
    cpu_reset();
    return true;
}
void bench_rtc_tick(uint32_t now)
{
    if (now != W.last && W.match - W.last - 1u < now - W.last) { W.raw |= 1; rtc_int(); }       /* reached since the last look */
    W.last = now;
    if (W.raw & W.mask & 1) bench_wake(WAKE_ALARM);
}
bool bench_sleep_suspend(emu_snapshot *snapshot)
{
    W.size = sizeof W;
    W.wake_mask = bench_wake_mask;
    W.wake_reason = bench_wake_reason;
    W.battery_mv = battery_mv;
    W.cable = C.kind;
    W.cable_step = C.step;
    W.cable_ms = (uint32_t)(now_ms() - C.at);
    W.cable_out_ms = (uint32_t)(now_ms() - C.out_at);
    return snapshot_write(snapshot, &W, sizeof W);
}
bool bench_sleep_resume(const emu_snapshot *snapshot)
{
    memset(&W, 0, sizeof W);
    int n = gzread((gzFile)snapshot->stream_handle, &W, sizeof W);
    if (n == 0) return true;
    if (n != (int)sizeof W || W.size != sizeof W) return false;
    bench_wake_mask = W.wake_mask;
    bench_wake_reason = W.wake_reason;
    battery_mv = W.battery_mv;
    C.kind = W.cable;
    C.step = W.cable_step;
    C.at = now_ms() - W.cable_ms;
    C.out_at = now_ms() - W.cable_out_ms;
    return true;
}

/* The converter's channels: 1 is the battery's voltage, 6 the cable's (4.34 V in the logs of the real one: "Charge USB 4339mV
 * 4089mV"), 7 a docking cradle's (there is none), 3 what the calculator runs on. TI-OS makes mV of them with these factors. */
static bool cable_power(void);
uint32_t bench_adc_read(uint32_t off)
{
    off &= 0xFFFF;
    if (off == 0x04) return (uint32_t)(battery_mv / 4.27519 + .5);
    if (off == 0x0C) return (uint32_t)((cable_power() ? 4340 : battery_mv) / 6.45681 + .5);
    if (off == 0x18) return (uint32_t)((cable_power() ? 4340 : 0) / 6.45681 + .5);
    if (off == 0x1C) return 0;
    return 0x6969;
}
static bool cable_power(void) { return C.kind != CABLE_OUT; }
bool bench_cable_in(void) { return cable_power(); }
bool bench_port_power(void) { return cable_power() || (bench_port && H.vbus); }

uint32_t bench_cable_csr(uint32_t written)
{
    uint32_t v = (written & 0x3F1F) | 0x20;
    double out = now_ms() - C.out_at;
    if (C.kind != CABLE_OUT || out < 200) v |= C.fast ? 0xBE0000 : 0x3E0000;
    else v |= out < 430 ? 0x300000 : 0x310000;
    return v;
}
static void enumerated(bool yes)
{
    C.fast = yes;
    usb_cx2_silent = yes && C.kind == CABLE_SILENT;
}
void bench_cable(int kind)
{
    double t = now_ms();
    if (kind == CABLE_OUT) {
        if (C.kind == CABLE_OUT) return;
        say("the cable comes out");
        C.kind = CABLE_OUT;
        C.step = 1;
        C.out_at = t;
        usb_cx2_silent = false;
        usb_cx2_events(0, SUSPEND);
        return;
    }
    if (C.kind != CABLE_OUT) {                                /* another program on the same computer */
        C.kind = (uint32_t)kind;
        if (C.step > 2) { C.step = 2; C.at = t - 160; }       /* it starts with a reset */
        return;
    }
    say("in the port: %s", kind == CABLE_POWER ? "a charger" : kind == CABLE_SILENT ? "a computer without TI's software" : "a computer");
    C.kind = (uint32_t)kind;
    C.step = 0;
    enumerated(false);
    usb_cx2_events(1 << 9 | 1 << 8, 0);
}
void bench_cable_tick(void)
{
    double t = now_ms(), e = t - C.at;
    if (C.kind == CABLE_OUT) {
        if (C.step == 1 && t - C.out_at >= 210) {
            C.step = 0;
            C.fast = false;
            usb_cx2_events(1 << 11 | 1 << 9 | 1 << 8 | 1 << 6, 0);
        }
        return;
    }
    if (cpu_events & EVENT_SLEEP) {
        C.step = 0;
        enumerated(false);
        bench_wake(WAKE_CABLE);
        return;
    }
    if (bench_port || C.kind == CABLE_OTHER) return;          /* a program is the host there: a computer sees nothing yet */
    if ((usb_cx2.phytest & 1) || !(usb_cx2.devctrl & 4)) {    /* TI-OS, or a program, has not connected its pull-up */
        if (C.step && usblink_connected) usblink_queue_abort();          /* it is gone, for the computer: what it was at has failed */
        C.step = 0;
        enumerated(false);
        return;
    }
    switch (C.step) {
    case 0: C.at = t; C.step = 1; C.refused = 0; break;
    case 1: if (e >= 100) { usb_cx2_events(0, SUSPEND); C.step = 2; } break;
    case 2: if (e >= 170 && C.kind != CABLE_POWER) { enumerated(false); usb_cx2_events(0, RESET | RESUME); C.step = 3; } break;
    case 3: if (e >= 250) { usb_cx2_events(0, RESET); C.step = 4; } break;
    case 4:
        if (e >= 330) {
            usb_setup p = {0, 5, 1, 0, 0};                    /* address 1; the configuration follows, see usb_cx2.cpp */
            enumerated(true);
            usb_cx2_receive_setup_packet(&p);
            C.step = 5;
        }
        break;
    }
}

static std::string task_name(void);
/* what a computer does then: it resets the bus and tries again, and gives up after the third time */
void bench_cable_refused(int request, int value)
{
    say("the calculator refuses the computer's request %d (%s %d), pc %08x lr %08x task %s", request, request == 5 ? "address" : request == 9 ? "configuration" : "value", value,
        arm.reg[15], arm.reg[14], task_name().c_str());
    if (++C.refused < 3) { C.step = 2; C.at = now_ms() - 70; }
    else { C.step = 9; say("the computer gives up"); }
}

static void port_mode(Plug p, bool powered)
{
    build_descriptors();
    if (!bench_port) {
        memset(&H, 0, sizeof H);
        H.cmd = 0x00080B00;
        H.sts = 0x1000;
        H.csr_low = 0x20;
        H.vbus = vbus_driven();
        bench_port = true;
    }
    port_waits = false;
    H.pmu08 = powered ? 0x10044F00 : 0x10044300;
    if (H.attached && p != PLUG_AUDIO) port_disconnect("unplugged", 1u << 8);
    plug = p;
    if (!A.rate) A.rate = 44100;
    say("top port: %s, controller %s", p == PLUG_AUDIO ? "USB earphones, passive adapter" : "nothing", powered ? "powered" : "off");
}

/* The bench's own state goes with a snapshot, in FILE.bench: what is plugged in
 * and how far the USB session has come. Times are kept relative to now. */
void bench_save(const char *snap)
{
    std::string name = std::string(snap) + ".bench";
    if (!bench_port) { remove(name.c_str()); return; }
    FILE *f = fopen(name.c_str(), "wb");
    if (!f) return;
    auto h = H;
    double t = now_ms();
    for (double *d : {&h.vbus_on_at, &h.vbus_off_at, &h.hnp_at, &h.reset_done_at, &h.overcurrent_at}) if (*d) *d -= t;
    int p = (int)plug + (port_waits ? 16 : 0);
    uint32_t a[] = {A.addr, A.config, (uint32_t)A.next_addr, A.rate, A.frame_no, A.last_audio, A.streaming};
    fwrite("BNCH1\n", 1, 6, f);
    fwrite(&p, sizeof p, 1, f);
    fwrite(&h, sizeof h, 1, f);
    fwrite(a, sizeof a, 1, f);
    fwrite(A.alt, sizeof A.alt, 1, f);
    auto b = B;
    b.power_at -= t;
    for (auto &q : b.p) q.reset_at -= t;
    fwrite(&b, sizeof b, 1, f);
    fclose(f);
}
void bench_load(const char *snap)
{
    std::string name = std::string(snap) + ".bench";
    FILE *f = fopen(name.c_str(), "rb");
    if (!f) return;
    char m[6];
    int p;
    uint32_t a[7];
    if (fread(m, 1, 6, f) == 6 && !memcmp(m, "BNCH1\n", 6) && fread(&p, sizeof p, 1, f) == 1 && fread(&H, sizeof H, 1, f) == 1 &&
        fread(a, sizeof a, 1, f) == 1 && fread(A.alt, sizeof A.alt, 1, f) == 1) {
        double t = now_ms();
        for (double *d : {&H.vbus_on_at, &H.vbus_off_at, &H.hnp_at, &H.reset_done_at, &H.overcurrent_at}) if (*d) *d += t;
        build_descriptors();
        port_waits = p >= 16;
        plug = (Plug)(p & 15);
        A.addr = (uint8_t)a[0]; A.config = (uint8_t)a[1]; A.next_addr = (int)a[2]; A.rate = a[3];
        A.frame_no = a[4]; A.last_audio = a[5]; A.streaming = a[6] != 0;
        A.starts = A.streaming;
        bench_port = true;
        memset(&B, 0, sizeof B);                              /* older ones end before it */
        if (fread(&B, sizeof B, 1, f) != 1) memset(&B, 0, sizeof B);
        else { B.power_at += t; for (auto &q : B.p) q.reset_at += t; }
    }
    fclose(f);
}

/* ================================================== exceptions and traces */
static unsigned crash_count;

static uint32_t *vm(uint32_t a, size_t n = 4)
{
    if (a & 3) return nullptr;
    return (uint32_t *)virt_mem_ptr(a, n);
}
static std::string task_name(void)
{
    /* Nucleus's current thread (TCD_Current_Thread, TI-OS 6.4.0.74): 8 characters at TCB + 16 */
    extern uint32_t bench_current_thread_ptr;
    uint32_t *p = bench_current_thread_ptr ? vm(bench_current_thread_ptr) : nullptr;
    if (!p || !*p) return "?";
    uint8_t *n = (uint8_t *)vm(*p + 16, 8);
    std::string s;
    for (int k = 0; n && k < 8 && n[k] >= 32 && n[k] < 127; ++k) s += (char)n[k];
    return s.empty() ? "?" : s;
}
uint32_t bench_current_thread_ptr;

static void print_cpu(void)
{
    printf("  regs");
    for (int r = 0; r < 16; ++r) printf(" r%d=%08x", r, arm.reg[r]);
    printf(" cpsr=%08x\n  stack", arm.cpsr_low28);
    for (int k = 0; k < 96; ++k) {
        uint32_t *w = vm(arm.reg[13] + 4 * k);
        if (!w) break;
        printf(" %08x", *w);
    }
    printf("\n");
}

/* "insns": the last instructions with the registers they found, in a ring. Written at the first crash or restart. */
bool bench_insns_on;
struct Insn { uint32_t pc, insn, r[15], cpsr, task; };
static std::vector<Insn> insns;
static size_t insns_at;                             /* how many there have been */
static std::string insns_file;
static bool insns_quit;
static uint32_t *insns_task;
void bench_insn(uint32_t pc, uint32_t insn)
{
    Insn &i = insns[insns_at++ % insns.size()];
    i.pc = pc; i.insn = insn;
    memcpy(i.r, arm.reg, sizeof i.r);
    i.cpsr = get_cpsr();
    i.task = insns_task ? *insns_task : 0;
}
static void insns_start(size_t n, const char *file, bool quit)
{
    insns.assign(n, Insn{});
    insns_at = 0; insns_file = file; insns_quit = quit;
    insns_task = bench_current_thread_ptr ? vm(bench_current_thread_ptr) : nullptr;
#ifndef __x86_64__
    do_translate = false;                           /* only translate_x86_64.c calls bench_insn */
#endif
    bench_insns_on = n != 0;
    translate_again();
}
/* One line each: address, code, what it is, and the registers it changed */
static std::string insns_line(size_t k, bool last)
{
    const Insn &i = insns[k % insns.size()];
    const bool thumb = i.cpsr & 0x20;
    char text[300], s[80];
    snprintf(text, sizeof text, "%08x: %08x\t?", i.pc, i.insn);
    if (uint32_t *w = vm(i.pc & ~3u)) {
        const uint32_t now = !thumb ? *w : i.pc & 2 ? *w >> 16 : *w & 0xFFFF;
        disasm_to = text;
        if (now == i.insn) { if (thumb) disasm_thumb_insn(i.pc); else disasm_arm_insn(i.pc); }
        disasm_to = nullptr;
    }
    std::string l = text;
    const uint32_t *after = last ? arm.reg : insns[(k + 1) % insns.size()].r;
    bool first = true;
    for (int r = 0; r < 15; ++r)
        if (last || after[r] != i.r[r]) {
            snprintf(s, sizeof s, "%s%s=%x", first ? "\t; " : " ", reg_name[r], last ? i.r[r] : after[r]);
            l += s; first = false;
        }
    return l;
}
/* The end of them, with loops told once */
static void insns_print_end(size_t from)
{
    struct Part { size_t k, n, times; };            /* N instructions from K on, and that many rounds of the same before */
    std::vector<Part> parts;
    auto pc = [](size_t k) { return insns[k % insns.size()].pc; };
    size_t end = insns_at, lines = 0;
    while (end > from && lines < 30) {
        size_t len = 0, times = 0;
        for (size_t p = 1; p <= 24 && !len; ++p) {
            size_t same = 0;
            while (end - from > p + same && pc(end - 1 - same) == pc(end - 1 - same - p)) ++same;
            if (same >= 2 * p) { len = p; times = same / p; }
        }
        if (!len) { len = 1; times = 0; }
        parts.push_back({end - len, len, times});
        end -= len * (times + 1);
        lines += len;
    }
    for (size_t j = parts.size(); j-- > 0;) {
        if (parts[j].times) printf("   -- %zu times the same %zu, and then:\n", parts[j].times, parts[j].n);
        for (size_t k = parts[j].k; k < parts[j].k + parts[j].n; ++k) printf("%s\n", insns_line(k, k + 1 == insns_at).c_str());
        if (parts[j].times) printf("   -- on from there:\n");
    }
}
static void insns_write(const char *why)
{
    if (!bench_insns_on) return;
    bench_insns_on = false;
    translate_again();
    const size_t n = std::min(insns_at, insns.size()), from = insns_at - n;
    FILE *f = insns_file.empty() ? nullptr : fopen(insns_file.c_str(), "w");
    if (!insns_file.empty() && !f) perror(insns_file.c_str());
    printf("[insns: the last %zu instructions before: %s%s%s]\n", n, why, f ? ", in " : "", f ? insns_file.c_str() : "");
    uint32_t task = 1, mode = 0;
    for (size_t k = from; f && k < insns_at; ++k) {
        const Insn &i = insns[k % insns.size()];
        std::string l;
        if (i.task != task || (i.cpsr & 0x1F) != mode) {
            uint8_t *t = i.task ? (uint8_t *)vm(i.task + 16, 8) : nullptr;
            const uint32_t m = i.cpsr & 0x1F;
            l = std::string("-- task ") + (t ? std::string((char *)t, strnlen((char *)t, 8)) : std::string("none")) +
                (m == 0x12 ? ", interrupt" : m == 0x11 ? ", fast interrupt" : m == 0x17 ? ", abort" : m == 0x1B ? ", undefined" : "") + "\n";
            task = i.task; mode = m;
        }
        l += insns_line(k, k + 1 == insns_at) + "\n";
        fputs(l.c_str(), f);
    }
    if (f) fclose(f);
    insns_print_end(from);
    printf("[insns end]\n");
    if (insns_quit) { printf("[quit at the crash]\n"); fflush(stdout); _exit(0); }
    std::vector<Insn>().swap(insns);
    fflush(stdout);
}

void bench_exception(int type, uint32_t addr, uint32_t status)
{
    static const char *const names[] = {"reset", "undefined instruction", "swi", "prefetch abort", "data abort"};
    ++crash_count;
    if (crash_count > 40) return;
    printf("[CRASH %u %.3f ms: %s at pc %08x, address %08x status %02x, task %s]\n", crash_count, now_ms(),
           type < 5 ? names[type] : "?", arm.reg[15], addr, status, task_name().c_str());
    print_cpu();
    insns_write("the crash");
    fflush(stdout);
}
void bench_reset(const char *why)
{
    printf("[RESET %.3f ms: %s, task %s]\n", now_ms(), why, task_name().c_str());
    print_cpu();
    insns_write("the restart");
    fflush(stdout);
}

/* Who called: words on the stack that follow a call instruction. Not exact (old
   ones may still lie there), but the order is right. */
static void print_calls(uint32_t sp, int most)
{
    printf(" calls");
    for (int k = 0, found = 0; k < 400 && found < most; ++k) {
        uint32_t *w = vm(sp + 4 * k);
        if (!w) break;
        uint32_t r = *w;
        if ((r & 3) || r < 0x10000000u || r >= 0x14000000u) continue;
        uint32_t *i = vm(r - 4);
        if (!i || !((*i & 0x0f000000u) == 0x0b000000u || (*i & 0x0ffffff0u) == 0x012fff30u || (*i & 0x0ffff000u) == 0x01a0e000u)) continue;
        printf(" %08x", r);
        ++found;
    }
}
struct Tp { std::string name; bool quiet; uint64_t hits; uint64_t last_us, max_gap_us; int words; uint32_t at; bool stay; };
bool bench_traces_stay;             /* those that are set now are not for the commands that follow to remove (fbctl's copies, "park") */
static std::map<uint32_t, Tp> tps;
static std::map<uint32_t, uint32_t> wps;                      /* address -> last value */

/* "who": how much of the processor each of TI-OS's tasks had. Nucleus writes down whom it starts (interrupts count
 * for the task they came in). */
static bool who_on;
static double who_since, who_from;
static std::map<std::string, double> who_ms;
static std::string who_now;
static uint32_t who_starts;
static void who_change(void)
{
    double t = now_ms();
    uint32_t *p = vm(bench_current_thread_ptr);
    std::string next = p && *p ? task_name() : "nobody";
    who_ms[who_now] += t - who_since;
    who_since = t;
    who_starts += next != who_now;
    who_now = next;
}

bool bench_headless;                /* set by fbctl: there is nobody to answer the debugger's prompt */
bool bench_debugger(int reason, uint32_t addr)
{
    if (reason == DBG_EXCEPTION && bench_headless) { print_cpu(); return true; }
    if (reason == DBG_EXEC_BREAKPOINT) {
        auto it = tps.find(arm.reg[15]);
        if (it == tps.end()) return false;
        extern long long fb_now_us(void);
        uint64_t t = (uint64_t)fb_now_us();
        Tp &tp = it->second;
        if (tp.hits && t - tp.last_us > tp.max_gap_us) tp.max_gap_us = t - tp.last_us;
        tp.last_us = t;
        ++tp.hits;
        if (!tp.quiet) {
            printf("[tp %s %.3f r0=%x r1=%x r2=%x r3=%x lr=%08x sp=%08x task=%s", tp.name.c_str(), (double)t / 1000.0, arm.reg[0],
                   arm.reg[1], arm.reg[2], arm.reg[3], arm.reg[14], arm.reg[13], task_name().c_str());
            for (int k = 0; k < tp.words; ++k) { uint32_t *w = vm((tp.at ? tp.at : arm.reg[0]) + 4 * k); if (w) printf(" %08x", *w); }
            if (tp.words < 0) print_calls(arm.reg[13], -tp.words);
            printf("]\n");
        }
        return true;
    }
    if (reason == DBG_WRITE_BREAKPOINT) {
        if (who_on && (addr & ~3u) == bench_current_thread_ptr) { who_change(); return true; }
        printf("[watch %.3f write near %08x pc %08x lr %08x task %s]\n", now_ms(), addr, arm.reg[15], arm.reg[14], task_name().c_str());
        return true;
    }
    return false;
}

/* =============================================================== caches */
/* Firebird has no caches, so a program that forgets to clean or invalidate
 * them works here and fails on the calculator. This keeps track of what the
 * real ones (ARM926EJ-S: write-back data cache, 32-byte lines) may hold for
 * the memory the USB controller uses, and of code that has been changed, and
 * prints one "[CACHE ...]" line per place that relies on luck:
 *   - the controller reads a word that the processor has changed and not cleaned;
 *   - the controller writes next to such a change, which would later be written
 *     back over it;
 *   - the processor reads (or changes) its old copy of what the controller wrote;
 *   - code runs that was changed without cleaning the data cache and flushing
 *     the instruction cache.
 * A line is watched from its first use by the controller on. "cache 0" turns it
 * off, "cache stat" says how much it has seen. */
static std::set<uint32_t> watched;              /* "watchw" */
bool bench_watched(uint32_t pa) { return watched.count(pa & ~3u) != 0; }
static void watch_word(uint32_t at, bool on);
struct CLine {
    uint8_t dirty = 0;              /* words changed by the processor and not cleaned */
    uint8_t dev = 0;                /* words the controller wrote while the processor may have had the line */
    bool held = false;              /* the processor may have the line */
    bool cached = false, write_back = false;
    uint32_t by = 0;                /* who changed it last */
    uint32_t cleans = 0, drops = 0; /* the operations on the whole cache it has seen */
};
static std::unordered_map<uint32_t, CLine> clines;
static uint32_t all_cleans, all_drops;
static bool cache_on = true;
static unsigned cache_reports;
static uint64_t cache_dma_reads, cache_dma_writes;
static std::set<uint64_t> cache_said;
extern "C" uint32_t translate_where(void);
#if defined(__x86_64__)
static uint32_t where(void) { return translate_where(); }
#else
static uint32_t where(void) { return arm.reg[15]; }
#endif

static void cache_say(int kind, uint32_t pc, uint32_t by, const char *fmt, ...)
{
    if (!cache_said.insert((uint64_t)kind << 60 ^ (uint64_t)pc << 28 ^ by).second) return;
    if (++cache_reports > 60) return;
    printf("[CACHE %u %.3f ms: ", cache_reports, now_ms());
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("; task %s]\n", task_name().c_str());
}

/* how the OS maps a physical address (TI-OS: virtual = physical) */
static void cache_attr(uint32_t a, CLine &l)
{
    l.cached = l.write_back = false;
    if (!(arm.control & 1) || !(arm.control & 4)) return;
    uint32_t *l1 = (uint32_t *)phys_mem_ptr((arm.translation_table_base & ~0x3fffu) + (a >> 20) * 4, 4), e = l1 ? *l1 : 0;
    if ((e & 3) == 1) {
        uint32_t *l2 = (uint32_t *)phys_mem_ptr((e & ~0x3ffu) + ((a >> 12) & 0xff) * 4, 4);
        e = l2 ? *l2 : 0;
        if (!(e & 3)) return;
    } else if ((e & 3) != 2) return;
    l.cached = e >> 3 & 1;
    l.write_back = l.cached && (e >> 2 & 1);
}
static void cache_sync(CLine &l)
{
    if (l.drops != all_drops) { l.drops = all_drops; l.dirty = l.dev = 0; l.held = false; }
    if (l.cleans != all_cleans) { l.cleans = all_cleans; l.dirty = 0; }
}

/* memory a program has changed that has been run before: word -> who changed it */
struct CWord { uint32_t by; bool cleaned; };
static std::unordered_map<uint32_t, CWord> cwords;
unsigned bench_code_changed;
void bench_code_written(uint32_t pa)
{
    if (!cache_on) return;
    cwords[pa & ~3u] = CWord{where(), false};
    bench_code_changed = (unsigned)cwords.size();
}
void bench_code_runs(uint32_t pa)
{
    auto it = cwords.find(pa & ~3u);
    if (it == cwords.end()) return;
    CWord w = it->second;
    cwords.erase(it);
    bench_code_changed = (unsigned)cwords.size();
    cache_say(5, pa >> 8, w.by, "runs code at %08x that was changed at %08x without %s", pa, w.by,
              w.cleaned ? "flushing the instruction cache" : "cleaning the data cache and flushing the instruction cache");
}

void bench_cache_op(int op, uint32_t a)
{
    cc_cache_op(op, a);
    if (!cache_on) return;
    if (op & BC_ALL) {
        if (op & BC_CODE) {
            for (auto it = cwords.begin(); it != cwords.end();) it = it->second.cleaned ? cwords.erase(it) : std::next(it);
            bench_code_changed = (unsigned)cwords.size();
        }
        if (op & BC_CLEAN) { ++all_cleans; for (auto &w : cwords) w.second.cleaned = true; }
        if (op & BC_DROP) ++all_drops;
        return;
    }
    if (bench_code_changed)
        for (uint32_t k = a & ~31u; k < (a & ~31u) + 32; k += 4) {
            auto it = cwords.find(k);
            if (it == cwords.end()) continue;
            if (op & BC_CLEAN) it->second.cleaned = true;
            else if ((op & BC_CODE) && it->second.cleaned) { cwords.erase(it); bench_code_changed = (unsigned)cwords.size(); }
        }
    if (op & BC_CODE) return;
    auto it = clines.find(a >> 5);
    if (it == clines.end()) return;
    cache_sync(it->second);
    if (op & BC_CLEAN) it->second.dirty = 0;
    if (op & BC_DROP) { it->second.dirty = it->second.dev = 0; it->second.held = false; }
}

/* the words of the half of a line (what is written back at once) a word is in */
static uint8_t half(uint8_t words) { return (uint8_t)((words & 0x0F ? 0x0F : 0) | (words & 0xF0 ? 0xF0 : 0)); }

bool bench_mem_access(uint32_t pa, bool write)
{
    auto it = clines.find(pa >> 5);
    if (it == clines.end()) return false;
    CLine &l = it->second;
    uint8_t w = (uint8_t)(1u << (pa >> 2 & 7));
    if (cache_on && l.cached) {
        cache_sync(l);
        if (l.dev & (write ? half(w) : w)) {
            uint32_t pc = where();
            cache_say(write ? 4 : 3, pc, 0, "the processor %s %08x in its cache at %08x, but the USB controller has written there since",
                      write ? "changes" : "reads", pa, pc);
        }
        if (write && l.write_back) { l.dirty |= w; l.by = where(); }
        l.held = true;
    }
    extern bool bench_watched(uint32_t pa);
    return !(write && bench_watched(pa));
}

void bench_dma(uint32_t pa, uint32_t n, bool write)
{
    if (!cache_on || !n || pa < 0x10000000u || pa + n > 0x14000000u) return;
    if (write) ++cache_dma_writes; else ++cache_dma_reads;
    for (uint32_t a = pa & ~31u; a < pa + n; a += 32) {
        auto r = clines.emplace(a >> 5, CLine());
        CLine &l = r.first->second;
        if (r.second) {
            cache_attr(a, l);
            l.cleans = all_cleans;
            l.drops = all_drops;
            uint32_t *p = (uint32_t *)phys_mem_ptr(a, 32);
            if (l.cached && p) for (int k = 0; k < 8; ++k) RAM_FLAGS(p + k) |= RF_READ_BREAKPOINT | RF_WRITE_BREAKPOINT;
            continue;
        }
        if (!l.cached) continue;
        cache_sync(l);
        uint8_t words = 0;
        for (int k = 0; k < 8; ++k) if (a + 4 * k + 4 > pa && a + 4 * k < pa + n) words |= (uint8_t)(1u << k);
        if (l.dirty & (write ? half(words) : words))
            cache_say(write ? 2 : 1, l.by, 0, write ? "the USB controller writes to %08x while a change made at %08x is still in the cache, which goes over it later"
                                                    : "the USB controller reads %08x, changed at %08x and not cleaned from the cache", a, l.by);
        if (write && l.held) l.dev |= words;
    }
}

/* =============================================================== finger */
/* Touchpad reports at exact times: "pq US X Y C D [VX VY]" queues one, US after
 * the queue was started ("pstart"). Independent of the commands that run. */
struct Rep { uint64_t us; int x, y; bool c, d; bool hasv; int vx, vy; };
static std::vector<Rep> reps;
static size_t rep_at;
static uint64_t rep_t0;
static bool rep_on;
void bench_finger_tick(void)
{
    if (!rep_on) return;
    extern long long fb_now_us(void);
    uint64_t t = (uint64_t)fb_now_us();
    while (rep_at < reps.size() && t >= rep_t0 + reps[rep_at].us) {
        const Rep &r = reps[rep_at++];
        /* The Synaptics pad counts the movement itself, in steps of 4 units: what does not make a step yet
         * goes with the next report, and a count TI-OS has not read stops at its ends. */
        static int rest_x, rest_y;
        auto count = [](int8_t old, int d, int &rest) {
            d += rest;
            rest = d % 4;
            int v = old + d / 4;
            return (int8_t)(v < -128 ? -128 : v > 127 ? 127 : v);
        };
        if (r.hasv) { keypad.touchpad_rel_x = (int8_t)r.vx; keypad.touchpad_rel_y = (int8_t)r.vy; }
        else if (keypad.touchpad_contact && r.c) {
            keypad.touchpad_rel_x = count(keypad.touchpad_rel_x, r.x - keypad.touchpad_x, rest_x);
            keypad.touchpad_rel_y = count(keypad.touchpad_rel_y, r.y - keypad.touchpad_y, rest_y);
        } else keypad.touchpad_rel_x = keypad.touchpad_rel_y = rest_x = rest_y = 0;
        if (r.c) { keypad.touchpad_x = (uint16_t)r.x; keypad.touchpad_y = (uint16_t)r.y; }
        keypad.touchpad_contact = r.c;
        keypad.touchpad_down = r.d;
        keypad.kpc.gpio_int_active |= 0x800;
        keypad_int_check();
    }
    if (rep_at >= reps.size()) { rep_on = false; reps.clear(); rep_at = 0; }
}

/* ============================================================= commands */
static void watch_word(uint32_t at, bool on)
{
    uint32_t *p = vm(at);
    if (!p) return;
    uint32_t pa = phys_mem_addr(p);
    if (on) {
        RAM_FLAGS(p) |= RF_WRITE_BREAKPOINT;
        watched.insert(pa);
    } else {
        watched.erase(pa);
        if (!clines.count(pa >> 5)) RAM_FLAGS(p) &= ~RF_WRITE_BREAKPOINT;
    }
}

bool bench_command(const char *line)
{
    if (cc_command(line)) return true;
    char c[32] = "", a[512] = "", b[512] = "";
    int n = sscanf(line, "%31s %511s %511s", c, a, b);
    if (n < 1) return false;
    std::string cmd = c;
    if (cmd == "plug") {                     /* plug audio|none [powered|off] */
        bool on = strcmp(b, "off") != 0;
        port_mode(!strcmp(a, "audio") ? PLUG_AUDIO : PLUG_NONE, on);
        return true;
    }
    if (cmd == "device") {                   /* device NAME [SEED]: what "plug audio" plugs in from now on (bench_devices.cpp) */
        if (!bench_device_choose(a, (uint32_t)strtoul(b, nullptr, 10))) { printf("[device: %s]\n", bench_device_names()); return true; }
        A.wordless = b[0] == '1';
        if (!strcmp(a, "earpods")) A.rate = 44100;
        return true;
    }
    if (cmd == "hub") {                      /* hub PORT [full] | out | in | 0 */
        if (!strcmp(a, "out")) B.in = 0;
        else if (!strcmp(a, "in")) B.in = 1;
        else { B.port = (uint32_t)atoi(a) <= 4 ? (uint32_t)atoi(a) : 0; B.full = !strcmp(b, "full"); B.in = 1; hub_reset(); }
        return true;
    }
    if (cmd == "portoff") {
        if (bench_port && (H.host || H.vbus || (H.vbus_off_at > 0 && now_ms() - H.vbus_off_at <= 430))) {
            if (plug != PLUG_NONE) port_mode(PLUG_NONE, usb_powered());
            port_waits = true;
        } else port_waits = bench_port = false;
        return true;
    }
    if (cmd == "audio") {
        if (!strcmp(a, "stat")) {
            uint64_t lost = 0;
            for (auto &g : A.gaps) lost += g.second;
            printf("[audio packets %llu bytes %llu bad %llu rejected %u gaps %zu lost_ms %llu starts %u stops %u streaming %d rate %u alt %u frame %u]\n",
                   (unsigned long long)A.packets, (unsigned long long)A.bytes, (unsigned long long)A.bad, A.rejected, A.gaps.size(),
                   (unsigned long long)lost, A.starts, A.stops, A.streaming, A.rate, A.alt[1], A.frame_no);
        } else if (!strcmp(a, "file")) {     /* what is heard from now on, 16-bit stereo */
            if (A.file) fclose(A.file);
            A.file = fopen(b, "wb");
        } else if (!strcmp(a, "close")) { if (A.file) fclose(A.file); A.file = nullptr; }
        else if (!strcmp(a, "clear")) {
            A.gaps.clear(); A.pcm.clear();
            A.packets = A.bytes = A.bad = 0;
            A.rejected = A.starts = A.stops = 0;
        }
        return true;
    }
    if (cmd == "otg") {
        printf("[otg csr %08x cmd %08x sts %08x port %08x host %d vbus %d gpio0 dir %02x out %02x pmu08 %08x pmu24 %08x otgisr %08x gimr %x]\n",
               csr(), H.cmd, H.sts, H.portsc, H.host, H.vbus, gpio.direction.b[0], gpio.output.b[0], H.pmu08, aladdin_pmu.int_state,
               usb_cx2.otgisr, usb_cx2.imr);
        return true;
    }
    if (cmd == "mhz") { bench_cpu_hz = (uint32_t)(atof(a) * 1e6); bench_clock_due = true; return true; }
    if (cmd == "flash") {                    /* flash READ WRITE ERASE [BYTE]: us, us, us, ns; flash 0: at once */
        double v[4] = {0, 0, 0, 0};
        int n = sscanf(line, "%*s %lf %lf %lf %lf", v, v + 1, v + 2, v + 3);
        for (int k = 0; k < 4 && n >= 1; ++k) if (k < 3 || n == 4 || n == 1) bench_flash_ns[k] = (unsigned)(v[k] * (k < 3 ? 1000 : 1));
        printf("[flash: %u us to read a page, %u to write one, %u to erase a block, %u ns a byte; now %s, %u bytes of a %s to go; since last: %u reads %u writes %u erases]\n",
               bench_flash_ns[0] / 1000, bench_flash_ns[1] / 1000, bench_flash_ns[2] / 1000, bench_flash_ns[3],
               flash_ctrl_busy() ? "busy" : "ready", (unsigned)nand_cx2_state.len_cur, nand_cx2_state.cmd & 2 ? "write" : "read",
               bench_flash_did[0], bench_flash_did[1], bench_flash_did[2]);
        bench_flash_did[0] = bench_flash_did[1] = bench_flash_did[2] = 0;
        return true;
    }
    if (cmd == "i2cns") { bench_i2c_byte_ns = (uint32_t)atoi(a); return true; }
    if (cmd == "iotrace") {                  /* iotrace BASE MASK [COUNT [PCBASE PCMASK]]: PC...: only from that code */
        char d[64] = "", pb[32] = "0", pm[32] = "0";
        sscanf(line, "%*s %*s %*s %63s %31s %31s", d, pb, pm);
        io_pc = (uint32_t)strtoul(pb, nullptr, 16);
        io_pc_mask = (uint32_t)strtoul(pm, nullptr, 16);
        bench_io_base = (uint32_t)strtoul(a, nullptr, 16);
        bench_io_mask = (uint32_t)strtoul(b, nullptr, 16);
        io_left = d[0] ? (uint32_t)atoi(d) : 200;
        return true;
    }
    if (cmd == "tp" || cmd == "tpq") {       /* tp ADDR NAME [WORDS]: print every time ADDR runs; tpq: only count */
        uint32_t at = (uint32_t)strtoul(a, nullptr, 16);
        char d[64] = "";
        sscanf(line, "%*s %*s %*s %63s", d);
        uint32_t *p = vm(at);
        if (!p) { printf("[tp: %08x is not mapped]\n", at); return true; }
        /* tp ADDR NAME bt: with the calls that led there */
        /* tp ADDR NAME WORDS MEM: the words at MEM instead of those r0 points to */
        uint32_t mem = 0;
        sscanf(line, "%*s %*s %*s %*s %x", &mem);
        if (tps.count(at) && tps[at].stay && !bench_traces_stay) return true;
        tps[at] = Tp{n >= 3 ? b : a, cmd == "tpq", 0, 0, 0, !strcmp(d, "bt") ? -24 : d[0] ? atoi(d) : 0, mem, bench_traces_stay};
        RAM_FLAGS(p) |= RF_EXEC_BREAKPOINT;      /* before the code is translated anew: that stops there */
        translate_again();
        return true;
    }
    if (cmd == "tpoff") {
        uint32_t at = (uint32_t)strtoul(a, nullptr, 16);
        for (auto it = tps.begin(); it != tps.end();) {
            if ((a[0] && it->first != at) || (it->second.stay && !bench_traces_stay)) { ++it; continue; }
            uint32_t *p = vm(it->first);
            if (p) RAM_FLAGS(p) &= ~RF_EXEC_BREAKPOINT;
            it = tps.erase(it);
        }
        return true;
    }
    if (cmd == "tpstat") {
        for (auto &t : tps)
            printf("[tp %s hits %llu last %.3f ms max gap %.3f ms]\n", t.second.name.c_str(), (unsigned long long)t.second.hits,
                   (double)t.second.last_us / 1000.0, (double)t.second.max_gap_us / 1000.0);
        return true;
    }
    if (cmd == "tpclear") { for (auto &t : tps) { t.second.hits = 0; t.second.max_gap_us = 0; } return true; }
    if (cmd == "who") {                      /* who [0]: every task's share of the processor since the last "who" */
        double t = now_ms(), all = t - who_from;
        if (who_on) {
            who_change();
            std::vector<std::pair<double, std::string>> l;
            for (auto &w : who_ms) l.push_back({w.second, w.first});
            std::sort(l.rbegin(), l.rend());
            printf("[who %.1f ms, %u changes:", all, who_starts);
            for (auto &w : l) if (all > 0 && w.first >= all / 1000) printf(" %s %.1f%%", w.second.c_str(), 100 * w.first / all);
            printf("]\n");
        }
        who_change();
        who_ms.clear();
        who_starts = 0;
        who_since = who_from = t;
        bool on = !(n >= 2 && !strcmp(a, "0"));
        if (on != who_on) {
            watch_word(bench_current_thread_ptr, on);
            who_on = on;
        }
        return true;
    }
    if (cmd == "watchw" || cmd == "unwatch") {      /* watchw ADDR [WORDS] */
        for (int k = 0; k < (n >= 3 ? atoi(b) : 1); ++k) watch_word((uint32_t)strtoul(a, nullptr, 16) + 4 * k, cmd == "watchw");
        return true;
    }
    if (cmd == "tasks") {                    /* tasks [NAME]: every task of TI-OS (Nucleus), its state and where it waits */
        static const char *const st[] = {"ready", "suspended", "sleeping", "mailbox", "queue", "pipe", "semaphore", "event", "partition", "memory", "driver", "finished", "terminated"};
        uint32_t *p = bench_current_thread_ptr ? vm(bench_current_thread_ptr) : nullptr;
        uint32_t cur = p ? *p : 0, first = 0;
        /* the running thread may be an interrupt's (HISR): look for a task block then */
        for (uint32_t at = 0x11300000u; !first && at < 0x14000000u - 64; at += 4) {
            uint32_t *w = vm(at);
            if (w && w[3] == 0x5441534bu && (w[0] & 3) == 0 && (w[1] & 3) == 0 && w[1] >= 0x10000000u && w[1] < 0x14000000u) {
                uint32_t *nx = vm(w[1]);
                if (nx && nx[3] == 0x5441534bu && nx[0] == at) first = at;
            }
        }
        uint32_t at = first;
        for (int k = 0; at && k < 100; ++k) {
            uint32_t *w = vm(at);
            if (!w || w[3] != 0x5441534bu) break;
            uint8_t *b = (uint8_t *)w;
            std::string name;
            for (int j = 16; j < 24 && b[j] >= 32 && b[j] < 127; ++j) name += (char)b[j];
            if (n < 2 || name == a) {
                uint32_t sp = at == cur ? arm.reg[13] : w[11];
                printf("[task %-8s %s%s prio %d stack %08x..%08x sp %08x, least free %u", name.c_str(), at == cur ? "running, " : "", b[24] < 13 ? st[b[24]] : "?",
                       b[26], w[9], w[10], sp, w[13]);
                print_calls(sp, 14);
                printf("]\n");
            }
            at = w[1];
            if (at == first) break;
        }
        return true;
    }
    if (cmd == "threadptr") { bench_current_thread_ptr = (uint32_t)strtoul(a, nullptr, 16); return true; }
    if (cmd == "cache") {                    /* cache 0|1|stat: the check for missing cache maintenance */
        if (!strcmp(a, "stat")) printf("[cache on=%d reports=%u lines=%zu dma reads=%llu writes=%llu]\n", cache_on, cache_reports, clines.size(),
                                       (unsigned long long)cache_dma_reads, (unsigned long long)cache_dma_writes);
        else cache_on = atoi(a) != 0;
        return true;
    }
    if (cmd == "cable") {                    /* cable computer|charger|out|suspend|resume|reset */
        std::string s = a;
        if (s == "computer") bench_cable(CABLE_SILENT);
        else if (s == "charger") bench_cable(CABLE_POWER);
        else if (s == "out") { usblink_queue_reset(); bench_cable(CABLE_OUT); }
        else if (s == "suspend") usb_cx2_events(0, SUSPEND);  /* the computer stops speaking to it */
        else if (s == "resume") usb_cx2_events(0, RESUME);
        else if (s == "reset") { C.step = 2; C.at = now_ms() - 160; }
        else printf("[cable %u step %u csr %08x]\n", C.kind, C.step, bench_cable_csr(usb_cx2.otgcs));
        return true;
    }
    if (cmd == "battery") {                  /* battery [MV]: TI-OS shows 10% below 3650, 2% below 3500, and switches off after a minute below 3400 */
        if (a[0]) battery_mv = (uint32_t)atoi(a);
        printf("[battery %u mV]\n", battery_mv);
        return true;
    }
    if (cmd == "power") {                    /* awake or asleep, and what may wake it */
        printf("[power %s wakes %08x last %08x alarm %u in %d s, slept at %.0f ms, the flash chip idle for %.1f ms then]\n", cpu_events & EVENT_SLEEP ? "asleep" : "awake",
               bench_wake_mask, bench_wake_reason, W.mask & 1, (int)(W.match - W.last), slept_at, flash_idle_then);
        return true;
    }
    if (cmd == "insns") {                    /* insns N [FILE [quit]]: keep the last N until the first crash; insns now: write them; insns 0 */
        char q[8] = "";
        sscanf(line, "%*s %*s %*s %7s", q);
        if (!strcmp(a, "now")) insns_write("this moment");
        else insns_start(std::min<size_t>(strtoul(a, nullptr, 10), 20000000), n >= 3 ? b : "", !strcmp(q, "quit"));
        return true;
    }
    if (cmd == "crashes") { printf("[crashes %u]\n", crash_count); return true; }
    if (cmd == "pq") {
        Rep r = {};
        unsigned long long us = 0;
        int cc = 0, dd = 0;
        int k = sscanf(line, "%*s %llu %d %d %d %d %d %d", &us, &r.x, &r.y, &cc, &dd, &r.vx, &r.vy);
        r.us = us; r.c = cc != 0; r.d = dd != 0; r.hasv = k >= 7;
        if (rep_on) { rep_on = false; reps.clear(); rep_at = 0; }
        reps.push_back(r);
        return true;
    }
    if (cmd == "pstart") {
        extern long long fb_now_us(void);
        rep_t0 = (uint64_t)fb_now_us();
        rep_at = 0;
        rep_on = !reps.empty();
        return true;
    }
    if (cmd == "pwait") { printf("[pad reports left %zu]\n", rep_on ? reps.size() - rep_at : 0); return true; }
    return false;
}
