/**
 * Xbox Static Recompilation - Runtime Type Definitions
 *
 * Type definitions and helper macros used by mechanically translated
 * x86 -> C code. Each original x86 function is translated to a C
 * function that uses these types and macros.
 *
 * This is a reusable template for ANY Xbox game. Game-specific
 * customization should go in separate headers.
 *
 * Memory model:
 *   Xbox data sections are mapped to their original VAs via
 *   CreateFileMapping + MapViewOfFileEx (see xbox_memory.h).
 *   Recompiled code accesses globals via pointer casts, e.g.:
 *     *(uint32_t*)0x003B2360
 *
 * Register model:
 *   Volatile registers (eax, ecx, edx, esp) are global variables,
 *   matching real x86 behavior where these registers are shared
 *   across all code. This enables correct argument passing via the
 *   simulated stack and return value communication via eax.
 *
 *   Callee-saved registers (ebx, esi, edi) are also global because
 *   callers pass implicit parameters through them (e.g. 'this' via
 *   esi in thiscall). The callee-save contract is enforced by
 *   PUSH32/POP32 instructions in the generated code, not by C local
 *   variable scoping.
 *
 *   ebp is NOT global - it stays local in each function because many
 *   FPO (Frame Pointer Omission) functions use it as scratch without
 *   save/restore. For SEH functions, g_seh_ebp bridges the gap.
 *
 * Calling convention:
 *   All translated functions are void(void). Arguments are passed
 *   on the simulated Xbox stack (via push instructions before call).
 *   Return values are communicated through g_eax.
 *   The call instruction pushes the real guest return address (the VA of
 *   the instruction after the call); ret discards it with esp += 4.
 *   The value is never used to transfer control -- control flow is C
 *   call/return -- but it must be correct because guest code reads it
 *   (__SEH_prolog's scope table, _alloca probes, "mov eax, [esp]").
 */

#ifndef RECOMP_TYPES_H
#define RECOMP_TYPES_H

/* First: under RECOMP_CTX_REG it declares a global register variable, which
 * has to precede every function definition in the translation unit. */
#include "platform/recomp_hostctx.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>
/* math.h is load-bearing, and its absence was invisible.
 *
 * The lifter emits sqrt() and fabs() for fsqrt/fabs -- 146 of them in one of
 * Halo's nine chunks alone -- and now sin/cos/tan/atan2/log2/exp2/fmod for the
 * x87 transcendentals. With no declaration in scope, C89 implicit declaration
 * makes every one of them return `int`: the caller reads EAX instead of XMM0 and
 * gets garbage, then converts that garbage to double. Vector normalisation is
 * 1/sqrt(x), so this corrupts every matrix the title builds.
 *
 * Nothing reported it because generated code is compiled with /w (see the game
 * CMakeLists) -- MSVC's C4013 was emitted and discarded. Same failure as the
 * missing stdlib.h in kernel_bridge.c, in a hotter path. */
#include <math.h>
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

/* MSVC's __forceinline -> gcc/clang equivalent on POSIX. */
#if !defined(_MSC_VER) && !defined(__forceinline)
#define __forceinline inline __attribute__((always_inline))
#endif

/* Guest debug output: INT 2D, the Xbox kernel debug trap.
 *
 * eax selects the service, ecx carries its argument. Service 1 prints the
 * ANSI_STRING ecx points at -- what OutputDebugStringA compiles to. The int3
 * that always follows is the slide byte the kernel steps over, so the lifter
 * emits nothing for it; lifting it to __debugbreak() terminated the process
 * with STATUS_BREAKPOINT the first time a title tried to print. */
void recomp_debug_service(uint32_t service, uint32_t arg_va);

/* MSVC's __debugbreak() intrinsic -> gcc/clang equivalent.
 * The auto-generated code emits __debugbreak for x86 INT 3 instructions.
 * !defined(__debugbreak) is not enough on its own: MinGW declares __debugbreak
 * as a function, not a macro, so that test passes and the macro is defined
 * anyway. Any windows.h reaching this TU afterwards then fails to declare it.
 * Excluding _WIN32 outright leaves the SDK's own int3 intrinsic in place. */
#if !defined(_MSC_VER) && !defined(_WIN32) && !defined(__debugbreak)
#define __debugbreak() __builtin_trap()
#endif

/* ================================================================
 * Memory offset
 * ================================================================ */

/**
 * Memory offset from Xbox VA to actual mapped address.
 * When Xbox memory is mapped at the original address (0x00010000),
 * this is 0 and the MEM macros are simple identity casts.
 * When mapped elsewhere, this adjusts all memory accesses.
 *
 * Set once during memory initialization, then read-only.
 */
extern ptrdiff_t g_xbox_mem_offset;

/* Bounds of the title's executable sections, filled in by
 * xbox_MemoryLayoutInit from the XBE's own section table. Zero means "not
 * loaded yet", which RECOMP_ICALL_IS_CODE treats as allow.
 *
 * These replace a hardcoded 0x00400000 cutoff that was only ever right for one
 * title -- see the comment where they are defined in xbox_memory_layout.c. */
/* --force-return: read once at startup, so the check at each forced ret is a
 * load rather than a getenv. Zero unless RECOMP_FORCE_RETURN is set, which is
 * what lets a build carrying forced functions behave normally by default. */
extern int g_force_return;

extern uint32_t g_xbox_code_lo;
extern uint32_t g_xbox_code_hi;

/* Is this indirect-call target plausibly code?
 *
 * Synthetic kernel thunks live at 0xFE0000xx and are dispatched by
 * recomp_lookup_kernel, so they are always allowed. Everything else has to lie
 * inside an executable section of the loaded title. A target that fails this is
 * a garbage pointer that reached a call site, and calling it would be worse
 * than dropping it. */
#define RECOMP_ICALL_IS_CODE(_va) \
    ((_va) >= 0xFE000000u || g_xbox_code_hi == 0u || \
     ((_va) >= g_xbox_code_lo && (_va) < g_xbox_code_hi))

/* ================================================================
 * Global registers
 * ================================================================ */

/**
 * Volatile x86 registers (caller-saved):
 *   eax - return values, general accumulator
 *   ecx - 'this' pointer for thiscall, loop counter
 *   edx - high dword of multiply/divide, general
 *   esp - stack pointer (initialized to top of Xbox stack)
 *
 * Callee-saved x86 registers (also global):
 *   ebx, esi, edi - global because callers pass implicit parameters
 *   through them. The callee-save contract is enforced by generated
 *   PUSH32/POP32 instructions.
 *
 * NOT global: ebp - stays local in each function because FPO
 * functions use it as scratch. For SEH, g_seh_ebp bridges the gap.
 */
/* Per-thread register state.
 *
 * These started as plain globals, which works exactly as long as one thread
 * runs recompiled code. Halo is the first title to create real workers (its
 * cache/file loader), and the runtime papered over that by running every worker
 * synchronously inside PsCreateSystemThreadEx -- so a worker that blocks
 * waiting for work never returns and startup deadlocks.
 *
 * On hardware each thread has its own register set, so model it that way.
 * Thread-local costs an indirection per access; a deadlock costs the title. */
#if defined(_MSC_VER)
#  define RECOMP_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define RECOMP_TLS __thread
#else
#  define RECOMP_TLS _Thread_local
#endif

#ifndef RECOMP_CTX_REG
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
#endif
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
#endif

/* x87 stack. Per-thread for the same reason the integer registers are:
 * arguments are passed in st(0)/st(1) across call boundaries. */
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS double g_fp_stack[8];
#endif
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS int g_fp_top;
#endif

/**
 * SEH frame pointer bridge.
 *
 * __SEH_prolog sets up ebp for the caller, but since ebp is a local
 * variable in each function, the caller can't see the prolog's change.
 * The prolog writes g_seh_ebp, and the caller reads it after the call.
 * Similarly, __SEH_epilog reads g_seh_ebp at entry and writes it at exit.
 */
/* Linear base of the fs segment: where the fake TIB lives. Generated code
 * adds this to every fs-relative address, so page zero stays unmapped and a
 * null dereference faults instead of hitting the TIB. Must match
 * XBOX_FS_BASE in src/kernel/xbox_memory_layout.h.
 *
 * Per-thread, because a TIB is. fs:[0] is the SEH chain head and fs:[4]
 * reaches the CRT's per-thread data, so a single shared base makes every
 * guest thread the same thread as far as the CRT is concerned. */
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS uint32_t g_fs_base;
#endif
#define XBOX_FS_BASE g_fs_base

#ifndef RECOMP_CTX_REG
extern RECOMP_TLS uint32_t g_seh_ebp;
#endif

/* ---- non-local jumps (setjmp / longjmp) --------------------------------
 *
 * A recompiled function is a real C function, so restoring the guest esp is
 * only half of a longjmp: the abandoned frames are still on the native stack,
 * and control returns into them once the resume point finishes. Pairing each
 * guest jmp_buf with a native one -- taken at the setjmp call site, the only
 * place a native setjmp is valid -- makes the guest jump a native jump, so the
 * frames actually unwind.
 *
 * recomp_setjmp_slot() returns the native buffer for a guest jmp_buf address,
 * allocating one on first use. recomp_guest_longjmp() restores the guest
 * registers the CRT's longjmp would and jumps; it returns 0, without jumping,
 * for a buffer that has no native counterpart, leaving the caller to fall back
 * to the guest's own longjmp.
 */
/* Atomic read-modify-write, for the lock-prefixed instructions.
 *
 * "lock xadd" and "lock cmpxchg" are what InterlockedIncrement and
 * InterlockedCompareExchange compile to, so they carry a title's reference
 * counts and its lock-free lists. They used to lift to a TODO comment, which
 * meant a refcount that never moved and a compare-and-swap that never swapped
 * -- harmless while every guest thread ran synchronously, and not once the
 * runtime began spawning real ones.
 *
 * Genuinely atomic, not merely correct in isolation: the guest's own threads
 * now run on real host threads, so a read-modify-write that races is exactly
 * the bug these instructions exist to prevent.
 */
#if defined(_MSC_VER)
#include <intrin.h>
#define RECOMP_ATOMIC_ADD32(p, v)     ((uint32_t)_InterlockedExchangeAdd((volatile long *)(p), (long)(v)))
#define RECOMP_ATOMIC_CAS32(p, cmp, val)     ((uint32_t)_InterlockedCompareExchange((volatile long *)(p),                                            (long)(val), (long)(cmp)))
#else
#define RECOMP_ATOMIC_ADD32(p, v)     ((uint32_t)__sync_fetch_and_add((volatile uint32_t *)(p), (uint32_t)(v)))
#define RECOMP_ATOMIC_CAS32(p, cmp, val)     ((uint32_t)__sync_val_compare_and_swap((volatile uint32_t *)(p),                                            (uint32_t)(cmp), (uint32_t)(val)))
#endif

#include <setjmp.h>
jmp_buf *recomp_setjmp_slot(uint32_t buf_va);
int recomp_guest_longjmp(uint32_t buf_va, uint32_t value);
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS uint32_t g_ebp;
#endif

/* EFLAGS.DF, and the signed step the string instructions take because of it.
 *
 * `cld`/`std` used to lift to a comment and every string instruction stepped
 * forwards regardless. That is right almost everywhere -- DF is 0 by ABI and
 * the compiler restores it -- but MSVC's strrchr is `std; repne scasb` from
 * the terminator backwards, so it scanned forwards off the end of the string
 * and returned a pointer into whatever followed. The Xbox Dashboard uses it to
 * split "y:\default.xip" into a mount path; with strrchr wrong the archive
 * registered itself under its own full filename, no resource in it could ever
 * be found by name, and the dashboard rebooted rather than showing a UI.
 * memmove's overlapping case is the same instruction and the same bug.
 */
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS int g_df;
#endif
#define RECOMP_DF_STEP(n) (g_df ? -(int32_t)(n) : (int32_t)(n))

/* x87 control and status. Thread-local for the same reason the x87 stack
   above is: one guest routine can lift to several C functions, so a compare
   and the FNSTSW that reads it can land in different bodies, and the control
   word has to survive a call. (g_fp_stack/g_fp_top are declared above.) */
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS uint16_t g_fp_control_word;
#endif
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS int g_fp_cmp;
#endif
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS uint16_t g_fp_cc;
#endif
/* x87 precision control (control word bits 8-9). The stack is double-backed,
 * which matches PC=53 and is close enough for PC=64, but PC=24 -- what the
 * Xbox runs with -- rounds every arithmetic result to float. A title that
 * compares a freshly computed value against the same value stored as a float
 * relies on that: Burnout 3's sorted draw list re-inserts a node by walking
 * while `v > next` / `v < prev`, and with v left at double precision it sits
 * between its own stored copy and a neighbour and walks back and forth
 * forever, which froze every race at the start line.
 *
 * PC narrows the significand only; the exponent keeps the register's range.
 * So a plain (float) cast is right only inside float's range -- outside it,
 * it would turn a large intermediate into inf (and inf*0 into NaN) or flush a
 * tiny one to 0, where the x87 carries on. Those go the long way. */
static __attribute__((noinline, unused)) double recomp_fp_round24_slow(double x) {
    double ax = fabs(x);
    int e;
    if ((ax <= 3.4028234663852886e38 && ax >= 1.1754943508222875e-38) || ax == 0.0
        || x != x || ax == INFINITY)
        return (double)(float)x;
    x = frexp(x, &e);                      /* |x| in [0.5, 1): float-exact range */
    return ldexp((double)(float)x, e);
}
/* The common case first: when the value rounded to float is a normal float
 * (biased exponent 1..254), that rounding is exactly PC=24's. Zero,
 * subnormals, values outside float's range, inf and NaN take the careful
 * path above. */
static inline __attribute__((always_inline)) double recomp_fp_round24(double x) {
    float f = (float)x;
    uint32_t b;
    __builtin_memcpy(&b, &f, 4);
    if (__builtin_expect(((b >> 23) & 0xFFu) - 1u < 0xFEu, 1))
        return (double)f;
    return recomp_fp_round24_slow(x);
}
#if defined(RECOMP_ABI_CHECK) && defined(RECOMP_FPC_SURVEY)
/* b29 survey (desktop): which functions do x87 arithmetic at a precision
 * other than 24 bits, and which get a result single precision would not
 * reproduce (outside float's range). */
void recomp_fpc_note(const char *fn, int kind, double x);
static inline __attribute__((always_inline)) double recomp_fp_pc_chk(double x, unsigned cw, const char *fn)
{
    double r;
    if (__builtin_expect((cw & 0x300u) != 0, 0)) { recomp_fpc_note(fn, 1, x); return x; }
    r = recomp_fp_round24(x);
    if (__builtin_expect((double)(float)x != r, 0) && x == x) recomp_fpc_note(fn, 2, x);
    return r;
}
#define RECOMP_FP_PC(x) recomp_fp_pc_chk((x), g_fp_control_word, __func__)
#elif defined(__arm__) && defined(RECOMP_FP_NARROW) && !defined(RECOMP_ABI_CHECK)
/* b29: at PC=24 an x87 result is its exact value rounded to a 24-bit
 * significand -- which, for a result inside float's range, is the IEEE
 * single-precision result. Written as a round trip through float, GCC turns
 * an operation on float operands into the float operation itself (double
 * holds the exact product, sum or quotient of two floats closely enough
 * that rounding twice is rounding once), and a chain of them stays in
 * single precision with no conversions, no move to the core and no branch.
 * What it gives up: a result beyond float's range is inf or a subnormal
 * where the x87 keeps the extra exponent bits (the desktop survey,
 * RECOMP_FPC_SURVEY, counts how often the game does that). Functions that
 * run at 53- or 64-bit precision (the CRT's) keep the exact form,
 * RECOMP_FP_PCX (b29_patch.py). */
#define RECOMP_FP_PC(x) ((double)(float)(x))
#define RECOMP_FP_PCX(x) (__builtin_expect((g_fp_control_word & 0x300u) != 0, 0) ? (double)(x) : recomp_fp_round24(x))
#else
#define RECOMP_FP_PC(x) (__builtin_expect((g_fp_control_word & 0x300u) != 0, 0) ? (double)(x) : recomp_fp_round24(x))
#endif
#ifndef RECOMP_FP_PCX
#define RECOMP_FP_PCX(x) RECOMP_FP_PC(x)
#endif
/* b29 (b29_patch.py): the hot functions' x87 arithmetic at PC=24 as a round
 * trip through float -- GCC makes an operation on float operands the float
 * operation itself, and a chain of them stays in single precision. Exactly
 * the x87's result inside float's range; beyond it, inf or a subnormal where
 * the x87 keeps extra exponent bits (functions the desktop survey saw do
 * that stay exact). Each such function checks the control word on entry and
 * runs its exact copy (NAME_pcx, RECOMP_FP_PCX) when it is not 24-bit. The
 * survey build checks these too. */
#if defined(RECOMP_ABI_CHECK) && defined(RECOMP_FPC_SURVEY)
#define RECOMP_FP_PCF(x) RECOMP_FP_PC(x)
#else
#define RECOMP_FP_PCF(x) ((double)(float)(x))
#endif
/* b39 (b39_patch.py): a value going into a float x87 local that might not
 * be exactly a float (fild, fld qword, a callee's st(0)). The desktop check
 * build reports one that was not. */
#if defined(RECOMP_ABI_CHECK)
void recomp_x87f_note(const char *fn, double x);
static inline float recomp_x87f_chk(double x, const char *fn)
{
    float f = (float)x;
    if (__builtin_expect((double)f != x, 0) && x == x) recomp_x87f_note(fn, x);
    return f;
}
#define RECOMP_X87F(x) recomp_x87f_chk((double)(x), __func__)
#else
#define RECOMP_X87F(x) ((float)(x))
#endif
/* _ftol2, inline (b19): st(0) truncated toward zero to int64; out of range
 * or NaN gives the integer indefinite. */
static inline __attribute__((always_inline)) int64_t recomp_ftol2(double v)
{
    if (__builtin_expect(v > -2147483649.0 && v < 2147483648.0, 1))
        return (int64_t)(int32_t)v;
    if (v > -9223372036854775808.0 && v < 9223372036854775808.0)
        return (int64_t)v;
    return INT64_MIN;
}
#define RECOMP_FCMP_CC(c) ((uint16_t)((c)==2 ? 0x4500u : (c)<0 ? 0x0100u : (c)>0 ? 0u : 0x4000u))
/* Values in the existing double-backed stack are all representable as normal
 * x87 extended values, including binary64 subnormals. Empty stack tags and
 * unsupported extended encodings are not represented by this stack model. */
static inline uint16_t recomp_fxam(double value) {
    return (uint16_t)((signbit(value) ? 0x0200u : 0u) |
        (isnan(value) ? 0x0100u : isinf(value) ? 0x0500u :
         value == 0.0 ? 0x4000u : 0x0400u));
}

/* Result of an x87 compare, in the shape the status word wants:
 *   -1 less, 0 equal, 1 greater, 2 unordered (either operand is NaN).
 * The unordered case is not a curiosity: `fucompp` of a value with itself
 * followed by `test ah, 0x44; jp` is how this era's CRT asks "is this a NaN",
 * and collapsing it to "equal" answers no every time. */
#define RECOMP_FCMP(a, b)     (((a) != (a) || (b) != (b)) ? 2 : (a) < (b) ? -1 : (a) > (b) ? 1 : 0)
/* x87 rounding to an integral value under the guest RC bits (control word
 * bits 10-11: 0 nearest-even, 1 down, 2 up, 3 toward zero). FRNDINT rounds
 * this way, and so does FIST before its store; neither may follow the HOST's
 * rounding mode, which the guest's fldcw never reaches. MSVC's CRT floor() and
 * ceil() are `fldcw RC=down/up` (via _ctrlfp) around _frnd, a bare frndint,
 * so a frndint lifted as rint() made both of them round to nearest.
 * NaN, the infinities and values already integral come back unchanged, and a
 * zero result keeps the operand's sign, as FRNDINT's does. */
static inline double recomp_frndint(double value, uint16_t control) {
    double rounded;
    if (!isfinite(value)) return value;
    switch((control>>10)&3) {
    case 1: rounded=floor(value); break;
    case 2: rounded=ceil(value); break;
    case 3: rounded=trunc(value); break;
    default: {
        double lo=floor(value), fraction=value-lo;
        rounded=lo;
        if(fraction>0.5 || (fraction==0.5 && fmod(lo,2.0)!=0.0)) rounded=lo+1.0;
        break;
    }
    }
    return rounded == 0.0 ? copysign(0.0, value) : rounded;
}
/* x87 integer stores use the guest RC bits, independently of host rounding.
 * Masked invalid conversions store the signed integer-indefinite value. */
static inline int64_t recomp_fist(double value, uint16_t control, unsigned bits) {
    double rounded = recomp_frndint(value, control);
    double limit=ldexp(1.0,(int)bits-1);
    if(!isfinite(rounded) || rounded < -limit || rounded >= limit)
        return bits==64?INT64_MIN:-(INT64_C(1)<<(bits-1));
    return (int64_t)rounded;
}

/* ================================================================
 * ICALL trace ring buffer (for debugging indirect calls)
 * ================================================================ */

/** Size of the ring buffer (must be power of 2). */
#define ICALL_TRACE_SIZE 16

/** Ring buffer of recent indirect call target VAs. */
extern volatile uint32_t g_icall_trace[ICALL_TRACE_SIZE];

/** Current write index into the ring buffer. */
extern volatile uint32_t g_icall_trace_idx;

/** Total count of indirect calls executed. */
extern volatile uint64_t g_icall_count;

/**
 * Called when an indirect call target cannot be resolved.
 * Implement this in your game-specific code to log diagnostics.
 * The va parameter is the Xbox VA that failed to resolve.
 */
void recomp_icall_fail_log(uint32_t va);

/* Report an indirect call whose target is not code (a null or wild
 * function pointer). Rate-limited per address by the implementation,
 * because these usually arrive inside a loop -- which is exactly why
 * they must be reported: silently skipping one turns a diagnosable null
 * vtable call into an unexplained hang. */
void recomp_icall_not_code_log(uint32_t va);
void recomp_icall_not_code_site(uint32_t va, uint32_t site, uint32_t esp);

/* Indirect-branch target feedback. The ring buffer above is crash forensics --
 * 16 entries, overwritten constantly. This is a durable, deduplicated record of
 * every target the title ever reached, for feeding back into the next codegen
 * run (tools/recomp/icall_feedback.py).
 *
 * The header is pulled in only when the feature is on, so a default build needs
 * neither the file nor src/kernel on its include path. Disabled,
 * RECOMP_ICALL_OBSERVE discards its arguments without expanding them, so the
 * RECOMP_ICALL_SEEN_* constants need not exist either. */
#ifdef RECOMP_ICALL_FEEDBACK
#include "recomp_icall_feedback.h"
#else
#define RECOMP_ICALL_OBSERVE(va, flags) ((void)0)
#define RECOMP_ICALL_OBSERVE_SITE(site, va) ((void)0)
#endif

/**
 * Function entry trace, emitted only for addresses passed to
 * tools.recomp --trace-functions. Bring-up is largely "which of these
 * init calls does it not come back from", and answering that by
 * overriding a function loses the body you were trying to observe.
 */
/* The guest's time source.
 *
 * Xbox's QueryPerformanceCounter is a bare rdtsc and its
 * QueryPerformanceFrequency returns the CPU clock as a constant, so the guest
 * divides this by 733,333,333 to get seconds. Returning the host TSC would
 * make that division wrong by the ratio of the two clocks; the runtime scales
 * to the console's rate instead. */
uint64_t xbox_ReadTimeStampCounter(void);

void recomp_trace_enter(const char *name, uint32_t va);
#define RECOMP_TRACE_ENTER(name, va) recomp_trace_enter((name), (va))
void recomp_trace_exit(const char *name, uint32_t va);
#define RECOMP_TRACE_EXIT(name, va) recomp_trace_exit((name), (va))
void recomp_trace_esp(const char *name, const char *tag);
#define RECOMP_TRACE_ESP(name, tag) recomp_trace_esp((name), (tag))


/* ================================================================
 * Memory access helpers
 * ================================================================ */

/**
 * Translate an Xbox VA to an actual pointer.
 * Mask to 32-bit first: Xbox addresses are 32-bit and arithmetic
 * in the recompiled code can overflow. Without the mask, a 64-bit
 * uintptr_t cast preserves the overflow bits, landing us 4GB+ past
 * our mapping and causing access violations.
 */
/* Through the per-16MB bias table (platform/recomp_hostctx.h): a 32-bit host
 * cannot give RAM, the contiguous window and the NV2A registers one offset. */
#define XBOX_PTR(addr) xbox_hostaddr((uint32_t)(addr))

/* RECOMP_MEM_PLAIN: guest memory accesses are ordinary (not volatile) C
 * accesses, so the compiler may keep a value it just loaded or stored in a
 * register within a basic block. Every label in generated code is a compiler
 * memory barrier (RECOMP_BB_BARRIER, put there by postgen.py), so a loop --
 * which always passes a label -- still re-reads memory each time round, as
 * a spin on a flag another thread sets needs. The types are under-aligned so
 * that two neighbouring accesses are never merged into an LDRD/LDM, which
 * would fault on the unaligned addresses x86 code is allowed to use. */
#if defined(RECOMP_MEM_PLAIN)
#define RECOMP_MQ
#define RECOMP_BB_BARRIER __asm__ __volatile__("" ::: "memory")
#else
#define RECOMP_MQ volatile
#define RECOMP_BB_BARRIER ((void)0)
#endif
typedef RECOMP_MQ uint8_t                            recomp_m8;
typedef RECOMP_MQ uint16_t __attribute__((aligned(1))) recomp_m16;
typedef RECOMP_MQ uint32_t __attribute__((aligned(1))) recomp_m32;
typedef RECOMP_MQ int8_t                             recomp_s8;
typedef RECOMP_MQ int16_t  __attribute__((aligned(1))) recomp_s16;
typedef RECOMP_MQ int32_t  __attribute__((aligned(1))) recomp_s32;

/** Read/write N bytes at a flat Xbox memory address. */
#define MEM8(addr)   (*(recomp_m8  *)XBOX_PTR(addr))
#define MEM16(addr)  (*(recomp_m16 *)XBOX_PTR(addr))
#define MEM32(addr)  (*(recomp_m32 *)XBOX_PTR(addr))

/** Signed memory reads. */
#define SMEM8(addr)  (*(recomp_s8  *)XBOX_PTR(addr))
#define SMEM16(addr) (*(recomp_s16 *)XBOX_PTR(addr))
#define SMEM32(addr) (*(recomp_s32 *)XBOX_PTR(addr))
#define SMEM64(addr) (*(recomp_uint64s *)XBOX_PTR(addr))

/** Float/double memory access. */
/* x86 allows any alignment; ARM's VLDR/LDRD fault on a misaligned address.
 * Under-aligned types make GCC use plain (unaligned-capable) LDR/STR. */
typedef RECOMP_MQ float   __attribute__((aligned(1))) recomp_ufloat;
typedef RECOMP_MQ double  __attribute__((aligned(1))) recomp_udouble;
typedef RECOMP_MQ int64_t __attribute__((aligned(1))) recomp_uint64s;
#define MEMF(addr)   (*(recomp_ufloat  *)XBOX_PTR(addr))
#define MEMD(addr)   (*(recomp_udouble *)XBOX_PTR(addr))

/* Guest stack (and low static) accesses: STK*. Every guest stack lives in
 * guest RAM below 64 MB, which is one host block -- bias-table entries 0-3
 * hold the same bias -- so such an access needs no table lookup. postgen.py
 * rewrites esp-relative accesses, PUSH/POP, frame-pointer accesses in
 * functions whose ebp is only ever the frame, and constant addresses below
 * 64 MB to these.
 *
 * On ARM the bias is loaded by a non-volatile asm with no inputs: the
 * compiler treats it as a pure value and loads it once per function, so a
 * stack access is one add and one load instead of shift, table load, load.
 * RECOMP_ABI_CHECK (the Linux check build) verifies the 64 MB assumption on
 * every access instead. */
#if defined(__arm__) && defined(RECOMP_MEM_PLAIN) && !defined(RECOMP_ABI_CHECK)
extern const uintptr_t g_xbox_bias_ro[256] __asm__("g_xbox_bias");   /* b25 / b94 */
static inline __attribute__((always_inline)) uintptr_t recomp_ram_bias(void)
{
    uintptr_t b;
#if !(defined(RECOMP_RAM_BIAS_ASM) && RECOMP_RAM_BIAS_ASM)
    /* b94: a const load GCC can keep across blocks and calls (the asm below was reissued per block) */
    b = g_xbox_bias_ro[0];
#elif defined(RECOMP_CTX_REG)
    /* b19: the per-thread copy in the register file, one load off r9 */
    __asm__("ldr %0, [r9, %1]" : "=r"(b) : "i"(offsetof(RecompCtx, r_bias)));
#else
    __asm__("movw %0, #:lower16:g_xbox_bias\n\tmovt %0, #:upper16:g_xbox_bias\n\tldr %0, [%0]" : "=r"(b));
#endif
    return b;
}
#define XBOX_SPTR(addr) ((uint8_t *)(recomp_ram_bias() + (uint32_t)(addr)))
#elif defined(RECOMP_ABI_CHECK)
void recomp_stk_violation(uint32_t va);
static inline __attribute__((always_inline)) uint8_t *recomp_sptr_checked(uint32_t va)
{
    if (__builtin_expect(va >= 0x04000000u, 0)) recomp_stk_violation(va);
    return (uint8_t *)XBOX_PTR(va);
}
#define XBOX_SPTR(addr) recomp_sptr_checked((uint32_t)(addr))
#else
#define XBOX_SPTR(addr) XBOX_PTR(addr)
#endif

#if defined(__arm__) && defined(RECOMP_MEM_PLAIN) && !defined(RECOMP_ABI_CHECK)
extern const uintptr_t g_xbox_bias_ro[256] __asm__("g_xbox_bias");   /* b25: filled before guest code runs */
static inline __attribute__((always_inline)) uintptr_t recomp_bias_of(uint32_t va)
{
    /* b25: a load GCC may reuse across stores and calls (the table is const
     * to it); the earlier asm was reused only inside one basic block */
    return g_xbox_bias_ro[va >> 24];
}
#define XBOX_BPTR(reg, off) ((uint8_t *)(recomp_bias_of((uint32_t)(reg)) + (uint32_t)((uint32_t)(reg) + (uint32_t)(int32_t)(off))))
#elif defined(RECOMP_ABI_CHECK)
void recomp_membase_violation(uint32_t reg, int32_t off);
static inline int recomp_bias_class(uint32_t r)
{
    if (r < 0x04u) return 0;
    if (r >= 0x80u && r < 0x84u) return 1;
    if (r >= 0xF0u && r < 0xF4u) return 2;
    return 0x100 + (int)r;
}
static inline __attribute__((always_inline)) uint8_t *recomp_bptr_checked(uint32_t reg, int32_t off)
{
    uint32_t a = reg + (uint32_t)off;
    if (__builtin_expect((reg >> 24) != (a >> 24), 0)
        && recomp_bias_class(reg >> 24) != recomp_bias_class(a >> 24))
        recomp_membase_violation(reg, off);
    return (uint8_t *)XBOX_PTR(a);
}
#define XBOX_BPTR(reg, off) recomp_bptr_checked((uint32_t)(reg), (int32_t)(off))
#else
#define XBOX_BPTR(reg, off) XBOX_PTR((uint32_t)(reg) + (uint32_t)(int32_t)(off))
#endif
#define MEMB8(r, o)   (*(recomp_m8  *)XBOX_BPTR(r, o))
#define MEMB16(r, o)  (*(recomp_m16 *)XBOX_BPTR(r, o))
#define MEMB32(r, o)  (*(recomp_m32 *)XBOX_BPTR(r, o))
#define MEMBF(r, o)   (*(recomp_ufloat  *)XBOX_BPTR(r, o))
#define MEMBD(r, o)   (*(recomp_udouble *)XBOX_BPTR(r, o))
#define SMEMB8(r, o)  (*(recomp_s8  *)XBOX_BPTR(r, o))
#define SMEMB16(r, o) (*(recomp_s16 *)XBOX_BPTR(r, o))
#define SMEMB32(r, o) (*(recomp_s32 *)XBOX_BPTR(r, o))
#define STK8(addr)   (*(recomp_m8  *)XBOX_SPTR(addr))
#define STK16(addr)  (*(recomp_m16 *)XBOX_SPTR(addr))
#define STK32(addr)  (*(recomp_m32 *)XBOX_SPTR(addr))
#define STKF(addr)   (*(recomp_ufloat  *)XBOX_SPTR(addr))
#define STKD(addr)   (*(recomp_udouble *)XBOX_SPTR(addr))
#define SSTK8(addr)  (*(recomp_s8  *)XBOX_SPTR(addr))
#define SSTK16(addr) (*(recomp_s16 *)XBOX_SPTR(addr))
#define SSTK32(addr) (*(recomp_s32 *)XBOX_SPTR(addr))
/* Stack and constant-address floats at a 4-aligned offset (build 22): x86
 * code keeps esp 4-aligned and globals are naturally aligned, so these can
 * be plain VFP loads and stores -- no trip through an integer register,
 * which on the A9 stalls the core until the VFP result is ready. b18_patch.py
 * rewrites only the provably aligned forms (esp/ebp + multiple of 4, or an
 * aligned constant); everything else keeps the unaligned-safe STKF/STKD. */
typedef RECOMP_MQ float                         recomp_afloat;
typedef RECOMP_MQ double __attribute__((aligned(4))) recomp_adouble;
#define STKFA(addr)  (*(recomp_afloat  *)XBOX_SPTR(addr))
#define STKDA(addr)  (*(recomp_adouble *)XBOX_SPTR(addr))
/* b34 (b34_patch.py): a load of a read-only XBE constant, as its value.
 * The desktop check build reads memory as before and reports a constant
 * whose contents differ from the literal. */
#if defined(RECOMP_ABI_CHECK)
void recomp_rd_mismatch(uint32_t va, uint64_t lit, uint64_t mem);
static inline float recomp_rdf_chk(uint32_t va, float v)
{
    float m = MEMF(va);
    uint32_t a, b;
    memcpy(&a, &v, 4); memcpy(&b, &m, 4);
    if (__builtin_expect(a != b, 0)) recomp_rd_mismatch(va, a, b);
    return m;
}
static inline double recomp_rdd_chk(uint32_t va, double v)
{
    double m = MEMD(va);
    uint64_t a, b;
    memcpy(&a, &v, 8); memcpy(&b, &m, 8);
    if (__builtin_expect(a != b, 0)) recomp_rd_mismatch(va, a, b);
    return m;
}
static inline uint32_t recomp_rdi_chk(uint32_t va, uint32_t v, int n)
{
    uint32_t m = n == 4 ? MEM32(va) : n == 2 ? MEM16(va) : MEM8(va);
    if (__builtin_expect(m != v, 0)) recomp_rd_mismatch(va, v, m);
    return m;
}
#define RECOMP_RDF(va, v)     recomp_rdf_chk((va), (v))
#define RECOMP_RDD(va, v)     recomp_rdd_chk((va), (v))
#define RECOMP_RDI(t, va, v)  ((t)recomp_rdi_chk((va), (v), (int)sizeof(t)))
#else
#define RECOMP_RDF(va, v)     ((float)(v))
#define RECOMP_RDD(va, v)     ((double)(v))
#define RECOMP_RDI(t, va, v)  ((t)(v))
#endif
/* rep stosd / rep stosw (b20): the whole fill through one host pointer when
 * the direction flag is clear and the range is below the MMIO window (the
 * rule rep movsd uses); the element loop otherwise. Returns the new edi. */
static inline __attribute__((always_inline)) uint32_t recomp_rep_stos32(uint32_t edi, uint32_t n, uint32_t v)
{
    uint64_t bytes = (uint64_t)n * 4u;
    if (__builtin_expect(!g_df && n && edi < 0xFD000000u && (uint64_t)edi + bytes <= 0xFD000000u, 1)) {
        uint8_t *q = (uint8_t *)XBOX_PTR(edi);
        if (((v ^ (v >> 8)) & 0x00FFFFFFu) == 0) {
            memset(q, (int)(v & 0xFFu), (size_t)bytes);
        } else {
            uint32_t i;
            for (i = 0; i < n; i++) memcpy(q + 4u * i, &v, 4);
        }
        return edi + (uint32_t)bytes;
    }
    {
        uint32_t i; int32_t st = RECOMP_DF_STEP(4);
        for (i = 0; i < n; i++) MEM32(edi + i * st) = v;
        return edi + n * st;
    }
}
static inline __attribute__((always_inline)) uint32_t recomp_rep_stos16(uint32_t edi, uint32_t n, uint16_t v)
{
    uint64_t bytes = (uint64_t)n * 2u;
    if (__builtin_expect(!g_df && n && edi < 0xFD000000u && (uint64_t)edi + bytes <= 0xFD000000u, 1)) {
        uint8_t *q = (uint8_t *)XBOX_PTR(edi);
        if ((v >> 8) == (v & 0xFFu)) {
            memset(q, (int)(v & 0xFFu), (size_t)bytes);
        } else {
            uint32_t i;
            for (i = 0; i < n; i++) memcpy(q + 2u * i, &v, 2);
        }
        return edi + (uint32_t)bytes;
    }
    {
        uint32_t i; int32_t st = RECOMP_DF_STEP(2);
        for (i = 0; i < n; i++) MEM16(edi + i * st) = v;
        return edi + n * st;
    }
}

/* ================================================================
 * SSE / XMM register state
 *
 * XMM is 128 bits of architectural state, not a scalar float. Modelling
 * it as a `float` made movaps/movups transfer 4 of 16 bytes and silently
 * drop the upper three lanes, and left the packed arithmetic with no
 * representation at all.
 *
 * The registers are global for the same reason the volatile GPRs are:
 * one guest routine can lift to several C functions, so a value produced
 * in one body and read in the next has to outlive the body that wrote it.
 * A function-local declaration would also shadow these, and the local
 * starts zeroed -- a returned float would silently read as 0.0.
 *
 * The helpers are lane-wise C rather than host intrinsics: the guest
 * semantics stay explicit (MINPS returning src on unordered, CMPNEQPS
 * being the unordered form) and the header stays portable.
 * ================================================================ */

#ifndef RECOMP_XMM_DEFINED
#define RECOMP_XMM_DEFINED
#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(RECOMP_NO_SIMD_NEON)
/* ARM: NEON vectors, so a guest register can live in a NEON register (see
 * recomp_simd_neon.h). Same 16 bytes, same lane order; a vector indexes like
 * the arrays below. There is no double lane type -- XMM_SCALAR_DOUBLE is the
 * one helper that needed one. */
#include <arm_neon.h>
#ifndef RECOMP_SIMD_NEON
#define RECOMP_SIMD_NEON 1
#endif
typedef union RecompXmm {
    float32x4_t f;
    uint32x4_t  u;
    int32x4_t   i;
    uint64x2_t  q;
} RecompXmm;
#else
typedef union RecompXmm {
    float    f[4];
    double   d[2];
    uint32_t u[4];
    int32_t  i[4];
    uint64_t q[2];
} RecompXmm;
#endif
#endif

#ifndef RECOMP_CTX_REG
extern RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
#endif
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
#endif

/* -- construction -- */

static inline RecompXmm XMM_ZERO(void) {
    RecompXmm r; r.q[0] = 0; r.q[1] = 0; return r;
}

/** movss from memory: lane 0 set, upper lanes zeroed. */
static inline RecompXmm XMM_SCALAR(float v) {
    RecompXmm r = XMM_ZERO(); r.f[0] = v; return r;
}

/** movsd from memory: low double set, high double zeroed. */
static inline RecompXmm XMM_SCALAR_DOUBLE(double v) {
#if defined(RECOMP_SIMD_NEON)
    RecompXmm r = XMM_ZERO(); uint64_t b; __builtin_memcpy(&b, &v, 8); r.q[0] = b; return r;
#else
    RecompXmm r = XMM_ZERO(); r.d[0] = v; return r;
#endif
}

/** movd: 32 raw bits into lane 0, upper lanes zeroed. */
static inline RecompXmm XMM_SCALAR_BITS(uint32_t bits) {
    RecompXmm r = XMM_ZERO(); r.u[0] = bits; return r;
}

/* -- guest memory --
 * Addresses are guest VAs, so they go through MEM32 like every other
 * access. Done lane-wise, which is also unaligned-safe for movups. */

static inline RecompXmm XMM_MEM(uint32_t addr) {
    RecompXmm r;
    r.u[0] = MEM32(addr);      r.u[1] = MEM32(addr + 4);
    r.u[2] = MEM32(addr + 8);  r.u[3] = MEM32(addr + 12);
    return r;
}

static inline void XMM_STORE(uint32_t addr, RecompXmm v) {
    MEM32(addr)      = v.u[0]; MEM32(addr + 4)  = v.u[1];
    MEM32(addr + 8)  = v.u[2]; MEM32(addr + 12) = v.u[3];
}

/* movlps/movhps move 8 bytes into or out of one half, leaving the
 * other half alone. */
#define XMM_LOAD_LOW(dst, addr)   recomp_xmm_load_half(&(dst), (addr), 0)
#define XMM_LOAD_HIGH(dst, addr)  recomp_xmm_load_half(&(dst), (addr), 1)
#define XMM_STORE_LOW(addr, src)  recomp_xmm_store_half((addr), (src), 0)
#define XMM_STORE_HIGH(addr, src) recomp_xmm_store_half((addr), (src), 1)

static inline void recomp_xmm_load_half(RecompXmm *dst, uint32_t addr,
                                        int high) {
    dst->u[high * 2]     = MEM32(addr);
    dst->u[high * 2 + 1] = MEM32(addr + 4);
}

static inline void recomp_xmm_store_half(uint32_t addr, RecompXmm src,
                                         int high) {
    MEM32(addr)     = src.u[high * 2];
    MEM32(addr + 4) = src.u[high * 2 + 1];
}

/** movlhps: dst high = src low. */
static inline RecompXmm XMM_MOVE_LOW_TO_HIGH(RecompXmm a, RecompXmm b) {
    RecompXmm r; r.q[0] = a.q[0]; r.q[1] = b.q[0]; return r;
}

/** movhlps: dst low = src high. */
static inline RecompXmm XMM_MOVE_HIGH_TO_LOW(RecompXmm a, RecompXmm b) {
    RecompXmm r; r.q[0] = b.q[1]; r.q[1] = a.q[1]; return r;
}

/* -- packed arithmetic -- */

#define RECOMP_XMM_LANEWISE(name, expr)                                   \
    static inline RecompXmm name(RecompXmm a, RecompXmm b) {              \
        RecompXmm r; int i;                                               \
        for (i = 0; i < 4; ++i) { (void)a; (void)b; r.f[i] = (expr); }    \
        return r;                                                         \
    }

RECOMP_XMM_LANEWISE(XMM_ADD, a.f[i] + b.f[i])
RECOMP_XMM_LANEWISE(XMM_SUB, a.f[i] - b.f[i])
RECOMP_XMM_LANEWISE(XMM_MUL, a.f[i] * b.f[i])
RECOMP_XMM_LANEWISE(XMM_DIV, a.f[i] / b.f[i])
/* MINPS/MAXPS return the second operand when the lanes are unordered or
 * equal -- that is the hardware's tie-break, not a C fmin/fmax. */
RECOMP_XMM_LANEWISE(XMM_MIN, (a.f[i] < b.f[i]) ? a.f[i] : b.f[i])
RECOMP_XMM_LANEWISE(XMM_MAX, (a.f[i] > b.f[i]) ? a.f[i] : b.f[i])

#define RECOMP_XMM_BITWISE(name, expr)                                    \
    static inline RecompXmm name(RecompXmm a, RecompXmm b) {              \
        RecompXmm r; int i;                                               \
        for (i = 0; i < 4; ++i) { (void)a; (void)b; r.u[i] = (expr); }    \
        return r;                                                         \
    }

RECOMP_XMM_BITWISE(XMM_AND,  a.u[i] & b.u[i])
RECOMP_XMM_BITWISE(XMM_OR,   a.u[i] | b.u[i])
RECOMP_XMM_BITWISE(XMM_XOR,  a.u[i] ^ b.u[i])
/* ANDNPS is ~dst & src, not dst & ~src. */
RECOMP_XMM_BITWISE(XMM_ANDN, (~a.u[i]) & b.u[i])

/* Compares produce an all-ones or all-zero mask per lane. EQ/LT/LE are
 * the ordered forms (false when either lane is NaN); NEQ is the
 * unordered form, so it is true when a lane is NaN. */
RECOMP_XMM_BITWISE(XMM_CMP_EQ,  (a.f[i] == b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_LT,  (a.f[i] <  b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_LE,  (a.f[i] <= b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_NEQ, (a.f[i] == b.f[i]) ? 0u : 0xFFFFFFFFu)

/* The full SSE compare predicate set, by CMPPS/CMPSS immediate:
 * 0 EQ, 1 LT, 2 LE, 3 UNORD, 4 NEQ, 5 NLT, 6 NLE, 7 ORD. The N forms are
 * the negations, so they are true when either side is NaN. */
static inline int recomp_cmp_pred(float a, float b, int p) {
    switch (p & 7) {
    case 0:  return a == b;
    case 1:  return a < b;
    case 2:  return a <= b;
    case 3:  return a != a || b != b;
    case 4:  return !(a == b);
    case 5:  return !(a < b);
    case 6:  return !(a <= b);
    default: return !(a != a || b != b);
    }
}
static inline RecompXmm XMM_CMP_PRED(RecompXmm a, RecompXmm b, int p) {
    RecompXmm r; int i;
    for (i = 0; i < 4; ++i)
        r.u[i] = recomp_cmp_pred(a.f[i], b.f[i], p) ? 0xFFFFFFFFu : 0u;
    return r;
}
/* Packed unary ops; the first argument is unused, as for the binary forms. */
RECOMP_XMM_LANEWISE(XMM_SQRT,  sqrtf(b.f[i]))
RECOMP_XMM_LANEWISE(XMM_RSQRT, 1.0f / sqrtf(b.f[i]))
RECOMP_XMM_LANEWISE(XMM_RCP,   1.0f / b.f[i])

/** movmskps: the four lane sign bits, packed into the low nibble. */
static inline uint32_t XMM_MOVEMASK(RecompXmm a) {
    return ((a.u[0] >> 31) & 1u) | (((a.u[1] >> 31) & 1u) << 1)
         | (((a.u[2] >> 31) & 1u) << 2) | (((a.u[3] >> 31) & 1u) << 3);
}

/** shufps: lanes 0-1 selected out of `a`, lanes 2-3 out of `b`. */
static inline RecompXmm XMM_SHUFFLE(RecompXmm a, RecompXmm b, uint32_t imm) {
    RecompXmm r;
    r.u[0] = a.u[(imm >> 0) & 3u]; r.u[1] = a.u[(imm >> 2) & 3u];
    r.u[2] = b.u[(imm >> 4) & 3u]; r.u[3] = b.u[(imm >> 6) & 3u];
    return r;
}

/** unpcklps / unpckhps: interleave the low or high halves. */
static inline RecompXmm XMM_UNPACK_LOW(RecompXmm a, RecompXmm b) {
    RecompXmm r;
    r.u[0] = a.u[0]; r.u[1] = b.u[0]; r.u[2] = a.u[1]; r.u[3] = b.u[1];
    return r;
}

static inline RecompXmm XMM_UNPACK_HIGH(RecompXmm a, RecompXmm b) {
    RecompXmm r;
    r.u[0] = a.u[2]; r.u[1] = b.u[2]; r.u[2] = a.u[3]; r.u[3] = b.u[3];
    return r;
}

/* ================================================================
 * Flag computation helpers
 *
 * These macros compute x86 flags for conditional branches.
 * Used by the lifter's pattern-matching output:
 *   cmp a, b; jcc target  ->  if (COND(a, b)) goto target;
 * ================================================================ */

/* Unsigned comparison conditions (from CMP a, b -> a - b) */
#define CMP_EQ(a, b)  ((uint32_t)(a) == (uint32_t)(b))
#define CMP_NE(a, b)  ((uint32_t)(a) != (uint32_t)(b))
#define CMP_B(a, b)   ((uint32_t)(a) <  (uint32_t)(b))   /* below (CF=1) */
#define CMP_AE(a, b)  ((uint32_t)(a) >= (uint32_t)(b))   /* above or equal */
#define CMP_BE(a, b)  ((uint32_t)(a) <= (uint32_t)(b))   /* below or equal */
#define CMP_A(a, b)   ((uint32_t)(a) >  (uint32_t)(b))   /* above */

/* Signed comparison conditions */
/* x86 evaluates the signed conditions at the operand width, not at 32 bits.
   The generated code passes LO8/HI8/LO16 sub-register reads straight in, and
   those zero-extend, so recover the width and sign-extend before comparing. */
#define RECOMP_FLAG_WIDTH(a, b) (sizeof(a) < sizeof(b) ? sizeof(a) : sizeof(b))
#define RECOMP_SIGNED(value, width) \
    ((width) == 1u ? (int32_t)(int8_t)(uint8_t)(uint32_t)(value) \
     : (width) == 2u ? (int32_t)(int16_t)(uint16_t)(uint32_t)(value) \
     : (int32_t)(uint32_t)(value))
#define CMP_L(a, b)   (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) <  \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* less */
#define CMP_GE(a, b)  (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) >= \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* >= */
#define CMP_LE(a, b)  (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) <= \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* <= */
#define CMP_G(a, b)   (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) >  \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* > */

/* TEST-based conditions (AND without storing result) */
#define TEST_Z(a, b)  (((uint32_t)(a) & (uint32_t)(b)) == 0)  /* ZF=1 */
#define TEST_NZ(a, b) (((uint32_t)(a) & (uint32_t)(b)) != 0)  /* ZF=0 */
#define TEST_S(a, b)  (RECOMP_SIGNED((uint32_t)(a) & (uint32_t)(b), \
                                     RECOMP_FLAG_WIDTH(a, b)) < 0)  /* SF=1 */

/* ================================================================
 * Arithmetic with carry/overflow detection
 * ================================================================ */

/** Add with carry flag. Returns result, sets *cf. */
static inline uint32_t ADD32_CF(uint32_t a, uint32_t b, int *cf) {
    uint32_t r = a + b;
    *cf = (r < a);
    return r;
}

/** Sub with carry (borrow) flag. Returns result, sets *cf. */
static inline uint32_t SUB32_CF(uint32_t a, uint32_t b, int *cf) {
    *cf = (a < b);
    return a - b;
}

/* ================================================================
 * Rotation / shift helpers
 * ================================================================ */

/* x86 masks the rotate count to 5 bits, and THEN the rotate is modulo the
 * operand's own width -- so `rol al, 16` is a rotate by zero and `rol ax, 31`
 * is a rotate by 15. A narrow rotate performed at 32 bits is not a rotate at
 * all: the bits that should wrap around at bit 7 or 15 land above the operand
 * and are discarded by the store, which turns `ror al, 2` on 0x01 into 0x00
 * where x86 gives 0x40.
 *
 * The zero case is separated out because `val >> (32 - 0)` is a shift of a
 * uint32_t by 32, which is undefined behaviour -- it happened to survive
 * because x86 masks shift counts to 5 bits and gives back `val`, but the
 * compiler is under no obligation to agree, least of all at -O2. */
static inline uint32_t ROL32(uint32_t val, int n) {
    n &= 31;
    return n ? ((val << n) | (val >> (32 - n))) : val;
}

static inline uint32_t ROR32(uint32_t val, int n) {
    n &= 31;
    return n ? ((val >> n) | (val << (32 - n))) : val;
}

/* rcl/rcr: rotate through the carry flag.
 *
 * The carry is a bit sitting one place above the operand's top bit, so the
 * rotation is over width+1 bits. That is also why a count is reduced modulo
 * width+1 for the 8- and 16-bit forms rather than modulo the width: a byte
 * rotates through nine positions, not eight. The 32-bit form takes the count
 * masked to five bits and no further, which is already inside 33.
 *
 * `cf` carries in and out.
 */
static inline uint32_t RC_ROT(uint32_t val, unsigned n, int *cf,
                              unsigned width, int left) {
    unsigned mod = width + 1u;
    uint64_t mask = (width >= 32u) ? 0xFFFFFFFFull
                                   : ((((uint64_t)1 << width) - 1u));
    uint64_t x = (((uint64_t)(*cf & 1)) << width) | ((uint64_t)val & mask);

    n &= 31u;
    if (width < 32u)
        n %= mod;
    if (n) {
        uint64_t full = (((uint64_t)1 << mod) - 1u);
        x = left ? ((x << n) | (x >> (mod - n)))
                 : ((x >> n) | (x << (mod - n)));
        x &= full;
    }
    *cf = (int)((x >> width) & 1);
    return (uint32_t)(x & mask);
}

static inline uint8_t ROL8(uint8_t val, int n) {
    n = (n & 31) % 8;
    return n ? (uint8_t)((val << n) | (val >> (8 - n))) : val;
}

static inline uint8_t ROR8(uint8_t val, int n) {
    n = (n & 31) % 8;
    return n ? (uint8_t)((val >> n) | (val << (8 - n))) : val;
}

static inline uint16_t ROL16(uint16_t val, int n) {
    n = (n & 31) % 16;
    return n ? (uint16_t)((val << n) | (val >> (16 - n))) : val;
}

static inline uint16_t ROR16(uint16_t val, int n) {
    n = (n & 31) % 16;
    return n ? (uint16_t)((val >> n) | (val << (16 - n))) : val;
}

/* ================================================================
 * Sign/zero extension
 * ================================================================ */

#define ZX8(v)   ((uint32_t)(uint8_t)(v))
#define ZX16(v)  ((uint32_t)(uint16_t)(v))
#define SX8(v)   ((uint32_t)(int32_t)(int8_t)(v))
#define SX16(v)  ((uint32_t)(int32_t)(int16_t)(v))

/* ================================================================
 * Byte/word register access
 *
 * These macros extract or set partial registers, matching x86
 * behavior where writing AL doesn't affect bits 8-31 of EAX.
 * ================================================================ */

/** Extract low byte (al, bl, cl, dl). */
#define LO8(r)  ((uint8_t)((r) & 0xFF))
/** Extract high byte of low word (ah, bh, ch, dh). */
#define HI8(r)  ((uint8_t)(((r) >> 8) & 0xFF))
/** Extract low word (ax, bx, cx, dx). */
#define LO16(r) ((uint16_t)((r) & 0xFFFF))

/** Set low byte, preserving upper 24 bits. */
#define SET_LO8(r, v)  ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(uint8_t)(v)))
/** Set high byte of low word, preserving other bits. */
#define SET_HI8(r, v)  ((r) = ((r) & 0xFFFF00FFu) | (((uint32_t)(uint8_t)(v)) << 8))
/** Set low word, preserving upper 16 bits. */
#define SET_LO16(r, v) ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(uint16_t)(v)))

/* ================================================================
 * Stack simulation
 *
 * For push/pop heavy prologues in the generated code.
 * ================================================================ */

/**
 * Push a 32-bit value onto the simulated stack.
 * Evaluates val BEFORE decrementing sp, matching x86 semantics
 * where push [esp+N] reads the operand before adjusting ESP.
 */
#define PUSH32(sp, val) do { \
    uint32_t _pv = (uint32_t)(val); \
    (sp) -= 4; \
    STK32(sp) = _pv; \
} while(0)

/**
 * x86 parity flag: 1 when the low byte of the result has an EVEN number of set
 * bits (that is what PF means). Used by the x87 float-compare idiom
 * `fnstsw ax; test ah, mask; jp/jnp`, which is how all pre-SSE code branches on
 * a float comparison. Without a real parity here the branch was hardcoded and
 * every such comparison went one fixed direction.
 */
static inline int recomp_parity8(uint32_t x) {
    x &= 0xFFu; x ^= x >> 4; x ^= x >> 2; x ^= x >> 1;
    return (int)(~x & 1u);   /* 1 = even parity (PF set) */
}
#define RECOMP_PARITY8(x) recomp_parity8((uint32_t)(x))

/* b92: the push of a call's guest return address. Control flow never uses the value (call and
 * return are C's), and nothing the game runs reads it at the call sites b92_patch.py converted, so the
 * Vita only moves esp. RECOMP_RA_KEEP=1 writes it (diagnostics that read guest stacks: the hang
 * watcher, DAH2_GSTACK). Desktop: DAH2_RA=0 (default) as the Vita, 1 writes it, 2 writes it poisoned. */
#if defined(RECOMP_RA_KEEP) && RECOMP_RA_KEEP
#define PUSHRA(sp, val) PUSH32(sp, val)
#elif defined(__vita__) || defined(RECOMP_VITA_SHAPE)
#define PUSHRA(sp, val) do { (sp) -= 4; } while (0)
#else
extern int g_recomp_ra_mode;
#define PUSHRA(sp, val) do { (sp) -= 4; \
    if (__builtin_expect(g_recomp_ra_mode != 0, 0)) \
        STK32(sp) = g_recomp_ra_mode == 1 ? (uint32_t)(val) : ((uint32_t)(val) ^ 0xA5000000u); } while (0)
#endif

/** Pop a 32-bit value from the simulated stack. */
#define POP32(sp, dst) do { \
    (dst) = STK32(sp); \
    (sp) += 4; \
} while(0)

/* ================================================================
 * Byte swap (for endian conversion if needed)
 *
 * Xbox is little-endian like x86, so these are rarely needed,
 * but some games use bswap for network byte order or data parsing.
 * ================================================================ */

static inline uint32_t BSWAP32(uint32_t v) {
    return ((v >> 24) & 0xFF) | ((v >> 8) & 0xFF00) |
           ((v << 8) & 0xFF0000) | ((v << 24) & 0xFF000000u);
}

static inline uint16_t BSWAP16(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}

/* ================================================================
 * Indirect call dispatch
 *
 * The dispatch system resolves Xbox virtual addresses to native
 * function pointers at runtime. Three lookup sources are checked:
 *   1. Manual overrides (hand-written reimplementations)
 *   2. Generated dispatch table (auto-recompiled functions)
 *   3. Kernel thunk bridge (Xbox kernel function replacements)
 * ================================================================ */

/**
 * Generic function pointer type for all recompiled functions.
 * All translated functions are void(void) - arguments and return
 * values are passed through global registers and the simulated stack.
 */
#ifndef RECOMP_DISPATCH_H  /* avoid conflict with recomp_dispatch.h */
typedef void (*recomp_func_t)(void);

/**
 * Look up a recompiled function by its Xbox VA.
 * Returns NULL if the VA is not in the generated dispatch table.
 */
recomp_func_t recomp_lookup(uint32_t xbox_va);

/**
 * Build the flat, directly-indexed dispatch table.
 *
 * Turns recomp_lookup from a binary search over every translated function into
 * a bounds check and one indexed load -- the C form of Microsoft's
 * `jmp [table + guest_eip*8]`. Call it once at startup, before any recompiled
 * code runs.
 *
 * Entirely optional: if it is never called, or returns 0 because the allocation
 * failed, recomp_lookup keeps using the binary search and everything still
 * works. Costs 8 bytes per byte of guest code span (see
 * recomp_dispatch_flat_bytes), allocated with calloc so the untouched middle
 * stays uncommitted.
 *
 * Returns 1 if the flat table is in use, 0 if the search is.
 */
int recomp_dispatch_init(void);

/** Bytes held by the flat table, or 0 if it was never built. */
size_t recomp_dispatch_flat_bytes(void);

/**
 * Look up a kernel thunk function by its synthetic VA.
 * Kernel thunks live at 0xFE000000+ (synthetic addresses assigned
 * during kernel bridge initialization).
 * Returns NULL if the VA is not a kernel thunk.
 */
recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

/**
 * Look up a manually overridden function by its Xbox VA.
 * Manual overrides take priority over generated code.
 * Returns NULL if no manual override exists for this VA.
 */
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
#endif

/**
 * RECOMP_ABI_CALL - call a resolved target, optionally checking the ABI.
 *
 * ebx, esi and edi are callee-saved on x86, and the recompiler keeps them in
 * globals rather than on the host's stack. So a lifted function that never
 * reaches its own epilogue -- the usual cause is a decode that lost sync on
 * embedded data -- does not merely lose its own state, it silently corrupts
 * every caller's.
 *
 * That failure is invisible at the crash site: the caller carries on with a
 * wrong loop cursor and simply does less work. Half-Life 2's C++ static
 * initialiser walks 5,305 constructors with esi as the cursor and edi as the
 * limit; a single callee returning with those changed ended the walk early and
 * left Source with no registered interfaces, with no error anywhere.
 *
 * Build with -DRECOMP_ABI_CHECK to have every indirect call verify them and
 * name the first offenders. esp is deliberately not checked: the convention
 * decides whether the callee pops arguments, so there is no single correct
 * value -- but there is one invariant that holds under every convention:
 * the callee at least pops its own return address, so esp must come back
 * at least 4 higher than it went in. Coming back lower means the epilogue
 * never ran, which is the failure this exists to catch.
 *
 * Covers direct calls as well as indirect: tools/recomp emits every direct
 * call through this macro, which expands to a plain call when the flag is
 * off. That matters because CRT and static-initialiser paths -- where these
 * clobbers actually bite -- are almost entirely direct calls.
 * Generated code emits a direct call as a plain C call to the symbol, with no
 * macro to hook, so a direct callee that clobbers these registers is invisible
 * here. That matters more than it sounds -- CRT and static-initialiser paths
 * are almost entirely direct calls, so this found nothing at all on Half-Life
 * 2's static init, where the clobber demonstrably exists. It is the right tool
 * for vtable-dispatch-heavy code and the wrong one for early boot.
 */
#ifndef RECOMP_GENERATED_CODE
#define RECOMP_SPILL() ((void)0)
#define RECOMP_FILL() ((void)0)
#endif
#ifdef RECOMP_ABI_CHECK
void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0);
#define RECOMP_ABI_CALL(va, fn) do { \
    RECOMP_SPILL(); \
    uint32_t _ab = g_ebx, _as = g_esi, _ad = g_edi, _ap = g_esp; \
    (fn)(); \
    if (g_ebx != _ab || g_esi != _as || g_edi != _ad || g_esp < _ap + 4) \
        recomp_abi_violation_log((va), _ab, _as, _ad, _ap); \
    RECOMP_FILL(); \
} while(0)
#elif defined(RECOMP_CALL_PROFILE)
/* Opt-in profiling: every direct call reports its target to the project, which
 * keeps the counts (a project defines recomp_call_profile_hit). Diffing the counts
 * of two situations shows which functions one of them runs and the other does not. */
void recomp_call_profile_hit(uint32_t va);
#define RECOMP_ABI_CALL(va, fn) do { recomp_call_profile_hit(va); RECOMP_SPILL(); (fn)(); RECOMP_FILL(); } while(0)
#else
#define RECOMP_ABI_CALL(va, fn) do { RECOMP_SPILL(); (fn)(); RECOMP_FILL(); RECOMP_PROF_BACK(); } while (0)
#endif

/* b27: a direct call after which only the registers in m (RECOMP_WMASK
 * bits; b27_patch.py works them out from the callee and everything it can
 * call) can have changed, so only those are reloaded. The desktop check
 * build reloads everything and reports a register outside m that changed. */
#ifdef RECOMP_ABI_CHECK
void recomp_fillmask_check(uint32_t va, uint32_t m, const uint32_t *r0, int top0, uint16_t cw0);
#define RECOMP_ABI_CALL_M(va, fn, m) do { \
    RECOMP_SPILL(); \
    uint32_t _ab = g_ebx, _as = g_esi, _ad = g_edi, _ap = g_esp; \
    uint32_t _fm[7] = { g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi }; \
    int _fmt = g_fp_top; uint16_t _fmc = g_fp_control_word; \
    (fn)(); \
    if (g_ebx != _ab || g_esi != _as || g_edi != _ad || g_esp < _ap + 4) \
        recomp_abi_violation_log((va), _ab, _as, _ad, _ap); \
    recomp_fillmask_check((va), (m), _fm, _fmt, _fmc); \
    RECOMP_FILL(); \
} while (0)
#define RECOMP_FILL_M(m) RECOMP_FILL()
#elif defined(RECOMP_CALL_PROFILE)
#define RECOMP_ABI_CALL_M(va, fn, m) RECOMP_ABI_CALL(va, fn)
#define RECOMP_FILL_M(m) RECOMP_FILL()
#else
#define RECOMP_ABI_CALL_M(va, fn, m) do { RECOMP_SPILL(); (fn)(); RECOMP_FILL_M(m); RECOMP_PROF_BACK(); } while (0)
#endif

/* A guarded arm of an indirect call. When a recorded run saw a call site
 * reach only a few translated functions, the lifter compares the target
 * against each and calls the match directly (RECOMP_ABI_CALL), falling back
 * to RECOMP_ICALL_SAFE_AT for anything else -- so an unseen target is slow,
 * never wrong. Under RECOMP_ICALL_FEEDBACK the arms are counted, so a run
 * can say how often the guards held; otherwise they cost nothing. */
#ifdef RECOMP_ICALL_FEEDBACK
extern volatile uint64_t g_icall_guard_hits;
extern volatile uint64_t g_icall_guard_misses;
#define RECOMP_ICALL_GUARD_HIT()  ((void)g_icall_guard_hits++)
#define RECOMP_ICALL_GUARD_MISS() ((void)g_icall_guard_misses++)
#else
#define RECOMP_ICALL_GUARD_HIT()  ((void)0)
#define RECOMP_ICALL_GUARD_MISS() ((void)0)
#endif

/**
 * RECOMP_ICALL - Indirect call through the dispatch table.
 *
 * Looks up the Xbox VA and calls the translated function.
 * Falls back to kernel bridge for kernel thunk synthetic VAs.
 * The caller must PUSH32 the guest return address before this macro.
 * If not found, pops it back off to keep the stack balanced.
 *
 * RECOMP_ICALL_IS_CODE skips garbage VAs that come from uninitialized vtable
 * pointers. Kernel thunks at 0xFE000000+ are never blocked.
 *
 * Nothing to customize: the range comes from g_xbox_code_lo/g_xbox_code_hi,
 * which the memory layout fills in from the sections it actually mapped. This
 * used to say "change the VA range check to match your game's code range",
 * left over from a hardcoded 0x00400000 cutoff that was only ever right for
 * one title. Editing this header per project is no longer a thing.
 */
#define RECOMP_ICALL(xbox_va) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = _va; \
    g_icall_trace_idx++; \
    g_icall_count++; \
    /* Skip garbage VAs outside code section + kernel thunk range */ \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        recomp_icall_not_code_site((_va), 0u, esp); \
        esp += 4; eax = 0; break; \
    } \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           recomp_icall_fail_log(_va); esp += 4; eax = 0; } \
} while(0)

/**
 * RECOMP_ICALL_SAFE - Stack-safe indirect call.
 *
 * Restores esp to saved_esp (pre-argument value) on lookup failure,
 * preventing stdcall argument leaks on failed vtable calls.
 * Use this when the caller pushes arguments that the callee would
 * normally clean up (stdcall convention).
 */

/* Caller cleanup: a failed call pops only its return address. */
#define RECOMP_ICALL_SAFE_CC(xbox_va, saved_esp) do { \
    (void)(saved_esp); \
    uint32_t _va = (uint32_t)(xbox_va); \
    g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = _va; \
    g_icall_trace_idx++; \
    g_icall_count++; \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        recomp_icall_not_code_site((_va), 0u, esp); \
        esp += 4; eax = 0; break; \
    } \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           recomp_icall_fail_log(_va); esp += 4; eax = 0; } \
} while(0)

/**
 * RECOMP_ICALL_SAFE_AT - RECOMP_ICALL_SAFE that also names the call SITE.
 *
 * `site` is the guest address of the `call` instruction. Under
 * RECOMP_ICALL_FEEDBACK the runtime records which targets each site reaches
 * (icall_sites.dump), which is what lets the lifter guard a site with direct
 * calls on the next generation. Everything else is RECOMP_ICALL_SAFE.
 */
/* Fast path for every indirect call and tail jump: the flat dispatch table
 * (recomp_dispatch.c) indexed inline. Only a target it does not hold --
 * kernel thunks, synthetic HLE vtables, garbage -- takes the checked,
 * traced lookup below. */
extern void (**g_flat_table)(void);
extern const uint32_t g_flat_base, g_flat_span;
/* b91: the table is a static array (g_flat_static, filled by recomp_dispatch_init before any translated
 * code runs): its address is a constant, so no pointer load and no NULL test per indirect call. */
extern void (*g_flat_static[])(void);
#define RECOMP_FLAT_FN(va) ((uint32_t)((va) - g_flat_base) < g_flat_span \
    ? g_flat_static[(uint32_t)(va) - g_flat_base] : (void (*)(void))0)
/* dah2 build 15: every indirect call and jump shares one shape -- the flat
 * table inline, and everything else (the trace ring, the "is it code"
 * check, the manual, translated and kernel lookups, the failure log) in one
 * out-of-line function. The slow path used to be expanded at each of the
 * 13,000 call sites, with a second copy of the call itself: a few hundred
 * bytes of cold code in the middle of every function that calls through a
 * pointer. */
#ifndef RECOMP_DISPATCH_H
static __attribute__((noinline, cold, unused)) recomp_func_t recomp_icall_slow(uint32_t va, uint32_t site, uint32_t sp, int traced)
{
    recomp_func_t fn;
    if (traced) {
        g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = va;
        g_icall_trace_idx++;
        g_icall_count++;
        if (!RECOMP_ICALL_IS_CODE(va)) {
            recomp_icall_not_code_site(va, site, sp);
            return (recomp_func_t)0;
        }
        RECOMP_ICALL_OBSERVE_SITE(site, va);
    }
    fn = recomp_lookup_manual(va);
    if (!fn) fn = recomp_lookup(va);
    if (!fn) fn = recomp_lookup_kernel(va);
    if (fn) {
        RECOMP_ICALL_OBSERVE(va, RECOMP_ICALL_SEEN_RESOLVED);
        return fn;
    }
    RECOMP_ICALL_OBSERVE(va, RECOMP_ICALL_SEEN_UNRESOLVED);
    recomp_icall_fail_log(va);
    return (recomp_func_t)0;
}
#endif
#define RECOMP_ICALL_DO(xbox_va, site, traced, on_fail) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    recomp_func_t _ff = RECOMP_FLAT_FN(_va); \
    if (__builtin_expect(_ff == (recomp_func_t)0, 0)) \
        _ff = recomp_icall_slow(_va, (uint32_t)(site), esp, (traced)); \
    if (__builtin_expect(_ff != (recomp_func_t)0, 1)) { RECOMP_ABI_CALL(_va, _ff); } \
    else { on_fail; } \
} while (0)
#define RECOMP_ICALL_SAFE(xbox_va, saved_esp) \
    RECOMP_ICALL_DO(xbox_va, 0u, 1, (esp = (saved_esp), eax = 0))
#define RECOMP_ICALL_SAFE_AT(xbox_va, saved_esp, site) \
    RECOMP_ICALL_DO(xbox_va, site, 1, (esp = (saved_esp), eax = 0))

/* Caller cleanup: a failed call pops only its return address. */
#define RECOMP_ICALL_SAFE_AT_CC(xbox_va, saved_esp, site) \
    RECOMP_ICALL_DO(xbox_va, site, 1, ((void)(saved_esp), esp += 4, eax = 0))

/**
 * RECOMP_ITAIL - Indirect tail call (jmp through function pointer).
 *
 * No return address is pushed - reuses the current frame's return addr.
 * Used for tail-call optimization where the original code uses
 * jmp [reg] instead of call [reg].
 */
#define RECOMP_ITAIL(xbox_va) \
    RECOMP_ICALL_DO(xbox_va, 0u, 0, (esp += 4, eax = 0))

/* b38 (b38_patch.py): an indirect call that writes back only the registers
 * in s (b37) and reloads only what the x86 convention lets any callee
 * change: eax, ecx, edx, esp, the x87 top and control word. */
#ifndef RECOMP_ICALL_FILL
#if defined(RECOMP_ICALL_FULL_FILL)
#define RECOMP_ICALL_FILL 0x1FF
#else
#define RECOMP_ICALL_FILL 0x18F
#endif
#endif
#define RECOMP_ICALL_DO_MS(xbox_va, site, traced, on_fail, s) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    recomp_func_t _ff = RECOMP_FLAT_FN(_va); \
    if (__builtin_expect(_ff == (recomp_func_t)0, 0)) \
        _ff = recomp_icall_slow(_va, (uint32_t)(site), esp, (traced)); \
    if (__builtin_expect(_ff != (recomp_func_t)0, 1)) { RECOMP_ABI_CALL_MS(_va, _ff, RECOMP_ICALL_FILL, (s)); } \
    else { on_fail; } \
} while (0)
#define RECOMP_ICALL_SAFE_MS(xbox_va, saved_esp, s) \
    RECOMP_ICALL_DO_MS(xbox_va, 0u, 1, (esp = (saved_esp), eax = 0), s)
#define RECOMP_ICALL_SAFE_AT_MS(xbox_va, saved_esp, site, s) \
    RECOMP_ICALL_DO_MS(xbox_va, site, 1, (esp = (saved_esp), eax = 0), s)
#define RECOMP_ICALL_SAFE_AT_CC_MS(xbox_va, saved_esp, site, s) \
    RECOMP_ICALL_DO_MS(xbox_va, site, 1, ((void)(saved_esp), esp += 4, eax = 0), s)
#define RECOMP_ITAIL_MS(xbox_va, s) \
    RECOMP_ICALL_DO_MS(xbox_va, 0u, 0, (esp += 4, eax = 0), s)

/* ================================================================
 * Register name aliases for generated code
 *
 * Map x86 volatile register names to global variables.
 * These #defines allow the generated code to use natural register
 * names (eax, ecx, edx, esp) which the preprocessor maps to the
 * corresponding globals (g_eax, g_ecx, g_edx, g_esp).
 *
 * Only active when RECOMP_GENERATED_CODE is defined (in generated
 * .c files) to avoid polluting hand-written code.
 * ================================================================ */

#ifdef RECOMP_GENERATED_CODE
/* Register caching. Each translated function keeps the integer registers in
 * C locals (RECOMP_REGS_DECL, which postgen puts at the top of every body)
 * and writes them back to the register file only where something outside the
 * function can look: around every call (RECOMP_ABI_CALL, direct and tail
 * calls), before every return, and around setjmp/longjmp. In the register
 * file, every register access was a load or store through r9, and because a
 * guest memory store may alias the register file, each one also forced every
 * register to be reloaded -- most of the ARM code the Vita ran for a guest
 * instruction. RECOMP_NO_REG_CACHE restores the old mapping. */
#ifndef RECOMP_NO_REG_CACHE
/* The x87 stack index is cached the same way (the stack itself stays in the
 * register file: it is indexed, and copying it at every call would cost more
 * than it saves). The accessor is defined before the name is redirected. */
static inline __attribute__((always_inline)) int *recomp_fp_top_ptr(void) { return &g_fp_top; }
static inline __attribute__((always_inline)) uint16_t *recomp_fpcw_ptr(void) { return &g_fp_control_word; }
#undef g_fp_top
#define g_fp_top L_fp_top
/* The x87 control word too: every arithmetic result reads its precision
 * bits (RECOMP_FP_PC), and in the register file each read was a load the
 * compiler could not keep across guest stores. */
#undef g_fp_control_word
#define g_fp_control_word L_fpcw
/* Spill only what the function can have changed. postgen works out, per
 * function, which cached registers its own code writes (RECOMP_WMASK: bit 0
 * eax, 1 ecx, 2 edx, 3 esp, 4 ebx, 5 esi, 6 edi, 7 the x87 top, 8 the x87
 * control word). A register it never writes always equals the register file
 * -- set from it on entry, refreshed from it after every call -- so writing
 * it back is a no-op the compiler cannot prove (a guest store might alias
 * the register file). Unanalysed code uses this default: everything. */
enum { _recomp_wm = 0x1FF };
#define RECOMP_WMASK(m) enum { _recomp_wm = (m) }
#define RECOMP_SPILL1(bit, st) ((_recomp_wm & (bit)) ? (void)(st) : (void)0)
#define eax L_eax
#define ecx L_ecx
#define edx L_edx
#define esp L_esp
#define ebx L_ebx
#define esi L_esi
#define edi L_edi
#define RECOMP_REGS_DECL uint32_t L_eax = g_eax, L_ecx = g_ecx, L_edx = g_edx, L_esp = g_esp, \
    L_ebx = g_ebx, L_esi = g_esi, L_edi = g_edi; int L_fp_top = *recomp_fp_top_ptr(); \
    uint16_t L_fpcw = *recomp_fpcw_ptr()
#define RECOMP_SPILL() (RECOMP_SPILL1(0x001, g_eax = L_eax), RECOMP_SPILL1(0x002, g_ecx = L_ecx), \
    RECOMP_SPILL1(0x004, g_edx = L_edx), RECOMP_SPILL1(0x008, g_esp = L_esp), \
    RECOMP_SPILL1(0x010, g_ebx = L_ebx), RECOMP_SPILL1(0x020, g_esi = L_esi), \
    RECOMP_SPILL1(0x040, g_edi = L_edi), RECOMP_SPILL1(0x080, *recomp_fp_top_ptr() = L_fp_top), \
    RECOMP_SPILL1(0x100, *recomp_fpcw_ptr() = L_fpcw))
#define RECOMP_FILL() (L_eax = g_eax, L_ecx = g_ecx, L_edx = g_edx, L_esp = g_esp, \
    L_ebx = g_ebx, L_esi = g_esi, L_edi = g_edi, L_fp_top = *recomp_fp_top_ptr(), \
    L_fpcw = *recomp_fpcw_ptr())
#if !defined(RECOMP_ABI_CHECK) && !defined(RECOMP_CALL_PROFILE)
#define RECOMP_FILL1(m, bit, ld) (((m) & (bit)) ? (void)(ld) : (void)0)
#define RECOMP_FILL_M(m) (RECOMP_FILL1(m, 0x001, L_eax = g_eax), RECOMP_FILL1(m, 0x002, L_ecx = g_ecx), \
    RECOMP_FILL1(m, 0x004, L_edx = g_edx), RECOMP_FILL1(m, 0x008, L_esp = g_esp), \
    RECOMP_FILL1(m, 0x010, L_ebx = g_ebx), RECOMP_FILL1(m, 0x020, L_esi = g_esi), \
    RECOMP_FILL1(m, 0x040, L_edi = g_edi), RECOMP_FILL1(m, 0x080, L_fp_top = *recomp_fp_top_ptr()), \
    RECOMP_FILL1(m, 0x100, L_fpcw = *recomp_fpcw_ptr()))
#endif
/* b37 (b37_patch.py): write back only the registers in s -- the ones the
 * function has changed since its entry or its last call; the others still
 * equal the register file. The desktop check build writes everything back
 * and reports a register outside s that differed. */
#if defined(RECOMP_ABI_CHECK)
void recomp_spill_check(const char *fn, uint32_t bit);
#define RECOMP_SPILL_CK1(s, bit, l, g) (((_recomp_wm & ~(s) & (bit)) && (uint32_t)(l) != (uint32_t)(g)) ? recomp_spill_check(__func__, (bit)) : (void)0)
#define RECOMP_SPILL_S(s) (RECOMP_SPILL_CK1(s, 0x001, L_eax, g_eax), RECOMP_SPILL_CK1(s, 0x002, L_ecx, g_ecx), \
    RECOMP_SPILL_CK1(s, 0x004, L_edx, g_edx), RECOMP_SPILL_CK1(s, 0x008, L_esp, g_esp), \
    RECOMP_SPILL_CK1(s, 0x010, L_ebx, g_ebx), RECOMP_SPILL_CK1(s, 0x020, L_esi, g_esi), \
    RECOMP_SPILL_CK1(s, 0x040, L_edi, g_edi), RECOMP_SPILL_CK1(s, 0x080, L_fp_top, *recomp_fp_top_ptr()), \
    RECOMP_SPILL_CK1(s, 0x100, L_fpcw, *recomp_fpcw_ptr()), RECOMP_SPILL())
#define RECOMP_ABI_CALL_MS(va, fn, m, s) do { RECOMP_SPILL_S(s); RECOMP_ABI_CALL_M(va, fn, m); } while (0)
#elif defined(RECOMP_CALL_PROFILE)
#define RECOMP_SPILL_S(s) RECOMP_SPILL()
#define RECOMP_ABI_CALL_MS(va, fn, m, s) RECOMP_ABI_CALL(va, fn)
#else
#define RECOMP_SPILL_S(s) (RECOMP_SPILL1((s) & 0x001, g_eax = L_eax), RECOMP_SPILL1((s) & 0x002, g_ecx = L_ecx), \
    RECOMP_SPILL1((s) & 0x004, g_edx = L_edx), RECOMP_SPILL1((s) & 0x008, g_esp = L_esp), \
    RECOMP_SPILL1((s) & 0x010, g_ebx = L_ebx), RECOMP_SPILL1((s) & 0x020, g_esi = L_esi), \
    RECOMP_SPILL1((s) & 0x040, g_edi = L_edi), RECOMP_SPILL1((s) & 0x080, *recomp_fp_top_ptr() = L_fp_top), \
    RECOMP_SPILL1((s) & 0x100, *recomp_fpcw_ptr() = L_fpcw))
#define RECOMP_ABI_CALL_MS(va, fn, m, s) do { RECOMP_SPILL_S(s); (fn)(); RECOMP_FILL_M(m); RECOMP_PROF_BACK(); } while (0)
#endif
/* b93 (b93_patch.py): a direct call to a function that returns with esp = esp at the call + k (every
 * one but the few that move their return address): esp is computed, not reloaded. The check build
 * reloads it and reports a difference ([ESPK]). */
#if defined(RECOMP_ABI_CHECK)
void recomp_espk_check(uint32_t va, uint32_t got, uint32_t want);
#define RECOMP_ABI_CALL_MSK(va, fn, m, s, k) do { const uint32_t _ek = L_esp + (uint32_t)(k); \
    RECOMP_ABI_CALL_MS(va, fn, m, s); if (L_esp != _ek) recomp_espk_check((va), L_esp, _ek); } while (0)
#elif defined(RECOMP_CALL_PROFILE)
#define RECOMP_ABI_CALL_MSK(va, fn, m, s, k) RECOMP_ABI_CALL_MS(va, fn, m, s)
#else
#define RECOMP_ABI_CALL_MSK(va, fn, m, s, k) do { const uint32_t _ek = L_esp + (uint32_t)(k); \
    RECOMP_ABI_CALL_MS(va, fn, (m) & ~0x008, s); L_esp = _ek; } while (0)
#endif
#ifdef RECOMP_SPILL_ANALYZE   /* postgen's write-set analysis: only the body's own writes */
#undef RECOMP_FILL
#define RECOMP_FILL() ((void)0)
#undef RECOMP_FILL_M
#define RECOMP_FILL_M(m) ((void)0)
#undef RECOMP_REGS_DECL
#define RECOMP_REGS_DECL uint32_t L_eax, L_ecx, L_edx, L_esp, L_ebx, L_esi, L_edi; int L_fp_top; uint16_t L_fpcw
#endif
#else
#define eax g_eax
#define ecx g_ecx
#define edx g_edx
#define esp g_esp
#define ebx g_ebx
#define esi g_esi
#define edi g_edi
#define RECOMP_REGS_DECL int _recomp_no_reg_cache
#define RECOMP_SPILL() ((void)0)
#define RECOMP_FILL() ((void)0)
/* b37 without register caching: nothing is cached, nothing to write back */
#define RECOMP_SPILL_S(s) ((void)0)
#define RECOMP_ABI_CALL_MS(va, fn, m, s) RECOMP_ABI_CALL(va, fn)
#define RECOMP_ABI_CALL_MSK(va, fn, m, s, k) RECOMP_ABI_CALL(va, fn)
#undef RECOMP_FILL_M
#define RECOMP_FILL_M(m) ((void)0)
#define RECOMP_WMASK(m) ((void)0)
#endif

/* ================================================================
 * MMX register file
 *
 * The Xbox is a Pentium III and every XDK codec leans on MMX: the WMV
 * decoder's IDCT and motion compensation are almost nothing else. Modelled the
 * same way as RecompXmm -- a union of lane views over one 64-bit register --
 * because that is what the instructions are: the same bits read as bytes,
 * words or dwords.
 *
 * mm0..mm7 alias the x87 stack on real hardware. Nothing here does, and
 * nothing needs to: a title that interleaves the two calls emms between, and
 * emms is a no-op for us. Modelling the aliasing would mean giving up the
 * separate x87 model that the FPU work depends on, to reproduce a hazard the
 * hardware exists to let software avoid.
 * ================================================================ */

#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(RECOMP_NO_SIMD_NEON)
#include <arm_neon.h>
typedef union RecompMmx {
    int8x8_t   b;
    uint8x8_t  ub;
    int16x4_t  w;
    uint16x4_t uw;
    int32x2_t  d;
    uint32x2_t ud;
    uint64_t   q;
} RecompMmx;
#else
typedef union RecompMmx {
    int8_t   b[8];
    uint8_t  ub[8];
    int16_t  w[4];
    uint16_t uw[4];
    int32_t  d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;
#endif
#endif

#ifndef RECOMP_CTX_REG
extern RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
#endif
#ifndef RECOMP_CTX_REG
extern RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
#endif

static inline RecompMmx MMX_ZERO(void) { RecompMmx r; r.q = 0; return r; }

/* CVTPS2PI follows MXCSR; CVTTPS2PI truncates regardless of its rounding mode.
 * Use SSE scalar conversions to avoid touching the host x87/MMX register file.
 * Non-x86 hosts use their floating-point environment for rounding instead. */
static inline int32_t MMX_CVT_F2I(float v, int truncate)
{
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
    return truncate ? _mm_cvttss_si32(_mm_set_ss(v))
                    : _mm_cvtss_si32(_mm_set_ss(v));
#else
    double rounded = truncate ? trunc((double)v) : nearbyint((double)v);
    if (!(rounded >= -2147483648.0 && rounded <= 2147483647.0))
        return (int32_t)0x80000000u;       /* integer indefinite */
    return (int32_t)rounded;
#endif
}

static inline RecompMmx MMX_FROM_PS(float lo, float hi, int truncate)
{
    RecompMmx r;
    r.d[0] = MMX_CVT_F2I(lo, truncate);
    r.d[1] = MMX_CVT_F2I(hi, truncate);
    return r;
}

/** cvtpi2ps: two signed dwords in, two singles out, into the LOW half of the
 * destination -- lanes 2 and 3 keep whatever they held. That detail is the
 * whole instruction: code that builds a float4 from two of these relies on
 * the first one surviving the second. */
static inline RecompXmm XMM_FROM_PI(RecompXmm dst, RecompMmx src)
{
    dst.f[0] = (float)src.d[0];
    dst.f[1] = (float)src.d[1];
    return dst;
}

static inline RecompMmx MMX_MEM(uint32_t addr) {
    RecompMmx r;
    memcpy(&r, (const void *)XBOX_PTR(addr), 8);
    return r;
}

static inline void MMX_STORE(uint32_t addr, RecompMmx v) {
    memcpy((void *)XBOX_PTR(addr), &v, 8);
}

/* 64/128-bit guest accesses through one host pointer: base register plus
 * offset (one bias lookup per base register, shared by every access off
 * it) or stack/constant (the RAM bias). b18_patch.py rewrites the
 * reg+constant forms of XMM_MEM/XMM_STORE/MMX_MEM/MMX_STORE to these. */
static inline RecompXmm recomp_xmm_ldp(const void *p) { RecompXmm r; memcpy(&r, p, 16); return r; }
static inline void recomp_xmm_stp(void *p, RecompXmm v) { memcpy(p, &v, 16); }
static inline RecompMmx recomp_mmx_ldp(const void *p) { RecompMmx r; memcpy(&r, p, 8); return r; }
static inline void recomp_mmx_stp(void *p, RecompMmx v) { memcpy(p, &v, 8); }
#define XMM_MEMB(r, o)       recomp_xmm_ldp((const void *)XBOX_BPTR(r, o))
#define XMM_MEMS(a)          recomp_xmm_ldp((const void *)XBOX_SPTR(a))
#define XMM_STOREB(r, o, v)  recomp_xmm_stp((void *)XBOX_BPTR(r, o), (v))
#define XMM_STORES(a, v)     recomp_xmm_stp((void *)XBOX_SPTR(a), (v))
#define MMX_MEMB(r, o)       recomp_mmx_ldp((const void *)XBOX_BPTR(r, o))
#define MMX_MEMS(a)          recomp_mmx_ldp((const void *)XBOX_SPTR(a))
#define MMX_STOREB(r, o, v)  recomp_mmx_stp((void *)XBOX_BPTR(r, o), (v))
#define MMX_STORES(a, v)     recomp_mmx_stp((void *)XBOX_SPTR(a), (v))

static inline RecompMmx MMX_FROM32(uint32_t v) {
    RecompMmx r; r.q = 0; r.ud[0] = v; return r;
}

/* -- saturation helpers ---------------------------------------- */
static inline int16_t recomp_sat_i16(int32_t v) {
    return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}
static inline int8_t recomp_sat_i8(int32_t v) {
    return (int8_t)(v > 127 ? 127 : (v < -128 ? -128 : v));
}
static inline uint8_t recomp_sat_u8(int32_t v) {
    return (uint8_t)(v > 255 ? 255 : (v < 0 ? 0 : v));
}

static inline uint16_t recomp_sat_u16(int32_t v) {
    return (uint16_t)(v > 65535 ? 65535 : (v < 0 ? 0 : v));
}

/* -- integer arithmetic, lane-wise, wrapping -------------------- */
#define RECOMP_MMX_BINOP(NAME, LANES, FIELD, EXPR)                      \
    static inline RecompMmx NAME(RecompMmx a, RecompMmx b) {            \
        RecompMmx r; int i;                                             \
        for (i = 0; i < (LANES); i++) { (void)b; r.FIELD[i] = (EXPR); } \
        return r;                                                       \
    }

RECOMP_MMX_BINOP(MMX_PADDB, 8, b, (int8_t)((uint8_t)a.b[i] + (uint8_t)b.b[i]))
RECOMP_MMX_BINOP(MMX_PADDW, 4, w, (int16_t)((uint16_t)a.w[i] + (uint16_t)b.w[i]))
RECOMP_MMX_BINOP(MMX_PADDD, 2, d, (int32_t)((uint32_t)a.d[i] + (uint32_t)b.d[i]))
RECOMP_MMX_BINOP(MMX_PSUBB, 8, b, (int8_t)((uint8_t)a.b[i] - (uint8_t)b.b[i]))
RECOMP_MMX_BINOP(MMX_PSUBW, 4, w, (int16_t)((uint16_t)a.w[i] - (uint16_t)b.w[i]))
RECOMP_MMX_BINOP(MMX_PSUBD, 2, d, (int32_t)((uint32_t)a.d[i] - (uint32_t)b.d[i]))
RECOMP_MMX_BINOP(MMX_PADDSB, 8, b, recomp_sat_i8((int32_t)a.b[i] + b.b[i]))
RECOMP_MMX_BINOP(MMX_PADDSW, 4, w, recomp_sat_i16((int32_t)a.w[i] + b.w[i]))
RECOMP_MMX_BINOP(MMX_PSUBSB, 8, b, recomp_sat_i8((int32_t)a.b[i] - b.b[i]))
RECOMP_MMX_BINOP(MMX_PSUBSW, 4, w, recomp_sat_i16((int32_t)a.w[i] - b.w[i]))
RECOMP_MMX_BINOP(MMX_PADDUSB, 8, ub,
                 recomp_sat_u8((int32_t)a.ub[i] + b.ub[i]))
RECOMP_MMX_BINOP(MMX_PSUBUSB, 8, ub,
                 recomp_sat_u8((int32_t)a.ub[i] - b.ub[i]))
RECOMP_MMX_BINOP(MMX_PADDUSW, 4, uw,
                 recomp_sat_u16((int32_t)a.uw[i] + b.uw[i]))
RECOMP_MMX_BINOP(MMX_PSUBUSW, 4, uw,
                 recomp_sat_u16((int32_t)a.uw[i] - b.uw[i]))
RECOMP_MMX_BINOP(MMX_PMULLW, 4, w, (int16_t)((int32_t)a.w[i] * b.w[i]))
RECOMP_MMX_BINOP(MMX_PMULHW, 4, w, (int16_t)(((int32_t)a.w[i] * b.w[i]) >> 16))
RECOMP_MMX_BINOP(MMX_PAVGB, 8, ub, (uint8_t)(((int32_t)a.ub[i] + b.ub[i] + 1) >> 1))
RECOMP_MMX_BINOP(MMX_PAVGW, 4, uw, (uint16_t)(((int32_t)a.uw[i] + b.uw[i] + 1) >> 1))
RECOMP_MMX_BINOP(MMX_PMINSW, 4, w, (a.w[i] < b.w[i] ? a.w[i] : b.w[i]))
RECOMP_MMX_BINOP(MMX_PMAXSW, 4, w, (a.w[i] > b.w[i] ? a.w[i] : b.w[i]))
RECOMP_MMX_BINOP(MMX_PCMPEQB, 8, b, (int8_t)(a.b[i] == b.b[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPEQW, 4, w, (int16_t)(a.w[i] == b.w[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPEQD, 2, d, (int32_t)(a.d[i] == b.d[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTB, 8, b, (int8_t)(a.b[i] > b.b[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTW, 4, w, (int16_t)(a.w[i] > b.w[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTD, 2, d, (int32_t)(a.d[i] > b.d[i] ? -1 : 0))

/* pmaddwd: multiply signed words, add adjacent pairs into dwords. */
static inline RecompMmx MMX_PMADDWD(RecompMmx a, RecompMmx b) {
    RecompMmx r;
    r.d[0] = (int32_t)a.w[0] * b.w[0] + (int32_t)a.w[1] * b.w[1];
    r.d[1] = (int32_t)a.w[2] * b.w[2] + (int32_t)a.w[3] * b.w[3];
    return r;
}

/* -- bitwise ---------------------------------------------------- */
static inline RecompMmx MMX_PAND(RecompMmx a, RecompMmx b)  { RecompMmx r; r.q = a.q & b.q; return r; }
static inline RecompMmx MMX_PANDN(RecompMmx a, RecompMmx b) { RecompMmx r; r.q = ~a.q & b.q; return r; }
static inline RecompMmx MMX_POR(RecompMmx a, RecompMmx b)   { RecompMmx r; r.q = a.q | b.q; return r; }
static inline RecompMmx MMX_PXOR(RecompMmx a, RecompMmx b)  { RecompMmx r; r.q = a.q ^ b.q; return r; }

/* -- shifts -----------------------------------------------------
 * A count at or past the lane width gives zero for the logical shifts and a
 * full sign fill for the arithmetic ones. The count is the whole 64-bit
 * register, not one lane, and it is unsigned -- a negative-looking count is a
 * huge one, which saturates the same way.
 */
#define RECOMP_MMX_SHIFT(NAME, LANES, FIELD, WIDTH, OP)                 \
    static inline RecompMmx NAME(RecompMmx a, uint64_t cnt) {           \
        RecompMmx r; int i;                                             \
        for (i = 0; i < (LANES); i++)                                   \
            r.FIELD[i] = (cnt >= (WIDTH)) ? 0 : (OP);                   \
        return r;                                                       \
    }
RECOMP_MMX_SHIFT(MMX_PSLLW, 4, uw, 16, (uint16_t)(a.uw[i] << cnt))
RECOMP_MMX_SHIFT(MMX_PSRLW, 4, uw, 16, (uint16_t)(a.uw[i] >> cnt))
RECOMP_MMX_SHIFT(MMX_PSLLD, 2, ud, 32, (uint32_t)(a.ud[i] << cnt))
RECOMP_MMX_SHIFT(MMX_PSRLD, 2, ud, 32, (uint32_t)(a.ud[i] >> cnt))

static inline RecompMmx MMX_PSLLQ(RecompMmx a, uint64_t cnt) {
    RecompMmx r; r.q = (cnt >= 64) ? 0 : (a.q << cnt); return r;
}
static inline RecompMmx MMX_PSRLQ(RecompMmx a, uint64_t cnt) {
    RecompMmx r; r.q = (cnt >= 64) ? 0 : (a.q >> cnt); return r;
}
static inline RecompMmx MMX_PSRAW(RecompMmx a, uint64_t cnt) {
    RecompMmx r; int i; uint64_t c = (cnt >= 16) ? 15 : cnt;
    for (i = 0; i < 4; i++) r.w[i] = (int16_t)(a.w[i] >> c);
    return r;
}
static inline RecompMmx MMX_PSRAD(RecompMmx a, uint64_t cnt) {
    RecompMmx r; int i; uint64_t c = (cnt >= 32) ? 31 : cnt;
    for (i = 0; i < 2; i++) r.d[i] = (int32_t)(a.d[i] >> c);
    return r;
}

/* -- unpack / pack ---------------------------------------------- */
static inline RecompMmx MMX_PUNPCKLBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) { r.ub[i*2] = a.ub[i]; r.ub[i*2+1] = b.ub[i]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKHBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) { r.ub[i*2] = a.ub[i+4]; r.ub[i*2+1] = b.ub[i+4]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKLWD(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) { r.uw[i*2] = a.uw[i]; r.uw[i*2+1] = b.uw[i]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKHWD(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) { r.uw[i*2] = a.uw[i+2]; r.uw[i*2+1] = b.uw[i+2]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKLDQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.ud[0] = a.ud[0]; r.ud[1] = b.ud[0]; return r;
}
static inline RecompMmx MMX_PUNPCKHDQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.ud[0] = a.ud[1]; r.ud[1] = b.ud[1]; return r;
}
static inline RecompMmx MMX_PACKSSWB(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.b[i]     = recomp_sat_i8(a.w[i]);
    for (i = 0; i < 4; i++) r.b[i + 4] = recomp_sat_i8(b.w[i]);
    return r;
}
static inline RecompMmx MMX_PACKUSWB(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.ub[i]     = recomp_sat_u8(a.w[i]);
    for (i = 0; i < 4; i++) r.ub[i + 4] = recomp_sat_u8(b.w[i]);
    return r;
}
static inline RecompMmx MMX_PACKSSDW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) r.w[i]     = recomp_sat_i16(a.d[i]);
    for (i = 0; i < 2; i++) r.w[i + 2] = recomp_sat_i16(b.d[i]);
    return r;
}

/* -- word insert / extract / shuffle ----------------------------- */
static inline RecompMmx MMX_PSHUFW(RecompMmx a, uint32_t imm) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.uw[i] = a.uw[(imm >> (i * 2)) & 3];
    return r;
}
static inline RecompMmx MMX_PINSRW(RecompMmx a, uint32_t v, uint32_t imm) {
    RecompMmx r = a; r.uw[imm & 3] = (uint16_t)v; return r;
}
static inline uint32_t MMX_PEXTRW(RecompMmx a, uint32_t imm) {
    return (uint32_t)a.uw[imm & 3];
}
static inline uint32_t MMX_PMOVMSKB(RecompMmx a) {
    uint32_t m = 0; int i;
    for (i = 0; i < 8; i++) if (a.ub[i] & 0x80) m |= (1u << i);
    return m;
}
static inline RecompMmx MMX_PSADBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i; uint32_t s = 0;
    for (i = 0; i < 8; i++)
        s += (uint32_t)(a.ub[i] > b.ub[i] ? a.ub[i] - b.ub[i] : b.ub[i] - a.ub[i]);
    r.q = 0; r.uw[0] = (uint16_t)s;
    return r;
}

#include "recomp_simd_neon.h"   /* ARM: NEON versions of the hot helpers */
#define xmm0 g_xmm0
#define xmm1 g_xmm1
#define xmm2 g_xmm2
#define xmm3 g_xmm3
#define xmm4 g_xmm4
#define xmm5 g_xmm5
#define xmm6 g_xmm6
#define xmm7 g_xmm7
#define mm0 g_mm0
#define mm1 g_mm1
#define mm2 g_mm2
#define mm3 g_mm3
#define mm4 g_mm4
#define mm5 g_mm5
#define mm6 g_mm6
#define mm7 g_mm7
/* ebp is NOT global - it's local in each function.
 * For __SEH_prolog/epilog, use g_seh_ebp to bridge. */
#endif

/* ================================================================
 * Forward declarations for translated functions
 *
 * These are generated by the recompiler and included per-file.
 * The recomp_funcs.h header (generated) declares all translated
 * function prototypes.
 * ================================================================ */

/* An instruction the lifter has no translation for.
 *
 * The lifter used to emit a bare "TODO: mnemonic" C comment at such a site,
 * and a comment is a no-op: the instruction vanished, the guest carried
 * on, and nothing at runtime could say the site had been reached. Wreckless
 * died inside RtlAllocateHeap because `bsf` was a comment; Half-Life 2 painted
 * its intro red because `cvtpi2ps` was. Each was found by working backwards
 * from a subsystem failure that had nothing to do with the cause.
 *
 * Now the site calls this, with the instruction text and its guest address.
 * The instruction is STILL a no-op -- this changes no behaviour -- but the run
 * says which untranslated sites it reached, how often, and with what register
 * state, and with RECOMP_UNIMPL_TRAP=1 it stops at the first one. The lifter
 * keeps the comment beside the call so `grep TODO:` over a gen tree still
 * enumerates every site whether or not it is ever reached. */
void recomp_unimpl(const char *text, uint32_t va);
#define RECOMP_UNIMPL(_text, _va) recomp_unimpl((_text), (_va))

/* x86 behaviour the ARM does not share (postgen.py routes the sites here).
 *
 * Shift counts: x86 masks a CL count to five bits; an ARM register shift
 * uses the whole low byte, so a count of 32-255 gives 0 there instead of
 * shifting by count & 31.
 *
 * cvttss2si / cvtss2si: a value outside int32 (or NaN) gives 0x80000000 on
 * x86; a C cast on the ARM saturates to INT32_MAX / INT32_MIN and turns NaN
 * into 0. cvtss2si also rounds (to nearest, the MXCSR default) where a C
 * cast truncates.
 *
 * RECOMP_DIVERGE_COUNT (a diagnostic build) counts how often either case
 * comes up, to see whether the ARM would have gone a different way. */
#if !defined(__vita__) && !defined(RECOMP_VITA_SHAPE) && !defined(RECOMP_DIVERGE_COUNT)
#define RECOMP_DIVERGE_COUNT 1
#endif
#ifdef RECOMP_DIVERGE_COUNT
extern uint32_t g_recomp_div_shift, g_recomp_div_cvt;
extern const char *g_recomp_div_shift_fn, *g_recomp_div_cvt_fn;
#define RECOMP_DIV_NOTE(cnt, var, fn) ((cnt)++, (var) = (fn))
#else
#define RECOMP_DIV_NOTE(cnt, var, fn) ((void)(fn))
#endif
static inline __attribute__((always_inline)) uint32_t recomp_shcnt(uint32_t c, const char *fn)
{
    if (c >= 32u) RECOMP_DIV_NOTE(g_recomp_div_shift, g_recomp_div_shift_fn, fn);
    return c & 31u;
}
static inline __attribute__((always_inline)) int32_t recomp_cvtt_f2i(float v, const char *fn)
{
    if (__builtin_expect(!(v >= -2147483648.0f && v < 2147483648.0f), 0)) {
        RECOMP_DIV_NOTE(g_recomp_div_cvt, g_recomp_div_cvt_fn, fn);
        return (int32_t)0x80000000u;
    }
    return (int32_t)v;
}
static inline __attribute__((always_inline)) int32_t recomp_cvt_f2i(float v, const char *fn)
{
    if (__builtin_expect(!(v >= -2147483648.0f && v < 2147483648.0f), 0)) {
        RECOMP_DIV_NOTE(g_recomp_div_cvt, g_recomp_div_cvt_fn, fn);
        return (int32_t)0x80000000u;
    }
    return (int32_t)nearbyintf(v);
}
#define SHCNT(r)     recomp_shcnt(LO8(r), __func__)
#define CVTTSS2SI(v) recomp_cvtt_f2i((v), __func__)
#define CVTSS2SI(v)  recomp_cvt_f2i((v), __func__)

#endif /* RECOMP_TYPES_H */
