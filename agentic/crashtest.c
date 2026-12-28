/* crashtest: a mistake first, its crash later: a write past the end of an array changes the pointer behind it */
#include <os.h>
#include <libndls.h>
static struct { int list[8]; volatile int *next; } s;
static __attribute__((noinline)) void fill(int n) { for (int i = 0; i < n; ++i) s.list[i] = 0x70000000 + i * 16; }
static __attribute__((noinline)) int use(void) { return *s.next; }
int main(void)
{
    volatile int here = 1, sum = 0;
    s.next = &here;
    fill(9);                                   /* one too many */
    for (int i = 0; i < 2000; ++i) sum += i;
    return use() + sum;
}
