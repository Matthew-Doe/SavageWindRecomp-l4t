// Replace guest pages while other threads run. The range is read-only from the copy to the remap. A thread that
// writes to it meanwhile faults, waits in the signal handler and repeats its store on the new pages. Linux only.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#ifdef __linux__
#include <sys/uio.h>
#endif

#ifdef SW_LANDFALL_BUILD
// One range at a time. Between begin and end only copy, map and unmap: a faulting thread may hold any lock, also
// malloc's. End does not restore write access, since the caller has put new pages there.
bool guest_swap_begin(uintptr_t addr, size_t bytes);
void guest_swap_end(void);
// Hold off swaps, for a reader of /proc/self/maps.
void guest_swap_block(void);
void guest_swap_unblock(void);
// Give each page its own memory, as a write would, without changing it: adds zero atomically, so no store of another
// thread is lost. False when a page cannot be written. Never use it on device memory, see landfall_memory.h.
bool guest_swap_touch(uintptr_t addr, size_t pages);
// From the SIGSEGV handler: true when the access should be repeated.
bool guest_swap_fault(uintptr_t addr);
// pread into guest memory. The kernel reports a swapped range as EFAULT or a short read instead of waiting.
ssize_t guest_swap_pread(int fd, void *dst, size_t bytes, off_t off);
// Write a reply into guest memory without a fault when it is bad. process_vm_writev looks up the pages and then writes
// to them without the mapping, so read-only protection does not stop it. Swaps have to wait.
ssize_t guest_swap_writev(const struct iovec *from, const struct iovec *to, size_t to_count);
#else
#include <unistd.h>
#define guest_swap_pread pread
#define guest_swap_writev(from, to, to_count) process_vm_writev(getpid(), from, 1, to, to_count, 0)
#endif
