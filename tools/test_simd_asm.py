"""Native batch tests built by test_simd.py --asm-program. No game data or target-side files."""
import os
import random
import re
import subprocess
from collections import Counter
from pathlib import Path

from gen import MIXED_LOCALS, single_with_locals
from lifter import ASM_ACCESS, Lifter, Unsupported, asm_access, bits, emit_asm_batch, is_ldst, sext

TOOLS = Path(__file__).resolve().parent
LITERAL = 0x2000000  # .fixture, supplied to the linker below
GPRS = (0, 1, 2, 3, 4, 16, 30)  # x5 and x6 reserved for addresses
ARM = Lifter(0)
# Encodings without an entry in the access table (it leaves out the crypto extension, which the A57 has), as
# (mask, base, fields that may vary): AESE/AESD/AESMC/AESIMC, PMULL(2), SHA1H, SHA1C, SHA1SU0, SHA256H, SHA256SU0.
UNKNOWN = [(~(31 | 31 << 5), w, ('dn', 'd')) for w in (0x4e284800, 0x4e285800, 0x4e286800, 0x4e287800, 0x5e280800,
                                                       0x5e282800)]
UNKNOWN += [(~(31 | 31 << 5 | 31 << 16), w, ('dnm', 'd')) for w in (0x0ee0e000, 0x4ee0e000, 0x5e000000, 0x5e003000,
                                                                   0x5e004000)]


def literal(w):
    return w & 0x3f000000 == 0x1c000000


def lift(w):
    pc = LITERAL - 4 * sext(bits(w, 5, 19), 19) if literal(w) else 0
    return ARM.lift(w, pc).asm


def sample(r, form, shared):
    """Randomize a table entry without changing any opcode bits. Addressing stays
    within +/- 64 bytes per instruction, starting in the middle of the fixture."""
    mask, base, (reads, writes) = form
    word = base | (r.getrandbits(32) & ~mask)

    def put(pos, value, width=5):
        nonlocal word
        field = ((1 << width) - 1) << pos
        assert not (mask & field)
        word = (word & ~field) | (value << pos)

    if literal(word):
        if shared:
            put(0, r.randrange(4))
        return word
    if is_ldst(word):
        put(5, r.choice((5, 31)))  # X5 or SP
        if shared:
            put(0, r.randrange(4))
        if bits(word, 27, 3) == 5:
            put(15, r.randint(-2, 2) & 127, 7)
            if bits(word, 10, 5) == word & 31:
                put(10, (word + 1) & 31)
        elif bits(word, 27, 3) == 7 and bits(word, 24, 1):
            put(10, r.randrange(5), 12)
        elif bits(word, 27, 3) == 7 and not bits(word, 21, 1):
            put(12, r.randint(-32, 32) & 511, 9)
        elif ~mask & 0x1f0000:
            put(16, r.choice((6, 31)))  # register offset, ZR or post-index immediate
        return word

    # Keep sources distinct in the single-instruction tests. In batches force
    # frequent aliases, including W/X and vector operands with the same number.
    vecs = r.sample(range(32), 4)
    gprs = r.sample(GPRS, 3)
    for field, pos in (('d', 0), ('n', 5), ('m', 16), ('a', 10)):
        if field.upper() in reads + writes:
            # (in batches also WZR/XZR, and the address registers as sources)
            some = (0, 1, 2, 3, 31) if field == 'd' else (0, 1, 2, 3, 5, 6, 31)
            put(pos, r.choice(some) if shared else gprs.pop())
        elif field in reads + writes or (field == 'n' and 't' in reads):
            put(pos, r.randrange(4) if shared else vecs.pop())
        elif field == 'm' and 'h' in reads:
            put(pos, r.randrange(4) if shared else vecs.pop() & 15, 4)
    return word


def reference(words):
    """Execute unlifted words with the complete vector file and fixed GPRs.
    Only SP and PC-relative literals need substitution. None of this uses the
    lifter's register sets, scratch allocation, flags analysis or batch emitter.
    """
    regs = GPRS + (5, 6)
    before = [f'ldr x{i}, [%0, #{8*i}]' for i in regs]
    after = [f'str x{i}, [%0, #{8*i}]' for i in regs]
    before += ['ldr x8, [%0, #256]', f'mov x9, #{LITERAL}', 'ldr x10, [%0, #272]', 'msr nzcv, x10']
    after += ['str x8, [%0, #256]', 'mrs x10, nzcv', 'str x10, [%0, #272]']
    for i in range(32):
        before.append(f'ldr q{i}, [%0, #{512 + 16*i}]')
        after.append(f'str q{i}, [%0, #{512 + 16*i}]')
    body = []
    for w in words:
        if literal(w):
            body.append(f'ldr {"sdq"[w >> 30]}{w & 31}, [x9]')
        else:
            if is_ldst(w) and bits(w, 5, 5) == 31:
                w = (w & ~(31 << 5)) | (8 << 5)
            body.append(f'.inst 0x{w:08x}')
    lines = '\\n\\t'.join(before + body + after)
    clob = [f'"x{i}"' for i in regs + (8, 9, 10)] + [f'"v{i}"' for i in range(32)] + ['"cc"', '"memory"']
    return f'__asm__ volatile("{lines}" :: "r"(c) : {", ".join(clob)});'


def registers(ins):
    return ({('v', v) for v in ins.vread | ins.vwrite} |
            {('x', g) for g in ins.gread | ins.gwrite})


def batches(r, forms):
    for form in forms:
        yield [sample(r, form, False)]
    for form in forms:
        # Exercise each entry at a random position, with at least one shared
        # register between the selected instruction and the rest of the batch.
        length = r.randint(2, 8)
        for _ in range(200):
            w = sample(r, form, True)
            rest = [sample(r, r.choice(forms), True) for _ in range(length - 1)]
            touched = registers(lift(w))
            if not any(touched & registers(lift(other)) for other in rest):
                continue
            rest.insert(r.randrange(length), w)
            try:
                emit_asm_batch([lift(x) for x in rest], full=False)
            except Unsupported:  # scratch exhaustion: gen.py would split this batch
                continue
            yield rest
            break
        else:
            raise AssertionError(f'cannot make shared batch for {form}')

    for form in UNKNOWN:
        for _ in range(4):
            rest = [sample(r, r.choice(forms + UNKNOWN * 20), True) for _ in range(r.randint(1, 6))]
            rest.insert(r.randrange(len(rest) + 1), sample(r, form, True))
            try:
                emit_asm_batch([lift(x) for x in rest], full=False)
            except Unsupported:
                continue
            yield rest

    # One integer register as an address and as data, in both orders, next to WZR/XZR and SP.
    yield [0x9e6700a0, 0x3cc104a1, 0x9e660005, 0x3dc000a1]  # fmov d0, x5; ldr q1, [x5], #16; fmov x5, d0; ldr q1, [x5]
    yield [0x3cc104a1, 0x9e6700a2, 0x9e6200a3, 0x3d8004a1]  # ldr q1, [x5], #16; fmov d2, x5; scvtf d3, x5; str
    yield [0x4e081ca0, 0x3cc104a2, 0x4e083c05, 0x3d8000a2]  # ins v0.d[0], x5; ldr q2, [x5], #16; umov x5; str q2
    yield [0x9ac55c20, 0x3dc000a1, 0x1ac048a1]              # crc32cx w0, w1, x5; ldr q1, [x5]; crc32w w1, w5, w0
    yield [0x2f00e401, 0x1e260026, 0x3ce668a2, 0x9e6700c1]  # movi d1, #0; fmov w6, s1; ldr q2, [x5, x6]; fmov d1, x6
    yield [0x4cc670a0, 0x9e6700c1, 0x9e6700a2]              # ld1 {v0.16b}, [x5], x6; fmov d1, x6; fmov d2, x5
    yield [0x3cc107e0, 0x3dc000a1, 0x9e6700a2, 0x3c9f0fe2]  # ldr q0, [sp], #16; ldr q1, [x5]; fmov d2, x5; str
    yield [0x3dc003e3, 0x1e2703e0, 0x4e0c1fe0, 0x4e040fe1]  # ldr q3, [sp]; fmov s0, wzr; ins v0.s[1], wzr; dup
    yield [0x1e38003f, 0x9e66005f, 0x1e2203e2, 0x3cc107e0]  # fcvtzs wzr, s1; fmov xzr, d2; scvtf s2, wzr; ldr
    yield [0x1ac143e0, 0x9ac24c3f, 0x1adf4001]              # crc32b w0, wzr, w1; crc32x wzr, w1, x2; crc32b w1, w0, wzr

    # Wraparound, register 31, a conditional flag chain and scratch pressure.
    yield [0x4e0263e0, 0x4e0273e0]  # TBL then TBX, V31..V2
    yield [0x1e2703ff, 0x1e2603ff]  # FMOV S31,WZR / WZR,S31
    yield [0x1e212000, 0x1e220403, 0x1e230c04]  # FCMP, FCCMP, FCSEL
    yield [0x1e202008, 0x1ac24020] + [0x1e270000 | i << 5 | i for i in GPRS[3:]] + [0x3dc003ff]
    yield [0x3dc003ff, 0x3dc000a0, 0x1ac24020] + [0x1e270000 | i << 5 | i for i in GPRS[3:]]


# Remove a required read. The native comparison must see the error in V0.
MUTATIONS = ((0x4e0c1c20, 'vread', 0),  # INS V0.S[1],W1
             (0x4ea29420, 'vread', 0),  # MLA V0.4S,V1.4S,V2.4S
             (0x6e621c20, 'vread', 0),  # BSL V0.16B,V1.16B,V2.16B
             (0x4e021020, 'vread', 0),  # TBX V0.16B,{V1.16B},V2.16B
             (0x4e212820, 'vread', 0),  # XTN2 V0.16B,V1.8H
             (0x9eaf0020, 'vread', 0),  # FMOV V0.D[1],X1
             (0x1e270020, 'gread', 1),  # FMOV S0,W1
             (0x1e212820, 'vread', 1))  # FADD S0,S1,S1


# Batches that run among live values (test_simd_asm.c LIVE). Any one register may happen to hold no live value, so
# each of the first four touches nine V registers, and must fail without its V clobbers. check_clobbers() covers every
# register.
LIVE = [[0x1e60c000 | v | (v + 1) % 32 << 5 for v in range(i, i + 8)] for i in range(0, 32, 8)]  # fabs dN, dN+1
LIVE += [[0x1e270000 | i << 5 | i for i in GPRS + (5,)], [0x3dc000a1, 0x1ac24020, 0x9ac55c20], [0x1e212000, 0x1e220403],
         [0x1e270000 | i << 5 | i for i in range(6)] + [0x1e260000 | i for i in range(2)]]


def check_clobbers(batch, text, operands):
    """Every register the block of text writes is an output or a clobber: the compiler keeps live values in others."""
    lines, clob = re.search(r'volatile\("(.*?)" :.* : ("[^:]*?)\);', text).groups()
    clob = set(re.findall(r'"(\w+)"', clob))
    outs = {'x' + s for s in re.findall(r'"[=+]&r"\(b(\d+)\)', text)} if operands else set()
    regs = set(re.findall(r'(?:ldr|mov|mrs) ([qx]\d+)', lines))
    wrote = {'v' + x[1:] if x[0] == 'q' else x for x in regs}
    for a, word in zip(batch, re.findall(r'\.inst (0x\w+)', lines), strict=True):
        wrote |= {f'v{v}' for v in a.vwrite}
        wrote |= {f'x{bits(int(word, 16), pos, 5)}' for pos, g in a.gprs if g in a.gwrite}
    assert wrote <= clob | outs, (wrote - clob - outs, text)
    assert {'memory', 'cc'} <= clob


def check_transfers():
    """Check optimization and fallback even on a host without an AArch64 toolchain."""
    def emit(*words):
        return emit_asm_batch([lift(w) for w in words], full=False)

    # FADD S0,S1,S2 then XTN2 V0.16B,V1.8H. A partial update needs the old
    # destination only if the batch hasn't already defined it.
    code = emit(0x1e222820, 0x4e212820)
    assert code.count('ldr q') == 2 and 'ldr q0,' not in code
    assert code.count('str q') == 1 and 'str q0,' in code
    assert 'ldr q0,' in emit(0x4e212820, 0x1e222820)
    assert 'ldr q0,' in emit(0x1e222800)  # FADD S0,S0,S2
    assert lift(0x6f720020).vread == {0, 1, 2}  # MLA V0.8H,V1.8H,V2.H[3]
    assert lift(0x6f085420).vread == {1}  # SLI V0.16B,V1.16B,#0
    assert lift(0x6f084420).vread == {0}  # SRI V0.16B,V1.16B,#8
    assert not lift(0x6f080420).vread     # USHR V0.16B,V1.16B,#8
    assert lift(0x4e0263e3).vread == {31, 0, 1, 2}  # TBL wraps at V31
    code = emit(0x1e260020, 0x1e270002)  # FMOV W0,S1 then FMOV S2,W0
    assert 'ldr x' not in code and code.count('str x') == 1
    assert 'ldr x' in emit(0x1e270002, 0x1e260020)
    assert 'ldr x' not in emit(0x1e2703ff) and 'str x' not in emit(0x1e2603ff)
    assert lift(0x3dc003ff).gread == {'sp'} and not lift(0x3dc003ff).gwrite
    assert lift(0x3cc107ff).gwrite == {'sp'}  # LDR Q31,[SP],#16
    cmp_, ccmp, select = 0x1e212000, 0x1e220403, 0x1e230c04
    assert 'msr nzcv' not in emit(cmp_, ccmp, select) and 'mrs x16' in emit(cmp_, ccmp, select)
    assert 'msr nzcv' in emit(select) and 'mrs x16' not in emit(select)
    assert 'msr nzcv' in emit(ccmp) and 'mrs x16' in emit(ccmp)
    assert 'msr nzcv' not in emit(select | 0xe000)
    nine = [0x1e270000 | i << 5 for i in range(9)]
    assert 'ldr x16' in emit(*nine) and 'ldr x17' in emit(select, *nine[:8])
    try:
        emit(select, *nine)
    except Unsupported:
        pass
    else:
        raise AssertionError('allocated the NZCV scratch register to a guest GPR')
    # As operands: the same registers by way of C variables, and only the flags someone needs.
    ops = lambda *words, conds=None: emit_asm_batch([lift(w) for w in words], full=False, operands=True, conds=conds)
    code = ops(0x3cc107e0, 0x9e6700a0)  # LDR Q0,[SP],#16; FMOV D0,X5
    assert '"+&r"(b9)' in code and 'c->sp = b9;' in code and '"r"(b10)' in code and 'c->x[5] =' not in code
    assert 'c->x[0] = b9;' in ops(0x1e260020) and '= c->x[0]' not in ops(0x1e260020)  # FMOV W0,S1
    assert 'nzcv' not in ops(0x1e222820)
    assert 'uint64_t nz_ = c->nzcv;' in ops(select) and 'c->nzcv = nz_' not in ops(select)
    assert 'uint64_t nz_;' in ops(cmp_) and 'c->nzcv = nz_;' in ops(cmp_)
    code = ops(cmp_, conds={'GT': 'q'})
    assert 'cset %w[gt], gt' in code and '[gt] "=&r"(q)' in code and 'nzcv' not in code
    assert 'nzcv' not in ops(cmp_, conds={})
    # AES, FP16 arithmetic, reserved memory form, unpredictable LDP Q0,Q0.
    for w in (0x4e284820, 0x1ee22820, 0x3c400820, 0xad400020):
        assert asm_access(w) is None
        assert emit(w) == emit_asm_batch([lift(w)], full=True)


def coverage(candidates, host_unpredictable):
    portable = Lifter(0, 'c')
    totals, hits = Counter(), Counter()
    for w in candidates:
        try:
            portable.lift(w, 0)
        except Unsupported:
            assert asm_access(w) is None, f'unallocated encoding {w:08x}'
            continue
        if host_unpredictable(w):
            assert asm_access(w) is None
            continue
        group = 'memory' if is_ldst(w) else 'FP/SIMD' if bits(w, 25, 3) == 7 else 'CRC'
        totals[group] += 1
        if asm_access(w) is not None:
            hits[group] += 1
        else:
            single = [lift(w)]
            assert emit_asm_batch(single, False) == emit_asm_batch(single, True)
    print('Armv8.0 candidates covered:', ', '.join(f'{k} {hits[k]}/{v}' for k, v in totals.items()))


def build(args, r, candidates, host_unpredictable):
    forms = [(mask, base, spec) for mask, entries in ASM_ACCESS.items() for base, spec in entries.items()]
    portable = Lifter(0, 'c')
    tests = list(batches(r, forms))
    for i, (mask, base, _) in enumerate(forms):
        assert tests[i][0] & mask == base
        assert any(w & mask == base for w in tests[i + len(forms)])
        assert all((base ^ b) & mask & m for m, entries in ASM_ACCESS.items() if m != mask for b in entries)
    counts = Counter()
    source = ['#include "test_simd_asm.c"']
    table = []
    for words in tests:
        batch = [lift(w) for w in words]
        for operands in (False, True):
            check_clobbers(batch, emit_asm_batch(batch, full=False, operands=operands), operands)
        for w in words:
            if asm_access(w) is None:
                assert any(w & mask == base for mask, base, _ in UNKNOWN), hex(w)
            else:
                portable.lift(w, 0)
            assert not host_unpredictable(w)
    n = len(tests)
    for i, words in enumerate(tests + [[w] for w, _, _ in MUTATIONS]):
        batch = [lift(w) for w in words]
        if i >= n:
            _, field, reg = MUTATIONS[i - n]
            getattr(batch[0], field).remove(reg)
        actual = emit_asm_batch(batch, full=False)
        if i < n:
            old = emit_asm_batch(batch, full=True)
            for op in ('ldr q', 'str q', 'ldr x', 'str x'):
                counts[op, 'before'] += old.count(op)
                counts[op, 'after'] += actual.count(op)
            # Keep the transfer counts and the deliberately missing loads
            # above on the Cpu path. Exercise real operands against raw words.
            if args.locals and MIXED_LOCALS:
                actual = single_with_locals(emit_asm_batch(batch, full=False, operands=True))
        source.append(f'static void ref{i}(Cpu *c) {{ {reference(words)} }}')
        source.append(f'static void run{i}(Cpu *c) {{ {actual} }}')
        table.append(f'{{ref{i}, run{i}, {{' + ','.join(hex(w) for w in words) + '}}')
    # Among live values, from the Cpu and as operands
    broken = []
    for i, words in enumerate(LIVE):
        batch = [lift(w) for w in words]
        for operands in (False, True):
            text = emit_asm_batch(batch, full=False, operands=operands)
            text = single_with_locals(text) if operands else text
            for bad in (False, True) if i < 4 else (False,):
                k = len(table) + len(broken)
                body = re.sub(r'"v\d+", ', '', text) if bad else text
                source.append(f'static void ref{k}(Cpu *c) {{ {reference(words)} }}')
                source.append(f'static void run{k}(Cpu *c) {{ LIVE_LOAD {{ {body} }} LIVE_CHECK }}')
                (broken if bad else table).append((k, words))
    entry = lambda k, words: f'{{ref{k}, run{k}, {{' + ','.join(hex(w) for w in words) + '}}'
    good = table[n + len(MUTATIONS):]
    table = table[:n] + [entry(*e) for e in good] + table[n:n + len(MUTATIONS)] + [entry(*e) for e in broken]
    n += len(good)
    print(f'{len(good)} batches among live values, {len(broken)} of them again without their clobbers')
    source.append('const struct Test tests[] = {\n' + ',\n'.join(table) + '\n};')
    print(f'{len(forms)} table entries, {n} tests, {sum(map(len, tests))} instructions, {len(MUTATIONS)} self-checks')
    for op in ('ldr q', 'str q', 'ldr x', 'str x'):
        print(f'  {op}: {counts[op, "before"]} -> {counts[op, "after"]}')
    coverage(candidates(random.Random(args.seed)), host_unpredictable)
    cmd = ['clang', '--target=aarch64-linux-gnu', '--sysroot=' + args.sysroot, '-fuse-ld=lld', '-static',
           '-nostdlib', '-ffreestanding', '-fno-stack-protector', '-O2',
           '-I', str(TOOLS), '-I', str(TOOLS.parent / 'runtime'),
           f'-Wl,--section-start=.fixture={LITERAL:#x}', f'-DSEED={args.seed & 0xffffffffffffffff}ull',
           f'-DCASES={args.cases}', f'-DNTESTS={n}', f'-DNMUTATIONS={len(MUTATIONS)}', f'-DNCLOBBERS={len(broken)}',
           '-x', 'c', '-', '-o', args.asm_program]
    subprocess.run(cmd, input='\n'.join(source), text=True, check=True)
    print(f'Built {args.asm_program} ({os.path.getsize(args.asm_program)} bytes)')
    return 0
