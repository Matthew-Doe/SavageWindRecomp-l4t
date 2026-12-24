// Standalone Linux/AArch64 harness for test_simd.py --asm-program. Freestanding
// so the test doesn't need the build machine's libc, loader or any data files.
#include "cpu.h"

struct Test { GuestFn ref, run; uint32_t words[8]; };
extern const struct Test tests[];

static uint64_t fixture[256] __attribute__((section(".fixture"), aligned(16)));
static uint64_t original[256], expected[256];
static Cpu ref, got;

// Values the compiler keeps in registers across a batch, more than there are registers. A register the batch changes
// and the asm does not declare would lose one.
typedef uint64_t V2 __attribute__((vector_size(16)));
static volatile uint64_t live_x[28];
static volatile V2 live_v[32];
static int live_bad;
#define ROW4(M, i) M(i##0) M(i##1) M(i##2) M(i##3)
#define ROW8(M, i) ROW4(M, i) M(i##4) M(i##5) M(i##6) M(i##7)
#define LOAD_X(i) uint64_t lx##i = live_x[0##i];
#define LOAD_V(i) V2 lv##i = live_v[0##i];
#define DIFF_X(i) | (lx##i ^ live_x[0##i])
#define DIFF_V(i) | (lv##i ^ live_v[0##i])
#define ALL_X(M) ROW8(M, 0) ROW8(M, 1) ROW8(M, 2) ROW4(M, 3)
#define ALL_V(M) ROW8(M, 0) ROW8(M, 1) ROW8(M, 2) ROW8(M, 3)
#define LIVE_LOAD ALL_X(LOAD_X) ALL_V(LOAD_V)
#define LIVE_CHECK {                                                                       \
    uint64_t dx = 0 ALL_X(DIFF_X);                                                         \
    V2 dv = (V2){0, 0} ALL_V(DIFF_V);                                                      \
    live_bad = (dx | dv[0] | dv[1]) != 0;                                                  \
}

static uint64_t random64(void) {
    static uint64_t state = SEED ? SEED : 1;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

static void say(const char *s) {
    uint64_t n = 0;
    while (s[n]) n++;
    register uint64_t fd __asm__("x0") = 1;
    register const char *buf __asm__("x1") = s;
    register uint64_t len __asm__("x2") = n;
    register uint64_t nr __asm__("x8") = 64;  // write
    __asm__ volatile("svc #0" : "+r"(fd) : "r"(buf), "r"(len), "r"(nr) : "memory", "cc");
}

static void number(uint32_t x, int base) {
    char buf[12] = {};
    int i = 11;
    do {
        buf[--i] = "0123456789abcdef"[x % base];
        x /= base;
    } while (x);
    say(buf + i);
}

static int compare(int *index) {
    for (int i = 0; i < 32; i++) {
        *index = i;
        if (ref.v[i] != got.v[i]) return 1;
        if (ref.x[i] != got.x[i]) return 2;
    }
    *index = 0;
    if (ref.sp != got.sp) return 3;
    if (ref.nzcv != got.nzcv) return 4;
    if (ref.fpsr != got.fpsr) return 5;
    for (int i = 0; i < 256; i++) {
        *index = i;
        if (fixture[i] != expected[i]) return 6;
    }
    return 0;
}

// Start both runs with identical guest state, but never inherit the reference
// result in a host register that the lifted code forgot to load.
static int trial(const struct Test *t, int iteration, int *index) {
    for (int i = 0; i < 32; i++) {
        ref.x[i] = got.x[i] = random64();
        __uint128_t hi = random64();
        ref.v[i] = got.v[i] = (hi << 64) | random64();
    }
    ref.sp = got.sp = (uintptr_t)&fixture[96];   // (8 instructions move each by 64 bytes at most, over 64 more)
    ref.x[5] = got.x[5] = (uintptr_t)&fixture[160];
    for (int i = 0; i < 28; i++) live_x[i] = random64();
    for (int i = 0; i < 32; i++) live_v[i] = (V2){random64(), random64()};
    live_bad = 0;
    ref.x[6] = got.x[6] = random64() & 3;
    ref.nzcv = got.nzcv = random64() & 0xf0000000;
    uint64_t fpcr = iteration ? random64() & 0x07c00000 : 0;
    uint64_t fpsr = iteration & 1 ? random64() & 0x0800009f : 0;
    for (int i = 0; i < 256; i++) original[i] = fixture[i] = random64();

    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);
    t->ref(&ref);
    ref.fpsr = rt_get_fpsr();
    for (int i = 0; i < 256; i++) {
        expected[i] = fixture[i];
        fixture[i] = original[i];
    }
    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);
    __asm__ volatile(
        "movi v0.16b, #0; movi v1.16b, #0; movi v2.16b, #0; movi v3.16b, #0\n\t"
        "movi v4.16b, #0; movi v5.16b, #0; movi v6.16b, #0; movi v7.16b, #0\n\t"
        "movi v8.16b, #0; movi v9.16b, #0; movi v10.16b, #0; movi v11.16b, #0\n\t"
        "movi v12.16b, #0; movi v13.16b, #0; movi v14.16b, #0; movi v15.16b, #0\n\t"
        "movi v16.16b, #0; movi v17.16b, #0; movi v18.16b, #0; movi v19.16b, #0\n\t"
        "movi v20.16b, #0; movi v21.16b, #0; movi v22.16b, #0; movi v23.16b, #0\n\t"
        "movi v24.16b, #0; movi v25.16b, #0; movi v26.16b, #0; movi v27.16b, #0\n\t"
        "movi v28.16b, #0; movi v29.16b, #0; movi v30.16b, #0; movi v31.16b, #0\n\t"
        "mov x9, #0; mov x10, #0; mov x11, #0; mov x12, #0; mov x13, #0\n\t"
        "mov x14, #0; mov x15, #0; mov x16, #0; mov x17, #0; msr nzcv, xzr"
        ::: "v0","v1","v2","v3","v4","v5","v6","v7","v8","v9","v10","v11","v12","v13","v14","v15",
            "v16","v17","v18","v19","v20","v21","v22","v23","v24","v25","v26","v27","v28","v29","v30","v31",
            "x9","x10","x11","x12","x13","x14","x15","x16","x17","cc","memory");
    t->run(&got);
    got.fpsr = rt_get_fpsr();
    *index = 0;
    return live_bad ? 7 : compare(index);
}

static int check(void) {
    static const char *fields[] = {"", "v", "x", "sp", "nzcv", "fpsr", "memory word ", "live values"};
    for (int i = 0; i < NTESTS + NMUTATIONS + NCLOBBERS; i++) {
        const struct Test *t = &tests[i];
        int detected = 0;
        for (int k = 0; k < CASES; k++) {
            int index, diff = trial(t, k, &index);
            if (i >= NTESTS && (i < NTESTS + NMUTATIONS ? diff == 1 && index == 0 : diff == 7)) {
                detected = 1;
                break;
            }
            if (!diff) continue;
            say("FAIL test "); number(i, 10); say(" case "); number(k, 10);
            say(" mismatch in "); say(fields[diff]);
            if (diff <= 2 || diff == 6) number(index, 10);
            say(" for");
            for (int j = 0; j < 8 && t->words[j]; j++) {
                say(" "); number(t->words[j], 16);
            }
            say("\n");
            return 1;
        }
        if (i >= NTESTS && !detected) {
            say("FAIL missed bad copy of "); number(t->words[0], 16); say("\n");
            return 1;
        }
    }
    say("PASS "); number(NTESTS * CASES, 10); say(" cases and ");
    number(NMUTATIONS, 10); say(" missing-read and ");
    number(NCLOBBERS, 10); say(" missing-clobber self-checks\n");
    return 0;
}

__attribute__((noreturn)) void _start(void) {
    register uint64_t status __asm__("x0") = check();
    register uint64_t nr __asm__("x8") = 93;  // exit
    __asm__ volatile("svc #0" :: "r"(status), "r"(nr) : "memory");
    __builtin_unreachable();
}
