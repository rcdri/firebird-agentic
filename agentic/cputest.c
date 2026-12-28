/* cputest: does the emulator's translated code compute what its interpreter does? The first run of a piece of code is
 * interpreted, the later ones are translated: registers, flags and memory have to be the same after each. The hash
 * over everything must also be the same with "fbctl --nojit". Built with blocks.S from "cputest_gen.py 900 11" and
 * target_compile_options(cputest PRIVATE $<$<COMPILE_LANGUAGE:C>:-O2> -marm). selftest.py runs it. */
#include <os.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
extern void (*const blocks[])(uint32_t *);
extern const uint32_t nblocks;
static uint32_t buf[2048] __attribute__((aligned(32))), first[2048], fill[2048], io[32], out0[16];
char result[160] = "cputest: running";
static uint32_t rs = 12345;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static uint32_t value(void)
{
    static const uint32_t odd[] = {0, 1, 0x7fffffff, 0x80000000, 0xffffffff, 0x8000, 0x7fff, 0xffff8000, 0x80008000, 0x7fff7fff, 0x10000};
    return rnd() & 1 ? rnd() : rnd() & 2 ? odd[rnd() % 11] : rnd() & 0xffff;
}
int main(void)
{
    uint32_t hash = 2166136261u, bad = 0, at = 0, runs = 0;
    for (int i = 0; i < 2048; ++i) fill[i] = value();
    for (uint32_t n = 0; n < nblocks; ++n)
        for (int set = 0; set < 2; ++set) {
            uint32_t in[14];
            for (int i = 0; i < 10; ++i) in[i] = value();
            in[10] = (uint32_t)(uintptr_t)(buf + 700); in[11] = (uint32_t)(uintptr_t)(buf + 1400); in[12] = 16 * (rnd() % 4); in[13] = value() & 0xf8000000u;
            for (int run = 0; run < 4; ++run, ++runs) {
                memcpy(buf, fill, sizeof buf); memcpy(io, in, sizeof in);
                blocks[n](io);
                io[16 + 13] &= 0xf8000000u;
                if (!run) {
                    memcpy(out0, io + 16, 56); memcpy(first, buf, sizeof buf);
                    for (int i = 0; i < 14; ++i) hash = (hash ^ (i == 10 || i == 11 ? out0[i] - (uint32_t)(uintptr_t)buf : out0[i])) * 16777619u;
                    for (int i = 0; i < 2048; ++i) hash = (hash ^ buf[i]) * 16777619u;
                } else if (memcmp(out0, io + 16, 56) || memcmp(first, buf, sizeof buf)) { if (!bad++) at = n; break; }
            }
        }
    snprintf(result, sizeof result, "cputest: done, %lu runs of %lu blocks, %lu differ, the first is b%lu, hash %08lx", (unsigned long)runs, (unsigned long)nblocks, (unsigned long)bad, (unsigned long)at, (unsigned long)hash);
    show_msgbox("cputest", result);
    return 0;
}
