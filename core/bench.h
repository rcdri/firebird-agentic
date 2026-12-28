/* bench.h: test-bench additions to Firebird for the TI-Nspire CX II (see bench.cpp) */
#ifndef BENCH_H
#define BENCH_H
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* the top USB port in bench mode ("plug ..."): off = Firebird's own model only */
extern bool bench_port;
bool bench_usb_read(uint32_t off, uint32_t *v);
bool bench_usb_write(uint32_t off, uint32_t v);
bool bench_pmu_read(uint32_t off, uint32_t *v);
bool bench_pmu_write(uint32_t off, uint32_t v);
void bench_gpio_changed(void);
uint32_t bench_adc_read(uint32_t off);
bool bench_port_power(void);        /* 5 V at the port, from a cable or its own */

/* The cable in the port: see "cable" in bench.cpp */
enum { CABLE_OUT, CABLE_POWER, CABLE_SILENT, CABLE_LINK, CABLE_OTHER };
void bench_cable(int kind);         /* put this in, or CABLE_OUT */
void bench_cable_tick(void);        /* every 10 ms */
bool bench_cable_in(void);
void bench_cable_refused(int request, int value);           /* the calculator answers the computer's request with STALL */
uint32_t bench_cable_csr(uint32_t written);                 /* the OTG register without "plug": hardware's bits and TI-OS's own */

/* The clock's alarm, what wakes the calculator from its sleep, the battery: see "sleep" in bench.cpp */
bool bench_rtc_read(uint32_t off, uint32_t *v);
bool bench_rtc_write(uint32_t off, uint32_t v);
void bench_rtc_tick(uint32_t now);  /* the clock's time, many times a second */
enum { WAKE_ALARM = 1 << 17, WAKE_ON = 1 << 18, WAKE_CABLE = 1u << 31 };     /* 90140000 and 90140004 */
extern uint32_t bench_wake_mask, bench_wake_reason;
void bench_falls_asleep(void);
bool bench_wake(uint32_t why);      /* it is asleep and lets itself be woken by that: it does */
struct emu_snapshot;
bool bench_sleep_suspend(struct emu_snapshot *snapshot);    /* at the end of a snapshot; older ones end before it */
bool bench_sleep_resume(const struct emu_snapshot *snapshot);
void bench_tick_32k(void);          /* 32768 times an emulated second */

/* emulated CPU speed in Hz (0: Firebird's 396 MHz, one instruction a cycle) */
extern uint32_t bench_cpu_hz;
extern bool bench_clock_due;        /* the main loop is to call that */
void bench_apply_cpu_hz(void);

/* touchpad I2C timing: ns a byte takes on the bus (0: instant, Firebird's own) */
extern uint32_t bench_i2c_byte_ns;
uint64_t bench_now_ns(void);        /* emulated time */

/* what the CX II's flash chip takes, in ns: read a page, write a page, erase a block, a byte on the 4-bit bus */
extern unsigned bench_flash_ns[4];
extern unsigned bench_flash_did[3];                       /* pages read, pages written, blocks erased since the last "flash" */

/* CPU exceptions, resets, breakpoints */
void bench_exception(int type, uint32_t addr, uint32_t status);
void bench_reset(const char *why);
extern bool bench_headless;
extern bool bench_traces_stay;
extern bool bench_insns_on;                       /* "insns": the last instructions are kept, for the way into a crash */
void bench_insn(uint32_t pc, uint32_t insn);      /* called in front of each of them then */
bool bench_debugger(int reason, uint32_t addr);   /* true: handled, do not stop */
bool bench_command(const char *line);             /* fbctl commands of the bench; true if known */

/* What the real caches would make of it (Firebird has none): see "caches" in
 * bench.cpp. op: which lines, of the data cache unless BC_CODE. */
enum { BC_CLEAN = 1, BC_DROP = 2, BC_CODE = 4, BC_ALL = 8 };
void bench_cache_op(int op, uint32_t addr);
bool bench_mem_access(uint32_t pa, bool write);   /* a flagged word: true if the flag was only for this */
void bench_dma(uint32_t pa, uint32_t n, bool write);      /* the USB controller reads or writes memory */
extern unsigned bench_code_changed;               /* words of code changed and not run since */
void bench_code_written(uint32_t pa);
void bench_code_runs(uint32_t pa);

/* writes to and reads from I/O addresses, printed when they match (iotrace) */
extern uint32_t bench_io_base, bench_io_mask;
void bench_io(bool write, uint32_t addr, uint32_t v);
#ifdef __cplusplus
}
#endif
void bench_save(const char *snapshot);       /* the bench's own state, in SNAPSHOT.bench */
void bench_load(const char *snapshot);
#endif
