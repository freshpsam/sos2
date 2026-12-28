#ifndef SOS2_ARCH_CONTEXT_H
#define SOS2_ARCH_CONTEXT_H
#include <stddef.h>
#include <stdint.h>

/* An AArch32 user thread's registers, in the layout arch/arm32/entry.S saves
 * and restores. CPSR is never supplied by a syscall. Syscalls take their
 * number in r[SYSCALL_NUMBER], arguments in r[0] to r[3], and return in r[0]. */
typedef uint32_t user_reg;
/* A syscall result as wide as a register: a value, an address or USER_E*. */
typedef int32_t user_result;
#define SYSCALL_NUMBER 7

struct user_context {
    uint32_t r[13], sp, lr, pc, cpsr;
};

struct cpu_trap {
    struct user_context context;
    uint32_t vector, status, address;
};

/* thread_pointer is TPIDRURO, the SDK's TLS pointer; tls is TPIDRURW. */
struct user_runtime {
    uint64_t d[32];
    uint32_t fpscr, tls, thread_pointer, padding;
};

_Static_assert(sizeof(struct cpu_trap) == 80, "assembly trap size");
_Static_assert(offsetof(struct user_context, sp) == 52, "assembly user SP");
_Static_assert(offsetof(struct user_context, pc) == 60, "assembly PC");
_Static_assert(offsetof(struct user_context, cpsr) == 64, "assembly CPSR");

/* Designated initializers for a new user thread's context, after any .r:
 * user mode, asynchronous aborts and FIQs masked, in the instruction set the
 * entry selects, as BX does: Thumb when its bit 0 is set (the SDK's code is
 * Thumb-2), ARM otherwise. */
#define USER_CONTEXT_FIELDS(entry, stack) \
    .sp = (stack), .pc = (entry) & ~1u, .cpsr = 0x150u | ((entry) & 1u) << 5

/* A user entry point: an ARM instruction's word, or a Thumb one's halfword
 * with bit 0 set. */
static inline int arch_user_entry_valid(user_reg entry) { return (entry & 3) != 2; }

/* Whether an abort (vector 3 or 4) found no translation: the short
 * descriptors' fault status 5, a section's, or 7, a page's (DFSR/IFSR bits
 * 10 and 3:0). A lazy page's first touch is one (kernel/memory/vm.h). */
static inline int arch_trap_unmapped(const struct cpu_trap *trap) {
    uint32_t fault = (trap->status & 15) | (trap->status >> 6 & 16);
    return (trap->vector == 3 || trap->vector == 4) && (fault == 5 || fault == 7);
}

/* Whether the trap interrupted user mode. */
static inline int arch_trap_from_user(const struct cpu_trap *trap) {
    return (trap->context.cpsr & 31) == 16;
}

/* An exception returns to any stack. */
static inline void arch_user_stack_check(struct user_context *) {}

/* The words kernel_switch (arch/arm32/entry.S) pops: r4-r11, r12 (alignment)
 * and pc. */
enum { KERNEL_FRAME_WORDS = 10, KERNEL_FRAME_PC = 9 };

#define ELF_MACHINE 40 /* EM_ARM */
#endif
