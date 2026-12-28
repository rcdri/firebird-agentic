// fbctl - scriptable headless Firebird front end (for testing Ndless programs without a GUI).
//
//   fbctl --create-flash OUT --manuf F --boot2 F --diags F --installer F     (CX II flash image)
//   fbctl --boot1 F --flash F | --snapshot F   --cmds FILE|-  [options]
//
// Commands come from FILE, which is polled while the emulator runs, so that they can be
// appended from outside, or with "-" from standard input: emulated time then stands still
// until the next command, and a session repeats exactly (emu.py works this way). Times are
// emulated milliseconds; the emulator runs as fast as it can.
//
//   --real         as fast as a real CX II: with its caches, its memory and storage of a calculator
//                  in use (cpucost.c). Without it an instruction takes a cycle, whatever it does.
//   --mhz N        a slower processor (the real clock is 396 MHz)
//   --quiet        no debug output of TI-OS and of the emulator
//   --nojit        interpreter only
//   --synaptics    from a cold boot: the touchpad of CX IIs before hardware revision AK
//                  (snapshots remember it)
//   --display HEX  from a cold boot: which display TI-OS finds, by the three bytes of its ID (default ff05ff,
//                  "LXD IPS"; 000000 is "Unknown Display"; snapshots remember it)
//
// The commands are listed in COMMANDS.md and, for the test bench, in core/bench.cpp.
#include <ctype.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <string>
#include <map>
#include <vector>

#include "core/debug.h"
#include "core/cpu.h"
#include "core/emu.h"
#include "core/mem.h"
#include "core/mmu.h"
#include "core/keypad.h"
#include "core/lcd.h"
#include "core/flash.h"
#include "core/usblink.h"
#include "core/usblink_queue.h"
#include "keymap.h"
#include "core/schedule.h"
#include "core/usb.h"
#include "core/usb_cx2.h"
#include "core/usblink_cx2.h"
#include "core/usbmsc_host.h"
#include "core/interrupt.h"
#include "core/bench.h"
#include "core/cx2.h"
#include "core/misc.h"

static FILE *cmd_file = nullptr;
static bool cmd_stdin;                  /* --cmds -: commands on standard input, one program driving the other */
static std::string cmd_path;
static long long vtime = 0, wait_until = 0;
/* emulated time in us: the last 10 ms throttle event plus the CPU cycles since */
long long fb_now_us(void)
{
    const struct sched_item *th = &sched.items[SCHED_THROTTLE];
    uint32_t rate = sched.clock_rates[CLOCK_CPU];
    uint32_t cur = sched.next_cputick + cycle_count_delta;
    long long remain = (long long)th->second * rate + th->cputick - cur;
    return vtime * 1000 + 10000 - remain * 1000000LL / rate;
}
/* The calculator's real-time clock follows emulated time from a fixed date, so
 * runs repeat exactly. "rtc 0" stops it, "rtc 1" lets it run. */
extern "C" uint32_t (*rtc_time_hook)(void);
static uint32_t rtc_base = 1797940800u;           /* 2026-12-22 12:00 */
static long long rtc_ran_ms, rtc_seen_ms;
static bool rtc_runs = true;
extern "C" struct rtc_state rtc;                                /* misc.c's */
static uint32_t emulated_seconds() {
    if (rtc_runs) rtc_ran_ms += vtime - rtc_seen_ms;
    rtc_seen_ms = vtime;
    return rtc_base + (uint32_t)(rtc_ran_ms / 1000);
}
static int prof_left;                   /* "prof MS": program counter samples still to take */
static std::vector<std::string> prof_lines;  /* pc lr mode, then code-like words from the stack */
static std::string prof_file = "prof.txt";
static int usb_busy = 0;
static bool meanwhile;                  /* "async 1": the next commands do not wait for a computer's transfer that is running */
static bool quiet_debug = false;
struct PendingRelease { long long at; std::string key; };
static std::vector<PendingRelease> releases;

void gui_do_stuff(bool wait);
void do_stuff(int i) {}

void gui_debug_printf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); gui_debug_vprintf(fmt, ap); va_end(ap); }
void gui_debug_vprintf(const char *fmt, va_list ap) { if (!quiet_debug) { vprintf(fmt, ap); fflush(stdout); } }
void gui_status_printf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); gui_debug_vprintf(fmt, ap); va_end(ap); putchar('\n'); }
void gui_perror(const char *msg) { gui_debug_printf("%s: %s\n", msg, strerror(errno)); }
void gui_debugger_entered_or_left(bool entered) {}
void gui_debugger_request_input(debug_input_cb callback) {
    // never block: leave the debugger immediately
    if (callback) callback("c\n");
}
void gui_putchar(char c) { putc(c, stdout); }
int gui_getchar() { return -1; }
void gui_set_busy(bool busy) {}
void gui_show_speed(double d) {}
void gui_usblink_changed(bool state) { printf("[usblink %s]\n", state ? "connected" : "disconnected"); fflush(stdout); }
void throttle_timer_off() {}
void throttle_timer_on() {}
void throttle_timer_wait(unsigned int usec) {}

static const std::map<std::string, int> &keynames() {
    using namespace keymap;
    static const std::map<std::string, int> m = {
        {"ret", ret}, {"enter", enter}, {"neg", neg}, {"space", space}, {"z", az}, {"y", ay}, {"0", n0},
        {"punct", punct}, {"on", on}, {"x", ax}, {"w", aw}, {"v", av}, {"3", n3}, {"u", au}, {"t", at},
        {"s", as}, {"1", n1}, {"pi", pi}, {"trig", trig}, {"pow10", pow10}, {"r", ar}, {"q", aq}, {"p", ap},
        {"6", n6}, {"o", ao}, {"n", an}, {"m", am}, {"4", n4}, {"ee", ee}, {"squ", squ}, {"l", al}, {"k", ak},
        {"j", aj}, {"9", n9}, {"i", ai}, {"h", ah}, {"g", ag}, {"7", n7}, {"div", keymap::div}, {"exp", keymap::exp},
        {"f", af}, {"e", ae}, {"d", ad}, {"c", ac}, {"b", ab}, {"a", aa}, {"equ", equ}, {"mult", mult},
        {"pow", keymap::pow}, {"var", var}, {"minus", minus}, {"pright", pright}, {"dot", dot}, {"pleft", pleft},
        {"5", n5}, {"cat", cat}, {"metrix", metrix}, {"del", del}, {"pad", pad}, {"click", pad}, {"flag", flag},
        {"plus", plus}, {"doc", doc}, {"2", n2}, {"menu", menu}, {"8", n8}, {"esc", esc}, {"tab", tab},
        {"shift", shift}, {"ctrl", ctrl}, {"comma", comma},
    };
    return m;
}

/* An arrow key is the pad pressed at its edge. A finger lets go of the button first and leaves the pad a moment later: two reports.
 * (After a single one for both TI-OS believes that a finger is still there until the next one has come and gone. For that case: pq.) */
static int arrow_x, arrow_y;
static void touch(int x, int y, bool on) {
    if (on) { arrow_x = x; arrow_y = y; keypad.touchpad_x = x; keypad.touchpad_y = y; keypad.touchpad_contact = true; }
    else releases.push_back({vtime + 20, "lift"});
    keypad.touchpad_down = on;
    keypad.kpc.gpio_int_active |= 0x800;
    keypad_int_check();
}

static bool set_key(const std::string &name, bool state) {
    if (name == "lift" && !state) {
        if (keypad.touchpad_down || !keypad.touchpad_contact || keypad.touchpad_x != arrow_x || keypad.touchpad_y != arrow_y) return true;    /* another finger by now */
        keypad.touchpad_contact = false;
        keypad.kpc.gpio_int_active |= 0x800;
        keypad_int_check();
        return true;
    }
    if (name == "up") { touch(TOUCHPAD_X_MAX / 2, TOUCHPAD_Y_MAX, state); return true; }
    if (name == "down") { touch(TOUCHPAD_X_MAX / 2, 0, state); return true; }
    if (name == "left") { touch(0, TOUCHPAD_Y_MAX / 2, state); return true; }
    if (name == "right") { touch(TOUCHPAD_X_MAX, TOUCHPAD_Y_MAX / 2, state); return true; }
    if (name == "upright") { touch(TOUCHPAD_X_MAX, TOUCHPAD_Y_MAX, state); return true; }
    if (name == "upleft") { touch(0, TOUCHPAD_Y_MAX, state); return true; }
    if (name == "downright") { touch(TOUCHPAD_X_MAX, 0, state); return true; }
    if (name == "downleft") { touch(0, 0, state); return true; }
    auto it = keynames().find(name);
    if (it == keynames().end()) { printf("[unknown key %s]\n", name.c_str()); return false; }
    keypad_set_key(it->second / KEYPAD_COLS, it->second % KEYPAD_COLS, state);
    return true;
}

static void write_shot(const char *path) {
    static uint16_t fb[320 * 240];
    lcd_cx_draw_frame(fb);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fprintf(f, "P6\n320 240\n255\n");
    for (int i = 0; i < 320 * 240; i++) {
        uint16_t c = fb[i];
        unsigned char rgb[3] = {(unsigned char)(((c >> 11) & 31) * 255 / 31), (unsigned char)(((c >> 5) & 63) * 255 / 63),
                                (unsigned char)((c & 31) * 255 / 31)};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    printf("[shot %s at %lld ms]\n", path, vtime);
    fflush(stdout);
}

static void usb_progress(int progress, void *) {
    if (progress < 0 || progress == 100) {
        printf("[usb done %d at %lld ms]\n", progress, vtime);
        fflush(stdout);
        if (usb_busy > 0) usb_busy--;
    }
}

static void ls_cb(struct usblink_file *f, bool is_error, void *) {
    if (is_error) { printf("[ls error]\n"); if (usb_busy > 0) usb_busy--; return; }
    if (!f) { printf("[ls end]\n"); fflush(stdout); if (usb_busy > 0) usb_busy--; return; }
    printf("  %s%s %u\n", f->filename, f->is_dir ? "/" : "", (unsigned)f->size);
}

static void ep0_print(uint8_t ep, const uint8_t *d, size_t n) {
    if (ep == 1) { usblink_cx2_handle_packet(d, n); return; }
    printf("[ep%d data %u]\n", ep, (unsigned)n);
}

static long lines_read;                 /* commands taken so far, for "park" */
static void unpark_all();
static bool read_line(std::string &out) {
    if (!cmd_file) return false;
    if (cmd_stdin) {                    /* blocks: emulated time stands still until the next command */
        char buf[4096];
        fflush(stdout);
        if (!fgets(buf, sizeof buf, cmd_file)) { printf("[quit: end of commands]\n"); fflush(stdout); unpark_all(); _exit(0); }
        out = buf;
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        ++lines_read;
        return true;
    }
    static std::string partial;
    int c;
    while ((c = fgetc(cmd_file)) != EOF) {
        if (c == '\n') { out = partial; partial.clear(); ++lines_read; return true; }
        partial.push_back((char)c);
    }
    clearerr(cmd_file);
    return false;
}

/* the first three words of a line; "double quotes" keep one with spaces together */
static int split_line(const std::string &line, char cmd[32], char a[512], char b[512]) {
    if (line.find('"') == std::string::npos) return sscanf(line.c_str(), "%31s %511s %511s", cmd, a, b);
    char *out[3] = {cmd, a, b};
    const size_t room[3] = {32, 512, 512};
    int n = 0;
    size_t i = 0;
    while (n < 3) {
        while (i < line.size() && isspace((unsigned char)line[i])) ++i;
        if (i >= line.size()) break;
        bool quoted = line[i] == '"';
        if (quoted) ++i;
        size_t k = 0;
        for (; i < line.size() && (quoted ? line[i] != '"' : !isspace((unsigned char)line[i])); ++i)
            if (k + 1 < room[n]) out[n][k++] = line[i];
        out[n++][k] = 0;
        if (quoted && i < line.size()) ++i;
    }
    return n;
}

/* "park": copies of this whole process that stand still, one every so many seconds of emulated time. When something has gone
 * wrong one of them can go on from there, exactly as this one did, with other commands: traces of what led to it. A parked copy
 * waits for a line "OUT EXTRA CMDS" in the pipe PREFIX.MS: files for what it prints, the commands to run at once and those that
 * follow. A copy of the copy does that, so it can be asked again. They end with the program that started fbctl. */
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static int park_every, park_keep = 3;
static long long park_next;
static std::string park_prefix;
static bool went_back;                  /* this is such a copy, running again */
static pid_t harness;
struct Parked { pid_t pid; std::string pipe; };
static std::deque<Parked> parked;
static void run_line(const std::string &line);
static void unpark(size_t keep) {
    while (parked.size() > keep) {
        kill(parked.front().pid, SIGKILL);
        waitpid(parked.front().pid, nullptr, 0);
        unlink(parked.front().pipe.c_str());
        parked.pop_front();
    }
}
static void unpark_all() { if (!went_back) unpark(0); }
static void park() {
    const long long now = fb_now_us() / 1000;           /* (VTIME goes in bigger steps while the calculator sleeps) */
    std::string path = park_prefix + "." + std::to_string(now);
    unlink(path.c_str());
    if (mkfifo(path.c_str(), 0600)) { perror(path.c_str()); return; }
    fflush(stdout);
    pid_t p = fork();
    if (p < 0) { perror("fork"); unlink(path.c_str()); return; }
    if (p) {
        unpark(park_keep - 1);
        parked.push_back({p, path});
        printf("[park %lld line %ld pid %d]\n", now, lines_read, (int)p);
        fflush(stdout);
        return;
    }
    alarm(0);
    signal(SIGCHLD, SIG_IGN);
    parked.clear();
    int null = open("/dev/null", O_RDWR);
    for (int f = 0; f < 3; ++f) dup2(null, f);          /* whoever reads the real one's output must see its end */
    close(null);
    int in = open(path.c_str(), O_RDWR);
    std::string line;
    for (;;) {
        pollfd f = {in, POLLIN, 0};
        if (poll(&f, 1, 1000) <= 0) {
            if (kill(harness, 0)) { unlink(path.c_str()); _exit(0); }
            continue;
        }
        char ch;
        if (read(in, &ch, 1) != 1) continue;
        if (ch != '\n') { line.push_back(ch); continue; }
        char out[600] = "", extra[600] = "", cmds[600] = "";
        sscanf(line.c_str(), "%599s %599s %599s", out, extra, cmds);
        line.clear();
        if (fork()) continue;
        close(in);
        went_back = true;
        park_every = 0;
        signal(SIGCHLD, SIG_DFL);
        int o = open(out, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        dup2(o, 1); dup2(o, 2); close(o);
        std::string l;
        cmd_stdin = false;
        cmd_file = fopen(extra, "r");
        bench_traces_stay = true;
        while (read_line(l)) run_line(l);
        bench_traces_stay = false;
        cmd_file = fopen(cmds, "r");
        alarm(60);
        return;
    }
}

static std::vector<std::pair<long long, std::string>> ats;      /* "at MS COMMAND" */
static void run_commands() {
    for (size_t k = 0; k < releases.size();) {
        if (vtime < releases[k].at) { ++k; continue; }
        std::string key = releases[k].key;
        releases.erase(releases.begin() + k);
        set_key(key, false);                /* (which may add the finger's lift) */
    }
    {   /* a TI link request that never finishes must not block the script */
        static long long busy_since = -1, begun;
        static unsigned packets;
        if (usb_busy == 0) busy_since = -1;
        else if (busy_since < 0) busy_since = begun = vtime;
        else if (packets != usblink_cx2_packets() && vtime - begun < 600000) busy_since = vtime;       /* it moves */
        else if (vtime - busy_since > 30000) {
            printf("[usb stuck: nothing has moved for 30 s in a TI link request]\n");
            usblink_cx2_print_last();
            fflush(stdout);
            usb_busy = 0;
            busy_since = -1;
        }
        packets = usblink_cx2_packets();
    }
    if (park_every && vtime >= park_next && !(cpu_events & EVENT_SLEEP)) { park_next = vtime + park_every; park(); }
    for (size_t k = 0; k < ats.size();) {
        if (fb_now_us() / 1000 < ats[k].first) { ++k; continue; }
        std::string line = ats[k].second;
        ats.erase(ats.begin() + k);
        bench_traces_stay = went_back;
        run_line(line);
        bench_traces_stay = false;
    }
    while (vtime >= wait_until && (meanwhile || (usb_busy == 0 && usbmsc_busy == 0))) {
        std::string line;
        if (!read_line(line)) return;
        run_line(line);
    }
}
static void run_line(const std::string &line) {
        char a[512] = "", b[512] = "", cmd[32] = "";
        int n = split_line(line, cmd, a, b);
        if (n < 1 || cmd[0] == '#') return;
        std::string c = cmd;
        if (!cmd_stdin) printf("> %s\n", line.c_str());
        if (c == "wait") wait_until = vtime + atoi(a);
        else if (c == "at") {            /* at MS COMMAND: when the calculator's clock ("now") stands there; one that takes no time */
            size_t k = line.find(a, line.find(cmd) + strlen(cmd)) + strlen(a);
            while (k < line.size() && line[k] == ' ') ++k;
            if (k < line.size()) ats.push_back({atoll(a), line.substr(k)});
        }
        else if (bench_command(line.c_str())) {}
        else if (c == "key") {
            int ms = n >= 3 ? atoi(b) : 120;
            if (set_key(a, true)) releases.push_back({vtime + ms, a});
            wait_until = vtime + ms + 60;
        }
        else if (c == "glide") {   /* finger resting/moving on the touchpad without clicking: glide X Y */
            int nx = atoi(a), ny = atoi(b);
            if (keypad.touchpad_contact) {        /* relative registers, as Firebird's GUI does (the OS pointer uses them) */
                keypad.touchpad_rel_x += (nx - keypad.touchpad_x) / 4;
                keypad.touchpad_rel_y += (ny - keypad.touchpad_y) / 4;
            } else keypad.touchpad_rel_x = keypad.touchpad_rel_y = 0;
            keypad.touchpad_x = nx; keypad.touchpad_y = ny;
            keypad.touchpad_contact = true; keypad.touchpad_down = false;
            keypad.kpc.gpio_int_active |= 0x800; keypad_int_check();
        }
        else if (c == "press" || c == "unpress") {   /* physically press the pad where the finger is */
            keypad.touchpad_contact = true; keypad.touchpad_down = c == "press";
            keypad.kpc.gpio_int_active |= 0x800; keypad_int_check();
        }
        else if (c == "tpstat") {
            extern unsigned tp_dbg_cap_cmds[16], tp_dbg_cx_reads, tp_dbg_cx_writes, tp_dbg_reg_reads[16];
            extern uint32_t features;
            printf("[tpstat features=%u cx_reads=%u cx_writes=%u cap_cmds:", features, tp_dbg_cx_reads, tp_dbg_cx_writes);
            for (int i = 0; i < 16; i++) if (tp_dbg_cap_cmds[i]) printf(" %x:%u", i, tp_dbg_cap_cmds[i]);
            printf(" regs:");
            for (int i = 0; i < 16; i++) if (tp_dbg_reg_reads[i]) printf(" %x:%u", i, tp_dbg_reg_reads[i]);
            printf(" gpio_en=%x gpio_act=%x int_en=%x int_act=%x]\n", keypad.kpc.gpio_int_enable, keypad.kpc.gpio_int_active,
                   keypad.kpc.int_enable, keypad.kpc.int_active);
            fflush(stdout);
        }
        else if (c == "lift") {
            keypad.touchpad_contact = keypad.touchpad_down = false;
            keypad.kpc.gpio_int_active |= 0x800; keypad_int_check();
        }
        else if (c == "hold") set_key(a, true);
        else if (c == "release") set_key(a, false);
        else if (c == "shot") write_shot(a);
        else if (c == "put") { usb_busy++; usblink_queue_put_file(a, b, usb_progress, nullptr); }
        else if (c == "sendos") { usb_busy++; usblink_queue_send_os(a, usb_progress, nullptr); }
        else if (c == "mkdir") { usb_busy++; usblink_queue_new_dir(a, usb_progress, nullptr); }
        else if (c == "regs") {          /* CPU registers (debugging a program that hangs) */
            printf("[regs");
            for (int r = 0; r < 16; r++) printf(" r%d=%08x", r, arm.reg[r]);
            printf(" cpsr=%08x]\n", arm.cpsr_low28);
        }
        else if (c == "peek") {          /* peek ADDR COUNT: memory words */
            uint32_t addr = (uint32_t)strtoul(a, nullptr, 16);
            int count = n >= 3 ? atoi(b) : 16;
            printf("[peek %08x:", addr);
            for (int k = 0; k < count; k++) {
                uint32_t *w = (uint32_t *)virt_mem_ptr(addr + 4 * k, 4);
                if (w) printf(" %08x", *w); else printf(" --------");
            }
            printf("]\n");
        }
        else if (c == "mmio") {          /* mmio ADDR COUNT: I/O registers without side effects only (VIC, keypad) */
            uint32_t addr = (uint32_t)strtoul(a, nullptr, 16);
            int count = n >= 3 ? atoi(b) : 1;
            printf("[mmio %08x:", addr);
            for (int k = 0; k < count; k++) printf(" %08x", mmio_read_word(addr + 4 * k));
            printf("]\n");
        }
        else if (c == "lcdreg") {        /* lcdreg OFFSET COUNT: LCD controller registers (0xC0000000 + OFFSET) */
            uint32_t off = (uint32_t)strtoul(a, nullptr, 16);
            int count = n >= 3 ? atoi(b) : 8;
            printf("[lcdreg %03x:", off);
            for (int k = 0; k < count; k++) printf(" %08x", lcd_read_word(0xC0000000u + off + 4 * k));
            printf("]\n");
        }
        else if (c == "dump") {          /* dump ADDR LEN FILE: raw memory (hex address and length) to a file */
            char f[512] = "";
            sscanf(line.c_str(), "%*s %*s %*s %511s", f);
            uint32_t addr = (uint32_t)strtoul(a, nullptr, 16), len = (uint32_t)strtoul(b, nullptr, 16);
            FILE *fp = fopen(f, "wb");
            static uint8_t zero[0x400];
            for (uint32_t k = 0; fp && k < len; k += 0x400) {
                uint8_t *p = (uint8_t *)virt_mem_ptr(addr + k, 0x400);
                fwrite(p ? p : zero, 1, 0x400, fp);
            }
            if (fp) fclose(fp);
            printf("[dump %08x+%x -> %s]\n", addr, len, f);
        }
        else if (c == "poke") {          /* poke ADDR VALUE: write a memory word */
            uint32_t *w = (uint32_t *)virt_mem_ptr((uint32_t)strtoul(a, nullptr, 16), 4);
            if (w) *w = (uint32_t)strtoul(b, nullptr, 16);
        }
        else if (c == "lcdset") {        /* lcdset OFFSET VALUE: write an LCD controller register */
            lcd_write_word(0xC0000000u + (uint32_t)strtoul(a, nullptr, 16), (uint32_t)strtoul(b, nullptr, 16));
        }
        else if (c == "prof") { prof_left = atoi(a) / 10; prof_file = n >= 3 ? b : "prof.txt"; }   /* prof MS [FILE] */
        else if (c == "pte") {           /* pte VADDR: how the OS maps an address (hex) */
            uint32_t va = (uint32_t)strtoul(a, nullptr, 16);
            uint32_t *l1 = (uint32_t *)phys_mem_ptr((arm.translation_table_base & ~0x3fffu) + (va >> 20) * 4, 4);
            uint32_t e1 = l1 ? *l1 : 0, e2 = 0;
            if ((e1 & 3) == 1) { uint32_t *l2 = (uint32_t *)phys_mem_ptr((e1 & ~0x3ffu) + ((va >> 12) & 0xff) * 4, 4); e2 = l2 ? *l2 : 0; }
            printf("[pte %08x: ttbr=%08x control=%08x l1=%08x l2=%08x]\n", va, arm.translation_table_base, arm.control, e1, e2);
        }
        else if (c == "msc") usbmsc_command(line.c_str());          /* a computer on nDrive's second interface */
        else if (c == "rtc" && !strcmp(a, "set")) {                 /* rtc set +SECONDS or -SECONDS: somebody sets the calculator's clock */
            rtc.offset -= (uint32_t)strtol(b, nullptr, 10);
            printf("[rtc %u]\n", rtc_time_hook() - rtc.offset);
        }
        else if (c == "rtc") { emulated_seconds(); rtc_runs = strcmp(a, "0") != 0; }
        else if (c == "usbtrace") { usb_cx2_trace = atoi(a); usb_cx2_host_hook = ep0_print; }
        else if (c == "usbregs") {
            printf("[usbregs imr=%x devctrl=%x devaddr=%x phy=%x gimr=%x,%x,%x gisr=%x,%x,%x epin=%x,%x epout=%x,%x epmap=%x fifomap=%x fifocfg=%x dmamr=%x dmasr=%x otgcs=%x otgier=%x otgisr=%x fifo=%d,%d,%d,%d vicmask=%x]\n",
                usb_cx2.imr, usb_cx2.devctrl, usb_cx2.devaddr, usb_cx2.phytest, usb_cx2.gimr[0], usb_cx2.gimr[1], usb_cx2.gimr[2],
                usb_cx2.gisr[0], usb_cx2.gisr[1], usb_cx2.gisr[2], usb_cx2.epin[0], usb_cx2.epin[1], usb_cx2.epout[0], usb_cx2.epout[1],
                usb_cx2.epmap[0], usb_cx2.fifomap, usb_cx2.fifocfg, usb_cx2.dmamr, usb_cx2.dmasr, usb_cx2.otgcs, usb_cx2.otgier,
                usb_cx2.otgisr, usb_cx2.fifo[0].size, usb_cx2.fifo[1].size, usb_cx2.fifo[2].size, usb_cx2.fifo[3].size, intr.mask[0]);
        }
        else if (c == "findw") {        /* findw HEX: aligned words equal to HEX in RAM */
            uint32_t want = (uint32_t)strtoul(a, nullptr, 16);
            printf("[findw %08x:", want);
            int hits = 0;
            for (uint32_t addr = 0x10000000u; addr < 0x14000000u && hits < 64; addr += 4) {
                uint32_t *w = (uint32_t *)virt_mem_ptr(addr, 4);
                if (w && *w == want) { printf(" %08x", addr); hits++; }
            }
            printf("]\n");
        }
        else if (c == "find") {          /* find TEXT: addresses of a string in RAM (0x10000000-0x14000000) */
            std::string pat = line.substr(line.find(' ') + 1);
            printf("[find \"%s\":", pat.c_str());
            int hits = 0;
            for (uint32_t addr = 0x10000000u; addr < 0x14000000u && hits < 8; addr += 0x400) {
                uint8_t *p = (uint8_t *)virt_mem_ptr(addr, 0x400);
                if (!p) continue;
                for (uint32_t k = 0; k < 0x400 && hits < 8; k++) {
                    if (p[k] != (uint8_t)pat[0] || addr + k + pat.size() > 0x14000000u) continue;
                    uint8_t *q = (uint8_t *)virt_mem_ptr(addr + k, pat.size());
                    if (q && !memcmp(q, pat.data(), pat.size())) { printf(" %08x", addr + k); hits++; }
                }
            }
            printf(hits < 8 ? "]\n" : " ...]\n");
        }
        else if (c == "unplug") {        /* the computer's cable comes out: link gone, what it was at has failed, 5 V gone, bus idle */
            usblink_queue_reset();
            bench_cable(CABLE_OUT);
        }
        else if (c == "usboff") usblink_queue_reset();     /* drop the emulated USB link */
        else if (c == "usbon") usblink_connect();    /* connect it again */
        else if (c == "async") { meanwhile = atoi(a) != 0; }
        else if (c == "busy") { printf("[busy %d]\n", usb_busy + usbmsc_busy); }
        else if (c == "get") { usb_busy++; usblink_queue_download(a, b, usb_progress, nullptr); }
        else if (c == "rm") { usb_busy++; usblink_queue_delete(a, false, usb_progress, nullptr); }
        else if (c == "rmdir") { usb_busy++; usblink_queue_delete(a, true, usb_progress, nullptr); }
        else if (c == "ls") { usb_busy++; usblink_queue_dirlist(a, ls_cb, nullptr); }
        else if (c == "snap") { printf("[snapshot %s: %s]\n", a, emu_suspend(a) ? "ok" : "FAILED"); bench_save(a); }
        else if (c == "trace") { fb_trace_pc = strtoul(a, nullptr, 16); }
        else if (c == "now") { printf("[now %lld]\n", fb_now_us()); fflush(stdout); }
        else if (c == "i2clog") { extern bool fb_i2clog; fb_i2clog = atoi(a) != 0; }
        else if (c == "saveflash") { printf("[saveflash %s: %s]\n", a, *a && flash_copy_to(a) ? "ok" : "FAILED (it needs the name of a new file)"); }
        else if (c == "echo") { printf("%s\n", line.c_str() + 5); }
        else if (c == "quiet") quiet_debug = atoi(a) != 0;
        else if (c == "quit") { printf("[quit at %lld ms]\n", vtime); fflush(stdout); unpark_all(); if (went_back) _exit(0); exit(0); }
        else printf("[unknown command %s]\n", cmd);
        fflush(stdout);
}

/* watchdog: if emulated time stops (the emulated CPU stuck in an exception loop, say),
   print the CPU state and exit after 60 real seconds */
#include <signal.h>
#include <unistd.h>
static void stuck(int) {
    printf("[stuck: emulated time stopped at %lld ms; regs", vtime);
    for (int r = 0; r < 16; r++) printf(" r%d=%08x", r, arm.reg[r]);
    printf(" cpsr=%08x]\n", arm.cpsr_low28);
    printf("[fault address %08x status %02x; svc sp=%08x lr=%08x spsr_abt=%08x spsr_und=%08x; usr sp=%08x lr=%08x]\n",
           arm.fault_address, arm.data_fault_status, arm.r13_svc[0], arm.r13_svc[1], arm.spsr_abt, arm.spsr_und,
           arm.r13_usr[0], arm.r13_usr[1]);
    uint32_t sp = arm.r13_svc[0];
    printf("[svc stack %08x:", sp);
    for (int k = 0; k < 64; k++) {
        uint32_t *w = (uint32_t *)virt_mem_ptr(sp + 4 * k, 4);
        if (w) printf(" %08x", *w); else printf(" --------");
    }
    printf("]\n");
    fflush(stdout);
    _exit(3);
}

void gui_do_stuff(bool wait) {
    // called every 10 ms of emulated time from the throttle event
    static bool armed;
    if (!armed) { signal(SIGALRM, stuck); armed = true; }
    alarm(60);
    if (prof_left > 0) {         /* "prof MS": sample the program counter every 10 ms */
        char line[1200];
        int n = snprintf(line, sizeof line, "%08x %08x %02x", arm.reg[15], arm.reg[14], arm.cpsr_low28 & 0x1F);
        /* return addresses for attributing time to callers: words on the stack that point
           into RAM where code is (0x10000000-0x14000000), the first 24 of them */
        uint32_t sp = arm.reg[13];
        int found = 0;
        for (int k = 0; k < 4096 && found < 64; k++) {
            uint32_t *w = (uint32_t *)virt_mem_ptr(sp + 4 * k, 4);
            if (!w) break;
            if (*w >= 0x10000000u && *w < 0x14000000u) {
                n += snprintf(line + n, sizeof line - n, " %08x", *w);
                found++;
            }
        }
        prof_lines.push_back(line);
        if (--prof_left == 0) {
            FILE *f = fopen(prof_file.c_str(), "w");
            for (auto &l : prof_lines) fprintf(f, "%s\n", l.c_str());
            fclose(f);
            printf("[profile: %zu samples in %s]\n", prof_lines.size(), prof_file.c_str());
            fflush(stdout);
            prof_lines.clear();
        }
    }
    if (!wait) return;
    /* asleep, with the processor off, only the clock runs: a day of that takes a second */
    vtime += (cpu_events & EVENT_SLEEP) && releases.empty() && wait_until - vtime > 1000 && !bench_cable_in() ? 1000 : 10;
    rtc_tick();
    run_commands();
}

extern uint32_t bench_current_thread_ptr;
int main(int argc, char *argv[]) {
    bool real = false;
    bench_headless = true;
    const char *boot1 = nullptr, *flash = nullptr, *snapshot = nullptr, *cmds = nullptr;
    const char *create = nullptr, *manuf = nullptr, *boot2 = nullptr, *diags = nullptr, *installer = nullptr;
    for (int i = 1; i < argc; ++i) {
        std::string o = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (o == "--boot1") boot1 = v, ++i;
        else if (o == "--flash") flash = v, ++i;
        else if (o == "--snapshot") snapshot = v, ++i;
        else if (o == "--cmds") cmds = v, ++i;
        else if (o == "--mhz") bench_cpu_hz = (uint32_t)(atof(v) * 1e6), ++i;     /* a slower CPU, see bench.cpp */
        else if (o == "--create-flash") create = v, ++i;
        else if (o == "--manuf") manuf = v, ++i;
        else if (o == "--boot2") boot2 = v, ++i;
        else if (o == "--diags") diags = v, ++i;
        else if (o == "--installer") installer = v, ++i;
        else if (o == "--quiet") quiet_debug = true;
        else if (o == "--nojit") do_translate = false;     /* interpreter only (slower) */
        else if (o == "--real") real = true;
        else if (o == "--synaptics") fb_force_synaptics = true;   /* pre-AK CX II: Synaptics touchpad */
        else if (o == "--display") cx2_lcd_id = (uint32_t)strtoul(v, nullptr, 16) & 0xFFFFFF, ++i;
        else if (o == "--sendlog") fb_sendlog = true;             /* print TI-OS's SendMouse results */
        else if (o == "--park") {                                 /* --park MS,KEEP,PREFIX */
            const char *c1 = strchr(v, ','), *c2 = c1 ? strchr(c1 + 1, ',') : nullptr;
            if (!c2) { fprintf(stderr, "--park MS,KEEP,PREFIX\n"); return 1; }
            park_every = atoi(v); /* the first one at once */ park_keep = atoi(c1 + 1); park_prefix = c2 + 1; harness = getppid(); ++i;
        }
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 1; }
    }
    if (create) {
        const char *pre[4] = {manuf, boot2, diags, installer};
        uint8_t *data = nullptr;
        size_t size = 0;
        if (!flash_create_new(true, pre, 0x1C0, 0, true, &data, &size)) { fprintf(stderr, "flash_create_new failed\n"); return 1; }
        FILE *f = fopen(create, "wb");
        if (!f || fwrite(data, 1, size, f) != size) { perror(create); return 1; }
        fclose(f);
        printf("created %s (%zu bytes)\n", create, size);
        return 0;
    }
    if (!snapshot && (!boot1 || !flash)) { fprintf(stderr, "need --boot1 and --flash (or --snapshot)\n"); return 2; }
    if (cmds) {
        cmd_path = cmds;
        cmd_stdin = !strcmp(cmds, "-");
        cmd_file = cmd_stdin ? stdin : fopen(cmds, "r");
        if (!cmd_file) { perror(cmds); return 3; }
    }
    if (boot1) path_boot1 = boot1;
    if (flash) path_flash = flash;
    if (!emu_start(0, 0, snapshot)) { fprintf(stderr, "emu_start failed\n"); return 1; }
    if (snapshot) bench_load(snapshot);
    if (real) {
        if (!bench_cpu_hz) bench_cpu_hz = 396000000;                             /* whatever the snapshot was made with */
        bench_command("cpu 1");
        bench_command("flash 70 4500 4000 40");
    }
    /* in a snapshot taken with --synaptics TI-OS already runs its Synaptics
     * driver: serve that protocol from the start (a cold boot switches when the
     * OS probes, see cpu.cpp) */
    if (fb_force_synaptics && snapshot) features &= ~1u;
    turbo_mode = true;
    bench_current_thread_ptr = 0x1148f860u;       /* TI-OS 6.4.0.74, CX II-T; "threadptr" for others */
    rtc_time_hook = emulated_seconds;
    bench_clock_due = bench_cpu_hz != 0;
    emu_loop(false);
    return 0;
}
