// The harness of tools/test_locals_asm.py. The two translations are compiled separately from it, so clang can't see
// through the runtime calls.
#include "test_locals_asm.h"

extern const GuestFn plain_fn_ptrs[], fn_ptrs[], broken[];
extern const uint64_t fn_addrs[];
extern const int fn_count, first_test, mutations[], mutation_count;
static const GuestFn *dispatch;
volatile int g_fnprof;
uint8_t g_fnhook[FNHOOK_SIZE];
int fnprof_hit(Cpu *c, uint64_t addr) { return 0; }

static void say(const char *s) {
    uint64_t n = 0;
    while (s[n]) n++;
    register uint64_t fd __asm__("x0") = 1;
    register const char *buf __asm__("x1") = s;
    register uint64_t len __asm__("x2") = n;
    register uint64_t nr __asm__("x8") = 64;
    __asm__ volatile("svc #0" : "+r"(fd) : "r"(buf), "r"(len), "r"(nr) : "memory", "cc");
}

static void number(uint64_t x) {
    char buf[24];
    int i = sizeof buf - 1;
    buf[i] = 0;
    do {
        buf[--i] = '0' + x % 10;
        x /= 10;
    } while (x);
    say(buf + i);
}

static __attribute__((noreturn)) void finish(int code) {
    register uint64_t status __asm__("x0") = code;
    register uint64_t nr __asm__("x8") = 93;
    __asm__ volatile("svc #0" :: "r"(status), "r"(nr) : "memory");
    __builtin_unreachable();
}

// AAPCS64 preserved GPRs, SP, return address and the low halves of V8-V15.
__asm__(
    ".text\n.global setjmp\nsetjmp:\n"
    "stp x19,x20,[x0]; stp x21,x22,[x0,#16]; stp x23,x24,[x0,#32]\n"
    "stp x25,x26,[x0,#48]; stp x27,x28,[x0,#64]; stp x29,x30,[x0,#80]\n"
    "mov x2,sp; str x2,[x0,#96]\n"
    "stp d8,d9,[x0,#112]; stp d10,d11,[x0,#128]; stp d12,d13,[x0,#144]; stp d14,d15,[x0,#160]\n"
    "mov w0,wzr; ret\n"
    ".global longjmp\nlongjmp:\n"
    "ldp x19,x20,[x0]; ldp x21,x22,[x0,#16]; ldp x23,x24,[x0,#32]\n"
    "ldp x25,x26,[x0,#48]; ldp x27,x28,[x0,#64]; ldp x29,x30,[x0,#80]\n"
    "ldr x2,[x0,#96]; mov sp,x2\n"
    "ldp d8,d9,[x0,#112]; ldp d10,d11,[x0,#128]; ldp d12,d13,[x0,#144]; ldp d14,d15,[x0,#160]\n"
    "mov w0,w1; ret\n");

static jmp_buf slot, trap;
static uint64_t saved;
jmp_buf *rt_setjmp_slot(Cpu *c, uint64_t gbuf) { saved = gbuf; return &slot; }
void hle_longjmp(Cpu *c) {
    if (c->x[0] != saved) { say("FAIL longjmp buffer\n"); finish(2); }
    uint32_t val = c->x[1];
    for (int r = 19; r <= 30; r++) c->x[r] = LD64(saved + 8 * (r - 19));
    c->x[2] = c->sp = LD64(saved + 0x68);
    (void)subs32(c, val, 0);
    c->x[0] = val ? val : 1;
    longjmp(slot, 1);
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) { c->pc = pc; longjmp(trap, 1); }
void rt_udf(Cpu *c, uint64_t pc) { c->pc = pc; longjmp(trap, 2); }
void rt_dispatch(Cpu *c) {
    for (int i = 0; i < fn_count; i++) if (fn_addrs[i] == c->pc) return dispatch[i](c);
    say("FAIL dispatch\n");
    finish(2);
}
void rt_loop_preempt(Cpu *c) { c->tpidr++; }
void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    c->x[0] += 3 * c->x[19] + c->x[1];
    c->x[1] = c->x[20] ^ c->x[2];
    c->x[7] = c->x[28] + 1;
    c->x[21]++;
}
void rt_test_patch(Cpu *c) {
    c->x[0] = c->x[3] + c->x[19] + (c->nzcv >> 28);
    c->x[9] = c->x[0] ^ c->x[4];
    c->nzcv ^= 0x20000000;
}

static uint64_t random64(void) {
    static uint64_t state = SEED ? SEED : 1;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

static struct {
    Cpu ref, got;
    uint64_t probe[4];
} state __attribute__((section(".fixture")));
static uint64_t stack[128], original[128], expected[128];

static __attribute__((noinline)) void run(Cpu *c, GuestFn fn, uint64_t fpcr, uint64_t fpsr) {
    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);
    if (!setjmp(trap)) fn(c);
    c->fpsr = rt_get_fpsr();
    c->fpcr = rt_get_fpcr();
}

static int trial(int i, GuestFn fn, int k) {
    Cpu *a = &state.ref, *b = &state.got;
    uint64_t *p = (uint64_t *)a, *q = (uint64_t *)b;
    for (int j = 0; j < sizeof(Cpu) / 8; j++) p[j] = q[j] = random64();
    a->x[14] = b->x[14] = (uintptr_t)state.probe;
    a->sp = b->sp = (uintptr_t)&stack[64];
    a->nzcv = b->nzcv = random64() & 0xf0000000;
    a->preempt = b->preempt = k & 1;
    for (int j = 0; j < 128; j++) original[j] = stack[j] = random64();
    uint64_t fpcr = k ? random64() & 0x07c00000 : 0, fpsr = random64() & 0x0800009f;
    dispatch = plain_fn_ptrs;
    run(a, dispatch[i], fpcr, fpsr);
    for (int j = 0; j < 128; j++) { expected[j] = stack[j]; stack[j] = original[j]; }
    dispatch = fn_ptrs;
    run(b, fn, fpcr, fpsr);
    a->nzcv = b->nzcv = 0;  // (a return leaves none: docs/RECOMP-LOCALS.md)
    for (int j = 0; j < sizeof(Cpu) / 8; j++) if (p[j] != q[j]) return 8 * j;
    for (int j = 0; j < 128; j++) if (stack[j] != expected[j]) return sizeof(Cpu) + 8 * j;
    return -1;
}

__attribute__((noreturn)) void _start(void) {
    for (int i = first_test; i < fn_count; i++) {
        for (int k = 0; k < CASES; k++) {
            int diff = trial(i, fn_ptrs[i], k);
            if (diff >= 0) {
                say("FAIL function "); number(i); say(" case "); number(k);
                say(" offset into Cpu + stack "); number(diff); say("\n");
                finish(1);
            }
        }
    }
    for (int j = 0; j < mutation_count; j++) {
        int found = 0;  // (one set of random flags can hide a missing one)
        for (int k = 0; k < 32 && !found; k++) found = trial(mutations[j], broken[j], k) >= 0;
        if (!found) {
            say("FAIL missed mutation "); number(j); say("\n");
            finish(1);
        }
    }
    say("PASS "); number((fn_count - first_test) * CASES); say(" cases and ");
    number(mutation_count); say(" missing-sync checks\n");
    finish(0);
}
