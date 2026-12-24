"""Functions that mix integer code with FP/SIMD assembly batches, with --locals and without: a standalone program for
AArch64 Linux, built by test_locals.py --asm-program FILE (no arguments, no other files, no game data).

Each function runs on the same Cpu and stack twice, as gen.py makes it: without --locals and with an asm block for each
FP/SIMD instruction (everything in the Cpu; test_simd_asm.py checks those against the bare instructions), and in
batches, with registers and flags in locals. X0-X30, SP, V0-V31, FPSR and memory must match, not NZCV after a return
(docs/RECOMP-LOCALS.md): functions copy the flags they end with into a register. Copies with one sync removed must
not match."""
import re
import struct
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import unicorn as uc
from unicorn import arm64_const as A

import gen
import test_locals as t

TOOLS = Path(__file__).resolve().parent
FIXTURE = 0x2000000
FCMP, FCCMP, FCSEL = 0x1e212000, 0x1e220403, 0x1e220c20   # s0, s1; s0, s2, #3, eq; s0, s1, s2, eq
FMOV_WS, FMOV_SW = 0x1e260000, 0x1e270000                 # w0, s0; s0, w0


def batch(a, r, st):
    """Random batches among the integer ops, branches, loops, hooks and calls. Address registers may also be data
    (even within the same batch). st['flags']: the flags are not a callee's, which nothing reads."""
    def reg():
        return r.choice((0, 1, 2, 3, 5, 9, 19, 21))

    for _ in range(r.randint(1, 4)):
        k = r.randrange(12)
        if k == 0:
            a.put(0x3cc107e0)  # ldr q0, [sp], #16
            a.put(t.addsub_imm(1, 0, 0, reg(), 31, 0))
            a.put(0x3c9f0fe1)  # str q1, [sp, #-16]!
        elif k == 1:
            a.put(t.addsub_imm(1, 0, 0, 5, 31, 16))
            a.put(0x9e6700a0)  # fmov d0, x5
            a.put(0x3cc104a1)  # ldr q1, [x5], #16
            a.put(t.addsub_imm(1, 0, 0, 3, 5, 0))
            a.put(0x9e660005)  # fmov x5, d0
            a.put(0x3d8000a1)  # str q1, [x5]
        elif k == 2:
            a.put(FMOV_SW | r.choice((reg(), 31)) << 5 | r.randrange(4))
        elif k <= 4:
            op = r.choice((FMOV_WS, 0x1e380000, 0x0e043c00))  # fmov, fcvtzs, umov
            a.put(op | r.randrange(4) << 5 | r.choice((reg(), reg(), reg(), 31)))
        elif k == 5:
            op = r.randrange(8)
            a.put((0x9ac04000 if op % 4 == 3 else 0x1ac04000) | op << 10 | reg() << 16 | reg() << 5 | reg())
        elif k == 6:
            a.put(r.choice((0x1e222820, 0x4e284820, 0x0ee2e020)))  # fadd s0, s1, s2; aese v0, v1; pmull v0.1q
        elif k == 7:
            a.put(0x910003e7 | r.randrange(8) << 14)               # add x7, sp, #16 * n
            a.put(r.choice((0x0d4080e3, 0x4d0084e2, 0xad4004e3)))  # ld1 {v3.s}[0]; st1 {v2.d}[1]; ldp q3, q1
        elif k == 8 or not st['flags']:
            a.put(FCMP | r.randrange(4) << 16 | r.randrange(4) << 5)
            st['flags'] = True
        else:
            a.put((FCSEL if k == 9 else FCCMP) | r.randrange(14) << 12)


def sources(args):
    _, ext, words, starts, tests, patches = t.program(args, batch)
    tables, mutations = {}, []

    def add(*ws):
        s = t.CODE + 4 * len(words)
        starts.append(s)
        tests.append(s)
        words.extend(ws)
        return s

    def broken(s, old, new, what, needs_reg=True):
        """A copy of the function at s with old replaced once: what it is without that sync."""
        if args.reg_locals or not needs_reg:
            mutations.append((s, old, new, what))

    def mov(rd, rn):
        return t.addsub_imm(1, 0, 0, rd, rn, 0)

    # (The most used register of each is clear, so these hold with --reg-locals 1 too.)
    s = t.CODE + 4 * len(words)
    add(t.movz(1, 0, 123), FMOV_SW, FMOV_WS, t.bl(s + 12, ext['CALLEE']), t.addsub_imm(1, 0, 0, 0, 0, 1), t.RET)
    broken(s, 'c->x[0] = x0; ', '', 'spill before a call')
    broken(s, '(c); x0 = c->x[0];', '(c);', 'reload after a call')
    s = add(FMOV_WS, t.addsub_imm(1, 0, 0, 0, 0, 1), t.RET)
    broken(s, 'x0 = b9;', '', "a batch's W result")
    broken(s, 'c->x[0] = x0; return', 'return', 'spill before a return')
    s = add(t.addsub_imm(1, 0, 0, 5, 31, 16), 0x3cc104a1, t.addsub_imm(1, 0, 0, 5, 5, 1), t.RET)  # ldr q1, [x5], #16
    broken(s, '= x5;', '= c->sp;', "a batch's address")
    broken(s, 'x5 = b9;', '', 'writeback')
    s = add(0x3cc107e0, mov(1, 31), t.RET)  # ldr q0, [sp], #16
    broken(s, 'sp_ = b9;', '', 'SP writeback')

    # Flags: integer to batch, batch to integer packed and as a condition, and out of the function.
    s = add(t.addsub_reg(1, 1, 1, 31, 1, 1), FCSEL, FMOV_WS, t.RET)
    broken(s, 'nz_ = fnz_sub64(&F)', 'nz_ = 0', 'integer flags into FCSEL', False)
    s = add(FCMP, t.mrs_nzcv(1), t.RET)
    broken(s, 'F.nz = nz_;', '', 'FCMP flags', False)
    for cond, name in ((12, 'gt'), (9, 'ls')):
        s = add(FCMP, t.csel(1, 0, 0, 0, 1, 2, cond), t.csel(1, 0, 1, 3, 1, 2, cond ^ 4), t.RET)
        broken(s, f'cset %w[{name}], {name}', f'mov %w[{name}], wzr', f'FCMP condition {name}', False)
    for cond in range(14):  # one use, which is a condition output, and a use on one side of a branch only
        add(FCMP, t.csel(1, 0, 0, 0, 1, 2, cond), t.RET)
        s = t.CODE + 4 * len(words)
        add(FCMP, FMOV_WS, t.bcond(s + 8, s + 16, cond), t.addsub_imm(1, 0, 0, 0, 0, 7), FMOV_SW, t.RET)
    # Two definitions of different kinds reach the FCSEL
    s = t.CODE + 4 * len(words)
    add(FCMP, t.cbz(1, 0, 1, s + 4, s + 12), t.addsub_imm(1, 1, 1, 31, 2, 9), FCSEL, t.mrs_nzcv(1), t.RET)
    reader = add(0x1e204002, FCSEL, FMOV_WS, t.RET)  # fmov s2, s0; fcsel; ...
    s = t.CODE + 4 * len(words)
    add(t.addsub_reg(1, 1, 1, 31, 1, 1), t.bl(s + 4, reader), t.RET)
    broken(s, 'c->nzcv = fnz_sub64(&F); ', '', 'flags for a callee that reads them', False)
    s = t.CODE + 4 * len(words)
    add(t.addsub_reg(1, 1, 1, 31, 1, 1), t.b(s + 4, reader))
    broken(s, 'c->nzcv = fnz_sub64(&F); ', '', 'flags for a tail exit', False)
    add(FCMP, FMOV_WS)  # falls through a split function's boundary
    add(FCSEL, FMOV_SW | 1, t.RET)

    # A hook with both successors and an SVC.
    s = add(FMOV_WS | 3, FCMP, t.svc(t.SVC_PATCH), t.movz(1, 9, 7), FCSEL, FMOV_SW | 9 << 5 | 1, t.RET)
    patches[s + 8] = s + 16
    s = add(FCMP, FMOV_SW | 1, FMOV_SW, FMOV_WS | 3, FCSEL, FMOV_WS | 2, t.RET)  # one inside a run, for an FMOV
    patches[s + 8] = s + 20
    s = add(t.movz(1, 3, 0), t.movz(1, 19, 0), t.movz(1, 4, 1), t.addsub_reg(1, 1, 1, 31, 1, 1),
            t.svc(t.SVC_PATCH), FMOV_SW | 1, FCSEL, t.mrs_nzcv(9), t.RET)
    patches[s + 16] = s + 24  # X9 = (0 + 0 + 6) ^ 1, always take the hook's goto
    broken(s, 'F.nz = c->nzcv; goto', 'goto', "reload at a hook's goto", False)
    s = add(FCMP, FMOV_WS, FMOV_SW | 1, t.svc(t.SVC_STUB), FCSEL, FMOV_SW | 3, t.mrs_nzcv(9), t.RET)
    broken(s, 'ull); x0 = c->x[0];', 'ull);', 'reload after an SVC')
    # Traps see the registers.
    for trap in (0xd4200000, 0):
        s = add(t.movz(1, 3, 1), FCMP, FMOV_WS | 3, t.addsub_imm(1, 0, 0, 3, 3, 1), trap)
        broken(s, 'c->x[3] = x3; ', '', 'spill before a trap')
    callee = add(FCMP, FMOV_WS, t.addsub_imm(1, 0, 1, 0, 0, 1), t.RET)
    s = t.CODE + 4 * len(words)
    add(t.adr(12, s, callee), FMOV_WS, t.blr(12), FMOV_SW, t.addsub_imm(1, 0, 0, 0, 0, 3), t.RET)

    # The simulated longjmp restores X19 from the guest buffer. Both returns must use the Cpu, including after
    # overwriting the local on the first one.
    s = t.CODE + 4 * len(words)
    buf = t.addsub_imm(1, 0, 0, 0, 31, 0x80)
    add(t.movz(1, 19, 111), FMOV_SW | 19 << 5, buf, t.bl(s + 12, ext['SETJMP']),
        t.cbz(0, 1, 0, s + 16, s + 36), t.movz(1, 19, 222), t.movz(1, 1, 1), buf,
        t.bl(s + 32, ext['LONGJMP']), FMOV_SW | 19 << 5 | 1, mov(2, 19), t.RET)
    broken(s, 'c->x[19] = x19; ', '', 'spill before setjmp')

    # A known table case and a miss into the cold copy, both in the middle of a run of asm words. Also exercise the
    # unresolved 'all' fallback.
    for targets in ([20], [16], 'all'):
        s = t.CODE + 4 * len(words)
        add(t.adr(12, s, s + 20), FCMP, FMOV_WS, t.br(12), FMOV_SW | 1, FCSEL, t.RET)
        tables[s] = {s + 12: 'all' if targets == 'all' else [s + off for off in targets]}
    # Longer than a batch, and more registers than scratch registers.
    add(*[FMOV_SW | i << 5 | i for i in range(25)], FCMP, *[FMOV_WS | i for i in range(9)], t.mrs_nzcv(9), t.RET)
    # A vector or integer access next to changed registers.
    for access in (0x3dc001c1, 0x3d8001c1, t.ldr(5, 14, 16), t.str_(5, 14, 16)):  # (ldr/str q1, [x14])
        add(FCMP, FMOV_WS | 5, t.addsub_imm(1, 0, 0, 5, 5, 1), access, t.csel(1, 0, 0, 0, 1, 2, 4), t.RET)

    module = (words, starts, patches, ext['SETJMP'], ext['LONGJMP'])
    plain, _ = t.generate(*module, None, 'asm', tables, alone=True)
    loc = gen.Locals(args.reg_locals, not args.no_callee_saved_trust, mixed=True)
    actual, stats = t.generate(*module, loc, 'asm', tables)
    assert '[cpu]' not in plain and '[cpu]' in actual
    print('locals:', {k: v for k, v in sorted(stats.items()) if k.startswith(('local_', 'flag_', 'reg_'))},
          f'{actual.count("cset %w[")} condition outputs')
    bad = []
    for i, (s, old, new, what) in enumerate(mutations):
        name = gen.fname(s)
        start = actual.index(f'void {name}(Cpu *c) {{')
        code = actual[start:actual.index('\n}', start) + 2]
        assert old in code, (what, code)
        bad.append(code.replace(name, f'bad{i}').replace(old, new, 1))
    print('One sync removed per copy:', ', '.join(m[-1] for m in mutations))
    bad += [f'const int first_test = {starts.index(tests[0])}, mutation_count = {len(mutations)};',
            'const int mutations[] = {' + ', '.join(str(starts.index(m[0])) for m in mutations) + '};',
            'const GuestFn broken[] = {' + ', '.join(f'bad{i}' for i in range(len(mutations))) + '};']
    return re.sub(r'\b(f_[0-9a-f]+(?:_r)?|fn_\w+)\b', r'plain_\1', plain), actual + '\n'.join(bad)


def run(path):
    """Load our static ELF in Unicorn. Only write and exit need a Linux stub."""
    image = Path(path).read_bytes()
    mu = uc.Uc(uc.UC_ARCH_ARM64, uc.UC_MODE_ARM)
    entry, ph = struct.unpack_from('<QQ', image, 24)
    size, count = struct.unpack_from('<HH', image, 54)
    for i in range(count):
        kind, _, off, addr, _, filesz, memsz = struct.unpack_from('<II5Q', image, ph + size * i)
        if kind == 1 and memsz:
            start = addr & ~4095
            mu.mem_map(start, (addr + memsz + 4095 - start) & ~4095)
            mu.mem_write(addr, image[off:off + filesz])
    mu.mem_map(0x4000000, 0x100000)
    mu.reg_write(A.UC_ARM64_REG_SP, 0x4100000)
    status = []

    def svc(mu, intno, data):
        nr = mu.reg_read(A.UC_ARM64_REG_X8)
        if nr == 64:
            msg = mu.mem_read(mu.reg_read(A.UC_ARM64_REG_X1), mu.reg_read(A.UC_ARM64_REG_X2))
            print(msg.decode(), end='', flush=True)
        elif nr == 93:
            status.append(mu.reg_read(A.UC_ARM64_REG_X0))
            mu.emu_stop()
        else:
            raise RuntimeError(f'unexpected syscall {nr}, interrupt {intno}')

    mu.hook_add(uc.UC_HOOK_INTR, svc)
    mu.emu_start(entry, 0, timeout=60000000)
    if status != [0]:
        raise SystemExit(f'the program ended with status {status}')


def build(args):
    if gen.ASM_FULL:
        raise SystemExit('unset SAVAGEWIND_ASM_FULL to test mixed locals')
    flags = ['clang', '--target=aarch64-linux-gnu', '-ffreestanding', '-fno-stack-protector', '-O2',
             '-fno-strict-aliasing', '-I', str(TOOLS), '-I', str(TOOLS.parent / 'runtime'),
             f'-DSEED={args.seed & t.M64}ull', f'-DCASES={args.cases}']
    if args.sysroot:
        flags.append('--sysroot=' + args.sysroot)
    with tempfile.TemporaryDirectory() as tmp:
        def compile_one(pair):
            i, source = pair
            obj = str(Path(tmp) / f'{i}.o')
            subprocess.run(flags + ['-x', 'c', '-c', '-', '-o', obj], input=source, text=True, check=True)
            return obj

        with ThreadPoolExecutor(3) as pool:
            objects = list(pool.map(compile_one, enumerate((*sources(args), '#include "test_locals_asm.c"'))))
        subprocess.run(flags + ['-fuse-ld=lld', '-static', '-nostdlib', f'-Wl,--section-start=.fixture={FIXTURE:#x}',
                                *objects, '-o', args.asm_program], check=True)
    print(f'Built {args.asm_program} ({Path(args.asm_program).stat().st_size} bytes)')
    if args.run_asm:
        run(args.asm_program)
