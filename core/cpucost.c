/* cpucost.c: how long the CX II's processor takes for what it does.
 *
 * Firebird counts every instruction as one cycle, an LDM of ten registers too, and has no caches.
 * The real one is an ARM926EJ-S: five pipeline stages, an instruction and a data cache (4 ways,
 * lines of 32 bytes, filled on reads only, written back later), a write buffer, and one bus to the
 * memory for all of it. Loops that fit into the caches run almost as fast as Firebird thinks; code
 * that runs once, or data that is all over the place, takes many times as long.
 *
 * Only time is modelled here, the data always come from Firebird's memory, with one exception: the
 * picture that a DMA copies to the display. (What the caches do to other data is checked in
 * bench.cpp.) The times of the bus were fitted to the log of a real CX II-T
 * that starts: 97 times it took 518 or 519 ticks to load TI-OS 6.4.0.74, here it is 514, and the
 * stretch in which TI-OS sets up its screens takes 139 to 144 ticks there and 143 here. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "emu.h"
#include "cpu.h"
#include "mem.h"
#include "mmu.h"
#include "schedule.h"
#include "translate.h"
#include "bench.h"
#include "cpucost.h"

#define NONE 0xFFFFFFFFu
#define SETS 256
#define WAYS 4

uint8_t cc_on;
uint32_t cc_dmru[SETS], cc_dmask = 63;
uint8_t cc_dmru_dirty[SETS];

/* what the bus takes, in processor cycles */
static struct { uint32_t fill, single, write, writeback, sram, io, depth; } T = {85, 50, 6, 24, 20, 30, 4};

static struct {
    uint32_t itag[SETS][WAYS], dtag[SETS][WAYS], imru[SETS];
    uint8_t ddirty[SETS][WAYS], dway[SETS];
    uint32_t imask, rnd, bus_free, next;
} C = {.imask = 127, .rnd = 1};
uint64_t cc_idle, cc_polls;
static struct { uint64_t insns, cycles, ifill, dfill, back, reads, writes, stall; } N;

static void all_empty(bool code, bool data)
{
    if (code) { memset(C.itag, 0xFF, sizeof C.itag); memset(C.imru, 0xFF, sizeof C.imru); }
    if (data) { memset(C.dtag, 0xFF, sizeof C.dtag); memset(cc_dmru, 0xFF, sizeof cc_dmru); memset(C.ddirty, 0, sizeof C.ddirty); memset(cc_dmru_dirty, 0, sizeof cc_dmru_dirty); }
}

/* ---------------------------------------------------------------- the bus */
static uint32_t now(void) { return sched.next_cputick + (uint32_t)cycle_count_delta; }
static void stall(uint32_t c) { cycle_count_delta += (int)c; N.stall += c; }
/* the processor waits until the bus is free and then for its own transfer */
static void bus_read(uint32_t len)
{
    uint32_t t = now(), busy = C.bus_free - t;
    if (busy > 100000) busy = 0;                    /* long ago (or another second has begun) */
    stall(busy + len);
    C.bus_free = t + busy + len;
}
/* a write goes on behind its back, until too many are waiting */
static void bus_write(uint32_t len)
{
    uint32_t t = now(), busy = C.bus_free - t;
    if (busy > 100000) busy = 0;
    busy += len;
    if (busy > T.depth * T.write + T.writeback) { stall(busy - T.depth * T.write - T.writeback); }
    C.bus_free = t + busy;
}

/* ---------------------------------------------------------------- what kind of memory */
enum { A_CACHED = 1, A_SRAM = 2, A_IO = 4, A_KNOWN = 0x80 };
static uint8_t attr[1 << 20];           /* by 4 KB page of the virtual address */
static uint32_t attr_used[4096], attr_n;
void cc_map_changed(void)
{
    if (attr_n > 4096) memset(attr, 0, sizeof attr);
    else for (uint32_t i = 0; i < attr_n; ++i) attr[attr_used[i]] = 0;
    attr_n = 0;
}
static uint8_t kind(uint32_t va)
{
    uint32_t p = va >> 12;
    if (attr[p]) return attr[p];
    uint32_t pa = va;
    uint8_t a = A_KNOWN;
    if (arm.control & 1) {
        const uint32_t *l1 = (const uint32_t *)phys_mem_ptr(arm.translation_table_base, 0x4000);
        uint32_t e = l1 ? l1[va >> 20] : 0;
        if ((e & 3) == 1 || (e & 3) == 3) {
            const uint32_t *l2 = (const uint32_t *)phys_mem_ptr((e & 3) == 1 ? e & 0xFFFFFC00u : e & 0xFFFFF000u, (e & 3) == 1 ? 0x400 : 0x1000);
            e = l2 ? l2[(e & 3) == 1 ? va >> 12 & 0xFF : va >> 10 & 0x3FF] : 0;
        }
        if ((e & 3) && (e & 8)) a |= A_CACHED;
        pa = mmu_translate(va, false, NULL, NULL);
    }
    if (pa >> 24 == 0xA4 || pa >> 24 == 0x00) a |= A_SRAM;
    else if (pa < 0x10000000u || pa >= 0x20000000u) a |= A_IO;
    if (attr_n < 4096) attr_used[attr_n] = p;
    ++attr_n;
    return attr[p] = a;
}
static uint32_t line_time(uint8_t k) { return k & A_SRAM ? T.sram : T.fill; }

/* ---------------------------------------------------------------- a picture on its way to the display
 * The DMA reads the memory, not the cache: of a line that was changed in the cache it gets what was there before. P.mem
 * is what the memory has of the picture copied last. A line gets into the cache only when it is read, and from then on
 * the memory keeps what it has until the line is cleaned or has to make room. */
static struct { uint32_t lo, hi; uint8_t *mem; } P;
static struct { uint64_t copies, with, pieces; } S;
static void pic_same(uint32_t line)
{
    uint32_t a = line << 5;
    if (a >= P.lo && a < P.hi) memcpy(P.mem + (a - P.lo), phys_mem_ptr(a, 32), 32);
}
void cc_dma(uint8_t *dst, const uint8_t *ram, uint32_t src, uint32_t len)
{
    memcpy(dst, ram, len);
    uint32_t lo = src & ~31u, hi = (src + len + 31) & ~31u;
    if (!cc_on || !phys_mem_ptr(lo, hi - lo)) return;
    if (lo != P.lo || hi != P.hi) {
        free(P.mem);
        P.mem = malloc(hi - lo);
        P.lo = P.mem ? lo : 0; P.hi = P.mem ? hi : 0;
        if (P.mem) memcpy(P.mem, phys_mem_ptr(lo, hi - lo), hi - lo);
        return;
    }
    unsigned old = 0;
    ++S.copies;
    for (uint32_t s = 0; s <= cc_dmask; ++s)
        for (unsigned w = 0; w < WAYS; ++w) {
            uint32_t line = C.dtag[s][w], a = line << 5;
            if (line == NONE || a < lo || a >= hi || !(C.ddirty[s][w] || (cc_dmru[s] == line && cc_dmru_dirty[s]))) continue;
            uint32_t from = a < src ? src : a, to = a + 32 > src + len ? src + len : a + 32;
            if (!memcmp(dst + (from - src), P.mem + (from - lo), to - from)) continue;
            memcpy(dst + (from - src), P.mem + (from - lo), to - from);
            ++old;
        }
    S.with += old != 0;
    S.pieces += old;
}

/* ---------------------------------------------------------------- data */
void cc_data(uint32_t va, uint32_t write)
{
    uint32_t line = va >> 5, s = line & cc_dmask;
    for (unsigned w = 0; w < WAYS; ++w)
        if (C.dtag[s][w] == line) {
            C.ddirty[s][C.dway[s]] |= cc_dmru_dirty[s];
            C.dway[s] = (uint8_t)w;
            cc_dmru[s] = line;
            cc_dmru_dirty[s] = C.ddirty[s][w] | (write != 0);
            return;
        }
    uint8_t k = kind(va);
    if (write) {                                    /* a write does not bring its line into the cache */
        ++N.writes;
        bus_write(k & A_IO ? T.io : k & A_SRAM ? T.sram / 4 : T.write);
        return;
    }
    if (!(k & A_CACHED) || !(arm.control & 4)) {
        ++N.reads;
        bus_read(k & A_IO ? T.io : k & A_SRAM ? T.sram / 2 : T.single);
        return;
    }
    C.ddirty[s][C.dway[s]] |= cc_dmru_dirty[s];
    unsigned w = 0;
    while (w < WAYS && C.dtag[s][w] != NONE) ++w;
    if (w == WAYS) { C.rnd = C.rnd * 1103515245u + 12345u; w = C.rnd >> 16 & 3; }
    ++N.dfill;
    bus_read(line_time(k));
    if (C.dtag[s][w] != NONE && C.ddirty[s][w]) { ++N.back; bus_write(T.writeback); }
    C.dtag[s][w] = line;
    C.ddirty[s][w] = 0;
    C.dway[s] = (uint8_t)w;
    pic_same(line);
    cc_dmru[s] = line;
    cc_dmru_dirty[s] = 0;
}

/* ---------------------------------------------------------------- code */
static void fetch(uint32_t line)
{
    uint32_t s = line & C.imask;
    for (unsigned w = 0; w < WAYS; ++w) if (C.itag[s][w] == line) { C.imru[s] = line; return; }
    uint8_t k = kind(line << 5);
    ++N.ifill;
    if (!(arm.control & 0x1000) || ((arm.control & 1) && !(k & A_CACHED))) {        /* no cache for this: word by word */
        bus_read(8 * (k & A_SRAM ? T.sram / 4 : T.single / 2));
        return;
    }
    bus_read(line_time(k));
    unsigned w = 0;
    while (w < WAYS && C.itag[s][w] != NONE) ++w;
    if (w == WAYS) { C.rnd = C.rnd * 1103515245u + 12345u; w = C.rnd >> 16 & 3; }
    C.itag[s][w] = C.imru[s] = line;
}

void cc_run(uint32_t pc, uint32_t bytes, uint32_t cycles)
{
    if (pc != C.next) cycles += 2;                  /* a branch was taken: the pipeline fills again */
    C.next = pc + bytes;
    cycle_count_delta += (int)cycles;
    N.cycles += cycles;
    for (uint32_t l = pc >> 5, e = (pc + bytes - 1) >> 5; l <= e; ++l) if (C.imru[l & C.imask] != l) fetch(l);
}

void cc_enter(const uint32_t *insnp, const struct translation *t)
{
    uint32_t n = (uint32_t)(t->end_ptr - insnp);
    N.insns += n;
    cc_run(arm.reg[15], 4 * n, ((const uint16_t *)t->unused)[insnp - t->start_ptr]);
}

/* ---------------------------------------------------------------- instructions
 * ARM9EJ-S Technical Reference Manual, "Instruction cycle timings". What a taken branch adds
 * comes in cc_run. */
unsigned cc_insn(uint32_t i)
{
    switch (i >> 25 & 7) {
    case 0:
        if ((i & 0x90) == 0x90) {
            if (!(i & 0x60)) {
                if (i & 1u << 24) return 2;                             /* SWP */
                return (i & 1u << 23 ? 3 : 2) + (i & 1u << 20 ? 2 : 0);   /* long and plain multiplications, setting flags */
            }
            return !(i & 1u << 20) && (i & 0x40) ? 2 : 1;               /* LDRD, STRD; half words */
        }
        if ((i & 0x01900000u) == 0x01000000u) {
            if (!(i & 0xF0)) return !(i & 1u << 21) ? 2 : i & 1u << 16 ? 3 : 1;   /* MRS, MSR */
            return (i & 0x00600090u) == 0x00400080u ? 2 : 1;            /* SMLALxy; BX, CLZ, QADD, SMULxy */
        }
        return i & 0x10 ? 2 : 1;                                        /* shifted by a register */
    case 2: case 3: return (i & 1u << 20) && (i >> 12 & 15) == 15 ? 3 : 1;    /* LDR PC */
    case 4: {
        unsigned n = (unsigned)__builtin_popcount(i & 0xFFFF);
        return (n < 2 ? 2 : n) + ((i & 1u << 20) && (i & 0x8000) ? 2 : 0);
    }
    case 6: return 2;
    case 7: return i & 1u << 24 ? 1 : 3;                                  /* SWI; MCR, MRC */
    }
    return 1;
}

static bool reads(uint32_t i, unsigned r)
{
    unsigned rn = i >> 16 & 15, rd = i >> 12 & 15, rs = i >> 8 & 15, rm = i & 15;
    bool load = i & 1u << 20;
    switch (i >> 25 & 7) {
    case 0:
        if ((i & 0x90) == 0x90) {
            if (!(i & 0x60)) return i & 1u << 24 ? r == rn || r == rm : r == rm || r == rs || ((i & 1u << 21) && r == rd);
            return r == rn || (!(i & 1u << 22) && r == rm) || (!load && !(i & 0x40) && r == rd);
        }
        return r == rm || ((i & 0x10) && r == rs) || ((i >> 21 & 13) != 13 && r == rn);
    case 1: return (i >> 21 & 13) != 13 && r == rn;
    case 2: return r == rn || (!load && r == rd);
    case 3: return r == rn || r == rm || (!load && r == rd);
    case 4: return r == rn || (!load && (i >> r & 1));
    case 7: return !(i & 1u << 24) && !load && r == rd;
    }
    return false;
}
unsigned cc_wait(uint32_t i, uint32_t next)
{
    unsigned rd = i >> 12 & 15;
    switch (i >> 25 & 7) {
    case 0:
        if ((i & 0x90) != 0x90) return 0;
        if (!(i & 0x60)) return !(i & 1u << 24) && reads(next, i >> 16 & 15);
        return (i & 1u << 20) && reads(next, rd) ? 2 : 0;
    case 2: case 3: return !(i & 1u << 20) || !reads(next, rd) ? 0 : i & 1u << 22 ? 2 : 1;
    case 4: return (i & 1u << 20) && (i & 0x7FFF) && !(i & 0x8000) && reads(next, 31u - (unsigned)__builtin_clz(i & 0xFFFF));
    }
    return 0;
}

/* ---------------------------------------------------------------- waiting */
static void pass(uint64_t cycles)
{
    int64_t room = -(int64_t)cycle_count_delta;
    if (room <= 0) return;
    if (cycles > (uint64_t)room) cycles = (uint64_t)room;
    cycle_count_delta += (int)cycles;
    cc_polls += cycles;
}
void cc_wait_ns(uint64_t ns) { pass(ns * (sched.clock_rates[CLOCK_CPU] / 1000000u) / 1000u); }
void cc_polled(uint32_t addr, uint32_t value)
{
    static struct { uint32_t addr, value; } seen[8];
    static uint32_t last, equal;
    uint32_t now = sched.next_cputick + (uint32_t)cycle_count_delta, k = 0;
    while (k < 7 && seen[k].addr && seen[k].addr != addr) ++k;
    if (seen[k].addr != addr || seen[k].value != value || now - last > 600) equal = 0;
    else ++equal;
    seen[k].addr = addr;
    seen[k].value = value;
    last = now;
    if (equal >= 12) pass(~0ull);
}

/* ---------------------------------------------------------------- cache maintenance */
void cc_cache_op(int op, uint32_t va)
{
    if (!cc_on) return;
    if (op & BC_ALL) {
        if (op & BC_CLEAN) {                        /* the loop of "test, clean and invalidate": each written line goes to the memory */
            unsigned dirty = 0;
            for (uint32_t s = 0; s <= cc_dmask; ++s) {
                C.ddirty[s][C.dway[s]] |= cc_dmru_dirty[s];
                for (unsigned w = 0; w < WAYS; ++w) if (C.dtag[s][w] != NONE && C.ddirty[s][w]) { ++dirty; C.ddirty[s][w] = 0; pic_same(C.dtag[s][w]); }
                cc_dmru_dirty[s] = 0;
            }
            N.back += dirty;
            stall(dirty * (T.writeback + 6));
        }
        all_empty(op & BC_CODE, op & BC_DROP);
        return;
    }
    uint32_t line = va >> 5;
    if (op & BC_CODE) {
        uint32_t s = line & C.imask;
        for (unsigned w = 0; w < WAYS; ++w) if (C.itag[s][w] == line) C.itag[s][w] = NONE;
        if (C.imru[s] == line) C.imru[s] = NONE;
        return;
    }
    uint32_t s = line & cc_dmask;
    for (unsigned w = 0; w < WAYS; ++w)
        if (C.dtag[s][w] == line) {
            if (C.dway[s] == w) { C.ddirty[s][w] |= cc_dmru_dirty[s]; cc_dmru_dirty[s] = 0; }
            if ((op & BC_CLEAN) && C.ddirty[s][w]) { ++N.back; bus_write(T.writeback); pic_same(line); }
            C.ddirty[s][w] = 0;
            if (op & BC_DROP) { C.dtag[s][w] = NONE; if (cc_dmru[s] == line) cc_dmru[s] = NONE; }
        }
}

/* ---------------------------------------------------------------- command and snapshots */
bool cc_command(const char *line)
{
    char c[16] = "";
    unsigned v[9];
    if (sscanf(line, "%15s", c) != 1 || strcmp(c, "cpu")) return false;
    int n = sscanf(line, "%*s %u %u %u %u %u %u %u %u %u", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7, v + 8);
    if (n >= 1) {
        cc_on = v[0] != 0;
        if (n >= 3) { C.imask = v[1] * 8 - 1; cc_dmask = v[2] * 8 - 1; }        /* KB: 4 ways of 32 bytes */
        if (n >= 4) T.fill = v[3];
        if (n >= 5) T.single = v[4];
        if (n >= 6) T.write = v[5];
        if (n >= 7) T.writeback = v[6];
        if (n >= 8) T.sram = v[7];
        if (n >= 9) T.io = v[8];
        all_empty(true, true);
        flush_translations();
    }
    printf("[cpu %s, caches %u + %u KB, fill %u, single %u, write %u, back %u, sram %u, io %u; since last: insns %llu cycles %llu ifill %llu dfill %llu back %llu reads %llu writes %llu stall %llu idle %llu polls %llu; pictures to the display %llu, %llu of them with %llu old pieces of 32 bytes]\n",
           cc_on ? "real" : "simple", (C.imask + 1) / 8, (cc_dmask + 1) / 8, T.fill, T.single, T.write, T.writeback, T.sram, T.io,
           (unsigned long long)N.insns, (unsigned long long)N.cycles, (unsigned long long)N.ifill, (unsigned long long)N.dfill,
           (unsigned long long)N.back, (unsigned long long)N.reads, (unsigned long long)N.writes, (unsigned long long)N.stall,
           (unsigned long long)cc_idle, (unsigned long long)cc_polls, (unsigned long long)S.copies, (unsigned long long)S.with, (unsigned long long)S.pieces);
    memset(&N, 0, sizeof N);
    memset(&S, 0, sizeof S);
    cc_idle = cc_polls = 0;
    return true;
}

/* on: 1, and 2 when what the memory has of the picture follows (snapshots before that have only 1) */
struct cc_snapshot { uint32_t size, on, dmask; uint8_t t[sizeof T], c[sizeof C]; uint32_t dmru[SETS]; uint8_t dirty[SETS]; };
bool cc_suspend(emu_snapshot *snapshot)
{
    struct cc_snapshot *s = calloc(1, sizeof *s);
    if (!s) return false;
    s->size = sizeof *s; s->on = (cc_on ? 1 : 0) | (P.mem ? 2 : 0); s->dmask = cc_dmask;
    memcpy(s->t, &T, sizeof T); memcpy(s->c, &C, sizeof C); memcpy(s->dmru, cc_dmru, sizeof cc_dmru); memcpy(s->dirty, cc_dmru_dirty, sizeof cc_dmru_dirty);
    bool ok = snapshot_write(snapshot, s, sizeof *s) && (!P.mem || (snapshot_write(snapshot, &P, 8) && snapshot_write(snapshot, P.mem, P.hi - P.lo)));
    free(s);
    return ok;
}
bool cc_resume(const emu_snapshot *snapshot)
{
    struct cc_snapshot *s = calloc(1, sizeof *s);
    if (!s) return false;
    memset(attr, 0, sizeof attr);
    attr_n = 0;
    all_empty(true, true);
    free(P.mem);
    memset(&P, 0, sizeof P);
    int n = gzread((gzFile)snapshot->stream_handle, s, sizeof *s);
    bool ok = n == 0 || (n == (int)sizeof *s && s->size == sizeof *s);
    if (n && ok) {
        cc_on = s->on & 1; cc_dmask = s->dmask;
        memcpy(&T, s->t, sizeof T); memcpy(&C, s->c, sizeof C); memcpy(cc_dmru, s->dmru, sizeof cc_dmru); memcpy(cc_dmru_dirty, s->dirty, sizeof cc_dmru_dirty);
    }
    uint32_t r[2];
    if (n && ok && (s->on & 2)) {
        ok = snapshot_read(snapshot, r, 8) && r[1] > r[0] && r[1] - r[0] <= 1u << 20 && (P.mem = malloc(r[1] - r[0]));
        if (ok) { P.lo = r[0]; P.hi = r[1]; ok = snapshot_read(snapshot, P.mem, r[1] - r[0]); }
    }
    free(s);
    return ok;
}
