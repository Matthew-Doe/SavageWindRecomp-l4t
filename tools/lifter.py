"""AArch64 -> C static recompiler.

Integer, memory, and control flow are translated to C. FP/SIMD instructions (and CRC32) are
either re-emitted as inline assembly (simd='asm', AArch64 hosts), with guest V registers
loaded from / stored to the Cpu struct around each batch, so their semantics are
bit-exact by construction, or lowered to portable C (simd='c', tools/simd_c.py + runtime/simd.h).
"""
import os
import struct

# Cpu struct offsets (must match runtime/cpu.h)
OFF_X = 0
OFF_SP = 256
OFF_PC = 264
OFF_NZCV = 272
OFF_V = 512

COND_NAMES = ['eq', 'ne', 'cs', 'cc', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le', 'al', 'nv']
SCRATCH = [9, 10, 11, 12, 13, 14, 15, 16, 17]


class Unsupported(Exception):
    pass


def bits(w, lo, n):
    return (w >> lo) & ((1 << n) - 1)


def sext(v, n):
    return v - (1 << n) if v & (1 << (n - 1)) else v


def ones(n):
    return (1 << n) - 1


def ror(v, r, size):
    r %= size
    return ((v >> r) | (v << (size - r))) & ones(size) if r else v


def replicate(v, esize, size):
    out = 0
    for i in range(0, size, esize):
        out |= v << i
    return out


def decode_bit_masks(N, imms, immr, size, immediate):
    x = (N << 6) | (~imms & 0x3F)
    if x == 0:
        raise Unsupported('reserved bitmask')
    length = x.bit_length() - 1
    if length < 1:
        raise Unsupported('reserved bitmask')
    levels = ones(length)
    if immediate and (imms & levels) == levels:
        raise Unsupported('reserved bitmask')
    S = imms & levels
    R = immr & levels
    diff = (S - R) & 0x3F
    esize = 1 << length
    d = diff & ones(length)
    welem = ones(S + 1)
    telem = ones(d + 1)
    wmask = replicate(ror(welem, R, esize), esize, size)
    tmask = replicate(telem, esize, size)
    return wmask, tmask


def hx(v):
    return f'0x{v:x}ull'


# ---------------------------------------------------------------- register helpers

def X(r):
    return '0ull' if r == 31 else f'c->x[{r}]'


def XS(r):
    return 'c->sp' if r == 31 else f'c->x[{r}]'


def W(r):
    return '0u' if r == 31 else f'(uint32_t)c->x[{r}]'


def WS(r):
    return '(uint32_t)c->sp' if r == 31 else f'(uint32_t)c->x[{r}]'


def R(sf, r, sp=False):
    if sf:
        return XS(r) if sp else X(r)
    return WS(r) if sp else W(r)


def set_reg(sf, r, expr, sp=False):
    """Statement writing expr to Rd (zero-extending 32-bit results)."""
    if r == 31 and not sp:
        return f'(void)({expr});'
    dst = 'c->sp' if r == 31 else f'c->x[{r}]'
    if sf:
        return f'{dst} = (uint64_t)({expr});'
    return f'{dst} = (uint32_t)({expr});'


def shift_expr(sf, val, typ, amt):
    if amt == 0 and typ != 3:
        return val
    if typ == 0:
        return f'({val} << {amt})'
    if typ == 1:
        return f'({val} >> {amt})'
    if typ == 2:
        return f'(uint64_t)((int64_t){val} >> {amt})' if sf else f'(uint32_t)((int32_t){val} >> {amt})'
    return f'ROR{64 if sf else 32}({val}, {amt})'


def extend_expr(r, option, shift):
    base = X(r)
    e = {
        0: f'(uint64_t)(uint8_t){base}',
        1: f'(uint64_t)(uint16_t){base}',
        2: f'(uint64_t)(uint32_t){base}',
        3: base,
        4: f'(uint64_t)(int64_t)(int8_t){base}',
        5: f'(uint64_t)(int64_t)(int16_t){base}',
        6: f'(uint64_t)(int64_t)(int32_t){base}',
        7: base,
    }[option]
    return f'({e} << {shift})' if shift else e


# ---------------------------------------------------------------- instruction classes

class Insn:
    """Result of lifting one instruction."""
    __slots__ = ('kind', 'code', 'target', 'cond', 'asm')

    def __init__(self, kind, code='', target=None, cond=None, asm=None):
        self.kind = kind      # 'op', 'asm', 'b', 'bcond', 'bl', 'blr', 'br', 'ret', 'trap'
        self.code = code      # C statements (for 'op'), or condition expr for 'bcond'
        self.target = target  # branch target (int) or register expr
        self.cond = cond
        self.asm = asm        # AsmInsn for 'asm'


def _asm_access_table():
    """Arm DDI 0487G.a C4.1.4-6 (decode), C6/C7 (operation), C1.2 (register writes).
    Armv8.0-A, as on Cortex-A57: no FEAT_AFP/FPCR.NEP. A scalar or 64-bit
    vector result clears unused bits. A lane or Vpart[d,1] write preserves them.

    Only the bits in 'variable' may vary. Lowercase d/n/m/a are V fields, h is
    the four-bit indexed Rm, t the table starting at Rn, v the load/store list.
    Uppercase D/N/M are remapped GPR fields and f is NZCV. Unknown words use
    the original conservative decoder, including its overestimate of V fields.
    """
    table = {}
    d, n, a, m = 31, 31 << 5, 31 << 10, 31 << 16
    dn, dnm = d | n, d | n | m

    def add(base, variable, reads, writes='d'):
        entries = table.setdefault(~variable, {})
        assert not (base & variable) and base not in entries
        assert set(reads) <= set('dnmahtvNMf') and set(writes) <= set('dvDNf')
        entries[base] = reads, writes

    def add_shift(base, width, u, op):
        code = base | width << 16 | op << 11
        reads = 'dn' if op in (2, 6, 8) or (op == 10 and u) else 'n'
        if u and op in (0, 2, 8, 10):
            # USHR/USRA/SRI by the full width discard the source. SLI #0
            # replaces every bit. Split the other shifts by highest offset bit.
            add(code, dn, {0: '', 2: 'd', 8: 'd', 10: 'n'}[op])
            for bit in range(width.bit_length() - 1):
                add(code | 1 << (16 + bit), dn | ((1 << bit) - 1) << 16, reads)
        else:
            add(code, dn | (width - 1) << 16, reads)

    # Scalar floating point: one, two, three sources, immediate, compare and select.
    for size in (0, 1):
        fp = 0x1e200000 | size << 22
        for op in (0, 1, 2, 3, 5 - size, 7, 8, 9, 10, 11, 12, 14, 15):  # MOV/ABS/NEG/SQRT/CVT/RINT
            add(fp | op << 15 | 0x4000, dn, 'n')
        for op in range(9):  # FMUL through FNMUL
            add(fp | op << 12 | 0x800, dnm, 'nm')
        for op in (0, 0x8000, 0x200000, 0x208000):  # FMADD/FMSUB/FNMADD/FNMSUB
            add(0x1f000000 | size << 22 | op, dnm | a, 'nma')
        add(fp | 0x1000, d | 0xff << 13, '')  # FMOV immediate
        for e in (0, 16):
            add(fp | 0x2000 | e, n | m, 'nm', 'f')  # FCMP(E)
            add(fp | 0x2008 | e, n, 'n', 'f')      # against zero
        for cond in range(16):  # AL and NV always pass ConditionHolds
            for e in (0, 16):
                add(fp | 0x400 | e | cond << 12, n | m | 15, 'nmf' if cond < 14 else 'nm', 'f')  # FCCMP(E)
            add(fp | 0xc00 | cond << 12, dnm, 'nmf' if cond < 14 else 'n')  # FCSEL

        for sf in (0, 1):
            conv = fp | sf << 31
            for op in (0, 1, 4, 5, 8, 9, 16, 17, 24, 25):  # FCVT{N,A,P,M,Z}{S,U}
                add(conv | op << 16, dn, 'n', 'D')
            for op in (2, 3):  # SCVTF, UCVTF
                add(conv | op << 16, dn, 'N')
            fixed = (conv ^ 0x200000) | (0 if sf else 0x8000)
            scale = (63 if sf else 31) << 10
            for op in (2, 3, 24, 25):
                add(fixed | op << 16, dn | scale, 'N' if op < 4 else 'n', 'd' if op < 4 else 'D')
            if sf == size:
                add(conv | 0x60000, dn, 'n', 'D')  # FMOV W,S / X,D
                add(conv | 0x70000, dn, 'N')
    for op in (4, 5):
        add(0x1ee04000 | op << 15, dn, 'n')  # FCVT S/D,H
    add(0x9eae0000, dn, 'n', 'D')  # FMOV X,V.D[1]
    add(0x9eaf0000, dn, 'dN')      # FMOV V.D[1],X

    # AdvSIMD copy. imm5's lowest set bit selects the lane width.
    for size in range(4):
        lane = 1 << (16 + size)
        index = m & ~(2 * lane - 1)
        add(0x5e000400 | lane, dn | index, 'n')  # scalar DUP
        add(0x6e000400 | lane, dn | index | (index >> 6), 'dn')  # INS element
        add(0x4e001c00 | lane, dn | index, 'dN')  # INS general
        for q in (0, 1):
            copy = 0x0e000400 | q << 30 | lane
            if size < 3 or q:
                add(copy, dn | index, 'n')  # DUP element
                add(copy | 0x800, dn, 'N')  # DUP general
            if size < 2 + q:
                add(copy | 0x2800, dn | index, 'n', 'D')  # SMOV
            if (size == 3) == q:
                add(copy | 0x3800, dn | index, 'n', 'D')  # UMOV

    for q in (0, 1):
        vec = 0x0e000000 | q << 30
        for length in range(4):
            add(vec | length << 13, dnm, 'tm')          # TBL
            add(vec | length << 13 | 0x1000, dnm, 'dtm')  # TBX
        add(vec | 0x20000000, dnm | (15 if q else 7) << 11, 'nm')  # EXT
        for size in range(3 + q):
            for op in (1, 2, 3, 5, 6, 7):  # UZP/TRN/ZIP
                add(vec | size << 22 | op << 12 | 0x800, dnm, 'nm')

        for u in (0, 1):
            base = vec | u << 29
            for cmode in range(15 if u and not q else 16):  # MOVI/MVNI/FMOV, ORR/BIC immediate
                merge = cmode < 12 and cmode & 1
                add(base | 0x1000400 | cmode << 12, dn | 7 << 16, 'd' if merge else '')

            # Three same. BSL/BIT/BIF, SABA/UABA, MLA/MLS and FMLA/FMLS accumulate.
            for size in range(4):
                same = base | size << 22 | 0x200400
                add(same | 3 << 11, dnm, 'dnm' if u and size else 'nm')  # logical
                if size < 3 or q:
                    for op in (1, 5, 6, 7, 8, 9, 10, 11, 16, 17) + (() if u else (23,)):
                        add(same | op << 11, dnm, 'nm')
                if size < 3:
                    for op in (0, 2, 4, 12, 13, 14, 15, 18, 20, 21):
                        add(same | op << 11, dnm, 'dnm' if op in (15, 18) else 'nm')
                    if not u or size == 0:  # MUL / PMUL
                        add(same | 19 << 11, dnm, 'nm')
                if size in (1, 2):
                    add(same | 22 << 11, dnm, 'nm')  # SQDMULH/SQRDMULH
                if not (size & 1) or q:
                    fp_ops = {(0, 0): (24, 25, 26, 27, 28, 30, 31), (0, 1): (24, 25, 26, 30, 31),
                              (1, 0): (24, 26, 27, 28, 29, 30, 31), (1, 1): (24, 26, 28, 29, 30)}
                    for op in fp_ops[u, size >> 1]:
                        add(same | op << 11, dnm, 'dnm' if op == 25 else 'nm')

            # Three different: long/wide, (R)ADDHN/(R)SUBHN, absolute difference and multiply.
            for size in range(3):
                diff = base | size << 22 | 0x200000
                for op in (0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12):
                    merge = op in (5, 8, 10) or (q and op in (4, 6))
                    add(diff | op << 12, dnm, 'dnm' if merge else 'nm')
                if not u and size:
                    for op in (9, 11, 13):
                        add(diff | op << 12, dnm, 'nm' if op == 13 else 'dnm')

                # Two-register narrowing: XTN/SQXTUN, SQXTN/UQXTN, FCVTN/FCVTXN.
                misc = diff | 0x800
                for op in (18, 20):
                    add(misc | op << 12, dn, 'dn' if q else 'n')
                if size in ((1,) if u else (0, 1)):
                    add(misc | 22 << 12, dn, 'dn' if q else 'n')
                if size < 2 and not u:
                    add(misc | 23 << 12, dn, 'n')  # FCVTL/FCVTL2

            # Shift by immediate. immh:immb's highest set bit selects element width.
            for size in range(3 + q):
                width = 8 << size
                shift = base | 0x1000400
                for op in (0, 2, 4, 6, 10, 14) + ((8, 12) if u else ()):
                    add_shift(shift, width, u, op)
                if size < 3:
                    for op in (16, 17, 18, 19):  # (R)SHRN, saturating narrows and ...2
                        add(shift | width << 16 | op << 11, dn | (width - 1) << 16, 'dn' if q else 'n')
                    add_shift(shift, width, u, 20)  # SSHLL/USHLL
                if size >= 2:
                    for op in (28, 31):  # fixed-point conversions
                        add_shift(shift, width, u, op)

    # AdvSIMD scalar three same/different, and scalar shifts. A scalar narrow
    # writes part 0, even though bit 30 is set in all scalar encodings.
    for u in (0, 1):
        for size in range(4):
            base = 0x5e200000 | u << 29 | size << 22
            ops = (1, 5, 9, 11)  # saturating add/sub and shifts
            if size == 3:
                ops += (6, 7, 8, 10, 16, 17)
            if size in (1, 2):
                ops += (22,)
                if not u:
                    for op in (9, 11, 13):  # SQDMLAL/SQDMLSL/SQDMULL
                        add(base | op << 12, dnm, 'nm' if op == 13 else 'dnm')
            if u:
                ops += (28, 29) if size < 2 else (26, 28, 29)
            else:
                ops += (27, 28, 31) if size < 2 else (31,)
            for op in ops:
                add(base | op << 11 | 0x400, dnm, 'nm')

            width = 8 << size
            shift = 0x5f000400 | u << 29
            ops = (12, 14) if u else (14,)
            if size >= 2:
                ops += (28, 31)
            if size == 3:
                ops += (0, 2, 4, 6, 8, 10) if u else (0, 2, 4, 6, 10)
            else:
                ops += (16, 17, 18, 19) if u else (18, 19)
            for op in ops:
                add_shift(shift, width, u, op)

    # Two-register miscellaneous (scalar and vector) and reductions.
    for form in (0x0e200800, 0x4e200800, 0x5e200800):
        scalar = form == 0x5e200800
        q = bool(form & 1 << 30)
        for u in (0, 1):
            for size in range(4):
                base = form | u << 29 | size << 22
                ops = ()
                if scalar or size != 3 or q:
                    ops += (3, 7)  # SUQADD/USQADD, SQABS/SQNEG
                    if not scalar or size == 3:
                        ops += (8, 9, 11) if u else (8, 9, 10, 11)
                if scalar and size < 3:
                    ops += (18, 20) if u else (20,)
                    if u and size == 1:
                        ops += (22,)  # FCVTXN
                if not scalar and size < 3:
                    ops += (2, 4, 6)  # ADDLP, CLS/CLZ, ADALP
                    if u:
                        ops += (0, 5, 19) if size < 2 else (19,)
                    else:
                        ops += (0, 1, 5) if size == 0 else (0,)
                if q or not (size & 1):  # FP conversion, rounding, compare, reciprocal
                    ops += (26, 27, 29)
                    if size < 2:
                        ops += (28,) if scalar else (24, 25, 28)
                    else:
                        ops += (12, 13) if u else (12, 13, 14)
                        if not scalar:
                            ops += (15, 25, 31) if u else (15, 24, 25)
                            if size == 2:
                                ops += (28,)
                        elif not u:
                            ops += (31,)
                for op in ops:
                    add(base | op << 12, dn, 'dn' if op in (3, 6) else 'n')

                if scalar and u:
                    reduce = (12, 13, 15) if size < 2 else (12, 15)
                elif scalar:
                    reduce = (27,) if size == 3 else ()
                else:
                    reduce = ()
                    if size < 2 + q:
                        reduce = (3, 10, 26) if u else (3, 10, 26, 27)
                    if u and q and size in (0, 2):
                        reduce += (12, 15)
                for op in reduce:
                    add(base | 0x100000 | op << 12, dn, 'n')

    # Indexed multiply. H:L:M selects the halfword; M is part of Rm only for S/D.
    for base in (0x0f000000, 0x4f000000, 0x5f000000):
        for size in (1, 2):
            src = 'nh' if size == 1 else 'nm'
            ops = (3, 7, 11, 12, 13)
            if base != 0x5f000000:
                ops += (2, 6, 8, 10, 0x20, 0x22, 0x24, 0x26, 0x2a)
            for op in ops:
                code = base | size << 22 | (op & 0x20) << 24 | (op & 15) << 12
                merge = (op & 15) in (0, 2, 3, 4, 6, 7)
                add(code, dnm | 0x200800, 'd' + src if merge else src)
        for size in ((2,) if base == 0x0f000000 else (2, 3)):
            fields = dnm | 0x800 | (0x200000 if size == 2 else 0)
            for op in (0x1000, 0x5000, 0x9000, 0x20009000):  # FMLA/FMLS/FMUL/FMULX
                add(base | size << 22 | op, fields, 'dnm' if op < 0x9000 else 'nm')

    # CRC32{,C}{B,H,W,X}
    for op in range(8):
        add((0x9ac04000 if op % 4 == 3 else 0x1ac04000) | op << 10, dnm, 'NM', 'D')

    # SIMD&FP memory. All remapped GPRs supply addresses, only Rn takes writeback.
    def mem(base, fields, wb=False, lane=False):
        add(base, fields, 'vNM', 'N' if wb else '')
        add(base | 1 << 22, fields, 'vNM' if lane else 'NM', 'vN' if wb else 'v')

    for size in range(3):
        add(0x1c000000 | size << 30, 0xffffff, '', 'v')  # literal
        for mode in range(4):  # STNP/LDNP, post-index, offset, pre-index
            mem(0x2c000000 | size << 30 | mode << 23, 0x3fffff, mode in (1, 3))
    for opc in (0, 0x40000000, 0x80000000, 0xc0000000, 0x800000):  # B/H/S/D/Q
        mem(0x3d000000 | opc, 0x3fffff)  # unsigned offset
        for mode in (0, 1, 3):  # unscaled, post-index, pre-index
            mem(0x3c000000 | opc | mode << 10, dn | 0x1ff000, mode != 0)
        for option in (2, 3, 6, 7):  # register offset
            mem(0x3c200800 | opc | option << 13, dnm | 0x1000)

    # LD/ST1-4, with or without post-index. Lane loads preserve all other lanes.
    for post in (0, 1):
        base = 0x0c000000 | post << 23
        fields = dn | (m if post else 0)
        for q in (0, 1):
            for op in (0, 2, 4, 6, 7, 8, 10):
                for size in range(4 if q or op in (2, 6, 7, 10) else 3):
                    mem(base | q << 30 | op << 12 | size << 10, fields, post)
        for count in range(4):
            single = base | 0x1000000 | (count & 1) << 21 | (count >> 1) << 13
            for op, index in ((0, 0x1c00), (0x4000, 0x1800), (0x8000, 0x1000), (0x8400, 0)):
                mem(single | op, fields | 1 << 30 | index, post, lane=True)
            for size in range(4):
                add(single | 0x40c000 | size << 10, fields | 1 << 30, 'NM', 'vN' if post else 'v')  # LDnR
    return table


ASM_ACCESS = _asm_access_table()
ASM_FULL = os.environ.get('SAVAGEWIND_ASM_FULL') == '1'
# gen.py caches every lifted instruction in a module. Share the common sets.
_NO_REGS = frozenset()
_DEST = tuple(frozenset((i,)) for i in range(32))
_GPR_FIELD = {0: 'D', 5: 'N', 16: 'M'}


def asm_access(w):
    # LDP/LDNP with identical destinations is CONSTRAINED UNPREDICTABLE.
    if (w & 0x3e400000) == 0x2c400000 and bits(w, 0, 5) == bits(w, 10, 5):
        return None
    for mask, entries in ASM_ACCESS.items():
        access = entries.get(w & mask)
        if access is not None:
            return access
    return None


class AsmInsn:
    """An FP/SIMD instruction to pass through as inline asm."""
    __slots__ = ('word', 'vregs', 'gprs', 'flags', 'consts', 'vread', 'vwrite', 'gread', 'gwrite', 'fread', 'fwrite')

    def __init__(self, word, vregs, gprs, flags=False, consts=None, literal=None):
        self.word = word
        self.vregs = vregs    # conservative set for unknown encodings and SAVAGEWIND_ASM_FULL
        self.gprs = gprs      # list of (bit position, guest reg or 'sp')
        self.flags = flags
        self.consts = consts or []  # list of (bit position, constant) loaded into scratch

        access = asm_access(word if literal is None else literal)
        if access is None:
            self.vread = self.vwrite = vregs
            self.gread = self.gwrite = {g for _, g in gprs}
            self.fread = self.fwrite = flags
            return

        reads, writes = access
        rd, rn, rm = word & 31, bits(word, 5, 5), bits(word, 16, 5)
        if 'v' in reads:
            self.vread = vregs
        else:
            fields = {'d': rd, 'n': rn, 'm': rm, 'h': rm & 15, 'a': bits(word, 10, 5)}
            self.vread = {fields[r] for r in reads if r in fields}
            if 't' in reads:
                self.vread.update((rn + i) % 32 for i in range(bits(word, 13, 2) + 1))
        self.vwrite = vregs if 'v' in writes else _DEST[rd] if 'd' in writes else _NO_REGS
        # Filter by field before coalescing aliases. gprs already excludes ZR and
        # the immediate post-index sentinel, and distinguishes SP from X31.
        self.gread = {g for pos, g in gprs if _GPR_FIELD[pos] in reads} if gprs else _NO_REGS
        self.gwrite = {g for pos, g in gprs if _GPR_FIELD[pos] in writes} if gprs else _NO_REGS
        self.fread, self.fwrite = 'f' in reads, 'f' in writes


def is_fp_simd_dp(w):
    return bits(w, 25, 3) == 0b111


def is_ldst(w):
    return bits(w, 25, 1) == 0 and bits(w, 27, 1) == 1


class Lifter:
    def __init__(self, base, simd='asm'):
        self.base = base  # absolute load address of the module (guest == host)
        if simd not in ('asm', 'c'):
            raise ValueError(f'simd={simd!r}')
        self.sc = None
        if simd == 'c':
            from simd_c import SimdC
            self.sc = SimdC()

    def lift(self, w, pc):
        """pc is absolute. Returns an Insn."""
        op0 = bits(w, 25, 4)
        if (op0 & 0b1110) == 0b1000:
            return self.dp_imm(w, pc)
        if (op0 & 0b1110) == 0b1010:
            return self.branch_sys(w, pc)
        if (op0 & 0b0101) == 0b0100:
            return self.ldst(w, pc)
        if (op0 & 0b0111) == 0b0101:
            return self.dp_reg(w, pc)
        if (op0 & 0b0111) == 0b0111:
            return self.fp_simd(w, pc)
        # padding, trap words (e7ffdefe), header data: trap if ever executed
        return Insn('trap', f'rt_udf(c, {hx(pc)});')

    # ------------------------------------------------------------ data processing (imm)

    def dp_imm(self, w, pc):
        op = bits(w, 23, 3)
        sf = bits(w, 31, 1)
        rd, rn = bits(w, 0, 5), bits(w, 5, 5)
        if op in (0, 1):  # PC-relative
            imm = sext((bits(w, 5, 19) << 2) | bits(w, 29, 2), 21)
            if bits(w, 31, 1):
                val = (pc & ~0xFFF) + (imm << 12)
            else:
                val = pc + imm
            return Insn('op', set_reg(1, rd, hx(val & ones(64))))
        if op == 2:  # add/sub imm
            opc, S, sh = bits(w, 30, 1), bits(w, 29, 1), bits(w, 22, 1)
            imm = bits(w, 10, 12) << (12 if sh else 0)
            a = R(sf, rn, sp=True)
            if S:
                fn = ('subs' if opc else 'adds') + ('64' if sf else '32')
                return Insn('op', set_reg(sf, rd, f'{fn}(c, {a}, {hx(imm)})'))
            return Insn('op', set_reg(sf, rd, f'{a} {"-" if opc else "+"} {hx(imm)}', sp=True))
        if op == 4:  # logical imm
            opc, N = bits(w, 29, 2), bits(w, 22, 1)
            if not sf and N:
                raise Unsupported('logical imm N=1 32-bit')
            size = 64 if sf else 32
            imm, _ = decode_bit_masks(N, bits(w, 10, 6), bits(w, 16, 6), size, True)
            a = R(sf, rn)
            if opc == 0:
                return Insn('op', set_reg(sf, rd, f'{a} & {hx(imm)}', sp=True))
            if opc == 1:
                return Insn('op', set_reg(sf, rd, f'{a} | {hx(imm)}', sp=True))
            if opc == 2:
                return Insn('op', set_reg(sf, rd, f'{a} ^ {hx(imm)}', sp=True))
            return Insn('op', set_reg(sf, rd, f'logic{size}(c, {a} & {hx(imm)})'))
        if op == 5:  # move wide
            opc, hw = bits(w, 29, 2), bits(w, 21, 2)
            if not sf and hw > 1:
                raise Unsupported('movw hw')
            imm = bits(w, 5, 16) << (hw * 16)
            if opc == 0:
                return Insn('op', set_reg(sf, rd, hx(~imm & ones(64 if sf else 32))))
            if opc == 2:
                return Insn('op', set_reg(sf, rd, hx(imm)))
            if opc == 3:
                mask = ~(0xFFFF << (hw * 16)) & ones(64)
                return Insn('op', set_reg(sf, rd, f'({X(rd)} & {hx(mask)}) | {hx(imm)}'))
            raise Unsupported('movw opc')
        if op == 6:  # bitfield
            opc, N = bits(w, 29, 2), bits(w, 22, 1)
            immr, imms = bits(w, 16, 6), bits(w, 10, 6)
            size = 64 if sf else 32
            if N != sf:
                raise Unsupported('bitfield N')
            wmask, tmask = decode_bit_masks(N, imms, immr, size, False)
            src = R(sf, rn)
            rot = f'ROR{size}({src}, {immr})' if immr else src
            if opc == 2:  # UBFM
                return Insn('op', set_reg(sf, rd, f'{rot} & {hx(wmask & tmask)}'))
            if opc == 0:  # SBFM
                top = f'(uint{size}_t)(-(int{size}_t)(({src} >> {imms}) & 1))'
                return Insn('op', set_reg(
                    sf, rd, f'({top} & {hx(~tmask & ones(size))}) | ({rot} & {hx(wmask & tmask)})'))
            if opc == 1:  # BFM
                dst = R(sf, rd)
                bot = f'(({dst} & {hx(~wmask & ones(size))}) | ({rot} & {hx(wmask)}))'
                return Insn('op', set_reg(
                    sf, rd, f'({dst} & {hx(~tmask & ones(size))}) | ({bot} & {hx(tmask)})'))
            raise Unsupported('bitfield opc')
        if op == 7:  # EXTR
            rm, lsb = bits(w, 16, 5), bits(w, 10, 6)
            size = 64 if sf else 32
            if lsb == 0:
                return Insn('op', set_reg(sf, rd, R(sf, rm)))
            return Insn('op', set_reg(
                sf, rd, f'({R(sf, rm)} >> {lsb}) | ((uint{size}_t){R(sf, rn)} << {size - lsb})'))
        raise Unsupported(f'dp_imm {w:08x}')

    # ------------------------------------------------------------ branches / system

    def branch_sys(self, w, pc):
        if bits(w, 26, 5) == 0b00101:  # B / BL
            t = (pc + sext(bits(w, 0, 26), 26) * 4) & ones(64)
            return Insn('bl' if bits(w, 31, 1) else 'b', target=t)
        if bits(w, 25, 7) == 0b0101010 and not bits(w, 4, 1):  # B.cond
            t = pc + sext(bits(w, 5, 19), 19) * 4
            cond = bits(w, 0, 4)
            if cond >= 14:
                return Insn('b', target=t)
            return Insn('bcond', target=t, cond=f'COND_{COND_NAMES[cond].upper()}(c)')
        if bits(w, 25, 6) == 0b011010:  # CBZ/CBNZ
            sf, nz, rt = bits(w, 31, 1), bits(w, 24, 1), bits(w, 0, 5)
            t = pc + sext(bits(w, 5, 19), 19) * 4
            return Insn('bcond', target=t, cond=f'{R(sf, rt)} {"!=" if nz else "=="} 0')
        if bits(w, 25, 6) == 0b011011:  # TBZ/TBNZ
            b = (bits(w, 31, 1) << 5) | bits(w, 19, 5)
            nz, rt = bits(w, 24, 1), bits(w, 0, 5)
            t = pc + sext(bits(w, 5, 14), 14) * 4
            return Insn('bcond', target=t, cond=f'(({X(rt)} >> {b}) & 1) {"!=" if nz else "=="} 0')
        if bits(w, 25, 7) == 0b1101011:  # branch register
            opc, rn = bits(w, 21, 4), bits(w, 5, 5)
            if bits(w, 16, 5) != 31 or bits(w, 10, 6) or bits(w, 0, 5):
                raise Unsupported('branch reg variant')
            if opc == 0:
                return Insn('br', target=X(rn))
            if opc == 1:
                return Insn('blr', target=X(rn))
            if opc == 2:
                return Insn('ret')
            raise Unsupported('branch reg opc')
        if bits(w, 24, 8) == 0b11010100:  # exception generation
            opc, ll, imm = bits(w, 21, 3), bits(w, 0, 5), bits(w, 5, 16)
            if opc == 0 and ll == 1:
                return Insn('op', f'rt_svc(c, {imm}, {hx(pc)});')
            if opc == 1 and ll == 0:
                return Insn('trap', f'rt_brk(c, {imm}, {hx(pc)});')
            raise Unsupported('exception')
        if bits(w, 22, 10) == 0b1101010100:
            return self.system(w, pc)
        raise Unsupported(f'branch_sys {w:08x}')

    def system(self, w, pc):
        L = bits(w, 21, 1)
        op0, op1, crn, crm, op2, rt = (bits(w, 19, 2), bits(w, 16, 3), bits(w, 12, 4),
                                       bits(w, 8, 4), bits(w, 5, 3), bits(w, 0, 5))
        if op0 == 0 and not L:
            if crn == 2 and op1 == 3 and rt == 31:  # hints
                return Insn('op', '/* hint */')
            if crn == 3 and op1 == 3 and rt == 31:  # barriers
                if op2 == 2:
                    return Insn('op', 'c->excl_addr = ~0ull;')
                if op2 == 4 and not self.sc:  # DSB: wait for cache maintenance to complete
                    return Insn('op', '__asm__ volatile("dsb sy" ::: "memory");')
                return Insn('op', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
            raise Unsupported(f'pstate/system {w:08x}')
        if op0 == 1:  # SYS
            if not L and op1 == 3 and crn == 7 and crm == 4 and op2 == 1:  # DC ZVA
                return Insn('op', f'memset((void*)(uintptr_t)({X(rt)} & ~63ull), 0, 64);')
            if not self.sc and not L and op1 == 3 and crn == 7 and crm in (10, 14) and op2 == 1:
                op = 'cvac' if crm == 10 else 'civac'
                return Insn('op', f'__asm__ volatile("dc {op}, %0" :: "r"({X(rt)}) : "memory");')
            return Insn('op', '/* cache maintenance */')
        key = (op0, op1, crn, crm, op2)
        if L:  # MRS
            src = {
                (3, 3, 13, 0, 3): 'c->tpidrro',
                (3, 3, 13, 0, 2): 'c->tpidr',
                (3, 3, 14, 0, 0): '19200000ull',
                (3, 3, 14, 0, 1): 'rt_ticks()',
                (3, 3, 14, 0, 2): 'rt_ticks()',
                (3, 3, 4, 2, 0): 'c->nzcv',
                (3, 3, 4, 4, 0): 'c->fpcr' if self.sc else 'rt_get_fpcr()',
                (3, 3, 4, 4, 1): 'c->fpsr' if self.sc else 'rt_get_fpsr()',
                (3, 3, 0, 0, 7): '4ull',
                (3, 3, 0, 0, 1): '0x8444c004ull',
            }.get(key)
            if src is None:
                raise Unsupported(f'mrs {key}')
            return Insn('op', set_reg(1, rt, src))
        dst = {
            (3, 3, 13, 0, 2): 'c->tpidr = {v};',
            (3, 3, 4, 2, 0): 'c->nzcv = {v} & 0xf0000000ull;',
            (3, 3, 4, 4, 0): 'rt_fpcr_write(c, {v});' if self.sc else 'rt_set_fpcr({v});',
            (3, 3, 4, 4, 1): 'c->fpsr = {v} & 0xf800009full;' if self.sc else 'rt_set_fpsr({v});',
        }.get(key)
        if dst is None:
            raise Unsupported(f'msr {key}')
        return Insn('op', dst.format(v=X(rt)))

    # ------------------------------------------------------------ loads / stores

    def ldst(self, w, pc):
        V = bits(w, 26, 1)
        if V:
            if self.sc:
                return Insn('op', self.sc.ldst(w, pc))
            return self.ldst_simd(w, pc)
        if bits(w, 24, 6) == 0b001000:
            return self.ldst_excl(w, pc)
        if bits(w, 27, 3) == 0b011 and bits(w, 24, 2) == 0:  # literal
            opc, rt = bits(w, 30, 2), bits(w, 0, 5)
            addr = pc + sext(bits(w, 5, 19), 19) * 4
            if opc == 0:
                return Insn('op', set_reg(0, rt, f'LD32({hx(addr)})'))
            if opc == 1:
                return Insn('op', set_reg(1, rt, f'LD64({hx(addr)})'))
            if opc == 2:
                return Insn('op', set_reg(1, rt, f'(int64_t)(int32_t)LD32({hx(addr)})'))
            return Insn('op', '/* prfm */')
        if bits(w, 27, 3) == 0b101:
            return self.ldst_pair(w)
        if bits(w, 27, 3) == 0b111:
            return self.ldst_reg(w)
        raise Unsupported(f'ldst {w:08x}')

    def ldst_excl(self, w, pc):
        size, o2, L, o1, rs, o0, rn, rt = (bits(w, 30, 2), bits(w, 23, 1), bits(w, 22, 1), bits(w, 21, 1),
                                           bits(w, 16, 5), bits(w, 15, 1), bits(w, 5, 5), bits(w, 0, 5))
        nbits = 8 << size
        addr = XS(rn)
        if o1:
            raise Unsupported('exclusive pair / CAS')
        if o2 == 0:
            if L:
                return Insn('op', set_reg(1, rt, f'ldx{nbits}(c, {addr})'))
            return Insn('op', f'{{ uint32_t st = stx{nbits}(c, {addr}, {X(rt)}); {set_reg(0, rs, "st")} }}')
        if L:
            return Insn('op', set_reg(1, rt, f'lda{nbits}({addr})'))
        return Insn('op', f'stl{nbits}({addr}, {X(rt)});')

    def ldst_pair(self, w):
        opc, mode, L = bits(w, 30, 2), bits(w, 23, 2), bits(w, 22, 1)
        imm7, rt2, rn, rt = sext(bits(w, 15, 7), 7), bits(w, 10, 5), bits(w, 5, 5), bits(w, 0, 5)
        if opc == 3:
            raise Unsupported('pair opc 3')
        scale = 3 if opc == 2 else 2
        off = imm7 << scale
        base = XS(rn)
        post = mode == 1
        wb = mode in (1, 3)
        ea = base if post else (f'{base} + {off}' if off >= 0 else f'{base} - {-off}')
        lines = [f'uint64_t ea = {ea};']
        if L:
            if opc == 2:
                lines.append('uint64_t a = LD64(ea), b = LD64(ea + 8);')
            elif opc == 1:  # LDPSW
                lines.append('uint64_t a = (int64_t)(int32_t)LD32(ea), b = (int64_t)(int32_t)LD32(ea + 4);')
            else:
                lines.append('uint64_t a = LD32(ea), b = LD32(ea + 4);')
        else:
            if opc == 2:
                lines.append(f'ST64(ea, {X(rt)}); ST64(ea + 8, {X(rt2)});')
            else:
                lines.append(f'ST32(ea, {W(rt)}); ST32(ea + 4, {W(rt2)});')
        if wb:
            dst = 'c->sp' if rn == 31 else f'c->x[{rn}]'
            if not post:
                lines.append(f'{dst} = ea;')
            else:
                lines.append(f'{dst} = ea + {off};' if off >= 0 else f'{dst} = ea - {-off};')
        if L:
            lines.append(set_reg(1, rt, 'a'))
            lines.append(set_reg(1, rt2, 'b'))
        return Insn('op', '{ ' + ' '.join(lines) + ' }')

    def ldst_reg(self, w):
        size, opc, rn, rt = bits(w, 30, 2), bits(w, 22, 2), bits(w, 5, 5), bits(w, 0, 5)
        base = XS(rn)
        wb = None
        if bits(w, 24, 2) == 1:
            ea = f'{base} + {hx(bits(w, 10, 12) << size)}'
        else:
            kind = bits(w, 10, 2)
            if bits(w, 21, 1):
                if kind != 2:
                    raise Unsupported('ldst reg atomic/pac')
                rm, option, S = bits(w, 16, 5), bits(w, 13, 3), bits(w, 12, 1)
                if option not in (2, 3, 6, 7):
                    raise Unsupported('ldst reg option')
                ea = f'{base} + {extend_expr(rm, option, size if S else 0)}'
            else:
                imm9 = sext(bits(w, 12, 9), 9)
                sign_imm = f'+ {imm9}' if imm9 >= 0 else f'- {-imm9}'
                if kind in (0, 2):  # unscaled, unprivileged
                    ea = f'{base} {sign_imm}'
                elif kind == 1:  # post
                    ea = base
                    wb = f'{base} {sign_imm}'
                else:  # pre
                    ea = f'{base} {sign_imm}'
                    wb = 'ea'
        nbits = 8 << size
        if opc == 0:
            parts = [f'ST{nbits}(ea, {X(rt) if size == 3 else W(rt)});']
            load = None
        elif opc == 1:
            parts = [f'uint64_t v = LD{nbits}(ea);']
            load = set_reg(1, rt, 'v')
        elif size == 3:
            return Insn('op', '/* prfm */')
        elif size == 2 and opc == 3:
            raise Unsupported('ldst size2 opc3')
        else:
            parts = [f'uint64_t v = (uint64_t)(int64_t)(int{nbits}_t)LD{nbits}(ea);']
            load = set_reg(1 if opc == 2 else 0, rt, 'v')
        parts.insert(0, f'uint64_t ea = {ea};')
        if wb:
            # writeback before the register load, so a load into rn wins
            parts.append(f'{"c->sp" if rn == 31 else f"c->x[{rn}]"} = {wb};')
        if load:
            parts.append(load)
        return Insn('op', '{ ' + ' '.join(parts) + ' }')

    def ldst_simd(self, w, pc):
        """FP/SIMD loads and stores are passed through as asm; GPR address regs are remapped."""
        rt = bits(w, 0, 5)
        if bits(w, 27, 3) == 0b011 and bits(w, 24, 2) == 0:  # literal -> LDR (imm, offset 0) via scratch
            opc = bits(w, 30, 2)
            if opc == 3:  # (unallocated: what the C lowering reports too)
                raise Unsupported('ldr simd literal opc3')
            size, o = {0: (2, 1), 1: (3, 1), 2: (0, 3)}[opc]
            addr = pc + sext(bits(w, 5, 19), 19) * 4
            new = (size << 30) | 0x3D000000 | (o << 22) | (31 << 5) | rt
            return Insn('asm', asm=AsmInsn(new, {rt}, [], consts=[(5, addr)], literal=w))
        if bits(w, 31, 1) == 0 and bits(w, 24, 6) in (0b001100, 0b001101):  # structures
            post = bits(w, 23, 1)
            rn, rm = bits(w, 5, 5), bits(w, 16, 5)
            if bits(w, 24, 1) == 0:
                n = {0: 4, 2: 4, 4: 3, 6: 3, 7: 1, 8: 2, 10: 2}.get(bits(w, 12, 4))
                if n is None:
                    raise Unsupported('ldst multiple opcode')
            else:
                n = ((bits(w, 13, 1) << 1) | bits(w, 21, 1)) + 1
            vregs = {(rt + i) % 32 for i in range(n)}
            gprs = [(5, 'sp' if rn == 31 else rn)]
            if post and rm != 31:
                gprs.append((16, rm))
            return Insn('asm', asm=AsmInsn(w, vregs, gprs))
        rn = bits(w, 5, 5)
        gprs = [(5, 'sp' if rn == 31 else rn)]
        vregs = {rt}
        if bits(w, 27, 3) == 0b101:  # pair
            vregs.add(bits(w, 10, 5))
        elif bits(w, 27, 3) == 0b111 and bits(w, 24, 2) == 0 and bits(w, 21, 1) and bits(w, 10, 2) == 2:
            rm = bits(w, 16, 5)
            if rm != 31:
                gprs.append((16, rm))
        return Insn('asm', asm=AsmInsn(w, vregs, gprs))

    # ------------------------------------------------------------ data processing (reg)

    def dp_reg(self, w, pc):
        sf = bits(w, 31, 1)
        rd, rn, rm = bits(w, 0, 5), bits(w, 5, 5), bits(w, 16, 5)
        size = 64 if sf else 32
        op1 = bits(w, 28, 1)
        if not op1:
            if bits(w, 24, 4) == 0b1010:  # logical shifted
                opc, sh, N, amt = bits(w, 29, 2), bits(w, 22, 2), bits(w, 21, 1), bits(w, 10, 6)
                if not sf and amt >= 32:
                    raise Unsupported('logical shift amount')
                b = shift_expr(sf, R(sf, rm), sh, amt)
                if N:
                    b = f'(uint{size}_t)~{b}'
                a = R(sf, rn)
                expr = {0: f'{a} & {b}', 1: f'{a} | {b}', 2: f'{a} ^ {b}', 3: f'{a} & {b}'}[opc]
                if opc == 3:
                    return Insn('op', set_reg(sf, rd, f'logic{size}(c, (uint{size}_t)({expr}))'))
                return Insn('op', set_reg(sf, rd, expr))
            if bits(w, 24, 4) == 0b1011:  # add/sub shifted or extended
                op, S = bits(w, 30, 1), bits(w, 29, 1)
                if bits(w, 21, 1) == 0:
                    sh, amt = bits(w, 22, 2), bits(w, 10, 6)
                    if sh == 3:
                        raise Unsupported('add shift ror')
                    a = R(sf, rn)
                    b = shift_expr(sf, R(sf, rm), sh, amt)
                    sp_ok = False
                else:
                    if bits(w, 22, 2):
                        raise Unsupported('add ext opt')
                    option, amt = bits(w, 13, 3), bits(w, 10, 3)
                    a = R(sf, rn, sp=True)
                    b = extend_expr(rm, option, amt)
                    if not sf:
                        b = f'(uint32_t)({b})'
                    sp_ok = not S
                if S:
                    fn = ('subs' if op else 'adds') + str(size)
                    return Insn('op', set_reg(sf, rd, f'{fn}(c, {a}, (uint{size}_t)({b}))'))
                return Insn('op', set_reg(sf, rd, f'{a} {"-" if op else "+"} {b}', sp=sp_ok))
            raise Unsupported(f'dp_reg {w:08x}')
        op2 = bits(w, 21, 4)
        if bits(w, 24, 4) == 0b1011:  # 3-source
            op54, op31, o0, ra = bits(w, 29, 2), bits(w, 21, 3), bits(w, 15, 1), bits(w, 10, 5)
            if op54:
                raise Unsupported('dp3 op54')
            sgn = '-' if o0 else '+'
            if op31 == 0:
                return Insn('op', set_reg(sf, rd, f'{R(sf, ra)} {sgn} {R(sf, rn)} * {R(sf, rm)}'))
            if op31 == 1:
                return Insn('op', set_reg(1, rd, f'{X(ra)} {sgn} (uint64_t)((int64_t)(int32_t){W(rn)} * (int64_t)(int32_t){W(rm)})'))
            if op31 == 5:
                return Insn('op', set_reg(1, rd, f'{X(ra)} {sgn} (uint64_t){W(rn)} * (uint64_t){W(rm)}'))
            if op31 == 2:
                return Insn('op', set_reg(
                    1, rd, f'(uint64_t)(((__int128)(int64_t){X(rn)} * (__int128)(int64_t){X(rm)}) >> 64)'))
            if op31 == 6:
                return Insn('op', set_reg(1, rd, f'(uint64_t)(((unsigned __int128){X(rn)} * {X(rm)}) >> 64)'))
            raise Unsupported('dp3')
        if op2 == 0:  # add/sub with carry
            op, S = bits(w, 30, 1), bits(w, 29, 1)
            fn = ('sbc' if op else 'adc') + ('s' if S else '') + str(size)
            return Insn('op', set_reg(sf, rd, f'{fn}(c, {R(sf, rn)}, {R(sf, rm)})'))
        if op2 == 2:  # conditional compare
            op, imm_form, cond, nzcv = bits(w, 30, 1), bits(w, 11, 1), bits(w, 12, 4), bits(w, 0, 4)
            b = hx(rm) if imm_form else R(sf, rm)
            fn = ('subs' if op else 'adds') + str(size)
            return Insn('op', f'if ({cond_expr(cond)}) (void){fn}(c, {R(sf, rn)}, {b}); '
                              f'else c->nzcv = {hx(nzcv << 28)};')
        if op2 == 4:  # conditional select
            op, o2, cond = bits(w, 30, 1), bits(w, 10, 2), bits(w, 12, 4)
            b = R(sf, rm)
            alt = {(0, 0): b, (0, 1): f'{b} + 1', (1, 0): f'~{b}', (1, 1): f'-{b}'}.get((op, o2))
            if alt is None:
                raise Unsupported('csel variant')
            return Insn('op', set_reg(sf, rd, f'({cond_expr(cond)}) ? {R(sf, rn)} : (uint{size}_t)({alt})'))
        if op2 == 6:
            opcode = bits(w, 10, 6)
            if bits(w, 30, 1):  # 1-source
                if bits(w, 16, 5):
                    raise Unsupported('dp1 opcode2')
                a = R(sf, rn)
                expr = {
                    0: f'rbit{size}({a})',
                    1: f'rev16_{size}({a})',
                    2: f'__builtin_bswap32({a})' if not sf else f'rev32_64({a})',
                    3: f'__builtin_bswap64({a})' if sf else None,
                    4: f'clz{size}({a})',
                    5: f'cls{size}({a})',
                }.get(opcode)
                if expr is None:
                    raise Unsupported('dp1')
                return Insn('op', set_reg(sf, rd, expr))
            if 16 <= opcode <= 23:  # CRC32: host has the same instruction
                if self.sc:
                    return Insn('op', self.sc.crc(w))
                gprs = [(p, r) for p, r in ((0, rd), (5, rn), (16, rm)) if r != 31]
                return Insn('asm', asm=AsmInsn(w, set(), gprs))
            a, b = R(sf, rn), R(sf, rm)
            expr = {
                2: f'udiv{size}({a}, {b})',
                3: f'sdiv{size}({a}, {b})',
                8: f'{a} << ({b} & {size - 1})',
                9: f'{a} >> ({b} & {size - 1})',
                10: f'(uint{size}_t)((int{size}_t){a} >> ({b} & {size - 1}))',
                11: f'ROR{size}({a}, {b} & {size - 1})',
            }.get(opcode)
            if expr is None:
                raise Unsupported('dp2')
            return Insn('op', set_reg(sf, rd, expr))
        raise Unsupported(f'dp_reg {w:08x}')

    # ------------------------------------------------------------ FP / SIMD data processing

    def fp_simd(self, w, pc):
        if self.sc:
            return Insn('op', self.sc.dp(w, pc))
        rd, rn, rm, ra = bits(w, 0, 5), bits(w, 5, 5), bits(w, 16, 5), bits(w, 10, 5)
        # (by element, vector and scalar, 16-bit lanes - bit 23 clear: integer size 01, FP16 - Rm is v0-v15 in bits
        # 16-19 and bit 20 is the index's low bit (M). Read as 5 bits, an odd .h[i] named v(Rm+16): the register the
        # instruction reads was never loaded from c->v, and e.g. mla v0.8h, v1.8h, v2.h[3] read whatever v2 held)
        if ((w & 0x9F000400) == 0x0F000000 or (w & 0xDF000400) == 0x5F000000) and not bits(w, 23, 1):
            rm = bits(w, 16, 4)
        vregs = {rd, rn, rm, ra}
        gprs = []
        flags = False
        if (w & 0x5F20FC00) == 0x1E200000:  # FP <-> integer
            opcode = bits(w, 16, 3)
            if opcode in (0, 1, 4, 5, 6):
                gprs = [(0, rd)]
                vregs = {rn}
            else:
                gprs = [(5, rn)]
                vregs = {rd}
        elif (w & 0x5F200000) == 0x1E000000:  # FP <-> fixed point
            opcode = bits(w, 16, 3)
            if opcode in (0, 1):
                gprs = [(0, rd)]
                vregs = {rn}
            else:
                gprs = [(5, rn)]
                vregs = {rd}
        elif (w & 0x9FE08400) == 0x0E000400 and bits(w, 29, 1) == 0:  # AdvSIMD copy
            imm4 = bits(w, 11, 4)
            if imm4 in (1, 3):
                gprs = [(5, rn)]
                vregs = {rd}
            elif imm4 in (5, 7):
                gprs = [(0, rd)]
                vregs = {rn}
            else:
                vregs = {rd, rn}
        elif (w & 0xBFE08C00) == 0x0E000000:  # TBL/TBX
            n = bits(w, 13, 2) + 1
            vregs = {rd, rm} | {(rn + i) % 32 for i in range(n)}
        if (w & 0x5F203C00) == 0x1E202000 or (w & 0x5F200C00) in (0x1E200400, 0x1E200C00):
            flags = True
        gprs = [(p, r) for p, r in gprs if r != 31]  # register 31 is zr in these encodings
        return Insn('asm', asm=AsmInsn(w, vregs, gprs, flags))


def cond_expr(cond):
    return f'COND_{COND_NAMES[cond].upper()}(c)' if cond < 14 else '1'


def emit_asm_batch(batch, full=ASM_FULL, operands=False, conds=None):
    """Emit one inline-asm block for a run of FP/SIMD instructions. operands: general registers and flags go in and
    out as asm operands, set from and stored to c->x[n], c->sp and c->nzcv in the C around the block, where gen.py's
    passes (tools/regs.py, tools/flags.py) can put them on locals. Vector registers stay in the Cpu. conds ({EQ:
    variable}, with operands): the only uses of the flags the batch leaves, as outputs of their own."""
    vload, vstore, gload, gstore = set(), set(), set(), set()
    fload = fstore = False
    for a in batch:
        if full:
            vload.update(a.vregs)
            gload.update(g for _, g in a.gprs)
            fload |= a.flags
            continue
        # Read before write, even for aliases. A partial write reads its old
        # destination, so afterwards the entire register is available too.
        vload.update(a.vread - vstore)
        gload.update(a.gread - gstore)
        fload |= a.fread and not fstore
        vstore.update(a.vwrite)
        gstore.update(a.gwrite)
        fstore |= a.fwrite
    if full:
        vstore, gstore, fstore = vload, gload, fload

    gmap = {}
    consts = []
    words = []
    flags = fload or fstore
    pool = [r for r in SCRATCH if not (flags and r == 16)]  # (x16 holds NZCV around the batch: never a guest reg's)
    for a in batch:
        w = a.word
        for pos, g in a.gprs:
            if g not in gmap:
                if len(gmap) + len(consts) >= len(pool):
                    raise Unsupported('scratch exhausted')
                gmap[g] = pool[len(gmap) + len(consts)]
            w = (w & ~(31 << pos)) | (gmap[g] << pos)
        for pos, val in a.consts:
            if len(gmap) + len(consts) >= len(pool):
                raise Unsupported('scratch exhausted')
            s = pool[len(gmap) + len(consts)]
            consts.append((s, val))
            w = (w & ~(31 << pos)) | (s << pos)
        words.append(w)
    if operands:
        return _asm_operands(words, gmap, consts, vload, vstore, gload, gstore, fload, fstore, conds)

    lines = []
    ins = ['"r"(c)']
    for g, s in gmap.items():
        if g not in gload:
            continue
        off = OFF_SP if g == 'sp' else OFF_X + 8 * g
        lines.append(f'ldr x{s}, [%0, #{off}]')
    for i, (s, val) in enumerate(consts):
        ins.append(f'"r"({hx(val)})')
        lines.append(f'mov x{s}, %{len(ins) - 1}')
    for v in sorted(vload):
        lines.append(f'ldr q{v}, [%0, #{OFF_V + 16 * v}]')
    if fload:
        lines.append(f'ldr x16, [%0, #{OFF_NZCV}]')
        lines.append('msr nzcv, x16')
    lines += [f'.inst 0x{x:08x}' for x in words]
    if fstore:
        lines.append('mrs x16, nzcv')
        lines.append(f'str x16, [%0, #{OFF_NZCV}]')
    for v in sorted(vstore):
        lines.append(f'str q{v}, [%0, #{OFF_V + 16 * v}]')
    for g, s in gmap.items():
        if g not in gstore:
            continue
        off = OFF_SP if g == 'sp' else OFF_X + 8 * g
        lines.append(f'str x{s}, [%0, #{off}]')
    clob = [f'"v{v}"' for v in sorted(vload | vstore)]
    clob += [f'"x{s}"' for s in sorted(set(gmap.values()) | {s for s, _ in consts} | ({16} if flags else set()))]
    # Even dead results can change host FPSR. A batch can also access arbitrary
    # guest memory through its address registers, beyond the Cpu object.
    clob += ['"cc"', '"memory"']
    body = '\\n\\t'.join(lines)
    return f'__asm__ volatile("{body}" :: {", ".join(ins)} : {", ".join(clob)});'


def _asm_operands(words, gmap, consts, vload, vstore, gload, gstore, fload, fstore, conds):
    # The words name their registers, so each operand is a variable bound to its scratch register. Compilers promise
    # that binding only at an asm statement with the variable as an operand, and any call may change the register
    # before it: the variables live in this block only, and the flags (a helper call, after tools/flags.py) come
    # first. A W result needs no care: writing Wn clears the upper half of Xn, and the output is all of Xn.
    before, after, ins, outs = [], [], [], []
    if vload or vstore:
        ins.append('[cpu] "r"(c)')
    pack = fstore and conds is None
    if fload or pack:
        before.append('uint64_t nz_' + (' = c->nzcv;' if fload else ';'))
        if pack:
            outs.append('[nz] "+&r"(nz_)' if fload else '[nz] "=&r"(nz_)')
            after.append('c->nzcv = nz_;')
        else:
            ins.append('[nz] "r"(nz_)')
    # (not flag outputs, "=@ccgt": clang 23 can branch on one after an instruction of its own has changed the flags)
    outs += [f'[{cond.lower()}] "=&r"({var})' for cond, var in (conds or {}).items()]
    for g, s in gmap.items():
        cpu = 'c->sp' if g == 'sp' else f'c->x[{g}]'
        before.append(f'register uint64_t b{s} __asm__("x{s}"){f" = {cpu}" if g in gload else ""};')
        if g in gstore:
            # (early clobber: written before c's last use, the stores of the vector registers)
            outs.append(f'"{"+&r" if g in gload else "=&r"}"(b{s})')
            after.append(f'{cpu} = b{s};')
        else:
            ins.append(f'"r"(b{s})')
    for s, val in consts:
        before.append(f'register uint64_t b{s} __asm__("x{s}") = {hx(val)};')
        ins.append(f'"r"(b{s})')

    lines = [f'ldr q{v}, [%[cpu], #{OFF_V + 16 * v}]' for v in sorted(vload)]
    if fload:
        lines.append('msr nzcv, %[nz]')
    lines += [f'.inst 0x{w:08x}' for w in words]
    if pack:
        lines.append('mrs %[nz], nzcv')
    lines += [f'cset %w[{cond}], {cond}' for cond in map(str.lower, conds or ())]
    lines += [f'str q{v}, [%[cpu], #{OFF_V + 16 * v}]' for v in sorted(vstore)]
    clob = [f'"v{v}"' for v in sorted(vload | vstore)] + ['"cc"', '"memory"']
    body = '\\n\\t'.join(lines)
    asm = f'__asm__ volatile("{body}" : {", ".join(outs)} : {", ".join(ins)} : {", ".join(clob)});'
    return ' '.join(['{', *before, asm, *after, '}'])
