// Freestanding setjmp used by both the generated functions and their harness.
#include "cpu.h"

typedef uint64_t jmp_buf[22];
int setjmp(jmp_buf) __attribute__((returns_twice));
void longjmp(jmp_buf, int) __attribute__((noreturn));
