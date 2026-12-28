/* Emulated USB mass storage host ("the computer") for testing calculator-side
 * USB device code in Firebird. Drives the CX II controller model as a host
 * would: bus reset, enumeration, Bulk-Only Transport, stalls. Driven by fbctl
 * "msc ..." commands. Not part of upstream Firebird. */
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "emu.h"
#include "bench.h"
#include "usb.h"
#include "usb_cx2.h"
#include "usblink.h"
#include "usblink_cx2.h"
#include "usbmsc_host.h"

struct Txn {
    enum Kind { CTRL_IN, CTRL_NODATA, BULK_OUT, BULK_IN, DELAY, ACTION } kind;
    usb_setup setup{};
    std::vector<uint8_t> data;
    uint32_t expect = 0, sent = 0;
    int ticks = 0;
    int limit = 0;                              /* when not to wait as long as a computer does: ticks of 20 ms */
    std::function<void()> action;
    std::function<void(Txn &, int)> done;      /* status: 0 ok, 1 stall, 2 timeout */
};

int usbmsc_busy = 0;
static std::deque<Txn> q;
static bool running, armed, hooked;
static int timeout_ticks, patience = 1500;    /* of 20 ms: a computer gives up after 30 s in which nothing moves */
static double silent_since, longest_silence;
static uint32_t tag = 1;
static uint32_t sectors;
static uint8_t addr = 7;
static bool enumerated, waiting;
static bool composite;        /* TI link on EP1 stays with usblink; MSC on EP2 */
static uint8_t msc_ep = 1;

static void start_front();
static void on_packet(uint8_t ep, const uint8_t *d, size_t n);
/* Packets the device has ready before the host asks: on a real bus they wait
   in the device (NAK) until the host's next IN transfer. */
static std::deque<std::vector<uint8_t>> early;

extern long long fb_now_us(void);
/* something has moved */
static void moved() {
    double now = (double)fb_now_us() / 1000;
    if (running && now - silent_since > longest_silence) longest_silence = now - silent_since;
    silent_since = now;
    timeout_ticks = patience;
}

static void finish(int status) {
    if (q.empty()) { running = false; return; }
    if (status != 2 && q.front().kind != Txn::DELAY && q.front().kind != Txn::ACTION) moved();
    Txn t = std::move(q.front());
    q.pop_front();
    running = false;
    if (t.done) t.done(t, status);
    start_front();
}

/* "msc pause": the computer is busy with something else (its disk) and neither sends nor reads for a while */
static double paused_until;
static bool paused() { return (double)fb_now_us() / 1000 < paused_until; }

static void push_out() {
    if (paused()) return;                                   /* see usbmsc_host_timer() */
    Txn &t = q.front();
    size_t n = t.data.size() - t.sent;
    if (n > 512) n = 512;
    if (!usb_cx2_host_out(msc_ep, t.data.data() + t.sent, n)) return;   /* wait for drain */
    t.sent += n;
    moved();                                                /* a computer gives up when nothing moves any more */
}

static void start_front() {
    while (!running && !q.empty()) {
        running = true;
        silent_since = (double)fb_now_us() / 1000;
        Txn &t = q.front();
        timeout_ticks = t.limit ? t.limit : patience;
        switch (t.kind) {
        case Txn::CTRL_IN:
        case Txn::CTRL_NODATA:
            usb_cx2_receive_setup_packet(&t.setup);
            return;
        case Txn::BULK_OUT:
            push_out();
            return;
        case Txn::BULK_IN:
            if (paused()) return;
            while (running && !q.empty() && q.front().kind == Txn::BULK_IN && !early.empty()) {
                std::vector<uint8_t> pkt = std::move(early.front());
                early.pop_front();
                size_t before = q.size();
                on_packet(msc_ep, pkt.data(), pkt.size());
                if (q.size() != before) return;             /* that transfer finished */
            }
            usb_cx2_in_taken();
            return;
        case Txn::DELAY:
            return;
        case Txn::ACTION:
            if (t.action) t.action();
            finish(0);
            return;     /* finish() already started the next one */
        }
    }
}

static void enqueue(Txn t) {
    q.push_back(std::move(t));
    start_front();
}

/* ---------------------------------------------------------------- hooks */

static void on_packet(uint8_t ep, const uint8_t *d, size_t n) {
    if (composite && ep == 1) { usblink_cx2_handle_packet(d, n); return; }
    if (ep != 0 && (!running || q.empty() || q.front().kind != Txn::BULK_IN || paused())) {
        early.emplace_back(d, d + n);       /* waits in the device until the host asks */
        return;
    }
    if (!running || q.empty()) { printf("[msc unexpected data ep%d %zu bytes]\n", ep, n); return; }
    Txn &t = q.front();
    if (ep == 0 && t.kind == Txn::CTRL_IN) { t.data.insert(t.data.end(), d, d + n); return; }
    if (ep != 0 && t.kind == Txn::BULK_IN) {
        t.data.insert(t.data.end(), d, d + n);
        moved();
        if (t.data.size() >= t.expect || n % 64 || n == 0) finish(0);   /* short or zero-length packet */
        return;
    }
    printf("[msc unexpected data ep%d %zu bytes during txn %d]\n", ep, n, (int)t.kind);
}

static int unread(int ep) { return ep == msc_ep ? (int)early.size() : 0; }

static void on_cx(bool done, bool stall) {
    (void)done;
    if (!running || q.empty()) { if (!composite) printf("[msc unexpected cx %s]\n", stall ? "stall" : "done"); return; }
    Txn &t = q.front();
    if (t.kind == Txn::CTRL_IN || t.kind == Txn::CTRL_NODATA) finish(stall ? 1 : 0);
    else printf("[msc cx %s during txn %d]\n", stall ? "stall" : "done", (int)t.kind);
}

static bool on_drained(int fifo) {
    if (composite && fifo != 2) return false;   /* the TI link's FIFO */
    if (!running || q.empty()) return true;
    Txn &t = q.front();
    if (t.kind != Txn::BULK_OUT || paused()) return true;
    if (t.sent >= t.data.size()) finish(0);
    else push_out();
    return true;
}

static void enumerate();

static void on_reg(uint32_t off, uint32_t old, uint32_t v) {
    if (off == 0x114) {
        if ((old & 1) && !(v & 1)) {
            printf("[msc device attached]\n");
            if (armed) { armed = false; enumerate(); }
        } else if (!(old & 1) && (v & 1)) {
            printf("[msc device detached]\n");
        }
    } else if (off == 0x160 && (v & 0x800) && !(old & 0x800)) {
        if (running && !q.empty() && q.front().kind == Txn::BULK_IN) finish(1);
        else printf("[msc IN stall]\n");
    }
}

void usbmsc_host_timer() {
    static bool was;
    const bool now = paused(), over = was && !now;
    was = now;
    if (!hooked || !running || q.empty() || now) return;
    Txn &t = q.front();
    if (over && t.kind == Txn::BULK_IN) { running = false; start_front(); return; }
    if (over && t.kind == Txn::BULK_OUT) { if (t.sent < t.data.size()) push_out(); else finish(0); return; }
    if (t.kind == Txn::DELAY) { if (--t.ticks <= 0) finish(0); return; }
    if (--timeout_ticks <= 0) {
        int kind = (int)t.kind;
        printf("[msc timeout in txn %d]\n", kind);
        finish(2);
    }
}

/* ---------------------------------------------------------------- helpers */

static std::string hex(const std::vector<uint8_t> &d, size_t max = 64) {
    std::string s;
    char b[4];
    for (size_t i = 0; i < d.size() && i < max; ++i) { snprintf(b, sizeof b, "%02x", d[i]); s += b; }
    return s;
}

static void ctrl(uint8_t type, uint8_t req, uint16_t value, uint16_t index, uint16_t length,
                 std::function<void(Txn &, int)> done) {
    Txn t;
    t.kind = (type & 0x80) ? Txn::CTRL_IN : Txn::CTRL_NODATA;
    t.setup = {type, req, value, index, length};
    t.done = done;
    enqueue(std::move(t));
}

static void delay(int ticks) { Txn t; t.kind = Txn::DELAY; t.ticks = ticks; enqueue(std::move(t)); }
static void action(std::function<void()> f) { Txn t; t.kind = Txn::ACTION; t.action = f; enqueue(std::move(t)); }

typedef std::function<void(int status, uint32_t residue, std::vector<uint8_t> &data)> BotDone;

/* One Bulk-Only command. dir: 1 in, 0 out/none. */
static void bot(const std::vector<uint8_t> &cdb, uint32_t len, bool in, std::vector<uint8_t> out, BotDone done) {
    auto data = std::make_shared<std::vector<uint8_t>>();
    std::vector<uint8_t> cbw(31, 0);
    memcpy(cbw.data(), "USBC", 4);
    uint32_t mytag = tag++;
    memcpy(&cbw[4], &mytag, 4);
    memcpy(&cbw[8], &len, 4);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = (uint8_t)cdb.size();
    memcpy(&cbw[15], cdb.data(), cdb.size());
    Txn c; c.kind = Txn::BULK_OUT; c.data = cbw;
    c.done = [](Txn &, int st) { if (st) printf("[msc CBW failed %d]\n", st); };
    enqueue(std::move(c));
    auto csw = [mytag, data, done](Txn &t, int st) {
        if (st == 2 || t.data.size() != 13 || memcmp(t.data.data(), "USBS", 4)) {
            printf("[msc bad CSW st=%d len=%zu %s]\n", st, t.data.size(), hex(t.data).c_str());
            done(-1, 0, *data);
            return;
        }
        uint32_t rtag, residue;
        memcpy(&rtag, &t.data[4], 4);
        memcpy(&residue, &t.data[8], 4);
        if (rtag != mytag) printf("[msc CSW tag mismatch]\n");
        done(t.data[12], residue, *data);
    };
    auto queue_csw = [csw](bool front) {
        Txn s; s.kind = Txn::BULK_IN; s.expect = 13; s.done = csw;
        if (front) q.push_front(std::move(s)); else q.push_back(std::move(s));
    };
    if (len && in) {
        Txn d; d.kind = Txn::BULK_IN; d.expect = len;
        d.done = [data, queue_csw](Txn &t, int st) {
            *data = t.data;
            if (st == 1) {
                /* Stalled: clear the halt, then read the CSW. */
                queue_csw(true);
                Txn c; c.kind = Txn::CTRL_NODATA; c.setup = {0x02, 1, 0, 0x81, 0};
                c.done = [](Txn &, int s2) { if (s2) printf("[msc clear halt failed %d]\n", s2); };
                q.push_front(std::move(c));
            } else queue_csw(true);
        };
        enqueue(std::move(d));
    } else {
        if (len && !in) {
            Txn d; d.kind = Txn::BULK_OUT; d.data = out; d.data.resize(len);
            enqueue(std::move(d));
        }
        Txn s; s.kind = Txn::BULK_IN; s.expect = 13; s.done = csw;
        enqueue(std::move(s));
    }
}

static void be32(std::vector<uint8_t> &c, int at, uint32_t v) {
    c[at] = v >> 24; c[at + 1] = v >> 16; c[at + 2] = v >> 8; c[at + 3] = v;
}

static void report(const char *name, int st, uint32_t residue, std::vector<uint8_t> &d) {
    printf("[msc %s status=%d residue=%u len=%zu data=%s]\n", name, st, residue, d.size(), hex(d).c_str());
}

static void done_busy() { action([] { if (usbmsc_busy > 0) --usbmsc_busy; }); }

static void enumerate() {
    action([] { usb_cx2_bus_reset_on(); });
    delay(2);
    action([] { usb_cx2_bus_reset_off(); });
    delay(2);
    auto show = [](const char *what) {
        return [what](Txn &t, int st) { printf("[msc %s st=%d len=%zu %s]\n", what, st, t.data.size(), hex(t.data).c_str()); };
    };
    ctrl(0x80, 6, 0x0100, 0, 64, [](Txn &t, int st) {
        printf("[msc device st=%d len=%zu %s]\n", st, t.data.size(), hex(t.data).c_str());
        if (t.data.size() >= 12 && t.data[8] == 0x51 && t.data[9] == 0x04) {
            /* The TI OS itself (re)attached, not the drive: wait for the next attach. */
            printf("[msc TI link device; still waiting for the drive]\n");
            q.clear();
            running = false;
            armed = true;
        }
    });
    ctrl(0x00, 5, addr, 0, 0, show("set_address"));
    ctrl(0x80, 6, 0x0200, 0, 9, show("config9"));
    ctrl(0x80, 6, 0x0200, 0, 255, show("config"));
    ctrl(0x80, 6, 0x0300, 0, 255, show("string0"));
    ctrl(0x80, 6, 0x0301, 0x409, 255, show("string1"));
    ctrl(0x80, 6, 0x0302, 0x409, 255, show("string2"));
    ctrl(0x80, 6, 0x0303, 0x409, 255, show("string3"));
    ctrl(0x80, 6, 0x0600, 0, 10, show("qualifier"));
    ctrl(0x00, 9, 1, 0, 0, show("set_config"));
    ctrl(0xa1, 0xfe, 0, 0, 1, show("max_lun"));
    bot({0x12, 0, 0, 0, 36, 0}, 36, true, {}, [](int s, uint32_t r, std::vector<uint8_t> &d) { report("inquiry", s, r, d); });
    bot({0x00, 0, 0, 0, 0, 0}, 0, false, {}, [](int s, uint32_t r, std::vector<uint8_t> &d) { report("tur", s, r, d); });
    bot({0x23, 0, 0, 0, 0, 0, 0, 0, 0xfc, 0}, 0xfc, true, {}, [](int s, uint32_t r, std::vector<uint8_t> &d) { report("format_capacities", s, r, d); });
    bot({0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 8, true, {}, [](int s, uint32_t r, std::vector<uint8_t> &d) {
        report("capacity", s, r, d);
        if (d.size() == 8) sectors = ((uint32_t)d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3]) + 1;
        printf("[msc sectors %u]\n", sectors);
    });
    bot({0x1a, 0, 0x3f, 0, 192, 0}, 192, true, {}, [](int s, uint32_t r, std::vector<uint8_t> &d) { report("mode_sense", s, r, d); });
    bot({0xd5, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 64, true, {}, [](int s, uint32_t r, std::vector<uint8_t> &d) { report("unknown_cmd", s, r, d); });
    bot({0x03, 0, 0, 0, 18, 0}, 18, true, {}, [](int s, uint32_t r, std::vector<uint8_t> &d) { report("sense", s, r, d); });
    action([] {
        printf("[msc enumerated]\n");
        enumerated = true;
        if (waiting) { waiting = false; if (usbmsc_busy > 0) --usbmsc_busy; }
    });
}

/* What waited there for the host to ask is gone, too. */
static void on_flushed(int fifo) {
    int in = (usb_cx2.epmap[msc_ep > 4] >> (8 * ((msc_ep - 1) & 3))) & 3;
    if (fifo == in) early.clear();
}

static void hook(bool on) {
    usb_cx2_flushed_hook = on_flushed;          /* also while no cable is in: the next computer must not get it */
    usb_cx2_host_mode = on && !composite;
    usb_cx2_host_hook = on ? on_packet : nullptr;
    usb_cx2_cx_hook = on ? on_cx : nullptr;
    usb_cx2_reg_hook = on ? on_reg : nullptr;
    usb_cx2_drained_hook = on ? on_drained : nullptr;
    usb_cx2_unread_hook = on ? unread : nullptr;
    hooked = on;
}

/* Read/write a list of sector ranges between the device and an image file. */
static void transfer_map(const std::string &map, const std::string &img, bool write) {
    FILE *m = fopen(map.c_str(), "r");
    if (!m) { printf("[msc cannot open %s]\n", map.c_str()); return; }
    FILE *f = fopen(img.c_str(), write ? "rb" : "r+b");
    if (!f && !write) f = fopen(img.c_str(), "w+b");
    if (!f) { fclose(m); printf("[msc cannot open %s]\n", img.c_str()); return; }
    auto file = std::shared_ptr<FILE>(f, fclose);
    auto failures = std::make_shared<int>(0);
    auto total = std::make_shared<uint32_t>(0);
    unsigned lba, count;
    ++usbmsc_busy;
    while (fscanf(m, "%u %u", &lba, &count) == 2) {
        while (count) {
            uint32_t n = count > 128 ? 128 : count;
            std::vector<uint8_t> cdb(10, 0);
            cdb[0] = write ? 0x2a : 0x28;
            be32(cdb, 2, lba);
            cdb[7] = n >> 8; cdb[8] = n;
            std::vector<uint8_t> out;
            if (write) {
                out.resize(n * 512);
                fseek(f, (long)lba * 512, SEEK_SET);
                if (fread(out.data(), 512, n, f) != n) printf("[msc short image read at %u]\n", lba);
            }
            uint32_t at = lba;
            bot(cdb, n * 512, !write, out, [file, at, n, write, failures, total](int s, uint32_t r, std::vector<uint8_t> &d) {
                if (s != 0 || r != 0) {
                    ++*failures;
                    printf("[msc %s lba %u status=%d residue=%u]\n", write ? "write" : "read", at, s, r);
                    /* A computer that hears that the medium has changed writes nothing more of what it had for the old one. */
                    if (write) while (!q.empty() && q.front().kind != Txn::ACTION) q.pop_front();
                }
                if (!write && d.size() == n * 512) {
                    fseek(file.get(), (long)at * 512, SEEK_SET);
                    fwrite(d.data(), 512, n, file.get());
                }
                *total += n;
            });
            lba += n;
            count -= n;
        }
    }
    fclose(m);
    action([failures, total, write] {
        fflush(nullptr);
        printf("[msc %smap done %u sectors, %d failures]\n", write ? "write" : "read", *total, *failures);
    });
    done_busy();
}

bool usbmsc_command(const char *line) {
    char cmd[32] = "", a[512] = "", b[512] = "", c[64] = "";
    int n = sscanf(line, "%*s %31s %511s %511s %63s", cmd, a, b, c);
    std::string s = cmd;
    if (s == "arm") {
        usblink_reset();
        bench_cable(CABLE_OTHER);
        hook(true);
        armed = true;
        enumerated = false;
        if (!(usb_cx2.phytest & 1)) printf("[msc armed; waiting for a soft reconnect]\n");
    } else if (s == "attach2") {
        /* Composite: the TI link (usblink) is already connected; talk to the
           mass storage interface on EP2 next to it. */
        composite = true;
        msc_ep = 2;
        hook(true);
        enumerated = false;
        waiting = true;
        ++usbmsc_busy;
        auto show = [](const char *what) {
            return [what](Txn &t, int st) { printf("[msc %s st=%d len=%zu %s]\n", what, st, t.data.size(), hex(t.data).c_str()); };
        };
        ctrl(0x80, 6, 0x0100, 0, 18, show("device"));
        ctrl(0x80, 6, 0x0200, 0, 9, show("config9"));
        ctrl(0x80, 6, 0x0200, 0, 255, show("config"));
        ctrl(0xa1, 0xfe, 0, 1, 1, show("max_lun"));
        bot({0x12, 0, 0, 0, 36, 0}, 36, true, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) { report("inquiry", st2, r, d); });
        bot({0x00, 0, 0, 0, 0, 0}, 0, false, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) { report("tur", st2, r, d); });
        bot({0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 8, true, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) {
            report("capacity", st2, r, d);
            if (d.size() == 8) sectors = ((uint32_t)d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3]) + 1;
            printf("[msc sectors %u]\n", sectors);
        });
        bot({0xd5, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 64, true, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) { report("unknown_cmd", st2, r, d); });
        bot({0x03, 0, 0, 0, 18, 0}, 18, true, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) { report("sense", st2, r, d); });
        action([] {
            printf("[msc enumerated]\n");
            enumerated = true;
            if (waiting) { waiting = false; if (usbmsc_busy > 0) --usbmsc_busy; }
        });
    } else if (s == "tur") {
        ++usbmsc_busy;
        bot({0x00, 0, 0, 0, 0, 0}, 0, false, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) { report("tur", st2, r, d); });
        bot({0x03, 0, 0, 0, 18, 0}, 18, true, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) { report("sense", st2, r, d); });
        bot({0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 8, true, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) {
            report("capacity", st2, r, d);
            if (d.size() == 8) printf("[msc sectors %u]\n", ((uint32_t)d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3]) + 1);
        });
        done_busy();
    } else if (s == "wait") {
        if (!enumerated) { waiting = true; ++usbmsc_busy; }
    } else if (s == "silence") {          /* the longest time in which the calculator kept the computer waiting, since the last look */
        printf("[msc silence %.0f ms]\n", longest_silence);
        longest_silence = 0;
    } else if (s == "off") {
        hook(false);
        q.clear();
        running = false;
        usbmsc_busy = 0;
    } else if (s == "readmap" && n >= 3) transfer_map(a, b, false);
    else if (s == "writemap" && n >= 3) transfer_map(a, b, true);
    else if (s == "eject") {
        ++usbmsc_busy;
        bot({0x1e, 0, 0, 0, 0, 0}, 0, false, {}, [](int st, uint32_t r, std::vector<uint8_t> &d) { report("allow", st, r, d); });
        bot({0x1b, 0, 0, 0, 0x02, 0}, 0, false, {}, [](int st, uint32_t r, std::vector<uint8_t> &d) { report("eject", st, r, d); });
        done_busy();
    } else if (s == "cmd" && n >= 3) {
        /* msc cmd HEXCDB LEN in|out|none */
        std::vector<uint8_t> cdb;
        for (size_t i = 0; i + 1 < strlen(a); i += 2) { unsigned v; sscanf(a + i, "%2x", &v); cdb.push_back((uint8_t)v); }
        uint32_t len = (uint32_t)strtoul(b, nullptr, 0);
        bool in = !strcmp(c, "in");
        ++usbmsc_busy;
        std::vector<uint8_t> out(len, 0x5a);
        bot(cdb, len, in, out, [](int st, uint32_t r, std::vector<uint8_t> &d) { report("cmd", st, r, d); });
        done_busy();
    } else if (s == "ctrl" && n >= 4) {
        /* msc ctrl TYPE REQUEST VALUE INDEX LENGTH, in hex: any request on the control pipe, sense or nonsense. (No data go with one to the
           calculator: TI-OS and nDrive have none that takes any.) */
        unsigned v[5] = {};
        sscanf(line, "%*s %*s %x %x %x %x %x", &v[0], &v[1], &v[2], &v[3], &v[4]);
        if (!hooked) { composite = true; msc_ep = 2; hook(true); }
        ++usbmsc_busy;
        Txn t;
        t.kind = (v[0] & 0x80) ? Txn::CTRL_IN : Txn::CTRL_NODATA;
        t.setup = {(uint8_t)v[0], (uint8_t)v[1], (uint16_t)v[2], (uint16_t)v[3], (uint16_t)v[4]};
        t.limit = 100;
        t.done = [](Txn &x, int st) { printf("[ctrl st=%d len=%zu %s]\n", st, x.data.size(), hex(x.data, 256).c_str()); };
        enqueue(std::move(t));
        done_busy();
    } else if (s == "pause" && n >= 2) {
        paused_until = (double)fb_now_us() / 1000 + atof(a);
    } else if (s == "cancel") {
        /* Somebody cancels a copy on the computer: it sends and reads no more. (Its driver tells an MTP device: "msc ctrl 21 64 0 1 6".) */
        printf("[msc cancelled: %zu transfers]\n", q.size());
        q.clear();
        running = waiting = false;
        usbmsc_busy = 0;
    } else if (s == "badcbw") {
        /* An invalid CBW must stall both pipes until a Bulk-Only reset. */
        ++usbmsc_busy;
        Txn t; t.kind = Txn::BULK_OUT; t.data.assign(31, 0x11);
        enqueue(std::move(t));
        delay(5);
        action([] { printf("[msc after bad cbw: in_stall=%d out_stall=%d]\n", !!(usb_cx2.epin[0] & 0x800), !!(usb_cx2.epout[0] & 0x800)); });
        ctrl(0x21, 0xff, 0, 0, 0, [](Txn &, int st) { printf("[msc bot reset st=%d]\n", st); });
        ctrl(0x02, 1, 0, 0x81, 0, [](Txn &, int st) { printf("[msc clear in st=%d]\n", st); });
        ctrl(0x02, 1, 0, 0x01, 0, [](Txn &, int st) { printf("[msc clear out st=%d]\n", st); });
        action([] { printf("[msc after reset: in_stall=%d out_stall=%d]\n", !!(usb_cx2.epin[0] & 0x800), !!(usb_cx2.epout[0] & 0x800)); });
        bot({0x00, 0, 0, 0, 0, 0}, 0, false, {}, [](int st, uint32_t r, std::vector<uint8_t> &d) { report("tur", st, r, d); });
        done_busy();
    } else if (s == "replug") {
        /* Cable back in, a computer enumerates the TI device (no MSC host). */
        hook(false);
        bench_cable(CABLE_SILENT);
        printf("[msc replugged]\n");
    } else if (s == "unplug") {
        /* Session end as the OTG block reports it: VBUS invalid, B-session
           end, latched OTG status (Firebird's own disconnect sequence). */
        bench_cable(CABLE_OUT);
        printf("[msc cable unplugged]\n");
    } else if (s == "attach3") {
        /* Composite with an MTP interface: the TI link (usblink) stays on EP1;
           raw bulk transfers on EP2 ("out FILE", "in FILE") carry MTP. */
        composite = true;
        msc_ep = 2;
        hook(true);
        waiting = true;
        ++usbmsc_busy;
        auto show = [](const char *what) {
            return [what](Txn &t, int st) { printf("[mtp %s st=%d len=%zu %s]\n", what, st, t.data.size(), hex(t.data).c_str()); };
        };
        ctrl(0x80, 6, 0x0100, 0, 18, show("device"));
        ctrl(0x80, 6, 0x0200, 0, 9, show("config9"));
        ctrl(0x80, 6, 0x0200, 0, 255, show("config"));
        ctrl(0x80, 6, 0x0300, 0, 255, show("langids"));
        ctrl(0x80, 6, 0x0310, 0x0409, 255, show("string16"));
        ctrl(0x80, 6, 0x0301, 0x0409, 255, show("string1"));
        action([] {
            printf("[mtp attached]\n");
            enumerated = true;
            if (waiting) { waiting = false; if (usbmsc_busy > 0) --usbmsc_busy; }
        });
    } else if (s == "out" && n >= 2) {
        /* One bulk OUT transfer with the contents of a file. */
        std::vector<uint8_t> data;
        if (FILE *f = fopen(a, "rb")) { int c; while ((c = fgetc(f)) != EOF) data.push_back((uint8_t)c); fclose(f); }
        size_t len = data.size();
        waiting = true;
        ++usbmsc_busy;
        Txn t; t.kind = Txn::BULK_OUT; t.data = std::move(data);
        t.done = [len](Txn &, int st) {
            printf("[mtp out %zu st=%d]\n", len, st);
            if (waiting) { waiting = false; if (usbmsc_busy > 0) --usbmsc_busy; }
        };
        enqueue(std::move(t));
    } else if (s == "in" && n >= 2) {
        /* One bulk IN transfer (until a short or zero-length packet) into a file. */
        std::string path = a;
        waiting = true;
        ++usbmsc_busy;
        Txn t; t.kind = Txn::BULK_IN; t.expect = 0xffffffffu;
        t.done = [path](Txn &tx, int st) {
            if (FILE *f = fopen(path.c_str(), "wb")) { fwrite(tx.data.data(), 1, tx.data.size(), f); fclose(f); }
            printf("[mtp in %zu st=%d]\n", tx.data.size(), st);
            if (waiting) { waiting = false; if (usbmsc_busy > 0) --usbmsc_busy; }
        };
        enqueue(std::move(t));
    } else if (s == "replug2" || s == "portreset") {
        /* Composite: cable back in after "unplug"; a computer enumerates the
           TI device again and talks to the drive interface next to it.
           "portreset": the cable has been in all the time, and the computer
           resets the port, as they do when a device does not answer. */
        const bool cable = s == "replug2";
        composite = true;
        msc_ep = 2;
        hook(true);
        waiting = true;
        ++usbmsc_busy;
        enumerated = false;
        auto show = [](const char *what) {
            return [what](Txn &t, int st) { printf("[msc %s st=%d len=%zu %s]\n", what, st, t.data.size(), hex(t.data).c_str()); };
        };
        if (cable) {
            action([] { bench_cable(CABLE_OTHER); });           /* 5 V: TI-OS connects within some tenths of a second */
            delay(25);
            action([] { usb_cx2_events(0, 1 | 4); });
            delay(4);
        }
        action([] { usb_cx2_events(0, 1); });                   /* a bus reset */
        delay(4);
        ctrl(0x00, 5, addr, 0, 0, show("set_address"));
        ctrl(0x80, 6, 0x0200, 0, 255, show("config"));
        ctrl(0x00, 9, 1, 0, 0, show("set_config"));
        delay(50);
        if (strcmp(a, "mtp")) {     /* "replug2 mtp": no SCSI commands */
            bot({0x00, 0, 0, 0, 0, 0}, 0, false, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) { report("tur", st2, r, d); });
            bot({0x00, 0, 0, 0, 0, 0}, 0, false, {}, [](int st2, uint32_t r, std::vector<uint8_t> &d) { report("tur", st2, r, d); });
        }
        action([] {
            printf("[msc enumerated]\n");
            enumerated = true;
            if (waiting) { waiting = false; if (usbmsc_busy > 0) --usbmsc_busy; }
        });
    } else if (s == "busreset") {
        waiting = true;
        ++usbmsc_busy;
        armed = false;
        enumerated = false;
        action([] { usb_cx2_bus_reset_on(); });
        delay(2);
        action([] { usb_cx2_bus_reset_off(); });
        delay(2);
        enumerate();
    } else {
        printf("[msc unknown %s]\n", cmd);
        return false;
    }
    return true;
}
