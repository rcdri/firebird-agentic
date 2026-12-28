/* Declarations for translate.c */

#ifndef _H_TRANSLATE
#define _H_TRANSLATE

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct translation {
    uintptr_t unused;
    void** jump_table;
    uint32_t *start_ptr;
    uint32_t *end_ptr;
#ifdef __x86_64__
    /* where the code was when it was translated: that is part of it. Checked at each entry, so that translations can
     * outlive changes of the address space (TI-OS switches the MMU off and on for every page of its flash chip). */
    uint32_t start_va;
    uint32_t pad[7];
#endif
} __attribute__((packed));
extern struct translation translation_table[] __asm__("translation_table");
#ifdef __x86_64__
#define INSN_BUFFER_SIZE 0x2000000       /* room for "insns", so that jtbl_buffer is full first with it too */
#else
#define INSN_BUFFER_SIZE 0x1000000
#endif

bool translate_init();
void translate_deinit();
void translate(uint32_t start_pc, uint32_t *insnp);
void flush_translations();
#if defined(__x86_64__) && !defined(NO_TRANSLATION)
void translate_again(void);
#else
#define translate_again flush_translations
#endif
/* Is what is translated at INSNP good for this address? */
bool translation_fits(uint32_t pc, const uint32_t *insnp);
void invalidate_translation(int index);
void translate_fix_pc();
uint32_t translate_where(void);

#ifdef __cplusplus
}
#endif

#endif
