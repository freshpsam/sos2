#ifndef SOS2_ARCH_CONTEXT_H
#define SOS2_ARCH_CONTEXT_H
#include <stddef.h>
#include <stdint.h>

/* An x86 user thread's registers, in the layout arch/x86/entry.S saves and
 * restores. SOS2's syscalls are its own ABI, used only by the SDK
 * (sdk/runtime/syscall.h): INT 0x80 with the number in eax
 * (r[SYSCALL_NUMBER]), arguments in ebx, ecx, edx and esi (r[0] to r[3]) and
 * the result in ebx (r[0]), so that the shared dispatcher reads and writes the
 * same slots as on ARM and x64. */
typedef uint32_t user_reg;
/* A syscall result as wide as a register: a value, an address or USER_E*. */
typedef int32_t user_result;
#define SYSCALL_NUMBER 6

/* r: ebx, ecx, edx, esi, edi, ebp and eax; then esp, eip and eflags. */
struct user_context {
    uint32_t r[7], sp, pc, flags;
};

/* vector uses arch/arm32's codes, which the shared kernel reads (1 other
 * fault, 2 syscall, 3 instruction fetch fault, 4 data fault, 6 the
 * scheduler's timer); status is the x86 vector above its error code
 * (vector << 16 | code), address CR2 and cs the trapped code segment. */
struct cpu_trap {
    struct user_context context;
    uint32_t vector, status, address, cs;
};

/* FXSAVE's SSE and x87 state, and the base of the thread's TLS segment (GS):
 * the SDK's thread pointer, which only SYS_THREAD_TLS sets. A record never
 * saved (valid 0, as new threads' are) restores the reset state: MXCSR
 * 0x1F80, x87 control word 0x37F, every register zero, so nothing passes
 * between threads (arch/x86/cpu.c). */
struct user_runtime {
    _Alignas(16) unsigned char fxsave[512];
    uint32_t thread_pointer, valid;
};

_Static_assert(sizeof(struct user_context) == 40, "assembly context size");
_Static_assert(offsetof(struct user_context, sp) == 28, "assembly user SP");
_Static_assert(offsetof(struct user_context, pc) == 32, "assembly PC");
_Static_assert(offsetof(struct user_context, flags) == 36, "assembly flags");
_Static_assert(sizeof(struct cpu_trap) == 56, "assembly trap size");
_Static_assert(sizeof(struct user_runtime) == 528, "assembly runtime size");

/* Designated initializers for a new user thread's context, after any .r:
 * interrupts on, and the stack as a call leaves it (4 below a 16-byte
 * boundary), which compiled code's aligned SSE stack slots rely on. */
#define USER_CONTEXT_FIELDS(entry, stack) .sp = (stack) - 4, .pc = (entry), .flags = 0x202

/* A user entry point: any address. */
static inline int arch_user_entry_valid(user_reg entry) { return (void)entry, 1; }

/* Whether the trap interrupted user mode (CPL 3). */
static inline int arch_trap_from_user(const struct cpu_trap *trap) { return (trap->cs & 3) == 3; }

/* The x86 vector the trap came through. */
static inline unsigned arch_trap_vector(const struct cpu_trap *trap) { return trap->status >> 16; }

/* Whether a page fault (vector 3 or 4) found no present entry: its error
 * code's P and RSVD bits clear. A lazy page's first touch is one
 * (kernel/memory/vm.h). */
static inline int arch_trap_unmapped(const struct cpu_trap *trap) {
    return (trap->vector == 3 || trap->vector == 4) && !(trap->status & 9);
}

/* IRET returns to any stack. */
static inline void arch_user_stack_check(struct user_context *) {}

/* The words kernel_switch (arch/x86/entry.S) pops: edi, esi, ebx, ebp and
 * the return address, which leaves the stack as a call does. */
enum { KERNEL_FRAME_WORDS = 6, KERNEL_FRAME_PC = 4 };

#define ELF_MACHINE 3 /* EM_386 */
#endif
