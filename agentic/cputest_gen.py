#!/usr/bin/env python3
"""cputest_gen.py N SEED > blocks.S: N blocks of random ARM instructions for cputest.c. r10 and r11 point into a buffer and stay
word aligned, r12 is a small offset; everything else is data."""
import random, sys
N, R = int(sys.argv[1]), random.Random(int(sys.argv[2])); D = [f'r{k}' for k in range(10)]; COND = ['', '', '', '', '', 'eq', 'ne', 'cs', 'cc', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le']
d = lambda: R.choice(D); b = lambda: R.choice(['r10', 'r11']); sg = lambda: R.choice(['', '-']); c = lambda: R.choice(COND)
def two(): x = R.choice(D); return x, R.choice([y for y in D if y != x])
def memory():
    k = R.randrange(9); wb = R.choice(['', '!']); B = b(); s = sg(); im = 4 * R.randrange(0, 17); shift = R.choice(['', ', lsl #1', ', lsr #1', ', lsr #2', ', asr #1', ', asr #2'])
    op = R.choice(['ldr', 'ldr', 'ldr', 'str', 'str', 'ldrb', 'strb']); size = op[3:]
    if k < 3: return f'{op[:3]}{c()}{size} {d()}, [{B}, #{s}{im}]{wb}'
    if k == 3: return f'{op[:3]}{c()}{size} {d()}, [{B}], #{s}{im}'
    if k == 4: return f'{op[:3]}{c()}{size} {d()}, [{B}, {s}r12{shift}]{wb}'
    if k == 5: return f'{op[:3]}{c()}{size} {d()}, [{B}], {s}r12{shift}'
    op = R.choice(['ldrh', 'strh', 'ldrsh', 'ldrsb']); cc = c(); name = op[:3] + cc + op[3:]
    if k == 6: return f'{name} {d()}, [{B}, #{s}{im if wb else R.randrange(0, 120) & ~1}]{wb}'
    if k == 7: return f'{name} {d()}, [{B}, {s}r12]{wb}'
    return f'{name} {d()}, [{B}], ' + R.choice([f'{s}r12', f'#{s}{im}'])
def multiply():
    k = R.randrange(8); x, y = R.choice('bt'), R.choice('bt'); cc = c()
    if k == 0: return f'smul{x}{y}{cc} {d()}, {d()}, {d()}'
    if k == 1: return f'smla{x}{y}{cc} {d()}, {d()}, {d()}, {d()}'
    if k == 2: return f'smulw{y}{cc} {d()}, {d()}, {d()}'
    if k == 3: return f'smlaw{y}{cc} {d()}, {d()}, {d()}, {d()}'
    l, h = two()
    if k == 4: return f'smlal{x}{y}{cc} {l}, {h}, {d()}, {d()}'
    m = R.choice([r for r in D if r not in (l, h)])
    if k == 5: return f'{R.choice(["umull", "smull", "umlal", "smlal"])}{cc} {l}, {h}, {m}, {d()}'
    r, m = two(); return f'mul{cc} {r}, {m}, {d()}' if k == 6 else f'mla{cc} {r}, {m}, {d()}, {d()}'
def other():
    k = R.randrange(8)
    if k < 3: return f'{R.choice(["add", "sub", "adc", "sbc", "rsb", "and", "orr", "eor", "bic"])}{R.choice(["", "s"])} {d()}, {d()}, {d()}{R.choice(["", f", lsl #{R.randrange(1, 32)}", f", lsr #{R.randrange(1, 33)}", f", asr #{R.randrange(1, 33)}", f", ror #{R.randrange(1, 32)}", ", rrx"])}'
    if k == 3: return f'{R.choice(["cmp", "cmn", "tst", "teq"])} {d()}, {d()}'
    if k == 4: return f'{R.choice(["clz", "clz"])} {d()}, {d()}'
    if k == 5: return f'{R.choice(["qadd", "qsub", "qdadd", "qdsub"])} {d()}, {d()}, {d()}'
    if k == 6: L = sorted(R.sample(range(10), R.randrange(1, 6))); return f'{R.choice(["ldmia", "ldmdb", "stmia", "stmdb"])} {b()}{R.choice(["", "!"])}, {{{", ".join("r%d" % x for x in L)}}}'
    e = 2 * R.randrange(0, 5); return f'{R.choice(["ldrd", "strd"])} r{e}, r{e + 1}, [{b()}, #{8 * R.randrange(0, 8)}]'
print('.syntax unified\n.arch armv5te\n.arm\n.text')
for n in range(N):
    print(f'b{n}:\n stmfd sp!, {{r0, r4-r11, lr}}\n ldr lr, [r0, #52]\n msr cpsr_f, lr\n ldmia r0, {{r0-r12}}')
    for _ in range(R.randrange(6, 26)): print(' ' + R.choice([memory, memory, memory, multiply, multiply, other])())
    print(' ldr lr, [sp]\n add lr, lr, #64\n stmia lr, {r0-r12}\n mrs r0, cpsr\n str r0, [lr, #52]\n ldmfd sp!, {r0, r4-r11, pc}\n .ltorg')
print('.section .rodata\n.global blocks\n.align 2\nblocks:'); [print(f' .word b{n}') for n in range(N)]; print('.global nblocks\nnblocks: .word', N)
