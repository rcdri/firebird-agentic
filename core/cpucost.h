/* cpucost.h: how long the CX II's processor takes, see cpucost.c */
#ifndef CPUCOST_H
#define CPUCOST_H
#include <stdint.h>
#include <stdbool.h>
#include "emu.h"
#ifdef __cplusplus
extern "C" {
#endif

/* on: count like an ARM926EJ-S with its caches; off: Firebird's way, an instruction is a cycle */
extern uint8_t cc_on __asm__("cc_on");

struct translation;
void cc_enter(const uint32_t *insnp, const struct translation *t) __asm__("cc_enter");  /* translated code is entered */
void cc_run(uint32_t pc, uint32_t bytes, uint32_t cycles);      /* these instructions are about to run */
void cc_data(uint32_t va, uint32_t write) __asm__("cc_data");   /* not in the line used last in its set */
unsigned cc_insn(uint32_t insn);                                /* cycles of an ARM instruction with everything at hand */
unsigned cc_wait(uint32_t insn, uint32_t next);                 /* and what the next one waits for its result */

/* the line (address / 32) used last in each set of the data cache, and whether it was written to: looked at by asmcode */
extern uint32_t cc_dmru[] __asm__("cc_dmru"), cc_dmask __asm__("cc_dmask");
extern uint8_t cc_dmru_dirty[] __asm__("cc_dmru_dirty");
static inline void cc_touch(uint32_t va, uint32_t write)
{
    if (!cc_on) return;
    uint32_t s = va >> 5 & cc_dmask;
    if (cc_dmru[s] != va >> 5) cc_data(va, write);
    else if (write) cc_dmru_dirty[s] = 1;
}

/* time that passes without instructions, for the counts: asleep until an interrupt, or a poll of a timer or the
 * display that Firebird cuts short */
extern uint64_t cc_idle, cc_polls;

/* A program waits by reading the same register again and again. Nothing can change before the next event (a tick of
 * 32768 Hz at the latest), so there is no need to run those thousands of rounds: */
void cc_polled(uint32_t addr, uint32_t value);      /* a timer was read: after some equal answers in a row on to the next event */
void cc_wait_ns(uint64_t ns);                       /* known to take this long: on to its end, or the next event */

void cc_cache_op(int op, uint32_t va);      /* BC_... of bench.h */
void cc_dma(uint8_t *dst, const uint8_t *ram, uint32_t src, uint32_t len);  /* a picture is copied to the display */
void cc_map_changed(void);                  /* the page tables may have changed */
bool cc_command(const char *line);          /* fbctl's "cpu" */
bool cc_suspend(emu_snapshot *snapshot);
bool cc_resume(const emu_snapshot *snapshot);
#ifdef __cplusplus
}
#endif
#endif
