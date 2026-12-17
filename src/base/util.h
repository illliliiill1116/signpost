/*
 * util.h -- small helpers shared by every layer: branch hints, spin hint,
 * assertions, and the relaxed/acquire/release access macros.
 *
 * Shared words (anything another thread may read while we write it) are always
 * accessed through the SP_* atomic macros, even when relaxed. A plain access to
 * a word that races with a writer is undefined behaviour in C11, and the
 * compiler is allowed to tear or re-load it; a relaxed atomic is free on every
 * mainstream ISA and rules that out. Ordering is then added explicitly, where
 * it is needed and explained (see lock.h).
 */
#ifndef SP_UTIL_H
#define SP_UTIL_H

#include <stdio.h>
#include <stdlib.h>
#include "base/config.h"

#define SP_LIKELY(x)   __builtin_expect(!!(x), 1)
#define SP_UNLIKELY(x) __builtin_expect(!!(x), 0)

/* SP_YIELD gives the core to another thread: a waiter whose lock holder was preempted lets it run */
#if defined(SP_NO_PAUSE)        /* test/model-checking: GenMC sees a spin loop only if its body does nothing */
#  define SP_CPU_RELAX() ((void)0)
#  define SP_YIELD()     ((void)0)
#else
#  include <sched.h>
#  define SP_YIELD()     ((void)sched_yield())
#endif
#if defined(SP_NO_PAUSE)
#elif defined(__x86_64__) || defined(__i386__)
#  define SP_CPU_RELAX() __builtin_ia32_pause()
#elif defined(__aarch64__)
#  define SP_CPU_RELAX() __asm__ volatile("yield" ::: "memory")
#else
#  define SP_CPU_RELAX() ((void)0)
#endif

#define SP_ALIGNED_CL __attribute__((aligned(SP_CACHE_LINE)))

/* ---- assertions: on with SP_CHECKS, compiled out (but still parsed) otherwise ---- */
#if SP_CHECKS
#  define SP_ASSERT(c)                                                          \
     do {                                                                       \
         if (SP_UNLIKELY(!(c))) {                                               \
             fprintf(stderr, "%s:%d: SP_ASSERT(%s) failed\n", __FILE__, __LINE__, #c); \
             abort();                                                           \
         }                                                                      \
     } while (0)
#else
#  define SP_ASSERT(c) ((void)sizeof(c))
#endif

/*
 * ---- atomic access to a shared word ----
 * Generic (__atomic_load / __atomic_store), so any word-sized type goes through them; the code is the
 * same as with the _n forms. A word at most: a wider object would not be lock-free (keys: sp_key_rd).
 * The local copy needs x's type without const or volatile: __typeof_unqual__ from GCC 14 and Clang 19,
 * before that the type of an rvalue, which has no qualifiers (the comma makes one, with no promotion).
 */
#if (defined(__clang__) && __clang_major__ >= 19) || (!defined(__clang__) && __GNUC__ >= 14)
#  define SP_UNQUAL_(x) __typeof_unqual__(x)
#else
#  define SP_UNQUAL_(x) __typeof__(((void)0, (x)))
#endif
#define SP_ATOMIC_RD_(x, o) ({ _Static_assert(sizeof(x) <= 8, "a word at most (keys: sp_key_rd)"); \
                               SP_UNQUAL_(x) sp_rd_v_; __atomic_load(&(x), &sp_rd_v_, (o)); sp_rd_v_; })
#define SP_ATOMIC_WR_(x, v, o) do { _Static_assert(sizeof(x) <= 8, "a word at most (keys: sp_key_wr)"); \
                                    SP_UNQUAL_(x) sp_wr_v_ = (v); __atomic_store(&(x), &sp_wr_v_, (o)); } while (0)
#define SP_RD(x)          SP_ATOMIC_RD_(x, __ATOMIC_RELAXED)
#define SP_WR(x, v)       SP_ATOMIC_WR_(x, v, __ATOMIC_RELAXED)
#define SP_RD_ACQ(x)      SP_ATOMIC_RD_(x, __ATOMIC_ACQUIRE)
#define SP_WR_REL(x, v)   SP_ATOMIC_WR_(x, v, __ATOMIC_RELEASE)
/* strong CAS, relaxed; `e` is a pointer to the expected value (updated on failure) */
#define SP_CAS(x, e, d)   __atomic_compare_exchange_n(&(x), (e), (d), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)

#endif
