/* cachetest: code that is changed and run again, first with the caches looked after, then without.
 * On the emulator with the cache check, "cache stat" goes from 0 to 1 report. */
#include <os.h>
#include <libndls.h>
#include <stdint.h>
static uint32_t code[16] __attribute__((aligned(32)));
static void sync_code(const void *p)
{
    uint32_t a = (uint32_t)(uintptr_t)p, zero = 0;
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" ::"r"(a) : "memory");
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 4" ::"r"(zero) : "memory");
    __asm__ volatile("mcr p15, 0, %0, c7, c5, 1" ::"r"(a) : "memory");
}
static void put(int n) { code[0] = 0xe3a00000u | (uint32_t)n; code[1] = 0xe12fff1eu; }      /* mov r0, #n; bx lr */
int main(void)
{
    int (*f)(void) = (int (*)(void))(void *)code;
    int a = 0;
    for (int i = 0; i < 20; ++i) { put(i); sync_code(code); a += f(); a += f(); a += f(); }
    bool good = a == 190 * 3;
    show_msgbox("cachetest", good ? "With cache maintenance: right. Now without." : "Wrong answer");
    put(77);
    int b = f();
    show_msgbox("cachetest", b == 77 ? "Ran the new code (luck, or an emulator)" : "Ran the old code: that is the real thing");
    return 0;
}
