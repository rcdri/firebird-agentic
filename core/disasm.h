#ifndef _H_DISASM
#define _H_DISASM

#ifdef __cplusplus
extern "C" {
#endif

extern const char reg_name[16][4];

extern char *disasm_to;          /* if set: the next line goes there (300 bytes) instead of to the debugger */
uint32_t disasm_arm_insn(uint32_t pc);
uint32_t disasm_arm_insn2(uint32_t pc, uint32_t *pc_ptr);
uint32_t disasm_thumb_insn(uint32_t pc);

#ifdef __cplusplus
}
#endif

#endif
