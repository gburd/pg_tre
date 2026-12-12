/* SPDX-License-Identifier: MIT */
/*
 * Copyright (c) 2014 Christoph Rupp <chris@crupp.de>.
 * Copyright (c) 2024 Gregory Burd <greg@burd.me>.  All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#if !defined(_MSC_VER)
#include <sys/types.h>
#endif

/* Expose the full struct definition from <sm.h> to this translation
 * unit; the library needs the layout, consumers get it only via
 * SM_EXPOSE_STRUCT. */
#define SM_INTERNAL
#include "pg_tre/sparsemap.h"
#if defined(__BMI2__) && defined(__x86_64__)
#include <immintrin.h>
#define SM_HAVE_PDEP64 1
#endif
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Portability shims.
 *
 * sparsemap leans on four compiler builtins in its hot paths.  On gcc
 * and clang they expand to the corresponding __builtin_*; on MSVC to
 * the matching intrinsic; on unknown compilers they fall back to a
 * no-op (prefetch) or a portable scalar implementation (popcount,
 * ctz, clz).  Kept inline here so the library is exactly two files,
 * sm.h and sm.c, with nothing else to vendor.
 *
 *	SM_PREFETCH(addr)   Hot-loop prefetch hint.  Non-binding; safe
 *			    to drop on toolchains without the intrinsic.
 *	SM_POPCOUNT64(x)    Population count of a 64-bit value (see the
 *			    note on x86 below).
 *	SM_CTZ64(x)	    Count trailing zeros (undefined on x == 0;
 *			    the caller must guard).
 *	SM_CLZ64(x)	    Count leading zeros (undefined on x == 0;
 *			    the caller must guard).
 *
 * Each macro may be overridden by the consumer: define it before
 * including this translation unit (e.g. on the compiler command line
 * with -DSM_POPCOUNT64=my_popcount) and sparsemap uses your version
 * verbatim, skipping the built-in detection below.  This lets a host
 * environment route these primitives through its own intrinsics
 * (for example PostgreSQL's pg_popcount64 / pg_rightmost_one_pos64).
 * The override must have the same call signature and return an int
 * (popcount/ctz/clz) or evaluate to void (prefetch).
 */

#ifndef SM_PREFETCH
#if defined(__GNUC__) || defined(__clang__)
#define SM_PREFETCH(addr) __builtin_prefetch((addr), 0, 1)
#elif defined(_MSC_VER)
#include <intrin.h>
#if defined(_M_ARM64) || defined(_M_ARM)
#define SM_PREFETCH(addr) __prefetch((const void *)(addr))
#elif defined(_M_X64) || defined(_M_IX86)
#define SM_PREFETCH(addr) _mm_prefetch((const char *)(addr), _MM_HINT_T0)
#else
#define SM_PREFETCH(addr) ((void)0)
#endif
#else
#define SM_PREFETCH(addr) ((void)0)
#endif
#endif /* SM_PREFETCH */

/*
 * On x86 without POPCNT (the default x86-64 target), gcc turns
 * __builtin_popcountll into a call to libgcc's __popcountdi2.  The
 * inline SWAR form below measured 6-34% faster than that call on
 * contains, rank and select over chunks, so x86 uses it unless the
 * build enables POPCNT (e.g., -mpopcnt or -march=x86-64-v2), where the
 * builtin is one instruction.  Other gcc/clang targets keep the builtin.
 */
#ifndef SM_POPCOUNT64
#if (defined(__GNUC__) || defined(__clang__)) &&                     \
    (defined(__POPCNT__) || !(defined(__x86_64__) || defined(__i386__)))
#define SM_POPCOUNT64(x) ((int)__builtin_popcountll((uint64_t)(x)))
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>
#define SM_POPCOUNT64(x) ((int)__popcnt64((unsigned __int64)(x)))
#else
/*
 * SWAR fallback (Sebastiano Vigna, broadword popcount).  Twelve ops,
 * no table, roughly 3-5x slower than a hardware popcnt.
 */
static inline int
sm_swar_popcount64(uint64_t x)
{
	x = x - ((x >> 1) & UINT64_C(0x5555555555555555));
	x = (x & UINT64_C(0x3333333333333333)) + ((x >> 2) & UINT64_C(0x3333333333333333));
	x = (x + (x >> 4)) & UINT64_C(0x0F0F0F0F0F0F0F0F);
	return ((int)((x * UINT64_C(0x0101010101010101)) >> 56));
}
#define SM_POPCOUNT64(x) sm_swar_popcount64((uint64_t)(x))
#endif
#endif /* SM_POPCOUNT64 */

#ifndef SM_CTZ64
#if defined(__GNUC__) || defined(__clang__)
#define SM_CTZ64(x) __builtin_ctzll((uint64_t)(x))
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>
static inline int
sm_msvc_ctz64(uint64_t x)
{
	unsigned long idx;
	_BitScanForward64(&idx, (unsigned __int64)x);
	return ((int)idx);
}
#define SM_CTZ64(x) sm_msvc_ctz64((uint64_t)(x))
#else
/* Portable bit-binary-search fallback.  Six branches, no intrinsics. */
static inline int
sm_swar_ctz64(uint64_t x)
{
	int n = 0;
	if (!(x & UINT64_C(0xFFFFFFFF))) {
		n += 32;
		x >>= 32;
	}
	if (!(x & UINT64_C(0xFFFF))) {
		n += 16;
		x >>= 16;
	}
	if (!(x & UINT64_C(0xFF))) {
		n += 8;
		x >>= 8;
	}
	if (!(x & UINT64_C(0xF))) {
		n += 4;
		x >>= 4;
	}
	if (!(x & UINT64_C(0x3))) {
		n += 2;
		x >>= 2;
	}
	if (!(x & UINT64_C(0x1))) {
		n += 1;
	}
	return (n);
}
#define SM_CTZ64(x) sm_swar_ctz64((uint64_t)(x))
#endif
#endif /* SM_CTZ64 */

#ifndef SM_CLZ64
#if defined(__GNUC__) || defined(__clang__)
#define SM_CLZ64(x) __builtin_clzll((uint64_t)(x))
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>
static inline int
sm_msvc_clz64(uint64_t x)
{
	unsigned long idx;
	_BitScanReverse64(&idx, (unsigned __int64)x);
	return (63 - (int)idx);
}
#define SM_CLZ64(x) sm_msvc_clz64((uint64_t)(x))
#else
static inline int
sm_swar_clz64(uint64_t x)
{
	int n = 0;
	if (!(x & UINT64_C(0xFFFFFFFF00000000))) {
		n += 32;
		x <<= 32;
	}
	if (!(x & UINT64_C(0xFFFF000000000000))) {
		n += 16;
		x <<= 16;
	}
	if (!(x & UINT64_C(0xFF00000000000000))) {
		n += 8;
		x <<= 8;
	}
	if (!(x & UINT64_C(0xF000000000000000))) {
		n += 4;
		x <<= 4;
	}
	if (!(x & UINT64_C(0xC000000000000000))) {
		n += 2;
		x <<= 2;
	}
	if (!(x & UINT64_C(0x8000000000000000))) {
		n += 1;
	}
	return (n);
}
#define SM_CLZ64(x) sm_swar_clz64((uint64_t)(x))
#endif
#endif /* SM_CLZ64 */

/*
 * Diagnostic and assertion hooks.
 *
 * sparsemap reports internal invariant violations through three
 * macros, each independently overridable by the consumer (define it
 * before this translation unit is compiled, e.g. with -D on the
 * command line):
 *
 *	__sm_assert(expr)
 *		Evaluated wherever the library checks an internal
 *		invariant.  The built-in forms below are active only
 *		under SPARSEMAP_DIAGNOSTIC; in a normal build the
 *		default is ((void)0).  A host that wants its own
 *		assertion machinery (PostgreSQL's Assert(), the C
 *		standard assert(), an abort-on-fail check) defines
 *		__sm_assert to route there.
 *
 *	__sm_diag(fmt, ...)
 *		printf-style debug logging.  Default is ((void)0)
 *		outside SPARSEMAP_DIAGNOSTIC.  A host that wants the
 *		messages routed to its logger (PostgreSQL's elog,
 *		syslog, a ring buffer) defines __sm_diag.
 *
 *	__sm_when_diag(stmt)
 *		Guards diagnostic-only statement blocks (chunk dumps
 *		and the like).  Expands to `if (1) stmt` when
 *		diagnostics are on, `if (0) stmt` otherwise, so the
 *		compiler still type-checks the block but drops it.
 *
 * If a consumer overrides __sm_diag but not __sm_assert (or vice
 * versa) the un-overridden macro keeps its default.  When the
 * consumer overrides __sm_diag, the built-in __sm_diag_ sink below
 * is not compiled, so it costs nothing.
 */

#if defined(SPARSEMAP_DIAGNOSTIC) && !defined(__sm_diag)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wvariadic-macros"
#define __sm_diag(format, ...) \
	__sm_diag_(__FILE__, __LINE__, __func__, format, ##__VA_ARGS__)
#pragma GCC diagnostic pop
void
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 4, 5)))
#endif
    __sm_diag_(const char *file,
    const int line, const char *func, const char *format, ...)
{
	va_list args = { 0 };
	fprintf(stderr, "%s:%d:%s(): ", file, line, func);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
}
#endif

#if defined(SPARSEMAP_DIAGNOSTIC) && !defined(__sm_assert)
#define __sm_assert(expr)                                               \
	if (!(expr))                                                    \
	fprintf(stderr, "%s:%d:%s(): assertion failed! %s\n", __FILE__, \
	    __LINE__, __func__, #expr)
#endif

#if defined(SPARSEMAP_DIAGNOSTIC) && !defined(__sm_when_diag)
#define __sm_when_diag(expr) \
	if (1)               \
	expr
#endif

/* Defaults for any hook the consumer did not supply and that the
 * diagnostic build did not define above. */
#ifndef __sm_diag
#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static inline void
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
__sm_diag_noop(const char *format, ...)
{
	(void)format;
}
#define __sm_diag __sm_diag_noop
#endif
#ifndef __sm_assert
#define __sm_assert(expr) ((void)0)
#endif
#ifndef __sm_when_diag
#define __sm_when_diag(expr) \
	if (0)               \
	expr
#endif

#define IS_8_BYTE_ALIGNED(addr) (((uintptr_t)(addr) & 0x7) == 0)

/*
 * Branch-prediction hints.  These are no-ops on compilers that don't
 * understand __builtin_expect; on gcc/clang they let the optimizer
 * lay out the hot path inline and push the cold path off the icache.
 */
#if defined(__GNUC__) || defined(__clang__)
#define SM_LIKELY(cond)   __builtin_expect(!!(cond), 1)
#define SM_UNLIKELY(cond) __builtin_expect(!!(cond), 0)
#else
#define SM_LIKELY(cond)   (cond)
#define SM_UNLIKELY(cond) (cond)
#endif

/*
 * Function-attribute shims (see sm.h for SM_ALIGNED / ssize_t).
 * SM_ALWAYS_INLINE is a complete declaration prefix that replaces the
 * usual "static inline": on gcc/clang it forces inlining, on MSVC it
 * uses __forceinline, elsewhere it degrades to a plain static inline.
 * SM_HOT marks a hot function.
 * SM_WARN_UNUSED makes the compiler complain when a return value that
 * reports failure is discarded; it is how the "someone checked the
 * capacity" invariant is enforced at compile time rather than by an
 * assert that vanishes in release builds.
 */
#if defined(__GNUC__) || defined(__clang__)
#define SM_ALWAYS_INLINE static inline __attribute__((always_inline))
#define SM_HOT __attribute__((hot))
#define SM_WARN_UNUSED __attribute__((warn_unused_result))
#elif defined(_MSC_VER)
#define SM_ALWAYS_INLINE static __forceinline
#define SM_HOT
#define SM_WARN_UNUSED _Check_return_
#else
#define SM_ALWAYS_INLINE static inline
#define SM_HOT
#define SM_WARN_UNUSED
#endif

typedef uint64_t __sm_bitvec_t;

/*
 * __sm_idx_t: the type of a chunk-start offset -- the absolute,
 * chunk-aligned bit index that prefixes every chunk in the serialized
 * buffer.  It is uint64_t so the map addresses the full 64-bit index
 * space the public API advertises (SM_IDX_MAX == UINT64_MAX).
 *
 * This is an internal type, never exposed in <sm.h>; the public API
 * uses uint64_t for every bit location.  It exists as the single point
 * of control for the on-disk index width: SM_SIZEOF_OVERHEAD and the
 * __sm_load_idx / __sm_store_idx helpers all derive their width from
 * sizeof(__sm_idx_t), so the serialized format width is defined in
 * exactly one place.  (A 32-bit __sm_idx_t was the cause of the
 * pre-4.0 truncation bug for indices >= 2^32; keeping the width here,
 * named, makes it a one-line, reviewable decision.)
 */
typedef uint64_t __sm_idx_t;

/*
 * __sm_bitvec_unaligned_t: a 64-bit unsigned alias that the compiler
 * treats as having 1-byte alignment, so loads and stores through a
 * pointer of this type emit unaligned-safe code.
 *
 * The on-disk layout prefixes each chunk with an 8-byte start offset
 * (and the map with an 8-byte chunk-count header), so chunk
 * descriptors are naturally 8-aligned within m_data.  This typedef is
 * retained as defense-in-depth: a caller-supplied wrap() buffer may be
 * arbitrarily aligned, and accessing the descriptor through a plain
 * uint64_t * would then trip UBSan and trap on strict-alignment cpus.
 *
 * gcc and clang lower the unaligned access to whatever the platform
 * requires (a single load on x86_64, two byte-shuffled half-loads on
 * a strict-alignment cpu).  Zero overhead on the common targets.
 */
#if defined(__GNUC__) || defined(__clang__)
typedef uint64_t __attribute__((aligned(1))) __sm_bitvec_unaligned_t;
#elif defined(_MSC_VER)
typedef uint64_t __unaligned __sm_bitvec_unaligned_t;
#else
typedef uint64_t __sm_bitvec_unaligned_t;
#endif

/*
 * __sm_chunk_t holds only a pointer; the unaligned-safe access is a
 * property of the pointee type (__sm_bitvec_unaligned_t), so the
 * struct itself needs no special alignment.
 */
typedef struct {
	__sm_bitvec_unaligned_t *m_data;
} __sm_chunk_t;

typedef struct {
	size_t rem;
	size_t pos;
} __sm_chunk_rank_t;

/*
 * The exclusive end start + n of a chunk or run, saturated at UINT64_MAX.
 * The top chunk [2^64 - 2048, 2^64) ends at 2^64, which wraps to 0 in
 * uint64_t and makes that chunk look as if it ended before everything.
 * Saturating keeps every comparison against a member index exact,
 * because UINT64_MAX is SM_IDX_MAX and never a member.
 */
static inline uint64_t
__sm_end(uint64_t start, uint64_t n)
{
	return (start > UINT64_MAX - n ? UINT64_MAX : start + n);
}

/*
 * Unaligned-safe load and store helpers.
 *
 * sparsemap's on-disk layout places the 8-byte chunk-count header and
 * the 8-byte per-chunk start offsets at 8-byte boundaries within
 * m_data, naturally aligned for the cpu.  A caller-supplied wrap()
 * buffer, however, may be arbitrarily aligned.
 *
 * However, the pre-fix idiom (`*(__sm_idx_t *)p`) is technically UB
 * under the strict-aliasing rule when `p` is `uint8_t *`, and UBSan
 * complains.  More importantly, on strict-alignment cpus (some
 * RISC-V configurations, ARMv5, certain embedded platforms) a
 * misaligned access traps.  The memcpy idiom below is portable
 * across all of these.  Modern compilers (gcc 4.8+, clang 3.x+)
 * lower a `memcpy` of a fixed small size to a single native
 * load/store -- zero overhead on x86_64 and aarch64.
 *
 * See docs/ARCHITECTURE.md for the on-disk layout invariants.
 */
static inline __sm_idx_t
__sm_load_idx(const uint8_t *p)
{
	__sm_idx_t v;
	memcpy(&v, p, sizeof(v));
	return (v);
}

static inline void
__sm_store_idx(uint8_t *p, const __sm_idx_t v)
{
	memcpy(p, &v, sizeof(v));
}

/*
 * The chunk-count header occupies SM_SIZEOF_OVERHEAD (8) bytes at the
 * start of m_data.  Through v5.0 the count was stored as a uint32_t
 * (the low 4 bytes), capping a map at 2^32-1 chunks; the high 4 bytes
 * were always zero (sm_create / sm_clear memset the whole buffer, and
 * sm_deserialize copies a body whose high bytes are likewise zero).
 *
 * v5.1 widens the count to uint64_t using the full 8-byte slot.  This
 * is wire-compatible in both directions: a v5.1 reader sees the same
 * value in a v5.0 stream (high bytes zero), and a v5.1 writer storing
 * a count < 2^32 produces byte-identical output.  The ceiling now
 * exceeds the addressable index space, so the chunk count is no
 * longer a binding limit for any consumer.
 */
static inline uint64_t
__sm_load_u64(const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, sizeof(v));
	return (v);
}

static inline void
__sm_store_u64(uint8_t *p, const uint64_t v)
{
	memcpy(p, &v, sizeof(v));
}

enum __SM_CHUNK_INFO {
	/* metadata overhead: sizeof(__sm_idx_t) bytes for the chunk-start
	 * offset / chunk-count header (8 bytes) */
	SM_SIZEOF_OVERHEAD = sizeof(__sm_idx_t),

	/* number of bits that can be stored in a __sm_bitvec_t */
	SM_BITS_PER_VECTOR = sizeof(__sm_bitvec_t) * 8,

	/* number of flags that can be stored in a single index byte */
	SM_FLAGS_PER_INDEX_BYTE = 4,

	/* number of flags that can be stored in the index */
	SM_FLAGS_PER_INDEX = sizeof(__sm_bitvec_t) * SM_FLAGS_PER_INDEX_BYTE,

	/* maximum capacity of a __sm_chunk_t (in bits) */
	SM_CHUNK_MAX_CAPACITY = SM_BITS_PER_VECTOR * SM_FLAGS_PER_INDEX,

	/* maximum capacity of a __sm_chunk_t (31 bits of the RLE) */
	SM_CHUNK_RLE_MAX_CAPACITY = 0x7FFFFFFF,

	/* minimum capacity of a __sm_chunk_t (in bits) */
	SM_CHUNK_MIN_CAPACITY = SM_BITS_PER_VECTOR - 2,

	/* maximum length of a __sm_chunk_t (31 bits of the RLE) */
	SM_CHUNK_RLE_MAX_LENGTH = 0x7FFFFFFF,

	/* largest RLE capacity (and so length) a writer produces: the
	 * largest multiple of SM_CHUNK_MAX_CAPACITY within the 31-bit
	 * fields, so the chunk after it starts on a chunk boundary */
	SM_CHUNK_RLE_MAX_BODY = 0x7FFFF800,

	/* __sm_bitvec_t payload is all zeros (2#00) */
	SM_PAYLOAD_ZEROS = 0,

	/* __sm_bitvec_t payload is all ones (2#11) */
	SM_PAYLOAD_ONES = 3,

	/* __sm_bitvec_t payload is mixed (2#10) */
	SM_PAYLOAD_MIXED = 2,

	/* __sm_bitvec_t is not used (2#01) */
	SM_PAYLOAD_NONE = 1,

	/* a mask for checking flags (2 bits, 2#11) */
	SM_FLAG_MASK = 3,

	/* return code for set(): ok, no further action required */
	SM_OK = 0,

	/* return code for set(): needs to grow this __sm_chunk_t */
	SM_NEEDS_TO_GROW = 1,

	/* return code for set(): needs to shrink this __sm_chunk_t */
	SM_NEEDS_TO_SHRINK = 2
};

/* Check (f) in sm_validate and __sm_canon_none find the highest
 * data-bearing slot by masking the HIGH bit of every flag (0xAAAA...).
 * That is only right while ONES and MIXED are exactly the two flags with
 * the high bit set. */
_Static_assert((SM_PAYLOAD_ONES & 2) != 0 && (SM_PAYLOAD_MIXED & 2) != 0 &&
    (SM_PAYLOAD_NONE & 2) == 0 && (SM_PAYLOAD_ZEROS & 2) == 0,
    "check (f) in sm_validate relies on the flag encoding");

/* Used when separating an RLE chunk into 2-3 chunks */
typedef struct {
	struct {
		uint8_t *p;          /* pointer into m_data */
		size_t offset;       /* offset in m_data */
		__sm_chunk_t *chunk; /* chunk to be split */
		__sm_idx_t start;    /* start of chunk */
		size_t length;       /* initial length of chunk */
		size_t capacity;     /* the capacity of this RLE chunk */
	} target;

	struct {
		uint8_t *p;   /* location in buf */
		uint64_t idx; /* chunk-aligned to idx */
		size_t size;  /* byte size of this chunk */
	} pivot;

	struct {
		__sm_idx_t start;
		uint64_t end;
		uint8_t *p;
		size_t size;
		__sm_chunk_t c;
	} ex[2]; /* 0 is "on the left", 1 is "on the right" */

	SM_ALIGNAS(
	    __sm_bitvec_t) uint8_t buf[(SM_SIZEOF_OVERHEAD * (unsigned long)3) +
	    (sizeof(__sm_bitvec_t) * 6)];
	size_t expand_by;
	size_t count;
} __sm_chunk_sep_t;

/*
 * SM_ENOUGH_SPACE: if growing m_data_used by `need` bytes would push
 * past m_capacity, return SM_IDX_MAX with errno=ENOSPC.
 *
 * The +SM_SIZEOF_OVERHEAD slack accounts for an off-by-4 read in
 * __sm_insert_data: the memmove length there is `m_data_used -
 * offset`, which over-counts by SM_SIZEOF_OVERHEAD when m_data_used
 * includes the chunk-count header (the post-sm_clear()
 * convention).  Without the slack the over-read writes
 * SM_SIZEOF_OVERHEAD bytes past the buffer end at the boundary.
 * Fixing the off-by-4 in __sm_insert_data directly is preferable
 * but breaks the alternate convention used by
 * sm_wrap()-without-clear callers, where m_data_used does
 * not include the header.
 */
#define SM_ENOUGH_SPACE(need)                                        \
	do {                                                         \
		if (map->m_data_used + (need) + SM_SIZEOF_OVERHEAD > \
		    __sm_cap(map)) {                                  \
			errno = ENOSPC;                              \
			return (SM_IDX_MAX);                         \
		}                                                    \
	} while (0)

#define SM_CHUNK_GET_FLAGS(data, at) \
	((((data)) & ((__sm_bitvec_t)SM_FLAG_MASK << ((at) * 2))) >> ((at) * 2))
#define SM_CHUNK_SET_FLAGS(data, at, to)                                    \
	((data) = ((data) & ~((__sm_bitvec_t)SM_FLAG_MASK << ((at) * 2))) | \
	        ((__sm_bitvec_t)(to) << ((at) * 2)))
#define SM_IS_CHUNK_RLE(chunk)                                       \
	(((*((__sm_bitvec_unaligned_t *)(chunk)->m_data) &           \
	      (((__sm_bitvec_t)0x3) << (SM_BITS_PER_VECTOR - 2))) >> \
	     (SM_BITS_PER_VECTOR - 2)) == SM_PAYLOAD_NONE)

/*
 * RLE (Run-Length Encoding) Format
 *
 * RLE chunks encode a contiguous run of set bits (1s) starting at offset 0.
 * The entire chunk is represented by a single 64-bit descriptor word:
 *
 * Bits 63:62 = 01 (RLE flag, matches SM_PAYLOAD_NONE to distinguish from sparse)
 * Bits 61:31 = Chunk capacity in bits (31 bits, max 2,147,483,647)
 * Bits 30:0  = Run length in bits (31 bits, max 2,147,483,647)
 *
 * Example: If length=1000 and capacity=2048, bits 0-999 are set (1), bits 1000-2047 are unset (0).
 *
 * RLE chunks are immutable by design - any modification that would create gaps or
 * partial runs causes the chunk to be converted to sparse encoding.
 */
#define SM_RLE_FLAGS      UINT64_C(0x4000000000000000) /* Bits 63:62 = 01 */
#define SM_RLE_FLAGS_MASK UINT64_C(0xC000000000000000) /* Mask for bits 63:62 */
#define SM_RLE_CAPACITY_MASK \
	UINT64_C(0x3FFFFFFF80000000) /* Mask for bits 61:31 (capacity) */
#define SM_RLE_LENGTH_MASK UINT64_C(0x7FFFFFFF) /* Mask for bits 30:0 (length) */

/**
 * @brief Checks if the given chunk is flagged as RLE encoded.
 *
 * This function examines the first element in the chunk's data array to determine
 * if the chunk is run-length encoded (RLE).
 *
 * @param[in] chunk The chunk to check.
 * @return True if the chunk is flagged as RLE encoded, false otherwise.
 */
SM_ALWAYS_INLINE bool
__sm_chunk_is_rle(const __sm_chunk_t *chunk)
{
	const __sm_bitvec_t w = chunk->m_data[0];
	return ((w & SM_RLE_FLAGS_MASK) == SM_RLE_FLAGS);
}

/**
 * @brief Sets the Run-Length Encoding (RLE) flag on the specified chunk.
 *
 * This function modifies the first element in the chunk's data array to set
 * the RLE flag, indicating that the chunk is encoded using run-length encoding.
 *
 * @param[in,out] chunk The chunk to be flagged as RLE encoded.
 */
static void
__sm_chunk_set_rle(const __sm_chunk_t *chunk)
{
	__sm_bitvec_t w = chunk->m_data[0];
	/* Clear flag bits, capacity bits, and length bits */
	w &= ~(SM_RLE_FLAGS_MASK | SM_RLE_CAPACITY_MASK | SM_RLE_LENGTH_MASK);
	/* Set the RLE flag (01 in bits 63:62) */
	w |= ((((__sm_bitvec_t)1) << (SM_BITS_PER_VECTOR - 2)) &
	    SM_RLE_FLAGS_MASK);
	chunk->m_data[0] = w;
}

/**
 * @brief Retrieves the capacity of a run-length encoded (RLE) chunk.
 *
 * This function extracts and returns the capacity of an RLE chunk by masking
 * the relevant bits from the first element of the chunk's data array.
 *
 * @param[in] chunk The chunk whose capacity is to be retrieved.
 * @return The capacity of the RLE chunk.
 */
static size_t
__sm_chunk_rle_get_capacity(const __sm_chunk_t *chunk)
{
	__sm_bitvec_t w =
	    chunk->m_data[0] & (__sm_bitvec_t)SM_RLE_CAPACITY_MASK;
	w >>= 31;
	return (w);
}

/**
 * @brief Sets the capacity of an RLE encoded chunk.
 *
 * This function modifies the first element of the chunk's data array to set
 * the given capacity for a run-length encoded (RLE) chunk. The capacity is
 * masked and bit-shifted according to the RLE encoding specifications.
 *
 * This does not check the chunk type, if the chunk isn't RLE then this
 * function will overwrite flags data in a sparse chunk corrupting it.
 *
 * @param[in] chunk The chunk whose capacity is to be set.
 * @param[in] capacity The capacity to set for the RLE chunk.
 */
static void
__sm_chunk_rle_set_capacity(const __sm_chunk_t *chunk, const size_t capacity)
{
	__sm_bitvec_t w;
	__sm_assert(capacity <= SM_CHUNK_RLE_MAX_CAPACITY);
	w = chunk->m_data[0];
	w &= ~SM_RLE_CAPACITY_MASK;
	w |= ((__sm_bitvec_t)capacity << 31) & SM_RLE_CAPACITY_MASK;
	chunk->m_data[0] = w;
}

/**
 * @brief Retrieves the run-length for a given RLE encoded chunk.
 *
 * This function extracts and returns the run-length information from the first
 * element of the chunk's data array using a predefined mask.
 *
 * A "run" is a set of adjacent ones that starts at the 0th bit of this
 * chunk. For an RLE chunk that's encoded in the descriptor.  For a sparse
 * chunk we must see how many flags are SM_PAYLOAD_ONES and then if we find an
 * SM_PAYLOAD_MIXED count the additional adjacent ones if they exist
 *
 * @param[in] chunk The RLE encoded chunk whose run-length is to be retrieved.
 * @return The run-length of the given chunk.
 */
static size_t
__sm_chunk_rle_get_length(const __sm_chunk_t *chunk)
{
	const __sm_bitvec_t w =
	    chunk->m_data[0] & (__sm_bitvec_t)SM_RLE_LENGTH_MASK;
	return (w);
}

/**
 * @brief Sets the length of a run-length encoded (RLE) chunk.
 *
 * This function updates the length field of a run-length encoded (RLE) chunk by
 * first validating that the new length is within the permissible maximum length,
 * then modifying the length bits within the chunk's data array accordingly.
 *
 * @param[in] chunk The chunk whose length is to be set.
 * @param[in] length The new length to set for the chunk.
 */
static void
__sm_chunk_rle_set_length(const __sm_chunk_t *chunk, const size_t length)
{
	__sm_bitvec_t w;
	__sm_assert(length <= SM_CHUNK_RLE_MAX_LENGTH);
	__sm_assert(length <= __sm_chunk_rle_get_capacity(chunk));
	w = chunk->m_data[0];
	w &= ~SM_RLE_LENGTH_MASK;
	w |= length & SM_RLE_LENGTH_MASK;
	chunk->m_data[0] = w;
}

/**
 * @brief Gets the run length of a given chunk.
 *
 * This function calculates the run length of a given chunk. If the chunk is
 * run-length encoded (RLE), the length is obtained directly. Otherwise, it
 * calculates the run length by analyzing the bit vector data.
 *
 * @param[in] chunk The chunk to evaluate.
 * @return The run length of the chunk. Returns 0 if the chunk is not RLE
 *  encoded and cannot be determined to have a valid run length.
 */
static size_t
__sm_chunk_get_run_length(const __sm_chunk_t *chunk)
{
	size_t length = 0;

	if (__sm_chunk_is_rle(chunk)) {
		length = __sm_chunk_rle_get_length(chunk);
	} else {
		size_t count = 0;
		int j = SM_FLAGS_PER_INDEX, k = SM_BITS_PER_VECTOR;
		__sm_bitvec_t w = chunk->m_data[0];

		switch (w) {
		case 0:
			return (0);
		case ~(__sm_bitvec_t)0:
			/* This returns max capacity but actual run might be shorter.
			 * This is used during coalescing to determine if chunks can be merged.
			 * The caller must account for the actual chunk capacity. */
			return (SM_CHUNK_MAX_CAPACITY);
		default:
			while (j && (w & SM_PAYLOAD_ONES) == SM_PAYLOAD_ONES) {
				count++;
				w >>= 2;
				j--;
			}
			if (count) {
				count *= SM_BITS_PER_VECTOR;
				if ((w & SM_PAYLOAD_MIXED) ==
				    SM_PAYLOAD_MIXED) {
					/*
					 * Only now is m_data[1] guaranteed
					 * to exist: a leading run of all-ones
					 * vectors followed by a MIXED vector
					 * means a payload word was stored.
					 * Loading it earlier would read past a
					 * single-word chunk.
					 */
					__sm_bitvec_t v = chunk->m_data[1];
					w >>= 2;
					j--;
					while (k && (v & 1) == 1) {
						count++;
						v >>= 1;
						k--;
					}
					while (k && (v & 1) == 0) {
						v >>= 1;
						k--;
					}
					if (k) {
						return (0);
					}
				}
				while (j--) {
					switch (w & 0x3) {
					case SM_PAYLOAD_NONE:
					case SM_PAYLOAD_ZEROS:
						w >>= 2;
						break;
					default:
						return (0);
					}
				}
				__sm_assert(count < SM_CHUNK_MAX_CAPACITY);
				length = count;
			}
		}
	}
	return (length);
}

/*
 * struct sparsemap is defined in <sm.h> (visible here because this
 * file defines SM_INTERNAL before including it; consumers get it via
 * SM_EXPOSE_STRUCT).  Keeping the single definition in the header
 * lets callers embed an sm_t by value without the layout drifting
 * from the library.
 */

/*
 * Allocation lineage.  Tracked per sm_t so the grow / dispose
 * paths know what they may safely realloc or free.
 *
 * SM_OWNED_CONTIGUOUS  Single calloc(1, sizeof(sm_t) + size).
 *                      Both the struct and m_data live in one heap
 *                      block; m_data sits immediately after the struct.
 *                      Set by sparsemap() and sm_copy().  May be
 *                      grown via realloc, and disposed with free(map).
 *                      Default for zero-initialized memory.
 *
 * SM_WRAPPED           m_data points to a buffer the caller owns.  Set
 *                      by sm_wrap(), sm_init(), and
 *                      sm_open().  Cannot be realloc'd in place;
 *                      sm_set_data_size with data == NULL will
 *                      transparently promote to SM_OWNED_SPLIT by
 *                      allocating a fresh library-owned buffer and
 *                      copying the m_data_used prefix into it.  The
 *                      caller's original buffer is left untouched and
 *                      remains theirs to free.
 *
 * SM_OWNED_SPLIT       The struct is heap-allocated; m_data is
 *                      separately heap-allocated and owned by the
 *                      library (typically the result of promoting an
 *                      SM_WRAPPED map via grow).  Disposed with
 *                      sm_free, which does free(m_data) +
 *                      free(map).
 */
enum sm_alloc_kind {
	SM_OWNED_CONTIGUOUS = 0,
	SM_WRAPPED = 1,
	SM_OWNED_SPLIT = 2
};

/* -------------------------------------------------------------------
 * Allocator hooks
 *
 * Sparsemap routes every malloc/realloc/free through these helpers,
 * which consult a single process-global allocator (CRoaring style).
 * Any individual hook may be NULL; the helper falls back to libc for
 * that operation.  An all-zero allocator therefore means "use libc
 * throughout", which is the default.
 * ------------------------------------------------------------------- */

static sm_allocator_t __sm_g_allocator = { 0 };

void
sm_set_allocator(sm_allocator_t a)
{
	__sm_g_allocator = a;
}

static inline void *
__sm_alloc(size_t n)
{
	if (__sm_g_allocator.malloc != NULL) {
		return (__sm_g_allocator.malloc(n));
	}
	return (malloc(n));
}

static inline void *
__sm_alloc_zero(size_t n)
{
	void *p = __sm_alloc(n);
	if (p != NULL) {
		memset(p, 0, n);
	}
	return (p);
}

static inline void *
__sm_realloc(void *p, size_t n)
{
	if (__sm_g_allocator.realloc != NULL) {
		return (__sm_g_allocator.realloc(p, n));
	}
	return (realloc(p, n));
}

static inline void
__sm_free(void *p)
{
	if (__sm_g_allocator.free != NULL) {
		__sm_g_allocator.free(p);
		return;
	}
	free(p);
}

/* -------------------------------------------------------------------
 * Capacity / lineage accessors
 *
 * The allocation-lineage tag (how m_data was provisioned) is folded
 * into the low 3 bits of m_capacity.  Capacity is always rounded up to
 * an 8-byte boundary before being stored, so those bits are free.
 * Read the byte capacity with __sm_cap() and the lineage with
 * __sm_kind(); never touch m_capacity directly.
 * ------------------------------------------------------------------- */

static inline size_t
__sm_cap(const sm_t *m)
{
	return (m->m_capacity & ~(size_t)7);
}

static inline uint8_t
__sm_kind(const sm_t *m)
{
	return ((uint8_t)(m->m_capacity & 7u));
}

static inline void
__sm_set_cap_kind(sm_t *m, size_t cap, uint8_t kind)
{
	/* Round capacity DOWN to an 8-byte boundary so the tag bits are
	 * free and we never report more usable bytes than the buffer
	 * actually has.  Library-owned allocators round the allocation
	 * size UP before calling here, so for them this is a no-op; for
	 * caller-supplied (wrapped) buffers a non-8-aligned size loses up
	 * to 7 trailing bytes, which is the documented behavior. */
	m->m_capacity = (cap & ~(size_t)7) | (kind & 7u);
}

static inline void
__sm_set_kind(sm_t *m, uint8_t kind)
{
	m->m_capacity = (m->m_capacity & ~(size_t)7) | (kind & 7u);
}

/* -------------------------------------------------------------------
 * Lazy cardinality cache (runtime-only; see the struct comment in sm.h)
 *
 * m_card_plus1 caches sm_cardinality() biased by one so that the
 * all-zero state means "unknown": 0 = invalid, otherwise the cached
 * count is (m_card_plus1 - 1).  The cache is derived purely from
 * m_data, so an invalid cache is always safe -- the next query just
 * recomputes it.  Every membership-changing path calls
 * __sm_card_invalidate(); sm_cardinality fills it on the first query
 * after a mutation.  Never serialized, never sent to the wire.
 * ------------------------------------------------------------------- */

static inline void
__sm_card_invalidate(sm_t *m)
{
	if (m != NULL)
		m->m_card_plus1 = 0;
}

static inline bool
__sm_card_is_valid(const sm_t *m)
{
	return (m->m_card_plus1 != 0);
}

static inline size_t
__sm_card_get(const sm_t *m)
{
	return (m->m_card_plus1 - 1u);
}

static inline void
__sm_card_store(sm_t *m, size_t count)
{
	/* count + 1 cannot wrap in practice (count <= SM_IDX_MAX bits), but
	 * guard: a would-be-wrapping count simply stays uncached. */
	if (m != NULL && count != SIZE_MAX)
		m->m_card_plus1 = count + 1u;
}


/*
 * Internal-invariant check.  No-op in production builds; under
 * SPARSEMAP_TESTING / SPARSEMAP_DIAGNOSTIC it asserts:
 *
 *   - map is non-NULL
 *   - m_data is non-NULL when the byte capacity > 0
 *   - m_data_used <= byte capacity (no buffer overrun)
 *   - m_data is 8-byte aligned (the chunk codec assumes this)
 *   - the lineage tag (low bits of m_capacity) is one of the three
 *     known values
 *
 * The intent is to fail at the moment a corrupted map is touched,
 * rather than three operations later when the libc heap finally
 * notices.  Called at the top of every public mutating or query
 * function in the heisenbug-fix series.
 */
static inline void
__sm_check_invariants(const struct sparsemap *map)
{
	__sm_when_diag({
		__sm_assert(map != NULL);
		if (map == NULL)
			return;
		__sm_assert(__sm_cap(map) == 0 || map->m_data != NULL);
		__sm_assert(map->m_data_used <= __sm_cap(map));
		__sm_assert(IS_8_BYTE_ALIGNED(map->m_data));
		__sm_assert(__sm_kind(map) == SM_OWNED_CONTIGUOUS ||
		    __sm_kind(map) == SM_WRAPPED ||
		    __sm_kind(map) == SM_OWNED_SPLIT);
	});
}

/*
 * Descriptor flag masks.
 *
 * A sparse descriptor packs thirty-two 2-bit flags, flag i in bits
 * [2i, 2i+1].  Splitting the word into the high bit (SM_DESC_HI_BITS)
 * and the low bit (SM_DESC_LO_BITS) of every flag lets one popcount
 * count all flags of a kind at once.  The bit that represents flag i
 * in both masks below is the flag's high bit, 2i+1.
 */
#define SM_DESC_HI_BITS UINT64_C(0xAAAAAAAAAAAAAAAA)
#define SM_DESC_LO_BITS UINT64_C(0x5555555555555555)

/**
 * @brief Marks every SM_PAYLOAD_MIXED (2#10) flag of a sparse descriptor.
 *
 * @param[in] desc A sparse (non-RLE) chunk descriptor.
 * @return A word with bit 2i+1 set exactly when flag i is MIXED; every
 *         other bit is clear.
 */
static inline __sm_bitvec_t
__sm_desc_mixed_mask(const __sm_bitvec_t desc)
{
	return ((desc & SM_DESC_HI_BITS) & ~((desc & SM_DESC_LO_BITS) << 1));
}

/**
 * @brief Marks every SM_PAYLOAD_NONE (2#01) flag of a sparse descriptor.
 *
 * @param[in] desc A sparse (non-RLE) chunk descriptor.
 * @return A word with bit 2i+1 set exactly when flag i is NONE; every
 *         other bit is clear.
 */
static inline __sm_bitvec_t
__sm_desc_none_mask(const __sm_bitvec_t desc)
{
	return (((desc & SM_DESC_LO_BITS) << 1) & ~(desc & SM_DESC_HI_BITS));
}

/**
 * @brief Extracts flag-byte @a n of a chunk descriptor, endian-neutrally.
 *
 * The sparse descriptor packs thirty-two 2-bit flags into one 64-bit
 * word, four flags per byte, with flag @a i occupying bits
 * [2*i, 2*i+1] of the word.  Flag byte @a n therefore covers flags
 * [4n, 4n+3], i.e. word bits [8n, 8n+7].
 *
 * Reading those bytes by walking a `uint8_t *` over the word only works
 * on a little-endian host: on big-endian, byte 0 of the object is the
 * word's most-significant byte, so a byte walk visits the flags in
 * reverse.  That produced a correct sm_contains (which shifts the word
 * directly) but wrong sm_cardinality / minimum / maximum / rank /
 * select on big-endian hosts.  Shifting the word is correct everywhere
 * and compiles to the same single byte load on little-endian.
 *
 * @param[in] desc The chunk descriptor word.
 * @param[in] n    Flag-byte index in [0, sizeof(__sm_bitvec_t)).
 * @return Byte @a n of the logical flag sequence.
 */
static inline uint8_t
__sm_desc_flag_byte(const __sm_bitvec_t desc, const size_t n)
{
	return ((uint8_t)((desc >> (n * 8)) & 0xFFu));
}

/**
 * @brief Retrieves the position within the chunk corresponding to the specified bit vector index.
 *
 * This function calculates the position in the chunk's data array that
 * corresponds to the given bit vector index. It handles both run-length
 * encoded (RLE) and non-RLE chunks.
 *
 * @param[in] chunk The chunk from which to retrieve the position.
 * @param[in] bv The bit vector index within the chunk.
 * @return The position within the chunk's data array corresponding to the specified bit vector index.
 */
SM_ALWAYS_INLINE size_t
__sm_chunk_get_position(const __sm_chunk_t *chunk, size_t bv)
{
	/* Defense-in-depth: callers compute `bv` as `idx / SM_BITS_PER_VECTOR`
	 * after subtracting the chunk's start offset; on a corrupt buffer
	 * (sm_open of attacker-controlled bytes) the start offset can be
	 * wildly wrong, making `bv` arbitrarily large.  Clamp to the
	 * physical chunk capacity so the mask shift below stays defined.
	 * Returning 0 here causes the caller to read
	 * chunk->m_data[1] which is also bounded by the chunk_size that
	 * __sm_get_size_impl validated. */
	if (bv >= SM_FLAGS_PER_INDEX) {
		return (0);
	}

	/* An RLE chunk stores no payload words.  For a sparse chunk the
	 * payload word of flag bv follows one stored word per MIXED flag
	 * below it, so count the MIXED flags in [0, bv).  bv < 32 here, so
	 * the mask shift is in [2, 64) and well defined. */
	if (!__sm_chunk_is_rle(chunk) && bv > 0) {
		const __sm_bitvec_t below = ~(__sm_bitvec_t)0 >>
		    (SM_BITS_PER_VECTOR - 2 * bv);
		return ((size_t)SM_POPCOUNT64(
		    __sm_desc_mixed_mask(*chunk->m_data) & below));
	}
	return (0);
}

/**
 * @brief Initializes an __sm_chunk_t structure with the given data.
 *
 * This function sets the m_data member of the provided __sm_chunk_t structure to point
 * to the given data, cast as a pointer to __sm_bitvec_t.
 *
 * @param[in,out] chunk The chunk to initialize.
 * @param[in] data The data to associate with the chunk.
 */
static void
__sm_chunk_init(__sm_chunk_t *chunk, uint8_t *data)
{
	chunk->m_data = (__sm_bitvec_unaligned_t *)data;
}

/**
 * @brief Retrieves the capacity of the given chunk.
 *
 * This function calculates the total capacity of the specified chunk,
 * considering if the chunk is run-length encoded (RLE) or not. For RLE
 * encoded chunks, the capacity is directly retrieved from the chunk's data.
 * For non-RLE encoded chunks, the capacity is computed by examining the
 * data and assessing the available, unused sections.
 *
 * @param[in] chunk The chunk whose capacity is to be determined.
 * @return The capacity of the chunk.
 */
SM_ALWAYS_INLINE size_t
__sm_chunk_get_capacity(const __sm_chunk_t *chunk)
{
	/* Handle RLE which encodes the capacity in the vector. */
	if (SM_UNLIKELY(__sm_chunk_is_rle(chunk))) {
		return (__sm_chunk_rle_get_capacity(chunk));
	}
	/* Every NONE flag removes one vector from the full capacity. */
	return (SM_CHUNK_MAX_CAPACITY - SM_BITS_PER_VECTOR *
	    (size_t)SM_POPCOUNT64(__sm_desc_none_mask(*chunk->m_data)));
}

/*
 * The exclusive end of the index window a chunk starting at `start`
 * owns, saturated at UINT64_MAX.  An RLE chunk owns its capacity.  A
 * sparse chunk owns its whole aligned window [start, start + 2048) even
 * when NONE slots reduce its capacity (sm_offset emits such chunks):
 * the uncovered tail holds no members, but no other chunk may start
 * there, so a lookup for an index in the tail must stop at this chunk.
 * Its capacity still bounds which bits are members.
 */
static inline uint64_t
__sm_chunk_window_end(const __sm_chunk_t *chunk, uint64_t start)
{
	return (__sm_end(start,
	    __sm_chunk_is_rle(chunk) ? __sm_chunk_get_capacity(chunk) :
	                               SM_CHUNK_MAX_CAPACITY));
}

/**
 * @brief Increases the capacity of a chunk to the specified value.
 *
 * This function adjusts the capacity of a given chunk, ensuring that the new capacity
 * is a multiple of SM_BITS_PER_VECTOR, does not exceed the maximum allowed capacity,
 * and is greater than the current capacity of the chunk. The capacity is increased by
 * marking payload bits in the chunk's data array.
 *
 * @param[in,out] chunk The chunk whose capacity is to be increased.
 * @param[in] capacity The new capacity to set for the chunk.
 */
static void
__sm_chunk_increase_capacity(const __sm_chunk_t *chunk, const size_t capacity)
{
	const size_t initial_capacity = __sm_chunk_get_capacity(chunk);
	size_t increased = 0;
	size_t i;

	__sm_assert(capacity % SM_BITS_PER_VECTOR == 0);
	__sm_assert(capacity <= SM_CHUNK_MAX_CAPACITY);
	__sm_assert(capacity > initial_capacity);

	if (capacity <= initial_capacity || capacity > SM_CHUNK_MAX_CAPACITY) {
		return;
	}

	for (i = 0; i < sizeof(__sm_bitvec_t); i++) {
		const uint8_t b = __sm_desc_flag_byte(*chunk->m_data, i);
		int j;
		if (!b || b == 0xff) {
			continue;
		}
		for (j = 0; j < SM_FLAGS_PER_INDEX_BYTE; j++) {
			const size_t flags = SM_CHUNK_GET_FLAGS(b, j);
			if (flags == SM_PAYLOAD_NONE) {
				/* Flag (i * 4 + j) of the descriptor word;
				 * set it word-wise so the update is
				 * endian-neutral. */
				__sm_bitvec_t desc = *chunk->m_data;
				SM_CHUNK_SET_FLAGS(desc,
				    (i * (size_t)SM_FLAGS_PER_INDEX_BYTE) +
				        (size_t)j,
				    SM_PAYLOAD_ZEROS);
				*chunk->m_data = desc;
				increased += SM_BITS_PER_VECTOR;
				if (increased + initial_capacity == capacity) {
					__sm_assert(__sm_chunk_get_capacity(
					                chunk) == capacity);
					return;
				}
			}
		}
	}
	__sm_assert(__sm_chunk_get_capacity(chunk) == capacity);
}

/**
 * @brief Determines if a given chunk is empty.
 *
 * This function checks if all flags within the chunk's data are either
 * SM_PAYLOAD_ZEROS or SM_PAYLOAD_NONE. If any flag doesn't meet these
 * criteria, the chunk is considered not empty.
 *
 * @param[in] chunk The chunk to be evaluated.
 * @return True if the chunk is empty, otherwise false.
 */
static bool
__sm_chunk_is_empty(const __sm_chunk_t *chunk)
{
	if (chunk->m_data[0] != 0) {
		/* A chunk is considered empty if all flags are SM_PAYLOAD_ZERO or _NONE. */
		const __sm_bitvec_t desc = *chunk->m_data;
		size_t i;
		for (i = 0; i < sizeof(__sm_bitvec_t); i++) {
			const uint8_t b = __sm_desc_flag_byte(desc, i);
			if (b) {
				int j;
				for (j = 0; j < SM_FLAGS_PER_INDEX_BYTE;
				     j++) {
					const size_t flags =
					    SM_CHUNK_GET_FLAGS(b, j);
					if (flags != SM_PAYLOAD_NONE &&
					    flags != SM_PAYLOAD_ZEROS) {
						return (false);
					}
				}
			}
		}
	}
	/* The __sm_chunk_t is empty if all flags (in m_data[0]) are zero. */
	return (true);
}

/*
 * True when a chunk of either encoding holds no member: an RLE chunk
 * with a length-0 run, or a sparse chunk with no ONES or MIXED slot
 * (exactly the flags whose high bit is set).  __sm_chunk_is_empty is
 * the sparse-only form the mutators use.
 */
static inline bool
__sm_chunk_is_empty_any(const __sm_chunk_t *chunk)
{
	if (__sm_chunk_is_rle(chunk)) {
		return (__sm_chunk_rle_get_length(chunk) == 0);
	}
	return ((chunk->m_data[0] & SM_DESC_HI_BITS) == 0);
}

/**
 * @brief Retrieves the size of the specified chunk.
 *
 * This function calculates the memory size required by the given chunk:
 * the descriptor word, plus for a sparse (non-RLE) chunk one payload word
 * per MIXED flag.
 *
 * @param[in] chunk The chunk whose size is to be determined.
 * @return The size of the chunk in bytes.
 */
SM_ALWAYS_INLINE size_t
__sm_chunk_get_size(const __sm_chunk_t *chunk)
{
	/* At least one __sm_bitvec_t is required for the flags (m_data[0]) */
	size_t size = sizeof(__sm_bitvec_t);
	if (SM_LIKELY(!__sm_chunk_is_rle(chunk))) {
		/* One payload word per MIXED flag. */
		size += sizeof(__sm_bitvec_t) * (size_t)SM_POPCOUNT64(
		    __sm_desc_mixed_mask(*chunk->m_data));
	}
	return (size);
}

/**
 * @brief Checks if a specific bit is set in a given chunk.
 *
 * This function determines if a bit at a specific index within a chunk is set. The
 * chunk can be either run-length encoded (RLE) or contain a mixture of payloads.
 *
 * @param[in] chunk The chunk to check.
 * @param[in] idx The index of the bit to check within the chunk.
 * @return True if the bit at the specified index is set, false otherwise.
 */
SM_ALWAYS_INLINE bool
__sm_chunk_is_set(const __sm_chunk_t *chunk, const size_t idx)
{
	size_t bv;
	size_t flags;
	__sm_bitvec_t w;

	if (SM_UNLIKELY(__sm_chunk_is_rle(chunk))) {
		if (idx < __sm_chunk_rle_get_length(chunk)) {
			return (true);
		}
		return (false);
	}
	/* Defense-in-depth: on a corrupt buffer (attacker-controlled
	 * chunk start offset) the caller's `idx - start` can wrap to a
	 * value way beyond SM_CHUNK_MAX_CAPACITY.  Reject those without
	 * trying to compute `bv`. */
	if (idx >= SM_CHUNK_MAX_CAPACITY) {
		return (false);
	}
	/* in which __sm_bitvec_t is |idx| stored? */
	bv = idx / SM_BITS_PER_VECTOR;
	__sm_assert(bv < SM_FLAGS_PER_INDEX);

	/* now retrieve the flags of that __sm_bitvec_t */
	flags = SM_CHUNK_GET_FLAGS(*chunk->m_data, bv);
	switch (flags) {
	case SM_PAYLOAD_ZEROS:
	case SM_PAYLOAD_NONE:
		return (false);
	case SM_PAYLOAD_ONES:
		return (true);
	default:
		__sm_assert(flags == SM_PAYLOAD_MIXED);
		/* FALLTHROUGH */
	}

	/* get the __sm_bitvec_t at |bv| */
	w = chunk->m_data[1 + __sm_chunk_get_position(chunk, bv)];
	/* and finally check the bit in that __sm_bitvec_t */
	return ((w & (__sm_bitvec_t)1 << idx % SM_BITS_PER_VECTOR) > 0);
}

/**
 * @brief Clears a specific bit in a chunk.
 *
 * This function attempts to clear a specified bit within a given chunk.
 * Based on the payload flags in the chunk, it will update the position of
 * the bit and handle transitions between different payload states
 * (ZEROS, ONES, MIXED). If the bit is already clear, it performs a no-op.
 * If the bit is set, it updates the relevant data structures accordingly,
 * possibly requiring the chunk to grow or shrink.
 *
 * @param[in] chunk The chunk in which to clear the bit.
 * @param[in] idx The index of the bit to be cleared.
 * @param[out] pos The position of the bit to be cleared; updated internally.
 * @return An integer status code indicating the result:
 *         - SM_OK if the operation was successful,
 *         - SM_NEEDS_TO_GROW if the chunk needs to grow,
 *         - SM_NEEDS_TO_SHRINK if the chunk needs to shrink.
 */
static int
__sm_chunk_clr_bit(const __sm_chunk_t *chunk, const uint64_t idx, size_t *pos)
{
	__sm_bitvec_t w;
	const size_t bv = idx / SM_BITS_PER_VECTOR;

	__sm_assert(bv < SM_FLAGS_PER_INDEX);

	switch (SM_CHUNK_GET_FLAGS(*chunk->m_data, bv)) {
	case SM_PAYLOAD_ZEROS:
		/* The bit is already clear, no-op. */
		*pos = 0;
		return (SM_OK);
		break;
	case SM_PAYLOAD_ONES:
		/* What was all ones transitions to mixed, which requires another vector. */
		if (*pos == 0) {
			*pos = (size_t)1 + __sm_chunk_get_position(chunk, bv);
			return (SM_NEEDS_TO_GROW);
		}
		SM_CHUNK_SET_FLAGS(*chunk->m_data, bv, SM_PAYLOAD_MIXED);
		w = chunk->m_data[*pos];
		w &= ~((__sm_bitvec_t)1 << idx % SM_BITS_PER_VECTOR);
		/* Update the mixed vector. */
		chunk->m_data[*pos] = w;
		return (SM_OK);
		break;
	case SM_PAYLOAD_MIXED:
		*pos = 1 + __sm_chunk_get_position(chunk, bv);
		w = chunk->m_data[*pos];
		w &= ~((__sm_bitvec_t)1 << idx % SM_BITS_PER_VECTOR);
		/* Did the vector transition from mixed to all zeros? If so, remove it. */
		if (w == 0) {
			SM_CHUNK_SET_FLAGS(*chunk->m_data, bv,
			    SM_PAYLOAD_ZEROS);
			return (SM_NEEDS_TO_SHRINK);
		}
		/* Update the mixed vector. */
		chunk->m_data[*pos] = w;
		break;
	case SM_PAYLOAD_NONE:
		/* FALLTHROUGH */
	default:
		__sm_assert(!"shouldn't be here");
#ifdef DEBUG
		abort();
#endif
		break;
	}
	return (SM_OK);
}

/**
 * @brief Sets a bit within a chunk at the specified index.
 *
 * This function sets a bit in the given chunk at the location specified by the index.
 * It handles different payload states (all ones, all zeros, and mixed) and updates
 * the chunk's data and flags accordingly.
 *
 * @param[in] chunk The chunk to modify.
 * @param[in] idx The index within the chunk where the bit should be set.
 * @param[out] pos Pointer to a size_t that will be set to the position of the bit.
 * @return An integer indicating the status of the operation. Possible return values are:
 *         - SM_OK: The bit was successfully set.
 *         - SM_NEEDS_TO_GROW: The chunk needs additional space.
 *         - SM_NEEDS_TO_SHRINK: The chunk has excess space that can be reclaimed.
 */
static int
__sm_chunk_set_bit(const __sm_chunk_t *chunk, const uint64_t idx, size_t *pos)
{
	/* Where in the descriptor does this idx fall, which flag should we examine? */
	const size_t bv = idx / SM_BITS_PER_VECTOR;
	__sm_bitvec_t w;
	__sm_assert(bv < SM_FLAGS_PER_INDEX);
	__sm_assert(__sm_chunk_is_rle(chunk) == false);

	switch (SM_CHUNK_GET_FLAGS(*chunk->m_data, bv)) {
	case SM_PAYLOAD_ONES:
		/* The bit is already set, no-op. */
		*pos = 0;
		return (SM_OK);
		break;
	case SM_PAYLOAD_ZEROS:
		/* What was all zeros transitions to mixed, which requires another vector. */
		if (*pos == 0) {
			*pos = (size_t)1 + __sm_chunk_get_position(chunk, bv);
			return (SM_NEEDS_TO_GROW);
		}
		SM_CHUNK_SET_FLAGS(*chunk->m_data, bv, SM_PAYLOAD_MIXED);
		/* FALLTHROUGH */
	case SM_PAYLOAD_MIXED:
		*pos = 1 + __sm_chunk_get_position(chunk, bv);
		w = chunk->m_data[*pos];
		w |= (__sm_bitvec_t)1 << idx % SM_BITS_PER_VECTOR;
		/* Did the vector transition from mixed to all ones? If so, remove it. */
		if (w == ~(__sm_bitvec_t)0) {
			SM_CHUNK_SET_FLAGS(*chunk->m_data, bv, SM_PAYLOAD_ONES);
			return (SM_NEEDS_TO_SHRINK);
		}
		/* Update the mixed vector. */
		chunk->m_data[*pos] = w;
		break;
	case SM_PAYLOAD_NONE:
		/* FALLTHROUGH */
	default:
#ifdef DEBUG
		abort();
#endif
		break;
	}
	return (SM_OK);
}

/**
 * @brief Counts the set bits of a chunk.
 *
 * An RLE chunk holds its run length.  A sparse chunk holds 64 bits per
 * ONES flag plus the set bits of every stored MIXED payload word.  The
 * payload words are contiguous after the descriptor, so the count needs
 * no per-slot position lookup.
 *
 * @param[in] chunk The chunk to count; a sparse chunk must be valid (no
 *            data-bearing slot past its payload words).
 * @return The number of set bits in the chunk.
 */
static size_t
__sm_chunk_popcount(const __sm_chunk_t *chunk)
{
	const __sm_bitvec_t desc = chunk->m_data[0];
	size_t nmixed;
	size_t count;
	size_t i;

	if (__sm_chunk_is_rle(chunk)) {
		return (__sm_chunk_rle_get_length(chunk));
	}
	/* ONES (2#11) flags: both bits of the flag set. */
	count = SM_BITS_PER_VECTOR * (size_t)SM_POPCOUNT64((desc &
	    SM_DESC_HI_BITS) & ((desc & SM_DESC_LO_BITS) << 1));
	nmixed = (size_t)SM_POPCOUNT64(__sm_desc_mixed_mask(desc));
	for (i = 0; i < nmixed; i++) {
		count += (size_t)SM_POPCOUNT64(chunk->m_data[1 + i]);
	}
	return (count);
}

/**
 * @brief Returns the position of the n-th (0-based) set bit of a word.
 *
 * With BMI2, pdep deposits the single bit 1 << n onto the n-th set bit of
 * @a w and tzcnt reads its position.  The portable form clears the @a n
 * lowest set bits and counts the trailing zeros of what is left; it runs
 * fewer than 64 iterations.
 *
 * NB: the caller guarantees n < popcount(w); the result is meaningless
 * otherwise.
 *
 * @param[in] w The word to search.
 * @param[in] n The 0-based rank of the set bit to find.
 * @return The bit position, in [0, 64).
 */
static inline size_t
__sm_word_select(__sm_bitvec_t w, size_t n)
{
	__sm_assert(n < (size_t)SM_POPCOUNT64(w));
#if defined(SM_HAVE_PDEP64)
	return ((size_t)SM_CTZ64(_pdep_u64(UINT64_C(1) << n, w)));
#else
	while (n > 0) {
		w &= w - 1;
		n--;
	}
	return ((size_t)SM_CTZ64(w));
#endif
}

/**
 * @brief Selects the nth bit with the specified value from a chunk.
 *
 * This function scans a chunk of data to find the nth occurrence of a bit
 * with the specified value (true for 1, false for 0) after skipping offset
 * bits (of any value).
 *
 * A sparse chunk is scanned over its whole 2048-bit window, slot by slot;
 * the positions of a NONE slot count as unset.  An RLE chunk is scanned
 * over [0, capacity).
 *
 * @param[in] chunk The chunk to scan for the bit.
 * @param[in] n The number of bits of value to count before returning.
 * @param[in,out] offset The number of bits to skip before starting to count.
 * @param[in] value The bit value to search for (true for 1, false for 0).
 * @return The index within this chunk of the bit when found, otherwise the
 * number of bits scanned (at most SM_BITS_PER_VECTOR).
 */
static size_t
__sm_chunk_select(const __sm_chunk_t *chunk, ssize_t n, ssize_t *offset,
    const bool value)
{
	size_t ret = 0;
	__sm_bitvec_t sel_desc;
	size_t i;

	/* RLE fast path */
	if (SM_UNLIKELY(__sm_chunk_is_rle(chunk))) {
		const size_t length = __sm_chunk_rle_get_length(chunk);
		const size_t capacity = __sm_chunk_rle_get_capacity(chunk);

		if (value) {
			/* Selecting nth set bit (1) */
			/* RLE has run of 1s from index 0 to length-1 */
			if (n < (ssize_t)length) {
				*offset = -1;
				return ((size_t)n); /* nth set bit is at index n */
			} else {
				*offset = n -
				    (ssize_t)length; /* propagate remainder to next chunk */
				return (capacity);
			}
		} else {
			/* Selecting nth unset bit (0) */
			/* Unset bits start at index length */
			const size_t unset_count =
			    (length >= capacity) ? 0 : capacity - length;
			if (length >= capacity) {
				/* No unset bits in this chunk */
				*offset = n;
				return (capacity);
			}
			if (n < (ssize_t)unset_count) {
				*offset = -1;
				return (length +
				    (size_t)n); /* nth unset bit is at (length + n) */
			} else {
				*offset =
				    n - (ssize_t)unset_count; /* propagate remainder */
				return (capacity);
			}
		}
	}

	/*
	 * Sparse encoding path
	 *
	 * Algorithm: Iterate through flag bytes examining 2-bit descriptors for each 64-bit vector.
	 * Skip vectors that can't contain the target value (ZEROS when searching for 1s, ONES when
	 * searching for 0s). For MIXED vectors, use popcount to quickly check if we need to scan
	 * individual bits. Accumulate bit positions until we've found the nth occurrence.
	 */
	sel_desc = *chunk->m_data;
	for (i = 0; i < sizeof(__sm_bitvec_t); i++) {
		const uint8_t b = __sm_desc_flag_byte(sel_desc, i);
		int j;
		/* Quick skip: if flag byte is 0 (all NONE descriptors) and seeking 1s, skip 4 vectors */
		if (b == 0 && value) {
			ret += (size_t)SM_FLAGS_PER_INDEX_BYTE *
			    SM_BITS_PER_VECTOR;
			continue;
		}

		for (j = 0; j < SM_FLAGS_PER_INDEX_BYTE; j++) {
			const size_t flags = SM_CHUNK_GET_FLAGS(b, j);
			if (flags == SM_PAYLOAD_NONE ||
			    flags == SM_PAYLOAD_ZEROS) {
				/* Neither holds a set bit.  A NONE slot has no
				 * payload but still occupies its index range:
				 * __sm_chunk_is_set addresses flags positionally
				 * as flags[idx / 64], so its 64 positions are
				 * unset, exactly like a ZEROS slot's. */
				if (value == true) {
					ret += SM_BITS_PER_VECTOR;
					continue;
				}
				/* This slot supplies exactly
				 * SM_BITS_PER_VECTOR candidates, addressed
				 * n = 0 .. SM_BITS_PER_VECTOR-1.  The guard
				 * must therefore be >=, not >: with > the
				 * n == SM_BITS_PER_VECTOR case returned
				 * ret + 64, one position past the slot,
				 * instead of moving on to the next one. */
				if (n >= SM_BITS_PER_VECTOR) {
					n -= SM_BITS_PER_VECTOR;
					ret += SM_BITS_PER_VECTOR;
					continue;
				}
				*offset = -1;
				return (ret + (size_t)n);
			}
			if (flags == SM_PAYLOAD_ONES) {
				if (value == true) {
					/* Same off-by-one as the ZEROS arm
					 * above: an all-ones slot holds set
					 * bits n = 0 .. 63, so n == 64 belongs
					 * to a later slot.  With > this
					 * returned a position inside this slot
					 * for a bit that lives further on --
					 * e.g. a map with bits [0,128) and
					 * [500,510) answered
					 * sm_select(128, true) = 128 instead of
					 * 500. */
					if (n >= SM_BITS_PER_VECTOR) {
						n -= SM_BITS_PER_VECTOR;
						ret += SM_BITS_PER_VECTOR;
						continue;
					}
					*offset = -1;
					return (ret + (size_t)n);
				}
				ret += SM_BITS_PER_VECTOR;
				continue;
			}
			if (flags == SM_PAYLOAD_MIXED) {
				const __sm_bitvec_t w = chunk->m_data[1 +
				    __sm_chunk_get_position(chunk,
				        (i * SM_FLAGS_PER_INDEX_BYTE) + (size_t)j)];
				const __sm_bitvec_t target_bits = value ? w : ~w;
				const ssize_t pc = SM_POPCOUNT64(target_bits);
				if (n >= pc) {
					n -= pc;
					ret += SM_BITS_PER_VECTOR;
					continue;
				}
				*offset = -1;
				return (ret +
				    __sm_word_select(target_bits, (size_t)n));
			}
		}
	}
	*offset = n;
	return (ret);
}

/**
 * @brief Calculates the rank of a bit in a chunk between specified indices.
 *
 * This function computes the number of bits set to a particular state (true
 * or false) within a chunk of data, starting from a specified index and ending
 * at a specified index. The chunk can either be run-length encoded (RLE) or
 * sparsely encoded.
 *
 * Invoking this function with `from = 0` and `to = 0` (the range [0, 0]), will
 * compare 1 bit at the position 0 against value. The range [0, 9] will examine
 * 10 bits, starting with the 0th and ending with the 9th and return at most a
 * count of 10.
 *
 * @param[out] rank Pointer to the rank data structure to populate.
 * @param[in] value The bit state to calculate the rank for (true or false).
 * @param[in] chunk Pointer to the chunk to be examined.
 * @param[in] from The starting index within the chunk.
 * @param[in] to The ending index within the chunk.
 * @return The number of bits in the specified state between the indices [from, to].
 */
static size_t
__sm_chunk_rank(__sm_chunk_rank_t *rank, const bool value,
    const __sm_chunk_t *chunk, size_t from, size_t to)
{
	size_t amt = 0;
	const size_t cap = __sm_chunk_get_capacity(chunk);

	__sm_assert(to >= from);
	rank->rem = cap;
	rank->pos = 0;

	if (from >= cap) {
		rank->pos = cap;
		rank->rem = 0;
		return (amt);
	}

	if (SM_UNLIKELY(SM_IS_CHUNK_RLE(chunk))) {
		/* This is a run-length (RLE) encoded chunk. */
		const size_t length = __sm_chunk_rle_get_length(chunk);
		const size_t end = length - 1;
		/* Clamp to within chunk capacity */
		if (to >= cap) {
			to = cap - 1;
		}
		rank->rem = 0;
		if (value) {
			if (from <= end) {
				amt = (to > end ? end : to) - from + 1;
				rank->pos = to + 1;
			} else {
				rank->pos = cap;
			}
		} else {
			if (from > end) {
				amt = to - from + 1;
				rank->pos = to + 1;
			} else if (to > end) {
				amt = to - end;
				rank->pos = to + 1;
			} else {
				rank->pos = to + 1;
			}
		}
	} else {
		/*
		 * Sparse encoding rank algorithm
		 *
		 * Strategy: Iterate through flag bytes and use popcounts for efficient bit counting.
		 * For ZEROS/ONES payloads, we know the count immediately (0 or 64). For MIXED payloads,
		 * extract the 64-bit vector and use hardware popcount. Apply range masks to only count
		 * bits within [from, to] range. This achieves O(chunks) performance instead of O(bits).
		 */
		const __sm_bitvec_t rank_desc = *chunk->m_data;
		__sm_bitvec_t w, mw;
		uint64_t mask;
		size_t pc;
		size_t i;

		for (i = 0; i < sizeof(__sm_bitvec_t); i++) {
			const uint8_t vb = __sm_desc_flag_byte(rank_desc, i);
			int j;
			for (j = 0; j < SM_FLAGS_PER_INDEX_BYTE; j++) {
				const size_t flags =
				    SM_CHUNK_GET_FLAGS(vb, j);

				switch (flags) {
				case SM_PAYLOAD_ZEROS:
					rank->rem = 0;
					if (to >= SM_BITS_PER_VECTOR) {
						rank->pos += SM_BITS_PER_VECTOR;
						to -= SM_BITS_PER_VECTOR;
						if (from >=
						    SM_BITS_PER_VECTOR) {
							from = from -
							    SM_BITS_PER_VECTOR;
						} else {
							if (!value) {
								amt +=
								    SM_BITS_PER_VECTOR -
								    from;
							}
							from = 0;
						}
					} else {
						rank->pos += to + 1;
						if (!value) {
							if (from > to) {
								from -= to;
							} else {
								amt += to + 1 -
								    from;
								goto done;
							}
						} else {
							goto done;
						}
					}
					break;

				case SM_PAYLOAD_ONES:
					rank->rem = UINT64_MAX;
					if (to >= SM_BITS_PER_VECTOR) {
						rank->pos += SM_BITS_PER_VECTOR;
						to -= SM_BITS_PER_VECTOR;
						if (from >=
						    SM_BITS_PER_VECTOR) {
							from = from -
							    SM_BITS_PER_VECTOR;
						} else {
							if (value) {
								amt +=
								    SM_BITS_PER_VECTOR -
								    from;
							}
							from = 0;
						}
					} else {
						rank->pos += to + 1;
						if (value) {
							if (from > to) {
								from =
								    from - to;
							} else {
								amt += to + 1 -
								    from;
								goto done;
							}
						} else {
							goto done;
						}
					}
					break;

				case SM_PAYLOAD_MIXED:
					w = chunk->m_data[1 +
					    __sm_chunk_get_position(chunk,
					        (i * SM_FLAGS_PER_INDEX_BYTE) +
					            (size_t)j)];
					if (to >= SM_BITS_PER_VECTOR) {
						rank->pos += SM_BITS_PER_VECTOR;
						to -= SM_BITS_PER_VECTOR;
						mask = from == 0 ?
						    UINT64_MAX :
						    ~(UINT64_MAX >>
						        (SM_BITS_PER_VECTOR -
						            (from >= 64 ?
						                    64 :
						                    from)));
						mw = (value ? w : ~w) & mask;
						pc = (size_t)SM_POPCOUNT64(mw);
						amt += pc;
						from =
						    from > SM_BITS_PER_VECTOR ?
						    from - SM_BITS_PER_VECTOR :
						    0;
					} else {
						const uint64_t to_mask =
						    (to == 63) ?
						    UINT64_MAX :
						    ((uint64_t)1 << (to + 1)) -
						        1;
						const uint64_t from_mask =
						    from == 0 ?
						    UINT64_MAX :
						    ~(UINT64_MAX >>
						        (SM_BITS_PER_VECTOR -
						            (from >= 64 ?
						                    64 :
						                    from)));
						rank->pos += to + 1;
						/* Create a mask for the range [from, to] and use popcount. */
						mask = to_mask & from_mask;
						mw = (value ? w : ~w) & mask;
						pc = (size_t)SM_POPCOUNT64(mw);
						amt += pc;
						rank->rem = mw >>
						    (from > 63 ? 63 : from);
						goto done;
					}
					break;

				case SM_PAYLOAD_NONE:
				default:
					/* A NONE slot holds no bits but keeps its
					 * position, as in sm_contains, sm_select and
					 * the encoder: skip its 64 positions. */
					rank->rem = 0;
					if (to >= SM_BITS_PER_VECTOR) {
						rank->pos += SM_BITS_PER_VECTOR;
						to -= SM_BITS_PER_VECTOR;
						from = from >= SM_BITS_PER_VECTOR ?
						    from - SM_BITS_PER_VECTOR : 0;
					} else {
						rank->pos += to + 1;
						goto done;
					}
					break;
				}
			}
		}
	}
done:;
	return (amt);
}

/**
 * @brief Scans a chunk allowing the callee to process each vector.
 *
 * This function iterates through a chunk's data and processes these
 * payloads using the provided scanner function.
 *
 * @param[in] chunk The chunk to scan.
 * @param[in] start The starting index for the scan.
 * @param[in] scanner The callback function to process discovered vectors.
 * @param[in] skip The number of vectors to skip before processing.
 * @param[in] aux Auxiliary data to pass to the scanner function.
 * @return The total number of processed vectors.
 */
static size_t
__sm_chunk_scan(const __sm_chunk_t *chunk, const __sm_idx_t start,
    void (*scanner)(uint64_t[], size_t, void *aux), size_t skip, void *aux)
{
	uint64_t buffer[SM_BITS_PER_VECTOR];
	size_t i;
	size_t pos = 0;
	size_t skipped = 0;
	__sm_bitvec_t scan_desc;

	/* RLE fast path */
	if (SM_UNLIKELY(__sm_chunk_is_rle(chunk))) {
		const size_t length = __sm_chunk_rle_get_length(chunk);
		size_t scan_start;

		/* RLE chunks only contain set bits from 0 to length-1 */
		if (skip >= length) {
			return (length); /* Skipped all bits in this chunk */
		}

		/* Skip first `skip` bits, then scan the rest */
		scan_start = skip;

		for (i = scan_start; i < length;) {
			size_t batch_size = SM_BITS_PER_VECTOR;
			size_t j;
			if (i + batch_size > length) {
				batch_size = length - i;
			}

			/* Fill buffer with consecutive indices */
			for (j = 0; j < batch_size; j++) {
				buffer[j] = start + i + j;
			}

			scanner(&buffer[0], batch_size, aux);
			i += batch_size;
		}

		return (skip); /* Return number of bits skipped in this chunk */
	}

	/* Sparse encoding path.
	 * 'pos' tracks the bit offset within the chunk (each vector = SM_BITS_PER_VECTOR).
	 * 'skip' counts set bits remaining to skip before scanning.
	 * Returns the number of set bits skipped in this chunk. */
	scan_desc = *chunk->m_data;
	for (i = 0; i < sizeof(__sm_bitvec_t); i++) {
		const uint8_t b = __sm_desc_flag_byte(scan_desc, i);
		int j;
		if (b == 0) {
			/* All 4 flag slots in this byte are ZEROS -- no set bits, advance position. */
			pos += SM_FLAGS_PER_INDEX_BYTE * SM_BITS_PER_VECTOR;
			continue;
		}

		for (j = 0; j < SM_FLAGS_PER_INDEX_BYTE; j++) {
			const size_t flags = SM_CHUNK_GET_FLAGS(b, j);
			if (flags == SM_PAYLOAD_NONE ||
			    flags == SM_PAYLOAD_ZEROS) {
				/* No set bits.  A NONE slot still keeps its 64
				 * positions, as in sm_contains and sm_rank. */
				pos += SM_BITS_PER_VECTOR;
			} else if (flags == SM_PAYLOAD_ONES) {
				if (skip >= SM_BITS_PER_VECTOR) {
					skip -= SM_BITS_PER_VECTOR;
					skipped += SM_BITS_PER_VECTOR;
					pos += SM_BITS_PER_VECTOR;
				} else if (skip > 0) {
					size_t n = 0;
					size_t bb;
					for (bb = skip;
					     bb < SM_BITS_PER_VECTOR; bb++) {
						buffer[n++] = start + pos + bb;
					}
					skipped += skip;
					skip = 0;
					scanner(&buffer[0], n, aux);
					pos += SM_BITS_PER_VECTOR;
				} else {
					size_t bb;
					for (bb = 0;
					     bb < SM_BITS_PER_VECTOR; bb++) {
						buffer[bb] = start + pos + bb;
					}
					scanner(&buffer[0], SM_BITS_PER_VECTOR,
					    aux);
					pos += SM_BITS_PER_VECTOR;
				}
			} else if (flags == SM_PAYLOAD_MIXED) {
				__sm_bitvec_t remaining = chunk->m_data[1 +
				    __sm_chunk_get_position(chunk,
				        (i * SM_FLAGS_PER_INDEX_BYTE) + (size_t)j)];
				size_t n = 0;
				while (remaining) {
					int bb = SM_CTZ64(remaining);
					if (skip > 0) {
						skip--;
						skipped++;
					} else {
						buffer[n++] = start + pos +
						    (size_t)bb;
					}
					remaining &= remaining -
					    1; /* clear lowest set bit */
				}
				if (n > 0) {
					scanner(&buffer[0], n, aux);
				}
				pos += SM_BITS_PER_VECTOR;
			}
		}
	}
	return (skipped);
}

/* -------------------------------------------------------------------
 * Map structure: chunk navigation, the tail cursor, and the
 * byte-level insert/remove/coalesce primitives
 * ------------------------------------------------------------------- */

/**
 * @brief Retrieves the count of chunks in the sparse map.
 *
 * This function reads the first 32-bit integer from the `m_data` array
 * of the given sparse map to determine and return the number of chunks.
 *
 * @param[in] map The sparse map from which to retrieve the chunk count.
 * @return The number of chunks in the sparse map.
 */
static size_t
__sm_get_chunk_count(const sm_t *map)
{
	/*
	 * The chunk-count slot lives in the first SM_SIZEOF_OVERHEAD bytes of
	 * m_data.  When m_data_used == 0 the slot has not been initialized
	 * (e.g. a freshly sm_wrap'd buffer that has not yet been
	 * sm_clear'd or sm_open'd), so reading it would return
	 * whatever happened to be in the caller's buffer.
	 *
	 * Pre-fix, downstream loops in sm_intersection / _union /
	 * _maximum / __sm_rank_vec walked off the end of the buffer when
	 * the slot held garbage; pg_tre carried four "BUG FIX: m_data_used
	 * = 0 but garbage chunk count" patches at every call site.  The
	 * canonical fix is here: an uninitialized chunk-count slot
	 * means "no chunks", full stop.
	 */
	if (map->m_data_used < SM_SIZEOF_OVERHEAD) {
		return (0);
	}
	return ((size_t)__sm_load_u64(&map->m_data[0]));
}

/**
 * @brief Retrieves a pointer to the data at the specified offset within the sparse map.
 *
 * This function calculates the address of the data starting after a predefined
 * overhead and adds the provided offset to this start point. The resulting
 * pointer points to the actual data within the sparse map.
 *
 * @param[in] map A pointer to the sparse map.
 * @param[in] offset The offset within the sparse map where the data starts.
 * @return A pointer to the data at the specified offset within the sparse map.
 */
static uint8_t *
__sm_get_chunk_data(const sm_t *map, const size_t offset)
{
	return (&map->m_data[SM_SIZEOF_OVERHEAD + offset]);
}

/**
 * @brief Calculates the capacity limit for a run-length encoded (RLE) chunk.
 *
 * This function determines the capacity limit of a run-length encoded (RLE)
 * chunk in a sparse map, based on the provided map, start index, and offset.
 *
 * @param[in] map The sparse map containing the chunk.
 * @param[in] start The starting index of the chunk.
 * @param[in] offset The offset within the sparse map's data.
 * @return The capacity limit of the RLE chunk.
 */
static size_t
__sm_chunk_rle_capacity_limit(const sm_t *map, const __sm_idx_t start,
    const size_t length, const size_t offset)
{
	/* Calculate where the data extends to */
	const size_t data_end = start + length;

	/* Round up to next VEC boundary (2048-aligned) */
	size_t capacity =
	    ((data_end + SM_CHUNK_MAX_CAPACITY - 1) / SM_CHUNK_MAX_CAPACITY) *
	        SM_CHUNK_MAX_CAPACITY -
	    start;

	/* Check if there's a next chunk that limits available space */
	const size_t next_offset =
	    offset + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t);
	if (next_offset <
	    map->m_data_used - (SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t))) {
		uint8_t *p = __sm_get_chunk_data(map, next_offset);
		const __sm_idx_t next_start = __sm_load_idx((const uint8_t *)p);
		const size_t available = next_start - start;

		/* Use whichever is smaller: VEC-aligned or available space */
		if (available < capacity) {
			capacity = available;
		}
	}

	/* Capacity must be large enough for the actual data */
	if (capacity < length) {
		capacity = length;
	}

	/* Clamp to the largest chunk-aligned RLE capacity.  The caller
	 * checks the result still holds the run. */
	if (capacity > SM_CHUNK_RLE_MAX_BODY) {
		capacity = SM_CHUNK_RLE_MAX_BODY;
	}

	return (capacity);
}

/**
 * @brief Computes the end pointer of the chunk data in the sparse map.
 *
 * This function calculates the end of the chunk data by iterating through all
 * the chunks present in the sparse map, taking into account the overhead size
 * and the size of each chunk.
 *
 * @param[in] map The sparse map whose chunk end pointer needs to be calculated.
 * @return A pointer to the end of the chunk data in the sparse map.
 */
static uint8_t *
__sm_get_chunk_end(const sm_t *map)
{
	uint8_t *p = __sm_get_chunk_data(map, 0);
	const size_t count = __sm_get_chunk_count(map);
	size_t i;
	for (i = 0; i < count; i++) {
		__sm_chunk_t chunk;
		size_t chunk_size;
		p += SM_SIZEOF_OVERHEAD;
		__sm_chunk_init(&chunk, p);
		chunk_size = __sm_chunk_get_size(&chunk);
		if (i + 1 < count) {
			SM_PREFETCH(p + chunk_size + SM_SIZEOF_OVERHEAD);
		}
		p += chunk_size;
	}
	return (p);
}

/**
 * @brief Computes the aligned offset for a given index based on chunk capacity.
 *
 * This function calculates the offset for the provided index such that
 * it aligns with the chunk boundaries defined by the maximum chunk capacity.
 *
 * @param[in] idx The index for which the aligned offset is to be computed.
 * @return The aligned offset corresponding to the given index.
 */
static __sm_idx_t
__sm_get_chunk_aligned_offset(const uint64_t idx)
{
	const uint64_t capacity = SM_CHUNK_MAX_CAPACITY;
	return (idx / capacity * capacity);
}

/**
 * @brief Calculates the total size of the sparse map's used data.
 *
 * This function iterates through each chunk in the sparse map and computes
 * the total memory used by the map, including overhead.
 *
 * @param[in] map Pointer to the sparse map.
 * @return Total size of the used data in the sparse map.
 *
 * Bounds-safe: when called on a possibly-corrupt buffer (after
 * sm_open) the walker validates each chunk against m_capacity and
 * truncates the on-disk chunk count if any chunk would extend past
 * the buffer.  The returned size therefore corresponds to the
 * largest valid chunk-stream prefix; if the input is
 * well-formed, behavior is unchanged.
 */
static void __sm_set_chunk_count(const sm_t *map, size_t new_count);

static size_t
__sm_get_size_impl(const sm_t *map)
{
	uint8_t *start = __sm_get_chunk_data(map, 0);
	uint8_t *p = start;
	uint8_t *end = map->m_data + __sm_cap(map);
	size_t count;
	size_t valid_count = 0;
	size_t i;

	/* Defensive: a chunk-data start outside the data buffer means the
	 * map header itself is corrupt.  Return the empty-map size. */
	if (start < map->m_data || start > end) {
		return (SM_SIZEOF_OVERHEAD);
	}

	count = __sm_get_chunk_count(map);
	for (i = 0; i < count; i++) {
		__sm_chunk_t chunk;
		size_t chunk_size;
		/* Each chunk needs at least SM_SIZEOF_OVERHEAD bytes for its
		 * aligned-offset prefix plus sizeof(__sm_bitvec_t) bytes for the
		 * mandatory chunk header word.  If less remains, the on-disk
		 * count is bogus. */
		if ((size_t)(end - p) <
		    SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t)) {
			break;
		}
		p += SM_SIZEOF_OVERHEAD;
		__sm_chunk_init(&chunk, p);
		chunk_size = __sm_chunk_get_size(&chunk);
		/* __sm_chunk_get_size returns at minimum sizeof(__sm_bitvec_t).
		 * A chunk that claims to extend past `end` indicates corrupt
		 * flags; stop walking. */
		if (chunk_size < sizeof(__sm_bitvec_t) ||
		    (size_t)(end - p) < chunk_size) {
			/* Roll back the SM_SIZEOF_OVERHEAD we just advanced; we want
			 * to report the size up to the last *complete* chunk. */
			p -= SM_SIZEOF_OVERHEAD;
			break;
		}
		if (i + 1 < count) {
			SM_PREFETCH(p + chunk_size + SM_SIZEOF_OVERHEAD);
		}
		p += chunk_size;
		valid_count++;
	}

	/* If the walker truncated, fix up the on-disk chunk count so
	 * subsequent operations see only the valid prefix.  This is the
	 * only place we mutate the map during what is logically a
	 * read; the const cast is intentional and the mutation is safe
	 * (we're correcting attacker-controlled corruption to a
	 * consistent, harmless state). */
	if (valid_count != count) {
		__sm_set_chunk_count((sm_t *)map, valid_count);
	}
	return (SM_SIZEOF_OVERHEAD + (size_t)(p - start));
}

/**
 * @brief Retrieves the offset of a specified chunk within the sparse map.
 *
 * This function iterates through the chunks in the sparse map to find the
 * offset of the chunk that either contains or would logically contain the
 * given index.
 *
 * @param[in] map The sparse map to search within.
 * @param[in] idx The index to find the corresponding chunk offset for.
 * @param[in,out] cur Optional caller-owned cursor; NULL = no acceleration.
 * @return The offset of the chunk if found, otherwise -1 if no appropriate chunk is found.
 *
 * Read-cursor optimization:
 *
 * The naive implementation walks from chunk 0 on every call.  For a
 * map with N chunks this is O(N) per lookup, so a sequence of N
 * ascending lookups is O(N^2).  When the caller threads a cursor
 * (see sm_cursor_t) the walk resumes from the most-recently-located
 * chunk whenever the new idx is at or after that chunk's start,
 * making an ascending sequence O(N) overall.  A lookup that falls in
 * the gap before a chunk caches that chunk's left neighbour instead
 * (see the end of the walk), so the next ascending lookup in the same
 * gap still resumes.  Passing NULL (every mutator does) walks from
 * chunk 0.
 *
 * The walk starts only at chunk 0 or at cur->offset, and only after
 * the start index stored at cur->offset matches cur->start_idx.
 * cur->prev_offset is never a walk start: it is a hint for the
 * coalescing path, which validates it before use.
 *
 * The cursor is caller-owned and purely an in-memory speedup; the
 * on-disk format is unchanged.  ANY mutation of the map invalidates
 * the caller's cursor (the caller must reset it); the library no
 * longer tracks cursor validity in the struct.
 */
static ssize_t
__sm_get_chunk_offset(const sm_t *map, const uint64_t idx, sm_cursor_t *cur)
{
	const size_t count = __sm_get_chunk_count(map);
	uint8_t *base;
	uint8_t *p;
	/* Offsets returned here are relative to `base` (the first chunk);
	 * m_data_used is relative to m_data and includes the
	 * SM_SIZEOF_OVERHEAD chunk-count header, so the chunk stream
	 * occupies [0, stream_end) in base-relative offsets.  Bounding the
	 * walk by stream_end is correct no matter where we resume from
	 * (unlike an ordinal count, which would over-run when resuming
	 * partway through the chunk list). */
	const size_t stream_end =
	    (size_t)map->m_data_used - SM_SIZEOF_OVERHEAD;

	/* Byte offset (base-relative) of the chunk immediately BEFORE the
	 * chunk we finally return, or SIZE_MAX if none.  Captured for free
	 * during the forward walk and handed back to the caller so the
	 * coalescing path can find the left neighbor without a head-walk. */
	size_t prev_off = SIZE_MAX;
	/* The chunk before prev_off, when the walk itself passed it (else
	 * SIZE_MAX): recorded when a gap lookup caches prev_off. */
	size_t prev2_off = SIZE_MAX;

	if (count == 0) {
		return (-1);
	}
	/* Only now: m_data may be NULL for an empty sm_wrap(NULL, 0) map. */
	base = __sm_get_chunk_data(map, 0);
	p = base;

	/*
	 * Cursor fast-path.  If the caller passed a valid cursor whose
	 * cached chunk starts at or before idx, resume the walk from the
	 * cached byte offset instead of from the head.  Otherwise walk from
	 * chunk 0.  We never index chunks by ordinal here, so a relocated
	 * buffer is fine as long as the offset is still in range.
	 */
	if (cur != NULL && cur->offset != SIZE_MAX &&
	    cur->offset + sizeof(__sm_idx_t) <= stream_end &&
	    idx >= cur->start_idx) {
		/* Check the cached offset before trusting it: a prior mutation
		 * (a chunk shrinking to RLE, a leftward coalesce, a separate)
		 * can shift or remove the cached chunk without the caller
		 * resetting.  If the word at the cached offset is not the start
		 * we recorded, the cursor is stale -- walk from the head.  This
		 * catches a shifted chunk, not every stale cursor: payload words
		 * can equal the recorded start.  Reset a cursor after mutating
		 * the map (sm_cursor_t). */
		const __sm_idx_t at = __sm_load_idx(base + cur->offset);
		if (at == cur->start_idx) {
			p = base + cur->offset;
			/* A resume that lands in this same chunk (no loop
			 * advance below) must still carry the left-neighbor
			 * hint the caller cached, or it would be lost. */
			prev_off = cur->prev_offset;
		}
	}

	/* Walk to the chunk that contains idx, or the last chunk if idx is
	 * past the end. */
	for (;;) {
		const __sm_idx_t s = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_t chunk;
		size_t next_off;
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		__sm_assert(s == __sm_get_chunk_aligned_offset(s));
		next_off = (size_t)(p - base) +
		    SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		if (idx >= __sm_chunk_window_end(&chunk, s) &&
		    next_off < stream_end) {
			prev2_off = prev_off;
			prev_off = (size_t)(p - base);
			p = base + next_off;
			continue;
		}
		if (cur != NULL) {
			if (idx < s && prev_off != SIZE_MAX) {
				/* idx is in the gap before this chunk.  Caching
				 * this chunk would make the next ascending lookup
				 * in the same gap (idx < its start) walk from the
				 * head: O(lookups x chunks) over a sparse map (found
				 * by pg_fts).  Cache the left neighbour, which this
				 * walk just stepped over, so that lookup resumes
				 * there and steps once.  Its own neighbour is
				 * prev2_off when the walk passed it, else unknown.
				 * The return value is unchanged.  (5.8.4 instead
				 * resumed from cur->prev_offset, which nothing
				 * verified was a chunk start.) */
				cur->offset = prev_off;
				cur->start_idx =
				    __sm_load_idx(base + prev_off);
				cur->prev_offset = prev2_off;
			} else {
				cur->offset = (size_t)(p - base);
				cur->start_idx = s;
				cur->prev_offset = prev_off;
			}
		}
		return (p - base);
	}
}

/**
 * @brief Sets the chunk count for the sparsemap to a new value.
 *
 * This function updates the chunk count stored in the map's data array
 * to the specified new count.
 *
 * @param[in,out] map The sparsemap in which to set the chunk count.
 * @param[in] new_count The new chunk count to set.
 */
static void
__sm_set_chunk_count(const sm_t *map, const size_t new_count)
{
	__sm_store_u64((uint8_t *)&map->m_data[0], (uint64_t)new_count);
}

/* Reset a caller-owned cursor to its invalid/initial state.  Field-wise
 * so it works as a plain assignment in C90 (a `(sm_cursor_t)SM_CURSOR_INIT`
 * compound literal is C99). */
static inline void
__sm_cursor_reset(sm_cursor_t *c)
{
	c->offset = (size_t)-1;
	c->start_idx = 0;
	c->prev_offset = (size_t)-1;
}

/* -------------------------------------------------------------------
 * Small-set mode
 *
 * When every set index is below SM_SMALL_MAX_BITS, the map stores a bare
 * uint64 bitmapword[] from bit 0 (bit i in word i/64) behind an 8-byte
 * header, so a near-zero set pays no per-chunk start or descriptor.
 * Chunk mode is smaller once indices spread.
 *
 * The mode is self-describing in the m_data byte stream: the same
 * 8-byte header word that holds the chunk count in chunk mode has its
 * top bit (SM_SMALL_FLAG) set in small mode, with the bitmapword count
 * in the low 32 bits.  A chunk count never approaches 2^63, so the top
 * bit is free.  This map-level header word is distinct from every
 * per-chunk descriptor (which lives after the 8-byte chunk start), so
 * SM_SMALL_FLAG can never collide with an RLE descriptor (bits 63:62 =
 * 01, SM_RLE_FLAGS) or a real chunk count.  __sm_get_chunk_count / the
 * chunk walkers must never run on a small map; callers gate on
 * __sm_is_small() first.
 *
 * Layout (m_data):  [ SM_SMALL_FLAG | nwords : 8 bytes ][ word[0..nwords) ]
 * m_data_used = SM_SIZEOF_OVERHEAD + nwords * 8.
 * ------------------------------------------------------------------- */

#define SM_SMALL_FLAG   ((uint64_t)1 << 63)
#define SM_SMALL_WMASK  (((uint64_t)1 << 32) - 1)
/* Hard span cap: at 16 words the small form is at most 8 + 16*8 = 136
 * bytes.  It is preferred over the chunk form whenever it is not larger
 * and fits in place; in a tightly-sized buffer a growth-to-shrink is
 * skipped, so the small form can occasionally sit up to one word larger
 * than the chunk equivalent.  Above this cap the map is always in chunk
 * mode. */
#define SM_SMALL_MAX_WORDS 16u
#define SM_SMALL_MAX_BITS  (SM_SMALL_MAX_WORDS * 64u)

static inline bool
__sm_is_small(const sm_t *map)
{
	if (map == NULL || map->m_data == NULL ||
	    map->m_data_used < SM_SIZEOF_OVERHEAD) {
		return (false);
	}
	return ((__sm_load_u64(&map->m_data[0]) & SM_SMALL_FLAG) != 0);
}

static inline size_t
__sm_small_nwords(const sm_t *map)
{
	return ((size_t)(__sm_load_u64(&map->m_data[0]) & SM_SMALL_WMASK));
}

/*
 * The small-set word array starts 8 bytes into m_data.  m_data is
 * 8-aligned for library-owned maps, but sm_wrap/sm_init/sm_open accept
 * a caller buffer that may be arbitrarily aligned (sm.h documents that
 * this works, with a speed cost on some cpus).  So the words are typed
 * __sm_bitvec_unaligned_t -- like every chunk descriptor -- and the
 * compiler emits alignment-safe loads/stores instead of trapping on a
 * strict-alignment cpu or tripping UBSan.  Same codegen on x86_64 and
 * aarch64; a plain `uint64_t *` here was undefined behaviour on a
 * misaligned buffer.
 */
static inline __sm_bitvec_unaligned_t *
__sm_small_words(const sm_t *map)
{
	return ((__sm_bitvec_unaligned_t *)(void *)&map->m_data[
	    SM_SIZEOF_OVERHEAD]);
}

static inline void
__sm_small_set_header(sm_t *map, size_t nwords)
{
	__sm_store_u64((uint8_t *)&map->m_data[0],
	    SM_SMALL_FLAG | (uint64_t)nwords);
}


/* True if idx is set in a small-mode map. */
static bool
__sm_small_contains(const sm_t *map, uint64_t idx)
{
	const size_t w = (size_t)(idx / 64);
	if (w >= __sm_small_nwords(map)) {
		return (false);
	}
	return ((__sm_small_words(map)[w] >> (idx % 64)) & 1u);
}

/* Population count of a small-mode map. */
static uint64_t
__sm_small_cardinality(const sm_t *map)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t n = __sm_small_nwords(map);
	uint64_t c = 0;
	size_t i;
	for (i = 0; i < n; i++) {
		c += (uint64_t)SM_POPCOUNT64(w[i]);
	}
	return (c);
}

static bool
__sm_small_is_empty(const sm_t *map)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t n = __sm_small_nwords(map);
	size_t i;
	for (i = 0; i < n; i++) {
		if (w[i] != 0) {
			return (false);
		}
	}
	return (true);
}

static uint64_t
__sm_small_minimum(const sm_t *map)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t n = __sm_small_nwords(map);
	size_t i;
	for (i = 0; i < n; i++) {
		if (w[i] != 0) {
			return ((uint64_t)i * 64 + (uint64_t)SM_CTZ64(w[i]));
		}
	}
	return (0);
}

static uint64_t
__sm_small_maximum(const sm_t *map)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t n = __sm_small_nwords(map);
	size_t i;
	for (i = n; i-- > 0;) {
		if (w[i] != 0) {
			return ((uint64_t)i * 64 + (63 -
			    (uint64_t)SM_CLZ64(w[i])));
		}
	}
	return (0);
}

/*
 * Number of set bits of a small-mode map in the inclusive range
 * [begin, end].  NB: the caller guarantees begin <= end.
 */
static size_t
__sm_small_rank1(const sm_t *map, uint64_t begin, uint64_t end)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const uint64_t nbits =
	    (uint64_t)__sm_small_nwords(map) * SM_BITS_PER_VECTOR;
	size_t first;
	size_t last;
	size_t count = 0;
	size_t i;

	if (begin >= nbits) {
		return (0);
	}
	if (end >= nbits) {
		end = nbits - 1;
	}
	/* Mask the first and last word to the range, popcount the rest. */
	first = (size_t)(begin / SM_BITS_PER_VECTOR);
	last = (size_t)(end / SM_BITS_PER_VECTOR);
	for (i = first; i <= last; i++) {
		__sm_bitvec_t x = w[i];
		if (i == first) {
			x &= ~(__sm_bitvec_t)0 << (begin % SM_BITS_PER_VECTOR);
		}
		if (i == last) {
			x &= ~(__sm_bitvec_t)0 >>
			    (SM_BITS_PER_VECTOR - 1 - end % SM_BITS_PER_VECTOR);
		}
		count += (size_t)SM_POPCOUNT64(x);
	}
	return (count);
}

/*
 * sm_select on a small-mode map: the position of the n-th (0-based) bit
 * equal to `value` in [0, 2^64 - 1), or SM_IDX_MAX if there is none.
 * Whole words are skipped by popcount and the target word is searched
 * with __sm_word_select.  Every bit past the last word is unset.
 */
static uint64_t
__sm_small_select(const sm_t *map, uint64_t n, bool value)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t nw = __sm_small_nwords(map);
	const uint64_t nbits = (uint64_t)nw * SM_BITS_PER_VECTOR;
	size_t i;

	for (i = 0; i < nw; i++) {
		const __sm_bitvec_t x = value ? w[i] : ~w[i];
		const uint64_t pc = (uint64_t)SM_POPCOUNT64(x);
		if (n < pc) {
			return ((uint64_t)i * SM_BITS_PER_VECTOR +
			    __sm_word_select(x, (size_t)n));
		}
		n -= pc;
	}
	if (value || n >= SM_IDX_MAX - nbits) {
		return (SM_IDX_MAX);
	}
	return (nbits + n);
}

/*
 * The first position >= x whose bit equals `value` in a small-mode map,
 * or SM_IDX_MAX if there is none.  An unset bit always exists below
 * SM_IDX_MAX past the last word, so for value == false SM_IDX_MAX
 * comes back only for x == SM_IDX_MAX.
 */
static uint64_t
__sm_small_next(const sm_t *map, uint64_t x, bool value)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t nw = __sm_small_nwords(map);
	const uint64_t nbits = (uint64_t)nw * SM_BITS_PER_VECTOR;
	size_t i;

	if (x >= nbits) {
		return ((value || x == SM_IDX_MAX) ? SM_IDX_MAX : x);
	}
	for (i = (size_t)(x / SM_BITS_PER_VECTOR); i < nw; i++) {
		__sm_bitvec_t b = value ? w[i] : ~w[i];
		if (i == (size_t)(x / SM_BITS_PER_VECTOR)) {
			b &= ~(__sm_bitvec_t)0 << (x % SM_BITS_PER_VECTOR);
		}
		if (b != 0) {
			return ((uint64_t)i * SM_BITS_PER_VECTOR +
			    (uint64_t)SM_CTZ64(b));
		}
	}
	return (value ? SM_IDX_MAX : nbits);
}

/*
 * sm_span on a small-mode map: the first position p >= idx such that
 * the len bits [p, p + len - 1] all equal `value` (len 0 and 1 both
 * accept the first matching bit), or SM_IDX_MAX if there is none.  It
 * steps from run to run: a run of `value` starts at p and ends where
 * the opposite value next appears.  An unset run past the last member
 * never ends, so it holds len bits whenever p + len - 1 does not
 * overflow, the same bound the chunk path's rank check applies.
 */
static uint64_t
__sm_small_span(const sm_t *map, uint64_t idx, size_t len, bool value)
{
	uint64_t p = __sm_small_next(map, idx, value);

	while (p != SM_IDX_MAX) {
		const uint64_t q = __sm_small_next(map, p, !value);
		if (q == SM_IDX_MAX) {
			if (len == 0 || (uint64_t)len - 1 <= UINT64_MAX - p) {
				return (p);
			}
			return (SM_IDX_MAX);
		}
		if (q - p >= (uint64_t)len) {
			return (p);
		}
		p = __sm_small_next(map, q, value);
	}
	return (SM_IDX_MAX);
}

/*
 * sm_scan on a small-mode map: deliver every set bit after the first
 * `skip`, in ascending order, one batch per word that has any left.
 */
static void
__sm_small_scan(const sm_t *map,
    void (*scanner)(uint64_t[], size_t, void *aux), size_t skip, void *aux)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t nw = __sm_small_nwords(map);
	uint64_t buffer[SM_BITS_PER_VECTOR];
	size_t i;

	for (i = 0; i < nw; i++) {
		__sm_bitvec_t b = w[i];
		const size_t pc = (size_t)SM_POPCOUNT64(b);
		size_t n = 0;
		if (skip >= pc) {
			skip -= pc;
			continue;
		}
		/* Fewer than 64 skipped bits remain in this word. */
		while (skip > 0) {
			b &= b - 1;
			skip--;
		}
		while (b != 0) {
			buffer[n++] = (uint64_t)i * SM_BITS_PER_VECTOR +
			    (uint64_t)SM_CTZ64(b);
			b &= b - 1;
		}
		scanner(&buffer[0], n, aux);
	}
}

/* Materialize a small-mode map into a freshly allocated chunk-mode map
 * (adding each set bit).  Returns NULL on allocation failure.  The
 * caller owns the result and disposes it with sm_free().  Used to give
 * the chunk-walking read/algebra paths a uniform view of a small map
 * without mutating the (const) input. */
static sm_t *__sm_materialize(const sm_t *small);


/**
 * @brief Appends data to the sparsemap's internal buffer.
 *
 * Copies @a buffer_size bytes to the end of the map's data region and
 * advances m_data_used.
 *
 * The caller must have established capacity first, because there is no
 * single correct response to "it does not fit" at this level: the
 * library-owned result maps in sm_union() and friends grow (see
 * __sm_ensure_capacity(), which may reallocate and reassign the
 * caller's pointer), while operations on a caller-supplied buffer must
 * instead fail with errno=ENOSPC (see the SM_ENOUGH_SPACE() macro).
 * A callee cannot pick between grow-and-continue and fail-fast, so the
 * policy stays with the caller.
 *
 * What this function *can* do is refuse to perform an overflowing copy
 * and say so.  It previously returned void and only noted the problem
 * through __sm_assert(), which expands to ((void)0) unless
 * SPARSEMAP_DIAGNOSTIC is defined -- so in a release build a caller
 * that forgot its capacity check got a silent heap overflow instead of
 * a diagnostic.  sm_split() did forget, and the corruption surfaced
 * much later as an unrelated glibc "realloc(): invalid next size".
 * Returning bool makes the compiler point at any caller that does not
 * check (warn_unused_result), which is the property the assert was
 * standing in for.
 *
 * @param[in,out] map          Map whose buffer is appended to.
 * @param[in]     buffer       Bytes to append.
 * @param[in]     buffer_size  Number of bytes to append.
 * @return true on success; false without copying anything if the bytes
 *         would not fit, which indicates a missing caller-side check.
 */
SM_WARN_UNUSED static bool
__sm_append_data(sm_t *map, const uint8_t *buffer, const size_t buffer_size)
{
	if (SM_UNLIKELY(map->m_data_used + buffer_size > __sm_cap(map))) {
		__sm_assert(map->m_data_used + buffer_size <= __sm_cap(map));
		errno = ENOSPC;
		return (false);
	}

	memcpy(&map->m_data[map->m_data_used], buffer, buffer_size);
	map->m_data_used += buffer_size;
	return (true);
}

/**
 * @brief Inserts data into the sparse map at the specified offset.
 *
 * This function asserts that there is enough capacity in the map to accommodate
 * the new data, retrieves the appropriate chunk of data from the map, and then
 * inserts the provided buffer at the given offset. The existing data is moved
 * to make space for the new data, and the map's used data size is updated accordingly.
 *
 * @param[in,out] map Pointer to the sparse map where data will be inserted.
 * @param[in] offset Offset in the map where the data should be inserted.
 * @param[in] buffer Pointer to the buffer containing the data to be inserted.
 * @param[in] buffer_size Size of the buffer in bytes.
 */
static void
__sm_insert_data(sm_t *map, const size_t offset, const uint8_t *buffer,
    const size_t buffer_size)
{
	uint8_t *p;
	__sm_assert(map->m_data_used + buffer_size <= __sm_cap(map));
	__sm_assert(offset <= map->m_data_used);

	p = __sm_get_chunk_data(map, offset);
	memmove(p + buffer_size, p, map->m_data_used - offset);
	memcpy(p, buffer, buffer_size);
	map->m_data_used += buffer_size;
}

/**
 * @brief Removes a contiguous block of data from the sparsemap.
 *
 * This function removes a block of data from the sparsemap at the specified offset
 * and reduces the size of the data used accordingly.
 *
 * @param[in,out] map A pointer to the sparsemap from which data will be removed.
 * @param[in] offset The starting position of the block to be removed.
 * @param[in] gap_size The size of the block to be removed.
 */
static void
__sm_remove_data(sm_t *map, const size_t offset, const size_t gap_size)
{
	uint8_t *p;
	size_t len;
	__sm_assert(map->m_data_used >= gap_size);
	p = __sm_get_chunk_data(map, offset);
	/* `offset` is chunk-data-relative; whether m_data_used counts the
	 * header depends on how the map was opened (see SM_ENOUGH_SPACE).
	 * When it does, this length runs SM_SIZEOF_OVERHEAD past the used
	 * end -- past the allocation if the buffer is exactly full, as
	 * sm_add_range's scratch map is when it is coalesced (5.8.0-5.8.3).
	 * Clamp to the buffer: that never cuts real data in either
	 * convention, since it all lies within the capacity. */
	len = map->m_data_used - offset - gap_size;
	if (SM_SIZEOF_OVERHEAD + offset + gap_size + len > __sm_cap(map))
		len = __sm_cap(map) - SM_SIZEOF_OVERHEAD - offset - gap_size;
	memmove(p, p + gap_size, len);
	map->m_data_used -= gap_size;
}

/**
 * @brief Coalesces the specified chunk with adjacent chunks if conditions are met.
 *
 * This function attempts to merge the provided chunk with its adjacent chunks
 * in a sparse map if they meet certain conditions. The goal is to reduce the
 * number of chunks by combining adjacent ones that form continuous runs.
 *
 * @param[in] map The sparse map that contains the chunk.
 * @param[in] chunk The chunk to be potentially coalesced.
 * @param[in] offset The offset of the chunk in the sparse map.
 * @param[in] start The starting index of the chunk.
 * @param[in,out] p Pointer to the chunk's data.
 * @return The number of chunks that were removed during the coalescing process.
 */
static int
__sm_coalesce_chunk(sm_t *map, __sm_chunk_t *chunk, size_t offset,
    __sm_idx_t start, uint8_t *p, uint64_t idx, bool is_set_op,
    size_t left_hint)
{
	/*
	 * This is called from __sm_chunk_set/unset/merge/split functions when a
	 * there is a chance that chunks should combine into runs to use less
	 * space in the map.
	 *
	 * The provided chunk may have two adjacent chunks, this function first
	 * processes the chunk to the left and then the one to the right.
	 *
	 * In the case that there is a chunk to the left (with a lower starting index)
	 * we examine its type and ending offset as well as it's run length.  Either
	 * type of chunk (sparse and RLE) can have a run.  In the case of an RLE chunk
	 * that's all it can express.  With a sparse chunk a run is defined as adjacent
	 * set bits starting at the 0th index of the chunk and extending up to at most
	 * the maximum size of a chunk without gaps ([1..SM_CHUNK_MAX_CAPACITY] in
	 * length).  When the left chunk's run ends at the starting index of this chunk
	 * we can combine them. Combining these two will always result in an RLE chunk.
	 *
	 * Once that is finished... we may have something to the right as well.  We look
	 * for an adjacent chunk, then determine if it has a run with a starting point
	 * adjacent to the end of a run in this chunk.  At this point we may have
	 * mutated and coalesced the left into the center chunk which we further mutate
	 * and combine with the right.  At most, we can combine three chunks into one in
	 * these two phases.
	 */
	int num_removed = 0;
	const size_t run_length = __sm_chunk_get_run_length(chunk);
	const size_t capacity = __sm_chunk_get_capacity(chunk);
	const bool is_rle = __sm_chunk_is_rle(chunk);

	/* Guard: do not coalesce an invalid RLE chunk */
	if (is_rle && run_length > capacity) {
		return (num_removed);
	}
	/* Did this chunk become all ones, can we compact it with adjacent chunks? */
	if (run_length > 0) {
		__sm_chunk_t adj;

		/* Is there a previous chunk? */
		if (offset > 0) {
			/* Use the caller's left-neighbor hint when present and
			 * pointing strictly left of this chunk; otherwise fall
			 * back to a head-walk.  The hint is only a shortcut: the
			 * `adj_offset < offset` test below plus the
			 * `adj_start + adj_length == start` alignment guard
			 * still fully validate it, so a stale hint is slow
			 * (walks) or rejected, never a wrong merge. */
			const size_t adj_offset =
			    (left_hint != SIZE_MAX && left_hint < offset)
			    ? left_hint
			    : (size_t)__sm_get_chunk_offset(map, start - 1,
			          NULL);
			if (adj_offset < offset) {
				uint8_t *adj_p =
				    __sm_get_chunk_data(map, adj_offset);
				const __sm_idx_t adj_start =
				    __sm_load_idx((const uint8_t *)adj_p);
				size_t adj_length;
				__sm_chunk_init(&adj,
				    adj_p + SM_SIZEOF_OVERHEAD);
				/* Is the adjacent chunk on the left RLE or a sparse chunk of all ones? */
				adj_length = __sm_chunk_get_run_length(&adj);
				if (adj_length > 0) {
					/* Does it align with this chunk? */
					if (adj_start + adj_length == start) {
						if (SM_CHUNK_MAX_CAPACITY +
						        run_length <
						    SM_CHUNK_RLE_MAX_LENGTH) {
							/* Validate before coalescing */
							const size_t adj_capacity =
							    __sm_chunk_get_capacity(
							        &adj);
							const bool adj_is_rle =
							    __sm_chunk_is_rle(
							        &adj);
							/* Calculate new length as span from adjacent start to end of current run */
							const size_t new_length =
							    (start +
							        run_length) -
							    adj_start;
							/*
							 * Derive capacity from VEC-aligned boundaries, looking past the
							 * current chunk (being absorbed) to find the real next neighbor.
							 */
							const size_t
							    merge_data_end =
							        adj_start +
							    new_length;
							bool can_coalesce =
							    true;
							size_t new_capacity =
							    ((merge_data_end +
							         SM_CHUNK_MAX_CAPACITY -
							         1) /
							        SM_CHUNK_MAX_CAPACITY) *
							        SM_CHUNK_MAX_CAPACITY -
							    adj_start;
							const size_t
							    post_offset =
							        offset +
							    SM_SIZEOF_OVERHEAD +
							    __sm_chunk_get_size(
							        chunk);

							if (adj_is_rle &&
							    adj_length >
							        adj_capacity) {
								can_coalesce =
								    false;
							}

							if (post_offset <
							    map->m_data_used -
							        (SM_SIZEOF_OVERHEAD +
							            sizeof(
							                __sm_bitvec_t))) {
								const __sm_idx_t next_start =
								    __sm_load_idx(
								        __sm_get_chunk_data(
								            map,
								            post_offset));
								const size_t avail =
								    next_start -
								    adj_start;
								if (avail <
								    new_capacity) {
									new_capacity =
									    avail;
								}
							}
							if (new_capacity <
							    new_length) {
								new_capacity =
								    new_length;
							}
							if (new_capacity >
							    SM_CHUNK_RLE_MAX_BODY) {
								new_capacity =
								    SM_CHUNK_RLE_MAX_BODY;
							}

							/* Validate that new length fits in available capacity */
							if (can_coalesce &&
							    new_length >
							        new_capacity) {
								can_coalesce =
								    false;
							}

							if (can_coalesce) {
								__sm_chunk_set_rle(
								    &adj);
								__sm_chunk_rle_set_capacity(
								    &adj,
								    new_capacity);
								__sm_chunk_rle_set_length(
								    &adj,
								    new_length);
								__sm_remove_data(
								    map, offset,
								    SM_SIZEOF_OVERHEAD +
								        __sm_chunk_get_size(
								            chunk));
								__sm_set_chunk_count(
								    map,
								    __sm_get_chunk_count(
								        map) -
								        1);

								/* Now chunk is shifted to the left, it becomes the adjacent chunk. */
								p = adj_p;
								offset =
								    adj_offset;
								start =
								    adj_start;
								__sm_chunk_init(
								    chunk,
								    p + SM_SIZEOF_OVERHEAD);
								num_removed +=
								    1;
							}
						}
					}
				}
			}
		}

		/* Is there a next chunk? */
		if (__sm_chunk_is_rle(chunk) ||
		    chunk->m_data[0] == ~(__sm_bitvec_t)0) {
			/*
			 * The adjacent chunk begins after THIS chunk, so its
			 * offset depends on this chunk's real size.  An RLE
			 * chunk is just the descriptor, but the second arm of
			 * the condition above also matches an all-ONES
			 * *sparse* chunk, which carries 32 payload words too.
			 * Using the RLE stride for that case read `adj` from
			 * the middle of this chunk's own payload and, once the
			 * bogus `adj` looked coalescable, removed the wrong
			 * byte range -- __sm_remove_data then walked off the
			 * end of the buffer (ASan reports a
			 * heap-buffer-overflow in memmove under
			 * __sm_coalesce_chunk).  It stayed hidden because
			 * sm_offset used to emit structurally invalid maps,
			 * whose chunk walk bailed out before reaching here.
			 */
			const size_t adj_offset = offset + SM_SIZEOF_OVERHEAD +
			    __sm_chunk_get_size(chunk);
			if (adj_offset < map->m_data_used -
			        (SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t))) {
				uint8_t *adj_p =
				    __sm_get_chunk_data(map, adj_offset);
				const __sm_idx_t adj_start =
				    __sm_load_idx((const uint8_t *)adj_p);
				size_t adj_length;
				__sm_chunk_init(&adj,
				    adj_p + SM_SIZEOF_OVERHEAD);
				/* Is the adjacent right chunk RLE or a sparse with a run of ones? */
				adj_length = __sm_chunk_get_run_length(&adj);
				/* If this is a SET operation and idx is valid and within the adjacent chunk,
				 * use it to calculate accurate run length (prevents overestimation) */
				if (is_set_op && idx != SM_IDX_MAX &&
				    idx >= adj_start) {
					const size_t idx_based_length =
					    idx - adj_start + 1;
					if (idx_based_length < adj_length) {
						adj_length = idx_based_length;
					}
				}
				if (adj_length) {
					/* Does it align with this full sparse chunk? */
					const size_t length =
					    __sm_chunk_get_run_length(chunk);
					if (start + length == adj_start) {
						if (adj_length + length <
						    SM_CHUNK_RLE_MAX_LENGTH) {
							/* Validate adjacent chunk before coalescing */
							const size_t adj_capacity =
							    __sm_chunk_get_capacity(
							        &adj);
							const bool adj_is_rle =
							    __sm_chunk_is_rle(
							        &adj);
							/* Calculate new length as span from this start to end of adjacent run */
							const size_t new_length =
							    (adj_start +
							        adj_length) -
							    start;
							/*
							 * Derive capacity from VEC-aligned boundaries, looking past the
							 * adjacent chunk (being absorbed) to find the real next neighbor.
							 */
							const size_t
							    r_data_end = start +
							    new_length;
							const size_t r_adj_size =
							    __sm_chunk_get_size(
							        &adj);
							const size_t r_post =
							    adj_offset +
							    SM_SIZEOF_OVERHEAD +
							    r_adj_size;
							bool can_coalesce =
							    true;
							size_t new_capacity =
							    ((r_data_end +
							         SM_CHUNK_MAX_CAPACITY -
							         1) /
							        SM_CHUNK_MAX_CAPACITY) *
							        SM_CHUNK_MAX_CAPACITY -
							    start;

							if (adj_is_rle &&
							    adj_length >
							        adj_capacity) {
								can_coalesce =
								    false;
							}

							if (r_post <
							    map->m_data_used -
							        (SM_SIZEOF_OVERHEAD +
							            sizeof(
							                __sm_bitvec_t))) {
								const __sm_idx_t nxt =
								    __sm_load_idx(
								        __sm_get_chunk_data(
								            map,
								            r_post));
								const size_t
								    avail =
								        nxt -
								    start;
								if (avail <
								    new_capacity) {
									new_capacity =
									    avail;
								}
							}
							if (new_capacity <
							    new_length) {
								new_capacity =
								    new_length;
							}
							if (new_capacity >
							    SM_CHUNK_RLE_MAX_BODY) {
								new_capacity =
								    SM_CHUNK_RLE_MAX_BODY;
							}

							/* Validate that new length fits in available capacity */
							if (can_coalesce &&
							    new_length >
							        new_capacity) {
								can_coalesce =
								    false;
							}

							if (can_coalesce) {
								/*
								 * `chunk` becomes RLE, which
								 * is descriptor-only: any
								 * sparse payload words it
								 * carried must go away too,
								 * not just the absorbed
								 * neighbour's bytes.  Leaving
								 * them behind desynchronised
								 * the chunk stream from
								 * m_data_used, so the coalesce
								 * walk kept re-reading the
								 * same bytes, reported
								 * progress forever and
								 * eventually read past the
								 * allocation.  Remove the
								 * neighbour and the payload in
								 * one contiguous span (the
								 * payload sits immediately
								 * before the neighbour).
								 */
								const size_t old_size =
								    __sm_chunk_get_size(chunk);
								const size_t rle_size =
								    sizeof(__sm_bitvec_t);
								const size_t extra =
								    (old_size > rle_size) ?
								    old_size - rle_size :
								    0;
								__sm_chunk_set_rle(
								    chunk);
								__sm_chunk_rle_set_capacity(
								    chunk,
								    new_capacity);
								__sm_chunk_rle_set_length(
								    chunk,
								    new_length);
								__sm_remove_data(
								    map,
								    adj_offset - extra,
								    extra +
								        SM_SIZEOF_OVERHEAD +
								        r_adj_size);
								__sm_set_chunk_count(
								    map,
								    __sm_get_chunk_count(
								        map) -
								        1);
								num_removed +=
								    1;
							}
						}
					}
				}
			}
		}
	}

	return (num_removed);
}

/**
 * @brief Coalesces adjacent chunks in a sparse map, optimizing its structure.
 *
 * This function iterates through the chunks in the provided sparse map and
 * attempts to coalesce adjacent chunks to reduce fragmentation and improve
 * efficiency.
 *
 * @param[in] map The sparse map to coalesce.
 * @return The number of bytes coalesced during the operation.
 */
static size_t
__sm_coalesce_map(sm_t *map)
{
	__sm_chunk_t chunk;
	size_t n = 0, count = __sm_get_chunk_count(map);
	/*
	 * `offset` must track `p`: __sm_coalesce_chunk derives the adjacent
	 * chunk's position from it, so passing a stale 0 while p walks
	 * forward makes it inspect (and remove) the wrong bytes.  It also
	 * used to be `const` at 0, so when a coalesce succeeded the loop
	 * re-examined chunk 0 forever -- 95 identical removals on a 40-byte
	 * map, eventually reading past the allocation (ASan
	 * heap-buffer-overflow in memmove).  The runaway only became
	 * reachable once sm_offset started emitting structurally valid
	 * maps; before that the chunk walk bailed out earlier.
	 */
	size_t offset = 0;
	uint8_t *p = __sm_get_chunk_data(map, offset);

	while (count > 1) {
		__sm_idx_t start;
		size_t chunk_size;
		size_t before;
		size_t amt;
		size_t after;
		/*
		 * The stored chunk count is the only bound on this walk, but a
		 * coalesce shrinks m_data_used (via __sm_remove_data) while the
		 * count can transiently over-report the chunks actually present
		 * in the buffer (seen when sm_add_range feeds an emitter-built
		 * map through here: count > real chunks, so p walked off the
		 * end -- ASan heap-buffer-overflow in __sm_load_idx).  The
		 * buffer's true extent is m_data_used; stop when p reaches it
		 * regardless of the count.  A chunk needs at least the index
		 * word plus one descriptor word, so anything short of that is
		 * past the data.
		 */
		if ((size_t)(p - map->m_data) + SM_SIZEOF_OVERHEAD +
		        SM_SIZEOF_OVERHEAD > map->m_data_used) {
			break;
		}
		start = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		chunk_size = __sm_chunk_get_size(&chunk);
		if (count > 1) {
			SM_PREFETCH(p + SM_SIZEOF_OVERHEAD + chunk_size +
			    SM_SIZEOF_OVERHEAD);
		}
		before = __sm_get_chunk_count(map);
		amt = (size_t)__sm_coalesce_chunk(map, &chunk, offset,
		    start, p, SM_IDX_MAX, false, SIZE_MAX);
		after = __sm_get_chunk_count(map);
		if (amt > 0 && after < before) {
			/* A neighbour was absorbed at this position; stay put
			 * and try to absorb the next one into the same chunk.
			 * The strict decrease guarantees termination. */
			n += amt;
			count = after;
		} else {
			/* No progress here (or a coalesce that did not reduce
			 * the chunk count, which must not be retried -- doing
			 * so spun forever on the same bytes and eventually
			 * read past the allocation).  Move on. */
			n += amt;
			p += SM_SIZEOF_OVERHEAD + chunk_size;
			offset += SM_SIZEOF_OVERHEAD + chunk_size;
			if (count == 0) {
				break;
			}
			count--;
		}
	}

	return (n);
}

/**
 * @brief Separates a run-length encoded (RLE) chunk into new chunks based on the provided parameters.
 *
 * This function is called from various chunk manipulation functions such as
 * set, unset, merge, and split when an RLE chunk needs to be mutated into one
 * or more new chunks. It determines the separation and alignment of the pivot
 * chunk with respect to the target chunk.
 *
 * @param[in] map The sparse map containing the chunks.
 * @param[in] sep The separation information required to perform the chunk separation.
 * @param[in] idx The index within the chunk where the separation or mutation is required.
 * @param[in] state The state representing the operation: 0 for clearing a bit, 1 for setting a bit,
 *                  and -1 for splitting without modifying the map.
 * @return Integer value indicating the status of the operation:
 *         0 if the operation is successful,
 *         an error code otherwise.
 */
static int
__sm_separate_rle_chunk(sm_t *map, __sm_chunk_sep_t *sep, const uint64_t idx,
    const int state)
{
	/*
	 * This is called from __sm_chunk_set/unset/merge/split functions when a
	 * run-length encoded (RLE) chunk must be mutated into one or more new chunks.
	 *
	 * This function expects that the separation information is complete and that
	 * the pivot chunk has yet to be created.  The target will always be RLE and the
	 * pivot will always be a new sparse chunk.  The hard part is where the pivot
	 * lies in relation to the target.
	 *
	 * - left aligned
	 * - right aligned
	 * - centrally aligned
	 *
	 * When left aligned the chunk-aligned starting index of the pivot matches the
	 * starting index of the target. This results in two chunks, one new (the pivot)
	 * on the left, and one shortened RLE on the right.
	 *
	 * When right aligned there are two cases, the second more common one is when
	 * the chunk-aligned starting index of the pivot plus its length extends beyond
	 * the end of the run length of the target RLE chunk but is still within the
	 * capacity of the RLE chunk. This again results in two chunks, one on the left
	 * for the remainder of the run and one to the right.  In rare cases the end of
	 * the pivot chunk perfectly aligns with the end of the target's length.
	 *
	 * The last case is when the chunk-aligned starting index is somewhere within
	 * the body of the target.  This results in three chunks; left, right, and pivot
	 * (or center).
	 *
	 * In all three cases the new chunks (left and right) may be either RLE or
	 * sparse encoded, that's TBD based on their sizes after the pivot area is
	 * removed from the body of the run.
	 */

	__sm_chunk_t pivot_chunk;
	__sm_chunk_t lrc;
	uint64_t aligned_idx;
	int i;
	const size_t base = SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t);
	size_t total;

	__sm_assert(state == 0 || state == 1 || state == -1);
	__sm_assert(SM_IS_CHUNK_RLE(sep->target.chunk));

	if (state == 1) {
		/* setting a bit beyond the run but within capacity */
		__sm_assert(idx >= sep->target.start);
		__sm_assert(idx - sep->target.start < sep->target.capacity);
	} else if (state == 0) {
		/* clearing a bit */
		__sm_assert(idx >= sep->target.start);
		__sm_assert(idx - sep->target.start < sep->target.length);
	} else if (state == -1) {
		/* if `state == -1` we are splitting at idx but leaving map unmodified */
	}

	memset(sep->buf, 0,
	    (SM_SIZEOF_OVERHEAD * (unsigned long)3) +
	        (sizeof(__sm_bitvec_t) * 6));

	/* Find the starting offset for our pivot chunk ... */
	aligned_idx = __sm_get_chunk_aligned_offset(idx);
	__sm_assert(
	    idx >= aligned_idx && idx - aligned_idx < SM_CHUNK_MAX_CAPACITY);
	/* avoid changing the map->m_data and for now work in our buf ... */
	sep->pivot.p = sep->buf;
	__sm_store_idx((uint8_t *)sep->pivot.p, aligned_idx);
	__sm_chunk_init(&pivot_chunk, sep->pivot.p + SM_SIZEOF_OVERHEAD);

	/* The pivot, extracted from a run, starts off as all 1s. */
	pivot_chunk.m_data[0] = ~(__sm_bitvec_t)0;

	if (state == 0) {
		/* To unset, change the flag at the position of the idx to "mixed" ... */
		const size_t vec_idx = (idx - aligned_idx) / SM_BITS_PER_VECTOR;
		const size_t bit_pos = (idx - aligned_idx) % SM_BITS_PER_VECTOR;
		SM_CHUNK_SET_FLAGS(pivot_chunk.m_data[0], vec_idx,
		    SM_PAYLOAD_MIXED);
		/* and clear only the bit at that index in this chunk. */
		pivot_chunk.m_data[1] =
		    ~(__sm_bitvec_t)0 & ~((__sm_bitvec_t)1 << bit_pos);
		sep->pivot.size =
		    SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t) * 2;
	} else if (state == 1) {
		if (idx >= sep->target.start &&
		    idx - sep->target.start < sep->target.length) {
			/* It's a no-op to set a bit in a range of bits already set. */
			return (0);
		}
		sep->pivot.size =
		    SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t) * 2;
	} else if (state == -1) {
		/* Unmodified */
		sep->pivot.size = SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t);
	}

	/* Where did the pivot chunk fall within the original chunk? */
	do {
		if (aligned_idx == sep->target.start &&
		    sep->target.length > SM_CHUNK_MAX_CAPACITY) {
			/*
			 * Left aligned and the run spills past this one window:
			 * two chunks -- the pivot on the left and a shortened RLE
			 * run on the right.  When the run instead fits within one
			 * window (length <= SM_CHUNK_MAX_CAPACITY) there is no
			 * right remainder; that case falls through to the
			 * straddle branch below, which handles aligned_idx ==
			 * start by emitting a single sparse chunk (no left chunk).
			 */
			sep->count = 2;
			sep->ex[1].start = aligned_idx + SM_CHUNK_MAX_CAPACITY;
			sep->ex[1].end = aligned_idx + sep->target.length - 1;
			sep->ex[1].p =
			    (uint8_t *)((uintptr_t)sep->buf + sep->pivot.size);
			__sm_assert(sep->ex[1].start <= sep->ex[1].end);
			__sm_assert(sep->ex[0].p == 0);
			break;
		}

		if (aligned_idx - sep->target.start < sep->target.length &&
		    aligned_idx - sep->target.start + SM_CHUNK_MAX_CAPACITY >=
		        sep->target.length) {
			/*
			 * The pivot straddles the end of the run: its aligned
			 * start lies inside the run, but the run ends within
			 * this one window.  Two chunks total.  The extra
			 * `aligned_idx < start + length` guard is what keeps
			 * amt_over below one window: without it a pivot that
			 * sits ENTIRELY past the run end (aligned_idx >=
			 * start + length -- the case that belongs to the
			 * "beyond the run" branch below) would still enter here
			 * because MAX_CAPACITY > 0 makes the upper-bound test
			 * trivially true, and amt_over = aligned_idx +
			 * MAX_CAPACITY - (start + length) would exceed one
			 * window -- driving amt_over/64*2 past 63 (shift UB) and
			 * first_zero = MAX_CAPACITY - amt_over negative
			 * (size underflow) on maps whose RLE capacity was
			 * widened well past the run.
			 */
			const uint64_t amt_over = aligned_idx +
			    SM_CHUNK_MAX_CAPACITY -
			    (sep->target.start + sep->target.length);
			sep->count = (aligned_idx > sep->target.start) ? 2 : 1;
			/* Does our pivot extend beyond the end of the run. */			/*
			 * With the straddle guard above, 0 <= amt_over <
			 * SM_CHUNK_MAX_CAPACITY, so amt_over / 64 * 2 <= 62 and
			 * first_zero stays in (0, MAX_CAPACITY].  Assert the
			 * bound so a future guard change that reintroduces an
			 * over-one-window pivot trips a test rather than shifts
			 * by >= 64.
			 */
			__sm_assert(amt_over < SM_CHUNK_MAX_CAPACITY);
			if (amt_over > 0) {
				/* The index of the first 0 bit. */
				const size_t first_zero =
				    SM_CHUNK_MAX_CAPACITY - amt_over;
				const size_t bv =
				    first_zero / SM_BITS_PER_VECTOR;
				/* Shorten the pivot chunk because it extends beyond the end of the run ... */
				if (amt_over >= SM_BITS_PER_VECTOR) {
					/*
					 * Clear the `amt_over / 64` whole ONES
					 * vectors that fall past the run end.  `>=`
					 * not `>`: when the run ends exactly one
					 * vector short of the window
					 * (amt_over == 64, a vector-boundary run
					 * tail with amt_over % 64 == 0) that one
					 * trailing ONES vector still has to be
					 * cleared -- with `>` it survived, leaving a
					 * full 64 bits set past the run end (e.g. a
					 * run [0, 1984) kept bits 1984..2047 set).
					 * `~0 >> (amt_over/64*2)` keeps exactly the
					 * SM_FLAGS_PER_INDEX - amt_over/64 leading
					 * ONES flags; the straddle guard bounds
					 * amt_over < SM_CHUNK_MAX_CAPACITY so the
					 * shift is always < 64.
					 */
					pivot_chunk.m_data[0] &=
					    ~(__sm_bitvec_t)0 >>
					    amt_over / SM_BITS_PER_VECTOR * 2;
				}
				if (amt_over % SM_BITS_PER_VECTOR) {
					/* Partial run-tail vector: bits [0, first_zero%64) set. */
					const __sm_bitvec_t tail_mask =
					    ~(~(__sm_bitvec_t)0 << first_zero %
					            SM_BITS_PER_VECTOR);
					/* Change only the flag at the position of the last index to "mixed" ... */
					SM_CHUNK_SET_FLAGS(
					    pivot_chunk.m_data[0], bv,
					    SM_PAYLOAD_MIXED);
					if (state == 0 && bv == (idx - aligned_idx) /
					        SM_BITS_PER_VECTOR) {
						/*
						 * The cleared bit shares the run-tail
						 * vector: keep the single MIXED payload
						 * already written by the state==0 setup
						 * (all-ones-minus-cleared-bit) and just
						 * mask off the bits past the run end.  No
						 * new payload, no size change.
						 */
						pivot_chunk.m_data[1] &= tail_mask;
					} else if (state == 0) {
						/*
						 * Distinct vectors (bv > vec_idx, since the
						 * cleared bit lies within the run).  The
						 * state==0 setup already placed the cleared
						 * bit's payload at m_data[1]; the run-tail
						 * MIXED needs its own payload at m_data[2]
						 * (higher flag index sorts after).  Writing
						 * it to m_data[1] as the non-state==0 path
						 * does would clobber the cleared-bit
						 * payload and leave pivot.size one vector
						 * short -- corrupting the chunk stream.
						 */
						pivot_chunk.m_data[2] = tail_mask;
						sep->pivot.size +=
						    sizeof(__sm_bitvec_t);
					} else {
						/* and unset the bits beyond that. */
						pivot_chunk.m_data[1] = tail_mask;
						if (state == -1) {
							sep->pivot.size +=
							    sizeof(__sm_bitvec_t);
						}
					}
				}
			}

			/*
			 * Make room for the left chunk only when the pivot
			 * actually sits to the right of the run start.  When the
			 * pivot is left aligned (aligned_idx == start, reached via
			 * the fall-through for a run that fits in one window) there
			 * is no left chunk: the masked pivot is the whole result,
			 * a single sparse chunk, and it stays at sep->buf.
			 */
			if (aligned_idx > sep->target.start) {
				/* Move the pivot chunk over to make room for the new left chunk. */
				memmove((uint8_t *)((uintptr_t)sep->buf +
				            SM_SIZEOF_OVERHEAD +
				            (sizeof(__sm_bitvec_t) * 2)),
				    sep->buf, sep->pivot.size);
				memset(sep->buf, 0,
				    SM_SIZEOF_OVERHEAD +
				        (sizeof(__sm_bitvec_t) * 2));
				sep->pivot.p +=
				    SM_SIZEOF_OVERHEAD +
				    (sizeof(__sm_bitvec_t) * 2);
			}

			/* Re-initialize pivot_chunk (moved or not). */
			__sm_chunk_init(&pivot_chunk,
			    sep->pivot.p + SM_SIZEOF_OVERHEAD);

			/* Are we setting a bit beyond the length where we partially overlap? */
			if (state == 1 &&
			    idx - sep->target.start > sep->target.length) {
				const size_t vec_idx =
				    (idx - aligned_idx) / SM_BITS_PER_VECTOR;
				const size_t bit_pos =
				    (idx - aligned_idx) % SM_BITS_PER_VECTOR;
				const size_t existing_mixed =
				    __sm_chunk_get_size(&pivot_chunk) /
				        sizeof(__sm_bitvec_t) -
				    1;
				const size_t cur_flags = SM_CHUNK_GET_FLAGS(
				    pivot_chunk.m_data[0], vec_idx);
				if (cur_flags == SM_PAYLOAD_MIXED) {
					/* Same vector as the partial run -- just OR the bit in. */
					const size_t pos = 1 +
					    __sm_chunk_get_position(
					        &pivot_chunk, vec_idx);
					pivot_chunk.m_data[pos] |=
					    (__sm_bitvec_t)1 << bit_pos;
				} else {
					size_t pos;
					size_t vecs_after;
					/* Different vector -- add a new MIXED flag and payload vector. */
					SM_CHUNK_SET_FLAGS(
					    pivot_chunk.m_data[0], vec_idx,
					    SM_PAYLOAD_MIXED);
					pos = 1 +
					    __sm_chunk_get_position(
					        &pivot_chunk, vec_idx);
					/* Shift existing vectors after this position to make room. */
					vecs_after =
					    existing_mixed - (pos - 1);
					if (vecs_after > 0) {
						memmove(&pivot_chunk
						             .m_data[pos + 1],
						    &pivot_chunk.m_data[pos],
						    vecs_after *
						        sizeof(__sm_bitvec_t));
					}
					pivot_chunk.m_data[pos] =
					    (__sm_bitvec_t)1 << bit_pos;
					sep->pivot.size +=
					    sizeof(__sm_bitvec_t);
				}
				/*
				 * The incremental size accounting above assumes
				 * the initial state==1 reservation (one payload
				 * vector) was consumed by a run-tail MIXED flag.
				 * When the run tail ended on a vector boundary
				 * (amt_over % SM_BITS_PER_VECTOR == 0) there is no
				 * run-tail MIXED, the reserved slot is free, and
				 * the += above over-counts pivot.size by one
				 * vector -- inflating expand_by and inserting a
				 * stray 8 bytes that desync the sequential chunk
				 * walk.  Recompute the pivot size from the chunk's
				 * actual flags so it is exact regardless of which
				 * combination of run-tail / new-bit vectors is
				 * present.
				 */
				sep->pivot.size = SM_SIZEOF_OVERHEAD +
				    __sm_chunk_get_size(&pivot_chunk);
			}
			/* Record information necessary to construct the left chunk
			 * (only when there is one; a left-aligned pivot is a single
			 * chunk with no left remainder). */
			if (aligned_idx > sep->target.start) {
				sep->ex[0].start = sep->target.start;
				sep->ex[0].end = aligned_idx - 1;
				sep->ex[0].p = sep->buf;
				__sm_assert(sep->ex[0].start <= sep->ex[0].end);
			}
			__sm_assert(sep->ex[1].p == 0);
			break;
		}

		if (aligned_idx - sep->target.start >= sep->target.length) {
			/*
			 * The pivot lies entirely beyond the run but within the
			 * chunk's capacity.  The run [start, start + length) is
			 * wholly to the left of the pivot window, so there is
			 * never a right remainder: the result is exactly two
			 * chunks -- the shortened RLE run on the left and the new
			 * sparse pivot holding the toggled bit.
			 *
			 * This used to be split into a
			 * `aligned_idx + MAX_CAPACITY < capacity` case plus an
			 * "unreachable" else that asserted and then fell through
			 * to the central three-chunk code.  That else IS
			 * reachable on a map whose RLE capacity was widened past
			 * roundup(start + length): when the pivot sits in the
			 * final, partial-capacity window (aligned_idx +
			 * MAX_CAPACITY > capacity) the fall-through built a bogus
			 * inverted right chunk (ex[1].start = aligned_idx +
			 * MAX_CAPACITY > ex[1].end = start + length - 1) and
			 * corrupted the stream.  Both windows want the identical
			 * two-chunk layout, so handle them together.
			 */
			sep->count = (sep->target.length > 0) ? 2 : 1;
			pivot_chunk.m_data[0] = (__sm_bitvec_t)0;
			/*
			 * Make room for the left (RLE run) chunk only when the
			 * run is non-empty.  A zero-length run (adversarial: the
			 * writer never emits one) has no left chunk, so the pivot
			 * is the whole result -- a single sparse chunk that stays
			 * at sep->buf.  Without this guard ex[0] below would be
			 * [start, start - 1], an inverted chunk.
			 */
			if (sep->target.length > 0) {
				/* Move the pivot chunk over to make room for the new left chunk. */
				memmove((uint8_t *)((uintptr_t)sep->buf +
				            SM_SIZEOF_OVERHEAD +
				            (sizeof(__sm_bitvec_t) * 2)),
				    sep->buf, sep->pivot.size);
				memset(sep->buf, 0,
				    SM_SIZEOF_OVERHEAD +
				        (sizeof(__sm_bitvec_t) * 2));
				sep->pivot.p +=
				    SM_SIZEOF_OVERHEAD +
				    sizeof(__sm_bitvec_t) * 2;
			}

			/* Re-initialize pivot_chunk (moved or not). */
			__sm_chunk_init(&pivot_chunk,
			    sep->pivot.p + SM_SIZEOF_OVERHEAD);

			if (state == 1) {
				/* Change only the flag at the position of the index to "mixed" ... */
				const size_t vec_idx =
				    (idx - aligned_idx) / SM_BITS_PER_VECTOR;
				const size_t bit_pos =
				    (idx - aligned_idx) % SM_BITS_PER_VECTOR;
				SM_CHUNK_SET_FLAGS(pivot_chunk.m_data[0],
				    vec_idx, SM_PAYLOAD_MIXED);
				/* and set the bit at that index in this chunk. */
				pivot_chunk.m_data[1] |= (__sm_bitvec_t)1
				    << bit_pos;
			}
			/* Record information necessary to construct the left chunk
			 * (only when the run is non-empty; a zero-length run has
			 * no left chunk). */
			if (sep->target.length > 0) {
				sep->ex[0].start = sep->target.start;
				sep->ex[0].end =
				    sep->target.start + sep->target.length - 1;
				sep->ex[0].p = sep->buf;
			}
			break;
		}

		/* The pivot's range is central, there will be three chunks in total. */
		sep->count = 3;
		/* Move the pivot chunk over to make room for the new left chunk. */
		memmove((uint8_t *)((uintptr_t)sep->buf + SM_SIZEOF_OVERHEAD +
		            (sizeof(__sm_bitvec_t) * 2)),
		    sep->buf, sep->pivot.size);
		memset(sep->buf, 0,
		    SM_SIZEOF_OVERHEAD + (sizeof(__sm_bitvec_t) * 2));
		sep->pivot.p +=
		    SM_SIZEOF_OVERHEAD + (sizeof(__sm_bitvec_t) * 2);
		/* Record information necessary to construct the left & right chunks. */
		sep->ex[0].start = sep->target.start;
		sep->ex[0].end = aligned_idx - 1;
		sep->ex[0].p = sep->buf;
		sep->ex[1].start = aligned_idx + SM_CHUNK_MAX_CAPACITY;
		sep->ex[1].end = sep->target.start + sep->target.length - 1;
		sep->ex[1].p = (uint8_t *)((uintptr_t)sep->buf +
		    (SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t) * 2) +
		    sep->pivot.size);
		__sm_assert(sep->ex[0].start < sep->ex[0].end);
		__sm_assert(sep->ex[1].start < sep->ex[1].end);
	} while (0);

	for (i = 0; i < 2; i++) {
		if (sep->ex[i].p) {
			/* First assign the starting offset ... */
			__sm_store_idx((uint8_t *)sep->ex[i].p,
			    sep->ex[i].start);
			/* ... then, construct a chunk ... */
			__sm_chunk_init(&lrc,
			    sep->ex[i].p + SM_SIZEOF_OVERHEAD);
			/* ... determine the type of chunk required ... */
			if (sep->ex[i].end - sep->ex[i].start + 1 >
			    SM_CHUNK_MAX_CAPACITY) {
				/* ... we need a run-length encoding (RLE), chunk ... */
				/* Capacity is set before length to satisfy the invariant */
				const size_t rle_length =
				    sep->ex[i].end - sep->ex[i].start + 1;
				__sm_chunk_set_rle(&lrc);
				/* ... a few things differ left to right ... */
				if (i == 0) {
					/* ... left: extend capacity to the start of the pivot chunk ... */
					__sm_chunk_rle_set_capacity(&lrc,
					    aligned_idx - sep->ex[i].start);
					/* ... and shift the pivot chunk and start of lr[1] left one vector ... */
					memmove(
					    (uint8_t *)((uintptr_t)sep->buf +
					        SM_SIZEOF_OVERHEAD +
					        sizeof(__sm_bitvec_t)),
					    sep->pivot.p, sep->pivot.size);
					memset((uint8_t *)((uintptr_t)sep->buf +
					           SM_SIZEOF_OVERHEAD +
					           sizeof(__sm_bitvec_t) +
					           sep->pivot.size),
					    0, sizeof(__sm_bitvec_t));
					if (sep->ex[1].p) {
						sep->ex[1].p =
						    (uint8_t *)((uintptr_t)sep
						                    ->ex[1]
						                    .p -
						        sizeof(__sm_bitvec_t));
					}
				} else {
					/* ... right: capacity spans from THIS
					 * chunk's start to the end of the original
					 * target's capacity.  Use ex[i].start (the
					 * right chunk's actual aligned start), NOT
					 * aligned_idx (the pivot's start): the two
					 * differ by SM_CHUNK_MAX_CAPACITY whenever the
					 * pivot sits to the left of the right chunk
					 * (every left-aligned and central split).
					 * Using aligned_idx over-counts the capacity by
					 * one window, so the right RLE's capacity
					 * overruns into the following chunk's index
					 * range and the sequential walk resolves
					 * lookups against the wrong chunk. */
					size_t right_cap =
					    (sep->target.start +
					        sep->target.capacity) -
					    sep->ex[i].start;
					if (right_cap >
					    SM_CHUNK_RLE_MAX_CAPACITY) {
						right_cap =
						    SM_CHUNK_RLE_MAX_CAPACITY;
					}
					__sm_chunk_rle_set_capacity(&lrc,
					    right_cap);
				}
				__sm_chunk_rle_set_length(&lrc, rle_length);
				/* ... and record our chunk size. */
				sep->ex[i].size =
				    SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t);
			} else {
				/* ... we need a new sparse chunk, how long should it be? ... */
				const size_t lrl =
				    sep->ex[i].end - sep->ex[i].start + 1;
				/* ... how many flags can we mark as all ones? ... */
				if (lrl >= SM_BITS_PER_VECTOR) {
					/*
					 * `>=` not `>`: a run of exactly one vector
					 * (lrl == SM_BITS_PER_VECTOR) still needs its
					 * single ONES flag set.  With `>` the lrl ==
					 * 64 case fell through with an all-zero flags
					 * word, producing an empty chunk that dropped
					 * a full vector of set bits.  lrl < 64 is
					 * handled by the MIXED branch below, so it
					 * never reaches the UB-shift here.
					 */
					lrc.m_data[0] = ~(__sm_bitvec_t)0 >>
					    (SM_FLAGS_PER_INDEX -
					        lrl / SM_BITS_PER_VECTOR) *
					        2;
				}
				/* ... do we have a mixed flag to create and vector to assign? ... */
				if (lrl % SM_BITS_PER_VECTOR) {
					/*
					 * The vector index is *within* the chunk, not absolute.
					 * Pre-fix this was `(aligned_idx + lrl) / SM_BITS_PER_VECTOR`
					 * which mixes absolute bit position (aligned_idx) with a
					 * chunk-relative length (lrl) and produces shift exponents
					 * way past 64 -- UBSan flagged this with shift-exponent
					 * errors of 64 / 92 / 638 / 702.
					 */
					SM_CHUNK_SET_FLAGS(lrc.m_data[0],
					    lrl / SM_BITS_PER_VECTOR,
					    SM_PAYLOAD_MIXED);
					lrc.m_data[1] |= ~(__sm_bitvec_t)0 >>
					    (SM_BITS_PER_VECTOR - lrl) %
					        SM_BITS_PER_VECTOR;
					/* ... record our chunk size ... */
					sep->ex[i].size = SM_SIZEOF_OVERHEAD +
					    sizeof(__sm_bitvec_t) * 2;
				} else {
					/* ... earlier size estimates were all pessimistic, adjust them ... */
					if (i == 0) {
						/* ... and shift the pivot chunk and start of lr[1] left one vector ... */
						memmove(
						    (uint8_t *)((uintptr_t)
						                    sep->buf +
						        SM_SIZEOF_OVERHEAD +
						        sizeof(__sm_bitvec_t)),
						    sep->pivot.p,
						    sep->pivot.size);
						memset(
						    (uint8_t *)((uintptr_t)
						                    sep->buf +
						        SM_SIZEOF_OVERHEAD +
						        sizeof(__sm_bitvec_t) +
						        sep->pivot.size),
						    0, sizeof(__sm_bitvec_t));
						if (sep->ex[1].p) {
							sep->ex[1].p = (uint8_t
							        *)((uintptr_t)sep
							               ->ex[1]
							               .p -
							    sizeof(
							        __sm_bitvec_t));
						}
					}
					/* ... record our chunk size ... */
					sep->ex[i].size = SM_SIZEOF_OVERHEAD +
					    sizeof(__sm_bitvec_t);
				}
			}
		}
	}

	/* Determine if we have room for this construct. */
	/*
	 * Defense in depth: pre-fix this could compute a negative size_t
	 * if pivot/ex sizes hadn't been populated, propagating into
	 * __sm_insert_data as a SIZE_MAX-ish length and tripping stack
	 * canaries / heap corruption.
	 */
	total = sep->pivot.size + sep->ex[0].size + sep->ex[1].size;
	if (total < base) {
		__sm_when_diag({
			__sm_assert(0 &&
			    "__sm_separate_rle_chunk: pivot/ex sizes uninitialized");
		});
		errno = EINVAL;
		return (-1);
	}
	sep->expand_by = total - base;
	/*
	 * __sm_insert_data's memmove length (m_data_used - offset) treats
	 * `offset` as m_data-relative while the caller passes a data-region
	 * offset, so the shift writes to m_data + m_data_used + expand_by +
	 * SM_SIZEOF_OVERHEAD -- SM_SIZEOF_OVERHEAD past m_data_used +
	 * expand_by.  The SM_ENOUGH_SPACE macro carries the same slack for
	 * this reason; without it here the separate overruns the buffer by
	 * SM_SIZEOF_OVERHEAD bytes at the exact-fit boundary (used +
	 * expand_by == cap) instead of cleanly returning ENOSPC so
	 * sm_add_grow can grow and retry.
	 */
	if (map->m_data_used + sep->expand_by + SM_SIZEOF_OVERHEAD >
	    __sm_cap(map)) {
		errno = ENOSPC;
		return (-1);
	}

	/* Let's knit this into place within the map. */
	__sm_insert_data(map,
	    sep->target.offset + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t),
	    sep->buf + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t),
	    sep->expand_by);
	memcpy(sep->target.p, sep->buf,
	    sep->expand_by + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t));
	__sm_set_chunk_count(map, __sm_get_chunk_count(map) + (sep->count - 1));

	return (0);
}

/* -------------------------------------------------------------------
 * Lifecycle: construction, copy, disposal, and buffer resize
 * ------------------------------------------------------------------- */

/**
 * @brief Clears the given sparse map.
 *
 * This function resets the sparse map by setting all its data to zero and updating
 * its metadata to reflect an empty map.
 *
 * @param[in] map The sparse map to clear.
 */
void
sm_clear(sm_t *map)
{
	if (map == NULL) {
		return;
	}
	__sm_card_invalidate(map);
	/* A buffer too short for the chunk-count header (0..7 bytes, or
	 * NULL) is the empty map with m_data_used == 0: write nothing. */
	if (SM_UNLIKELY(__sm_cap(map) < SM_SIZEOF_OVERHEAD)) {
		map->m_data_used = 0;
		return;
	}
	memset(map->m_data, 0, __sm_cap(map));
	map->m_data_used = SM_SIZEOF_OVERHEAD;
	__sm_set_chunk_count(map, 0);
}

/**
 * @brief Allocates and initializes a sparsemap of the given size.
 *
 * This function creates a new sparsemap structure with allocated memory.
 * If the specified size is zero, a default size of 1024 is used. The function
 * ensures that the internal data array is 8-byte aligned and initializes the sparsemap
 * structure.
 *
 * @param[in] size The size of the sparsemap to allocate.
 * @return A pointer to the allocated sparsemap structure, or NULL if allocation fails.
 */
sm_t *
sparsemap(size_t size)
{
	return (sm_create(size));
}

/**
 * @brief Allocates and initializes a sparsemap of the given size.
 *
 * This function creates a new sparsemap structure with allocated memory.
 * If the specified size is zero, a default size of 1024 is used. The function
 * ensures that the internal data array is 8-byte aligned and initializes the sparsemap
 * structure.
 *
 * @param[in] size The size of the sparsemap to allocate.
 * @return A pointer to the allocated sparsemap structure, or NULL if allocation fails.
 */
sm_t *
sm_create(size_t size)
{
	size_t data_size;
	size_t total_size;
	size_t padding;
	sm_t *map;

	if (size == 0) {
		size = 1024;
	}

	/* Round up to an 8-byte boundary so the data region we allocate
	 * and the (low-bit-tagged) stored capacity agree exactly. */
	size = (size + 7u) & ~(size_t)7;

	data_size = size * sizeof(uint8_t);

	/* Ensure that m_data is 8-byte aligned. */
	total_size = sizeof(sm_t) + data_size;
	padding = total_size % 8 == 0 ? 0 : 8 - (total_size % 8);
	total_size += padding;

	map = (sm_t *)__sm_alloc_zero(total_size);
	if (map) {
		uint8_t *data = (uint8_t *)(((uintptr_t)map + sizeof(sm_t)) &
		    ~(uintptr_t)7);
		sm_init(map, data, size);
		/*
		 * sm_init tags the map as SM_WRAPPED (caller-supplied
		 * buffer); override here because the buffer is contiguous with the
		 * struct and we own both.
		 */
		__sm_set_kind(map, SM_OWNED_CONTIGUOUS);
		__sm_when_diag(
		    { __sm_assert(IS_8_BYTE_ALIGNED(map->m_data)); });
	}
	return (map);
}

/**
 * @brief Disposes of a sparsemap, regardless of allocation lineage.
 *
 * SM_OWNED_CONTIGUOUS  free(map) -- the struct and buffer share one block.
 * SM_OWNED_SPLIT       free(map->m_data) + free(map).
 * SM_WRAPPED           free(map) only -- the data buffer is the caller's
 *                      and is left untouched.
 *
 * Calling with NULL is a no-op.
 */
void
sm_free(sm_t *map)
{
	if (map == NULL) {
		return;
	}
	switch (__sm_kind(map)) {
	case SM_OWNED_SPLIT:
		__sm_free(map->m_data);
		/* fallthrough */
	case SM_OWNED_CONTIGUOUS:
	case SM_WRAPPED:
	default:
		__sm_free(map);
		break;
	}
}

/**
 * @brief Returns a guaranteed-owned, guaranteed-growable copy of \a map.
 *
 * The result is always SM_OWNED_CONTIGUOUS (single calloc, struct +
 * buffer in one heap block).  Use this when you have a sparsemap whose
 * lineage you don't trust and need a self-contained copy that's safe to
 * grow and dispose with sm_free() or libc free().
 */
sm_t *
sm_owned_copy(const sm_t *map)
{
	size_t cap;
	sm_t *out;
	if (map == NULL) {
		return (NULL);
	}
	cap = sm_get_capacity(map);
	out = sm_create(cap);
	if (out == NULL) {
		return (NULL);
	}
	out->m_data_used = map->m_data_used;
	/* m_capacity is already cap; lineage is SM_OWNED_CONTIGUOUS. */
	if (cap > 0 && map->m_data != NULL) {
		memcpy(out->m_data, map->m_data, cap);
	}
	return (out);
}

/**
 * @brief Creates a copy of the given sparse map.
 *
 * This function duplicates the provided sparse map, allocating a new sparse
 * map instance with the same capacity and copying over the used data.
 *
 * @param[in] other The sparse map to be copied.
 * @return A pointer to the newly created sparse map that is a copy of the input,
 *         or NULL if the memory allocation fails.
 */
sm_t *
sm_copy(const sm_t *other)
{
	size_t cap;
	sm_t *map;
	if (other == NULL) {
		errno = EINVAL;
		return (NULL);
	}
	cap = sm_get_capacity(other);
	map = sparsemap(cap);
	if (map) {
		__sm_set_cap_kind(map, cap, SM_OWNED_CONTIGUOUS);
		map->m_data_used = other->m_data_used;
		if (cap > 0) {
			memcpy(map->m_data, other->m_data, cap);
		}
	}
	return (map);
}

/**
 * @brief Wraps a given data array into a sparsemap structure.
 *
 * Allocates and initializes a sm_t structure to manage a provided data array.
 * The sparsemap structure will point to the data array and will track its capacity.
 *
 * @param[in] data Pointer to the data array to be managed by the sparsemap.
 * @param[in] size The size of the data array.
 * @return A pointer to the initialized sm_t structure, or NULL if allocation fails.
 */
sm_t *
sm_wrap(uint8_t *data, const size_t size)
{
	/* Wrap allocates only the struct (caller owns the data buffer);
	 * route through the global allocator so sm_free works correctly. */
	sm_t *map = (sm_t *)__sm_alloc_zero(sizeof(sm_t));
	if (map) {
		map->m_data = data;
		map->m_data_used = 0;
		__sm_set_cap_kind(map, size, SM_WRAPPED);
		__sm_card_invalidate(map);
	}
	return (map);
}

/**
 * @brief Initializes a sparsemap with the provided data and size.
 *
 * This function sets up the initial state of a sparsemap by assigning the given
 * data buffer and capacity. It also clears the sparsemap to ensure it starts empty.
 *
 * @param[in] map A pointer to the sparsemap to initialize.
 * @param[in] data A pointer to the data buffer to be used by the sparsemap.
 * @param[in] size The size of the data buffer in bytes.
 */
void
sm_init(sm_t *map, uint8_t *data, const size_t size)
{
	if (map == NULL) {
		errno = EINVAL;
		return;
	}
	map->m_data = data;
	map->m_data_used = 0;
	__sm_set_cap_kind(map, size, SM_WRAPPED);
	__sm_card_invalidate(map);
	/*
	 * Caller-allocated struct + caller-allocated buffer.  The buffer is
	 * not owned by the library; sm_set_data_size will treat any
	 * grow as a wrap-style promotion (allocate fresh, copy, transition
	 * to SM_OWNED_SPLIT).  sparsemap() overrides this to
	 * SM_OWNED_CONTIGUOUS after calling us.
	 */
	sm_clear(map);
}

/*
 * Remove `len` bytes at m_data offset `at` from a map's used bytes,
 * shifting the bytes after them down.  NB: `at` counts from m_data, so
 * it includes the chunk-count header, and m_data_used must too.
 */
static void
__sm_canon_cut(sm_t *map, size_t at, size_t len)
{
	memmove(map->m_data + at, map->m_data + at + len,
	    map->m_data_used - at - len);
	map->m_data_used -= len;
}

/*
 * Turn every MIXED slot of the sparse chunk at chunk-data offset `off`
 * whose payload word is all zeros or all ones into a ZEROS or ONES flag,
 * dropping the word.  Those slots hold the same members either way; the
 * writers only store the flag form.  Returns the bytes removed.  NB: the
 * whole chunk must lie inside m_data_used.
 */
static size_t
__sm_canon_mixed(sm_t *map, size_t off)
{
	uint8_t *d = __sm_get_chunk_data(map, off) + SM_SIZEOF_OVERHEAD;
	__sm_bitvec_t desc = __sm_load_u64(d);
	size_t at = (size_t)(d - map->m_data) + sizeof(__sm_bitvec_t);
	size_t removed = 0;
	size_t s;

	for (s = 0; s < SM_FLAGS_PER_INDEX; s++) {
		__sm_bitvec_t w;
		if (SM_CHUNK_GET_FLAGS(desc, s) != SM_PAYLOAD_MIXED) {
			continue;
		}
		w = __sm_load_u64(map->m_data + at);
		if (w != 0 && w != ~(__sm_bitvec_t)0) {
			at += sizeof(__sm_bitvec_t);
			continue;
		}
		SM_CHUNK_SET_FLAGS(desc, s,
		    w == 0 ? SM_PAYLOAD_ZEROS : SM_PAYLOAD_ONES);
		__sm_canon_cut(map, at, sizeof(__sm_bitvec_t));
		removed += sizeof(__sm_bitvec_t);
	}
	__sm_store_u64(d, desc);
	return (removed);
}

/*
 * Turn every NONE flag below the highest data-bearing slot of a sparse
 * descriptor into ZEROS and return the new descriptor.  A NONE slot and
 * a ZEROS slot both hold no member at the same 64 positions; only the
 * capacity differs, and NONE there is the shape check (f) of
 * sm_validate rejects.  The flag occupies no payload word either way,
 * so the chunk keeps its size.
 */
static __sm_bitvec_t
__sm_canon_none(__sm_bitvec_t desc)
{
	const __sm_bitvec_t hi = desc & SM_DESC_HI_BITS;
	__sm_bitvec_t below;
	if (hi == 0) {
		return (desc);
	}
	/* Bits up to and including the highest data slot's flag pair. */
	below = ~(__sm_bitvec_t)0 >> SM_CLZ64(hi);
	/* NONE (2#01) to ZEROS (2#00) clears the low bit of each NONE
	 * flag in range; no other flag has the 01 pattern. */
	return (desc & ~((__sm_desc_none_mask(desc) >> 1) & below));
}

/* Bytes one extra RLE piece of a split takes: its start and descriptor. */
#define SM_CANON_PIECE (SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t))

/*
 * The pieces after the first that an RLE run of `length` bits splits
 * into.  The writers since 5.9.0 cap a run at SM_CHUNK_RLE_MAX_BODY
 * bits, and the 31-bit length field holds less than twice that, so the
 * answer is 0 or 1.
 */
static inline size_t
__sm_canon_extra_pieces(size_t length)
{
	return (length > SM_CHUNK_RLE_MAX_BODY ?
	        (length - 1) / SM_CHUNK_RLE_MAX_BODY :
	        0);
}

/* roundup(length, SM_CHUNK_MAX_CAPACITY): the capacity a writer gives a
 * run of `length` bits when it lays the run down. */
static inline size_t
__sm_canon_rle_capacity(size_t length)
{
	return ((length + SM_CHUNK_MAX_CAPACITY - 1) / SM_CHUNK_MAX_CAPACITY *
	    SM_CHUNK_MAX_CAPACITY);
}

/*
 * True when an RLE capacity has the form the writers store: a positive
 * multiple of SM_CHUNK_MAX_CAPACITY, at most SM_CHUNK_RLE_MAX_BODY.  A
 * writer lays a run down with capacity roundup(length, 2048) and keeps
 * the capacity when sm_remove shortens the run from its end, so any
 * such multiple at or above the length occurs.
 */
static inline bool
__sm_rle_capacity_ok(size_t capacity)
{
	return (capacity > 0 && capacity % SM_CHUNK_MAX_CAPACITY == 0 &&
	    capacity <= SM_CHUNK_RLE_MAX_BODY);
}

/*
 * Give the RLE chunk at chunk-data offset `off` a capacity of the form
 * the writers store (__sm_rle_capacity_ok), and split a run longer than
 * SM_CHUNK_RLE_MAX_BODY into SM_CHUNK_RLE_MAX_BODY-bit pieces, as the
 * writers since 5.9.0 do (5.8.5 grew one RLE chunk to 2^31 - 1 bits).
 * Older writers also left capacities that are not a multiple of 2048,
 * anything up to 0x7FFFFFFF or below 2048, and sm_union and sm_add near
 * the end of such a chunk built maps sm_validate rejects; those become
 * roundup(length, 2048).  A capacity already of the writers' form is
 * left alone, so a canonical stream keeps its bytes.  No member moves:
 * the run and its start stay put.  The new capacity never reaches the
 * next chunk, because that chunk starts on a 2048 boundary at or past
 * start + length.  A split piece starts on a 2048 boundary too, since
 * SM_CHUNK_RLE_MAX_BODY is a multiple of 2048, and a run that ends at
 * 2^64 still does: start + length <= 2^64 bounds every piece.
 *
 * Returns the number of chunks added.  A split that does not fit the
 * buffer's capacity is skipped, leaving a run sm_validate rejects; the
 * entry points reserve the room first (__sm_canon_split_need).  NB: the
 * chunk must lie inside m_data_used with a length in (0, capacity].
 */
static size_t
__sm_canon_rle(sm_t *map, size_t off)
{
	uint8_t *p = __sm_get_chunk_data(map, off);
	const __sm_idx_t start = __sm_load_idx(p);
	__sm_chunk_t chunk;
	size_t length;
	size_t extra;
	size_t i;

	__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
	length = __sm_chunk_rle_get_length(&chunk);
	extra = __sm_canon_extra_pieces(length);
	if (extra == 0) {
		if (!__sm_rle_capacity_ok(__sm_chunk_rle_get_capacity(&chunk))) {
			__sm_chunk_rle_set_capacity(&chunk,
			    __sm_canon_rle_capacity(length));
		}
		return (0);
	}
	if (extra * SM_CANON_PIECE > __sm_cap(map) - map->m_data_used) {
		return (0);
	}
	/* The first piece stays here; each later one follows the piece
	 * before it.  Only the last piece can be shorter. */
	__sm_chunk_rle_set_capacity(&chunk, SM_CHUNK_RLE_MAX_BODY);
	__sm_chunk_rle_set_length(&chunk, SM_CHUNK_RLE_MAX_BODY);
	for (i = 1; i <= extra; i++) {
		const size_t rest = length - i * SM_CHUNK_RLE_MAX_BODY;
		const size_t len = rest < SM_CHUNK_RLE_MAX_BODY ? rest :
		    SM_CHUNK_RLE_MAX_BODY;
		const size_t at = SM_SIZEOF_OVERHEAD + off + i * SM_CANON_PIECE;
		SM_ALIGNAS(__sm_bitvec_t) uint8_t piece[SM_CANON_PIECE];
		__sm_chunk_t pc;
		__sm_store_idx(piece,
		    start + (__sm_idx_t)(i * SM_CHUNK_RLE_MAX_BODY));
		memset(piece + SM_SIZEOF_OVERHEAD, 0, sizeof(__sm_bitvec_t));
		__sm_chunk_init(&pc, piece + SM_SIZEOF_OVERHEAD);
		__sm_chunk_set_rle(&pc);
		__sm_chunk_rle_set_capacity(&pc, __sm_canon_rle_capacity(len));
		__sm_chunk_rle_set_length(&pc, len);
		memmove(map->m_data + at + SM_CANON_PIECE, map->m_data + at,
		    map->m_data_used - at);
		memcpy(map->m_data + at, piece, SM_CANON_PIECE);
		map->m_data_used += SM_CANON_PIECE;
	}
	__sm_set_chunk_count(map, __sm_get_chunk_count(map) + extra);
	return (extra);
}

/*
 * The bytes __sm_canonicalize's RLE splits will add to `map`.  It walks
 * the same chunks __sm_canonicalize does and stops where it stops.  The
 * other rewrites only shrink the stream, so a map with this many free
 * bytes past m_data_used can always be canonicalized in place.
 */
static size_t
__sm_canon_split_need(const sm_t *map)
{
	size_t count;
	size_t i;
	size_t off = 0;
	size_t need = 0;
	if (map->m_data_used < SM_SIZEOF_OVERHEAD || __sm_is_small(map)) {
		return (0);
	}
	count = __sm_get_chunk_count(map);
	for (i = 0; i < count; i++) {
		__sm_chunk_t chunk;
		size_t size;
		if (SM_SIZEOF_OVERHEAD + off + SM_SIZEOF_OVERHEAD +
		        sizeof(__sm_bitvec_t) >
		    map->m_data_used) {
			break;
		}
		__sm_chunk_init(&chunk,
		    __sm_get_chunk_data(map, off) + SM_SIZEOF_OVERHEAD);
		size = SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		if (SM_SIZEOF_OVERHEAD + off + size > map->m_data_used) {
			break;
		}
		if (__sm_chunk_is_rle(&chunk)) {
			const size_t len = __sm_chunk_rle_get_length(&chunk);
			if (len > __sm_chunk_rle_get_capacity(&chunk)) {
				break;
			}
			need += __sm_canon_extra_pieces(len) * SM_CANON_PIECE;
		}
		off += size;
	}
	return (need);
}

/*
 * Rewrite a chunk-mode map read from untrusted bytes into the canonical
 * form sm_validate checks, before it is validated, without changing a
 * member.  Older writers left shapes the current ones never do, and the
 * readers answer inconsistently on them, so sm_validate rejects them in
 * memory and the decode entry points (sm_open, sm_open_copy and
 * sm_deserialize) fix them here instead of refusing the file:
 *
 *   - A chunk that holds no member is dropped.  5.8.5's sm_split could
 *     leave one; sm_minimum and sm_maximum reported an empty sparse
 *     chunk's edge, and the RLE readers counted a length-0 run as its
 *     full capacity.
 *   - A MIXED payload word of all zeros or all ones becomes a ZEROS or
 *     ONES flag (writers through 5.2.0 stored them).  sm_maximum and
 *     sm_minimum reported a bit that is not a member, and sm_is_empty
 *     said false with sm_cardinality 0.
 *   - A NONE flag below a data-bearing slot becomes ZEROS (writers
 *     through 5.2.0 left them).  sm_offset shifted the NONE along and
 *     built a map sm_validate rejects.
 *   - An RLE capacity that is not a positive multiple of 2048 up to
 *     SM_CHUNK_RLE_MAX_BODY becomes roundup(length, 2048), and a run
 *     longer than SM_CHUNK_RLE_MAX_BODY is split (see __sm_canon_rle).
 *
 * Canonicalization is the identity on a canonical stream, so it is
 * idempotent.  Only a split grows the stream; the caller reserves
 * __sm_canon_split_need bytes past m_data_used first.  The walk stops at
 * the first chunk that does not fit in m_data_used, or whose run is
 * longer than its capacity; sm_validate rejects that map.
 */
static void
__sm_canonicalize(sm_t *map)
{
	size_t count;
	size_t i;
	size_t off = 0;
	if (map->m_data_used < SM_SIZEOF_OVERHEAD || __sm_is_small(map)) {
		return;
	}
	count = __sm_get_chunk_count(map);
	for (i = 0; i < count; i++) {
		__sm_chunk_t chunk;
		size_t size;
		if (SM_SIZEOF_OVERHEAD + off + SM_SIZEOF_OVERHEAD +
		        sizeof(__sm_bitvec_t) >
		    map->m_data_used) {
			return;
		}
		__sm_chunk_init(&chunk,
		    __sm_get_chunk_data(map, off) + SM_SIZEOF_OVERHEAD);
		size = SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		if (SM_SIZEOF_OVERHEAD + off + size > map->m_data_used) {
			return;
		}
		if (__sm_chunk_is_empty_any(&chunk)) {
			__sm_canon_cut(map, SM_SIZEOF_OVERHEAD + off, size);
			__sm_set_chunk_count(map,
			    __sm_get_chunk_count(map) - 1);
			continue;
		}
		if (!__sm_chunk_is_rle(&chunk)) {
			size -= __sm_canon_mixed(map, off);
			chunk.m_data[0] = __sm_canon_none(chunk.m_data[0]);
			if (__sm_chunk_is_empty_any(&chunk)) {
				__sm_canon_cut(map, SM_SIZEOF_OVERHEAD + off,
				    size);
				__sm_set_chunk_count(map,
				    __sm_get_chunk_count(map) - 1);
				continue;
			}
		} else if (__sm_chunk_rle_get_length(&chunk) >
		    __sm_chunk_rle_get_capacity(&chunk)) {
			return;
		} else {
			const size_t added = __sm_canon_rle(map, off);
			size += added * SM_CANON_PIECE;
			count += added;
			i += added;
		}
		off += size;
	}
}

/*
 * Make room in a map the library owns for __sm_canonicalize's splits,
 * then canonicalize it.  Returns the map, which may have moved, or NULL
 * after freeing it when the larger buffer cannot be allocated.
 */
static sm_t *
__sm_canonicalize_owned(sm_t *map)
{
	const size_t need = __sm_canon_split_need(map);
	if (need > __sm_cap(map) - map->m_data_used) {
		sm_t *m = sm_set_data_size(map, NULL,
		    (map->m_data_used + need + 7) & ~(size_t)7);
		if (m == NULL) {
			sm_free(map);
			return (NULL);
		}
		map = m;
	}
	__sm_canonicalize(map);
	return (map);
}

/**
 * @brief Initializes a sparse map with given data and size.
 *
 * This function sets up the sparse map by assigning the provided data array and
 * size, and calculates the initial data usage.
 *
 * @param[in,out] map The sparse map to initialize.
 * @param[in] data Pointer to the data array to be used by the sparse map.
 * @param[in] size The capacity of the data array.
 */
void
sm_open(sm_t *map, uint8_t *data, const size_t size)
{
	size_t claimed_count;
	size_t walked_count;
	if (map == NULL) {
		errno = EINVAL;
		return;
	}
	map->m_data = data;
	__sm_card_invalidate(map);
	/*
	 * Set m_capacity and a temporary m_data_used = capacity *before*
	 * calling __sm_get_size_impl.  __sm_get_size_impl walks chunks via
	 * __sm_get_chunk_count, which since v1.0.0 short-circuits to 0
	 * when m_data_used < SM_SIZEOF_OVERHEAD (the empty-map guard for
	 * the heisenbug-related fix).  Without the temporary, sm_open of
	 * a fully-populated buffer reads its chunk count as 0 and produces
	 * a stunt-map with m_data_used = 4 -- which then trips a size_t
	 * underflow downstream when something tries to insert at the
	 * supposed-end of the chunks region.
	 *
	 * sm_open is for deserializing into a caller-supplied
	 * struct + buffer; lineage matches sm_init (SM_WRAPPED).
	 */
	__sm_set_cap_kind(map, size, SM_WRAPPED);
	/* Too short to hold the chunk-count header (size 0..7, including
	 * sm_open(m, NULL, 0)): the empty map.  Read and write nothing --
	 * __sm_cap rounds the size down to 0, but the walk below would
	 * still load an 8-byte header past the caller's buffer. */
	if (SM_UNLIKELY(size < SM_SIZEOF_OVERHEAD)) {
		map->m_data_used = 0;
		return;
	}
	map->m_data_used = __sm_cap(map);
	/* Small-set body: the header word's top bit is set.  Its size is
	 * fixed by the word count; don't run the chunk walk on it. */
	if (__sm_is_small(map)) {
		const size_t nwords = __sm_small_nwords(map);		map->m_data_used =
		    SM_SIZEOF_OVERHEAD + nwords * sizeof(uint64_t);
		if (map->m_data_used > __sm_cap(map) || !sm_validate(map)) {
			__sm_store_u64(&map->m_data[0], 0);
			map->m_data_used = SM_SIZEOF_OVERHEAD;
		}
		return;
	}
	/* The stored count as the buffer claims it, before __sm_get_size_impl
	 * silently truncates it to the valid prefix.  A mismatch is an S1(e)
	 * violation (stored count disagrees with the walk). */
	claimed_count = __sm_get_chunk_count(map);
	map->m_data_used = __sm_get_size_impl(map);
	walked_count = __sm_get_chunk_count(map);
	/* An untrusted buffer must be structurally valid or it is replaced
	 * with an empty (valid) map -- the same contract sm_deserialize
	 * already enforces. */
	if (claimed_count == walked_count) {
		/* A split that does not fit the caller's buffer: leave the
		 * buffer as it is, so the caller can retry with sm_open_copy
		 * or a larger buffer, and make the map the empty map of
		 * capacity 0, as for a buffer too short for the header. */
		if (__sm_canon_split_need(map) >
		    __sm_cap(map) - map->m_data_used) {
			__sm_set_cap_kind(map, 0, SM_WRAPPED);
			map->m_data_used = 0;
			errno = ENOSPC;
			return;
		}
		__sm_canonicalize(map);
	}
	if (claimed_count != walked_count || !sm_validate(map)) {
		__sm_store_u64(&map->m_data[0], 0);
		map->m_data_used = SM_SIZEOF_OVERHEAD;
	}
}

sm_t *
sm_open_copy(const uint8_t *data, size_t n, size_t slack)
{
	size_t cap;
	sm_t *m;
	if (data == NULL && n > 0)
		return (NULL);
	/* sm_create needs at least SM_SIZEOF_OVERHEAD bytes; bump up if the
	 * caller asked for less. */
	cap = n + slack;
	if (cap < SM_SIZEOF_OVERHEAD)
		cap = SM_SIZEOF_OVERHEAD;
	m = sm_create(cap);
	if (m == NULL)
		return (NULL);
	if (n > 0) {
		size_t claimed_count;
		size_t walked_count;
		memcpy(sm_get_data(m), data, n);
		/* Small-set body: fixed size, no chunk walk. */
		if (n >= SM_SIZEOF_OVERHEAD && __sm_is_small(m)) {
			const size_t nwords = __sm_small_nwords(m);
			m->m_data_used =
			    SM_SIZEOF_OVERHEAD + nwords * sizeof(uint64_t);
			if (m->m_data_used > n || !sm_validate(m)) {
				sm_free(m);
				return (NULL);
			}
			__sm_set_kind(m, SM_OWNED_CONTIGUOUS);
			return (m);
		}
		/* sm_open re-derives m_data_used from the chunk count + walk;
		 * temporarily set m_data_used = capacity so the empty-map guard
		 * in __sm_get_chunk_count doesn't short-circuit during the walk. */
		m->m_data_used = __sm_cap(m);
		claimed_count = __sm_get_chunk_count(m);
		m->m_data_used = __sm_get_size_impl(m);
		walked_count = __sm_get_chunk_count(m);
		/* Untrusted bytes: reject anything not structurally valid
		 * rather than returning a half-parsed map. */
		if (claimed_count == walked_count) {
			m = __sm_canonicalize_owned(m);
			if (m == NULL) {
				return (NULL);
			}
		}
		if (claimed_count != walked_count || !sm_validate(m)) {
			sm_free(m);
			return (NULL);
		}
	}
	/* sm_open's regular implementation transitions the lineage to
	 * SM_WRAPPED -- but here the buffer is contiguous with the struct
	 * because we got it from sm_create.  Restore the correct lineage so
	 * sm_free does the right thing and so subsequent grows can use the
	 * single-block realloc path. */
	__sm_set_kind(m, SM_OWNED_CONTIGUOUS);
	return (m);
}

/**
 * @brief Resizes the data buffer of the sparsemap.
 *
 * Behaviour depends on the calling form and the map's allocation
 * lineage:
 *
 *   sm_set_data_size(map, NULL, size)
 *     Library-managed grow / shrink.  Always succeeds (returning a
 *     possibly-relocated map pointer) or returns NULL on allocation
 *     failure.  Never silently no-ops the resize.
 *
 *       SM_OWNED_CONTIGUOUS -- realloc the single struct+buffer block.
 *                             Caller must update all map references to
 *                             the returned pointer.
 *       SM_OWNED_SPLIT      -- realloc m_data; map struct stays put.
 *       SM_WRAPPED          -- if size <= m_capacity, simply update
 *                             m_capacity (caller's buffer is still
 *                             theirs).  If size > m_capacity, allocate
 *                             a fresh library-owned buffer of the
 *                             requested size, memcpy the m_data_used
 *                             prefix into it, redirect m_data, and
 *                             transition lineage to SM_OWNED_SPLIT.
 *                             The caller's original buffer is left
 *                             untouched and remains theirs.
 *
 *   sm_set_data_size(map, data, size)  [data != NULL]
 *     Re-point the map at a caller-supplied buffer.  m_capacity is
 *     updated; copying any existing bits is the caller's
 *     responsibility.  Lineage transitions to SM_WRAPPED -- the library
 *     does not own the new buffer and will not realloc/free it on the
 *     caller's behalf.
 *
 * @param[in,out] map   The sparsemap to resize.  Must be non-NULL.
 * @param[in]     data  Optional caller-supplied buffer; NULL means
 *                      "library decides".
 * @param[in]     size  New buffer size in bytes.
 * @return The (possibly relocated) sparsemap pointer on success,
 *         or NULL on allocation failure.
 */
sm_t *
sm_set_data_size(sm_t *map, uint8_t *data, const size_t size)
{
	size_t asize;
	size_t cur_cap;
	if (map == NULL) {
		return (NULL);
	}

	/* Caller-driven re-point: trust them, transition to SM_WRAPPED. */
	if (data != NULL) {
		if (data != map->m_data) {
			map->m_data = data;
		}
		__sm_set_cap_kind(map, size, SM_WRAPPED);
		return (map);
	}

	/* Library-managed resize.  Round the requested size up to an
	 * 8-byte boundary so the allocated buffer and the stored (low-bit-
	 * tagged) capacity agree exactly; __sm_set_cap_kind rounds down,
	 * so an already-aligned size round-trips unchanged. */
	asize = (size + 7u) & ~(size_t)7;
	cur_cap = __sm_cap(map);
	switch (__sm_kind(map)) {
	case SM_OWNED_CONTIGUOUS: {
		size_t total_size;
		size_t padding;
		const size_t old_capacity = cur_cap;
		sm_t *m;
		if (size == cur_cap) {
			return (map);
		}
		/*
		 * Realloc the single block.  Allocate room for the struct + the
		 * new data buffer + alignment padding so m_data lands on an 8-byte
		 * boundary.
		 */
		total_size = sizeof(sm_t) + size;
		padding =
		    total_size % 8 == 0 ? 0 : 8 - (total_size % 8);
		total_size += padding;

		m = (sm_t *)__sm_realloc(map, total_size);
		if (!m) {
			/* Original block still valid; leave map untouched. */
			return (NULL);
		}
		m->m_data =
		    (uint8_t *)(((uintptr_t)m + sizeof(sm_t)) & ~(uintptr_t)7);
		if (size > old_capacity) {
			/* Zero the newly-acquired tail so chunk metadata stays clean. */
			memset(m->m_data + old_capacity, 0,
			    size - old_capacity);
		}
		__sm_set_cap_kind(m, size, SM_OWNED_CONTIGUOUS);
		/*
		 * m_data_used does not change on grow; on shrink the caller is
		 * responsible for ensuring m_data_used <= size before calling.
		 */
		if (m->m_data_used > __sm_cap(m)) {
			m->m_data_used = __sm_cap(m);
		}
		__sm_when_diag({ __sm_assert(IS_8_BYTE_ALIGNED(m->m_data)); });
		return (m);
	}

	case SM_OWNED_SPLIT: {
		uint8_t *new_data;
		if (size == cur_cap) {
			return (map);
		}
		new_data = (uint8_t *)__sm_realloc(map->m_data, size);
		if (!new_data) {
			return (NULL);
		}
		if (size > cur_cap) {
			memset(new_data + cur_cap, 0, size - cur_cap);
		}
		map->m_data = new_data;
		__sm_set_cap_kind(map, size, SM_OWNED_SPLIT);
		if (map->m_data_used > __sm_cap(map)) {
			map->m_data_used = __sm_cap(map);
		}
		return (map);
	}

	case SM_WRAPPED: {
		uint8_t *new_data;
		size_t copy_bytes;
		/*
		 * Caller owns m_data.  Two cases:
		 *
		 *   size <= capacity (shrink or same):
		 *     We do not own the buffer, so we cannot realloc/free it.  Just
		 *     update the recorded capacity to "use no more than `size`
		 *     bytes of the caller's buffer".  The caller's buffer is
		 *     unchanged and remains theirs to free.
		 *
		 *   size > capacity (grow):
		 *     Allocate a fresh library-owned buffer of the requested size,
		 *     copy the in-use prefix (m_data_used bytes), redirect m_data,
		 *     transition lineage to SM_OWNED_SPLIT.  The caller's original
		 *     buffer is untouched and remains theirs.
		 *
		 *     This is the path that fixes the heisenbug from
		 *     HEISENBUG_REPORT.md: pre-fix, the function silently set
		 *     the capacity without allocating storage, and the next
		 *     sm_add corrupted the heap.
		 */
		if (size <= cur_cap) {
			__sm_set_cap_kind(map, size, SM_WRAPPED);
			if (map->m_data_used > __sm_cap(map)) {
				map->m_data_used = __sm_cap(map);
			}
			return (map);
		}

		new_data = (uint8_t *)__sm_alloc_zero(asize);
		if (!new_data) {
			return (NULL);
		}
		copy_bytes = map->m_data_used <= cur_cap ?
		    map->m_data_used :
		    cur_cap;
		if (copy_bytes > 0 && map->m_data != NULL) {
			memcpy(new_data, map->m_data, copy_bytes);
		}
		map->m_data = new_data;
		__sm_set_cap_kind(map, asize, SM_OWNED_SPLIT);
		return (map);
	}
	}

	/* Unreachable. */
	__sm_when_diag(
	    { __sm_assert(0 && "unknown sparsemap allocation lineage"); });
	return (NULL);
}

/* -------------------------------------------------------------------
 * Small-set <-> chunk transitions
 * ------------------------------------------------------------------- */

static __sm_idx_t __sm_map_set(sm_t *map, uint64_t idx, bool coalesce,
    sm_cursor_t *cur);
static void __sm_expand_sparse_chunk(const __sm_chunk_t *chunk,
    __sm_bitvec_t words[32], int cap_flags[32]);

/*
 * True when the bits of a small-mode map form one contiguous run from
 * bit 0, i.e. the set is exactly {0, 1, ..., maxbit}.  Such a run is the
 * one case the RLE build can encode as a single descriptor-only RLE
 * chunk (start 0, length maxbit+1) -- see __sm_small_chunk_bytes and
 * __sm_promote.  A run that does not start at bit 0 (or has any gap)
 * cannot be an RLE chunk and must use the sparse form.
 */
static bool
__sm_small_is_run_from_zero(const sm_t *map, uint64_t *run_len_out)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t n = __sm_small_nwords(map);
	uint64_t len = 0;
	bool ended = false;
	size_t i;
	for (i = 0; i < n; i++) {
		const uint64_t lo = w[i];
		if (ended) {
			if (lo != 0) {
				return (false); /* bits after the run: a gap */
			}
			continue;
		}
		if (lo == ~(uint64_t)0) {
			len += 64;
			continue;
		}
		if (lo == 0) {
			ended = true; /* run ends on a whole-word boundary */
			continue;
		}
		/* Partial word: must be a low-contiguous mask (1<<r)-1. */
		if ((lo & (lo + 1)) != 0) {
			return (false); /* not a low-contiguous prefix */
		}
		len += (uint64_t)SM_POPCOUNT64(lo);
		ended = true;
	}
	if (run_len_out != NULL) {
		*run_len_out = len;
	}
	return (len > 0);
}

/*
 * Byte footprint the single low chunk would occupy for the bits
 * currently held in a small-mode map.  The RLE build has THREE candidate
 * chunk-mode encodings for a set whose max index is below one chunk's
 * 2048-bit window; this returns the cheapest:
 *
 *   sparse chunk  = 8 (count) + 8 (start) + 8 (descriptor)
 *                 + 8 per 64-bit word that is neither all-zero (a ZEROS
 *                   slot, not stored) nor all-one (a ONES slot, not
 *                   stored) -- i.e. one payload word per MIXED word;
 *   RLE chunk     = 8 (count) + 8 (start) + 8 (descriptor) = 24, with no
 *                   payload, but ONLY when the bits form a single run
 *                   from bit 0 (an RLE chunk encodes [start, start+len)).
 *
 * A dense-but-not-word-aligned run such as {0..1000} is 32 bytes sparse
 * (word 15 is MIXED, so its payload word is stored) but 24 bytes as an
 * RLE chunk; the RLE-aware minimum makes __sm_promote pick the 24-byte
 * form.  A word-aligned all-ones run such as {0..1023} is already 24
 * bytes sparse (every word is a ONES slot), so RLE ties and either form
 * is chosen.  A sparse scatter such as {0,5,70} has no run to compress,
 * so only the sparse cost applies and the flat small form usually wins.
 */
static size_t
__sm_small_chunk_bytes(const sm_t *map)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t n = __sm_small_nwords(map);
	size_t mixed = 0;
	uint64_t run_len = 0;
	const size_t sparse_base = SM_SIZEOF_OVERHEAD + SM_SIZEOF_OVERHEAD +
	    sizeof(__sm_bitvec_t);
	size_t sparse;
	size_t i;
	for (i = 0; i < n; i++) {
		if (w[i] != 0 && w[i] != ~(uint64_t)0) {
			mixed++;
		}
	}
	sparse = sparse_base + mixed * sizeof(__sm_bitvec_t);
	if (__sm_small_is_run_from_zero(map, &run_len) &&
	    run_len <= (uint64_t)SM_CHUNK_RLE_MAX_LENGTH) {
		const size_t rle = SM_SIZEOF_OVERHEAD + SM_SIZEOF_OVERHEAD +
		    sizeof(__sm_bitvec_t);
		return (rle < sparse ? rle : sparse);
	}
	return (sparse);
}

/* Byte footprint of a small map's own stored form. */
static size_t
__sm_small_bytes(const sm_t *map)
{
	return (SM_SIZEOF_OVERHEAD + __sm_small_nwords(map) * sizeof(uint64_t));
}

/*
 * Should a set whose maximum index is `maxbit` and whose single low
 * chunk would occupy `chunk_bytes` be stored in small-set mode?  Yes
 * when the index span fits the small cap AND the small form is no
 * larger than the chunk form.  (chunk_bytes == 0 means "not computed";
 * fall back to the span test alone, used when there are no bits yet.)
 */
static inline bool
__sm_small_is_better(uint64_t maxbit, size_t small_bytes, size_t chunk_bytes)
{
	if (maxbit >= SM_SMALL_MAX_BITS) {
		return (false);
	}
	return (chunk_bytes == 0 || small_bytes <= chunk_bytes);
}

/*
 * Emit the single contiguous run {0..run_len-1} of a small-mode map as
 * one descriptor-only RLE chunk (start 0), replacing the small body in
 * place within the existing capacity.  Returns true on success; false
 * (leaving the map unchanged) if the caller must fall back to the
 * bit-by-bit sparse promote.  Caller guarantees the bits are a run from
 * bit 0 and run_len <= SM_CHUNK_RLE_MAX_LENGTH.
 */
static bool
__sm_promote_run_as_rle(sm_t *map, uint64_t run_len)
{
	/* 8 (count) + 8 (start) + 8 (RLE descriptor). */
	const size_t need = SM_SIZEOF_OVERHEAD + SM_SIZEOF_OVERHEAD +
	    sizeof(__sm_bitvec_t);
	const size_t capacity = SM_CHUNK_MAX_CAPACITY;
	__sm_chunk_t chunk;
	if (need > __sm_cap(map)) {
		return (false);
	}
	/* Capacity is the enclosing 2048-bit chunk window; run_len <=
	 * SM_SMALL_MAX_BITS (1024) < SM_CHUNK_MAX_CAPACITY (2048). */
	__sm_set_chunk_count(map, 1);
	__sm_store_idx(&map->m_data[SM_SIZEOF_OVERHEAD], 0); /* start = 0 */
	__sm_chunk_init(&chunk,
	    &map->m_data[SM_SIZEOF_OVERHEAD + SM_SIZEOF_OVERHEAD]);
	chunk.m_data[0] = 0;
	__sm_chunk_set_rle(&chunk);
	__sm_chunk_rle_set_capacity(&chunk, capacity);
	__sm_chunk_rle_set_length(&chunk, (size_t)run_len);
	map->m_data_used = need;
	return (true);
}

/*
 * Convert a small-mode map to chunk mode in place, within the existing
 * buffer capacity.  Returns true on success; false (ENOSPC) if the
 * chunk form would not fit -- the caller (sm_add) then reports ENOSPC
 * and the sm_add_grow wrapper grows and retries.  The map is left
 * unchanged on failure.
 *
 * When the bits form a single run from bit 0 and the RLE form is the
 * cheapest chunk encoding, emit one descriptor-only RLE chunk directly
 * (matching the RLE-aware cost in __sm_small_chunk_bytes); otherwise
 * re-add every set bit into an empty chunk-mode map.
 */
static bool
__sm_promote(sm_t *map)
{
	/* Snapshot the bits; the buffer is reused for the chunk form. */
	const size_t n = __sm_small_nwords(map);
	uint64_t words[SM_SMALL_MAX_WORDS];
	uint64_t run_len = 0;
	size_t pi;

	__sm_assert(__sm_is_small(map));
	__sm_assert(n <= SM_SMALL_MAX_WORDS);
	memcpy(words, __sm_small_words(map), n * sizeof(uint64_t));

	/* RLE-cheapest single run from bit 0: emit one RLE chunk directly,
	 * matching the RLE-aware minimum in __sm_small_chunk_bytes.  Only
	 * when the RLE form is no larger than the sparse form (a
	 * word-aligned all-ones run is 24 bytes either way; a partial-tail
	 * run is 24 RLE vs 32+ sparse). */
	if (__sm_small_is_run_from_zero(map, &run_len) &&
	    run_len <= (uint64_t)SM_CHUNK_RLE_MAX_LENGTH) {
		/* Sparse cost of this run: one payload word only if the run
		 * ends mid-word (a MIXED tail); all whole words are ONES. */
		const size_t sparse = SM_SIZEOF_OVERHEAD + SM_SIZEOF_OVERHEAD +
		    sizeof(__sm_bitvec_t) +
		    ((run_len % 64) != 0 ? sizeof(__sm_bitvec_t) : 0);
		const size_t rle = SM_SIZEOF_OVERHEAD + SM_SIZEOF_OVERHEAD +
		    sizeof(__sm_bitvec_t);
		if (rle < sparse) {
			if (__sm_promote_run_as_rle(map, run_len)) {
				return (true);
			}
			/* Restore small header before the fallback path
			 * rebuilds from `words`. */
			__sm_small_set_header(map, n);
			map->m_data_used =
			    SM_SIZEOF_OVERHEAD + n * sizeof(uint64_t);
		}
	}

	/* Reset to an empty chunk-mode map and re-add every set bit.  Each
	 * add stays within [0, SM_SMALL_MAX_BITS) == one chunk, so the peak
	 * footprint is one chunk; if that exceeds capacity, add returns
	 * ENOSPC and we restore the small header. */
	map->m_data_used = SM_SIZEOF_OVERHEAD;
	__sm_set_chunk_count(map, 0);
	for (pi = 0; pi < n; pi++) {
		uint64_t bits = words[pi];
		while (bits != 0) {
			const int b = SM_CTZ64(bits);
			const uint64_t idx = (uint64_t)pi * 64 + (uint64_t)b;
			bits &= bits - 1;
			if (__sm_map_set(map, idx, true, NULL) == SM_IDX_MAX) {
				/* Out of space: restore the small form. */
				map->m_data_used =
				    SM_SIZEOF_OVERHEAD + n * sizeof(uint64_t);
				__sm_small_set_header(map, n);
				memcpy(__sm_small_words(map), words,
				    n * sizeof(uint64_t));
				return (false);
			}
		}
	}
	return (true);
}

/*
 * If a chunk-mode map now holds only indices below SM_SMALL_MAX_BITS and
 * the small form would be no larger, convert it to small mode in place.
 * Always fits (small form is smaller than the chunk form it replaces).
 * A no-op for maps that should stay in chunk mode.
 */
static void
__sm_try_demote(sm_t *map)
{
	size_t count;
	uint8_t *p;
	__sm_idx_t start;
	__sm_chunk_t chunk;
	__sm_bitvec_t w32[SM_FLAGS_PER_INDEX];
	int cap[SM_FLAGS_PER_INDEX];
	size_t hi_word = 0;
	bool any = false;
	int iw;
	uint64_t maxbit;
	size_t nwords;
	size_t small_bytes;
	uint64_t out[SM_SMALL_MAX_WORDS];
	size_t iw2;

	if (map == NULL || __sm_is_small(map) || map->m_data == NULL) {
		return;
	}
	if (map->m_data_used < SM_SIZEOF_OVERHEAD) {
		return;
	}
	count = __sm_get_chunk_count(map);
	if (count == 0) {
		/* Empty: leave as an empty chunk-mode map (size == overhead,
		 * same as small with zero words). */
		return;
	}
	if (count > 1) {
		return; /* spans >1 chunk => max index >= 2048 > threshold */
	}
	/* Single chunk: it must start at 0 for the small form (from bit 0)
	 * to represent it, and every index must be < SM_SMALL_MAX_BITS. */
	p = __sm_get_chunk_data(map, 0);
	start = __sm_load_idx((const uint8_t *)p);
	if (start != 0) {
		return;
	}
	__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
	/* An RLE chunk cannot be word-expanded by __sm_expand_sparse_chunk;
	 * decode it as the run {0..length-1} it encodes.  A demote target
	 * only exists when the whole set is below the small cap, so an RLE
	 * chunk here holds a run shorter than one chunk. */
	if (__sm_chunk_is_rle(&chunk)) {
		const size_t length = __sm_chunk_rle_get_length(&chunk);
		size_t bit;
		if (length == 0 || length > SM_SMALL_MAX_BITS) {
			return;
		}
		maxbit = (uint64_t)length - 1;
		nwords = (size_t)(maxbit / 64) + 1;
		small_bytes = SM_SIZEOF_OVERHEAD +
		    nwords * sizeof(uint64_t);
		if (small_bytes > map->m_data_used) {
			return; /* chunk (RLE) form is smaller; keep it */
		}
		memset(out, 0, sizeof(out));
		for (bit = 0; bit < length; bit++) {
			out[bit / 64] |= (uint64_t)1 << (bit % 64);
		}
		__sm_small_set_header(map, nwords);
		memcpy(__sm_small_words(map), out,
		    nwords * sizeof(uint64_t));
		map->m_data_used = small_bytes;
		return;
	}
	__sm_expand_sparse_chunk(&chunk, w32, cap);
	/* Highest set bit within the chunk. */
	for (iw = 0; iw < (int)SM_FLAGS_PER_INDEX; iw++) {
		if (cap[iw] && w32[iw] != 0) {
			hi_word = (size_t)iw;
			any = true;
		}
	}
	if (!any) {
		/* Chunk with no set bits: collapse to empty chunk-mode. */
		map->m_data_used = SM_SIZEOF_OVERHEAD;
		__sm_set_chunk_count(map, 0);
		return;
	}
	maxbit = (uint64_t)hi_word * 64 +
	    (63 - (uint64_t)SM_CLZ64(w32[hi_word]));
	if (maxbit >= SM_SMALL_MAX_BITS) {
		return;
	}
	nwords = (size_t)(maxbit / 64) + 1;
	small_bytes = SM_SIZEOF_OVERHEAD +
	    nwords * sizeof(uint64_t);
	if (small_bytes > map->m_data_used) {
		return; /* chunk form is already smaller; keep it */
	}
	/* Build the small form from the expanded words.  small_bytes <=
	 * m_data_used <= capacity, so it always fits. */
	memset(out, 0, sizeof(out));
	for (iw2 = 0; iw2 < nwords; iw2++) {
		out[iw2] = w32[iw2];
	}
	__sm_small_set_header(map, nwords);
	memcpy(__sm_small_words(map), out, nwords * sizeof(uint64_t));
	map->m_data_used = small_bytes;
}

/*
 * Materialize a small-mode map into a fresh chunk-mode map so the
 * chunk-walking read/algebra paths get a uniform view without mutating
 * the const input.  Returns NULL on allocation failure.
 */
static sm_t *
__sm_materialize(const sm_t *small)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(small);
	const size_t n = __sm_small_nwords(small);
	sm_t *m = sm_create(256);
	size_t i;
	if (m == NULL) {
		return (NULL);
	}
	for (i = 0; i < n; i++) {
		uint64_t bits = w[i];
		while (bits != 0) {
			const int b = SM_CTZ64(bits);
			const uint64_t idx = (uint64_t)i * 64 + (uint64_t)b;
			bits &= bits - 1;
			if (sm_add_grow(&m, idx) == SM_IDX_MAX) {
				sm_free(m);
				return (NULL);
			}
		}
	}
	/* sm_add keeps a near-zero set in small mode; force chunk mode so
	 * the caller (the chunk-walking read/algebra paths) gets a real
	 * chunk stream and __sm_chunk_view does not recurse forever. */
	if (__sm_is_small(m) && !__sm_small_is_empty(m)) {
		if (!__sm_promote(m)) {
			/* Promote needs the chunk form to fit; grow and retry. */
			sm_t *g = sm_set_data_size(m, NULL,
			    sm_get_capacity(m) * 2 + 4096);
			if (g == NULL) {
				sm_free(m);
				return (NULL);
			}
			m = g;
			if (!__sm_promote(m)) {
				sm_free(m);
				return (NULL);
			}
		}
	}
	return (m);
}

/*
 * Return a chunk-mode view of `map` for the raw-chunk-walking read and
 * set-algebra paths.  If the map is already chunk mode (or NULL) it is
 * returned as-is and *owned is false.  If it is small, a materialized
 * chunk-mode copy is returned and *owned is set true; the caller must
 * sm_free() it.  On materialization failure returns NULL with *owned
 * false (callers treat NULL as an empty operand / allocation failure).
 */
static const sm_t *
__sm_chunk_view(const sm_t *map, bool *owned)
{
	sm_t *m;
	*owned = false;
	if (map == NULL || !__sm_is_small(map)) {
		return (map);
	}
	m = __sm_materialize(map);
	if (m == NULL) {
		return (NULL);
	}
	*owned = true;
	return (m);
}

/**
 * @brief Calculates the remaining capacity of the sparsemap.
 *
 * This function returns the percentage of unused capacity in the sparse map.
 * If the used capacity is equal to or exceeds the total capacity, it returns 0.
 * If the total capacity is 0, it returns 100. Otherwise, it returns the
 * percentage of capacity remaining.
 *
 * @param[in] map The sparsemap for which the remaining capacity is calculated.
 * @return The percentage of remaining capacity in the sparsemap.
 */
double
sm_capacity_remaining(const sm_t *map)
{
	size_t cap;
	if (map == NULL)
		return (0.0);
	cap = __sm_cap(map);
	if (map->m_data_used >= cap) {
		return (0);
	}
	if (cap == 0) {
		return (100.0);
	}
	return ((1.0 - ((double)map->m_data_used / (double)cap)) * 100.0);
}

/**
 * @brief Retrieves the capacity of the sparse map.
 *
 * This function returns the total capacity of the given sparse map, which is
 * the size of the underlying data structure.
 *
 * @param[in] map Pointer to the sparse map.
 * @return The capacity of the sparse map.
 */
size_t
sm_get_capacity(const sm_t *map)
{
	if (map == NULL)
		return (0);
	return (__sm_cap(map));
}

/* -------------------------------------------------------------------
 * Single-bit operations: test, set, and clear
 * ------------------------------------------------------------------- */

/**
 * @brief Checks if a specific bit is set in the sparse map.
 *
 * This function determines whether the bit at the given index is set in the
 * sparse map. It performs various checks and traverses to the appropriate
 * chunk to verify the bit's state.
 *
 * @param[in] map The sparse map to check.
 * @param[in] idx The index of the bit to check.
 * @return True if the bit is set, false otherwise.
 */
SM_HOT bool
sm_contains(const sm_t *map, uint64_t idx, sm_cursor_t *cur)
{
	ssize_t offset;
	uint8_t *p;
	__sm_idx_t start;
	__sm_chunk_t chunk;
	/* Defensive: NULL or empty maps contain nothing.  Accepting NULL is
	 * cheap insurance for consumers that pass the result of
	 * sm_intersection / sm_difference / sm_xor unchecked, which
	 * legitimately return NULL when the result is empty. */
	if (map == NULL || idx == SM_IDX_MAX) {
		return (false);
	}
	if (__sm_is_small(map)) {
		return (__sm_small_contains(map, idx));
	}
	__sm_assert(sm_get_size((sm_t *)map) >= SM_SIZEOF_OVERHEAD);

	/* Get the __sm_chunk_t which manages this index */
	offset = __sm_get_chunk_offset(map, idx, cur);

	/* No __sm_chunk_t's available -> the bit is not set */
	if (offset == -1) {
		return (false);
	}

	/* Otherwise load the __sm_chunk_t */
	p = __sm_get_chunk_data(map, (size_t)offset);
	start = __sm_load_idx((const uint8_t *)p);
	__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);

	/*
	 * Determine if the bit is out of bounds of the __sm_chunk_t; if yes then
	 * the bit is not set.
	 */
	if (idx < start ||
	    (__sm_idx_t)idx - start >= __sm_chunk_get_capacity(&chunk)) {
		return (false);
	}

	/* Otherwise ask the __sm_chunk_t whether the bit is set. */
	return (__sm_chunk_is_set(&chunk, idx - start));
}

/**
 * @brief Unsets a bit at a specified index in the given sparse map.
 *
 * This function clears the bit at the given index in the sparse map. It handles
 * different scenarios, including chunks that do not exist for the specified index,
 * run-length encoded (RLE) chunks, and sparse chunks.
 *
 * The function also optionally performs chunk coalescing if the `coalesce` flag is set.
 *
 * @param[in,out] map The sparse map in which the bit needs to be unset.
 * @param[in] idx The index of the bit to be unset.
 * @param[in] coalesce A flag indicating whether to perform chunk coalescing.
 * @return The index of the bit that was unset.
 */
/*
 * Sentinel stored in the size_t byte-offset variable `offset` to gate chunk
 * coalescing off (the chunk was never located or its pointers are now stale).
 * It MUST be size_t-width: a uint64_t sentinel (SM_IDX_MAX == UINT64_MAX)
 * truncates to 0xFFFFFFFF on ILP32 targets, so the `!=` gate test (which
 * promotes offset back to 64 bits) never matches and coalescing runs on an
 * uninitialized chunk -- a 32-bit-only crash.
 */
#define SM_UNSET_NO_COALESCE ((size_t)-1)
static __sm_idx_t
__sm_map_unset(sm_t *map, uint64_t idx, const bool coalesce)
{
	const uint64_t ret_idx = idx;
	size_t offset;
	size_t chunk_offset;
	uint8_t *p = NULL;
	__sm_idx_t start = 0;
	__sm_chunk_t chunk;
	size_t capacity;
	size_t pos = 0;
	__sm_bitvec_t vec = ~(__sm_bitvec_t)0;

	__sm_chunk_init(&chunk, NULL);
	__sm_assert(sm_get_size(map) >= SM_SIZEOF_OVERHEAD);

	/* Clearing a bit could require an additional vector, let's ensure we have that
	 * space available in the buffer first, or ENOMEM now. */
	SM_ENOUGH_SPACE(SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t));

	/* Determine if there is a chunk that could contain this index. */
	offset = (size_t)__sm_get_chunk_offset(map, idx, NULL);
	chunk_offset = offset;

	if ((ssize_t)offset == -1) {
		/* There are no chunks in the map, there is nothing to clear, this is a
		 * no-op. */
		offset =
		    SM_UNSET_NO_COALESCE; /* gate coalesce off; chunk is uninitialized */
		goto done;
	}

	/*
	 * Try to locate a chunk for this idx.  We could find that:
	 * - the first chunk's offset is greater than the index, or
	 * - the index is beyond the end of the last chunk, or
	 * - we found a chunk that can contain this index.
	 */
	p = __sm_get_chunk_data(map, offset);
	start = __sm_load_idx((const uint8_t *)p);
	__sm_assert(start == __sm_get_chunk_aligned_offset(start));

	if (idx < start) {
		/* Our search resulted in the first chunk that starts after the index but
		 * that means there is no chunk that contains this index, so again this is
		 * a no-op. */
		offset =
		    SM_UNSET_NO_COALESCE; /* gate coalesce off; chunk is uninitialized */
		goto done;
	}

	__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
	capacity = __sm_chunk_get_capacity(&chunk);

	if (idx - start >= capacity) {
		/*
		 * Our search resulted in a chunk however it's capacity doesn't encompass
		 * this index, so again a no-op.
		 */
		offset = SM_UNSET_NO_COALESCE; /* gate coalesce off; chunk untouched */
		goto done;
	}

	if (__sm_chunk_is_rle(&chunk)) {
		/*
		 * Our search resulted in a chunk that is run-length encoded (RLE).  There
		 * are three possibilities at this point: 1) the index is at the end of the
		 * run, so we just shorten then length; 2) the index is between start and
		 * end [start, end) so we have to split this chunk up; 3) the index is
		 * beyond the length but within the capacity, then clearing it is a no-op.
		 * If the chunk length shrinks to the max capacity of sparse encoding we
		 * have to transition its encoding.
		 */

		/* Is the 0-based index beyond the run length? */
		const size_t length = __sm_chunk_rle_get_length(&chunk);
		__sm_chunk_sep_t sep;
		if (idx - start >= length) {
			goto done;
		}

		/* Is the 0-based index referencing the last bit in the run? */
		if (idx - start + 1 == length) {
			/* Removing the sole bit of a length-1 run empties the
			 * chunk.  Setting the RLE length to 0 would leave a
			 * length-0 RLE descriptor behind, which every RLE reader
			 * (rank/select/scan) decodes as a FULL-CAPACITY run
			 * (2048 bits) -- so sm_remove of the last bit would report
			 * a cardinality of 2048 instead of 0.  Length-1 runs are
			 * produced legitimately (a shrinking run passes through
			 * length 1) as well as by crafted wire input, so remove
			 * the chunk outright, matching the sparse SM_NEEDS_TO_SHRINK
			 * arm below.  An RLE chunk is exactly overhead + one
			 * descriptor word. */
			if (length == 1) {
				__sm_remove_data(map, offset,
				    SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t));
				__sm_set_chunk_count(map,
				    __sm_get_chunk_count(map) - 1);
				offset = SM_UNSET_NO_COALESCE; /* chunk gone */
				goto done;
			}
			/* Should the run-length chunk transition into a sparse chunk? */
			if (length - 1 == SM_CHUNK_MAX_CAPACITY) {
				chunk.m_data[0] = ~(__sm_bitvec_t)0;
			} else {
				__sm_chunk_rle_set_length(&chunk, length - 1);
			}
			goto done;
		}

		/*
		 * Now that we've addressed (1) and (3) we have to work on (2) where the
		 * index is within the body of this RLE chunk. Chunks must have an aligned
		 * starting offset, so let's first find what we'll call the "pivot" chunk
		 * wherein we'll find the index we need to clear. That chunk will be sparse.
		 */
		memset(&sep, 0, sizeof(sep));
		sep.target.p = p;
		sep.target.offset = offset;
		sep.target.chunk = &chunk;
		sep.target.start = start;
		sep.target.length = length;
		sep.target.capacity = capacity;
		if (__sm_separate_rle_chunk(map, &sep, idx, 0) != 0) {
			/* Out of space (or invalid): the map was left
			 * unmodified.  Propagate ENOSPC so sm_add_grow /
			 * sm_remove callers can grow and retry. */
			return (SM_IDX_MAX);
		}
		/* Skip coalescing after RLE separation - the pointers are now invalid */
		offset = SM_UNSET_NO_COALESCE;
		goto done;
	}

	switch (__sm_chunk_clr_bit(&chunk, idx - start, &pos)) {
	case SM_OK:
		break;
	case SM_NEEDS_TO_GROW:
		SM_ENOUGH_SPACE(sizeof(__sm_bitvec_t));
		offset += SM_SIZEOF_OVERHEAD + pos * sizeof(__sm_bitvec_t);
		__sm_insert_data(map, offset, (uint8_t *)&vec,
		    sizeof(__sm_bitvec_t));
		__sm_chunk_clr_bit(&chunk, idx - start, &pos);
		break;
	case SM_NEEDS_TO_SHRINK:
		/* The vector is empty, perhaps the entire chunk is empty? */
		if (__sm_chunk_is_empty(&chunk)) {
			__sm_remove_data(map, offset,
			    SM_SIZEOF_OVERHEAD + (sizeof(__sm_bitvec_t) * 2));
			__sm_set_chunk_count(map,
			    __sm_get_chunk_count(map) - 1);
			/* `chunk` and `start` still describe the removed
			 * chunk while its bytes now hold the next chunk, so
			 * coalescing would merge a run that is not there.  An
			 * emptied window cannot join its neighbours anyway. */
			offset = SM_UNSET_NO_COALESCE;
		} else {
			offset +=
			    SM_SIZEOF_OVERHEAD + pos * sizeof(__sm_bitvec_t);
			__sm_remove_data(map, offset, sizeof(__sm_bitvec_t));
		}
		break;
	default:
		__sm_assert(!"shouldn't be here");
#ifdef DEBUG
		abort();
#endif
		break;
	}

done:;
	if (coalesce && offset != SM_UNSET_NO_COALESCE) {
		__sm_coalesce_chunk(map, &chunk, chunk_offset, start, p, idx,
		    false, SIZE_MAX);
	}
	return (ret_idx);
}

/**
 * @brief Unsets the value at a specific index in the sparse map.
 *
 * This function calls the internal __sm_map_unset function with the coalesce parameter
 * set to true, which removes an entry at the specified index and attempts to merge adjacent
 * segments to maintain the map's sparsity.
 *
 * @param[in] map The sparse map in which the value will be unset.
 * @param[in] idx The index at which the value will be unset.
 * @return The index that was unset.
 */
SM_HOT uint64_t
sm_remove(sm_t *map, const uint64_t idx)
{
	if (map == NULL) {
		errno = EINVAL;
		return (SM_IDX_MAX);
	}
	/* SM_IDX_MAX is never a member: nothing to clear, but the return
	 * value is the failure sentinel, so say why. */
	if (idx == SM_IDX_MAX) {
		errno = EINVAL;
		return (SM_IDX_MAX);
	}
	__sm_card_invalidate(map);
	if (__sm_is_small(map)) {
		const size_t w = (size_t)(idx / 64);
		if (w < __sm_small_nwords(map)) {
			size_t n;
			__sm_bitvec_unaligned_t *words;
			__sm_small_words(map)[w] &=
			    ~((uint64_t)1 << (idx % 64));
			/* Shrink the trailing all-zero words so the footprint
			 * tracks the new maximum index. */
			n = __sm_small_nwords(map);
			words = __sm_small_words(map);
			while (n > 0 && words[n - 1] == 0) {
				n--;
			}
			__sm_small_set_header(map, n);
			map->m_data_used = SM_SIZEOF_OVERHEAD +
			    n * sizeof(uint64_t);
		}
		return (idx);
	}
	{
		const uint64_t rc = __sm_map_unset(map, idx, true);
		if (rc != SM_IDX_MAX) {
			__sm_try_demote(map);
		}
		return (rc);
	}
}

/**
 * @brief Sets a bit in a chunk within the sparse map and manages chunk resizing.
 *
 * This function sets a bit in the chunk of a sparse map corresponding to the
 * given index. It handles the initialization, setting the bit, and necessary
 * memory adjustments for growing or shrinking chunks, including allocation and
 * deallocation of bit vectors.
 *
 * @param[in,out] map The sparse map where the bit will be set.
 * @param[in] idx The index within the sparse map where the bit will be set.
 * @param[in] p A pointer to the chunk data within the sparse map.
 * @param[in] offset The offset within the sparse map's data where the chunk is located.
 * @param[in] v A bit vector, when non-NULL, indicates that a new chunk has been added.
 *
 * @return The index at which the bit was set.
 */
static __sm_idx_t
__sparsemap_add(sm_t *map, const uint64_t idx, uint8_t *p, size_t offset,
    const void *v)
{
	/*
	 * When v is non-NULL we've just added a new chunk, and we knew in advance that a
	 * new chunk would result in an SM_PAYLOAD_MIXED which in turn requires space to
	 * store the bit pattern, so given that we allocated the space ahead of time we
	 * don't need to allocate it now.
	 */
	size_t pos = v ? (size_t)-1 : 0;
	__sm_chunk_t chunk;
	const __sm_idx_t start = __sm_load_idx((const uint8_t *)p);

	__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
	__sm_assert(__sm_chunk_is_rle(&chunk) == false);

	switch (__sm_chunk_set_bit(&chunk, idx - start, &pos)) {
	case SM_OK:
		break;
	case SM_NEEDS_TO_GROW:
		if (!v) {
			__sm_bitvec_t vec = 0;
			SM_ENOUGH_SPACE(sizeof(__sm_bitvec_t));
			offset +=
			    SM_SIZEOF_OVERHEAD + pos * sizeof(__sm_bitvec_t);
			__sm_insert_data(map, offset, (uint8_t *)&vec,
			    sizeof(__sm_bitvec_t));
			pos = (size_t)-1;
		}
		__sm_chunk_set_bit(&chunk, idx - start, &pos);
		break;
	case SM_NEEDS_TO_SHRINK:
		/* The vector is empty, perhaps the entire chunk is empty? */
		if (__sm_chunk_is_empty(&chunk)) {
			__sm_remove_data(map, offset,
			    SM_SIZEOF_OVERHEAD + (sizeof(__sm_bitvec_t) * 2));
			__sm_set_chunk_count(map,
			    __sm_get_chunk_count(map) - 1);
		} else {
			offset +=
			    SM_SIZEOF_OVERHEAD + pos * sizeof(__sm_bitvec_t);
			__sm_remove_data(map, offset, sizeof(__sm_bitvec_t));
		}
		break;
	default:
		__sm_assert(!"shouldn't be here");
#ifdef DEBUG
		abort();
#endif
		break;
	}

	return (idx);
}

/**
 * @brief Sets a bit in the sparse bit map.
 *
 * This function sets a bit at the given index in the provided sparse bit map.
 * It performs various internal checks and operations to ensure the data integrity of the map,
 * including initializing, inserting new chunks, and transitioning chunk states when necessary.
 *
 * @param[in,out] map The sparse bit map to be modified.
 * @param[in] idx The index of the bit to set.
 * @param[in] coalesce A flag indicating whether to attempt chunk coalescing.
 * @return Returns the adjusted index within the sparse bit map or the given index.
 */
static __sm_idx_t
__sm_map_set(sm_t *map, uint64_t idx, const bool coalesce, sm_cursor_t *cur)
{
	__sm_chunk_t chunk;
	uint64_t ret_idx = idx;
	__sm_idx_t start;
	uint8_t *p;
	size_t offset;
	size_t left_hint;
	size_t capacity;
	__sm_assert(sm_get_size(map) >= SM_SIZEOF_OVERHEAD);

	/*
	 * Setting a bit could require an additional vector, let's ensure we have that
	 * space available in the buffer first, or ENOMEM now.
	 */
	SM_ENOUGH_SPACE(SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t));

	/* Determine if there is a chunk that could contain this index. */
	offset = (size_t)__sm_get_chunk_offset(map, idx, cur);

	/* Free left-neighbor hint for the coalescing path: the forward walk
	 * above already passed over the chunk immediately before the located
	 * chunk and recorded its byte offset.  It stays valid ONLY while the
	 * located chunk keeps its position; every path below that inserts,
	 * separates, or shifts chunk layout at/before `offset` resets it to
	 * SIZE_MAX so a stale hint is never produced.  A SIZE_MAX hint just
	 * makes __sm_coalesce_chunk fall back to a head-walk.  A gap lookup
	 * leaves the cursor on the left neighbour instead of the returned
	 * chunk; its prev_offset is then not this chunk's neighbour. */
	left_hint = (cur != NULL && cur->offset == offset) ?
	    cur->prev_offset : SIZE_MAX;

	if ((ssize_t)offset == -1) {
		/*
		 * No chunks exist, the map is empty, so we must append a new chunk to the
		 * end of the buffer and initialize it so that it can contain this index.
		 */
		const uint8_t buf[SM_SIZEOF_OVERHEAD +
		    (sizeof(__sm_bitvec_t) * 2)] = { 0 };
		const __sm_bitvec_unaligned_t *v;
		/* Capacity was established by the SM_ENOUGH_SPACE() above; a
		 * failure here would mean that check and this size disagree,
		 * so propagate ENOSPC rather than corrupt the buffer. */
		if (SM_UNLIKELY(!__sm_append_data(map, &buf[0], sizeof(buf)))) {
			return (SM_IDX_MAX);
		}
		p = __sm_get_chunk_data(map, 0);
		__sm_store_idx((uint8_t *)p,
		    __sm_get_chunk_aligned_offset(idx));
		__sm_set_chunk_count(map, 1);

		v = (__sm_bitvec_unaligned_t *)((uintptr_t)p +
		        SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t));
		ret_idx = __sparsemap_add(map, idx, p, 0, v);

		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		start = __sm_load_idx((const uint8_t *)p);
		offset = 0;
		left_hint = SIZE_MAX; /* fresh append; no left neighbor */
		goto done;
	}

	/*
	 * Try to locate a chunk for this idx.  We could find that:
	 *  - the first chunk's offset is greater than the index, or
	 *  - the index is beyond the end of the last chunk, or
	 *  - we found a chunk that can contain this index.
	 */
	p = __sm_get_chunk_data(map, offset);
	start = __sm_load_idx((const uint8_t *)p);
	__sm_assert(start == __sm_get_chunk_aligned_offset(start));

	if (idx < start) {
		/*
		 * Our search resulted in the first chunk, but it starts after the index,
		 * so that means there is no chunk that can contain this index.  We need
		 * to insert a new chunk before this one and initialize it so that it can
		 * contain this index.
		 */
		const uint8_t buf[SM_SIZEOF_OVERHEAD +
		    (sizeof(__sm_bitvec_t) * 2)] = { 0 };
		const __sm_bitvec_unaligned_t *v;
		SM_ENOUGH_SPACE(sizeof(buf));
		__sm_insert_data(map, offset, &buf[0], sizeof(buf));
		__sm_set_chunk_count(map, __sm_get_chunk_count(map) + 1);

		/* NOTE: insert moves the memory over meaning `p` is now the new chunk */
		__sm_store_idx((uint8_t *)p,
		    __sm_get_chunk_aligned_offset(idx));
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);

		v = (__sm_bitvec_unaligned_t *)((uintptr_t)p +
		        SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t));
		ret_idx = __sparsemap_add(map, idx, p, offset, v);
		left_hint = SIZE_MAX; /* inserted a chunk before this one */
		goto done;
	}

	__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
	capacity = __sm_chunk_get_capacity(&chunk);

	if (!__sm_chunk_is_rle(&chunk) &&
	    capacity < SM_CHUNK_MAX_CAPACITY &&
	    idx - start < SM_CHUNK_MAX_CAPACITY) {
		/*
		 * Special case, we have a sparse chunk with one or more flags set to
		 * SM_PAYLOAD_NONE which reduces the carrying capacity of the chunk. In
		 * this case we should remove those flags and try again.
		 *
		 * The `!__sm_chunk_is_rle` guard is essential: an RLE chunk
		 * legitimately reports a capacity below SM_CHUNK_MAX_CAPACITY
		 * (sm_offset emits RLE chunks whose window-aligned capacity is
		 * one window or less), and __sm_chunk_increase_capacity is a
		 * sparse-only routine that would scribble over the RLE
		 * descriptor -- corrupting the chunk, failing sm_validate, and
		 * later overreading in sm_split/sm_maximum.  RLE chunks belong
		 * to the RLE-set / separate path below, which handles a bit
		 * inside, at, or past the run correctly.
		 */
		__sm_assert(__sm_chunk_is_rle(&chunk) == false);
		__sm_chunk_increase_capacity(&chunk, SM_CHUNK_MAX_CAPACITY);
		capacity = __sm_chunk_get_capacity(&chunk);
	}

	if (chunk.m_data[0] == ~(__sm_bitvec_t)0 &&
	    idx - start == SM_CHUNK_MAX_CAPACITY) {
		/*
		 * Our search resulted in a chunk that is full of ones and this index is the
		 * next one after the capacity, we have a run of ones longer than the
		 * capacity of the sparse encoding, let's transition this chunk to
		 * run-length encoding (RLE).
		 *
		 * NOTE: Keep in mind that idx is 0-based, so idx=2048 is the 2049th bit.
		 * When a chunk is at maximum capacity it is storing indexes [0, 2048).
		 *
		 * ALSO: Keep in mind the RLE "length" is the current length of 1s in the
		 * run, so in this case we transition from 2048 to a length of 2049.
		 * in this run.
		 */

		const size_t rle_length = SM_CHUNK_MAX_CAPACITY + 1;
		__sm_chunk_set_rle(&chunk);
		__sm_chunk_rle_set_capacity(&chunk,
		    __sm_chunk_rle_capacity_limit(map, start, rle_length,
		        offset));
		__sm_chunk_rle_set_length(&chunk, rle_length);
		goto done;
	}

	/* is this an RLE chunk */
	if (__sm_chunk_is_rle(&chunk)) {
		const size_t length = __sm_chunk_rle_get_length(&chunk);

		/* Is the index within its range, at the end, or just past the end? */
		if (idx >= start && idx - start <= capacity) {
			/*
			 * This RLE contains the bits in [start, start + length] so the index of
			 * the last bit in this RLE chunk is `start + length - 1` which is why
			 * we test index (0-based) against current length (1-based) below.
			 */
			if (idx - start < length) {
				/* Bit is already set within the run, no-op. */
				goto done;
			}
			if (idx - start == length) {
				/* Extend the run by one.  If length == capacity,
				 * grow capacity first; a run already at the
				 * largest RLE capacity cannot grow, and idx starts
				 * a new chunk below.  Through 5.8.5 the capacity
				 * grew to 2^31 - 1 and the next extension wrote
				 * 2^31 into the 31-bit length field as 0. */
				const size_t grown = length < capacity ?
				    capacity :
				    __sm_chunk_rle_capacity_limit(map, start,
				        length + 1, offset);
				if (grown > length) {
					__sm_chunk_rle_set_capacity(&chunk,
					    grown);
					__sm_chunk_rle_set_length(&chunk,
					    length + 1);
					goto done;
				}
			}
		}

		/*
		 * We've been asked to set a bit that is within this RLE chunk's capacity
		 * but not within its run.  That means this chunk's capacity must shrink,
		 * and we need a new sparse chunk to hold this value.
		 *
		 * If the bit is beyond the capacity, fall through to the generic
		 * "insert new chunk" path below.
		 */
		if (idx >= start && idx - start < capacity) {
			__sm_chunk_sep_t sep;
			memset(&sep, 0, sizeof(sep));
			sep.target.p = p;
			sep.target.offset = offset;
			sep.target.chunk = &chunk;
			sep.target.start = start;
			sep.target.length = length;
			sep.target.capacity = capacity;
			if (__sm_separate_rle_chunk(map, &sep, idx, 1) != 0) {
				/* Out of space (or invalid): the map was left
				 * unmodified.  Propagate ENOSPC so sm_add_grow
				 * can grow and retry. */
				return (SM_IDX_MAX);
			}
			left_hint = SIZE_MAX; /* separate shifted layout */
			goto done;
		}
	}

	if (idx - start >= capacity) {
		/*
		 * Our search resulted in a chunk however it's capacity doesn't encompass
		 * this index, so we need to insert a new chunk after this one and
		 * initialize it so that it can contain this index.
		 */
		const uint8_t buf[SM_SIZEOF_OVERHEAD +
		    (sizeof(__sm_bitvec_t) * 2)] = { 0 };
		const size_t size = __sm_chunk_get_size(&chunk);
		const __sm_bitvec_unaligned_t *v;
		SM_ENOUGH_SPACE(sizeof(buf));
		offset += SM_SIZEOF_OVERHEAD + size;
		p += SM_SIZEOF_OVERHEAD + size;
		__sm_insert_data(map, offset, &buf[0], sizeof(buf));

		start = __sm_get_chunk_aligned_offset(idx);
		__sm_store_idx((uint8_t *)p, start);
		__sm_assert(start == __sm_get_chunk_aligned_offset(start));
		__sm_set_chunk_count(map, __sm_get_chunk_count(map) + 1);

		v = (__sm_bitvec_unaligned_t *)((uintptr_t)p +
		        SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t));
		ret_idx = __sparsemap_add(map, idx, p, offset, v);
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		left_hint = SIZE_MAX; /* inserted a new chunk after this one;
		                       * hint pointed at the old chunk's
		                       * predecessor, wrong for the new offset */
		goto done;
	}

	ret_idx = __sparsemap_add(map, idx, p, offset, NULL);
	if (ret_idx != idx) {
		goto done;
	}

done:;
	if (coalesce) {
		__sm_coalesce_chunk(map, &chunk, offset, start, p, idx, true,
		    left_hint);
	}
	/*
	 * Re-seat the caller's cursor at the chunk we just touched so an
	 * ascending bulk insert (sm_add_many / sm_add_many_grow) resumes
	 * the next __sm_get_chunk_offset walk here instead of from the
	 * head -- the difference between O(N) and O(N^2) when a hot
	 * trigram accumulates tens of thousands of TIDs.  We record the
	 * byte offset and the chunk's start index; __sm_get_chunk_offset
	 * self-validates this (re-walking from the head if a later
	 * mutation shifted the chunk), so a stale seat is merely slow,
	 * never wrong.  Coalescing may have moved the chunk, so seat
	 * AFTER it and let the next call's validation sort out any drift.
	 */
	if (cur != NULL) {
		cur->offset = offset;
		cur->start_idx = start;
	}
	return (ret_idx);
}

/*
 * Small-mode bit set.  Grows the word array within the existing buffer
 * capacity; returns SM_IDX_MAX (errno=ENOSPC) if the buffer is too
 * small, so sm_add_grow can grow and retry.  The map stays in small
 * mode.  Caller guarantees idx < SM_SMALL_MAX_BITS.
 */
static uint64_t
__sm_small_add(sm_t *map, uint64_t idx)
{
	const size_t w = (size_t)(idx / 64);
	size_t n = __sm_small_nwords(map);
	if (w >= n) {
		const size_t need = SM_SIZEOF_OVERHEAD +
		    (w + 1) * sizeof(uint64_t);
		__sm_bitvec_unaligned_t *words;
		size_t i;
		if (need > __sm_cap(map)) {
			errno = ENOSPC;
			return (SM_IDX_MAX);
		}
		/* Zero the newly-exposed words. */
		words = __sm_small_words(map);
		for (i = n; i <= w; i++) {
			words[i] = 0;
		}
		n = w + 1;
		__sm_small_set_header(map, n);
		map->m_data_used = need;
	}
	__sm_small_words(map)[w] |= (uint64_t)1 << (idx % 64);
	return (idx);
}

/*
 * Unified add path handling both small and chunk mode.
 *
 *  - A small-mode map (or an empty chunk-mode map) whose new max index
 *    stays below SM_SMALL_MAX_BITS stays/goes small.  If, after the add,
 *    the equivalent single chunk would be strictly smaller, promote --
 *    that always fits, since the chunk form is the smaller one.
 *  - Otherwise (index out of small range, or already a multi-chunk map)
 *    promote any small map to chunk form and use the chunk setter, then
 *    try to demote the result back to small.
 *
 * The cursor accelerates the chunk-mode ascending path only; on any
 * mode transition it is reset (layout changed) so a stale seat is never
 * used.
 */
static uint64_t
__sm_add_dispatch(sm_t *map, uint64_t idx, sm_cursor_t *cur)
{
	const bool small = __sm_is_small(map);
	const bool empty_chunk = !small &&
	    (map->m_data_used < SM_SIZEOF_OVERHEAD ||
	        __sm_get_chunk_count(map) == 0);

	/* SM_IDX_MAX is the "not found" sentinel, not a member. */
	if (idx == SM_IDX_MAX) {
		errno = EINVAL;
		return (SM_IDX_MAX);
	}
	__sm_card_invalidate(map);

	if ((small || empty_chunk) && idx < SM_SMALL_MAX_BITS) {
		const size_t used = map->m_data_used;
		uint64_t rc;
		uint64_t maxbit;
		if (empty_chunk) {
			/* Turn the empty chunk-mode buffer into an empty
			 * small-mode map (zero words). */
			if (SM_SIZEOF_OVERHEAD > __sm_cap(map)) {
				errno = ENOSPC;
				return (SM_IDX_MAX);
			}
			__sm_small_set_header(map, 0);
			map->m_data_used = SM_SIZEOF_OVERHEAD;
		}
		rc = __sm_small_add(map, idx);
		if (rc == SM_IDX_MAX) {
			/* A failed add leaves the map as it was, so put back
			 * the empty chunk-mode header written above. */
			if (empty_chunk) {
				__sm_set_chunk_count(map, 0);
				map->m_data_used = used;
			}
			return (SM_IDX_MAX); /* ENOSPC: caller may grow */
		}
		if (cur != NULL) {
			__sm_cursor_reset(cur);
		}
		/* Keep the smaller of the two forms.  Promote only when the
		 * chunk form is strictly smaller (it then always fits). */
		maxbit = __sm_small_maximum(map);
		if (!__sm_small_is_better(maxbit, __sm_small_bytes(map),
		        __sm_small_chunk_bytes(map))) {
			(void)__sm_promote(map);
		}
		return (idx);
	}

	/* Chunk-mode path (promote first if the map is still small).  The
	 * small body is at most 136 bytes; keep a copy so an
	 * insert that does not fit after the promote can put it back. */
	{
		uint8_t saved[SM_SIZEOF_OVERHEAD +
		    SM_SMALL_MAX_WORDS * sizeof(uint64_t)];
		const size_t used = map->m_data_used;
		uint64_t rc;
		if (small) {
			memcpy(saved, map->m_data, used);
			if (!__sm_promote(map)) {
				return (SM_IDX_MAX); /* ENOSPC: caller may grow */
			}
			if (cur != NULL) {
				__sm_cursor_reset(cur);
			}
		}
		rc = __sm_map_set(map, idx, true, cur);
		if (rc != SM_IDX_MAX) {
			__sm_try_demote(map);
			if (cur != NULL && __sm_is_small(map)) {
				__sm_cursor_reset(cur);
			}
		} else if (small) {
			memcpy(map->m_data, saved, used);
			map->m_data_used = used;
		}
		return (rc);
	}
}

/**
 * @brief Sets the specified index in the sparsemap.
 *
 * This function marks the given index in the sparsemap as set.
 * Internally, it calls the __sm_map_set function with coalesce set to true.
 *
 * @param[in] map The sparsemap to modify.
 * @param[in] idx The index to set in the sparsemap.
 * @return The index that was set in the sparsemap.
 */
SM_HOT uint64_t
sm_add(sm_t *map, const uint64_t idx)
{
	if (map == NULL) {
		errno = EINVAL;
		return (SM_IDX_MAX);
	}
	return (__sm_add_dispatch(map, idx, NULL));
}

/* Cursor-threading variant of sm_add for O(N) bulk construction.
 * Internal only; the cursor accelerates ascending inserts.  See
 * sm_add_many / sm_add_many_grow.
 *
 * Inserting a new chunk or coalescing existing ones changes the chunk
 * layout at or before the cached chunk, which would leave a recorded
 * cursor offset pointing at the wrong place (or past the end after a
 * coalesce removes trailing chunks).  Detect that by comparing the
 * chunk count before and after: on any change, reset the cursor so the
 * next lookup walks from the head.  Pure in-place updates (the common
 * case in an ascending run) leave the count unchanged and keep the
 * cursor hot, preserving the amortized O(N) build cost. */
static uint64_t
__sm_add_c(sm_t *map, uint64_t idx, sm_cursor_t *cur)
{
	/*
	 * __sm_map_set re-seats *cur at the touched chunk (see its done:
	 * label), so we no longer reset the cursor here on a chunk-count
	 * change -- that blanket reset defeated the ascending-append fast
	 * path (every new chunk forced the next lookup back to the head,
	 * making bulk insert O(N^2)).  __sm_get_chunk_offset self-validates
	 * the seat, so an occasionally-stale cursor is safe.
	 */
	return (__sm_add_dispatch(map, idx, cur));
}

uint64_t
sm_add_grow(sm_t **mapp, uint64_t idx)
{
	sm_t *m;
	uint64_t rc;
	size_t new_cap;
	sm_t *grown;
	if (mapp == NULL || *mapp == NULL)
		return (SM_IDX_MAX);
	m = *mapp;
	rc = sm_add(m, idx);
	if (rc != SM_IDX_MAX || errno != ENOSPC)
		return (rc);

	/* ENOSPC: grow geometrically with a 4 KiB floor. */
	new_cap = sm_get_capacity(m) * 2;
	if (new_cap < 4096)
		new_cap = 4096;
	grown = sm_set_data_size(m, NULL, new_cap);
	if (grown == NULL)
		return (SM_IDX_MAX);
	*mapp = grown;
	return (sm_add(grown, idx));
}

uint64_t
sm_add_grow_cursor(sm_t **mapp, uint64_t idx, sm_cursor_t *cur)
{
	sm_t *m;
	uint64_t rc;
	size_t new_cap;
	sm_t *grown;
	if (mapp == NULL || *mapp == NULL)
		return (SM_IDX_MAX);
	m = *mapp;
	rc = __sm_add_c(m, idx, cur);
	if (rc != SM_IDX_MAX || errno != ENOSPC)
		return (rc);

	/* ENOSPC: grow geometrically with a 4 KiB floor. */
	new_cap = sm_get_capacity(m) * 2;
	if (new_cap < 4096)
		new_cap = 4096;
	grown = sm_set_data_size(m, NULL, new_cap);
	if (grown == NULL)
		return (SM_IDX_MAX);
	*mapp = grown;
	/* The grow relocated the buffer; the cursor's byte offset is stale. */
	if (cur != NULL)
		__sm_cursor_reset(cur);
	return (__sm_add_c(grown, idx, cur));
}

/**
 * @brief Sets or unsets a value in the sparse map at the specified index.
 *
 * This function assigns a value to the sparse map at the given index.
 * It either sets or unsets (clears) the bit at the index based on
 * the provided boolean value.
 *
 * @param[in,out] map Pointer to the sparsemap structure.
 * @param[in] idx The index at which the value should be assigned.
 * @param[in] value Boolean value indicating whether to set (true) or unset (false) the bit.
 * @return The index at which the operation was performed.
 */
uint64_t
sm_assign(sm_t *map, const uint64_t idx, const bool value)
{
	if (map == NULL) {
		errno = EINVAL;
		return (SM_IDX_MAX);
	}
	__sm_check_invariants(map);
	return (value ? sm_add(map, idx) : sm_remove(map, idx));
}

/* -------------------------------------------------------------------
 * Aggregate queries: minimum, maximum, fill factor, cardinality
 * ------------------------------------------------------------------- */

/**
 * @brief Retrieves the starting offset in a sparse map.
 *
 * This function determines the starting offset of a sparse map by analyzing
 * the chunks within the map. It iterates over the chunk data to find the first
 * payload of interest, either `ones` or `mixed`, and returns the corresponding
 * offset. If the chunk is run-length encoded (RLE), it shortcuts to this calculation.
 *
 * @param[in] map Pointer to the sparse map to analyze.
 * @return The starting offset within the sparse map.
 */
uint64_t
sm_minimum(const sm_t *map)
{
	uint64_t offset = 0;
	size_t count;
	uint8_t *p;
	uint64_t relative_position;
	__sm_chunk_t chunk;
	size_t m;
	if (map == NULL)
		return (0);
	if (__sm_is_small(map))
		return (__sm_small_minimum(map));
	__sm_check_invariants(map);
	count = __sm_get_chunk_count(map);
	if (count == 0) {
		return (0);
	}
	p = __sm_get_chunk_data(map, 0);
	relative_position = __sm_load_idx((const uint8_t *)p);
	p += SM_SIZEOF_OVERHEAD;
	__sm_chunk_init(&chunk, p);
	if (__sm_chunk_is_rle(&chunk)) {
		offset = relative_position;
		goto done;
	}
	for (m = 0; m < sizeof(__sm_bitvec_t); m++) {
		const uint8_t fb = __sm_desc_flag_byte(*chunk.m_data, m);
		int n;
		for (n = 0; n < SM_FLAGS_PER_INDEX_BYTE; n++) {
			const size_t flags = SM_CHUNK_GET_FLAGS(fb, n);
			if (flags == SM_PAYLOAD_NONE) {
				/* A NONE slot carries no payload, but it still
				 * occupies its index slot: __sm_chunk_is_set
				 * locates a bit positionally as
				 * flags[idx / 64], so bit 64 lives in flag 1
				 * whether or not flag 0 is NONE.  Skipping
				 * without advancing made this report a
				 * position 64 bits too low per leading NONE
				 * slot, contradicting sm_contains and
				 * sm_next_member on the same map. */
				relative_position += SM_BITS_PER_VECTOR;
				continue;
			} else if (flags == SM_PAYLOAD_ZEROS) {
				relative_position += SM_BITS_PER_VECTOR;
			} else if (flags == SM_PAYLOAD_ONES) {
				offset = relative_position;
				goto done;
			} else if (flags == SM_PAYLOAD_MIXED) {
				const __sm_bitvec_t w = chunk.m_data[1 +
				    __sm_chunk_get_position(&chunk,
				        (m * SM_FLAGS_PER_INDEX_BYTE) +
				            (size_t)n)];
				if (w != 0) {
					offset = relative_position +
					    (uint64_t)SM_CTZ64(w);
					goto done;
				}
				relative_position += SM_BITS_PER_VECTOR;
			}
		}
	}
done:;
	return (offset);
}

/**
 * @brief Retrieves the ending offset of a sparse map.
 *
 * This function calculates the ending offset of a sparse map by examining
 * each chunk within the map. If the map is empty, the offset is zero. For
 * maps with chunks, it iterates over the chunks, evaluating their data and
 * calculating the final offset.
 *
 * @param[in] map Pointer to the sparse map structure.
 * @return The calculated ending offset of the map.
 */
uint64_t
sm_maximum(const sm_t *map)
{
	size_t count;
	uint8_t *p;
	__sm_idx_t start;
	__sm_chunk_t chunk;
	uint64_t offset = 0;
	uint64_t relative_position;
	size_t i;
	size_t m;
	if (map == NULL)
		return (0);
	if (__sm_is_small(map))
		return (__sm_small_maximum(map));
	__sm_check_invariants(map);
	count = __sm_get_chunk_count(map);

	/* the ending offset of a map containing zero chunks is zero */
	if (count == 0) {
		return (0);
	}

	/* the ending offset will be the last offset in the last chunk */
	p = __sm_get_chunk_data(map, 0);
	for (i = 0; i < count - 1; i++) {
		p += SM_SIZEOF_OVERHEAD;
		__sm_chunk_init(&chunk, p);
		p += __sm_chunk_get_size(&chunk);
	}

	/* examine the last chunk in the map */
	start = __sm_load_idx((const uint8_t *)p);
	p += SM_SIZEOF_OVERHEAD;
	__sm_chunk_init(&chunk, p);

	/* the ending offset of an RLE chunk is its starting offset + length */
	if (SM_IS_CHUNK_RLE(&chunk)) {
		return (start + __sm_chunk_rle_get_length(&chunk) - 1);
	}

	/* the last chunk is not RLE, let's examine it further */
	relative_position = start;
	for (m = 0; m < sizeof(__sm_bitvec_t); m++) {
		const uint8_t fb = __sm_desc_flag_byte(*chunk.m_data, m);
		int n;
		for (n = 0; n < SM_FLAGS_PER_INDEX_BYTE; n++) {
			const size_t flags = SM_CHUNK_GET_FLAGS(fb, n);
			switch (flags) {
			case SM_PAYLOAD_ZEROS:
				relative_position += SM_BITS_PER_VECTOR;
				break;
			case SM_PAYLOAD_ONES:
				offset =
				    relative_position + SM_BITS_PER_VECTOR - 1;
				relative_position += SM_BITS_PER_VECTOR;
				break;
			case SM_PAYLOAD_MIXED: {
				const __sm_bitvec_t w = chunk.m_data[1 +
				    __sm_chunk_get_position(&chunk,
				        (m * SM_FLAGS_PER_INDEX_BYTE) +
				            (size_t)n)];
				int idx = 0;
				int k;
				for (k = 0; k < SM_BITS_PER_VECTOR; k++) {
					if (w & (__sm_bitvec_t)1 << k) {
						idx = k;
					}
				}
				offset = relative_position + (uint64_t)idx;
				relative_position += SM_BITS_PER_VECTOR;
				break;
			}
			case SM_PAYLOAD_NONE:
				/* Occupies its index slot without carrying a
				 * payload; advance so positions stay in step
				 * with __sm_chunk_is_set's flags[idx / 64]
				 * addressing (see sm_minimum). */
				relative_position += SM_BITS_PER_VECTOR;
				continue;
			default:
				continue;
			}
		}
	}
	return (offset);
}

/**
 * @brief Calculates the fill factor of a sparse map.
 *
 * This function computes the fill factor of a sparse map by determining
 * the proportion of occupied elements relative to its total offset.
 * The fill factor is expressed as a percentage.
 *
 * @param[in] map A pointer to the sparse map.
 * @return The fill factor of the map as a percentage.
 */
double
sm_fill_factor(sm_t *map)
{
	size_t rank;
	uint64_t lo;
	uint64_t hi;
	uint64_t range;
	if (map == NULL)
		return (0.0);
	__sm_check_invariants(map);
	rank = sm_rank(map, 0, SM_IDX_MAX, true);
	if (rank == 0) {
		return (0.0);
	}
	lo = sm_minimum(map);
	hi = sm_maximum(map);
	/* range = hi - lo + 1 (the inclusive span containing all set bits). */
	range = hi - lo + 1;
	if (range == 0) {
		return (0.0);
	}
	return ((double)rank / (double)range);
}

/**
 * @brief Retrieves the serialized bitmap data from a sparse map.
 *
 * This function returns a pointer to the serialized data contained within
 * a given sparse map.
 *
 * @param[in] map Pointer to the sparse map from which to retrieve the data.
 * @return Pointer to the serialized bitmap data.
 */
void *
sm_get_data(const sm_t *map)
{
	if (map == NULL)
		return (NULL);
	return (map->m_data);
}

/**
 * @brief Retrieves the size of the sparse map.
 *
 * This function calculates the utilized size of the sparse map. If the stored
 * size does not match the calculated size, it updates the stored size.
 *
 * @param[in] map Pointer to the sparse map.
 * @return The size of the sparse map.
 */
size_t
sm_get_size(sm_t *map)
{
	if (map == NULL)
		return (0);
	/* No room for the chunk-count header (a 0..7-byte buffer): report
	 * the empty-map size, but never record it in m_data_used -- that
	 * would make later readers trust a header the buffer cannot hold. */
	if (SM_UNLIKELY(__sm_cap(map) < SM_SIZEOF_OVERHEAD))
		return (SM_SIZEOF_OVERHEAD);
	/* Small-set mode: the stored m_data_used is authoritative; the
	 * chunk-walking size recompute must not run on a small body. */
	if (__sm_is_small(map))
		return (map->m_data_used);
	if (map->m_data_used >= SM_SIZEOF_OVERHEAD) {
		const size_t size = __sm_get_size_impl(map);
		if (size != map->m_data_used) {
			map->m_data_used = size;
		}
		__sm_when_diag({
			__sm_assert(
			    map->m_data_used == __sm_get_size_impl(map));
		});
		return (map->m_data_used);
	}
	/* Fewer used bytes than the header (a fresh sm_wrap): every reader
	 * takes the uninitialized header slot as the empty map (see
	 * __sm_get_chunk_count).  Report the empty map's size, and do not
	 * walk the slot and store a size derived from it, which would make
	 * the garbage header live. */
	return (SM_SIZEOF_OVERHEAD);
}

/**
 * @brief Counts the number of elements in a sparse map.
 *
 * This function returns the total count of elements stored in a given
 * sm_t instance by invoking the sm_rank function.
 *
 * @param[in] map A pointer to the sm_t instance to be counted.
 * @return The total number of elements in the sparse map.
 */
size_t
sm_cardinality(sm_t *map)
{
	size_t count;
	if (map == NULL)
		return (sm_rank(map, 0, SM_IDX_MAX, true));
	if (__sm_card_is_valid(map))
		return (__sm_card_get(map));
	if (__sm_is_small(map))
		count = (size_t)__sm_small_cardinality(map);
	else
		count = sm_rank(map, 0, SM_IDX_MAX, true);
	__sm_card_store(map, count);
	return (count);
}

/* -------------------------------------------------------------------
 * Iteration: batched callback scan of set bits
 * ------------------------------------------------------------------- */

/**
 * @brief Scans through each chunk in a sparse map and applies a scanning function to each chunk.
 *
 * This function iterates over all chunks in the provided sparse map, initializing each chunk
 * and applying a user-defined scanning function to it. The scan may optionally skip a specified
 * number of elements before commencing.
 *
 * @param[in] map Pointer to the sparse map to scan.
 * @param[in] scanner User-defined scanning function to be applied to each chunk.
 * @param[in] skip Number of elements to skip before starting the scan.
 * @param[in] aux Auxiliary data to pass to the scanning function.
 */
void
sm_scan(const sm_t *map, void (*scanner)(uint64_t[], size_t, void *aux),
    size_t skip, void *aux)
{
	uint8_t *p;
	size_t count;
	size_t si;

	if (map == NULL)
		return;
	if (__sm_is_small(map)) {
		__sm_small_scan(map, scanner, skip, aux);
		return;
	}
	p = __sm_get_chunk_data(map, 0);
	count = __sm_get_chunk_count(map);

	for (si = 0; si < count; si++) {
		const __sm_idx_t start = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_t chunk;
		size_t chunk_size;
		size_t skipped;
		p += SM_SIZEOF_OVERHEAD;
		__sm_chunk_init(&chunk, p);
		chunk_size = __sm_chunk_get_size(&chunk);
		if (si + 1 < count) {
			SM_PREFETCH(p + chunk_size + SM_SIZEOF_OVERHEAD);
		}
		skipped =
		    __sm_chunk_scan(&chunk, start, scanner, skip, aux);
		if (skip) {
			__sm_assert(skip >= skipped);
			skip -= skipped;
		}
		p += chunk_size;
	}
}

/**
 * @brief Creates a new sparsemap with all bits shifted by a given offset.
 *
 * Every set bit at position i in the source map appears at position i + offset
 * in the result. Bits shifted below 0 are silently dropped.
 *
 * Uses direct chunk copying and bit-vector shifting for performance.
 *
 * @param[in] map    The source sparsemap.
 * @param[in] offset Signed shift amount (positive = right, negative = left).
 * @return A newly allocated sparsemap (caller must free()), or NULL if all
 *         bits are shifted away or on allocation failure.
 */

/* -------------------------------------------------------------------
 * Set operations: scratch-word codec, append helpers, and the
 * bitwise shift (sm_offset)
 * ------------------------------------------------------------------- */

/**
 * @brief Expand a sparse chunk's descriptor into 32 full 64-bit words.
 *
 * For each of the 32 descriptor flag slots:
 *   ZEROS -> 0x0000000000000000
 *   ONES  -> 0xFFFFFFFFFFFFFFFF
 *   MIXED -> the stored bit-vector word
 *   NONE  -> 0x0000000000000000 (treated as zeros for shifting)
 *
 * @param[in]  chunk     The sparse chunk to expand.
 * @param[out] words     Array of 32 uint64_t to receive expanded words.
 * @param[out] cap_flags Array of 32 flags: 1 if slot contributes to capacity, 0 if NONE.
 */
static void
__sm_expand_sparse_chunk(const __sm_chunk_t *chunk, __sm_bitvec_t words[32],
    int cap_flags[32])
{
	const __sm_bitvec_t desc = chunk->m_data[0];

	/* Pass 1: prefix-sum of MIXED flag counts to break serial vec_idx dependency. */
	int vec_offsets[SM_FLAGS_PER_INDEX];
	int running = 0;
	int i;
	for (i = 0; i < (int)SM_FLAGS_PER_INDEX; i++) {
		vec_offsets[i] = running;
		running +=
		    (((desc >> (i * 2)) & SM_FLAG_MASK) == SM_PAYLOAD_MIXED);
	}

	/* Pass 2: each slot computed independently using precomputed offsets. */
	for (i = 0; i < (int)SM_FLAGS_PER_INDEX; i++) {
		const unsigned f = (desc >> (i * 2)) & SM_FLAG_MASK;
		cap_flags[i] = (f != SM_PAYLOAD_NONE);
		words[i] = (f == SM_PAYLOAD_MIXED) ?
		    chunk->m_data[1 + vec_offsets[i]] :
		    (f == SM_PAYLOAD_ONES) ? ~(__sm_bitvec_t)0 :
		                             0;
	}
}

/**
 * @brief Encode 32 expanded words back into a sparse chunk format.
 *
 * Builds a descriptor and vector array from the expanded words.
 * Only slots where cap_flags[i] == 1 contribute to capacity.
 *
 * @param[in]  words      Array of 32 uint64_t words.
 * @param[in]  cap_flags  Array of 32 flags indicating capacity slots.
 * @param[out] out_desc   The output descriptor word.
 * @param[out] out_vecs   Output vector array (up to 32 words).
 * @param[out] out_nvecs  Number of output vectors written.
 * @return true if the chunk has any set bits, false if completely empty.
 */
static bool
__sm_encode_sparse_chunk(__sm_bitvec_t words[32], int cap_flags[32],
    __sm_bitvec_t *out_desc, __sm_bitvec_t out_vecs[32], int *out_nvecs)
{
	__sm_bitvec_t desc = 0;
	bool has_bits = false;
	unsigned flags[SM_FLAGS_PER_INDEX];
	int i;
	int nvecs = 0;
	int mi;

	/* Slot 31 (the highest) must never be NONE, because NONE in bits 63:62
     of the descriptor would be misidentified as the RLE flag.  Force it
     to ZEROS (adding 64 bits of harmless zero capacity) when needed. */
	if (!cap_flags[SM_FLAGS_PER_INDEX - 1]) {
		cap_flags[SM_FLAGS_PER_INDEX - 1] = 1;
		words[SM_FLAGS_PER_INDEX - 1] = 0;
	}

	/* Pass 1: compute flags for each slot (no inter-iteration dependency). */
	for (i = 0; i < (int)SM_FLAGS_PER_INDEX; i++) {
		unsigned f;
		if (!cap_flags[i]) {
			f = SM_PAYLOAD_NONE;
		} else if (words[i] == 0) {
			f = SM_PAYLOAD_ZEROS;
		} else if (words[i] == ~(__sm_bitvec_t)0) {
			f = SM_PAYLOAD_ONES;
			has_bits = true;
		} else {
			f = SM_PAYLOAD_MIXED;
			has_bits = true;
		}
		flags[i] = f;
		desc |= (__sm_bitvec_t)f << (i * 2);
	}

	/* Pass 2: compact MIXED vectors (serial but only touches MIXED slots). */
	for (mi = 0; mi < (int)SM_FLAGS_PER_INDEX; mi++) {
		if (flags[mi] == SM_PAYLOAD_MIXED) {
			out_vecs[nvecs++] = words[mi];
		}
	}

	*out_desc = desc;
	*out_nvecs = nvecs;
	return (has_bits);
}

/**
 * @brief Expand an RLE chunk's set bits into a 32-word array aligned at a
 *        target sparse chunk's start offset.
 *
 * For each of the 32 word slots at target_start + i*64:
 *   - If entirely within the RLE run -> words[i] = ~0ULL
 *   - If entirely outside -> words[i] = 0
 *   - If at boundary -> words[i] = partial bit mask
 *   - cap_flags[i] = 1 for slots within the target's capacity range
 *
 * @param[in]  rle_chunk     The RLE chunk.
 * @param[in]  rle_start     The absolute start offset of the RLE chunk.
 * @param[in]  target_start  The aligned start offset of the target sparse chunk.
 * @param[out] words         Array of 32 uint64_t words.
 * @param[out] cap_flags     Array of 32 capacity flags.
 * @param[in]  target_cap_flags  If non-NULL, use these to determine which slots
 *                               have capacity (from the target sparse chunk).
 *                               If NULL, all 32 slots are considered to have capacity.
 */
static void
__sm_expand_rle_as_words(const __sm_chunk_t *rle_chunk, __sm_idx_t rle_start,
    __sm_idx_t target_start, __sm_bitvec_t words[32], int cap_flags[32],
    const int *target_cap_flags)
{
	/* Inclusive last bits, so the top slot [2^64 - 64, 2^64) does not
	 * wrap its exclusive end to 0. */
	const size_t rle_len = __sm_chunk_rle_get_length(rle_chunk);
	const uint64_t rle_first = rle_start;
	const uint64_t rle_last = rle_start + rle_len - 1;
	int i;

	for (i = 0; i < (int)SM_FLAGS_PER_INDEX; i++) {
		const uint64_t slot_first =
		    target_start + (uint64_t)i * SM_BITS_PER_VECTOR;
		const uint64_t slot_last = slot_first + SM_BITS_PER_VECTOR - 1;

		cap_flags[i] = target_cap_flags ? target_cap_flags[i] : 1;
		if (rle_len == 0 || slot_last < rle_first ||
		    slot_first > rle_last) {
			words[i] = 0;
		} else {
			const unsigned lo = slot_first >= rle_first ? 0u :
			    (unsigned)(rle_first - slot_first);
			const unsigned hi = slot_last <= rle_last ? 63u :
			    (unsigned)(rle_last - slot_first);
			const __sm_bitvec_t upto = hi == 63u ?
			    ~(__sm_bitvec_t)0 :
			    (((__sm_bitvec_t)1 << (hi + 1)) - 1);
			words[i] = upto & (~(__sm_bitvec_t)0 << lo);
		}
	}
}


/* ---- SIMD-accelerated word-level operations ---- */

#if defined(__AVX2__)
#include <immintrin.h>

static inline void
__sm_words_or(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	int i;
	for (i = 0; i < 32; i += 4) {
		__m256i va = _mm256_loadu_si256(
		    (const __m256i *)(const void *)&a[i]);
		__m256i vb = _mm256_loadu_si256(
		    (const __m256i *)(const void *)&b[i]);
		_mm256_storeu_si256((__m256i *)(void *)&dst[i],
		    _mm256_or_si256(va, vb));
	}
}

static inline void
__sm_words_and(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	int i;
	for (i = 0; i < 32; i += 4) {
		__m256i va = _mm256_loadu_si256(
		    (const __m256i *)(const void *)&a[i]);
		__m256i vb = _mm256_loadu_si256(
		    (const __m256i *)(const void *)&b[i]);
		_mm256_storeu_si256((__m256i *)(void *)&dst[i],
		    _mm256_and_si256(va, vb));
	}
}

static inline void
__sm_words_andnot(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	/* dst = a & ~b */
	int i;
	for (i = 0; i < 32; i += 4) {
		__m256i va = _mm256_loadu_si256(
		    (const __m256i *)(const void *)&a[i]);
		__m256i vb = _mm256_loadu_si256(
		    (const __m256i *)(const void *)&b[i]);
		_mm256_storeu_si256((__m256i *)(void *)&dst[i],
		    _mm256_andnot_si256(vb, va));
	}
}

#elif defined(__SSE2__)
#include <emmintrin.h>

static inline void
__sm_words_or(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	int i;
	for (i = 0; i < 32; i += 2) {
		__m128i va = _mm_loadu_si128(
		    (const __m128i *)(const void *)&a[i]);
		__m128i vb = _mm_loadu_si128(
		    (const __m128i *)(const void *)&b[i]);
		_mm_storeu_si128((__m128i *)(void *)&dst[i],
		    _mm_or_si128(va, vb));
	}
}

static inline void
__sm_words_and(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	int i;
	for (i = 0; i < 32; i += 2) {
		__m128i va = _mm_loadu_si128(
		    (const __m128i *)(const void *)&a[i]);
		__m128i vb = _mm_loadu_si128(
		    (const __m128i *)(const void *)&b[i]);
		_mm_storeu_si128((__m128i *)(void *)&dst[i],
		    _mm_and_si128(va, vb));
	}
}

static inline void
__sm_words_andnot(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	/* dst = a & ~b */
	int i;
	for (i = 0; i < 32; i += 2) {
		__m128i va = _mm_loadu_si128(
		    (const __m128i *)(const void *)&a[i]);
		__m128i vb = _mm_loadu_si128(
		    (const __m128i *)(const void *)&b[i]);
		_mm_storeu_si128((__m128i *)(void *)&dst[i],
		    _mm_andnot_si128(vb, va));
	}
}

#else

/* Scalar fallback */
static inline void
__sm_words_or(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	int i;
	for (i = 0; i < 32; i++)
		dst[i] = a[i] | b[i];
}

static inline void
__sm_words_and(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	int i;
	for (i = 0; i < 32; i++)
		dst[i] = a[i] & b[i];
}

static inline void
__sm_words_andnot(__sm_bitvec_t dst[32], const __sm_bitvec_t a[32],
    const __sm_bitvec_t b[32])
{
	int i;
	for (i = 0; i < 32; i++)
		dst[i] = a[i] & ~b[i];
}

#endif

/**
 * @brief Ensure the result map has enough capacity, growing if needed.
 *
 * @param[in,out] resultp Pointer to result map pointer (may be reallocated).
 * @param[in]     needed  Number of bytes needed beyond current usage.
 * @return true on success, false on allocation failure.
 */
static bool
__sm_ensure_capacity(sm_t **resultp, size_t needed)
{
	sm_t *result = *resultp;
	/*
	 * Defense in depth: the only callers of __sm_ensure_capacity are
	 * sm_union / _intersection / _difference, which all allocate
	 * their result via sm_create() (SM_OWNED_CONTIGUOUS).  Any
	 * other lineage at this point indicates an internal API misuse --
	 * fail loudly under SPARSEMAP_TESTING so we catch it now rather
	 * than three operations downstream when the heap finally notices.
	 */
	__sm_when_diag({
		__sm_assert(__sm_kind(result) == SM_OWNED_CONTIGUOUS ||
		    __sm_kind(result) == SM_OWNED_SPLIT);
	});
	if (result->m_data_used + needed <= __sm_cap(result)) {
		return (true);
	}
	{
		size_t cap = __sm_cap(result);
		size_t new_cap =
		    cap + (cap / 2 > needed ? cap / 2 : needed + 256);
		sm_t *grown = sm_set_data_size(result, NULL, new_cap);
		if (grown == NULL) {
			return (false);
		}
		*resultp = grown;
		return (true);
	}
}

/**
 * @brief Append a sparse chunk (descriptor + vectors) to the result map.
 *
 * @param[in,out] resultp    Pointer to result map pointer (may grow).
 * @param[in]     start      The chunk start offset (__sm_idx_t).
 * @param[in]     desc       The descriptor word.
 * @param[in]     vecs       The vector array.
 * @param[in]     nvecs      Number of vectors.
 * @return true on success, false on allocation failure.
 */
static bool
__sm_append_sparse_chunk(sm_t **resultp, __sm_idx_t start, __sm_bitvec_t desc,
    __sm_bitvec_t vecs[], int nvecs)
{
	const size_t chunk_size = SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t) +
	    (size_t)nvecs * sizeof(__sm_bitvec_t);
	sm_t *result;
	int i;
	__sm_when_diag({ __sm_assert(start % SM_CHUNK_MAX_CAPACITY == 0); });
	if (!__sm_ensure_capacity(resultp, chunk_size)) {
		return (false);
	}
	result = *resultp;

	/* Capacity for the whole chunk was reserved above, so these appends
	 * cannot fail; check anyway so the invariant is enforced by the
	 * compiler rather than by a comment. */
	if (SM_UNLIKELY(!__sm_append_data(result, (const uint8_t *)&start,
	        SM_SIZEOF_OVERHEAD))) {
		return (false);
	}
	if (SM_UNLIKELY(!__sm_append_data(result, (const uint8_t *)&desc,
	        sizeof(__sm_bitvec_t)))) {
		return (false);
	}
	for (i = 0; i < nvecs; i++) {
		if (SM_UNLIKELY(!__sm_append_data(result,
		        (const uint8_t *)&vecs[i], sizeof(__sm_bitvec_t)))) {
			return (false);
		}
	}

	__sm_set_chunk_count(result, __sm_get_chunk_count(result) + 1);
	return (true);
}

/**
 * @brief Append an RLE chunk to the result map.
 *
 * @param[in,out] resultp    Pointer to result map pointer (may grow).
 * @param[in]     start      The chunk start offset.
 * @param[in]     capacity   RLE capacity.
 * @param[in]     length     RLE length (number of set bits from start).
 * @return true on success, false on allocation failure.
 */
static bool __sm_append_rle_raw(sm_t **resultp, __sm_idx_t start,
    size_t capacity, size_t length);

static bool
__sm_append_rle_chunk(sm_t **resultp, __sm_idx_t start, size_t capacity,
    size_t length)
{
	sm_t *result = *resultp;
	const size_t count = __sm_get_chunk_count(result);

	/* A set-op RLE chunk starts on a chunk boundary and spans whole
	 * chunks; anything else is K1 / K2 (see __sm_append_run). */
	__sm_when_diag({
		__sm_assert(start % SM_CHUNK_MAX_CAPACITY == 0);
		__sm_assert(capacity % SM_CHUNK_MAX_CAPACITY == 0);
	});

	/* Inline coalescing: try to merge with the last emitted chunk. */
	if (count > 0) {
		/* Find the last chunk in the result */
		uint8_t *p = __sm_get_chunk_data(result, 0);
		uint8_t *last_p = p;
		__sm_idx_t last_start;
		__sm_chunk_t last_chunk;
		size_t i;
		for (i = 0; i < count; i++) {
			__sm_chunk_t c;
			last_p = p;
			__sm_chunk_init(&c, p + SM_SIZEOF_OVERHEAD);
			p += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&c);
		}

		last_start = __sm_load_idx((const uint8_t *)last_p);
		__sm_chunk_init(&last_chunk, last_p + SM_SIZEOF_OVERHEAD);

		if (__sm_chunk_is_rle(&last_chunk)) {
			/* Last chunk is RLE -- check if this new RLE is contiguous */
			const size_t last_len =
			    __sm_chunk_rle_get_length(&last_chunk);
			if ((size_t)last_start + last_len == (size_t)start) {
				/* Contiguous: extend the last chunk in place */
				size_t new_len = last_len + length;
				size_t new_cap = (size_t)start + capacity -
				    (size_t)last_start;
				if (new_len <= SM_CHUNK_RLE_MAX_LENGTH &&
				    new_cap <= SM_CHUNK_RLE_MAX_CAPACITY) {
					__sm_chunk_rle_set_capacity(&last_chunk,
					    new_cap);
					__sm_chunk_rle_set_length(&last_chunk,
					    new_len);
					return (
					    true); /* Merged -- no new chunk needed */
				}
			}
		} else {
			/* Last chunk is sparse -- check if it's all-ones and contiguous */
			const size_t last_run =
			    __sm_chunk_get_run_length(&last_chunk);
			const size_t last_cap =
			    __sm_chunk_get_capacity(&last_chunk);
			if (last_run == last_cap && last_run > 0 &&
			    (size_t)last_start + last_run == (size_t)start) {
				/* All-ones sparse chunk contiguous with this RLE: replace sparse with RLE */
				size_t new_len = last_run + length;
				size_t new_cap = (size_t)start + capacity -
				    (size_t)last_start;
				if (new_len <= SM_CHUNK_RLE_MAX_LENGTH &&
				    new_cap <= SM_CHUNK_RLE_MAX_CAPACITY) {
					/* Rewrite last chunk as RLE in place */
					const size_t last_size =
					    __sm_chunk_get_size(&last_chunk);
					const size_t rle_size =
					    sizeof(__sm_bitvec_t);
					if (last_size > rle_size) {
						/* Remove the extra bytes (sparse vectors) */
						size_t last_offset =
						    (size_t)(last_p -
						        __sm_get_chunk_data(
						            result, 0));
						size_t j;
						__sm_remove_data(result,
						    last_offset +
						        SM_SIZEOF_OVERHEAD +
						        rle_size,
						    last_size - rle_size);
						/* Re-init after data shift */
						last_p = __sm_get_chunk_data(
						    result, 0);
						for (j = 0;
						     j < count - 1; j++) {
							__sm_chunk_t c;
							__sm_chunk_init(&c,
							    last_p +
							        SM_SIZEOF_OVERHEAD);
							last_p +=
							    SM_SIZEOF_OVERHEAD +
							    __sm_chunk_get_size(
							        &c);
						}
						__sm_chunk_init(&last_chunk,
						    last_p +
						        SM_SIZEOF_OVERHEAD);
					}
					__sm_chunk_set_rle(&last_chunk);
					__sm_chunk_rle_set_capacity(&last_chunk,
					    new_cap);
					__sm_chunk_rle_set_length(&last_chunk,
					    new_len);
					return (true);
				}
			}
		}
	}

	/* No merge possible: append new RLE chunk */
	return (__sm_append_rle_raw(resultp, start, capacity, length));
}

/* Append an RLE chunk without trying to merge it with the last chunk. */
static bool
__sm_append_rle_raw(sm_t **resultp, __sm_idx_t start, size_t capacity,
    size_t length)
{
	sm_t *result;
	const size_t chunk_size = SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t);
	SM_ALIGNAS(__sm_bitvec_t) uint8_t rle_buf[sizeof(__sm_bitvec_t)] = { 0 };
	__sm_chunk_t tmp;
	if (!__sm_ensure_capacity(resultp, chunk_size)) {
		return (false);
	}
	__sm_when_diag({
		__sm_assert(start % SM_CHUNK_MAX_CAPACITY == 0);
		__sm_assert(capacity % SM_CHUNK_MAX_CAPACITY == 0);
	});
	result = *resultp;

	/* Capacity for the whole chunk was reserved above. */
	if (SM_UNLIKELY(!__sm_append_data(result, (const uint8_t *)&start,
	        SM_SIZEOF_OVERHEAD))) {
		return (false);
	}

	/* Build and write the RLE word */
	__sm_chunk_init(&tmp, rle_buf);
	__sm_chunk_set_rle(&tmp);
	__sm_chunk_rle_set_capacity(&tmp, capacity);
	__sm_chunk_rle_set_length(&tmp, length);
	if (SM_UNLIKELY(
	        !__sm_append_data(result, rle_buf, sizeof(__sm_bitvec_t)))) {
		return (false);
	}

	__sm_set_chunk_count(result, __sm_get_chunk_count(result) + 1);
	return (true);
}


/* Offset of the result's last chunk (the walk __sm_append_rle_chunk does). */
static uint8_t *
__sm_last_chunk(const sm_t *result)
{
	const size_t count = __sm_get_chunk_count(result);
	uint8_t *p = __sm_get_chunk_data(result, 0), *last = NULL;
	size_t i;
	for (i = 0; i < count; i++) {
		__sm_chunk_t c;
		last = p;
		__sm_chunk_init(&c, p + SM_SIZEOF_OVERHEAD);
		p += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&c);
	}
	return (last);
}

/**
 * @brief Append the 2048-bit window at chunk-aligned `wstart` as words,
 *        merging into the result's last chunk if it is the same window.
 *
 * Set-op output is appended in ascending order, but two pieces of output
 * can land in one window: an RLE [0,10000) minus {3000} emits [0,3000)
 * and then [3001,10000), and the second piece's head shares window 2048
 * with the first piece's tail.  The merged chunk claims the whole window
 * (all 32 slots ZEROS rather than NONE, as __sm_emit_run does); a window
 * of all ones goes out as RLE so __sm_append_rle_chunk can coalesce it.
 */
static bool
__sm_append_words_aligned(sm_t **resultp, __sm_idx_t wstart,
    const __sm_bitvec_t w[32], bool merge, bool *as_rle)
{
	__sm_bitvec_t words[32], desc, vecs[32];
	int cap[32], nvecs, i;
	bool ones = true;
	uint8_t *last = NULL;
	__sm_assert(wstart % SM_CHUNK_MAX_CAPACITY == 0);
	memcpy(words, w, sizeof(words));
	/* merge == false: the caller knows nothing was emitted in this
	 * window yet, so skip the O(chunks) walk. */
	__sm_when_diag({
		__sm_assert(merge || __sm_last_chunk(*resultp) == NULL ||
		    __sm_load_idx(__sm_last_chunk(*resultp)) < wstart);
	});
	if (merge)
		last = __sm_last_chunk(*resultp);
	if (last != NULL && __sm_load_idx(last) == wstart) {
		__sm_chunk_t c;
		__sm_bitvec_t lw[32];
		int lc[32];
		__sm_chunk_init(&c, last + SM_SIZEOF_OVERHEAD);
		__sm_assert(!__sm_chunk_is_rle(&c));
		if (!__sm_chunk_is_rle(&c)) {
			__sm_expand_sparse_chunk(&c, lw, lc);
			for (i = 0; i < 32; i++)
				words[i] |= lw[i];
			/* It is the last chunk, so it ends at m_data_used:
			 * drop it and re-append the merged window below. */
			(*resultp)->m_data_used = (size_t)(last -
			    (*resultp)->m_data);
			__sm_set_chunk_count(*resultp,
			    __sm_get_chunk_count(*resultp) - 1);
		}
	}
	for (i = 0; i < 32; i++) {
		cap[i] = 1;
		ones = ones && words[i] == ~(__sm_bitvec_t)0;
	}
	if (as_rle != NULL)
		*as_rle = ones;
	if (ones)
		return (__sm_append_rle_chunk(resultp, wstart,
		    SM_CHUNK_MAX_CAPACITY, SM_CHUNK_MAX_CAPACITY));
	if (!__sm_encode_sparse_chunk(words, cap, &desc, vecs, &nvecs))
		return (true); /* all zero: nothing to emit */
	return (__sm_append_sparse_chunk(resultp, wstart, desc, vecs, nvecs));
}

/* Append the bits [lo, hi) of the window at wstart, lo < hi <= wstart+2048. */
static bool
__sm_append_window_bits(sm_t **resultp, size_t wstart, size_t lo, size_t hi,
    bool merge, bool *as_rle)
{
	__sm_bitvec_t w[32];
	size_t b;
	memset(w, 0, sizeof(w));
	for (b = lo - wstart; b < hi - wstart; b = (b | 63) + 1) {
		const size_t e = (hi - wstart) < ((b | 63) + 1) ? hi - wstart :
		                                                 (b | 63) + 1;
		const size_t n = e - b;
		w[b / 64] |= (n == 64 ? ~(__sm_bitvec_t)0 :
		                        (((__sm_bitvec_t)1 << n) - 1))
		    << (b % 64);
	}
	return (__sm_append_words_aligned(resultp, (__sm_idx_t)wstart, w,
	    merge, as_rle));
}

/**
 * @brief Append the run [lo, hi) to a set-op result as chunk-aligned chunks.
 *
 * Before 5.8.2 a run clipped by a set operation went out as one RLE chunk
 * at the clip point with capacity == length.  sm_difference([10000,20000),
 * [10000,13794)) then produced a chunk starting at 13794 (K1:
 * sm_validate false), and a capacity such as 2149 let a later sm_add in
 * [2149,4096) insert a chunk at 2048, inside the run's span (K2).  Split
 * the run the way __sm_emit_run does: a sub-chunk head as words, whole
 * chunks as RLE, a sub-chunk tail as words.
 */
static bool
__sm_append_run(sm_t **resultp, size_t lo, size_t hi)
{
	const size_t max_body = SM_CHUNK_RLE_MAX_BODY;
	/* Whether the next RLE append may coalesce with the last chunk.  Set
	 * from what the head emitted, so a run walks the result at most once
	 * (each walk is O(chunks)). */
	bool coalesce = true;
	if (lo >= hi)
		return (true);
	if (lo % SM_CHUNK_MAX_CAPACITY != 0) {
		/* Output is ascending, so only an unaligned head can share a
		 * window with what came before (e.g. [0,3000) then [3001,..)). */
		const size_t wstart = lo - lo % SM_CHUNK_MAX_CAPACITY;
		const size_t head_hi = hi - wstart < SM_CHUNK_MAX_CAPACITY ?
		    hi :
		    (size_t)__sm_end(wstart, SM_CHUNK_MAX_CAPACITY);
		if (!__sm_append_window_bits(resultp, wstart, lo, head_hi,
		        true, &coalesce))
			return (false);
		lo = head_hi;
	}
	while (hi - lo >= SM_CHUNK_MAX_CAPACITY) {
		size_t full = ((hi - lo) / SM_CHUNK_MAX_CAPACITY) *
		    SM_CHUNK_MAX_CAPACITY;
		if (full > max_body)
			full = max_body;
		if (!(coalesce ?
		            __sm_append_rle_chunk(resultp, (__sm_idx_t)lo,
		                full, full) :
		            __sm_append_rle_raw(resultp, (__sm_idx_t)lo, full,
		                full)))
			return (false);
		coalesce = false; /* the last chunk is now this run's RLE */
		lo += full;
	}
	return (lo >= hi ||
	    __sm_append_window_bits(resultp, lo, lo, hi, false, NULL));
}

/**
 * @brief Ordered, collision-free emitter for sm_offset's output.
 *
 * sm_offset shifts each source chunk into an aligned output chunk, but
 * a shift is not a bijection on chunk boundaries: several source chunks
 * (and, for a split RLE run, several pieces of one source chunk) can
 * land in the SAME output chunk.  The function used to have five
 * independent append sites plus a carry buffer, each deciding its own
 * start, so two of them could append chunks with identical start
 * offsets.  That breaks the ascending-start invariant every reader
 * assumes: sm_validate rejects the map, sm_contains misses bits that
 * sm_next_member still yields, and sm_deserialize refuses the map's own
 * serialized bytes.
 *
 * Everything now goes through one emitter that keeps at most one
 * pending sparse output chunk.  Emits for the pending start are merged
 * into it; an emit for a later start flushes the pending chunk first.
 * Since output starts are produced in ascending order, one slot is
 * enough, and each output chunk is appended exactly once.
 *
 * An RLE emit always begins a fresh output chunk, so it just flushes
 * whatever is pending; instrumenting the whole sweep showed the only
 * collisions that ever occur are sparse-into-sparse and
 * sparse-after-RLE, never anything into an RLE chunk.
 */
typedef struct __sm_emitter {
	sm_t **resultp;
	__sm_bitvec_t words[32];
	int cap[32];
	__sm_idx_t start;
	bool pending;
	/* Span of the RLE chunk emitted most recently.  Its capacity is
	 * rounded up to whole output chunks, so a later sparse emit can
	 * target a start that already lies inside it. */
	__sm_idx_t rle_start;
	size_t rle_end;
	size_t rle_len;
	bool have_rle;
} __sm_emitter_t;

static bool
__sm_emit_flush(__sm_emitter_t *e)
{
	if (!e->pending) {
		return (true);
	}
	{
		__sm_bitvec_t desc;
		__sm_bitvec_t vecs[32];
		int nvecs;
		e->pending = false;
		if (!__sm_encode_sparse_chunk(e->words, e->cap, &desc, vecs,
		        &nvecs)) {
			return (true); /* nothing set: emit nothing */
		}
		/* Once a sparse chunk lands after the RLE chunk, that chunk is no
		 * longer the tail and its span must not absorb later emits. */
		e->have_rle = false;
		return (__sm_append_sparse_chunk(e->resultp, e->start, desc,
		    vecs, nvecs));
	}
}

/* Emit (or merge) a sparse output chunk given as expanded words. */
static bool
__sm_emit_words(__sm_emitter_t *e, __sm_idx_t start,
    const __sm_bitvec_t words[32], const int cap[32])
{
	if (e->pending && e->start == start) {
		int i;
		for (i = 0; i < (int)SM_FLAGS_PER_INDEX; i++) {
			if (cap[i]) {
				e->words[i] |= words[i];
				e->cap[i] = 1;
			}
		}
		return (true);
	}

	/* A start inside the last RLE chunk's span must never happen: an RLE
	 * chunk is emitted with capacity == its own (chunk-aligned) length,
	 * so it never advertises indices it does not own.  Assert it rather
	 * than trying to repair it here -- an overlap means an upstream
	 * caller computed the wrong output start. */
	__sm_assert(!(e->have_rle && (size_t)start >= (size_t)e->rle_start &&
	    (size_t)start < e->rle_end));

	if (!__sm_emit_flush(e)) {
		return (false);
	}
	memcpy(e->words, words, sizeof(e->words));
	memcpy(e->cap, cap, sizeof(e->cap));
	e->start = start;
	e->pending = true;
	return (true);
}

/* Emit a pure RLE output chunk.
 *
 * An RLE chunk's capacity tells every reader how far it reaches, and the
 * callers round a partial run's capacity up to a whole number of output
 * chunks.  That leaves slack a later sparse emit can legitimately
 * target: the sparse chunk would then be appended after an RLE chunk
 * whose span already contains it, so its start is out of order and its
 * bits are unreachable -- e.g. shifting [0,8192)+[8192,9000) by -90
 * emitted RLE(start 0, cap 8192, len 8102) then a sparse chunk at 6144,
 * losing 90 bits.
 *
 * Remember the span so __sm_emit_words can detect a start that falls
 * inside it.  The capacity must stay a whole number of output chunks:
 * the coalesce pass derives an absorbed run's capacity by rounding up
 * relative to the chunk start, and a non-aligned capacity there
 * miscomputes how many bytes to remove and walks off the buffer.
 */
static bool
__sm_emit_rle(__sm_emitter_t *e, __sm_idx_t start, size_t capacity,
    size_t length)
{
	/*
	 * Never advertise capacity the run does not fill.  Callers round a
	 * partial run's capacity up to whole output chunks, which leaves
	 * indices this chunk claims but has no bits for -- and a later source
	 * piece can legitimately need one of them, producing either an
	 * out-of-order chunk (its bits unreachable) or, if the run were
	 * simply widened to cover them, a filled-in gap of spurious set bits.
	 *
	 * Emit only the whole output chunks the run actually fills as RLE,
	 * and pass any sub-chunk remainder to the words path, where a
	 * following emit for the same output chunk merges with it.  The
	 * coalesce pass at the end of sm_offset folds a saturated remainder
	 * back into the RLE chunk, so the common case costs nothing.
	 *
	 * Capacity must stay a whole number of output chunks: coalesce
	 * derives an absorbed run's capacity by rounding up relative to the
	 * chunk start and miscomputes its byte arithmetic otherwise.
	 */
	(void)capacity;

	{
		/* A body longer than the 31-bit RLE fields hold goes out as
		 * several RLE chunks, as in __sm_append_run.  Through 5.8.5 it
		 * was written whole and the field kept only its low 31 bits. */
		const size_t max_body = SM_CHUNK_RLE_MAX_BODY;
		size_t full = (length / SM_CHUNK_MAX_CAPACITY) *
		    SM_CHUNK_MAX_CAPACITY;
		const size_t rem = length - full;
		__sm_bitvec_t w[32];
		int c[32];
		int i;
		size_t bit;
		if (full > 0 && !__sm_emit_flush(e)) {
			return (false);
		}
		while (full > 0) {
			const size_t piece = full < max_body ? full : max_body;
			if (!__sm_append_rle_chunk(e->resultp, start, piece,
			        piece)) {
				return (false);
			}
			e->rle_start = start;
			e->rle_end = (size_t)__sm_end(start, piece);
			e->rle_len = piece;
			e->have_rle = true;
			start += piece;
			full -= piece;
		}

		if (rem == 0) {
			return (true);
		}

		memset(w, 0, sizeof(w));
		/* Full 32-slot capacity (see __sm_emit_run): a partial trailing run
		 * still claims the whole chunk window, encoding the unset tail slots
		 * as ZEROS rather than NONE. */
		for (i = 0; i < 32; i++)
			c[i] = 1;
		for (bit = 0; bit < rem; bit += SM_BITS_PER_VECTOR) {
			const size_t slot = bit / SM_BITS_PER_VECTOR;
			const size_t n = (rem - bit < SM_BITS_PER_VECTOR) ?
			    rem - bit :
			    SM_BITS_PER_VECTOR;
			w[slot] = (n == SM_BITS_PER_VECTOR) ?
			    ~(__sm_bitvec_t)0 :
			    (((__sm_bitvec_t)1 << n) - 1);
		}
		/* The remainder starts exactly where the RLE part ended, so it is
		 * outside that chunk's span; clear the marker so the assertion in
		 * __sm_emit_words (which forbids a start *inside* the span) is not
		 * confused by the boundary case. */
		e->have_rle = false;
		return (__sm_emit_words(e, start, w, c));
	}
}

/*
 * Emit an arbitrary half-open run [lo, hi) of set bits through the
 * ordered emitter in O(output chunks), NOT O(hi-lo).
 *
 * The set-algebra ops (sm_xor, sm_extract_range) consume operand runs
 * with __sm_run_next and used to materialise each survivor one bit at a
 * time via sm_add -- so a single [0, 2^31) run cost 2^31 add calls and
 * the amplification DoS lived here, not in the run reader.  A run is
 * instead split at chunk boundaries: a sub-chunk head goes to the words
 * path, the whole output chunks it fills go out as RLE, and the
 * sub-chunk tail is handled by __sm_emit_rle's own remainder path.
 *
 * runs are delivered ascending and non-overlapping, so consecutive
 * emits for the same output chunk merge in __sm_emit_words and each
 * output chunk is appended exactly once.  Capacity stays chunk-aligned
 * (see __sm_emit_rle) so the coalesce pass never walks off the buffer.
 */
static bool
__sm_emit_run(__sm_emitter_t *e, uint64_t lo, uint64_t hi)
{
	uint64_t body_lo = lo;
	if (lo >= hi) {
		return (true);
	}

	/* Sub-chunk head: bits from lo up to the next chunk boundary.  The
	 * boundary is measured as a distance from lo, because rounding lo up
	 * wraps to 0 in the top chunk, whose boundary is 2^64. */
	if (lo % SM_CHUNK_MAX_CAPACITY != 0) {
		const uint64_t room =
		    SM_CHUNK_MAX_CAPACITY - lo % SM_CHUNK_MAX_CAPACITY;
		const uint64_t head_hi = hi - lo <= room ? hi : lo + room;
		const __sm_idx_t chunk_start =
		    (__sm_idx_t)(lo - (lo % SM_CHUNK_MAX_CAPACITY));
		__sm_bitvec_t w[32];
		int c[32];
		int i;
		uint64_t bit;
		memset(w, 0, sizeof(w));
		/* Full 32-slot capacity, matching __sm_expand_rle_as_words: a
		 * sparse chunk with front slots marked NONE (cap 0) instead of
		 * ZEROS confuses the reader, which then finds only the first set
		 * bit.  Every emitted sparse chunk claims the whole 2048-bit
		 * window and encodes absent slots as ZEROS. */
		for (i = 0; i < 32; i++)
			c[i] = 1;
		for (bit = lo; bit < head_hi; bit++) {
			const uint64_t off = bit - chunk_start;
			const size_t slot = off / SM_BITS_PER_VECTOR;
			w[slot] |= (__sm_bitvec_t)1
			    << (off % SM_BITS_PER_VECTOR);
		}
		if (!__sm_emit_words(e, chunk_start, w, c)) {
			return (false);
		}
		body_lo = head_hi;
	}

	if (body_lo >= hi) {
		return (true);
	}

	/* body_lo is now chunk-aligned; __sm_emit_rle emits the whole
	 * output chunks as RLE and forwards its own sub-chunk tail to the
	 * words path.  capacity == length keeps the RLE chunk-aligned. */
	{
		const size_t len = (size_t)(hi - body_lo);
		return (__sm_emit_rle(e, (__sm_idx_t)body_lo, len, len));
	}
}

/*
 * Absolute shifted start of a chunk under sm_offset, computed without a
 * signed-overflow intermediate.
 *
 * sm_offset shifts every bit at position i to i + offset.  A chunk that
 * starts at src_start therefore lands at src_start + offset, which for a
 * large |offset| overflows the ssize_t used by the old `(ssize_t)src_start
 * + offset` expression even though the true value fits (the caller's
 * ERANGE / drop guards already bound the surviving range to
 * [0, SM_IDX_MAX]).  Return the shifted start as an unsigned magnitude
 * plus a sign flag: *neg is true when the start falls below bit 0 (only
 * possible for offset < 0), in which case *mag is how far below 0 it is.
 * The whole computation stays in uint64_t / ssize_t with explicit range
 * checks -- no __int128, no compiler builtins (MSVC-portable, two-file
 * style).
 */
static inline uint64_t
__sm_offset_abs_start(uint64_t src_start, ssize_t offset, bool *neg)
{
	uint64_t down;
	if (offset >= 0) {
		/* Non-negative shift.  The offset>0 ERANGE guard already
		 * proved max + offset <= SM_IDX_MAX and src_start <= max, so
		 * this uint64_t add cannot wrap. */
		*neg = false;
		return (src_start + (uint64_t)offset);
	}
	/* offset < 0: |offset| as an unsigned magnitude (SSIZE_MIN-safe). */
	down = (uint64_t)(-(offset + 1)) + 1;
	if (src_start >= down) {
		*neg = false;
		return (src_start - down);
	}
	*neg = true;
	return (down - src_start);
}

sm_t *
sm_offset(const sm_t *map, ssize_t offset)
{
	size_t count;
	size_t chunk_bytes;
	size_t cap;
	sm_t *result;
	uint8_t *p;
	size_t i;
	__sm_emitter_t em;

	__sm_check_invariants(map);
	if (map == NULL) {
		return (NULL);
	}
	if (__sm_is_small(map)) {
		/* This builds a new map anyway, so the chunk-mode copy costs
		 * no more than the result; the query paths read small maps
		 * directly instead. */
		sm_t *m = __sm_materialize(map);
		sm_t *r;
		if (m == NULL)
			return (NULL);
		r = sm_offset(m, offset);
		sm_free(m);
		if (r != NULL)
			__sm_try_demote(r);
		return (r);
	}

	/* offset == 0: just copy */
	if (offset == 0) {
		return (sm_copy(map));
	}

	count = __sm_get_chunk_count(map);
	if (count == 0) {
		return (NULL);
	}

	/* A shift that moves the top member onto SM_IDX_MAX or past it
	 * leaves the member universe [0, 2^64 - 1): ERANGE, as for any
	 * other out-of-range shift. */
	if (offset > 0) {
		uint64_t max = sm_maximum(map);
		if (max >= SM_IDX_MAX - (uint64_t)offset) {
			errno = ERANGE;
			return (NULL);
		}
	}

	/* Check if all bits would be shifted below 0 */
	if (offset < 0) {
		uint64_t max = sm_maximum(map);
		/* Compare in unsigned to avoid the (ssize_t)max cast UB when a
		 * valid map holds a bit above 2^63: the whole map is dropped
		 * iff every bit shifts below 0, i.e. max < |offset|. */
		const uint64_t neg = (uint64_t)(-(offset + 1)) + 1; /* |offset| */
		if (max < neg) {
			return (NULL); /* all bits shifted away */
		}
	}

	/* Allocate result.
	 *
	 * A shift is not a bijection on chunk boundaries: an unaligned
	 * offset splits each source chunk across two output chunks, so the
	 * result can need roughly twice the source's bytes plus a chunk of
	 * slack.  Sizing it at exactly map->m_data_used left the buffer
	 * completely full, and the coalesce pass at the end works in place
	 * on the byte stream -- with zero headroom its memmove read one
	 * chunk past the allocation (ASan heap-buffer-overflow).
	 */
	chunk_bytes = SM_SIZEOF_OVERHEAD +
	    sizeof(__sm_bitvec_t) * (SM_FLAGS_PER_INDEX + 1);
	cap = map->m_data_used * 2 + chunk_bytes;
	result = sparsemap(cap > 1024 ? cap : 1024);
	if (result == NULL) {
		return (NULL);
	}

	/* Single ordered emitter: holds at most one pending output chunk so
	 * that several source pieces landing in the same aligned output
	 * chunk are merged instead of appended twice.  Replaces the old
	 * carry buffer, which only serialised the forward-overflow case. */
	memset(&em, 0, sizeof(em));
	em.resultp = &result;
	em.pending = false;

	/* Walk source chunks */
	p = __sm_get_chunk_data(map, 0);

	for (i = 0; i < count; i++) {
		const __sm_idx_t src_start = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_t chunk;
		size_t chunk_size;
		p += SM_SIZEOF_OVERHEAD;
		__sm_chunk_init(&chunk, p);
		chunk_size = __sm_chunk_get_size(&chunk);

		if (__sm_chunk_is_rle(&chunk)) {
			const size_t rle_len =
			    __sm_chunk_rle_get_length(&chunk);
			bool neg;
			uint64_t mag;
			uint64_t clipped_start;
			size_t new_len;
			__sm_idx_t aligned_start;
			size_t rle_offset_in_chunk;

			/* RLE set bits occupy [src_start, src_start + rle_len).
			 * After the shift they occupy [start, start + rle_len)
			 * where start = src_start + offset.  Compute start as an
			 * unsigned magnitude + sign so a large |offset| cannot
			 * overflow a signed intermediate; clip the part that
			 * falls below bit 0. */
			mag = __sm_offset_abs_start(src_start, offset, &neg);
			if (neg) {
				/* Run starts mag bits below 0. */
				if (rle_len <= (size_t)mag) {
					goto next_chunk; /* wholly below 0 */
				}
				clipped_start = 0;
				new_len = rle_len - (size_t)mag;
			} else {
				clipped_start = mag;
				new_len = rle_len;
			}
			if (new_len == 0) {
				goto next_chunk;
			}

			/* Align the start to chunk boundary */
			aligned_start =
			    (__sm_idx_t)__sm_get_chunk_aligned_offset(
			        (size_t)clipped_start);
			rle_offset_in_chunk =
			    (size_t)clipped_start - aligned_start;

			if (rle_offset_in_chunk == 0) {
				/* Starts on chunk boundary, emit as pure RLE */
				size_t new_cap =
				    ((new_len + SM_CHUNK_MAX_CAPACITY - 1) /
				        SM_CHUNK_MAX_CAPACITY) *
				    SM_CHUNK_MAX_CAPACITY;
				if (new_cap < new_len) {
					new_cap = new_len;
				}
				if (!__sm_emit_rle(&em, aligned_start, new_cap,
				        new_len)) {
					sm_free(result);
					return (NULL);
				}
			} else {
				/* Emit first partial chunk as sparse */
				size_t first_chunk_bits =
				    SM_CHUNK_MAX_CAPACITY - rle_offset_in_chunk;
				__sm_bitvec_t fw[32] = { 0 };
				int fc[32] = { 0 };
				size_t last_data_slot;
				size_t bp;
				size_t bl;
				size_t remaining;
				__sm_idx_t cur_start;
				size_t s;
				if (first_chunk_bits > new_len) {
					first_chunk_bits = new_len;
				}

				/* Mark capacity for all slots up to and including the data */
				last_data_slot =
				    (rle_offset_in_chunk + first_chunk_bits +
				        SM_BITS_PER_VECTOR - 1) /
				    SM_BITS_PER_VECTOR;
				for (s = 0; s < last_data_slot && s < 32;
				     s++) {
					fc[s] = 1;
				}
				/* Set the actual bits */
				bp = rle_offset_in_chunk;
				bl = first_chunk_bits;
				while (bl > 0) {
					size_t slot = bp / SM_BITS_PER_VECTOR;
					size_t bit_in_vec =
					    bp % SM_BITS_PER_VECTOR;
					size_t can_set =
					    SM_BITS_PER_VECTOR - bit_in_vec;
					if (can_set > bl)
						can_set = bl;
					fc[slot] = 1;
					if (can_set == SM_BITS_PER_VECTOR) {
						fw[slot] = ~(__sm_bitvec_t)0;
					} else {
						fw[slot] |= (((__sm_bitvec_t)1
						                 << can_set) -
						                1)
						    << bit_in_vec;
					}
					bp += can_set;
					bl -= can_set;
				}

				if (!__sm_emit_words(&em, aligned_start, fw, fc)) {
					sm_free(result);
					return (NULL);
				}

				remaining = new_len - first_chunk_bits;
				cur_start =
				    aligned_start + SM_CHUNK_MAX_CAPACITY;

				/* Emit middle RLE for full chunks */
				if (remaining >= SM_CHUNK_MAX_CAPACITY) {
					size_t rle_mid =
					    (remaining /
					        SM_CHUNK_MAX_CAPACITY) *
					    SM_CHUNK_MAX_CAPACITY;
					if (!__sm_emit_rle(&em, cur_start,
					        rle_mid, rle_mid)) {
						sm_free(result);
						return (NULL);
					}
					cur_start += (__sm_idx_t)rle_mid;
					remaining -= rle_mid;
				}

				/* Emit last partial chunk */
				if (remaining > 0) {
					__sm_bitvec_t lw[32] = { 0 };
					int lc[32] = { 0 };
					size_t lbit = 0, lrem = remaining;
					while (lrem > 0) {
						size_t slot =
						    lbit / SM_BITS_PER_VECTOR;
						size_t can_set =
						    SM_BITS_PER_VECTOR;
						if (can_set > lrem)
							can_set = lrem;
						lc[slot] = 1;
						if (can_set ==
						    SM_BITS_PER_VECTOR) {
							lw[slot] =
							    ~(__sm_bitvec_t)0;
						} else {
							lw[slot] =
							    ((__sm_bitvec_t)1
							        << can_set) -
							    1;
						}
						lbit += can_set;
						lrem -= can_set;
					}
					if (!__sm_emit_words(&em, cur_start, lw,
					        lc)) {
						sm_free(result);
						return (NULL);
					}
				}
			}
		} else {
			/* Sparse chunk: expand to 32 words, compute final absolute positions,
         place into correct output chunk(s). */
			__sm_bitvec_t words[32];
			int cf[32];
			bool neg;
			uint64_t mag;
			ssize_t intra_shift;
			uint64_t out_aligned;
			__sm_bitvec_t main_words[32] = { 0 };
			int main_cap[32] = { 0 };
			__sm_bitvec_t overflow_words[32] = { 0 };
			int overflow_cap[32] = { 0 };
			bool has_overflow = false;
			int ow;
			__sm_expand_sparse_chunk(&chunk, words, cf);

			/* Each bit at absolute position src_start + slot*64 + bit_offset
         maps to src_start + offset + slot*64 + bit_offset in the output.

         The output chunk aligned start = align(src_start + offset).
         The intra-chunk shift = (src_start + offset) - aligned_start.

         If intra >= 0: right-shift within the 32-word array, overflow to carry.
         If intra < 0 (new start negative): left-shift, dropping low bits. */

			mag = __sm_offset_abs_start(src_start, offset, &neg);

			/* Compute aligned output chunk start and intra-chunk shift.
			 * All arithmetic is unsigned; intra_shift for the
			 * non-negative case is a within-chunk remainder (0 ..
			 * SM_CHUNK_MAX_CAPACITY-1), so it fits ssize_t with room to
			 * spare.  A start below bit 0 (neg) becomes a left-shift by
			 * `mag` bits, dropping the low bits. */
			if (!neg) {
				const uint64_t oa =
				    __sm_get_chunk_aligned_offset((size_t)mag);
				out_aligned = oa;
				intra_shift = (ssize_t)(mag - oa);
			} else {
				/* start < 0: surviving bits begin at 0, low `mag`
				 * bits drop.  A drop of a whole source chunk
				 * (mag >= SM_CHUNK_MAX_CAPACITY bits) leaves
				 * nothing.  Otherwise represent it as a negative
				 * intra_shift whose magnitude is the drop amount
				 * (< 2048, so it fits ssize_t). */
				out_aligned = 0;
				if (mag >= SM_CHUNK_MAX_CAPACITY) {
					goto next_chunk;
				}
				intra_shift = -(ssize_t)mag;
			}

			if (intra_shift >= 0) {
				/* Right-shift by intra_shift bits */
				size_t word_shift =
				    (size_t)intra_shift / SM_BITS_PER_VECTOR;
				size_t bit_rem =
				    (size_t)intra_shift % SM_BITS_PER_VECTOR;
				int w;
				size_t wz;

				for (w = 31; w >= 0; w--) {
					size_t dst;
					if (!cf[w] && words[w] == 0)
						continue;

					dst = (size_t)w + word_shift;
					if (bit_rem == 0) {
						if (dst < 32) {
							main_words[dst] |=
							    words[w];
							main_cap[dst] = 1;
						} else if (dst < 64) {
							overflow_words[dst -
							    32] |= words[w];
							overflow_cap[dst - 32] =
							    1;
						}
					} else {
						__sm_bitvec_t lo = words[w]
						    << bit_rem;
						__sm_bitvec_t hi = words[w] >>
						    (SM_BITS_PER_VECTOR -
						        bit_rem);
						size_t dst1;

						if (dst < 32) {
							main_words[dst] |= lo;
							main_cap[dst] = 1;
						} else if (dst < 64) {
							overflow_words[dst -
							    32] |= lo;
							overflow_cap[dst - 32] =
							    1;
						}

						dst1 = dst + 1;
						if (dst1 < 32) {
							main_words[dst1] |= hi;
							main_cap[dst1] = 1;
						} else if (dst1 < 64) {
							overflow_words[dst1 -
							    32] |= hi;
							overflow_cap[dst1 -
							    32] = 1;
						}
					}
				}

				/* Mark shifted-in zero slots as capacity */
				for (wz = 0; wz < word_shift && wz < 32;
				     wz++) {
					main_cap[wz] = 1;
				}
			} else {
				/* intra_shift < 0: left-shift by |intra_shift| bits (dropping low bits) */
				size_t drop = (size_t)(-intra_shift);
				size_t word_drop = drop / SM_BITS_PER_VECTOR;
				size_t bit_drop = drop % SM_BITS_PER_VECTOR;
				size_t w;

				for (w = 0; w < 32; w++) {
					size_t src_w = w + word_drop;
					if (src_w >= 32)
						break;
					main_cap[w] = 1;
					if (bit_drop == 0) {
						main_words[w] = words[src_w];
					} else {
						main_words[w] =
						    words[src_w] >> bit_drop;
						if (src_w + 1 < 32) {
							main_words[w] |=
							    words[src_w + 1]
							    << (SM_BITS_PER_VECTOR -
							           bit_drop);
						}
					}
				}
			}

			/* Emit the main chunk, then any overflow into the
			 * next one.  Both go through the ordered emitter, so a
			 * chunk that another source piece also targets is
			 * merged rather than appended a second time. */
			if (!__sm_emit_words(&em, (__sm_idx_t)out_aligned,
			        main_words, main_cap)) {
				sm_free(result);
				return (NULL);
			}

			for (ow = 0; ow < (int)SM_FLAGS_PER_INDEX; ow++) {
				if (overflow_cap[ow] && overflow_words[ow] != 0) {
					has_overflow = true;
					break;
				}
			}
			if (has_overflow) {
				if (!__sm_emit_words(&em,
				        (__sm_idx_t)out_aligned +
				            SM_CHUNK_MAX_CAPACITY,
				        overflow_words, overflow_cap)) {
					sm_free(result);
					return (NULL);
				}
			}
		}

	next_chunk:
		p += chunk_size;
	}

	/* Flush the last pending output chunk. */
	if (!__sm_emit_flush(&em)) {
		sm_free(result);
		return (NULL);
	}
	result = *em.resultp;

	/* If no chunks were added, return NULL */
	if (__sm_get_chunk_count(result) == 0) {
		sm_free(result);
		return (NULL);
	}

	/* Coalesce adjacent chunks where possible */
	__sm_coalesce_map(result);

	return (result);
}

/* -------------------------------------------------------------------
 * Predicates and member-by-member iteration
 * ------------------------------------------------------------------- */

bool
sm_is_empty(const sm_t *map)
{
	if (map == NULL) {
		return (true);
	}
	if (__sm_is_small(map)) {
		return (__sm_small_is_empty(map));
	}
	__sm_check_invariants(map);
	return (__sm_get_chunk_count(map) == 0);
}

/*
 * Iterate set bits in `chunk` (anchored at absolute `start`),
 * starting strictly after `lower_excl`.  Returns the first set bit
 * found, or SM_IDX_MAX if none.  Pass UINT64_MAX as lower_excl to
 * mean "start before bit 0" (return the first bit at or after start).
 */
static __sm_idx_t
__sm_chunk_next_set(const __sm_chunk_t *chunk, uint64_t start,
    uint64_t lower_excl)
{
	size_t v;
	if (__sm_chunk_is_rle(chunk)) {
		const size_t length = __sm_chunk_rle_get_length(chunk);
		uint64_t run_lo;
		uint64_t run_hi;
		if (length == 0) {
			return (SM_IDX_MAX);
		}
		run_lo = start;
		run_hi = start + length - 1;
		if (lower_excl != UINT64_MAX && lower_excl >= run_hi) {
			return (SM_IDX_MAX);
		}
		if (lower_excl == UINT64_MAX || lower_excl < run_lo) {
			return (run_lo);
		}
		return (lower_excl + 1);
	}

	for (v = 0; v < SM_FLAGS_PER_INDEX; v++) {
		const uint64_t vec_lo = start + v * SM_BITS_PER_VECTOR;
		const uint64_t vec_hi = vec_lo + SM_BITS_PER_VECTOR - 1;
		const size_t flags =
		    SM_CHUNK_GET_FLAGS(chunk->m_data[0], v);
		__sm_bitvec_t w;
		uint64_t skip = 0;
		__sm_bitvec_t masked;
		if (lower_excl != UINT64_MAX && vec_hi <= lower_excl) {
			continue;
		}
		if (flags == SM_PAYLOAD_NONE || flags == SM_PAYLOAD_ZEROS) {
			continue;
		}
		if (flags == SM_PAYLOAD_ONES) {
			if (lower_excl == UINT64_MAX || lower_excl < vec_lo) {
				return (vec_lo);
			}
			return (lower_excl + 1);
		}
		/* SM_PAYLOAD_MIXED: scan the payload word for a 1-bit > lower_excl. */
		w = chunk->m_data[1 + __sm_chunk_get_position(chunk, v)];
		if (lower_excl != UINT64_MAX && lower_excl >= vec_lo) {
			skip = lower_excl - vec_lo + 1;
			if (skip >= SM_BITS_PER_VECTOR)
				continue;
		}
		masked = w & (~(__sm_bitvec_t)0 << skip);
		if (masked == 0) {
			continue;
		}
		return (vec_lo + (uint64_t)SM_CTZ64(masked));
	}
	return (SM_IDX_MAX);
}

/*
 * Iterate set bits in `chunk` (anchored at absolute `start`),
 * looking for the highest set bit strictly less than `upper_excl`.
 */
static __sm_idx_t
__sm_chunk_prev_set(const __sm_chunk_t *chunk, uint64_t start,
    uint64_t upper_excl)
{
	ssize_t v;
	if (__sm_chunk_is_rle(chunk)) {
		const size_t length = __sm_chunk_rle_get_length(chunk);
		uint64_t run_hi;
		if (length == 0 || upper_excl <= start) {
			return (SM_IDX_MAX);
		}
		run_hi = start + length - 1;
		return (upper_excl - 1 < run_hi ? upper_excl - 1 : run_hi);
	}

	for (v = SM_FLAGS_PER_INDEX - 1; v >= 0; v--) {
		const uint64_t vec_lo =
		    start + (uint64_t)v * SM_BITS_PER_VECTOR;
		const size_t flags =
		    SM_CHUNK_GET_FLAGS(chunk->m_data[0], (size_t)v);
		const uint64_t vec_hi = vec_lo + SM_BITS_PER_VECTOR - 1;
		__sm_bitvec_t w;
		if (vec_lo >= upper_excl) {
			continue;
		}
		if (flags == SM_PAYLOAD_NONE || flags == SM_PAYLOAD_ZEROS) {
			continue;
		}
		if (flags == SM_PAYLOAD_ONES) {
			return (
			    upper_excl - 1 < vec_hi ? upper_excl - 1 : vec_hi);
		}
		/* SM_PAYLOAD_MIXED. */
		w = chunk
		        ->m_data[1 +
		            __sm_chunk_get_position(chunk, (size_t)v)];
		if (upper_excl - 1 < vec_hi) {
			const uint64_t bits_to_keep = upper_excl - vec_lo;
			if (bits_to_keep == 0)
				continue;
			w &= (~(__sm_bitvec_t)0) >>
			    (SM_BITS_PER_VECTOR - bits_to_keep);
		}
		if (w == 0)
			continue;
		return (vec_lo +
		    (uint64_t)(SM_BITS_PER_VECTOR - 1 - (size_t)SM_CLZ64(w)));
	}
	return (SM_IDX_MAX);
}

uint64_t
sm_next_member(const sm_t *map, uint64_t prev_idx, sm_cursor_t *cur)
{
	if (map == NULL)
		return (SM_IDX_MAX);
	if (__sm_is_small(map)) {
		/* First set bit strictly greater than prev_idx (SM_IDX_MAX
		 * means "from the start"). */
		const __sm_bitvec_unaligned_t *words = __sm_small_words(map);
		const size_t n = __sm_small_nwords(map);
		const uint64_t from = (prev_idx == SM_IDX_MAX) ? 0
		                                               : prev_idx + 1;
		size_t w;
		uint64_t word;
		if (prev_idx != SM_IDX_MAX &&
		    prev_idx >= (uint64_t)n * 64)
			return (SM_IDX_MAX);
		w = (size_t)(from / 64);
		if (w >= n)
			return (SM_IDX_MAX);
		word = words[w] & (~(uint64_t)0 << (from % 64));
		for (;;) {
			if (word != 0)
				return ((uint64_t)w * 64 +
				    (uint64_t)SM_CTZ64(word));
			if (++w >= n)
				return (SM_IDX_MAX);
			word = words[w];
		}
	}
	__sm_check_invariants(map);
	{
		const size_t count = __sm_get_chunk_count(map);
		uint8_t *base;
		uint8_t *p;
		size_t stream_end;
		if (count == 0)
			return (SM_IDX_MAX);

		base = __sm_get_chunk_data(map, 0);
		p = base;
		stream_end = map->m_data_used - SM_SIZEOF_OVERHEAD;

		/*
		 * Cursor fast-path.  Sequential forward iteration
		 *   while ((i = sm_next_member(map, i, &c)) != SM_IDX_MAX) ...
		 * is the dominant scan-side hot path.  Without a cursor each
		 * call walks from chunk 0 -- O(N) per call, O(N^2) per scan.
		 * Resume from the cached chunk when prev_idx is not earlier than
		 * that chunk's start, after checking that the word at the cached
		 * offset is the start we recorded, as __sm_get_chunk_offset does.
		 * Through 5.8.4 this resumed unchecked, so a cursor left at a
		 * shifted offset walked from the middle of a chunk.
		 */
		if (prev_idx != SM_IDX_MAX && cur != NULL &&
		    cur->offset != SIZE_MAX &&
		    cur->offset + sizeof(__sm_idx_t) <= stream_end &&
		    cur->start_idx <= prev_idx &&
		    __sm_load_idx(base + cur->offset) == cur->start_idx) {
			p = base + cur->offset;
		}

		while ((size_t)(p - base) < stream_end) {
			const __sm_idx_t start =
			    __sm_load_idx((const uint8_t *)p);
			__sm_chunk_t chunk;
			size_t cap;
			uint64_t hit;
			__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
			cap = __sm_chunk_get_capacity(&chunk);
			/* Skip chunks entirely below the lower bound. */
			if (prev_idx != SM_IDX_MAX &&
			    __sm_end(start, cap - 1) <= prev_idx) {
				p += SM_SIZEOF_OVERHEAD +
				    __sm_chunk_get_size(&chunk);
				continue;
			}
			hit = __sm_chunk_next_set(&chunk, start, prev_idx);
			if (hit != SM_IDX_MAX) {
				if (cur != NULL) {
					cur->offset = (size_t)(p - base);
					cur->start_idx = start;
				}
				return (hit);
			}
			p += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		}
		return (SM_IDX_MAX);
	}
}

/*
 * The chunk that immediately precedes the chunk at `last`, found by a
 * walk from chunk 0 (a walk may start only there or at a verified cursor
 * offset, and cur->prev_offset is never trusted).  *before receives the
 * chunk preceding the result, or NULL.  `last` must be greater than
 * `base`.  If `last` is not a chunk start (a stale cursor whose offset
 * held a matching payload word), the walk stops at the chunk that
 * contains it, so the result is always a real chunk and the loop always
 * ends: every step advances by at least one chunk header.
 */
static uint8_t *
__sm_chunk_before(uint8_t *base, uint8_t *last, uint8_t **before)
{
	uint8_t *q = base;
	*before = NULL;
	for (;;) {
		__sm_chunk_t tmp;
		uint8_t *next;
		__sm_chunk_init(&tmp, q + SM_SIZEOF_OVERHEAD);
		next = q + SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&tmp);
		if (next >= last) {
			return (q);
		}
		*before = q;
		q = next;
	}
}

/*
 * Reverse lookup on a chunk-mode map: the highest set bit strictly below
 * upper_excl, or SM_IDX_MAX.
 *
 * The answer lies in the last chunk that starts below upper_excl, unless
 * that chunk has no member below the bound; then it lies in an earlier
 * chunk.  The forward walk that finds the last chunk starts at chunk 0,
 * or at the cursor's chunk when the start word stored at cur->offset
 * equals cur->start_idx and that chunk starts below upper_excl (the same
 * check sm_next_member makes).  The walk remembers the chunk it passed
 * just before the last one, so one step back costs nothing; a step back
 * past a chunk the walk did not pass (the cursor's own chunk, or an
 * empty chunk) walks from chunk 0 again.  The chunk holding the answer
 * is recorded in the cursor, so a descending scan resumes in place while
 * it stays inside one chunk.
 */
static uint64_t
__sm_chunks_prev_member(const sm_t *map, uint64_t upper_excl,
    sm_cursor_t *cur)
{
	uint8_t *base;
	uint8_t *p;
	uint8_t *last = NULL;
	uint8_t *before = NULL;
	size_t stream_end;
	if (__sm_get_chunk_count(map) == 0) {
		return (SM_IDX_MAX);
	}
	base = __sm_get_chunk_data(map, 0);
	p = base;
	stream_end = map->m_data_used - SM_SIZEOF_OVERHEAD;

	/* Resume at the cursor's chunk only after checking its start word. */
	if (cur != NULL && cur->offset != SIZE_MAX &&
	    cur->offset + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t) <=
	        stream_end &&
	    cur->start_idx < upper_excl &&
	    __sm_load_idx(base + cur->offset) == cur->start_idx) {
		p = base + cur->offset;
	}

	/* Find the last chunk that starts below upper_excl.  Every chunk of
	 * a valid map has its start and descriptor inside the stream; the
	 * bound only matters for a stale cursor. */
	while ((size_t)(p - base) + SM_SIZEOF_OVERHEAD +
	        sizeof(__sm_bitvec_t) <= stream_end) {
		__sm_chunk_t tmp;
		if (__sm_load_idx((const uint8_t *)p) >= upper_excl) {
			break;
		}
		before = last;
		last = p;
		__sm_chunk_init(&tmp, p + SM_SIZEOF_OVERHEAD);
		p += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&tmp);
	}
	if (last == NULL) {
		return (SM_IDX_MAX);
	}

	/* Step back chunk by chunk until one has a member below the bound. */
	for (;;) {
		const __sm_idx_t start = __sm_load_idx((const uint8_t *)last);
		__sm_chunk_t chunk;
		uint64_t hit;
		__sm_chunk_init(&chunk, last + SM_SIZEOF_OVERHEAD);
		hit = __sm_chunk_prev_set(&chunk, start, upper_excl);
		if (hit != SM_IDX_MAX) {
			if (cur != NULL) {
				cur->offset = (size_t)(last - base);
				cur->start_idx = start;
				cur->prev_offset = (before == NULL) ? SIZE_MAX :
				    (size_t)(before - base);
			}
			return (hit);
		}
		if (last == base) {
			return (SM_IDX_MAX);
		}
		if (before != NULL) {
			last = before;
			before = NULL;
		} else {
			last = __sm_chunk_before(base, last, &before);
		}
	}
}

uint64_t
sm_prev_member(const sm_t *map, uint64_t prev_idx, sm_cursor_t *cur)
{
	if (map == NULL)
		return (SM_IDX_MAX);
	if (__sm_is_small(map)) {
		/* Highest set bit strictly less than prev_idx (SM_IDX_MAX
		 * means "from the end"). */
		const __sm_bitvec_unaligned_t *words = __sm_small_words(map);
		const size_t n = __sm_small_nwords(map);
		uint64_t upper_excl;
		uint64_t last;
		size_t w;
		uint64_t word;
		if (n == 0)
			return (SM_IDX_MAX);
		upper_excl =
		    (prev_idx == SM_IDX_MAX) ? (uint64_t)n * 64 : prev_idx;
		if (upper_excl == 0)
			return (SM_IDX_MAX);
		last = upper_excl - 1;
		if (last >= (uint64_t)n * 64)
			last = (uint64_t)n * 64 - 1;
		w = (size_t)(last / 64);
		word = words[w] & (~(uint64_t)0 >> (63 - (last % 64)));
		for (;;) {
			if (word != 0)
				return ((uint64_t)w * 64 +
				    (63 - (uint64_t)SM_CLZ64(word)));
			if (w == 0)
				return (SM_IDX_MAX);
			w--;
			word = words[w];
		}
	}
	__sm_check_invariants(map);
	/* SM_IDX_MAX as input means "start past the end". */
	return (__sm_chunks_prev_member(map,
	    (prev_idx == SM_IDX_MAX) ? UINT64_MAX : prev_idx, cur));
}

/* Defined with the run iterator below. */
static bool __sm_run_pair_any(const sm_t *a, const sm_t *b, bool want_shared);

bool
sm_is_subset(const sm_t *a, const sm_t *b)
{
	return (!__sm_run_pair_any(a, b, false));
}

bool
sm_is_superset(const sm_t *a, const sm_t *b)
{
	return (sm_is_subset(b, a));
}

bool
sm_overlap(const sm_t *a, const sm_t *b)
{
	return (__sm_run_pair_any(a, b, true));
}

sm_membership_t
sm_membership(const sm_t *map)
{
	uint64_t first, second;
	if (map == NULL || sm_is_empty(map))
		return (SM_EMPTY);
	first = sm_next_member(map, SM_IDX_MAX, NULL);
	if (first == SM_IDX_MAX)
		return (SM_EMPTY);
	second = sm_next_member(map, first, NULL);
	return ((second == SM_IDX_MAX) ? SM_SINGLETON : SM_MULTIPLE);
}

uint64_t
sm_singleton_member(const sm_t *map)
{
	uint64_t first, second;
	if (map == NULL || sm_is_empty(map))
		return (SM_IDX_MAX);
	first = sm_next_member(map, SM_IDX_MAX, NULL);
	if (first == SM_IDX_MAX)
		return (SM_IDX_MAX);
	second = sm_next_member(map, first, NULL);
	return ((second == SM_IDX_MAX) ? first : SM_IDX_MAX);
}

/* -------------------------------------------------------------------
 * Cardinality without allocation, bulk add, array conversion
 * ------------------------------------------------------------------- */

/*
 * Maximal-run iterator.
 *
 * The set-algebra and hashing helpers below used to walk bit-by-bit via
 * sm_next_member, making them O(cardinality): a single 24-byte RLE
 * chunk declaring a 2^31-bit run turned sm_xor / sm_hash / the
 * *_cardinality family / sm_jaccard_index / sm_extract_range into
 * multi-second (or, for sm_split, non-terminating) loops on an
 * attacker-sized input.
 *
 * This iterator instead yields half-open runs [lo, hi) of set bits, so
 * its cost tracks the ENCODED size: an RLE chunk is one run no matter
 * how long, and a sparse chunk yields at most a chunk's worth of runs
 * (<= 2048 bits, physically present).
 *
 * Runs are MAXIMAL and CANONICAL: __sm_run_next coalesces any two
 * adjacent runs whose spans touch (this run's hi == the next run's
 * lo), including across the per-chunk run-list seam and across chunk
 * boundaries.  This is required for correctness, not just tidiness:
 * the SAME logical set can be stored with a contiguous range
 * straddling a 2048-aligned chunk boundary (e.g. sm_union stitching
 * two split halves back together, or an RLE run abutting the next
 * chunk) OR entirely within a single chunk.  Without seam-coalescing
 * those two encodings decompose into DIFFERENT run sequences
 * ([.,2048)+[2048,.) vs one run), which made sm_equals / sm_hash /
 * sm_compare -- all of which require the decomposition to be canonical
 * -- disagree for logically-equal maps.  Coalescing stays O(chunks):
 * __sm_run_next_raw yields each physically-present run exactly once
 * and __sm_run_next only extends across a seam when the runs actually
 * abut, so a 2^31-bit RLE run is still a single yielded run.
 */
typedef struct {
	const sm_t *map;
	size_t count;      /* total chunk count */
	size_t idx;        /* next chunk ordinal to decode */
	uint8_t *p;        /* cursor into the chunk stream */
	/* Runs decoded from the current chunk, not yet yielded.  A sparse
	 * chunk with an alternating bit pattern is the worst case:
	 * SM_CHUNK_MAX_CAPACITY / 2 single-bit runs, so size for that plus
	 * one. */
	uint64_t run_lo[SM_CHUNK_MAX_CAPACITY / 2 + 1];
	uint64_t run_hi[SM_CHUNK_MAX_CAPACITY / 2 + 1];
	size_t nruns;
	size_t next_run;
	/* One-run lookahead for seam-coalescing in __sm_run_next: the first
	 * raw run that did NOT abut the run just yielded, held for the next
	 * call so no run is dropped. */
	bool have_peek;
	uint64_t peek_lo;
	uint64_t peek_hi;
} __sm_run_iter_t;

/*
 * Append the runs of set bits of one 64-bit word to the run list, where
 * bit b of the word is absolute index base + b.  A run that begins at
 * bit 0 extends the open run when that run ends exactly at base, so runs
 * stay maximal across words.  Each run of ones costs two count-trailing-
 * zeros steps, not one step per bit.
 *
 * NB: run_lo/run_hi must have room for 32 more runs (a word holds at most
 * 32 maximal runs).
 */
static void
__sm_run_append_word(uint64_t *run_lo, uint64_t *run_hi, size_t *nruns,
    bool *open, uint64_t *cur_lo, uint64_t *cur_hi, uint64_t base,
    uint64_t word)
{
	unsigned int b = 0;

	while (word != 0) {
		const unsigned int lo = (unsigned int)SM_CTZ64(word);
		unsigned int len;
		uint64_t rest;

		word >>= lo;
		b += lo;
		/* word now begins with a run of ones; its length is the
		 * trailing-zero count of the complement (64 when all set). */
		rest = ~word;
		len = rest == 0 ? 64 - b : (unsigned int)SM_CTZ64(rest);
		if (*open && *cur_hi == base + b) {
			*cur_hi = base + b + len;
		} else {
			if (*open) {
				run_lo[*nruns] = *cur_lo;
				run_hi[(*nruns)++] = *cur_hi;
			}
			*cur_lo = base + b;
			*cur_hi = base + b + len;
			*open = true;
		}
		if (b + len >= 64) {
			break;
		}
		word >>= len;
		b += len;
	}
}

static void
__sm_run_iter_init(__sm_run_iter_t *it, const sm_t *map)
{
	memset(it, 0, sizeof(*it));
	it->map = map;
	if (map == NULL || sm_is_empty(map)) {
		it->count = 0;
		return;
	}
	if (__sm_is_small(map)) {
		/* Decode the whole small map into the run buffer up front and
		 * leave count == 0 so __sm_run_next just drains it.  A small
		 * map spans < SM_SMALL_MAX_BITS (<= 1024) bits, whose worst
		 * case (alternating) is <= 512 runs -- well within the buffer.
		 * run_hi is exclusive here, matching __sm_run_decode_chunk. */
		const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
		const size_t n = __sm_small_nwords(map);
		bool open = false;
		uint64_t cur_lo = 0, cur_hi = 0;
		size_t i;
		it->count = 0;
		it->nruns = 0;
		it->next_run = 0;
		for (i = 0; i < n; i++) {
			__sm_run_append_word(it->run_lo, it->run_hi, &it->nruns,
			    &open, &cur_lo, &cur_hi, (uint64_t)i * 64, w[i]);
		}
		if (open) {
			it->run_lo[it->nruns] = cur_lo;
			it->run_hi[it->nruns++] = cur_hi;
		}
		return;
	}
	it->count = __sm_get_chunk_count(map);
	it->p = __sm_get_chunk_data(map, 0);
}

/*
 * Decompose one chunk (the one at it->p) into its runs, absolute bit
 * indices, into it->run_lo/run_hi.
 */
static void
__sm_run_decode_chunk(__sm_run_iter_t *it, __sm_idx_t start)
{
	__sm_chunk_t chunk;
	__sm_bitvec_t desc;
	size_t pos = 1; /* payload-word cursor for MIXED slots */
	bool open = false;
	uint64_t cur_lo = 0, cur_hi = 0;
	size_t v;
	__sm_chunk_init(&chunk, it->p + SM_SIZEOF_OVERHEAD);
	it->nruns = 0;
	it->next_run = 0;

	if (__sm_chunk_is_rle(&chunk)) {
		const size_t len = __sm_chunk_rle_get_length(&chunk);
		if (len > 0) {
			it->run_lo[0] = start;
			it->run_hi[0] = start + len;
			it->nruns = 1;
		}
		return;
	}

	/* Sparse: walk the 32 flags, coalescing adjacent set bits.  ONES is
	 * a full 64-bit run; MIXED decodes its payload word bit-by-bit
	 * (bounded, 64 bits); ZEROS / NONE break any open run. */
	desc = chunk.m_data[0];
	for (v = 0; v < SM_FLAGS_PER_INDEX; v++) {
		const size_t flags = SM_CHUNK_GET_FLAGS(desc, v);
		const uint64_t base = start + (uint64_t)v * SM_BITS_PER_VECTOR;
		if (flags == SM_PAYLOAD_ONES) {
			if (open && cur_hi == base) {
				cur_hi = base + SM_BITS_PER_VECTOR;
			} else {
				if (open) {
					it->run_lo[it->nruns] = cur_lo;
					it->run_hi[it->nruns++] = cur_hi;
				}
				cur_lo = base;
				cur_hi = base + SM_BITS_PER_VECTOR;
				open = true;
			}
		} else if (flags == SM_PAYLOAD_MIXED) {
			const __sm_bitvec_t w = chunk.m_data[pos++];
			__sm_run_append_word(it->run_lo, it->run_hi, &it->nruns,
			    &open, &cur_lo, &cur_hi, base, w);
		} else {
			/* ZEROS / NONE: a gap ends any open run. */
			if (open) {
				it->run_lo[it->nruns] = cur_lo;
				it->run_hi[it->nruns++] = cur_hi;
				open = false;
			}
		}
	}
	if (open) {
		it->run_lo[it->nruns] = cur_lo;
		it->run_hi[it->nruns++] = cur_hi;
	}
}

/*
 * Yield the next physically-present run, exactly as decoded (per-chunk,
 * NOT coalesced across seams).  Returns false when exhausted.  This is
 * the raw producer; __sm_run_next layers seam-coalescing on top.
 */
static bool
__sm_run_next_raw(__sm_run_iter_t *it, uint64_t *lo, uint64_t *hi)
{
	for (;;) {
		/* Drain runs already decoded from the current chunk. */
		if (it->next_run < it->nruns) {
			*lo = it->run_lo[it->next_run];
			*hi = it->run_hi[it->next_run];
			it->next_run++;
			return (true);
		}
		/* Current chunk exhausted; decode the next one. */
		if (it->idx >= it->count) {
			return (false);
		}
		{
			const __sm_idx_t start =
			    __sm_load_idx((const uint8_t *)it->p);
			__sm_chunk_t chunk;
			size_t chunk_bytes;
			__sm_chunk_init(&chunk, it->p + SM_SIZEOF_OVERHEAD);
			chunk_bytes =
			    SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
			__sm_run_decode_chunk(it, start);
			it->p += chunk_bytes;
			it->idx++;
		}
		/* loop back to drain the freshly-decoded run list */
	}
}

/*
 * Yield the next MAXIMAL run.  Returns false when exhausted.
 *
 * Coalesces adjacent raw runs: once the current run [lo, hi) is in
 * hand, keep pulling the next raw run and, while it begins exactly
 * where the accumulated run ends (raw_lo == hi), absorb it by advancing
 * hi.  The first raw run that does NOT abut is stashed in the iterator
 * (it->have_peek) and returned on the next call, so nothing is dropped
 * and each raw run is examined once.  Raw runs are ascending and
 * disjoint within a map (per-chunk decode is ordered; chunks are
 * ordered), so a peeked run with raw_lo > hi genuinely starts a new
 * maximal run.  Cost stays O(raw runs) = O(chunks + physical sparse
 * runs); a giant RLE run is one raw run and one yielded run.
 */
static bool
__sm_run_next(__sm_run_iter_t *it, uint64_t *lo, uint64_t *hi)
{
	uint64_t cur_lo, cur_hi;
	if (it->have_peek) {
		cur_lo = it->peek_lo;
		cur_hi = it->peek_hi;
		it->have_peek = false;
	} else if (!__sm_run_next_raw(it, &cur_lo, &cur_hi)) {
		return (false);
	}
	for (;;) {
		uint64_t nlo, nhi;
		if (!__sm_run_next_raw(it, &nlo, &nhi)) {
			break; /* no more raw runs; current run is final */
		}
		if (nlo == cur_hi) {
			cur_hi = nhi; /* abuts: absorb and keep extending */
			continue;
		}
		/* Does not abut: stash for the next call and stop. */
		it->peek_lo = nlo;
		it->peek_hi = nhi;
		it->have_peek = true;
		break;
	}
	*lo = cur_lo;
	*hi = cur_hi;
	return (true);
}

/*
 * The cardinality / set-algebra / hashing helpers below walk maps
 * run-by-run (see __sm_run_iter_t) rather than bit-by-bit, so their
 * cost tracks the encoded size, not the popcount.  A 2^31-bit RLE run
 * is a single run.
 */

/*
 * A forward walk over a map's chunks for the window-wise counts below.
 * Each step exposes one chunk as either an RLE run [lo, lo + len) or a
 * sparse chunk at `lo` whose 32 words can be read with
 * __sm_wwalk_word().  Small-set maps are presented as one sparse window
 * at 0 holding their words.  Only __sm_pair_inter_count() uses it.
 */
typedef struct {
	const uint8_t *p;      /* next chunk in the stream */
	size_t left;           /* chunks not yet visited */
	bool rle;              /* current chunk is an RLE run */
	uint64_t lo;           /* current chunk start */
	uint64_t len;          /* RLE: set bits from lo */
	__sm_bitvec_t desc;    /* sparse: the descriptor */
	const uint8_t *words;  /* sparse: first payload word */
	const __sm_bitvec_unaligned_t *small; /* small-set words, or NULL */
	size_t nsmall;
} __sm_wwalk_t;

/* Load the chunk at w->p into w, or return false at the end. */
static bool
__sm_wwalk_next(__sm_wwalk_t *w)
{
	__sm_chunk_t chunk;

	if (w->left == 0) {
		return (false);
	}
	w->left--;
	w->lo = __sm_load_idx(w->p);
	__sm_chunk_init(&chunk, (uint8_t *)(uintptr_t)(w->p + SM_SIZEOF_OVERHEAD));
	w->rle = __sm_chunk_is_rle(&chunk);
	if (w->rle) {
		w->len = __sm_chunk_rle_get_length(&chunk);
	} else {
		w->desc = chunk.m_data[0];
		w->words = w->p + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t);
	}
	w->p += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
	return (true);
}

/* Position w on the first chunk of map; false when it has none. */
static bool
__sm_wwalk_init(__sm_wwalk_t *w, const sm_t *map)
{
	memset(w, 0, sizeof(*w));
	if (map == NULL || sm_is_empty(map)) {
		return (false);
	}
	if (__sm_is_small(map)) {
		w->small = __sm_small_words(map);
		w->nsmall = __sm_small_nwords(map);
		w->lo = 0;
		return (true);
	}
	w->left = __sm_get_chunk_count(map);
	w->p = __sm_get_chunk_data(map, 0);
	return (__sm_wwalk_next(w));
}

/* Word v (0..31) of the current sparse window. */
static __sm_bitvec_t
__sm_wwalk_word(const __sm_wwalk_t *w, size_t v)
{
	if (w->small != NULL) {
		return (v < w->nsmall ? w->small[v] : 0);
	}
	switch (SM_CHUNK_GET_FLAGS(w->desc, v)) {
	case SM_PAYLOAD_ONES:
		return (~(__sm_bitvec_t)0);
	case SM_PAYLOAD_MIXED: {
		const __sm_bitvec_t below =
		    __sm_desc_mixed_mask(w->desc) &
		    ((((__sm_bitvec_t)1) << (2 * v)) - 1);
		__sm_bitvec_t word;
		memcpy(&word, w->words + sizeof(word) *
		    (size_t)SM_POPCOUNT64(below), sizeof(word));
		return (word);
	}
	default:
		return (0);
	}
}

/* Set bits of the current sparse window below rel (0..2048). */
static uint64_t
__sm_wwalk_count_below(const __sm_wwalk_t *w, uint64_t rel)
{
	uint64_t n = 0;
	size_t v;
	for (v = 0; v < SM_FLAGS_PER_INDEX && (uint64_t)v * 64 < rel; v++) {
		__sm_bitvec_t word = __sm_wwalk_word(w, v);
		if (rel - (uint64_t)v * 64 < 64) {
			word &= (((__sm_bitvec_t)1) << (rel - (uint64_t)v * 64)) - 1;
		}
		n += (uint64_t)SM_POPCOUNT64(word);
	}
	return (n);
}

/* Set bits of the current sparse window in [rel_lo, rel_hi). */
static uint64_t
__sm_wwalk_count_range(const __sm_wwalk_t *w, uint64_t rel_lo,
    uint64_t rel_hi)
{
	return (__sm_wwalk_count_below(w, rel_hi) -
	    __sm_wwalk_count_below(w, rel_lo));
}

static void __sm_run_pair_counts(const sm_t *a, const sm_t *b, uint64_t *cnt_a,
    uint64_t *cnt_b, uint64_t *inter, uint64_t *uni);

/*
 * The cardinality of a map that must not be written: the cached count
 * when it is valid, otherwise a count of the chunks (sm_cardinality()
 * would store the result into the cache through a const map).
 */
static uint64_t
__sm_count_const(const sm_t *map)
{
	uint64_t n = 0;
	if (map == NULL || sm_is_empty(map)) {
		return (0);
	}
	if (__sm_card_is_valid(map)) {
		return ((uint64_t)__sm_card_get(map));
	}
	__sm_run_pair_counts(map, NULL, &n, NULL, NULL, NULL);
	return (n);
}

/*
 * |a & b|, computed chunk by chunk.  Two sparse windows at the same start
 * are ANDed word by word and popcounted (skipping slots where either
 * descriptor is all-zero), an RLE run against a sparse window counts the
 * window's bits inside the run, and two runs add their overlap.  Cost is
 * O(chunks_a + chunks_b) words, independent of how many members a mixed
 * word holds.
 *
 * NB: requires both maps' chunks to be ascending and non-overlapping
 * (every valid map) and sparse windows to start on a 2048 boundary.
 */
static uint64_t
__sm_pair_inter_count(const sm_t *a, const sm_t *b)
{
	__sm_wwalk_t wa, wb;
	bool ha = __sm_wwalk_init(&wa, a);
	bool hb = __sm_wwalk_init(&wb, b);
	uint64_t inter = 0;

	while (ha && hb) {
		/* Exclusive ends, saturated: a run can reach 2^64. */
		const uint64_t aend = wa.rle ? __sm_end(wa.lo, wa.len) :
		    __sm_end(wa.lo, SM_CHUNK_MAX_CAPACITY);
		const uint64_t bend = wb.rle ? __sm_end(wb.lo, wb.len) :
		    __sm_end(wb.lo, SM_CHUNK_MAX_CAPACITY);
		const uint64_t ov_lo = wa.lo > wb.lo ? wa.lo : wb.lo;
		const uint64_t ov_hi = aend < bend ? aend : bend;

		if (ov_lo < ov_hi) {
			if (wa.rle && wb.rle) {
				inter += ov_hi - ov_lo;
			} else if (wa.rle) {
				inter += __sm_wwalk_count_range(&wb,
				    ov_lo - wb.lo, ov_hi - wb.lo);
			} else if (wb.rle) {
				inter += __sm_wwalk_count_range(&wa,
				    ov_lo - wa.lo, ov_hi - wa.lo);
			} else {
				/* Bit 2v+1 is set exactly in the slots where both
				 * descriptors are ONES or MIXED; every other slot
				 * holds a zero word on one side. */
				__sm_bitvec_t live = wa.small != NULL ||
				    wb.small != NULL ? SM_DESC_HI_BITS :
				    (wa.desc & SM_DESC_HI_BITS) &
				    (wb.desc & SM_DESC_HI_BITS);
				while (live != 0) {
					const size_t v =
					    (size_t)SM_CTZ64(live) / 2;
					live &= live - 1;
					inter += (uint64_t)SM_POPCOUNT64(
					    __sm_wwalk_word(&wa, v) &
					    __sm_wwalk_word(&wb, v));
				}
			}
		}
		/* Advance whichever chunk ends first (both when equal). */
		if (aend <= bend) {
			ha = wa.small == NULL && __sm_wwalk_next(&wa);
		}
		if (bend <= aend) {
			hb = wb.small == NULL && __sm_wwalk_next(&wb);
		}
	}
	return (inter);
}

/*
 * Single lockstep pass over two maps' runs, accumulating the counts
 * every set-algebra cardinality wants: |a|, |b|, |a & b|, |a | b|.
 * Runs are maximal, ascending and non-overlapping within each map, so
 * a classic interval sweep is exact and O(runs_a + runs_b).
 */
static void
__sm_run_pair_counts(const sm_t *a, const sm_t *b, uint64_t *cnt_a,
    uint64_t *cnt_b, uint64_t *inter, uint64_t *uni)
{
	__sm_run_iter_t ia, ib;
	uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
	bool have_a, have_b;
	uint64_t ca = 0, cb = 0, ci = 0;
	__sm_run_iter_init(&ia, a);
	__sm_run_iter_init(&ib, b);
	have_a = __sm_run_next(&ia, &alo, &ahi);
	have_b = __sm_run_next(&ib, &blo, &bhi);
	/* Intersection by interval sweep: at each step add the overlap of
	 * the two active runs, then consume whichever ends first so the
	 * other can still overlap the consumed side's later runs.  Runs
	 * are ascending and disjoint within each map, so no overlap is
	 * double-counted.  Union follows from inclusion-exclusion:
	 * |a | b| = |a| + |b| - |a & b|.  Cardinalities are accumulated
	 * once per run as it is consumed. */
	while (have_a || have_b) {
		if (have_a && have_b) {
			const uint64_t ov_lo = alo > blo ? alo : blo;
			const uint64_t ov_hi = ahi < bhi ? ahi : bhi;
			if (ov_lo < ov_hi)
				ci += ov_hi - ov_lo;
		}
		if (have_a && (!have_b || ahi <= bhi)) {
			ca += ahi - alo;
			have_a = __sm_run_next(&ia, &alo, &ahi);
		} else {
			cb += bhi - blo;
			have_b = __sm_run_next(&ib, &blo, &bhi);
		}
	}
	if (cnt_a)
		*cnt_a = ca;
	if (cnt_b)
		*cnt_b = cb;
	if (inter)
		*inter = ci;
	if (uni)
		*uni = ca + cb - ci;
}

/*
 * One early-exit lockstep pass over two maps' runs.  With want_shared
 * it reports whether a and b share a member; otherwise whether a holds
 * a member b lacks.  Either answer is found at the first run of a that
 * proves it, so the cost is O(runs) up to that point: a 2^31-bit run is
 * one step, and a disjoint pair with one long run stops after a few.
 * NULL or empty maps have no runs.
 */
static bool
__sm_run_pair_any(const sm_t *a, const sm_t *b, bool want_shared)
{
	__sm_run_iter_t ia, ib;
	uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
	bool have_a, have_b;
	__sm_run_iter_init(&ia, a);
	__sm_run_iter_init(&ib, b);
	have_a = __sm_run_next(&ia, &alo, &ahi);
	have_b = __sm_run_next(&ib, &blo, &bhi);
	while (have_a) {
		/* Drop b's runs that end at or before alo: they cannot meet
		 * this run of a or any later one. */
		while (have_b && bhi <= alo) {
			have_b = __sm_run_next(&ib, &blo, &bhi);
		}
		if (want_shared) {
			if (have_b && blo < ahi) {
				return (true); /* [alo, ahi) meets [blo, bhi) */
			}
		} else if (!have_b || blo > alo) {
			return (true); /* alo itself is not in b */
		} else if (bhi < ahi) {
			/* b covers [alo, bhi) of this run: test the rest. */
			alo = bhi;
			continue;
		}
		have_a = __sm_run_next(&ia, &alo, &ahi);
	}
	return (false);
}

size_t
sm_union_cardinality(const sm_t *a, const sm_t *b)
{
	uint64_t uni = 0;
	if (sm_is_empty(a))
		return (b ? sm_cardinality((sm_t *)b) : 0);
	if (sm_is_empty(b))
		return (sm_cardinality((sm_t *)a));
	uni = __sm_count_const(a) + __sm_count_const(b) -
	    __sm_pair_inter_count(a, b);
	return ((size_t)uni);
}

size_t
sm_intersection_cardinality(const sm_t *a, const sm_t *b)
{
	uint64_t inter = 0;
	if (sm_is_empty(a) || sm_is_empty(b))
		return (0);
	inter = __sm_pair_inter_count(a, b);
	return ((size_t)inter);
}

size_t
sm_difference_cardinality(const sm_t *a, const sm_t *b)
{
	uint64_t ca = 0, inter = 0;
	if (sm_is_empty(a))
		return (0);
	if (sm_is_empty(b))
		return (sm_cardinality((sm_t *)a));
	ca = __sm_count_const(a);
	inter = __sm_pair_inter_count(a, b);
	return ((size_t)(ca - inter));
}

bool
sm_nonempty_difference(const sm_t *a, const sm_t *b)
{
	return (__sm_run_pair_any(a, b, false));
}

double
sm_jaccard_index(const sm_t *a, const sm_t *b)
{
	uint64_t inter = 0, uni = 0;
	if (sm_is_empty(a) && sm_is_empty(b))
		return (0.0);
	__sm_run_pair_counts(a, b, NULL, NULL, &inter, &uni);
	return (uni == 0 ? 0.0 : (double)inter / (double)uni);
}

/* Ascending uint64_t comparator for the bulk-insert sort below. */
static int
__sm_cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;
	return ((x > y) - (x < y));
}

/* Defined further down with the in-place set ops; forward-declared so the
 * bulk builder can swap its freshly-emitted buffer into an existing map. */
static sm_t *__sm_replace_buffer(sm_t *dst, sm_t *result);

/*
 * Coalesce a sorted (ascending) index array into maximal half-open runs
 * [lo, hi), consecutive integers becoming one run, duplicates collapsing.
 * Writes the runs into run_lo/run_hi (each at most n long) and returns the
 * run count.  n must be > 0 and arr must be sorted ascending.
 */
static size_t
__sm_coalesce_sorted(const uint64_t *arr, size_t n, uint64_t *run_lo,
    uint64_t *run_hi)
{
	size_t nruns = 0;
	uint64_t lo = arr[0];
	uint64_t hi = arr[0] + 1;
	size_t i;
	for (i = 1; i < n; i++) {
		const uint64_t v = arr[i];
		if (v <= hi) {
			/* Duplicate (v < hi) or consecutive (v == hi): extend. */
			if (v == hi)
				hi = v + 1;
			continue;
		}
		run_lo[nruns] = lo;
		run_hi[nruns++] = hi;
		lo = v;
		hi = v + 1;
	}
	run_lo[nruns] = lo;
	run_hi[nruns++] = hi;
	return (nruns);
}

/*
 * Build a fresh map that is the union of an existing map's set bits and a
 * list of ascending, non-overlapping runs, emitting the whole result in one
 * ordered pass through __sm_emitter_t -- the same machinery sm_union and
 * sm_add_range use.  This makes the merge O(#existing chunks + #runs)
 * regardless of where the new bits land.
 *
 * The per-element __sm_add_c path threads a cursor, so an ASCENDING bulk
 * build that only appends new chunks at the tail was already near-linear.
 * The quadratic case it does NOT cover is inserting sparse bits INTO an
 * already-large map: each insert byte-shifts the tail of the buffer
 * (O(#chunks) memmove), so N such inserts cost O(N * #chunks) -- measured
 * at ~37 s for 50k inserts into a 50k-chunk map, ~2750x the ~13 ms this
 * single-pass rebuild takes, and scaling ~4x per doubling (this path ~2x).
 *
 * Interval-union sweep of the map's run stream and the run array (identical
 * to sm_xor's sweep but emitting wherever EITHER side is set).  Returns the
 * new buffer (caller swaps it in) or NULL on allocation failure.
 */
static sm_t *
__sm_union_runs(const sm_t *map, const uint64_t *run_lo,
    const uint64_t *run_hi, size_t nruns)
{
	size_t cap;
	sm_t *r;
	__sm_emitter_t em;
	__sm_run_iter_t ia;
	uint64_t alo = 0, ahi = 0;
	bool have_a;
	size_t bi = 0;
	uint64_t pos = 0;
	bool have_pos = false;

	/* Result upper bound: existing bytes plus ~24 per input run. */
	cap = sm_is_empty(map) ? 0 : sm_get_size((sm_t *)map);
	cap += nruns * 24 + 64;
	if (cap < 1024)
		cap = 1024;
	r = sm_create(cap);
	if (r == NULL)
		return (NULL);

	memset(&em, 0, sizeof(em));
	em.resultp = &r;
	__sm_run_iter_init(&ia, map);
	have_a = __sm_run_next(&ia, &alo, &ahi);
	while (have_a || bi < nruns) {
		const bool have_b = bi < nruns;
		uint64_t blo = have_b ? run_lo[bi] : 0;
		uint64_t bhi = have_b ? run_hi[bi] : 0;
		uint64_t lo = have_a ? alo : blo;
		bool in_a;
		bool in_b;
		uint64_t next = UINT64_MAX;
		if (have_b && blo < lo)
			lo = blo;
		if (!have_pos || pos < lo) {
			pos = lo;
			have_pos = true;
		}
		in_a = have_a && pos >= alo && pos < ahi;
		in_b = have_b && pos >= blo && pos < bhi;
		if (have_a) {
			if (pos < alo && alo < next)
				next = alo;
			if (pos >= alo && ahi < next)
				next = ahi;
		}
		if (have_b) {
			if (pos < blo && blo < next)
				next = blo;
			if (pos >= blo && bhi < next)
				next = bhi;
		}
		/* Union: any span set in either side is emitted.  __sm_emit_run
		 * is the ordered emitter primitive __sm_add_run_grow wraps. */
		if (in_a || in_b) {
			if (!__sm_emit_run(&em, pos, next)) {
				sm_free(r);
				return (NULL);
			}
		}
		pos = next;
		if (have_a && pos >= ahi)
			have_a = __sm_run_next(&ia, &alo, &ahi);
		if (have_b && pos >= bhi)
			bi++;
	}
	if (!__sm_emit_flush(&em)) {
		sm_free(r);
		return (NULL);
	}
	r = *em.resultp;
	__sm_coalesce_map(r);
	return (r);
}

/*
 * Shared bulk-insert core for sm_add_many / sm_add_many_grow.  Sorts a
 * private copy of the input, coalesces it into runs, unions those runs with
 * the map's existing bits via the ordered emitter in one pass, and swaps the
 * result into *mapp with __sm_replace_buffer (which grows, demotes to
 * small-set mode when the result fits, and frees the scratch buffer).
 */
/*
 * True when arr[0..n) holds SM_IDX_MAX, which is not a member.  The bulk
 * builders reject such an input whole, before touching the map, with
 * errno = EINVAL.
 */
static bool
__sm_holds_idx_max(const uint64_t *arr, size_t n)
{
	size_t i;
	for (i = 0; i < n; i++) {
		if (arr[i] == SM_IDX_MAX) {
			errno = EINVAL;
			return (true);
		}
	}
	return (false);
}

static bool
__sm_add_many_core(sm_t **mapp, const uint64_t *arr, size_t n, bool may_grow)
{
	uint64_t *sorted;
	uint64_t *run_lo;
	uint64_t *run_hi;
	size_t nruns;
	sm_t *result;
	sm_t *swapped;

	sorted = (uint64_t *)__sm_alloc(n * sizeof(uint64_t));
	run_lo = (uint64_t *)__sm_alloc(n * sizeof(uint64_t));
	run_hi = (uint64_t *)__sm_alloc(n * sizeof(uint64_t));
	if (sorted == NULL || run_lo == NULL || run_hi == NULL) {
		__sm_free(sorted);
		__sm_free(run_lo);
		__sm_free(run_hi);
		return (false);
	}
	memcpy(sorted, arr, n * sizeof(uint64_t));
	qsort(sorted, n, sizeof(uint64_t), __sm_cmp_u64);
	nruns = __sm_coalesce_sorted(sorted, n, run_lo, run_hi);
	__sm_free(sorted);

	result = __sm_union_runs(*mapp, run_lo, run_hi, nruns);
	__sm_free(run_lo);
	__sm_free(run_hi);
	if (result == NULL)
		return (false);

	/*
	 * sm_add_many (may_grow == false) promises not to relocate the
	 * caller's buffer: it takes an sm_t*, not an sm_t**, so it cannot
	 * report a moved pointer.  __sm_replace_buffer grows via
	 * sm_set_data_size, which for an SM_OWNED_CONTIGUOUS map reallocs the
	 * whole struct+buffer block and frees the original -- leaving the
	 * caller holding a dangling pointer.  If the merged result does not
	 * fit in the map's current capacity, free the scratch result and fail
	 * cleanly, leaving *mapp untouched and valid; the caller must retry
	 * with sm_add_many_grow.
	 */
	if (!may_grow && __sm_cap(*mapp) < result->m_data_used) {
		sm_free(result);
		errno = ENOSPC;
		return (false);
	}

	swapped = __sm_replace_buffer(*mapp, result);
	if (swapped == NULL)
		return (false);
	*mapp = swapped;
	return (true);
}

bool
sm_add_many(sm_t *map, const uint64_t *arr, size_t n)
{
	sm_t *m;
	if (map == NULL || (arr == NULL && n > 0))
		return (false);
	if (n == 0)
		return (true);
	if (__sm_holds_idx_max(arr, n))
		return (false);
	if (n == 1)
		return (sm_add(map, arr[0]) != SM_IDX_MAX);

	/*
	 * Bulk build: coalesce the input into runs and union them with the
	 * existing bits in one O(N + #chunks) emitter pass.  The per-element
	 * cursor path is already near-linear for a pure tail-append build, but
	 * degrades to O(N * #chunks) when the new bits land inside an existing
	 * map (each insert memmoves the buffer tail); the single-pass rebuild
	 * is linear either way.
	 *
	 * sm_add_many keeps the sm_t* signature and must not relocate the
	 * caller's buffer: __sm_replace_buffer reuses *map's allocation when
	 * it is large enough and only grows in place otherwise, so *m stays
	 * == map.  A result that outgrows the buffer cannot be reported here
	 * (no sm_t**), so it fails -- callers that need growth use
	 * sm_add_many_grow.
	 */
	m = map;
	if (!__sm_add_many_core(&m, arr, n, false))
		return (false);
	return (m == map);
}

/*
 * Growing bulk insert: like sm_add_many but takes sm_t** so
 * __sm_replace_buffer may relocate the buffer when the emitted result
 * outgrows it, instead of failing.
 */
bool
sm_add_many_grow(sm_t **map, const uint64_t *arr, size_t n)
{
	if (map == NULL || *map == NULL || (arr == NULL && n > 0))
		return (false);
	if (n == 0)
		return (true);
	if (__sm_holds_idx_max(arr, n))
		return (false);
	if (n == 1)
		return (sm_add_grow(map, arr[0]) != SM_IDX_MAX);
	return (__sm_add_many_core(map, arr, n, true));
}

/*
 * Set every bit in [lo, hi) on a result map that is being built through
 * the ordered emitter (__sm_emitter_t).  Runs arrive ascending and
 * non-overlapping, so this is O(output chunks): whole chunks go out as
 * RLE and only the sub-chunk head/tail touch the words path.  This is
 * where the S4 amplification lived -- the old body added one bit at a
 * time, so a single [0, 2^31) survivor cost 2^31 sm_add calls.
 */
static bool
__sm_add_run_grow(__sm_emitter_t *e, uint64_t lo, uint64_t hi)
{
	return (__sm_emit_run(e, lo, hi));
}

void
sm_to_array(const sm_t *map, uint64_t *out, size_t *n_out)
{
	size_t cap;
	size_t written = 0;
	uint64_t i = SM_IDX_MAX;
	if (n_out == NULL)
		return;
	cap = (out == NULL) ? 0 : *n_out;

	if (out == NULL) {
		/* Query: just count. */
		*n_out = sm_is_empty(map) ? 0 : sm_cardinality((sm_t *)map);
		return;
	}

	while ((i = sm_next_member(map, i, NULL)) != SM_IDX_MAX) {
		if (written >= cap)
			break;
		out[written++] = i;
	}
	*n_out = written;
}

/* -------------------------------------------------------------------
 * Range ops, symmetric difference, set-op synonyms, constructors,
 * hashing and ordering, destructive iteration
 * ------------------------------------------------------------------- */

/*
 * add_range fast path: OR the literal run [lo, hi) into an existing
 * map's run stream and re-emit, instead of touching every bit.
 *
 * The old body was `for (i = lo; i < hi; i++) sm_add(map, i)`, which is
 * O(hi - lo) -- a [0, 1e6) add cost ~14 ms even though the result is a
 * single 24-byte RLE run.  Here add_range is `map = union(map, [lo,hi))`:
 * we merge the map's existing (ascending, maximal) runs with the single
 * literal run using interval-union semantics, then feed each merged run
 * to the same ordered emitter set-ops already use (__sm_add_run_grow ->
 * __sm_emit_run), which lays whole output chunks as RLE and only touches
 * the sub-chunk head/tail bit-by-bit.  Cost is O(existing_chunks +
 * run_chunks), and a giant run stays a ~24-byte RLE map.
 *
 * The emitter demands runs delivered ascending and non-overlapping, so
 * the interval merge below coalesces the literal run against the map's
 * runs (and against each other across the seam) before emitting.
 *
 * Contract preserved from the old loop: the map is written in place and
 * does NOT relocate (sm_add_range returns bool, so a relocated struct
 * pointer could not reach the caller).  If the merged result does not
 * fit the map's current buffer, we fail with errno = ENOSPC -- exactly
 * as the old per-bit loop's sm_add did on a too-small SM_OWNED_CONTIGUOUS
 * map.
 */
bool
sm_add_range(sm_t *map, uint64_t lo, uint64_t hi)
{
	__sm_emitter_t em;
	__sm_run_iter_t it;
	sm_t *r;
	size_t cap;
	size_t result_size;
	uint64_t rlo = 0, rhi = 0;
	bool have_run;
	/* Pending merged run being accumulated (interval union). */
	uint64_t cur_lo = 0, cur_hi = 0;
	bool have_cur = false;
	/* Track whether the whole merged result is a single run and, if so,
	 * its span -- so a run within one chunk starting at a chunk boundary
	 * can be laid down as a compact RLE chunk (matching the old per-bit
	 * loop's small-mode->__sm_promote_run_as_rle footprint) instead of
	 * the emitter's sparse encoding, which never RLEs a sub-chunk run. */
	size_t nemitted = 0;
	uint64_t first_lo = 0, first_hi = 0;
	/* The single literal run [lo, hi), consumed once when the ascending
	 * merge reaches its position. */
	bool lit_pending;

	if (map == NULL || lo >= hi)
		return (lo >= hi); /* empty range = OK */
	lit_pending = true;

	__sm_check_invariants(map);

	/* Result capacity upper bound: the map's current encoding plus the
	 * new run's worst-case chunk footprint.  A run spanning K output
	 * chunks needs at most K * (SM_SIZEOF_OVERHEAD + one descriptor +
	 * two vectors); RLE collapses most of that, so this is generous. */
	cap = sm_get_size(map) + 128;
	if (cap < 1024)
		cap = 1024;
	r = sm_create(cap);
	if (r == NULL)
		return (false);

	memset(&em, 0, sizeof(em));
	em.resultp = &r;
	__sm_run_iter_init(&it, map);
	have_run = __sm_run_next(&it, &rlo, &rhi);

	/*
	 * Ascending interval-union merge of the map's runs with the single
	 * literal run.  At each step pick the next-starting interval among
	 * {current map run, literal run}, then either extend the pending
	 * merged run (overlap or abut) or flush it and start a new one.
	 */
	for (;;) {
		uint64_t nlo, nhi;
		bool take_lit;
		if (!have_run && !lit_pending)
			break;
		if (have_run && lit_pending)
			take_lit = (lo <= rlo);
		else
			take_lit = lit_pending;
		if (take_lit) {
			nlo = lo;
			nhi = hi;
			lit_pending = false;
		} else {
			nlo = rlo;
			nhi = rhi;
			have_run = __sm_run_next(&it, &rlo, &rhi);
		}
		if (!have_cur) {
			cur_lo = nlo;
			cur_hi = nhi;
			have_cur = true;
		} else if (nlo <= cur_hi) {
			/* Overlap or abut: extend. */
			if (nhi > cur_hi)
				cur_hi = nhi;
		} else {
			/* Gap: flush the pending run and open a new one. */
			if (nemitted == 0) {
				first_lo = cur_lo;
				first_hi = cur_hi;
			}
			nemitted++;
			if (!__sm_add_run_grow(&em, cur_lo, cur_hi)) {
				sm_free(r);
				return (false);
			}
			cur_lo = nlo;
			cur_hi = nhi;
		}
	}
	if (have_cur) {
		if (nemitted == 0) {
			first_lo = cur_lo;
			first_hi = cur_hi;
		}
		nemitted++;
		if (!__sm_add_run_grow(&em, cur_lo, cur_hi)) {
			sm_free(r);
			return (false);
		}
	}
	if (!__sm_emit_flush(&em)) {
		sm_free(r);
		return (false);
	}
	r = *em.resultp;
	__sm_coalesce_map(r);

	/*
	 * Footprint parity with the old loop: a single run that starts on a
	 * chunk boundary but does not fill the chunk (0 < span < 2048) is
	 * emitted by __sm_emit_run as a sparse chunk (the emitter must not
	 * advertise RLE capacity it cannot fill, since a later source could
	 * land in that chunk -- but here the map is complete, so that concern
	 * does not apply).  The old loop routed such a run through
	 * __sm_promote_run_as_rle and got a 24-byte RLE chunk.  Reproduce it:
	 * if the whole result is one run [first_lo, first_hi) that lives in a
	 * single chunk aligned to its start, replace the buffer with one RLE
	 * chunk.  Multi-chunk runs already went out with an RLE body.
	 */
	if (nemitted == 1 &&
	    (first_lo % SM_CHUNK_MAX_CAPACITY) == 0 &&
	    (first_hi - first_lo) < SM_CHUNK_MAX_CAPACITY) {
		__sm_chunk_t chunk;
		const __sm_idx_t cstart = (__sm_idx_t)first_lo;
		const size_t run_len = (size_t)(first_hi - first_lo);
		const size_t need = SM_SIZEOF_OVERHEAD + SM_SIZEOF_OVERHEAD +
		    sizeof(__sm_bitvec_t);
		if (need <= __sm_cap(r)) {
			__sm_set_chunk_count(r, 1);
			__sm_store_idx(&r->m_data[SM_SIZEOF_OVERHEAD], cstart);
			__sm_chunk_init(&chunk,
			    &r->m_data[SM_SIZEOF_OVERHEAD +
			        SM_SIZEOF_OVERHEAD]);
			chunk.m_data[0] = 0;
			__sm_chunk_set_rle(&chunk);
			__sm_chunk_rle_set_capacity(&chunk,
			    SM_CHUNK_MAX_CAPACITY);
			__sm_chunk_rle_set_length(&chunk, run_len);
			r->m_data_used = need;
		}
	}

	/*
	 * Copy the merged result into the map's existing buffer in place.
	 * Do NOT use __sm_replace_buffer here: it grows via sm_set_data_size,
	 * which relocates an SM_OWNED_CONTIGUOUS struct and returns a new
	 * pointer that sm_add_range cannot hand back.  Refuse (ENOSPC) if the
	 * result does not fit, matching the old loop's sm_add behaviour.
	 */
	result_size = r->m_data_used;
	if (result_size > __sm_cap(map)) {
		sm_free(r);
		errno = ENOSPC;
		return (false);
	}
	memcpy(map->m_data, r->m_data, result_size);
	map->m_data_used = result_size;
	/* Membership changed: the run-emitter path swaps the buffer in place
	 * (it does NOT route through __sm_add_dispatch or __sm_replace_buffer,
	 * which are the other invalidation points), so invalidate the lazy
	 * cardinality cache here. */
	__sm_card_invalidate(map);
	sm_free(r);
	/* Keep a near-zero result in small mode (footprint parity with the
	 * old loop, whose per-bit sm_add demotes). */
	__sm_try_demote(map);
	return (true);
}

/*
 * Rewrite `map` in place with the bits of [lo, hi) cleared (flip false)
 * or complemented (flip true), lo < hi.  The map's runs are swept once
 * and the result goes out through the ordered emitter, so the cost is
 * O(runs + output chunks), never O(hi - lo): clearing or flipping a
 * 2^31-bit span is a few chunks of work.
 *
 * NB: like sm_add_range, the map is written in place and never
 * relocates (the callers return bool).  If the result does not fit the
 * map's buffer this fails with ENOSPC and leaves the map unchanged.
 */
static bool
__sm_rewrite_range(sm_t *map, uint64_t lo, uint64_t hi, bool flip)
{
	__sm_emitter_t em;
	__sm_run_iter_t it;
	sm_t *r;
	size_t cap;
	uint64_t rlo = 0, rhi = 0;
	/* The part of [lo, hi) not yet complemented (flip only). */
	uint64_t gap = lo;
	bool ok = true;

	__sm_check_invariants(map);
	/* Worst case: every run splits in two, plus the flipped gaps. */
	cap = sm_get_size(map) * 2 + 1024;
	r = sm_create(cap);
	if (r == NULL)
		return (false);
	memset(&em, 0, sizeof(em));
	em.resultp = &r;
	__sm_run_iter_init(&it, map);

	/* Each run keeps its parts outside [lo, hi).  Under flip, the
	 * unset stretch of [lo, hi) before the run is emitted first, so
	 * the output stays ascending. */
	while (ok && __sm_run_next(&it, &rlo, &rhi)) {
		if (flip && gap < hi && gap < rlo)
			ok = __sm_emit_run(&em, gap, rlo < hi ? rlo : hi);
		if (rhi > gap)
			gap = rhi;
		if (ok && rlo < lo)
			ok = __sm_emit_run(&em, rlo, rhi < lo ? rhi : lo);
		if (ok && rhi > hi)
			ok = __sm_emit_run(&em, rlo > hi ? rlo : hi, rhi);
	}
	if (ok && flip && gap < hi)
		ok = __sm_emit_run(&em, gap, hi);
	if (ok)
		ok = __sm_emit_flush(&em);
	r = *em.resultp;
	if (!ok) {
		sm_free(r);
		return (false);
	}
	__sm_coalesce_map(r);
	/* Demote first: a small-set map in a buffer sized for its words
	 * must not fail just because the chunk form is larger. */
	__sm_try_demote(r);
	if (r->m_data_used > __sm_cap(map)) {
		sm_free(r);
		errno = ENOSPC;
		return (false);
	}
	memcpy(map->m_data, r->m_data, r->m_data_used);
	map->m_data_used = r->m_data_used;
	__sm_card_invalidate(map);
	sm_free(r);
	return (true);
}

bool
sm_remove_range(sm_t *map, uint64_t lo, uint64_t hi)
{
	if (map == NULL || lo >= hi)
		return (lo >= hi);
	return (__sm_rewrite_range(map, lo, hi, false));
}

sm_t *
sm_xor(const sm_t *a, const sm_t *b)
{
	size_t cap;
	sm_t *r;
	__sm_emitter_t em;
	__sm_run_iter_t ia, ib;
	uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
	bool have_a, have_b;
	/* pos = left edge of the not-yet-emitted portion of the current
	 * a/b runs; overlaps cancel, gaps in exactly one survive. */
	uint64_t pos = 0;
	bool have_pos = false;
	if (sm_is_empty(a) && sm_is_empty(b))
		return (NULL);
	if (sm_is_empty(a))
		return (sm_copy(b));
	if (sm_is_empty(b))
		return (sm_copy(a));

	/* Allocate a result big enough for the union (upper bound). */
	cap = sm_get_capacity(a) + sm_get_capacity(b);
	r = sm_create(cap > 1024 ? cap : 1024);
	if (r == NULL)
		return (NULL);

	/* Walk both maps run-by-run and emit the symmetric-difference
	 * runs (bits set in exactly one map).  Cost tracks the encoded
	 * size of the operands, not their popcount, so a 2^31-bit run is
	 * one iteration rather than 2^31.  Each survivor is emitted whole
	 * through the ordered emitter, so a giant run costs O(chunks). */
	memset(&em, 0, sizeof(em));
	em.resultp = &r;
	__sm_run_iter_init(&ia, a);
	__sm_run_iter_init(&ib, b);
	have_a = __sm_run_next(&ia, &alo, &ahi);
	have_b = __sm_run_next(&ib, &blo, &bhi);
	while (have_a || have_b) {
		/* The next boundary among the two active runs. */
		uint64_t lo = have_a ? alo : blo;
		bool in_a;
		bool in_b;
		uint64_t next = UINT64_MAX;
		if (have_b && blo < lo)
			lo = blo;
		if (!have_pos || pos < lo) {
			pos = lo;
			have_pos = true;
		}
		in_a = have_a && pos >= alo && pos < ahi;
		in_b = have_b && pos >= blo && pos < bhi;
		/* End of the current homogeneous segment. */
		if (have_a) {
			if (pos < alo && alo < next)
				next = alo;
			if (pos >= alo && ahi < next)
				next = ahi;
		}
		if (have_b) {
			if (pos < blo && blo < next)
				next = blo;
			if (pos >= blo && bhi < next)
				next = bhi;
		}
		if (in_a != in_b) {
			/* Bits [pos, next) are in exactly one map. */
			if (!__sm_add_run_grow(&em, pos, next)) {
				sm_free(r);
				return (NULL);
			}
		}
		pos = next;
		if (have_a && pos >= ahi)
			have_a = __sm_run_next(&ia, &alo, &ahi);
		if (have_b && pos >= bhi)
			have_b = __sm_run_next(&ib, &blo, &bhi);
	}
	if (!__sm_emit_flush(&em)) {
		sm_free(r);
		return (NULL);
	}
	r = *em.resultp;
	__sm_coalesce_map(r);
	if (sm_is_empty(r)) {
		sm_free(r);
		return (NULL);
	}
	__sm_try_demote(r);
	return (r);
}

sm_t *
sm_or(const sm_t *a, const sm_t *b)
{
	return (sm_union(a, b));
}

sm_t *
sm_and(const sm_t *a, const sm_t *b)
{
	return (sm_intersection(a, b));
}

sm_t *
sm_andnot(const sm_t *a, const sm_t *b)
{
	return (sm_difference(a, b));
}

sm_t *
sm_extract_range(const sm_t *map, uint64_t lo, uint64_t hi)
{
	size_t cap;
	sm_t *r;
	__sm_emitter_t em;
	__sm_run_iter_t it;
	uint64_t rlo = 0, rhi = 0;
	if (map == NULL || sm_is_empty(map) || lo >= hi)
		return (NULL);

	/* Estimate result capacity from the input -- worst case is the same
	 * shape, capped to the requested range size. */
	cap = sm_get_size((sm_t *)map) + 64;
	if (cap < 1024)
		cap = 1024;
	r = sm_create(cap);
	if (r == NULL)
		return (NULL);

	/* Walk set-bit runs and add each run's intersection with [lo, hi).
	 * Run-based, so a 2^31-bit run outside the window costs one
	 * iteration rather than 2^31 bit lookups, and a run inside the
	 * window is emitted whole in O(chunks) via the ordered emitter. */
	memset(&em, 0, sizeof(em));
	em.resultp = &r;
	__sm_run_iter_init(&it, map);
	while (__sm_run_next(&it, &rlo, &rhi)) {
		uint64_t clip_lo;
		uint64_t clip_hi;
		if (rhi <= lo)
			continue;
		if (rlo >= hi)
			break; /* runs are ascending; nothing more overlaps */
		clip_lo = rlo < lo ? lo : rlo;
		clip_hi = rhi > hi ? hi : rhi;
		if (!__sm_add_run_grow(&em, clip_lo, clip_hi)) {
			sm_free(r);
			return (NULL);
		}
	}
	if (!__sm_emit_flush(&em)) {
		sm_free(r);
		return (NULL);
	}
	r = *em.resultp;
	__sm_coalesce_map(r);

	if (sm_is_empty(r)) {
		sm_free(r);
		return (NULL);
	}
	__sm_try_demote(r);
	return (r);
}

size_t
sm_xor_cardinality(const sm_t *a, const sm_t *b)
{
	uint64_t inter = 0, uni = 0;
	if (sm_is_empty(a) && sm_is_empty(b))
		return (0);
	if (sm_is_empty(a))
		return (sm_cardinality((sm_t *)b));
	if (sm_is_empty(b))
		return (sm_cardinality((sm_t *)a));
	inter = __sm_pair_inter_count(a, b);
	uni = __sm_count_const(a) + __sm_count_const(b) - inter;
	return ((size_t)(uni - inter));
}

sm_t *
sm_create_singleton(uint64_t idx)
{
	sm_t *m;
	if (idx == SM_IDX_MAX) {
		errno = EINVAL;
		return (NULL);
	}
	m = sm_create(1024);
	if (m && sm_add(m, idx) == SM_IDX_MAX) {
		sm_free(m);
		return (NULL);
	}
	return (m);
}

sm_t *
sm_create_from_range(uint64_t lo, uint64_t hi)
{
	/* Estimate buffer size: each chunk is at most ~24 bytes; range
	 * spans (hi-lo)/2048 chunks plus partial-edge chunks. */
	size_t chunks = (hi - lo) / 2048 + 2;
	size_t bytes = 32 + chunks * 24;
	sm_t *m = sm_create(bytes < 1024 ? 1024 : bytes);
	if (m == NULL)
		return (NULL);
	if (!sm_add_range(m, lo, hi)) {
		/* Try once with a bigger buffer. */
		sm_t *grown = sm_set_data_size(m, NULL, bytes * 4);
		if (grown == NULL) {
			sm_free(m);
			return (NULL);
		}
		sm_clear(grown);
		if (!sm_add_range(grown, lo, hi)) {
			sm_free(grown);
			return (NULL);
		}
		return (grown);
	}
	return (m);
}

sm_t *
sm_create_from_array(const uint64_t *arr, size_t n)
{
	sm_t *m;
	if ((arr == NULL && n > 0) || __sm_holds_idx_max(arr, n))
		return (NULL);
	m = sm_create(1024);
	if (m == NULL)
		return (NULL);
	if (!sm_add_many_grow(&m, arr, n)) {
		sm_free(m);
		return (NULL);
	}
	return (m);
}

uint64_t
sm_hash(const sm_t *map)
{
	/* FNV-1a 64-bit over the sequence of maximal set-bit runs.
	 * Content-based (encoding-independent): two maps that compare
	 * equal under sm_equals() decompose into the identical run
	 * sequence and so hash to the same value.  Hashing runs rather
	 * than individual bits keeps this O(runs), so a 2^31-bit run costs
	 * one iteration instead of 2^31. */
	uint64_t h = UINT64_C(0xcbf29ce484222325);
	__sm_run_iter_t it;
	uint64_t lo = 0, hi = 0;
	int b;
	if (sm_is_empty(map))
		return (h);
	__sm_run_iter_init(&it, map);
	while (__sm_run_next(&it, &lo, &hi)) {
		/* Mix both endpoints of the run (8 bytes each). */
		for (b = 0; b < 8; b++) {
			h ^= (lo >> (b * 8)) & UINT64_C(0xff);
			h *= UINT64_C(0x100000001b3);
		}
		for (b = 0; b < 8; b++) {
			h ^= (hi >> (b * 8)) & UINT64_C(0xff);
			h *= UINT64_C(0x100000001b3);
		}
	}
	return (h);
}

bool
sm_equals(const sm_t *a, const sm_t *b)
{
	const bool a_empty = (a == NULL) || sm_is_empty(a);
	const bool b_empty = (b == NULL) || sm_is_empty(b);
	__sm_run_iter_t ia, ib;
	uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
	bool have_a, have_b;
	if (a_empty && b_empty)
		return (true);
	if (a_empty != b_empty)
		return (false);

	/* Two sets are equal iff their maximal-run decompositions are the
	 * identical interval sequence.  Walk both run streams in lockstep
	 * (see __sm_run_iter_t), so a 2^31-bit run is one comparison rather
	 * than 2^31 bit lookups. */
	__sm_run_iter_init(&ia, a);
	__sm_run_iter_init(&ib, b);
	have_a = __sm_run_next(&ia, &alo, &ahi);
	have_b = __sm_run_next(&ib, &blo, &bhi);
	while (have_a && have_b) {
		if (alo != blo || ahi != bhi)
			return (false);
		have_a = __sm_run_next(&ia, &alo, &ahi);
		have_b = __sm_run_next(&ib, &blo, &bhi);
	}
	return (have_a == have_b);
}

int
sm_compare(const sm_t *a, const sm_t *b)
{
	/* Lexicographic order on the ascending member sequences: at the
	 * first index where the two sequences differ, the map with the
	 * smaller index sorts first; if one sequence is a proper prefix of
	 * the other, the shorter one sorts first.  Walk both run streams
	 * (see __sm_run_iter_t) with a cursor into the current run of each,
	 * advancing over shared prefixes a whole run at a time, so a
	 * 2^31-bit run costs O(chunks) rather than O(cardinality). */
	__sm_run_iter_t ia, ib;
	uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
	bool have_a, have_b;
	uint64_t pa, pb;
	__sm_run_iter_init(&ia, a);
	__sm_run_iter_init(&ib, b);
	have_a = __sm_run_next(&ia, &alo, &ahi);
	have_b = __sm_run_next(&ib, &blo, &bhi);
	/* pa/pb are the next unconsumed member of the current a/b run. */
	pa = alo;
	pb = blo;
	while (have_a && have_b) {
		uint64_t a_rem;
		uint64_t b_rem;
		uint64_t step;
		if (pa < pb)
			return (-1);
		if (pa > pb)
			return (1);
		/* pa == pb: both runs share consecutive members up to the
		 * shorter run's end; skip that common prefix at once. */
		a_rem = ahi - pa;
		b_rem = bhi - pb;
		step = a_rem < b_rem ? a_rem : b_rem;
		pa += step;
		pb += step;
		if (pa >= ahi) {
			have_a = __sm_run_next(&ia, &alo, &ahi);
			pa = alo;
		}
		if (pb >= bhi) {
			have_b = __sm_run_next(&ib, &blo, &bhi);
			pb = blo;
		}
	}
	if (!have_a && !have_b)
		return (0);
	return (!have_a ? -1 : 1); /* shorter sequence sorts first */
}

sm_subset_relation_t
sm_subset_compare(const sm_t *a, const sm_t *b)
{
	bool a_subset_b = true; /* every bit in a is in b */
	bool b_subset_a = true; /* every bit in b is in a */
	__sm_run_iter_t ia, ib;
	uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
	bool have_a, have_b;
	/* pos = left edge of the not-yet-classified region. */
	uint64_t pos = 0;
	bool have_pos = false;

	/* Interval sweep over the two run streams (see __sm_run_iter_t): a
	 * span present in exactly one map witnesses that map is not a
	 * subset of the other.  Once both witnesses fire the answer is
	 * DIFFERENT.  Run-based, so a 2^31-bit run costs O(chunks) rather
	 * than O(cardinality). */
	__sm_run_iter_init(&ia, a);
	__sm_run_iter_init(&ib, b);
	have_a = __sm_run_next(&ia, &alo, &ahi);
	have_b = __sm_run_next(&ib, &blo, &bhi);
	while (have_a || have_b) {
		uint64_t lo = have_a ? alo : blo;
		bool in_a;
		bool in_b;
		uint64_t next = UINT64_MAX;
		if (have_b && blo < lo)
			lo = blo;
		if (!have_pos || pos < lo) {
			pos = lo;
			have_pos = true;
		}
		in_a = have_a && pos >= alo && pos < ahi;
		in_b = have_b && pos >= blo && pos < bhi;
		/* End of the current homogeneous segment. */
		if (have_a) {
			if (pos < alo && alo < next)
				next = alo;
			if (pos >= alo && ahi < next)
				next = ahi;
		}
		if (have_b) {
			if (pos < blo && blo < next)
				next = blo;
			if (pos >= blo && bhi < next)
				next = bhi;
		}
		if (in_a && !in_b)
			a_subset_b = false; /* a has a bit b doesn't */
		else if (in_b && !in_a)
			b_subset_a = false; /* b has a bit a doesn't */
		if (!a_subset_b && !b_subset_a)
			return (SM_REL_DIFFERENT);
		pos = next;
		if (have_a && pos >= ahi)
			have_a = __sm_run_next(&ia, &alo, &ahi);
		if (have_b && pos >= bhi)
			have_b = __sm_run_next(&ib, &blo, &bhi);
	}
	if (a_subset_b && b_subset_a)
		return (SM_REL_EQUAL);
	if (a_subset_b)
		return (SM_REL_SUBSET_A);
	return (SM_REL_SUBSET_B);
}

uint64_t
sm_pop_first(sm_t *map)
{
	uint64_t lowest;
	if (sm_is_empty(map))
		return (SM_IDX_MAX);
	lowest = sm_next_member(map, SM_IDX_MAX, NULL);
	if (lowest == SM_IDX_MAX)
		return (SM_IDX_MAX);
	if (sm_remove(map, lowest) == SM_IDX_MAX) {
		/* Should never happen on a populated map (remove only fails on
		 * ENOSPC for chunk separation, and we're removing not adding). */
		return (SM_IDX_MAX);
	}
	return (lowest);
}

uint64_t
sm_pop_last(sm_t *map)
{
	uint64_t highest;
	if (sm_is_empty(map))
		return (SM_IDX_MAX);
	highest = sm_prev_member(map, SM_IDX_MAX, NULL);
	if (highest == SM_IDX_MAX)
		return (SM_IDX_MAX);
	if (sm_remove(map, highest) == SM_IDX_MAX)
		return (SM_IDX_MAX);
	return (highest);
}

/* -------------------------------------------------------------------
 * In-place set operations.  These mutate `dst` and return it (or a
 * possibly-relocated pointer if dst grew).
 * ------------------------------------------------------------------- */

/*
 * In-place set ops are implemented as "compute via the chunk-pair-walk
 * in sm_union/sm_intersection/sm_difference, then memcpy the result's
 * bytes back into dst's buffer".  This delegates the actual merge to
 * the chunk-aware out-of-place version, paying one allocation for the
 * temporary result.  An alternative would be a two-pointer chunk walk
 * that writes directly into dst's buffer; that's a substantial refactor
 * with minimal speedup over the current approach (sm_union's own walk
 * is already chunk-aware and the memcpy is a single block copy).
 */
static sm_t *
__sm_replace_buffer(sm_t *dst, sm_t *result)
{
	size_t result_size;
	if (result == NULL) {
		/* Empty result -- clear dst. */
		sm_clear(dst);
		return (dst);
	}
	result_size = result->m_data_used;
	if (__sm_cap(dst) < result_size) {
		sm_t *grown = sm_set_data_size(dst, NULL, result_size + 64);
		if (grown == NULL) {
			sm_free(result);
			return (NULL);
		}
		dst = grown;
	}
	memcpy(dst->m_data, result->m_data, result_size);
	dst->m_data_used = result_size;
	__sm_card_invalidate(dst);
	sm_free(result);
	__sm_try_demote(dst);
	return (dst);
}

/*
 * Install the out-of-place result of an in-place set operation.  The
 * set-op constructors return NULL both for an empty result and when an
 * allocation fails, so `empty` (computed by the caller without
 * allocating) says which it was: a NULL result for a non-empty answer is
 * an allocation failure, reported as NULL with dst untouched.
 */
static sm_t *
__sm_inplace_finish(sm_t *dst, sm_t *result, bool empty)
{
	if (result == NULL && !empty)
		return (NULL);
	return (__sm_replace_buffer(dst, result));
}

sm_t *
sm_union_inplace(sm_t *dst, const sm_t *src)
{
	if (dst == NULL)
		return (NULL);
	if (sm_is_empty(src))
		return (dst);
	if (sm_is_empty(dst)) {
		/* dst becomes a copy of src.  Use the chunk-aware copy path. */
		sm_t *copy = sm_copy(src);
		if (copy == NULL)
			return (NULL);
		return (__sm_replace_buffer(dst, copy));
	}
	/* Both sides are non-empty, so the union is too. */
	return (__sm_inplace_finish(dst, sm_union(dst, src), false));
}

sm_t *
sm_intersection_inplace(sm_t *dst, const sm_t *src)
{
	sm_t *r;
	if (dst == NULL)
		return (NULL);
	if (sm_is_empty(dst))
		return (dst);
	if (sm_is_empty(src)) {
		sm_clear(dst);
		return (dst);
	}
	r = sm_intersection(dst, src);
	return (__sm_inplace_finish(dst, r, r == NULL && !sm_overlap(dst, src)));
}

sm_t *
sm_difference_inplace(sm_t *dst, const sm_t *src)
{
	sm_t *r;
	if (dst == NULL)
		return (NULL);
	if (sm_is_empty(dst) || sm_is_empty(src))
		return (dst);
	r = sm_difference(dst, src);
	return (__sm_inplace_finish(dst, r,
	    r == NULL && !sm_nonempty_difference(dst, src)));
}

sm_t *
sm_xor_inplace(sm_t *dst, const sm_t *src)
{
	sm_t *r;
	if (dst == NULL)
		return (NULL);
	/* XOR with nothing is a no-op; XOR into nothing is a copy of src. */
	if (sm_is_empty(src))
		return (dst);
	if (sm_is_empty(dst)) {
		r = sm_copy(src);
		if (r == NULL)
			return (NULL);
		return (__sm_replace_buffer(dst, r));
	}
	r = sm_xor(dst, src);
	return (__sm_inplace_finish(dst, r, r == NULL && sm_equals(dst, src)));
}

/* -------------------------------------------------------------------
 * Maintenance and introspection: range flip, validate, statistics,
 * shrink_to_fit
 * ------------------------------------------------------------------- */

bool
sm_flip_range(sm_t *map, uint64_t lo, uint64_t hi)
{
	if (map == NULL || lo >= hi)
		return (lo >= hi);
	return (__sm_rewrite_range(map, lo, hi, true));
}

bool
sm_validate(const sm_t *map)
{
	size_t count;
	uint8_t *p;
	uint8_t *end;
	__sm_idx_t prev_start = 0;
	uint64_t prev_end = 0; /* start + capacity of the previous chunk */
	bool prev_top = false; /* the previous chunk reached 2^64 */
	bool first = true;
	size_t i;
	if (map == NULL)
		return (true);
	if (map->m_data == NULL && __sm_cap(map) > 0)
		return (false);
	if (map->m_data_used > __sm_cap(map))
		return (false);
	if (map->m_data_used == 0) {
		return (true);
	}
	if (map->m_data_used < SM_SIZEOF_OVERHEAD)
		return (false);

	/* Small-set mode: the header word's top bit is set and the low
	 * bits hold the word count.  Valid iff nwords <= the span cap and
	 * m_data_used exactly covers the header plus that many words. */
	if (__sm_is_small(map)) {
		const size_t nwords = __sm_small_nwords(map);
		if (nwords > SM_SMALL_MAX_WORDS)
			return (false);
		if (map->m_data_used !=
		    SM_SIZEOF_OVERHEAD + nwords * sizeof(uint64_t))
			return (false);
		/* A trailing all-zero word would mean a non-canonical form
		 * (remove trims them); reject so equal sets have one encoding. */
		if (nwords > 0 && __sm_small_words(map)[nwords - 1] == 0)
			return (false);
		return (true);
	}

	count = __sm_get_chunk_count(map);
	if (count == 0) {
		return (map->m_data_used == SM_SIZEOF_OVERHEAD);
	}

	p = __sm_get_chunk_data(map, 0);
	end = map->m_data + map->m_data_used;
	for (i = 0; i < count; i++) {
		__sm_idx_t start;
		__sm_chunk_t chunk;
		size_t chunk_size;
		size_t capacity;
		uint64_t chunk_end;
		/* Bounds first: the start is the chunk's first 8 bytes, and a
		 * count that over-claims puts them past m_data_used. */
		if (p + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t) > end) {
			return (false);
		}
		start = __sm_load_idx((const uint8_t *)p);
		if (!first && start <= prev_start) {
			return (false);
		}
		/* (b) chunk starts are chunk-aligned bit indices. */
		if (start % SM_CHUNK_MAX_CAPACITY != 0) {
			return (false);
		}
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		chunk_size = __sm_chunk_get_size(&chunk);
		if (p + SM_SIZEOF_OVERHEAD + chunk_size > end) {
			return (false);
		}
		capacity = __sm_chunk_get_capacity(&chunk);
		/* (a) an RLE chunk's run length cannot exceed its capacity. */
		if (__sm_chunk_is_rle(&chunk) &&
		    __sm_chunk_rle_get_length(&chunk) > capacity) {
			return (false);
		}
		/* (j) an RLE chunk's capacity is a positive multiple of 2048
		 * no larger than SM_CHUNK_RLE_MAX_BODY (__sm_rle_capacity_ok),
		 * which with (a) also bounds the run.  The writers lay a run
		 * down with capacity roundup(length, 2048) and keep it when
		 * sm_remove shortens the run from its end.  sm_union and
		 * sm_add next to the end of any other capacity built maps
		 * this function rejects.  A run that reaches 2^64 needs no
		 * exception: its start is a multiple of 2048, so the chunk
		 * ends exactly at 2^64, which (c) allows.  The decode entry
		 * points rewrite older capacities (__sm_canonicalize), so
		 * only a map built in memory can fail here. */
		if (__sm_chunk_is_rle(&chunk) &&
		    !__sm_rle_capacity_ok(capacity)) {
			return (false);
		}
		/* (h) every chunk holds a member: the writers drop a chunk
		 * once it empties, and the readers disagree on an empty one
		 * (the RLE readers count a length-0 run as its capacity, and
		 * sm_minimum reports an empty chunk's start). */
		if (__sm_chunk_is_empty_any(&chunk)) {
			return (false);
		}
		/* (f) sparse descriptor shape: no SM_PAYLOAD_NONE flag sits
		 * below a data-bearing slot (SM_PAYLOAD_ONES / MIXED).  A NONE
		 * flag removes 64 bits from __sm_chunk_get_capacity wherever it
		 * sits, while every reader addresses slot s at s * 64, so a
		 * NONE below a data slot either pushes data past the capacity
		 * (contains / next_member then skip it while rank and
		 * cardinality count it) or leaves a capacity that sm_offset
		 * shifts into a map this check rejects.  The writers only emit
		 * NONE above the highest data slot, and the decode entry points
		 * rewrite a lower one to ZEROS (__sm_canonicalize).  NONE in
		 * slot 31 is the RLE marker, handled by the RLE path above.
		 *
		 * Slot s occupies descriptor bits 2s+1:2s, and ONES (2#11) and
		 * MIXED (2#10) are exactly the flags whose HIGH bit is set (the
		 * _Static_assert after the SM_PAYLOAD_* enum pins this).  So
		 * hi = desc & 0xAAAA... has bit 2s+1 set iff slot s carries
		 * data, and the bits up to the top set bit of hi cover every
		 * slot up to the highest data slot.  The NONE mask has bit 2s+1
		 * set iff slot s is NONE; any overlap is a NONE below data.
		 * SM_CLZ64 is undefined at 0, hence the hi != 0 guard. */
		if (!__sm_chunk_is_rle(&chunk)) {
			const __sm_bitvec_t hi = chunk.m_data[0] & SM_DESC_HI_BITS;
			if (hi != 0 &&
			    (__sm_desc_none_mask(chunk.m_data[0]) &
			        (~(__sm_bitvec_t)0 >> SM_CLZ64(hi))) != 0) {
				return (false);
			}
			/* (i) every stored MIXED word holds both a set and an
			 * unset bit.  The writers store an all-zero word as a
			 * ZEROS flag and an all-one word as a ONES flag, and the
			 * readers disagree on the other form: a MIXED word of 0
			 * made sm_maximum and sm_minimum report a bit that is
			 * not a member and sm_is_empty say false with
			 * sm_cardinality 0.  The decode entry points rewrite it
			 * (__sm_canonicalize), so only a map built in memory
			 * can fail here.  The payload words follow the
			 * descriptor, and chunk_size counted them above. */
			{
				const size_t nwords =
				    chunk_size / sizeof(__sm_bitvec_t);
				size_t k;
				for (k = 1; k < nwords; k++) {
					const __sm_bitvec_t w = chunk.m_data[k];
					if (w == 0 || w == ~(__sm_bitvec_t)0)
						return (false);
				}
			}
		}
		/* (c) [start, start + capacity) must not extend past the
		 * addressable index space.  A chunk that ends exactly at 2^64
		 * (start + capacity wraps to 0) is legal -- it holds the top
		 * bits [2^64 - capacity, 2^64).  Only a wrap to a nonzero end
		 * is an overflow. */
		chunk_end = start + capacity;
		if (chunk_end != 0 && chunk_end < start) {
			return (false);
		}
		/* (g) bit 2^64 - 1 is SM_IDX_MAX, not a member, so no chunk
		 * may set it: the writers never do, and every reader assumes
		 * it.  Only a chunk that reaches 2^64 can hold it, as its
		 * last bit. */
		if (chunk_end == 0 && capacity > 0 &&
		    __sm_chunk_is_set(&chunk, capacity - 1)) {
			return (false);
		}
		/* (d) [start, start + capacity) must not overlap the span of
		 * the preceding chunk.  If the previous chunk reached 2^64,
		 * every later start lies inside it. */
		if (!first && (prev_top || start < prev_end)) {
			return (false);
		}
		p += SM_SIZEOF_OVERHEAD + chunk_size;
		prev_start = start;
		prev_end = chunk_end;
		prev_top = chunk_end == 0 && capacity > 0;
		first = false;
	}
	/* (e) the stored chunk count must match the walk exactly: the walk
	 * consumed `count` chunks above, so leftover bytes mean the count
	 * disagrees with the encoded stream. */
	return (p == end);
}

/*
 * The chunk breakdown of a small-mode map for sm_statistics: the chunk
 * view its words materialize to, which is what sm_statistics reported
 * through 5.8.5 by building that view.  A nonempty set lies in one chunk
 * at start 0.  That chunk is RLE when the set is a run from bit 0 and
 * either the run ends mid-word (the promote prefers a 24-byte RLE chunk
 * to a sparse chunk with a payload word) or the run is longer than 128
 * bits (adding the bits in order leaves small mode at bit 128 as an RLE
 * chunk, which then grows); otherwise it is sparse.  bytes_per_set_bit
 * is the view's footprint, __sm_small_chunk_bytes, per set bit.  The
 * caller fills bytes_used and bytes_capacity from the map itself.
 * NB: stats must be zeroed.
 */
static void
__sm_small_statistics(const sm_t *map, sm_stats_t *stats)
{
	const uint64_t card = __sm_small_cardinality(map);
	uint64_t run_len = 0;

	if (card == 0) {
		return;
	}
	stats->chunks_total = 1;
	stats->bits_set = card;
	if (__sm_small_is_run_from_zero(map, &run_len) &&
	    (run_len % SM_BITS_PER_VECTOR != 0 ||
	        run_len > 2 * SM_BITS_PER_VECTOR)) {
		stats->chunks_rle = 1;
		stats->bits_in_rle = card;
	} else {
		stats->chunks_sparse = 1;
		stats->bits_in_sparse = card;
	}
	{
		const size_t bytes = __sm_small_chunk_bytes(map);
		stats->bytes_per_set_bit = (double)bytes / (double)card;
	}
}

void
sm_statistics(const sm_t *map, sm_stats_t *stats)
{
	if (stats == NULL)
		return;
	memset(stats, 0, sizeof(*stats));
	if (map == NULL)
		return;

	if (__sm_is_small(map)) {
		__sm_small_statistics(map, stats);
		stats->bytes_used = sm_get_size((sm_t *)map);
		stats->bytes_capacity = sm_get_capacity(map);
		return;
	}

	stats->bytes_used = sm_get_size((sm_t *)map);
	stats->bytes_capacity = sm_get_capacity(map);

	{
		const size_t count = __sm_get_chunk_count(map);
		uint8_t *p;
		size_t i;
		stats->chunks_total = count;
		if (count == 0)
			return;

		p = __sm_get_chunk_data(map, 0);
		for (i = 0; i < count; i++) {
			__sm_chunk_t chunk;
			size_t chunk_size;
			__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
			chunk_size = __sm_chunk_get_size(&chunk);
			if (__sm_chunk_is_rle(&chunk)) {
				stats->chunks_rle++;
				stats->bits_in_rle +=
				    __sm_chunk_rle_get_length(&chunk);
			} else {
				const __sm_bitvec_t desc = chunk.m_data[0];
				size_t pos = 1;
				size_t v;
				stats->chunks_sparse++;
				for (v = 0; v < SM_FLAGS_PER_INDEX; v++) {
					const size_t flags =
					    SM_CHUNK_GET_FLAGS(desc, v);
					if (flags == SM_PAYLOAD_ONES) {
						stats->bits_in_sparse +=
						    SM_BITS_PER_VECTOR;
					} else if (flags ==
					    SM_PAYLOAD_MIXED) {
						stats->bits_in_sparse +=
						    (uint64_t)SM_POPCOUNT64(
						        chunk.m_data[pos]);
						pos++;
					}
				}
			}
			p += SM_SIZEOF_OVERHEAD + chunk_size;
		}
	}
	stats->bits_set = stats->bits_in_rle + stats->bits_in_sparse;
	stats->bytes_per_set_bit = stats->bits_set == 0 ?
	    0.0 :
	    (double)stats->bytes_used / (double)stats->bits_set;
}

sm_t *
sm_shrink_to_fit(sm_t *map)
{
	size_t target;
	if (map == NULL)
		return (NULL);
	if (__sm_kind(map) == SM_WRAPPED)
		return (map);

	target =
	    map->m_data_used > 0 ? map->m_data_used : SM_SIZEOF_OVERHEAD;
	if (target == __sm_cap(map))
		return (map);

	return (sm_set_data_size(map, NULL, target));
}

/* -------------------------------------------------------------------
 * Portable serialization
 * ------------------------------------------------------------------- */

#define SM_WIRE_MAGIC      0x30316d73u /* "sm10" little-endian */
#define SM_WIRE_VERSION    2u
#define SM_WIRE_HEADER_LEN 16u
#define SM_WIRE_FLAG_LE    0x01u
/* Reserved header byte out[6]: a documented mirror of the body's own
 * small-set marker (the body's header top bit is authoritative). */
#define SM_WIRE_FLAG_SMALL 0x01u

static bool
__sm_host_is_little_endian(void)
{
	const uint16_t one = 1;
	return (((const uint8_t *)&one)[0] == 1);
}

/*
 * Reverse the byte order of a 64-bit word.  Portable shifts and masks,
 * no compiler builtin; the reader calls it once per body word of a
 * stream written on a host of the other byte order.
 */
static uint64_t
__sm_bswap64(uint64_t v)
{
	v = ((v & UINT64_C(0x00FF00FF00FF00FF)) << 8) |
	    ((v >> 8) & UINT64_C(0x00FF00FF00FF00FF));
	v = ((v & UINT64_C(0x0000FFFF0000FFFF)) << 16) |
	    ((v >> 16) & UINT64_C(0x0000FFFF0000FFFF));
	return ((v << 32) | (v >> 32));
}

size_t
sm_serialized_size(const sm_t *map)
{
	if (map == NULL)
		return (SM_WIRE_HEADER_LEN + SM_SIZEOF_OVERHEAD);
	return (SM_WIRE_HEADER_LEN + sm_get_size((sm_t *)map));
}

size_t
sm_serialize(const sm_t *map, uint8_t *out, size_t out_size)
{
	size_t needed;
	uint64_t cardinality;
	uint8_t flags;
	uint32_t magic = SM_WIRE_MAGIC;
	if (out == NULL)
		return (0);
	needed = sm_serialized_size(map);
	if (out_size < needed)
		return (0);

	cardinality =
	    (map == NULL || sm_is_empty(map)) ? 0 : sm_cardinality((sm_t *)map);
	flags = __sm_host_is_little_endian() ? SM_WIRE_FLAG_LE : 0;

	/* Header: writes via memcpy so it works on strict-alignment cpus. */
	memcpy(out + 0, &magic, 4);
	out[4] = SM_WIRE_VERSION;
	out[5] = flags;
	/* The flag mirrors the body written below, which for an empty map is
	 * the chunk-mode header whichever mode the map is in. */
	out[6] = (map != NULL && !sm_is_empty(map) && __sm_is_small(map)) ?
	    SM_WIRE_FLAG_SMALL :
	    0;
	out[7] = 0;
	memcpy(out + 8, &cardinality, 8);

	/* Body: existing internal format (or just an SM_SIZEOF_OVERHEAD
	 * zeroed header for NULL/empty maps). */
	if (map == NULL || sm_is_empty(map)) {
		memset(out + SM_WIRE_HEADER_LEN, 0, SM_SIZEOF_OVERHEAD);
	} else {
		memcpy(out + SM_WIRE_HEADER_LEN, sm_get_data((sm_t *)map),
		    sm_get_size((sm_t *)map));
	}
	return (needed);
}

sm_t *
sm_deserialize(const uint8_t *in, size_t n)
{
	/* The magic "sm10" as a little-endian writer emits it. */
	static const uint8_t magic_le[4] = { 0x73, 0x6d, 0x31, 0x30 };
	uint8_t version;
	uint8_t flags;
	bool wire_is_le;
	bool swap;
	size_t body_len;
	sm_t *map;
	size_t i;
	if (in == NULL || n < SM_WIRE_HEADER_LEN + SM_SIZEOF_OVERHEAD) {
		return (NULL);
	}
	version = in[4];
	flags = in[5];
	if (version != SM_WIRE_VERSION)
		return (NULL);

	/*
	 * The writer stored the magic and every body word in its own byte
	 * order and said which in the flags.  The magic bytes must agree
	 * with that flag: little-endian 73 6d 31 30, big-endian 30 31 6d 73.
	 * A stream from the other byte order is accepted and byte-swapped
	 * below; the cardinality hint at offset 8 is not read.
	 */
	wire_is_le = (flags & SM_WIRE_FLAG_LE) != 0;
	for (i = 0; i < 4; i++) {
		if (in[i] != magic_le[wire_is_le ? i : 3 - i])
			return (NULL);
	}
	swap = wire_is_le != __sm_host_is_little_endian();

	/* Body: starts at offset SM_WIRE_HEADER_LEN. */
	body_len = n - SM_WIRE_HEADER_LEN;
	map = sm_create(body_len + 64);
	if (map == NULL)
		return (NULL);

	/* Copy the body into the map's data buffer.  The first SM_SIZEOF_OVERHEAD
	 * bytes are the chunk count; the rest is chunks. */
	memcpy(map->m_data, in + SM_WIRE_HEADER_LEN, body_len);
	/* Every body field is a u64 (chunk count or small-set header, chunk
	 * starts, descriptors, payload and small-set words), so converting a
	 * foreign-order body is one swap per 8-byte word.  A well-formed body
	 * is a whole number of words; anything else is rejected here rather
	 * than half-swapped. */
	if (swap) {
		if (body_len % sizeof(uint64_t) != 0) {
			sm_free(map);
			return (NULL);
		}
		for (i = 0; i < body_len; i += sizeof(uint64_t)) {
			__sm_store_u64(&map->m_data[i],
			    __sm_bswap64(__sm_load_u64(&map->m_data[i])));
		}
	}
	/* Force m_data_used to its expected value: the first 4 bytes contain
	 * chunk_count, then we need to walk to compute total size.
	 * sm_open's pattern handles this. */
	map->m_data_used = body_len;

	/* Validate the result; reject malformed input. */
	map = __sm_canonicalize_owned(map);
	if (map == NULL) {
		return (NULL);
	}
	if (!sm_validate(map)) {
		sm_free(map);
		return (NULL);
	}
	return (map);
}

/**
 * @brief Copy a raw chunk (start offset + descriptor + vectors) into result.
 */
static bool
__sm_copy_chunk_to_result(sm_t **resultp, const uint8_t *chunk_ptr)
{
	__sm_chunk_t chunk;
	size_t chunk_bytes;
	chunk.m_data =
	    (__sm_bitvec_unaligned_t *)(chunk_ptr + SM_SIZEOF_OVERHEAD);
	chunk_bytes = SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
	if (!__sm_ensure_capacity(resultp, chunk_bytes)) {
		return (false);
	}
	if (SM_UNLIKELY(
	        !__sm_append_data(*resultp, chunk_ptr, chunk_bytes))) {
		return (false);
	}
	__sm_set_chunk_count(*resultp, __sm_get_chunk_count(*resultp) + 1);
	return (true);
}

/* -------------------------------------------------------------------
 * Set operations: chunk-merge intersection, difference, union
 * ------------------------------------------------------------------- */

/**
 * @brief Create a new sparsemap containing the intersection of a and b.
 *
 * Uses a two-pointer chunk merge walk for O(chunks) performance instead
 * of the previous O(cardinality x chunks) bit-by-bit scan+contains.
 */
sm_t *
sm_intersection(const sm_t *a, const sm_t *b)
{
	size_t a_count;
	size_t b_count;
	size_t cap;
	sm_t *result;
	uint8_t *ap;
	uint8_t *bp;
	size_t ai = 0, bi = 0;
	__sm_check_invariants(a);
	__sm_check_invariants(b);
	if (a == NULL || b == NULL) {
		return (NULL);
	}
	if (__sm_is_small(a) || __sm_is_small(b)) {
		bool oa, ob;
		const sm_t *va = __sm_chunk_view(a, &oa);
		const sm_t *vb = __sm_chunk_view(b, &ob);
		sm_t *r = (va == NULL || vb == NULL) ? NULL
		                                     : sm_intersection(va, vb);
		if (oa) sm_free((sm_t *)va);
		if (ob) sm_free((sm_t *)vb);
		return (r);
	}

	a_count = __sm_get_chunk_count(a);
	b_count = __sm_get_chunk_count(b);

	if (a_count == 0 || b_count == 0) {
		return (NULL);
	}

	cap = a->m_data_used;
	{
		size_t cap_b = b->m_data_used;
		if (cap_b > cap)
			cap = cap_b;
	}
	if (cap < 1024)
		cap = 1024;

	result = sparsemap(cap);
	if (result == NULL) {
		return (NULL);
	}

	ap = __sm_get_chunk_data(a, 0);
	bp = __sm_get_chunk_data(b, 0);

	while (ai < a_count && bi < b_count) {
		/* Read chunk a metadata */
		const __sm_idx_t a_start = __sm_load_idx((const uint8_t *)ap);
		__sm_chunk_t a_chunk;
		bool a_rle;
		size_t a_size;
		size_t a_end;
		const __sm_idx_t b_start = __sm_load_idx((const uint8_t *)bp);
		__sm_chunk_t b_chunk;
		bool b_rle;
		size_t b_size;
		size_t b_end;
		__sm_chunk_init(&a_chunk, ap + SM_SIZEOF_OVERHEAD);
		a_rle = SM_IS_CHUNK_RLE(&a_chunk);
		a_size = __sm_chunk_get_size(&a_chunk);
		a_end = (size_t)__sm_chunk_window_end(&a_chunk, a_start);

		/* Read chunk b metadata */
		__sm_chunk_init(&b_chunk, bp + SM_SIZEOF_OVERHEAD);
		b_rle = SM_IS_CHUNK_RLE(&b_chunk);
		b_size = __sm_chunk_get_size(&b_chunk);
		b_end = (size_t)__sm_chunk_window_end(&b_chunk, b_start);

		/* Prefetch next chunks */
		if (ai + 1 < a_count) {
			SM_PREFETCH(ap + SM_SIZEOF_OVERHEAD + a_size);
		}
		if (bi + 1 < b_count) {
			SM_PREFETCH(bp + SM_SIZEOF_OVERHEAD + b_size);
		}

		/* No overlap: a is entirely before b */
		if (a_end <= b_start) {
			ap += SM_SIZEOF_OVERHEAD + a_size;
			ai++;
			continue;
		}

		/* No overlap: b is entirely before a */
		if (b_end <= a_start) {
			bp += SM_SIZEOF_OVERHEAD + b_size;
			bi++;
			continue;
		}

		/* Chunks overlap. Handle the common aligned sparse case fast. */
		if (!a_rle && !b_rle && a_start == b_start) {
			/* Word-level AND of two aligned sparse chunks */
			__sm_bitvec_t aw[32], bw[32];
			int ac[32], bc[32];
			__sm_bitvec_t rw[32];
			int rc[32];
			__sm_bitvec_t desc;
			__sm_bitvec_t vecs[32];
			int nvecs;
			int i;
			__sm_expand_sparse_chunk(&a_chunk, aw, ac);
			__sm_expand_sparse_chunk(&b_chunk, bw, bc);

			__sm_words_and(rw, aw, bw);
			for (i = 0; i < (int)SM_FLAGS_PER_INDEX; i++) {
				rc[i] = (ac[i] && bc[i]) ? 1 : 0;
				if (!rc[i])
					rw[i] = 0;
			}

			if (__sm_encode_sparse_chunk(rw, rc, &desc, vecs,
			        &nvecs)) {
				if (!__sm_append_sparse_chunk(&result, a_start,
				        desc, vecs, nvecs)) {
					sm_free(result);
					return (NULL);
				}
			}
		} else if (a_rle && b_rle) {
			/* Both RLE: intersection is the overlap of two runs */
			const size_t a_len =
			    __sm_chunk_rle_get_length(&a_chunk);
			const size_t b_len =
			    __sm_chunk_rle_get_length(&b_chunk);
			/* a has set bits [a_start, a_start+a_len), b has [b_start, b_start+b_len) */
			const size_t overlap_start =
			    a_start > b_start ? a_start : b_start;
			const size_t a_set_end = (size_t)__sm_end(a_start, a_len);
			const size_t b_set_end = (size_t)__sm_end(b_start, b_len);
			const size_t overlap_end =
			    a_set_end < b_set_end ? a_set_end : b_set_end;
			/* Whole chunks as RLE, a sub-chunk tail as words: a
			 * tight capacity let a later sm_add land inside it. */
			if (!__sm_append_run(&result, overlap_start,
			        overlap_end)) {
				sm_free(result);
				return (NULL);
			}
		} else {
			/* Mixed types: expand both to words, AND, encode.
			 * Use the sparse chunk's start as the target alignment. */
			__sm_bitvec_t aw[SM_FLAGS_PER_INDEX],
			    bw[SM_FLAGS_PER_INDEX];
			int ac[SM_FLAGS_PER_INDEX], bc[SM_FLAGS_PER_INDEX];
			__sm_idx_t result_start;
			__sm_bitvec_t rw[SM_FLAGS_PER_INDEX];
			int rc[SM_FLAGS_PER_INDEX];
			__sm_bitvec_t desc;
			__sm_bitvec_t vecs[SM_FLAGS_PER_INDEX];
			int nvecs;
			int i;

			if (!a_rle && !b_rle) {
				/* Both sparse but misaligned (shouldn't normally happen) */
				__sm_expand_sparse_chunk(&a_chunk, aw, ac);
				__sm_expand_sparse_chunk(&b_chunk, bw, bc);
				result_start = a_start;
			} else if (a_rle && !b_rle) {
				/* a is RLE, b is sparse: expand a into b's alignment */
				__sm_expand_sparse_chunk(&b_chunk, bw, bc);
				__sm_expand_rle_as_words(&a_chunk, a_start,
				    b_start, aw, ac, bc);
				result_start = b_start;
			} else if (!a_rle && b_rle) {
				/* a is sparse, b is RLE: expand b into a's alignment */
				__sm_expand_sparse_chunk(&a_chunk, aw, ac);
				__sm_expand_rle_as_words(&b_chunk, b_start,
				    a_start, bw, bc, ac);
				result_start = a_start;
			} else {
				/* Both RLE: already handled above, should not reach here */
				result_start = a_start;
				for (i = 0; i < (int)SM_FLAGS_PER_INDEX;
				     i++) {
					aw[i] = bw[i] = 0;
					ac[i] = bc[i] = 0;
				}
			}

			__sm_words_and(rw, aw, bw);
			for (i = 0; i < (int)SM_FLAGS_PER_INDEX; i++) {
				rc[i] = (ac[i] && bc[i]) ? 1 : 0;
				if (!rc[i])
					rw[i] = 0;
			}

			if (__sm_encode_sparse_chunk(rw, rc, &desc, vecs,
			        &nvecs)) {
				if (!__sm_append_sparse_chunk(&result,
				        result_start, desc, vecs, nvecs)) {
					sm_free(result);
					return (NULL);
				}
			}
		}

		/* Advance whichever chunk ends first */
		if (a_end <= b_end) {
			ap += SM_SIZEOF_OVERHEAD + a_size;
			ai++;
		}
		if (b_end <= a_end) {
			bp += SM_SIZEOF_OVERHEAD + b_size;
			bi++;
		}
	}

	if (__sm_get_chunk_count(result) == 0) {
		sm_free(result);
		return (NULL);
	}

	__sm_try_demote(result);
	return (result);
}

/**
 * @brief Emit set bits from a chunk within [from, to) into result.
 *
 * For sparse chunks, uses expand-mask-encode for bulk processing.
 * For RLE chunks, emits a single RLE chunk covering the set bit range.
 */
static bool
__sm_emit_chunk_bits(sm_t **resultp, const __sm_chunk_t *chunk, bool is_rle,
    __sm_idx_t chunk_start, size_t from, size_t to)
{
	__sm_bitvec_t words[SM_FLAGS_PER_INDEX];
	int cap_flags[SM_FLAGS_PER_INDEX];
	size_t rel_from;
	size_t rel_to;
	int start_word;
	int end_word;
	__sm_bitvec_t desc;
	__sm_bitvec_t vecs[SM_FLAGS_PER_INDEX];
	int nvecs;
	int i;
	if (from >= to)
		return (true);

	if (is_rle) {
		const size_t len = __sm_chunk_rle_get_length(chunk);
		const size_t set_start = (size_t)chunk_start;
		const size_t set_end = (size_t)__sm_end(set_start, len);
		const size_t emit_start = from > set_start ? from : set_start;
		const size_t emit_end = to < set_end ? to : set_end;
		if (emit_start < emit_end) {
			/*
			 * The clipped run [emit_start, emit_end) must be laid
			 * down as proper, chunk-aligned output chunk(s): a chunk
			 * start has to be a multiple of SM_CHUNK_MAX_CAPACITY.
			 * Appending the raw emit_start as an RLE chunk start was
			 * the 5.8.1 misalignment bug -- it produced a map whose
			 * membership was correct but which failed sm_validate,
			 * and for a long clip it emitted one over-length RLE
			 * chunk spanning many 2048 windows.  Route the run
			 * through the same ordered emitter the other set ops use
			 * (__sm_emit_run), which splits the run at chunk
			 * boundaries, anchors each output chunk at its aligned
			 * floor, and forwards the sub-chunk head/tail to the
			 * words path.  A fresh emitter per call is correct: the
			 * difference sweep appends output chunks in ascending,
			 * non-overlapping order, so flushing here before
			 * returning never collides with a later append.
			 */
			__sm_emitter_t em;
			memset(&em, 0, sizeof(em));
			em.resultp = resultp;
			if (!__sm_emit_run(&em, (uint64_t)emit_start,
			        (uint64_t)emit_end)) {
				return (false);
			}
			return (__sm_emit_flush(&em));
		}
		return (true);
	}

	/* Sparse: expand, mask to [from, to) range, encode and append */
	__sm_expand_sparse_chunk(chunk, words, cap_flags);

	/* Mask out bits outside [from, to) range relative to chunk_start */
	rel_from = from - (size_t)chunk_start;
	rel_to = to - (size_t)chunk_start;
	start_word = (int)(rel_from / SM_BITS_PER_VECTOR);
	end_word =
	    (int)((rel_to + SM_BITS_PER_VECTOR - 1) / SM_BITS_PER_VECTOR);

	/* Zero words entirely before the range */
	for (i = 0; i < start_word && i < (int)SM_FLAGS_PER_INDEX; i++) {
		words[i] = 0;
		cap_flags[i] = 0;
	}

	/* Mask partial start word */
	if (start_word < (int)SM_FLAGS_PER_INDEX) {
		const size_t start_bit = rel_from % SM_BITS_PER_VECTOR;
		if (start_bit > 0) {
			words[start_word] &= ~((__sm_bitvec_t)0) << start_bit;
		}
	}

	/* Zero words entirely after the range */
	for (i = end_word; i < (int)SM_FLAGS_PER_INDEX; i++) {
		words[i] = 0;
		cap_flags[i] = 0;
	}

	/* Mask partial end word */
	if (end_word > 0 && end_word <= (int)SM_FLAGS_PER_INDEX) {
		const size_t end_bit = rel_to % SM_BITS_PER_VECTOR;
		if (end_bit > 0) {
			words[end_word - 1] &=
			    ((__sm_bitvec_t)1 << end_bit) - 1;
		}
	}

	if (__sm_encode_sparse_chunk(words, cap_flags, &desc, vecs, &nvecs)) {
		if (!__sm_append_sparse_chunk(resultp, chunk_start, desc, vecs,
		        nvecs)) {
			return (false);
		}
	}
	return (true);
}

/**
 * @brief Create a new sparsemap containing the difference a \ b (bits in a but not in b).
 *
 * Uses a two-pointer chunk merge walk with a cursor to track progress
 * through each a chunk, preventing double-counting when one a chunk
 * overlaps with multiple b chunks.
 */
sm_t *
sm_difference(const sm_t *a, const sm_t *b)
{
	size_t a_count;
	size_t b_count;
	size_t cap;
	sm_t *result;
	uint8_t *ap;
	uint8_t *bp;
	size_t ai = 0, bi = 0;
	__sm_check_invariants(a);
	__sm_check_invariants(b);
	if (a == NULL) {
		return (NULL);
	}
	if (__sm_is_small(a) || __sm_is_small(b)) {
		bool oa, ob;
		const sm_t *va = __sm_chunk_view(a, &oa);
		const sm_t *vb = __sm_chunk_view(b, &ob);
		sm_t *r = (va == NULL || (b != NULL && vb == NULL))
		    ? NULL
		    : sm_difference(va, vb);
		if (oa) sm_free((sm_t *)va);
		if (ob) sm_free((sm_t *)vb);
		return (r);
	}

	a_count = __sm_get_chunk_count(a);
	if (a_count == 0) {
		return (NULL);
	}

	/* If b is NULL or empty, return a copy of a */
	if (b == NULL || __sm_get_chunk_count(b) == 0) {
		return (sm_copy(a));
	}

	b_count = __sm_get_chunk_count(b);

	cap = a->m_data_used;
	if (cap < 1024)
		cap = 1024;

	result = sparsemap(cap);
	if (result == NULL) {
		return (NULL);
	}

	ap = __sm_get_chunk_data(a, 0);
	bp = __sm_get_chunk_data(b, 0);

	while (ai < a_count) {
		/* Read chunk a metadata */
		const __sm_idx_t a_start = __sm_load_idx((const uint8_t *)ap);
		__sm_chunk_t a_chunk;
		size_t a_cursor;
		uint8_t *bp_save;
		size_t bi_save;
		bool a_rle;
		size_t a_size;
		size_t a_end;
		__sm_chunk_init(&a_chunk, ap + SM_SIZEOF_OVERHEAD);
		a_rle = SM_IS_CHUNK_RLE(&a_chunk);
		a_size = __sm_chunk_get_size(&a_chunk);
		a_end = (size_t)__sm_chunk_window_end(&a_chunk, a_start);

		/* Prefetch next a chunk */
		if (ai + 1 < a_count) {
			SM_PREFETCH(ap + SM_SIZEOF_OVERHEAD + a_size);
		}

		/* If b is exhausted, copy remaining a chunks */
		if (bi >= b_count) {
			if (!__sm_copy_chunk_to_result(&result, ap)) {
				sm_free(result);
				return (NULL);
			}
			ap += SM_SIZEOF_OVERHEAD + a_size;
			ai++;
			continue;
		}

		/* Cursor: tracks how far into this a chunk we've processed */
		a_cursor = (size_t)a_start;

		/* Save b state so we can iterate b within this a chunk */
		bp_save = bp;
		bi_save = bi;

		/* Process all b chunks that overlap with this a chunk */
		while (bi < b_count) {
			const __sm_idx_t b_start =
			    __sm_load_idx((const uint8_t *)bp);
			__sm_chunk_t b_chunk;
			bool b_rle;
			size_t ov_start;
			size_t ov_end;
			size_t b_size;
			size_t b_end;
			__sm_chunk_init(&b_chunk, bp + SM_SIZEOF_OVERHEAD);
			b_rle = SM_IS_CHUNK_RLE(&b_chunk);
			b_size = __sm_chunk_get_size(&b_chunk);
			b_end =
			    (size_t)__sm_chunk_window_end(&b_chunk, b_start);

			/* b is past a: no more overlaps for this a chunk */
			if (a_end <= (size_t)b_start)
				break;

			/* b is entirely before cursor: skip b */
			if (b_end <= a_cursor) {
				bp += SM_SIZEOF_OVERHEAD + b_size;
				bi++;
				continue;
			}

			/* Overlap region */
			ov_start = (size_t)b_start > a_cursor ?
			    (size_t)b_start :
			    a_cursor;
			ov_end = a_end < b_end ? a_end : b_end;

			/* Emit a's surviving bits in the gap [a_cursor, ov_start) */
			if (!__sm_emit_chunk_bits(&result, &a_chunk, a_rle,
			        a_start, a_cursor, ov_start)) {
				sm_free(result);
				return (NULL);
			}

			/* Process overlap: aligned sparse fast path */
			if (a_rle && b_rle) {
				/*
				 * Both RLE.  sm_union and sm_intersection each
				 * have an explicit a_rle && b_rle branch;
				 * difference did not, so both-RLE overlaps fell
				 * through to the misaligned fallback below,
				 * whose `else` arm assumed it was unreachable
				 * and zeroed the word buffers -- silently
				 * dropping every surviving bit of a.  It showed
				 * up as sm_difference([0,16384), [0,16357))
				 * returning empty instead of the 27-bit tail,
				 * for any two RLE runs where b covers a prefix
				 * of a.
				 *
				 * A run can be much longer than the 2048-bit
				 * word window, so this cannot be done by
				 * expanding into words.  Work on the runs
				 * directly: within the overlap, a's set bits
				 * survive exactly where b's run does not reach.
				 */
				const size_t b_set_end = (size_t)__sm_end(b_start,
				    __sm_chunk_rle_get_length(&b_chunk));

				/* a's bits before b's run starts. */
				if (ov_start < (size_t)b_start) {
					const size_t upto =
					    ov_end < (size_t)b_start ?
					    ov_end :
					    (size_t)b_start;
					if (!__sm_emit_chunk_bits(&result,
					        &a_chunk, a_rle, a_start,
					        ov_start, upto)) {
						sm_free(result);
						return (NULL);
					}
				}

				/* a's bits after b's run ends. */
				if (b_set_end < ov_end) {
					const size_t from =
					    b_set_end > ov_start ? b_set_end :
					                           ov_start;
					if (!__sm_emit_chunk_bits(&result,
					        &a_chunk, a_rle, a_start, from,
					        ov_end)) {
						sm_free(result);
						return (NULL);
					}
				}
				a_cursor = ov_end;
			} else if (!a_rle && !b_rle && a_start == b_start) {
				__sm_bitvec_t aw[32], bw[32];
				int ac[32], bc[32];
				__sm_bitvec_t rw[32];
				int rc[32];
				__sm_bitvec_t desc;
				__sm_bitvec_t vecs[32];
				int nvecs;
				int i;
				__sm_expand_sparse_chunk(&a_chunk, aw, ac);
				__sm_expand_sparse_chunk(&b_chunk, bw, bc);

				__sm_words_andnot(rw, aw, bw);
				for (i = 0; i < (int)SM_FLAGS_PER_INDEX;
				     i++) {
					if (ac[i]) {
						if (!bc[i])
							rw[i] = aw
							    [i]; /* b has no cap: keep a unchanged */
						rc[i] = 1;
					} else {
						rw[i] = 0;
						rc[i] = 0;
					}
				}

				if (__sm_encode_sparse_chunk(rw, rc, &desc,
				        vecs, &nvecs)) {
					if (!__sm_append_sparse_chunk(&result,
					        a_start, desc, vecs, nvecs)) {
						sm_free(result);
						return (NULL);
					}
				}
				a_cursor =
				    a_end; /* entire a chunk handled by word-level op */
			} else {
				/* Mixed types: expand both to words, AND-NOT, encode */
				__sm_bitvec_t aw2[SM_FLAGS_PER_INDEX],
				    bw2[SM_FLAGS_PER_INDEX];
				int ac2[SM_FLAGS_PER_INDEX],
				    bc2[SM_FLAGS_PER_INDEX];
				__sm_idx_t result_start;
				__sm_bitvec_t rw2[SM_FLAGS_PER_INDEX];
				int rc2[SM_FLAGS_PER_INDEX];
				__sm_bitvec_t desc2;
				__sm_bitvec_t vecs2[SM_FLAGS_PER_INDEX];
				int nvecs2;
				int i;

				if (a_rle && !b_rle) {
					/* a is RLE, b is sparse.  a's run
					 * covers the whole window, including
					 * slots b's NONE flags leave out
					 * (NULL flags). */
					__sm_expand_sparse_chunk(&b_chunk, bw2,
					    bc2);
					__sm_expand_rle_as_words(&a_chunk,
					    a_start, b_start, aw2, ac2, NULL);
					result_start = b_start;
				} else if (!a_rle && b_rle) {
					/* a is sparse, b is RLE */
					__sm_expand_sparse_chunk(&a_chunk, aw2,
					    ac2);
					__sm_expand_rle_as_words(&b_chunk,
					    b_start, a_start, bw2, bc2, ac2);
					result_start = a_start;
				} else if (!a_rle && !b_rle) {
					/* Both sparse but misaligned */
					__sm_expand_sparse_chunk(&a_chunk, aw2,
					    ac2);
					__sm_expand_sparse_chunk(&b_chunk, bw2,
					    bc2);
					result_start = a_start;
				} else {
					/* Both RLE: should not reach here (handled by emit_chunk_bits path) */
					result_start = a_start;
					for (i = 0;
					     i < (int)SM_FLAGS_PER_INDEX; i++) {
						aw2[i] = bw2[i] = 0;
						ac2[i] = bc2[i] = 0;
					}
				}

				__sm_words_andnot(rw2, aw2, bw2);
				for (i = 0; i < (int)SM_FLAGS_PER_INDEX;
				     i++) {
					if (ac2[i]) {
						if (!bc2[i])
							rw2[i] = aw2
							    [i]; /* b has no cap: keep a unchanged */
						rc2[i] = 1;
					} else {
						rw2[i] = 0;
						rc2[i] = 0;
					}
				}

				if (__sm_encode_sparse_chunk(rw2, rc2, &desc2,
				        vecs2, &nvecs2)) {
					if (!__sm_append_sparse_chunk(&result,
					        result_start, desc2, vecs2,
					        nvecs2)) {
						sm_free(result);
						return (NULL);
					}
				}
				/* A sparse a was expanded and emitted whole, so
				 * it is consumed even when b's run ends inside it;
				 * stopping at ov_end re-emitted a's tail at the
				 * same start (two chunks, one start). */
				a_cursor = a_rle ? ov_end : a_end;
			}

			/* Advance b if it ends within or at a's boundary */
			if (b_end <= a_end) {
				bp += SM_SIZEOF_OVERHEAD + b_size;
				bi++;
			}
			/* If a ends within b, we're done with this a chunk */
			if (a_end <= b_end)
				break;
		}

		/* Emit remaining a bits [a_cursor, a_end) that had no b overlap */
		if (a_cursor < a_end) {
			if (!__sm_emit_chunk_bits(&result, &a_chunk, a_rle,
			        a_start, a_cursor, a_end)) {
				sm_free(result);
				return (NULL);
			}
		}

		/* Restore b pointer: next a chunk may overlap with same b chunks.
       But we only need b chunks that haven't been fully passed yet.
       Keep bi/bp at the furthest b that still overlaps or is ahead. */
		(void)bp_save;
		(void)bi_save;

		ap += SM_SIZEOF_OVERHEAD + a_size;
		ai++;
	}

	if (__sm_get_chunk_count(result) == 0) {
		sm_free(result);
		return (NULL);
	}

	__sm_try_demote(result);
	return (result);
}

/**
 * @brief Create a new sparsemap containing the union of a and b.
 *
 * Uses a two-pointer chunk merge walk for O(chunks) performance instead
 * of the previous O(cardinality x chunks) in-place mutation.  Cursors
 * track partially-consumed chunks when one chunk extends past the other.
 *
 * Fast paths:
 *   - Aligned sparse chunks: word-level OR via expand/encode helpers.
 *   - Both RLE chunks: direct run merge (handles contiguous and gapped runs).
 *   - Mixed/misaligned: bit-by-bit OR bounded by sparse chunk capacity.
 *
 * @param[in] a  First input sparsemap.
 * @param[in] b  Second input sparsemap.
 * @returns A newly allocated sparsemap (caller must free()), or NULL on
 *          allocation failure or if both inputs are empty/NULL.
 */
sm_t *
sm_union(const sm_t *a, const sm_t *b)
{
	size_t a_count;
	size_t b_count;
	size_t cap;
	sm_t *result;
	uint8_t *ap;
	uint8_t *bp;
	size_t ai = 0, bi = 0;
	/* Cursors track how far into each current chunk we've already emitted.
     A value of 0 means "fresh chunk" (reset after advancing).  When a
     chunk is partially consumed, the cursor holds the absolute bit
     position up to which bits have been emitted. */
	size_t a_cursor = 0;
	size_t b_cursor = 0;
	__sm_check_invariants(a);
	__sm_check_invariants(b);
	if (a == NULL && b == NULL) {
		return (NULL);
	}
	if (__sm_is_small(a) || __sm_is_small(b)) {
		bool oa, ob;
		const sm_t *va = __sm_chunk_view(a, &oa);
		const sm_t *vb = __sm_chunk_view(b, &ob);
		sm_t *r = ((a != NULL && va == NULL) ||
		              (b != NULL && vb == NULL))
		    ? NULL
		    : sm_union(va, vb);
		if (oa) sm_free((sm_t *)va);
		if (ob) sm_free((sm_t *)vb);
		return (r);
	}

	a_count = a ? __sm_get_chunk_count(a) : 0;
	b_count = b ? __sm_get_chunk_count(b) : 0;

	if (a_count == 0 && b_count == 0) {
		return (NULL);
	}
	if (a_count == 0) {
		return (sm_copy(b));
	}
	if (b_count == 0) {
		return (sm_copy(a));
	}

	/* Allocate result with combined data size (worst case: no overlap). */
	cap = a->m_data_used + b->m_data_used;
	if (cap < 1024)
		cap = 1024;

	result = sparsemap(cap);
	if (result == NULL) {
		return (NULL);
	}

	ap = __sm_get_chunk_data(a, 0);
	bp = __sm_get_chunk_data(b, 0);

	while (ai < a_count && bi < b_count) {
		/* ---- Read chunk a metadata ---- */
		const __sm_idx_t a_start = __sm_load_idx((const uint8_t *)ap);
		__sm_chunk_t a_chunk;
		bool a_rle;
		size_t a_size;
		size_t a_end;
		const __sm_idx_t b_start = __sm_load_idx((const uint8_t *)bp);
		__sm_chunk_t b_chunk;
		bool b_rle;
		size_t b_size;
		size_t b_end;
		__sm_chunk_init(&a_chunk, ap + SM_SIZEOF_OVERHEAD);
		a_rle = SM_IS_CHUNK_RLE(&a_chunk);
		a_size = __sm_chunk_get_size(&a_chunk);
		a_end = (size_t)__sm_chunk_window_end(&a_chunk, a_start);

		/* Ensure cursor is at least at chunk start. */
		if (a_cursor < (size_t)a_start)
			a_cursor = (size_t)a_start;

		/* ---- Read chunk b metadata ---- */
		__sm_chunk_init(&b_chunk, bp + SM_SIZEOF_OVERHEAD);
		b_rle = SM_IS_CHUNK_RLE(&b_chunk);
		b_size = __sm_chunk_get_size(&b_chunk);
		b_end = (size_t)__sm_chunk_window_end(&b_chunk, b_start);

		if (b_cursor < (size_t)b_start)
			b_cursor = (size_t)b_start;

		/* Prefetch next chunks for the merge loop. */
		if (ai + 1 < a_count)
			SM_PREFETCH(ap + SM_SIZEOF_OVERHEAD + a_size);
		if (bi + 1 < b_count)
			SM_PREFETCH(bp + SM_SIZEOF_OVERHEAD + b_size);

		/* ---- No overlap: a's remaining range ends before b's ---- */
		if (a_end <= b_cursor) {
			if (a_cursor == (size_t)a_start) {
				if (!__sm_copy_chunk_to_result(&result, ap))
					goto fail;
			} else {
				if (!__sm_emit_chunk_bits(&result, &a_chunk,
				        a_rle, a_start, a_cursor, a_end))
					goto fail;
			}
			ap += SM_SIZEOF_OVERHEAD + a_size;
			ai++;
			a_cursor = 0;
			continue;
		}

		/* ---- No overlap: b's remaining range ends before a's ---- */
		if (b_end <= a_cursor) {
			if (b_cursor == (size_t)b_start) {
				if (!__sm_copy_chunk_to_result(&result, bp))
					goto fail;
			} else {
				if (!__sm_emit_chunk_bits(&result, &b_chunk,
				        b_rle, b_start, b_cursor, b_end))
					goto fail;
			}
			bp += SM_SIZEOF_OVERHEAD + b_size;
			bi++;
			b_cursor = 0;
			continue;
		}

		/* ---- Chunks overlap.  Compute overlap bounds. ---- */
		{
		const size_t ov_start =
		    a_cursor > b_cursor ? a_cursor : b_cursor;
		const size_t ov_end = a_end < b_end ? a_end : b_end;

		/* ---- Fast path: both sparse, aligned ---- */
		/* When aligned, handle the full chunk with per-cursor masking.
       This avoids creating separate pre-overlap chunks at the same start. */
		if (!a_rle && !b_rle && a_start == b_start) {
			__sm_bitvec_t aw[SM_FLAGS_PER_INDEX],
			    bw[SM_FLAGS_PER_INDEX];
			int ac[SM_FLAGS_PER_INDEX], bc[SM_FLAGS_PER_INDEX];
			__sm_bitvec_t rw[SM_FLAGS_PER_INDEX];
			int rc[SM_FLAGS_PER_INDEX];
			__sm_bitvec_t desc;
			__sm_bitvec_t vecs[SM_FLAGS_PER_INDEX];
			int nvecs;
			int i;
			__sm_expand_sparse_chunk(&a_chunk, aw, ac);
			__sm_expand_sparse_chunk(&b_chunk, bw, bc);

			/* Mask a's words before a_cursor */
			if (a_cursor > (size_t)a_start) {
				const size_t rel = a_cursor - (size_t)a_start;
				const int sw = (int)(rel / SM_BITS_PER_VECTOR);
				const size_t sb = rel % SM_BITS_PER_VECTOR;
				for (i = 0;
				     i < sw && i < (int)SM_FLAGS_PER_INDEX;
				     i++) {
					aw[i] = 0;
					ac[i] = 0;
				}
				if (sb > 0 && sw < (int)SM_FLAGS_PER_INDEX) {
					aw[sw] &= ~((__sm_bitvec_t)0) << sb;
				}
			}

			/* Mask b's words before b_cursor */
			if (b_cursor > (size_t)b_start) {
				const size_t rel = b_cursor - (size_t)b_start;
				const int sw = (int)(rel / SM_BITS_PER_VECTOR);
				const size_t sb = rel % SM_BITS_PER_VECTOR;
				for (i = 0;
				     i < sw && i < (int)SM_FLAGS_PER_INDEX;
				     i++) {
					bw[i] = 0;
					bc[i] = 0;
				}
				if (sb > 0 && sw < (int)SM_FLAGS_PER_INDEX) {
					bw[sw] &= ~((__sm_bitvec_t)0) << sb;
				}
			}

			__sm_words_or(rw, aw, bw);
			for (i = 0; i < (int)SM_FLAGS_PER_INDEX; i++) {
				rc[i] = (ac[i] || bc[i]) ? 1 : 0;
			}

			if (__sm_encode_sparse_chunk(rw, rc, &desc, vecs,
			        &nvecs)) {
				if (!__sm_append_sparse_chunk(&result, a_start,
				        desc, vecs, nvecs))
					goto fail;
			}

			/* Both chunks fully consumed. */
			ap += SM_SIZEOF_OVERHEAD + a_size;
			ai++;
			a_cursor = 0;
			bp += SM_SIZEOF_OVERHEAD + b_size;
			bi++;
			b_cursor = 0;

		} else {
			/* Emit pre-overlap bits from whichever cursor is behind. */
			if (a_cursor < ov_start) {
				if (!__sm_emit_chunk_bits(&result, &a_chunk,
				        a_rle, a_start, a_cursor, ov_start))
					goto fail;
				a_cursor = ov_start;
			}
			if (b_cursor < ov_start) {
				if (!__sm_emit_chunk_bits(&result, &b_chunk,
				        b_rle, b_start, b_cursor, ov_start))
					goto fail;
				b_cursor = ov_start;
			}

			if (a_rle && b_rle) {
				/* ---- Both RLE: merge set-bit runs in [ov_start, ov_end) ---- */
				const size_t a_len =
				    __sm_chunk_rle_get_length(&a_chunk);
				const size_t b_len =
				    __sm_chunk_rle_get_length(&b_chunk);

				/* Clamp each run to the overlap window. */
				const size_t a_set_end =
				    (size_t)__sm_end(a_start, a_len);
				const size_t b_set_end =
				    (size_t)__sm_end(b_start, b_len);
				const size_t as = ov_start > (size_t)a_start ?
				    ov_start :
				    (size_t)a_start;
				const size_t ae =
				    ov_end < a_set_end ? ov_end : a_set_end;
				const size_t bs = ov_start > (size_t)b_start ?
				    ov_start :
				    (size_t)b_start;
				const size_t be =
				    ov_end < b_set_end ? ov_end : b_set_end;

				const bool a_has = as < ae;
				const bool b_has = bs < be;

				if (a_has && b_has) {
					const size_t min_s = as < bs ? as : bs;
					const size_t max_e = ae > be ? ae : be;
					/* Check if runs overlap or are adjacent. */
					const size_t earlier_e =
					    as <= bs ? ae : be;
					const size_t later_s =
					    as <= bs ? bs : as;

					/* min_s / r1_s / r2_s derive from the
					 * cursors, so they need not be aligned:
					 * __sm_append_run keeps chunks aligned. */
					if (earlier_e >= later_s) {
						/* Contiguous: single merged run. */
						if (!__sm_append_run(&result, min_s,
						        max_e))
							goto fail;
					} else {
						/* Gap between runs: two runs. */
						if (!__sm_append_run(&result,
						        as <= bs ? as : bs,
						        as <= bs ? ae : be) ||
						    !__sm_append_run(&result,
						        as <= bs ? bs : as,
						        as <= bs ? be : ae))
							goto fail;
					}
				} else if (a_has) {
					if (!__sm_append_run(&result, as, ae))
						goto fail;
				} else if (b_has) {
					if (!__sm_append_run(&result, bs, be))
						goto fail;
				}
				/* else: no set bits in overlap -- nothing to emit. */

				a_cursor = ov_end;
				b_cursor = ov_end;
				if (a_cursor >= a_end) {
					ap += SM_SIZEOF_OVERHEAD + a_size;
					ai++;
					a_cursor = 0;
				}
				if (b_cursor >= b_end) {
					bp += SM_SIZEOF_OVERHEAD + b_size;
					bi++;
					b_cursor = 0;
				}

			} else {
				/* ---- Mixed types or misaligned sparse: expand-OR-encode ---- */
				__sm_bitvec_t aw2[SM_FLAGS_PER_INDEX],
				    bw2[SM_FLAGS_PER_INDEX];
				int ac2[SM_FLAGS_PER_INDEX],
				    bc2[SM_FLAGS_PER_INDEX];
				__sm_idx_t result_start;
				__sm_bitvec_t rw2[SM_FLAGS_PER_INDEX];
				int rc2[SM_FLAGS_PER_INDEX];
				__sm_bitvec_t desc2;
				__sm_bitvec_t vecs2[SM_FLAGS_PER_INDEX];
				int nvecs2;
				int i;

				/* The run's bits cover the whole window,
				 * even where NONE slots cut the sparse side
				 * short: expand it at full capacity (NULL
				 * flags). */
				if (a_rle && !b_rle) {
					__sm_expand_sparse_chunk(&b_chunk, bw2,
					    bc2);
					__sm_expand_rle_as_words(&a_chunk,
					    a_start, b_start, aw2, ac2, NULL);
					result_start = b_start;
				} else if (!a_rle && b_rle) {
					__sm_expand_sparse_chunk(&a_chunk, aw2,
					    ac2);
					__sm_expand_rle_as_words(&b_chunk,
					    b_start, a_start, bw2, bc2, NULL);
					result_start = a_start;
				} else if (!a_rle && !b_rle) {
					__sm_expand_sparse_chunk(&a_chunk, aw2,
					    ac2);
					__sm_expand_sparse_chunk(&b_chunk, bw2,
					    bc2);
					result_start = a_start;
				} else {
					/* Both RLE: handled above, should not reach here */
					result_start = a_start;
					for (i = 0;
					     i < (int)SM_FLAGS_PER_INDEX; i++) {
						aw2[i] = bw2[i] = 0;
						ac2[i] = bc2[i] = 0;
					}
				}

				__sm_words_or(rw2, aw2, bw2);
				for (i = 0; i < (int)SM_FLAGS_PER_INDEX;
				     i++) {
					rc2[i] = (ac2[i] || bc2[i]) ? 1 : 0;
				}

				if (__sm_encode_sparse_chunk(rw2, rc2, &desc2,
				        vecs2, &nvecs2)) {
					if (!__sm_append_sparse_chunk(&result,
					        result_start, desc2, vecs2,
					        nvecs2))
						goto fail;
				}

				/* The sparse side was expanded and emitted whole,
				 * so it is consumed even when the other side's
				 * run ends inside it.  Advancing it only to ov_end
				 * re-emitted its tail later at the same start:
				 * two chunks with one start, sm_validate false,
				 * the tail counted twice. */
				a_cursor = a_rle ? ov_end : a_end;
				b_cursor = b_rle ? ov_end : b_end;
				if (a_cursor >= a_end) {
					ap += SM_SIZEOF_OVERHEAD + a_size;
					ai++;
					a_cursor = 0;
				}
				if (b_cursor >= b_end) {
					bp += SM_SIZEOF_OVERHEAD + b_size;
					bi++;
					b_cursor = 0;
				}
			}
		}
		}
	}

	/* Copy remaining chunks from whichever map is not exhausted. */
	while (ai < a_count) {
		const __sm_idx_t start = __sm_load_idx((const uint8_t *)ap);
		__sm_chunk_t c;
		size_t sz;
		__sm_chunk_init(&c, ap + SM_SIZEOF_OVERHEAD);
		sz = __sm_chunk_get_size(&c);
		if (a_cursor > 0 && a_cursor > (size_t)start) {
			/* Partially consumed: emit only remaining bits. */
			const bool rle = SM_IS_CHUNK_RLE(&c);
			const size_t cap_bits = __sm_chunk_get_capacity(&c);
			if (!__sm_emit_chunk_bits(&result, &c, rle, start,
			        a_cursor, (size_t)__sm_end(start, cap_bits)))
				goto fail;
		} else {
			if (!__sm_copy_chunk_to_result(&result, ap))
				goto fail;
		}
		ap += SM_SIZEOF_OVERHEAD + sz;
		ai++;
		a_cursor = 0;
	}
	while (bi < b_count) {
		const __sm_idx_t start = __sm_load_idx((const uint8_t *)bp);
		__sm_chunk_t c;
		size_t sz;
		__sm_chunk_init(&c, bp + SM_SIZEOF_OVERHEAD);
		sz = __sm_chunk_get_size(&c);
		if (b_cursor > 0 && b_cursor > (size_t)start) {
			const bool rle = SM_IS_CHUNK_RLE(&c);
			const size_t cap_bits = __sm_chunk_get_capacity(&c);
			if (!__sm_emit_chunk_bits(&result, &c, rle, start,
			        b_cursor, (size_t)__sm_end(start, cap_bits)))
				goto fail;
		} else {
			if (!__sm_copy_chunk_to_result(&result, bp))
				goto fail;
		}
		bp += SM_SIZEOF_OVERHEAD + sz;
		bi++;
		b_cursor = 0;
	}

	if (__sm_get_chunk_count(result) == 0) {
		sm_free(result);
		return (NULL);
	}

	__sm_try_demote(result);
	return (result);

fail:
	sm_free(result);
	return (NULL);
}

/* -------------------------------------------------------------------
 * Split, select, rank, and span
 * ------------------------------------------------------------------- */

static uint64_t
__sm_split_body(sm_t *map, uint64_t idx, sm_t *other)
{
	size_t i;
	size_t count;
	bool in_middle = false;
	uint8_t *src;
	uint8_t *dst;
	size_t split_offset;
	size_t chunks_to_move;
	uint8_t *map_end;
	if (map == NULL || other == NULL) {
		errno = EINVAL;
		return (SM_IDX_MAX);
	}
	__sm_card_invalidate(map);
	__sm_card_invalidate(other);
	/* Split walks raw chunks; give it a chunk-mode map and an empty
	 * chunk-mode destination.  Promote in place (within capacity) if
	 * `map` is small; the destination is cleared to chunk-empty. */
	if (__sm_is_small(map)) {
		if (!__sm_promote(map)) {
			errno = ENOSPC;
			return (SM_IDX_MAX);
		}
	}
	if (__sm_is_small(other)) {
		sm_clear(other);
	}
	__sm_check_invariants(map);
	__sm_check_invariants(other);
	count = __sm_get_chunk_count(map);

	__sm_assert(sm_rank(other, 0, SM_IDX_MAX, true) == 0);

	/*
	 * According to the API when idx is SM_IDX_MAX the client is
	 * requesting that we divide the bits in two equal portions, so we
	 * calculate that index here.
	 */
	if (idx == SM_IDX_MAX) {
		const uint64_t begin = sm_minimum(map);
		const uint64_t end = sm_maximum(map);
		if (begin != end) {
			const size_t rank = sm_rank(map, begin, end, true);
			idx = sm_select(map, rank / 2, true);
		} else {
			return (SM_IDX_MAX);
		}
	}

	/* Is the index beyond the last bit set in the source? */
	if (idx > sm_maximum(map)) {
		return (idx);
	}

	/*
	 * Here's how this is going to work, there are three phases.
	 * 1) Skip over any chunks before the idx.
	 * 2) If the idx falls within a chunk, ...
	 *  2a) If that chunk is RLE, separate the RLE into two or three chunks
	 *  2b) Recursively call sm_split() because now we have a sparse chunk
	 * 3) Split the sparse chunk
	 * 4) Keep half in the src and insert the other half into the dst
	 * 5) Move any remaining chunks to dst.
	 */
	src = __sm_get_chunk_data(map, 0);
	dst = __sm_get_chunk_end(other);

	/* (1): skip over chunks that are entirely to the left. */
	for (i = 0; i < count; i++) {
		const __sm_idx_t start = __sm_load_idx((const uint8_t *)src);
		__sm_chunk_t chunk;
		if (start == idx) {
			break;
		}
		__sm_chunk_init(&chunk, src + SM_SIZEOF_OVERHEAD);
		/* An RLE chunk whose run ends at or below idx holds only
		 * members below idx, even when its capacity reaches past
		 * idx: it stays in `map` whole, like a chunk entirely to the
		 * left.  Separating it at idx would leave an empty chunk in
		 * one map or the other. */
		if (start <= idx && idx - start < __sm_chunk_get_capacity(&chunk) &&
		    !(__sm_chunk_is_rle(&chunk) &&
		        idx - start >= __sm_chunk_rle_get_length(&chunk))) {
			in_middle = true;
			break;
		}
		if (start > idx) {
			/* This chunk begins past idx, and the loop already
			 * advanced `src` to it after the previous (below-idx)
			 * chunk, so `src`/`i` correctly mark where the moved
			 * region starts.  Pre-fix this rolled back to `prev`
			 * (src = prev; i--), which pulled the last chunk that is
			 * ENTIRELY below idx into the moved half: when idx fell in
			 * a gap between two chunks, the whole run just below idx
			 * ended up in `other` instead of staying in `map`,
			 * violating the documented [start, idx) / [idx, end]
			 * partition.  Just stop here. */
			break;
		}

		src += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
	}

	/* (2): The idx falls within a chunk then it has to be split. */
	if (in_middle) {
		__sm_chunk_t s_chunk, d_chunk;
		__sm_idx_t src_start;
		size_t mid_off;
		size_t j;
		__sm_chunk_init(&s_chunk, src + SM_SIZEOF_OVERHEAD);
		__sm_chunk_init(&d_chunk, dst + SM_SIZEOF_OVERHEAD);
		src_start = __sm_load_idx((const uint8_t *)src);

		/* (2a) Does the idx fall within the range of an RLE chunk? */
		if (SM_IS_CHUNK_RLE(&s_chunk)) {
			/*
			 * There is a function that can split an RLE chunk at an index, but to use
			 * it and not mutate anything we'll need to jump through a few hoops.
			 * To perform this trick we need to first need a new static buffer
			 * that we can use with a new "stunt" map. Once we have the chunk we need
			 * to split in that new buffer wrapped into a new map we can call our API
			 * that separates the RLE chunk at the index.
			 */

			sm_t stunt;
			__sm_chunk_t chunk;
			SM_ALIGNAS(__sm_bitvec_t) uint8_t
			    buf[(SM_SIZEOF_OVERHEAD * (unsigned long)3) +
			        (sizeof(__sm_bitvec_t) * 6)] = { 0 };
			__sm_chunk_sep_t sep;
			int sep_rc;
			size_t src_offset;
			size_t rle_data_off;

			/* Copy the source chunk into the buffer. */
			memcpy(buf + SM_SIZEOF_OVERHEAD, src,
			    SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t));
			/* Set the number of chunks to 1 in our stunt map. */
			__sm_store_u64((uint8_t *)buf, (uint64_t)1);
			/* And initialize the stunt double chunk we need to split. */
			sm_open(&stunt, buf,
			    (SM_SIZEOF_OVERHEAD * (unsigned long)3) +
			        (sizeof(__sm_bitvec_t) * 6));
			__sm_chunk_init(&chunk, buf + (SM_SIZEOF_OVERHEAD * 2));

			/* Finally, let's separate the RLE chunk at index. */
			memset(&sep, 0, sizeof(sep));
			sep.target.p = buf + SM_SIZEOF_OVERHEAD;
			sep.target.offset = SM_SIZEOF_OVERHEAD;
			sep.target.chunk = &chunk;
			sep.target.start = src_start;
			sep.target.length =
			    __sm_chunk_rle_get_length(&s_chunk);
			sep.target.capacity =
			    __sm_chunk_get_capacity(&s_chunk);
			/*
			 * Pre-fix the return value here was discarded, then sep.expand_by
			 * was used unconditionally below.  If the separate function
			 * early-returned (the "can't fit a pivot in this space" punt path)
			 * sep.expand_by stayed at zero, but on some inputs the do-while
			 * exited with partially-populated sep state, leaving expand_by to
			 * underflow when computed below -- surfaced by ASan as a
			 * negative-size-param in __sm_insert_data and by glibc as
			 * stack-smashing.  Now we propagate the failure up.
			 */
			sep_rc =
			    __sm_separate_rle_chunk(&stunt, &sep, idx, -1);
			if (sep_rc != 0) {
				return (SM_IDX_MAX);
			}

			/*
			 * (2b) Assuming we have the space we'll update the source map with the
			 * separate, but equivalent chunks and then recurse confident that next time
			 * our index will fall inside a sparse chunk (that we just made).
			 */
			SM_ENOUGH_SPACE(sep.expand_by);
			/* Save src offset before insert, as insert will invalidate the pointer */
			src_offset = (size_t)(src - map->m_data);
			/* __sm_insert_data / __sm_get_chunk_data take a
			 * DATA-region-relative offset (they add SM_SIZEOF_OVERHEAD
			 * for the chunk-count header themselves).  `src_offset`
			 * above is m_data-relative -- it already includes the
			 * header -- so the RLE chunk's data-relative offset is
			 * `src_offset - SM_SIZEOF_OVERHEAD`.  Pre-fix the header was
			 * counted twice (src_offset + SM_SIZEOF_OVERHEAD + ...),
			 * inserting the expansion one word too far right: the
			 * following chunk's start index got half-overwritten by the
			 * subsequent memcpy, producing a chunk with a garbage,
			 * unaligned start (sm_validate == 0) even though
			 * cardinality was correct.  This is the same data-vs-
			 * m_data offset convention __sm_separate_rle_chunk's own
			 * internal insert uses (target.offset is data-relative). */
			rle_data_off =
			    src_offset - SM_SIZEOF_OVERHEAD;
			__sm_insert_data(map,
			    rle_data_off + SM_SIZEOF_OVERHEAD +
			        sizeof(__sm_bitvec_t),
			    sep.buf + SM_SIZEOF_OVERHEAD +
			        sizeof(__sm_bitvec_t),
			    sep.expand_by);
			/* Recalculate src pointer after insert operation */
			src = map->m_data + src_offset;
			memcpy(src, sep.buf,
			    sep.expand_by + SM_SIZEOF_OVERHEAD +
			        sizeof(__sm_bitvec_t));
			__sm_set_chunk_count(map,
			    __sm_get_chunk_count(map) + (sep.count - 1));

			return (__sm_split_body(map, idx, other));
		}

		/*
		 * (3) We're in the middle of a sparse chunk, let's split it.
		 */

		/* The destination is caller-provided and may be too small for
		 * even the single chunk this phase splits off (the review's
		 * mutating harness always passed a large `other`, but a small
		 * one wrote past its buffer here -- an ASan heap-buffer-
		 * overflow in the memcpy below, before any capacity was
		 * checked).  A split-off sparse chunk occupies at most the
		 * overhead word plus a full descriptor and 32 payload words;
		 * refuse up front with the documented ENOSPC if it will not
		 * fit, leaving both maps untouched. */
		{
		const size_t max_chunk = SM_SIZEOF_OVERHEAD +
		    sizeof(__sm_bitvec_t) *
		        (size_t)(1 + SM_FLAGS_PER_INDEX);
		if (other->m_data_used + max_chunk > __sm_cap(other)) {
			errno = ENOSPC;
			return (SM_IDX_MAX);
		}
		}

		/* Zero out the space we'll need at the proper location in dst. */
		{
		uint8_t buf[SM_SIZEOF_OVERHEAD +
		    (sizeof(__sm_bitvec_t) * 2)] = { 0 };
		memcpy(dst, &buf, sizeof(buf));
		}

		/* And add a chunk to the other map. */
		__sm_set_chunk_count(other, __sm_get_chunk_count(other) + 1);
		if (other->m_data_used != 0) {
			other->m_data_used +=
			    SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t);
		}

		/* Copy the bits in the sparse chunk, at most SM_CHUNK_MAX_CAPACITY.
		 * The unset loop below mutates `map`: it removes bits [idx, ...)
		 * from the middle chunk, which SHRINKS that chunk (changing its
		 * byte size) and, if the chunk ends up empty, REMOVES it and
		 * decrements the chunk count -- shifting every later chunk and
		 * potentially reallocating m_data.  So `src`, the middle chunk's
		 * size, and the chunk count must all be re-derived AFTER the loop
		 * from the current bytes; using the pre-mutation values left the
		 * move loop starting at the wrong offset (a whole run above idx
		 * stranded in `map`, or the retained map left non-canonical /
		 * invalid when the middle chunk vanished).  Chunks BEFORE the
		 * middle one are untouched, so its m_data offset `mid_off` is
		 * stable across the mutation. */
		mid_off = (size_t)(src - map->m_data);
		__sm_store_idx((uint8_t *)dst, src_start);
		for (j = idx; j - src_start < SM_CHUNK_MAX_CAPACITY;
		     j++) {
			if (sm_contains(map, j, NULL)) {
				/* Either can run out of room; sm_split()
				 * restores both maps when this returns. */
				if (__sm_map_set(other, j, false, NULL) ==
				        SM_IDX_MAX ||
				    __sm_map_unset(map, j, false) == SM_IDX_MAX) {
					errno = ENOSPC;
					return (SM_IDX_MAX);
				}
			}
		}
		/* The middle chunk had no member at or above idx: drop the
		 * empty chunk the zeroed header created in `other`.  It held
		 * no bits, but sm_minimum and other slot-indexed readers saw
		 * its start. */
		__sm_chunk_init(&d_chunk, dst + SM_SIZEOF_OVERHEAD);
		if (__sm_chunk_is_empty(&d_chunk)) {
			other->m_data_used = (size_t)(dst - other->m_data);
			__sm_set_chunk_count(other,
			    __sm_get_chunk_count(other) - 1);
		} else {
			dst +=
			    SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&d_chunk);
		}
		i++;

		/* Re-derive where the moved region begins.  If a chunk still
		 * lives at mid_off and it is the middle chunk (start ==
		 * src_start), it kept bits [src_start, idx) and the move starts
		 * just past it; otherwise the middle chunk was removed and the
		 * move starts at mid_off. */
		src = map->m_data + mid_off;
		if (mid_off + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t) <=
		        map->m_data_used &&
		    __sm_load_idx((const uint8_t *)src) == src_start) {
			__sm_chunk_t mid;
			__sm_chunk_init(&mid, src + SM_SIZEOF_OVERHEAD);
			src += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&mid);
		}
	}

	/* Now continue with all remaining chunks. */
	/* Save the offset where moved chunks start, so we can truncate map later */
	split_offset = (size_t)(src - map->m_data);
	/* Upper bound on chunks to move: the mutation in the in_middle phase
	 * can have removed the middle chunk (dropping the count) or left `i`
	 * out of step, so `count - i` is unreliable.  The probe below
	 * re-derives the exact movable count by byte-walking from `src` to
	 * the current data end; seed the bound with the current chunk count,
	 * which can never undercount. */
	chunks_to_move = __sm_get_chunk_count(map);
	/* The chunk stream ends here; the move must never read past it.  On
	 * a valid-but-adversarial map the RLE-separation and sparse-split
	 * phases above can leave `i` disagreeing with the bytes actually
	 * present, so `count - i` may claim more chunks than remain -- a
	 * source-side over-read in __sm_append_data (ASan heap-buffer-
	 * overflow READ, then heap corruption on reuse).  Bounding every
	 * walk by map_end keeps the move within the source buffer. */
	map_end = map->m_data + map->m_data_used;

	/*
	 * The destination is caller-provided and may be far smaller than
	 * what we are about to move into it.  __sm_append_data does no
	 * bounds check, so without this the moved chunks ran off the end of
	 * `other`'s buffer (ASan heap-buffer-overflow in memcpy via
	 * __sm_append_data; glibc reported it later as "realloc(): invalid
	 * next size" once the corrupted heap was reused).  The documented
	 * contract is SM_IDX_MAX with errno=ENOSPC when the buffer is too
	 * small, so total the bytes first and refuse up front, leaving both
	 * maps untouched.  The same pass also re-derives how many chunks
	 * actually fit in the source before its data end, so a desynced
	 * count can never drive the move loop past the buffer.
	 */
	{
		uint8_t *probe = src;
		size_t need = 0;
		size_t movable = 0;
		size_t j;
		for (j = 0; j < chunks_to_move; j++) {
			__sm_chunk_t c;
			size_t sz;
			if (probe + SM_SIZEOF_OVERHEAD + sizeof(__sm_bitvec_t) >
			    map_end) {
				break;
			}
			__sm_chunk_init(&c, probe + SM_SIZEOF_OVERHEAD);
			sz = SM_SIZEOF_OVERHEAD +
			    __sm_chunk_get_size(&c);
			if (probe + sz > map_end) {
				break;
			}
			need += sz;
			probe += sz;
			movable++;
		}
		chunks_to_move = movable;
		if (other->m_data_used + need > __sm_cap(other)) {
			errno = ENOSPC;
			return (SM_IDX_MAX);
		}
	}

	{
		size_t j;
		for (j = 0; j < chunks_to_move; j++) {
			__sm_chunk_t chunk;
			size_t chunk_size;
			__sm_chunk_init(&chunk, src + SM_SIZEOF_OVERHEAD);
			chunk_size =
			    SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);

			/* Copy chunk to other.  The total was reserved before the
			 * loop started, so this cannot fail; if it ever did, the
			 * move would already be half-applied, so treat it as
			 * unreachable rather than pretending it can be unwound. */
			if (SM_UNLIKELY(!__sm_append_data(other, src,
			        chunk_size))) {
				__sm_assert(!"sm_split: capacity check disagreed with "
				             "the move loop");
				errno = ENOSPC;
				return (SM_IDX_MAX);
			}
			__sm_set_chunk_count(other,
			    __sm_get_chunk_count(other) + 1);

			src += chunk_size;
		}
	}

	/* Update chunk counts and force recalculation of data sizes */
	__sm_set_chunk_count(map, __sm_get_chunk_count(map) - chunks_to_move);
	map->m_data_used = split_offset;

	__sm_assert(sm_get_size(map) >= SM_SIZEOF_OVERHEAD);
	__sm_assert(sm_get_size(other) > SM_SIZEOF_OVERHEAD);

	__sm_coalesce_map(map);
	__sm_coalesce_map(other);

	__sm_try_demote(map);
	__sm_try_demote(other);
	return (idx);
}

/*
 * sm_split either completes or leaves both maps as they were.  The body
 * mutates `map` (an RLE separation, then the sparse split of the middle
 * chunk) before its later steps check whether `other` has room for the
 * chunks they move, so a short buffer on either side used to stop it
 * part-way: members ended up in both maps, or in neither, while both
 * still passed sm_validate.  Snapshot the used bytes of both maps first
 * and restore them whenever the body fails.  The copy is O(map size),
 * the same order as the split itself.
 */
uint64_t
sm_split(sm_t *map, uint64_t idx, sm_t *other)
{
	uint8_t *save_map;
	uint8_t *save_other;
	size_t used_map;
	size_t used_other;
	uint64_t rc;
	int err;

	if (map == NULL || other == NULL) {
		errno = EINVAL;
		return (SM_IDX_MAX);
	}
	used_map = map->m_data_used;
	used_other = other->m_data_used;
	save_map = __sm_alloc(used_map + 1);
	save_other = __sm_alloc(used_other + 1);
	if (save_map == NULL || save_other == NULL) {
		__sm_free(save_map);
		__sm_free(save_other);
		errno = ENOMEM;
		return (SM_IDX_MAX);
	}
	memcpy(save_map, map->m_data, used_map);
	memcpy(save_other, other->m_data, used_other);

	errno = 0;
	rc = __sm_split_body(map, idx, other);
	err = errno;
	if (rc == SM_IDX_MAX) {
		/* Neither buffer moved: the body never reallocates them.
		 * Restore on every failure, not only ENOSPC: a median split
		 * with no split point (fewer than two members) returns here
		 * after promoting a small-set map in place. */
		memcpy(map->m_data, save_map, used_map);
		map->m_data_used = used_map;
		memcpy(other->m_data, save_other, used_other);
		other->m_data_used = used_other;
		__sm_card_invalidate(map);
		__sm_card_invalidate(other);
	} else if (rc != SM_IDX_MAX && err == ENOSPC) {
		/* A step inside reported ENOSPC yet the body went on and
		 * returned success; its result cannot be trusted.  Undo and
		 * fail as documented. */
		memcpy(map->m_data, save_map, used_map);
		map->m_data_used = used_map;
		memcpy(other->m_data, save_other, used_other);
		other->m_data_used = used_other;
		__sm_card_invalidate(map);
		__sm_card_invalidate(other);
		rc = SM_IDX_MAX;
	}
	__sm_free(save_map);
	__sm_free(save_other);
	errno = err;
	return (rc);
}

uint64_t
sm_select(sm_t *map, uint64_t n, bool value)
{
	if (map == NULL) {
		/* Empty map: no set bits; unset bits are the whole line, so
		 * the n-th unset bit is n.  Matches the count == 0 path. */
		return (value ? SM_IDX_MAX : n);
	}
	if (__sm_is_small(map)) {
		return (__sm_small_select(map, n, value));
	}
	__sm_check_invariants(map);
	__sm_assert(sm_get_size(map) >= SM_SIZEOF_OVERHEAD);
	{
		const size_t count = __sm_get_chunk_count(map);
		uint64_t pos = 0; /* first position not yet counted */
		bool at_end = false; /* a chunk reached 2^64 - 1 */
		uint8_t *p;
		size_t i;

		if (count == 0) {
			return (value ? SM_IDX_MAX : n);
		}

		p = __sm_get_chunk_data(map, 0);

		/*
		 * Walk the chunks, counting the matching positions of each
		 * one's window and of the gap before it.  A sparse chunk's
		 * window is its full 2048 bits, NONE slots included (they are
		 * unset), and the next start is at least 2048 further on.  An
		 * RLE chunk's window is its capacity.  Unset bits also fill
		 * every gap between windows and the rest of the universe past
		 * the last one.  A whole chunk is skipped by its popcount, so
		 * __sm_chunk_select only runs on the chunk that holds the
		 * answer, with an n below the chunk's 2^31-bit ceiling (n is
		 * 64-bit; its ssize_t parameter is not, on ILP32).
		 */
		for (i = 0; i < count && !at_end; i++) {
			const __sm_idx_t start =
			    __sm_load_idx((const uint8_t *)p);
			__sm_chunk_t chunk;
			size_t window;
			size_t set;
			size_t matching;

			p += SM_SIZEOF_OVERHEAD;
			__sm_chunk_init(&chunk, p);
			window = __sm_chunk_is_rle(&chunk) ?
			    __sm_chunk_rle_get_capacity(&chunk) :
			    (size_t)SM_CHUNK_MAX_CAPACITY;

			if (value == false && start > pos) {
				const uint64_t gap = start - pos;
				if (n < gap) {
					return (pos + n);
				}
				n -= gap;
			}

			set = __sm_chunk_popcount(&chunk);
			if (value) {
				matching = set;
			} else {
				matching = set >= window ? 0 : window - set;
			}
			if (n < (uint64_t)matching) {
				ssize_t new_n = (ssize_t)n;
				const size_t index = __sm_chunk_select(&chunk,
				    (ssize_t)n, &new_n, value);
				__sm_assert(new_n == -1);
				if (new_n != -1) {
					return (SM_IDX_MAX);
				}
				return (start + index);
			}
			n -= (uint64_t)matching;

			if (UINT64_MAX - start < (uint64_t)window) {
				at_end = true;
			} else {
				pos = start + window;
			}
			p += __sm_chunk_get_size(&chunk);
		}
		/* Past the last window every bit is unset.  Position
		 * SM_IDX_MAX itself is the "not found" sentinel, not an
		 * answer. */
		if (value || at_end || n >= SM_IDX_MAX - pos) {
			return (SM_IDX_MAX);
		}
		return (pos + n);
	}
}

static size_t
__sm_rank_vec(sm_t *map, uint64_t begin, uint64_t end, bool value,
    __sm_bitvec_t *vec)
{
	uint64_t span_width;
	size_t width;
	size_t count;
	size_t set = 0;
	uint8_t *p;
	size_t i;
	(void)vec; /* retained for ABI/signature compatibility */
	__sm_assert(sm_get_size(map) >= SM_SIZEOF_OVERHEAD);

	if (begin > end) {
		return (0);
	}

	/*
	 * Range width as a count.  When [begin, end] spans the entire
	 * 64-bit universe (begin == 0, end == UINT64_MAX) the +1
	 * overflows to 0; size_t saturates instead so the derived unset
	 * count below stays meaningful.  A full-universe unset query is
	 * degenerate (the answer is ~2^64) but must not wrap.
	 */
	span_width = end - begin;
	width =
	    (span_width == UINT64_MAX) ? SIZE_MAX : (size_t)(span_width + 1);

	if (__sm_is_small(map)) {
		set = __sm_small_rank1(map, begin, end);
		return (value ? set : width - set);
	}

	/*
	 * Rank is computed from the set-bit count only.  A bit is set
	 * iff some chunk covers it, so the number of set bits in the
	 * inclusive range [begin, end] is the sum, over every chunk, of
	 * the matching bits in the overlap of [begin, end] with that
	 * chunk's covered span [start, start + capacity).  The unset
	 * count is then width - set; there is no cross-chunk gap
	 * bookkeeping to get wrong.
	 *
	 * __sm_chunk_rank does the per-chunk work (it takes from/to
	 * positions relative to the chunk start and is validated by the
	 * get_position / RLE property tests).  We only ever ask it for
	 * set bits here; unset is derived once at the end.
	 */
	count = __sm_get_chunk_count(map);
	if (count == 0) {
		return (value ? 0 : width);
	}

	p = __sm_get_chunk_data(map, 0);
	for (i = 0; i < count; i++) {
		const __sm_idx_t start = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_t chunk;
		size_t chunk_size;
		size_t cap;
		uint64_t chunk_lo;
		uint64_t span;
		uint64_t chunk_hi_incl;
		uint64_t ov_lo;
		uint64_t ov_hi_incl;
		size_t from;
		size_t to;
		__sm_chunk_rank_t rank;
		p += SM_SIZEOF_OVERHEAD;
		__sm_chunk_init(&chunk, p);
		chunk_size = __sm_chunk_get_size(&chunk);
		if (i + 1 < count) {
			SM_PREFETCH(p + chunk_size + SM_SIZEOF_OVERHEAD);
		}
		cap = __sm_chunk_get_capacity(&chunk);
		chunk_lo = start;
		/* Inclusive top of the chunk's covered span.  cap >= 1, and we
		 * form (cap - 1) as a distance so the comparison below never
		 * overflows even when chunk_lo is near UINT64_MAX (the
		 * top-of-universe case). */
		span = (uint64_t)cap - 1;
		chunk_hi_incl =
		    (chunk_lo > UINT64_MAX - span) ? UINT64_MAX
		                                  : chunk_lo + span;

		/* Chunks are ordered ascending.  Once a chunk starts past
		 * `end` no later chunk can overlap [begin, end]. */
		if (chunk_lo > end) {
			p += chunk_size;
			break;
		}
		/* Skip chunks entirely below `begin`. */
		if (chunk_hi_incl < begin) {
			p += chunk_size;
			continue;
		}

		/* Overlap of [begin, end] with [chunk_lo, chunk_hi_incl]. */
		ov_lo = begin > chunk_lo ? begin : chunk_lo;
		ov_hi_incl = (end < chunk_hi_incl) ? end : chunk_hi_incl;
		/* Positions relative to the chunk start. */
		from = (size_t)(ov_lo - chunk_lo);
		to = (size_t)(ov_hi_incl - chunk_lo);

		set += __sm_chunk_rank(&rank, true, &chunk, from, to);
		p += chunk_size;
	}

	if (value) {
		return (set);
	}
	__sm_assert((uint64_t)set <= width);
	return ((size_t)(width - set));
}

size_t
sm_rank(sm_t *map, uint64_t begin, uint64_t end, bool value)
{
	__sm_bitvec_t vec;
	if (map == NULL)
		return (0);
	__sm_check_invariants(map);
	return (__sm_rank_vec(map, begin, end, value, &vec));
}

uint64_t
sm_span(sm_t *map, uint64_t idx, size_t len, bool value)
{
	__sm_bitvec_t vec = 0;
	size_t nth;
	uint64_t offset;
	if (map == NULL)
		return (SM_IDX_MAX);
	if (__sm_is_small(map)) {
		return (__sm_small_span(map, idx, len, value));
	}
	__sm_check_invariants(map);

	/* When skipping forward to `idx` offset in the map we can determine how
	 * many selects we can avoid by taking the rank of the range and starting
	 * at that bit. */
	nth = (idx == 0) ? 0 : sm_rank(map, 0, idx - 1, value);
	/* Find the first bit that matches value, then... */
	offset = sm_select(map, nth, value);
	do {
		size_t rank;
		int amt = 1;
		/* A run of len bits from here would pass 2^64, and the start
		 * only moves right.  Without this, an unset span longer than
		 * the rest of the universe stepped through every unset bit. */
		if (len > 0 && (uint64_t)len - 1 > UINT64_MAX - offset) {
			return (SM_IDX_MAX);
		}
		/* See if the rank of the bits in the range starting at offset is equal
		 * to the desired amount. */
		rank = (len == 1) ?
		    1 :
		    __sm_rank_vec(map, offset, offset + len - 1, value, &vec);
		if (rank >= len) {
			/* We've found what we're looking for, return the index of the first
			 * bit in the range. */
			break;
		}
		/* Now we try to jump forward as much as possible before we look for a
		 * new match. We do this by counting the remaining bits in the returned
		 * vec from the call to rank_vec(). */
		if (vec > 0) {
			/* The returned vec had some set bits, let's move forward in the map as
			 * much as possible (max: 64 bit positions). */
			const int max = (int)(len > SM_BITS_PER_VECTOR ?
				SM_BITS_PER_VECTOR :
				len);
			while (amt < max && (vec & (UINT64_C(1) << amt))) {
				amt++;
			}
		}
		nth += (size_t)amt;
		offset = sm_select(map, nth, value);
	} while (SM_FOUND(offset));

	return (offset);
}

/* -------------------------------------------------------------------
 * Lazy iteration over a OP b: members of a combined set without
 * building it
 * ------------------------------------------------------------------- */

/*
 * The first index >= x that is NOT a member of the chunk at `chunk`
 * (starting at `start`), or start + capacity (saturated, see __sm_end)
 * when every bit from x to the chunk's end is set.  x must lie in [start, start + capacity).
 * NONE slots are absent, like every reader treats them.
 */
static uint64_t
__sm_chunk_next_absent(const __sm_chunk_t *chunk, uint64_t start,
    size_t cap, uint64_t x)
{
	size_t v;
	if (__sm_chunk_is_rle(chunk)) {
		/* Relative, so a run that ends at 2^64 (start + length wraps
		 * to 0) still compares correctly. */
		const size_t len = __sm_chunk_rle_get_length(chunk);
		return (x - start < len ? start + len : x);
	}
	for (v = (size_t)((x - start) / SM_BITS_PER_VECTOR);
	     v < SM_FLAGS_PER_INDEX; v++) {
		const uint64_t vec_lo = start + v * SM_BITS_PER_VECTOR;
		const size_t flags = SM_CHUNK_GET_FLAGS(chunk->m_data[0], v);
		const unsigned skip =
		    (x > vec_lo) ? (unsigned)(x - vec_lo) : 0u;
		__sm_bitvec_t zeros;
		if (flags == SM_PAYLOAD_ONES) {
			continue;
		}
		if (flags != SM_PAYLOAD_MIXED) {
			return (vec_lo + skip);
		}
		zeros = ~(__sm_bitvec_t)chunk->m_data[1 +
		    __sm_chunk_get_position(chunk, v)] &
		    (~(__sm_bitvec_t)0 << skip);
		if (zeros != 0) {
			return (vec_lo + (uint64_t)SM_CTZ64(zeros));
		}
	}
	return (__sm_end(start, cap));
}

/*
 * The first index >= x that is NOT a member of `map`, or SM_IDX_MAX if
 * every index from x to the last member index, 2^64 - 2, is a member.  The walk locates x's
 * chunk through __sm_get_chunk_offset (so `cur` accelerates ascending
 * calls exactly as it does for sm_contains), then follows the run of
 * set bits across abutting chunks.  Cost is O(chunks walked), never
 * O(run length): an RLE run of 2^31 bits is one step.
 */
static uint64_t
__sm_next_absent(const sm_t *map, uint64_t x, sm_cursor_t *cur)
{
	uint8_t *base;
	uint8_t *p;
	size_t stream_end;
	ssize_t off;
	if (map == NULL) {
		return (x);
	}
	if (__sm_is_small(map)) {
		return (__sm_small_next(map, x, false));
	}
	off = __sm_get_chunk_offset(map, x, cur);
	if (off < 0) {
		return (x);
	}
	base = __sm_get_chunk_data(map, 0);
	p = base + off;
	stream_end = map->m_data_used - SM_SIZEOF_OVERHEAD;
	for (;;) {
		const uint64_t start = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_t chunk;
		size_t cap;
		uint64_t end;
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		cap = __sm_chunk_get_capacity(&chunk);
		if (x < start || x - start >= cap) {
			return (x); /* in a gap or past the last chunk */
		}
		end = __sm_chunk_next_absent(&chunk, start, cap, x);
		if (end != __sm_end(start, cap)) {
			return (end);
		}
		/* Set through the last bit of the chunk that ends at 2^64. */
		if (end == UINT64_MAX) {
			return (SM_IDX_MAX);
		}
		p += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		if ((size_t)(p - base) >= stream_end) {
			return (end);
		}
		x = end;
	}
}

/* True when an index in exactly the sets flagged by in_a / in_b belongs
 * to a OP b. */
static bool
__sm_op_keep(sm_op_t op, bool in_a, bool in_b)
{
	switch (op) {
	case SM_OP_AND:
		return (in_a && in_b);
	case SM_OP_OR:
		return (in_a || in_b);
	case SM_OP_ANDNOT:
		return (in_a && !in_b);
	case SM_OP_XOR:
		return (in_a != in_b);
	}
	/* An out-of-range op keeps nothing.  The fallback sits after the
	 * switch, not in a default label, so a new enumerator without a
	 * case draws a -Wswitch warning. */
	return (false);
}

/* AND: leapfrog the two member streams.  Each round either returns or
 * moves the lower bound up to the larger candidate, so a run in one map
 * meeting a sparse other map costs one step per member of the other. */
static uint64_t
__sm_next_and(const sm_t *a, const sm_t *b, uint64_t p, sm_cursor_t *ca,
    sm_cursor_t *cb)
{
	uint64_t x = sm_next_member(a, p, ca);
	for (;;) {
		uint64_t y;
		if (x == SM_IDX_MAX) {
			return (SM_IDX_MAX);
		}
		/* x - 1 wraps to the "from the start" sentinel for x == 0. */
		y = sm_next_member(b, x - 1, cb);
		if (y == x || y == SM_IDX_MAX) {
			return (y);
		}
		x = sm_next_member(a, y - 1, ca);
		if (x == y) {
			return (x);
		}
	}
}

/* ANDNOT: the next member of a that b lacks.  When b holds a's
 * candidate, jump past b's whole run of set bits at once. */
static uint64_t
__sm_next_andnot(const sm_t *a, const sm_t *b, uint64_t p, sm_cursor_t *ca,
    sm_cursor_t *cb)
{
	uint64_t x = sm_next_member(a, p, ca);
	while (x != SM_IDX_MAX && sm_contains(b, x, cb)) {
		const uint64_t gap = __sm_next_absent(b, x, cb);
		if (gap == SM_IDX_MAX) {
			return (SM_IDX_MAX);
		}
		x = sm_next_member(a, gap - 1, ca);
	}
	return (x);
}

/* XOR: the smaller of the two next members, unless both maps hold it.
 * Then both are set from x up to the first index where either map has
 * a hole; skip that common stretch in one step and look again. */
static uint64_t
__sm_next_xor(const sm_t *a, const sm_t *b, uint64_t p, sm_cursor_t *ca,
    sm_cursor_t *cb)
{
	for (;;) {
		const uint64_t x = sm_next_member(a, p, ca);
		const uint64_t y = sm_next_member(b, p, cb);
		uint64_t ea;
		uint64_t eb;
		uint64_t e;
		if (x != y) {
			return (x < y ? x : y);
		}
		if (x == SM_IDX_MAX) {
			return (SM_IDX_MAX);
		}
		ea = __sm_next_absent(a, x, ca);
		eb = __sm_next_absent(b, x, cb);
		if (ea == SM_IDX_MAX && eb == SM_IDX_MAX) {
			return (SM_IDX_MAX);
		}
		e = ea < eb ? ea : eb;
		if (ea != eb) {
			/* e is a member of exactly one of the two maps. */
			return (e);
		}
		p = e - 1;
	}
}

uint64_t
sm_next_member_op(const sm_t *a, const sm_t *b, sm_op_t op, uint64_t prev_idx,
    sm_cursor_t *cur_a, sm_cursor_t *cur_b)
{
	/* UINT64_MAX is both "from the start" and the largest index, so no
	 * member is strictly greater than a real UINT64_MAX bound; the
	 * sentinel meaning wins, exactly as in sm_next_member. */
	switch (op) {
	case SM_OP_AND:
		if (a == NULL || b == NULL) {
			return (SM_IDX_MAX);
		}
		return (__sm_next_and(a, b, prev_idx, cur_a, cur_b));
	case SM_OP_OR: {
		const uint64_t x = sm_next_member(a, prev_idx, cur_a);
		const uint64_t y = sm_next_member(b, prev_idx, cur_b);
		return (x < y ? x : y);
	}
	case SM_OP_ANDNOT:
		return (__sm_next_andnot(a, b, prev_idx, cur_a, cur_b));
	case SM_OP_XOR:
		return (__sm_next_xor(a, b, prev_idx, cur_a, cur_b));
	}
	/* An out-of-range op (after the switch so -Wswitch still checks
	 * the enum is covered). */
	errno = EINVAL;
	return (SM_IDX_MAX);
}

/*
 * Batched delivery for sm_scan_op: members are copied into a 64-entry
 * buffer and handed to the caller's function whenever it fills, and once
 * more at the end.  `skip` counts result members still to drop.
 */
typedef struct {
	void (*fn)(uint64_t[], size_t, void *);
	void *aux;
	size_t skip;
	size_t n;
	uint64_t buf[SM_BITS_PER_VECTOR];
} __sm_scan_out_t;

/* Buffer one result member, flushing a full batch to the caller. */
static void
__sm_scan_out_index(__sm_scan_out_t *o, uint64_t idx)
{
	if (o->skip > 0) {
		o->skip--;
		return;
	}
	o->buf[o->n++] = idx;
	if (o->n == SM_BITS_PER_VECTOR) {
		o->fn(o->buf, o->n, o->aux);
		o->n = 0;
	}
}

/* Deliver every index in [lo, hi), less any still to be skipped.  The
 * skip is taken arithmetically, so a long skipped run costs nothing. */
static void
__sm_scan_out_run(__sm_scan_out_t *o, uint64_t lo, uint64_t hi)
{
	uint64_t i;
	if (o->skip > 0) {
		if ((uint64_t)o->skip >= hi - lo) {
			o->skip -= (size_t)(hi - lo);
			return;
		}
		lo += o->skip;
		o->skip = 0;
	}
	for (i = lo; i < hi; i++) {
		__sm_scan_out_index(o, i);
	}
}

void
sm_scan_op(const sm_t *a, const sm_t *b, sm_op_t op,
    void (*fn)(uint64_t[], size_t, void *), size_t skip, void *aux)
{
	__sm_run_iter_t *ia;
	__sm_run_iter_t *ib;
	__sm_scan_out_t out;
	uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
	bool have_a, have_b;
	uint64_t pos = 0;
	bool have_pos = false;
	if (fn == NULL || op > SM_OP_XOR) {
		errno = EINVAL;
		return;
	}
	/* Two run iterators are about 33 KB; keep them off the stack. */
	ia = (__sm_run_iter_t *)__sm_alloc(sizeof(*ia));
	ib = (__sm_run_iter_t *)__sm_alloc(sizeof(*ib));
	if (ia == NULL || ib == NULL) {
		__sm_free(ia);
		__sm_free(ib);
		errno = ENOMEM;
		return;
	}
	out.fn = fn;
	out.aux = aux;
	out.skip = skip;
	out.n = 0;

	/*
	 * The interval sweep sm_xor uses: walk both maps run by run, split
	 * the line at every run edge, and keep each segment [pos, next) whose
	 * membership (in a, in b) satisfies op.  Run ends are exclusive and
	 * never wrap: the last member is at most 2^64 - 2.
	 */
	__sm_run_iter_init(ia, a);
	__sm_run_iter_init(ib, b);
	have_a = __sm_run_next(ia, &alo, &ahi);
	have_b = __sm_run_next(ib, &blo, &bhi);
	while (have_a || have_b) {
		uint64_t lo = have_a ? alo : blo;
		uint64_t next = UINT64_MAX;
		bool in_a;
		bool in_b;
		if (have_b && blo < lo)
			lo = blo;
		if (!have_pos || pos < lo) {
			pos = lo;
			have_pos = true;
		}
		in_a = have_a && pos >= alo && pos < ahi;
		in_b = have_b && pos >= blo && pos < bhi;
		if (have_a) {
			if (pos < alo && alo < next)
				next = alo;
			if (pos >= alo && ahi < next)
				next = ahi;
		}
		if (have_b) {
			if (pos < blo && blo < next)
				next = blo;
			if (pos >= blo && bhi < next)
				next = bhi;
		}
		if (__sm_op_keep(op, in_a, in_b)) {
			__sm_scan_out_run(&out, pos, next);
		}
		pos = next;
		if (have_a && pos >= ahi)
			have_a = __sm_run_next(ia, &alo, &ahi);
		if (have_b && pos >= bhi)
			have_b = __sm_run_next(ib, &blo, &bhi);
	}
	if (out.n > 0) {
		fn(out.buf, out.n, aux);
	}
	__sm_free(ia);
	__sm_free(ib);
}

/* -------------------------------------------------------------------
 * Frozen maps: a read-only Elias-Fano copy for very sparse sets
 * ------------------------------------------------------------------- */

/*
 * Classic Elias-Fano over the n sorted members x[0] < ... < x[n-1].
 * With u = x[n-1] + 1 and L = floor(log2(u / n)) (0 when u < 2n, at most
 * 63), each member splits into a low part x & (2^L - 1), stored packed L
 * bits apiece in `low`, and a high part h = x >> L, stored in unary in the
 * bitvector `high`: member i sets bit h[i] + i.  `high` therefore holds n
 * ones and (x[n-1] >> L) + 1 zeros counted up to its last one, about 2n
 * bits.  Space is n * (L + 2) bits plus the select samples, about 2 + L
 * bits per member: the information-theoretic bound for a sorted set.
 *
 * select(k) is the position of the k-th one in `high` minus k, shifted up
 * L bits, or'd with low[k].  The k-th one is found from a sample of the
 * position of every SM_EF_SAMPLE-th one, then a word scan, so select is
 * O(1) when the ones are not spread far apart (O(gap / 64) worst case).
 * Bucket b (all members whose high part is b) begins right after the b-th
 * zero of `high`; zeros are sampled the same way.  rank, contains, next
 * and prev find a bucket with select0 and then search it, so they cost
 * O(1 + bucket size), and a bucket holds about u / 2^L <= 2 members on
 * average.
 *
 * The structure is immutable and owns one allocation; only the public
 * functions below touch it.
 */
#define SM_EF_SAMPLE 256u
#define SM_EF_MAGIC  UINT64_C(0x3130667a6f72666d) /* "mfrozf01" LE */
#define SM_EF_VERSION 1u
#define SM_EF_HEADER_WORDS 4u
/* The arrays follow the struct in one allocation, at an 8-byte offset
 * (on ILP32 the struct size need not be a multiple of 8). */
#define SM_EF_STRUCT_BYTES ((sizeof(sm_frozen_t) + 7) / 8 * 8)

struct sm_frozen {
	uint64_t n;          /* members */
	uint64_t max;        /* largest member (0 when n == 0) */
	uint32_t l;          /* low bits per member */
	uint64_t high_bits;  /* bits used in high[] */
	size_t low_words;    /* words in low[] */
	size_t high_words;   /* words in high[] */
	size_t s1_count;     /* entries in s1[] */
	size_t s0_count;     /* entries in s0[] */
	uint64_t *low;       /* packed low parts */
	uint64_t *high;      /* unary high parts */
	uint64_t *s1;        /* position of one number SM_EF_SAMPLE * j */
	uint64_t *s0;        /* position of zero number SM_EF_SAMPLE * j */
};

/* Bits [pos, pos + width) of a packed array, width <= 63. */
static uint64_t
__sm_ef_get_bits(const uint64_t *a, uint64_t pos, uint32_t width)
{
	const size_t w = (size_t)(pos / 64);
	const unsigned s = (unsigned)(pos % 64);
	uint64_t v;
	if (width == 0) {
		return (0);
	}
	v = a[w] >> s;
	if (s + width > 64) {
		v |= a[w + 1] << (64 - s);
	}
	return (v & ((UINT64_C(1) << width) - 1));
}

static void
__sm_ef_set_bits(uint64_t *a, uint64_t pos, uint32_t width, uint64_t v)
{
	const size_t w = (size_t)(pos / 64);
	const unsigned s = (unsigned)(pos % 64);
	if (width == 0) {
		return;
	}
	a[w] |= v << s;
	if (s + width > 64) {
		a[w + 1] |= v >> (64 - s);
	}
}

/*
 * Position in high[] of the k-th one (ones == true) or zero, or
 * f->high_bits when there is none.  Starts at the sample for k and scans
 * words; zeros past high_bits do not exist.
 */
static uint64_t
__sm_ef_select(const sm_frozen_t *f, uint64_t k, bool ones)
{
	const uint64_t *s = ones ? f->s1 : f->s0;
	const size_t ns = ones ? f->s1_count : f->s0_count;
	size_t j = (size_t)(k / SM_EF_SAMPLE);
	uint64_t pos;
	uint64_t rem;
	size_t w;
	uint64_t word;
	if (j >= ns) {
		return (f->high_bits);
	}
	pos = s[j];
	rem = k - (uint64_t)j * SM_EF_SAMPLE;
	w = (size_t)(pos / 64);
	word = ones ? f->high[w] : ~f->high[w];
	word &= ~UINT64_C(0) << (pos % 64);
	for (;;) {
		const uint64_t c = (uint64_t)SM_POPCOUNT64(word);
		if (rem < c) {
			pos = (uint64_t)w * 64 +
			    (uint64_t)__sm_word_select(word, (size_t)rem);
			return (pos < f->high_bits ? pos : f->high_bits);
		}
		rem -= c;
		if (++w >= f->high_words) {
			return (f->high_bits);
		}
		word = ones ? f->high[w] : ~f->high[w];
	}
}

/* Member k (0 <= k < n). */
static uint64_t
__sm_ef_get(const sm_frozen_t *f, uint64_t k)
{
	const uint64_t hi = __sm_ef_select(f, k, true) - k;
	return ((hi << f->l) | __sm_ef_get_bits(f->low, k * f->l, f->l));
}

/*
 * The number of members strictly below x.  The members whose high part
 * is h = x >> L (bucket h) occupy indices [k0, k1): bucket h's ones lie
 * between the (h-1)-th and the h-th zero of high[], and the index of a
 * one is its position minus the zeros before it.  Within a bucket the
 * low parts are sorted, so a binary search finds the first one >= x's.
 */
static uint64_t
__sm_ef_rank_lt(const sm_frozen_t *f, uint64_t x)
{
	uint64_t h;
	uint64_t lowx;
	uint64_t k0;
	uint64_t k1;
	if (f->n == 0 || x == 0) {
		return (0);
	}
	if (x > f->max) {
		return (f->n);
	}
	h = x >> f->l;
	lowx = (f->l == 0) ? 0 : (x & ((UINT64_C(1) << f->l) - 1));
	k0 = (h == 0) ? 0 : __sm_ef_select(f, h - 1, false) + 1 - h;
	/* x <= max, so h <= max >> L and the h-th zero exists. */
	k1 = __sm_ef_select(f, h, false) - h;
	while (k0 < k1) {
		const uint64_t mid = k0 + (k1 - k0) / 2;
		if (__sm_ef_get_bits(f->low, mid * f->l, f->l) < lowx) {
			k0 = mid + 1;
		} else {
			k1 = mid;
		}
	}
	return (k0);
}

/* Size in words of the arrays for n members with L low bits. */
static bool
__sm_ef_shape(uint64_t n, uint64_t max, uint32_t l, uint64_t *high_bits,
    size_t *low_words, size_t *high_words, size_t *s1, size_t *s0)
{
	const uint64_t zeros = n == 0 ? 0 : (max >> l) + 1;
	uint64_t low_bits;
	if (n > (UINT64_MAX - 64) / 64 || zeros > UINT64_MAX - n) {
		return (false);
	}
	low_bits = n * l;
	*high_bits = n + zeros;
	if (*high_bits > (uint64_t)SIZE_MAX / 2) {
		return (false);
	}
	{
		/* Word counts in 64 bits (none overflows: n <= 2^58, so
		 * low_bits < 2^64 - 128, and zeros <= high_bits <= 2^63).
		 * Their sum must fit in size_t as a count of words;
		 * __sm_ef_alloc checks the byte size.  Comparing in uint64_t
		 * against a size_t limit is exact on every width, and never a
		 * constant test on LP64. */
		const uint64_t lw = low_bits / 64 + 2;
		const uint64_t hw = *high_bits / 64 + (*high_bits % 64 != 0);
		const uint64_t c1 = (n + SM_EF_SAMPLE - 1) / SM_EF_SAMPLE;
		const uint64_t c0 = (zeros + SM_EF_SAMPLE - 1) / SM_EF_SAMPLE;
		const uint64_t words_max = (uint64_t)SIZE_MAX;
		if (hw > words_max - lw || c1 > words_max - lw - hw ||
		    c0 > words_max - lw - hw - c1) {
			return (false);
		}
		/* One spare word so the two-word read in __sm_ef_get_bits
		 * stays in bounds at the end of low[]. */
		*low_words = (size_t)lw;
		*high_words = (size_t)hw;
		*s1 = (size_t)c1;
		*s0 = (size_t)c0;
	}
	return (true);
}

/* Allocate a frozen map of the given shape with zeroed arrays. */
static sm_frozen_t *
__sm_ef_alloc(uint64_t n, uint64_t max, uint32_t l)
{
	uint64_t high_bits;
	size_t lw, hw, s1, s0, total;
	sm_frozen_t *f;
	if (!__sm_ef_shape(n, max, l, &high_bits, &lw, &hw, &s1, &s0)) {
		return (NULL);
	}
	total = lw + hw + s1 + s0;
	if (total > (SIZE_MAX - SM_EF_STRUCT_BYTES) / sizeof(uint64_t)) {
		return (NULL);
	}
	f = (sm_frozen_t *)__sm_alloc_zero(SM_EF_STRUCT_BYTES +
	    total * sizeof(uint64_t));
	if (f == NULL) {
		return (NULL);
	}
	f->n = n;
	f->max = max;
	f->l = l;
	f->high_bits = high_bits;
	f->low_words = lw;
	f->high_words = hw;
	f->s1_count = s1;
	f->s0_count = s0;
	f->low = (uint64_t *)(void *)((uint8_t *)f + SM_EF_STRUCT_BYTES);
	f->high = f->low + lw;
	f->s1 = f->high + hw;
	f->s0 = f->s1 + s1;
	return (f);
}

/* Fill the select samples from high[]. */
static void
__sm_ef_build_samples(sm_frozen_t *f)
{
	uint64_t ones = 0, zeros = 0, pos;
	for (pos = 0; pos < f->high_bits; pos++) {
		if ((f->high[pos / 64] >> (pos % 64)) & 1) {
			if (ones % SM_EF_SAMPLE == 0) {
				f->s1[ones / SM_EF_SAMPLE] = pos;
			}
			ones++;
		} else {
			if (zeros % SM_EF_SAMPLE == 0) {
				f->s0[zeros / SM_EF_SAMPLE] = pos;
			}
			zeros++;
		}
	}
}

/* L = floor(log2(u / n)) with u = max + 1, clamped to [0, 63], computed
 * without forming u (max may be UINT64_MAX): u / n is max / n, plus one
 * when max % n == n - 1.  That plus one overflows only when u / n is
 * 2^64 (n == 1, max == UINT64_MAX), whose log is 64, clamped to 63. */
static uint32_t
__sm_ef_low_bits(uint64_t n, uint64_t max)
{
	uint64_t q;
	if (n == 0) {
		return (0);
	}
	q = max / n;
	if (max % n == n - 1) {
		if (q == UINT64_MAX) {
			return (63);
		}
		q++;
	}
	if (q <= 1) {
		return (0);
	}
	return ((uint32_t)(63 - SM_CLZ64(q)));
}

typedef struct {
	sm_frozen_t *f;
	uint64_t k;
	uint64_t last;
	bool fail;
} __sm_ef_builder_t;

static void
__sm_ef_add_batch(uint64_t vec[], size_t n, void *aux)
{
	__sm_ef_builder_t *b = (__sm_ef_builder_t *)aux;
	sm_frozen_t *f = b->f;
	size_t i;
	for (i = 0; i < n; i++) {
		const uint64_t x = vec[i];
		uint64_t pos;
		if (b->k >= f->n || (b->k > 0 && x <= b->last)) {
			b->fail = true;
			return;
		}
		pos = (x >> f->l) + b->k;
		f->high[pos / 64] |= UINT64_C(1) << (pos % 64);
		if (f->l > 0) {
			__sm_ef_set_bits(f->low, b->k * f->l, f->l,
			    x & ((UINT64_C(1) << f->l) - 1));
		}
		b->last = x;
		b->k++;
	}
}

sm_frozen_t *
sm_freeze(const sm_t *map)
{
	uint64_t n = 0;
	uint64_t max = 0;
	__sm_ef_builder_t b;
	if (map != NULL && !sm_is_empty(map)) {
		/* Count without sm_cardinality, which fills the cache through
		 * the const map. */
		__sm_run_pair_counts(map, NULL, &n, NULL, NULL, NULL);
		max = sm_maximum(map);
	}
	b.f = __sm_ef_alloc(n, max, __sm_ef_low_bits(n, max));
	if (b.f == NULL) {
		return (NULL);
	}
	b.k = 0;
	b.last = 0;
	b.fail = false;
	if (n > 0) {
		sm_scan_op(map, NULL, SM_OP_OR, __sm_ef_add_batch, 0, &b);
	}
	if (b.fail || b.k != n) {
		__sm_free(b.f);
		return (NULL);
	}
	__sm_ef_build_samples(b.f);
	return (b.f);
}

void
sm_frozen_free(sm_frozen_t *f)
{
	__sm_free(f);
}

size_t
sm_frozen_size(const sm_frozen_t *f)
{
	if (f == NULL) {
		return (0);
	}
	return (SM_EF_STRUCT_BYTES + (f->low_words + f->high_words +
	    f->s1_count + f->s0_count) * sizeof(uint64_t));
}

size_t
sm_frozen_cardinality(const sm_frozen_t *f)
{
	return (f == NULL ? 0 : (size_t)f->n);
}

bool
sm_frozen_contains(const sm_frozen_t *f, uint64_t idx)
{
	uint64_t r;
	if (f == NULL || f->n == 0 || idx > f->max) {
		return (false);
	}
	r = __sm_ef_rank_lt(f, idx);
	return (r < f->n && __sm_ef_get(f, r) == idx);
}

size_t
sm_frozen_rank(const sm_frozen_t *f, uint64_t x, uint64_t y)
{
	uint64_t upto;
	if (f == NULL || x > y) {
		return (0);
	}
	upto = (y >= f->max) ? f->n : __sm_ef_rank_lt(f, y + 1);
	return ((size_t)(upto - __sm_ef_rank_lt(f, x)));
}

uint64_t
sm_frozen_select(const sm_frozen_t *f, uint64_t n)
{
	if (f == NULL || n >= f->n) {
		return (SM_IDX_MAX);
	}
	return (__sm_ef_get(f, n));
}

uint64_t
sm_frozen_next_member(const sm_frozen_t *f, uint64_t prev_idx)
{
	uint64_t r;
	if (f == NULL || f->n == 0) {
		return (SM_IDX_MAX);
	}
	r = (prev_idx == SM_IDX_MAX) ? 0 : __sm_ef_rank_lt(f, prev_idx + 1);
	return (r < f->n ? __sm_ef_get(f, r) : SM_IDX_MAX);
}

uint64_t
sm_frozen_prev_member(const sm_frozen_t *f, uint64_t prev_idx)
{
	uint64_t r;
	if (f == NULL) {
		return (SM_IDX_MAX);
	}
	/* SM_IDX_MAX is the exclusive bound UINT64_MAX, as in sm_prev_member. */
	r = __sm_ef_rank_lt(f, prev_idx);
	return (r > 0 ? __sm_ef_get(f, r - 1) : SM_IDX_MAX);
}

/*
 * Visit the members in order: each one of high[] at position pos is
 * member k = (ones before it) with high part pos - k.  Calls fn(x, aux)
 * and stops early when it returns false.  Returns false on early stop.
 */
static bool
__sm_ef_each(const sm_frozen_t *f, bool (*fn)(uint64_t, void *), void *aux)
{
	uint64_t k = 0;
	size_t w;
	for (w = 0; w < f->high_words; w++) {
		uint64_t bits = f->high[w];
		while (bits != 0) {
			const uint64_t pos =
			    (uint64_t)w * 64 + (uint64_t)SM_CTZ64(bits);
			const uint64_t x = ((pos - k) << f->l) |
			    __sm_ef_get_bits(f->low, k * f->l, f->l);
			bits &= bits - 1;
			if (!fn(x, aux)) {
				return (false);
			}
			k++;
		}
	}
	return (true);
}

typedef struct {
	sm_t *map;
	sm_cursor_t cur;
} __sm_ef_thaw_t;

static bool
__sm_ef_thaw_one(uint64_t x, void *aux)
{
	__sm_ef_thaw_t *t = (__sm_ef_thaw_t *)aux;
	return (sm_add_grow_cursor(&t->map, x, &t->cur) == x);
}

sm_t *
sm_thaw(const sm_frozen_t *f)
{
	__sm_ef_thaw_t t;
	t.map = sm_create(0);
	__sm_cursor_reset(&t.cur);
	if (t.map == NULL || f == NULL) {
		return (t.map);
	}
	if (!__sm_ef_each(f, __sm_ef_thaw_one, &t)) {
		sm_free(t.map);
		return (NULL);
	}
	return (t.map);
}

/* Little-endian u64 load and store, independent of the host order. */
static uint64_t
__sm_ef_load_le(const uint8_t *p)
{
	uint64_t v = 0;
	int i;
	for (i = 7; i >= 0; i--) {
		v = (v << 8) | p[i];
	}
	return (v);
}

static void
__sm_ef_store_le(uint8_t *p, uint64_t v)
{
	int i;
	for (i = 0; i < 8; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}

size_t
sm_frozen_serialized_size(const sm_frozen_t *f)
{
	if (f == NULL) {
		return (0);
	}
	return ((SM_EF_HEADER_WORDS + f->low_words + f->high_words) *
	    sizeof(uint64_t));
}

size_t
sm_frozen_serialize(const sm_frozen_t *f, uint8_t *out, size_t out_size)
{
	const size_t need = sm_frozen_serialized_size(f);
	size_t i;
	uint8_t *p = out;
	if (f == NULL || out == NULL || out_size < need) {
		return (0);
	}
	__sm_ef_store_le(p, SM_EF_MAGIC);
	__sm_ef_store_le(p + 8, (uint64_t)SM_EF_VERSION |
	    ((uint64_t)f->l << 32));
	__sm_ef_store_le(p + 16, f->n);
	__sm_ef_store_le(p + 24, f->max);
	p += SM_EF_HEADER_WORDS * sizeof(uint64_t);
	for (i = 0; i < f->low_words + f->high_words; i++) {
		__sm_ef_store_le(p, f->low[i]);
		p += sizeof(uint64_t);
	}
	return (need);
}

typedef struct {
	uint64_t k;
	uint64_t last;
	bool ok;
} __sm_ef_check_t;

static bool
__sm_ef_check_one(uint64_t x, void *aux)
{
	__sm_ef_check_t *c = (__sm_ef_check_t *)aux;
	if (c->k > 0 && x <= c->last) {
		c->ok = false;
		return (false);
	}
	c->last = x;
	c->k++;
	return (true);
}

/*
 * Structural check of a decoded frozen map: high[] has exactly n ones
 * and nothing past high_bits, the members it decodes to strictly
 * increase and end at max, and no bit past the packed low parts is set.
 * Together these make every query stay inside the arrays and return the
 * member set the header claims.
 */
static bool
__sm_ef_valid(sm_frozen_t *f)
{
	__sm_ef_check_t c;
	uint64_t ones = 0;
	const uint64_t low_bits = f->n * f->l;
	size_t w;
	for (w = 0; w < f->high_words; w++) {
		ones += (uint64_t)SM_POPCOUNT64(f->high[w]);
	}
	if (ones != f->n || (f->high_bits % 64 != 0 &&
	    (f->high[f->high_words - 1] >> (f->high_bits % 64)) != 0)) {
		return (false);
	}
	for (w = (size_t)(low_bits / 64); w < f->low_words; w++) {
		const unsigned used = (w == low_bits / 64) ?
		    (unsigned)(low_bits % 64) : 0u;
		if (used == 0 ? f->low[w] != 0 : (f->low[w] >> used) != 0) {
			return (false);
		}
	}
	c.k = 0;
	c.last = 0;
	c.ok = true;
	(void)__sm_ef_each(f, __sm_ef_check_one, &c);
	return (c.ok && c.k == f->n && (f->n == 0 || c.last == f->max));
}

sm_frozen_t *
sm_frozen_deserialize(const uint8_t *in, size_t n)
{
	uint64_t ver;
	uint64_t count;
	uint64_t max;
	uint32_t l;
	uint64_t high_bits;
	size_t lw, hw, s1, s0, i;
	sm_frozen_t *f;
	const uint8_t *p;
	if (in == NULL || n < SM_EF_HEADER_WORDS * sizeof(uint64_t) ||
	    n % sizeof(uint64_t) != 0 || __sm_ef_load_le(in) != SM_EF_MAGIC) {
		return (NULL);
	}
	ver = __sm_ef_load_le(in + 8);
	count = __sm_ef_load_le(in + 16);
	max = __sm_ef_load_le(in + 24);
	l = (uint32_t)(ver >> 32);
	/* The low-bit width is a function of n and max; any other value is
	 * not something sm_freeze writes. */
	/* max == SM_IDX_MAX would be a member that is not one. */
	if ((ver & UINT64_C(0xFFFFFFFF)) != SM_EF_VERSION ||
	    max == SM_IDX_MAX || l != __sm_ef_low_bits(count, max) ||
	    (count == 0 && max != 0)) {
		return (NULL);
	}
	if (!__sm_ef_shape(count, max, l, &high_bits, &lw, &hw, &s1, &s0) ||
	    n / sizeof(uint64_t) - SM_EF_HEADER_WORDS != lw + hw) {
		return (NULL);
	}
	f = __sm_ef_alloc(count, max, l);
	if (f == NULL) {
		return (NULL);
	}
	p = in + SM_EF_HEADER_WORDS * sizeof(uint64_t);
	for (i = 0; i < lw + hw; i++) {
		f->low[i] = __sm_ef_load_le(p);
		p += sizeof(uint64_t);
	}
	if (!__sm_ef_valid(f)) {
		__sm_free(f);
		return (NULL);
	}
	__sm_ef_build_samples(f);
	return (f);
}

/* -------------------------------------------------------------------
 * Point-lookup / rank / select acceleration (Ideas 3, 4, 5)
 *
 * These add caller-owned, transient acceleration state on TOP of the
 * plain O(chunks) path.  None of them grow sm_t or touch the wire
 * format.  Each answers exactly as sm_contains / sm_rank / sm_select do
 * on the map it was built over; once the map is mutated the state is
 * stale and must be reset or rebuilt (see each type's contract in sm.h).
 * ------------------------------------------------------------------- */

/* -------------------------------------------------------------------
 * Idea 5: sm_contains_many -- batched point lookups in one sweep.
 * ------------------------------------------------------------------- */

void
sm_contains_many(const sm_t *map, const uint64_t *idxs, bool *results,
    size_t n)
{
	size_t count;
	uint8_t *base;
	uint8_t *p;
	size_t stream_end;
	size_t q = 0;
	size_t i;
	if (n == 0) {
		return;
	}
	if (idxs == NULL || results == NULL) {
		errno = EINVAL;
		return;
	}
	if (map == NULL) {
		for (q = 0; q < n; q++) {
			results[q] = false;
		}
		return;
	}

#ifdef SPARSEMAP_DIAGNOSTIC
	/* Contract: idxs MUST be sorted ascending. */
	for (q = 1; q < n; q++) {
		__sm_assert(idxs[q] >= idxs[q - 1]);
	}
#endif

	if (__sm_is_small(map)) {
		for (q = 0; q < n; q++) {
			results[q] = __sm_small_contains(map, idxs[q]);
		}
		return;
	}

	count = __sm_get_chunk_count(map);
	if (count == 0) {
		for (q = 0; q < n; q++) {
			results[q] = false;
		}
		return;
	}

	base = __sm_get_chunk_data(map, 0);
	p = base;
	stream_end =
	    (size_t)map->m_data_used - SM_SIZEOF_OVERHEAD;
	q = 0;

	/*
	 * One left-to-right sweep.  Walk chunks in order while draining the
	 * query cursor q into idxs[].  For each chunk [start, start+cap):
	 * queries strictly below start fall in a gap (false); queries below
	 * start+cap are answered by the within-chunk test; queries at or
	 * above start+cap belong to a later chunk, so advance the chunk.
	 * O(chunks + n).
	 */
	for (i = 0; i < count && q < n; i++) {
		const __sm_idx_t s = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_t chunk;
		size_t cap;
		uint64_t hi;
		size_t next_off;
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		cap = __sm_chunk_get_capacity(&chunk);
		hi = __sm_end(s, cap); /* exclusive top */

		/* Drain queries that fall before this chunk (gap -> false). */
		while (q < n && idxs[q] < (uint64_t)s) {
			results[q] = false;
			q++;
		}
		/* Answer queries that fall inside this chunk's covered span. */
		while (q < n && idxs[q] < hi) {
			results[q] =
			    __sm_chunk_is_set(&chunk, idxs[q] - (uint64_t)s);
			q++;
		}

		/* Advance to the next chunk. */
		next_off = (size_t)(p - base) +
		    SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		if (next_off >= stream_end) {
			break;
		}
		p = base + next_off;
	}

	/* Any queries past the last chunk are not set. */
	for (; q < n; q++) {
		results[q] = false;
	}
}

/* Set bits strictly below idx in a small-set map (sm_rank_many's
 * convention), via the inclusive-range helper. */
static size_t
__sm_batch_small_rank(const sm_t *map, uint64_t idx)
{
	return (idx == 0 ? 0 : __sm_small_rank1(map, 0, idx - 1));
}

/* Position of the k-th (0-based) set bit of a small-set map, or
 * SM_IDX_MAX when it has k or fewer members. */
static uint64_t
__sm_batch_small_select(const sm_t *map, uint64_t k)
{
	return (__sm_small_select(map, k, true));
}

/* -------------------------------------------------------------------
 * Idea 4: sm_locator_t -- transient two-level chunk directory.
 *
 * Chunks are variable-size, so the plain path reaches chunk i only by
 * walking chunks 0 .. i-1.  The locator records where every chunk is and
 * how many set bits precede it, in two levels (the RsVec layout, over
 * chunks rather than bit positions, since the universe is 2^64):
 *
 *   - per group of SM_LOC_GROUP chunks, absolute values for the group's
 *     first chunk: its start, the set bits before it, and its
 *     base-relative byte offset (g_start, g_set, g_offset);
 *   - per chunk, one u64 of deltas from its group's first chunk
 *     (c_rel): bits 0-15 the byte offset (16 chunks of at most 272
 *     bytes always fit), bits 16-31 the start in units of
 *     SM_CHUNK_MAX_CAPACITY, bits 32-63 the set bits before it.
 *
 * A group whose start delta does not fit (it spans more than 2^16
 * windows, 2^27 bits) is "wide": its chunks' absolute starts and set
 * prefixes go to w_start / w_set at slot g_wide[g], and c_rel keeps only
 * the offset.  The set delta of a narrow group is at most its start
 * delta, so it always fits.
 *
 * Every query is a binary search over the group arrays, then one over at
 * most SM_LOC_GROUP entries, then work inside one chunk: O(log chunks).
 * The three search keys are each non-decreasing in the chunk index: the
 * start; the set bits before the chunk; and the unset bits before it,
 * start - set prefix (every position below a chunk's start that is not
 * a set bit of an earlier chunk is unset).
 * ------------------------------------------------------------------- */

enum {
	SM_LOC_GROUP = 16,           /* chunks per absolute record */
	SM_LOC_GROUP_SHIFT = 4,      /* log2(SM_LOC_GROUP) */
	SM_LOC_KEY_START = 0,        /* search by chunk start */
	SM_LOC_KEY_SET = 1,          /* search by set bits before */
	SM_LOC_KEY_ZERO = 2          /* search by unset bits before */
};

#define SM_LOC_OFF_MASK   UINT64_C(0xFFFF)
#define SM_LOC_START_MAX  UINT64_C(0xFFFF)

/* The start of chunk i. */
static inline uint64_t
__sm_loc_start(const sm_locator_t *loc, size_t i)
{
	const size_t g = i >> SM_LOC_GROUP_SHIFT;
	if (loc->g_wide[g] != SIZE_MAX) {
		return (loc->w_start[loc->g_wide[g] * SM_LOC_GROUP +
		    (i & (SM_LOC_GROUP - 1))]);
	}
	return (loc->g_start[g] + ((loc->c_rel[i] >> 16) & SM_LOC_START_MAX) *
	    SM_CHUNK_MAX_CAPACITY);
}

/* The set bits in chunks 0 .. i-1. */
static inline uint64_t
__sm_loc_set(const sm_locator_t *loc, size_t i)
{
	const size_t g = i >> SM_LOC_GROUP_SHIFT;
	if (loc->g_wide[g] != SIZE_MAX) {
		return (loc->w_set[loc->g_wide[g] * SM_LOC_GROUP +
		    (i & (SM_LOC_GROUP - 1))]);
	}
	return (loc->g_set[g] + (loc->c_rel[i] >> 32));
}

/* The base-relative byte offset of chunk i. */
static inline size_t
__sm_loc_offset(const sm_locator_t *loc, size_t i)
{
	return (loc->g_offset[i >> SM_LOC_GROUP_SHIFT] +
	    (size_t)(loc->c_rel[i] & SM_LOC_OFF_MASK));
}

/* Search key `kind` of chunk i, and of group g's first chunk. */
static inline uint64_t
__sm_loc_key(const sm_locator_t *loc, size_t i, int kind)
{
	if (kind == SM_LOC_KEY_START) {
		return (__sm_loc_start(loc, i));
	}
	if (kind == SM_LOC_KEY_SET) {
		return (__sm_loc_set(loc, i));
	}
	return (__sm_loc_start(loc, i) - __sm_loc_set(loc, i));
}

static inline uint64_t
__sm_loc_group_key(const sm_locator_t *loc, size_t g, int kind)
{
	if (kind == SM_LOC_KEY_START) {
		return (loc->g_start[g]);
	}
	if (kind == SM_LOC_KEY_SET) {
		return (loc->g_set[g]);
	}
	return (loc->g_start[g] - loc->g_set[g]);
}

/* The last chunk whose key `kind` is <= x, or SIZE_MAX when even chunk
 * 0's key exceeds x.  Binary search over the groups, then over the at
 * most SM_LOC_GROUP chunks of the chosen group. */
static size_t
__sm_loc_find(const sm_locator_t *loc, uint64_t x, int kind)
{
	size_t lo = 0, hi = loc->n_grp;
	size_t first;
	while (lo < hi) {
		const size_t mid = lo + (hi - lo) / 2;
		if (__sm_loc_group_key(loc, mid, kind) <= x) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	if (lo == 0) {
		return (SIZE_MAX);
	}
	first = (lo - 1) << SM_LOC_GROUP_SHIFT;
	lo = first + 1;
	hi = first + SM_LOC_GROUP < loc->count ? first + SM_LOC_GROUP
	                                       : loc->count;
	while (lo < hi) {
		const size_t mid = lo + (hi - lo) / 2;
		if (__sm_loc_key(loc, mid, kind) <= x) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return (lo - 1);
}

/* True when the locator's fingerprint no longer matches its map, i.e. the
 * caller mutated the map without rebuilding.  A stale locator is a usage
 * error.  The check is O(1) and catches any mutation that inserts,
 * removes, or moves a chunk, or that changes the buffer or its used
 * size; it cannot see a bit flipped in place inside an existing chunk
 * (see the sm_locator_t contract in sm.h). */
static bool
__sm_locator_is_stale(const sm_locator_t *loc)
{
	const sm_t *map;
	uint8_t *base;
	__sm_idx_t first;
	__sm_idx_t last;
	if (loc == NULL || loc->map == NULL) {
		return (true);
	}
	map = loc->map;
	if (map->m_data != loc->data || map->m_data_used != loc->used) {
		return (true);
	}
	/* A cardinality cached at build time that is now invalid or
	 * different means a membership-changing call ran since.  The cache
	 * is filled lazily, so an unpopulated one at build proves nothing. */
	if (loc->card_plus1 != 0 && map->m_card_plus1 != loc->card_plus1) {
		return (true);
	}
	if (loc->small) {
		return (!__sm_is_small(map));
	}
	if (__sm_is_small(map) ||
	    __sm_get_chunk_count(map) != loc->count) {
		return (true);
	}
	if (loc->count == 0) {
		return (false); /* still empty: no chunk start to read */
	}
	base = __sm_get_chunk_data(map, 0);
	first = __sm_load_idx((const uint8_t *)base);
	if (first != loc->first_start) {
		return (true);
	}
	if ((size_t)loc->last_offset + sizeof(__sm_idx_t) >
	    (size_t)map->m_data_used - SM_SIZEOF_OVERHEAD) {
		return (true);
	}
	last =
	    __sm_load_idx((const uint8_t *)(base + loc->last_offset));
	if (last != loc->last_start) {
		return (true);
	}
	return (false);
}

/* Write group g's per-chunk records: deltas into c_rel when they fit,
 * otherwise absolute values into the wide arrays (grown here).  start[]
 * and set[] hold the group's n chunks.  Returns false on allocation
 * failure. */
static bool
__sm_loc_put_group(sm_locator_t *loc, size_t g, const uint64_t *start,
    const uint64_t *set, size_t n, size_t *wide_cap)
{
	const size_t first = g << SM_LOC_GROUP_SHIFT;
	bool narrow = true;
	size_t j;
	loc->g_start[g] = start[0];
	loc->g_set[g] = set[0];
	/* Only the start delta can overflow.  The set bits in chunks
	 * first .. first+j-1 all lie in [start[0], start[j]), so the set
	 * delta never exceeds the start delta, under 2^27 when that fits. */
	for (j = 0; j < n; j++) {
		if ((start[j] - start[0]) / SM_CHUNK_MAX_CAPACITY >
		    SM_LOC_START_MAX) {
			narrow = false;
		}
	}
	if (narrow) {
		loc->g_wide[g] = SIZE_MAX;
		for (j = 0; j < n; j++) {
			loc->c_rel[first + j] |=
			    (((start[j] - start[0]) / SM_CHUNK_MAX_CAPACITY)
			        << 16) |
			    ((set[j] - set[0]) << 32);
		}
		return (true);
	}
	if (loc->n_wide == *wide_cap) {
		const size_t cap = *wide_cap ? *wide_cap * 2 : 4;
		uint64_t *ws = (uint64_t *)__sm_realloc(loc->w_start,
		    cap * SM_LOC_GROUP * sizeof(uint64_t));
		uint64_t *wt;
		if (ws == NULL) {
			return (false);
		}
		loc->w_start = ws;
		wt = (uint64_t *)__sm_realloc(loc->w_set,
		    cap * SM_LOC_GROUP * sizeof(uint64_t));
		if (wt == NULL) {
			return (false);
		}
		loc->w_set = wt;
		*wide_cap = cap;
	}
	loc->g_wide[g] = loc->n_wide;
	for (j = 0; j < n; j++) {
		loc->w_start[loc->n_wide * SM_LOC_GROUP + j] = start[j];
		loc->w_set[loc->n_wide * SM_LOC_GROUP + j] = set[j];
	}
	loc->n_wide++;
	return (true);
}

/* Record the fingerprint of map in loc (see __sm_locator_is_stale). */
static void
__sm_loc_fingerprint(sm_locator_t *loc, const sm_t *map)
{
	loc->map = map;
	loc->data = map->m_data;
	loc->used = map->m_data_used;
	loc->card_plus1 = map->m_card_plus1;
}

/* One O(chunk count) walk filling the directory of a chunk-mode map with
 * count > 0 chunks.  Returns false on allocation failure. */
static bool
__sm_loc_fill(sm_locator_t *loc, const sm_t *map, size_t count)
{
	uint64_t start[SM_LOC_GROUP];
	uint64_t set[SM_LOC_GROUP];
	uint8_t *base = __sm_get_chunk_data(map, 0);
	const size_t stream_end =
	    (size_t)map->m_data_used - SM_SIZEOF_OVERHEAD;
	size_t off = 0;
	size_t wide_cap = 0;
	uint64_t running = 0; /* set bits in the chunks before chunk i */
	size_t i;
	for (i = 0; i < count; i++) {
		const size_t g = i >> SM_LOC_GROUP_SHIFT;
		const size_t j = i & (SM_LOC_GROUP - 1);
		__sm_chunk_t chunk;
		__sm_chunk_rank_t rank;
		size_t cap;
		__sm_chunk_init(&chunk, base + off + SM_SIZEOF_OVERHEAD);
		if (j == 0) {
			loc->g_offset[g] = off;
		}
		start[j] = (uint64_t)__sm_load_idx(base + off);
		set[j] = running;
		loc->c_rel[i] = (uint64_t)(off - loc->g_offset[g]);
		loc->last_offset = off;
		loc->last_start = start[j];
		cap = __sm_chunk_get_capacity(&chunk);
		running +=
		    (uint64_t)__sm_chunk_rank(&rank, true, &chunk, 0, cap - 1);
		if ((j == SM_LOC_GROUP - 1 || i + 1 == count) &&
		    !__sm_loc_put_group(loc, g, start, set, j + 1, &wide_cap)) {
			return (false);
		}
		off += SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		if (off >= stream_end && i + 1 < count) {
			return (false); /* count over-claims the stream */
		}
	}
	loc->total = running;
	return (true);
}

sm_locator_t *
sm_locator_build(const sm_t *map)
{
	sm_locator_t *loc;
	size_t count;
	if (map == NULL) {
		return (NULL);
	}
	loc = (sm_locator_t *)__sm_alloc_zero(sizeof(*loc));
	if (loc == NULL) {
		return (NULL);
	}
	/* A small-set map has no chunk stream; its queries run straight on
	 * its at most SM_SMALL_MAX_WORDS words. */
	if (__sm_is_small(map)) {
		__sm_loc_fingerprint(loc, map);
		loc->small = true;
		return (loc);
	}
	count = __sm_get_chunk_count(map);
	if (count == 0) {
		/* No directory: every query finds no chunk, which answers
		 * for the empty map. */
		__sm_loc_fingerprint(loc, map);
		return (loc);
	}
	loc->count = count;
	loc->n_grp = (count + SM_LOC_GROUP - 1) >> SM_LOC_GROUP_SHIFT;
	loc->g_start = (uint64_t *)__sm_alloc(loc->n_grp * sizeof(uint64_t));
	loc->g_set = (uint64_t *)__sm_alloc(loc->n_grp * sizeof(uint64_t));
	loc->g_offset = (size_t *)__sm_alloc(loc->n_grp * sizeof(size_t));
	loc->g_wide = (size_t *)__sm_alloc(loc->n_grp * sizeof(size_t));
	loc->c_rel = (uint64_t *)__sm_alloc(count * sizeof(uint64_t));
	if (loc->g_start == NULL || loc->g_set == NULL ||
	    loc->g_offset == NULL || loc->g_wide == NULL ||
	    loc->c_rel == NULL || !__sm_loc_fill(loc, map, count)) {
		sm_locator_free(loc);
		return (NULL);
	}
	__sm_loc_fingerprint(loc, map);
	loc->first_start = loc->g_start[0];
	return (loc);
}

void
sm_locator_free(sm_locator_t *loc)
{
	if (loc == NULL) {
		return;
	}
	__sm_free(loc->g_start);
	__sm_free(loc->g_set);
	__sm_free(loc->g_offset);
	__sm_free(loc->g_wide);
	__sm_free(loc->c_rel);
	__sm_free(loc->w_start);
	__sm_free(loc->w_set);
	__sm_free(loc);
}

/* Load chunk i into *chunk; returns its start. */
static inline uint64_t
__sm_loc_chunk(const sm_locator_t *loc, size_t i, __sm_chunk_t *chunk)
{
	uint8_t *p = __sm_get_chunk_data(loc->map, __sm_loc_offset(loc, i));
	__sm_chunk_init(chunk, p + SM_SIZEOF_OVERHEAD);
	return (__sm_loc_start(loc, i));
}

/* Set bits in [0, x] of a fresh chunk-mode locator's map: the set bits
 * before the last chunk starting at or below x, plus that chunk's set
 * bits up to x. */
static uint64_t
__sm_loc_rank_upto(const sm_locator_t *loc, uint64_t x)
{
	const size_t i = __sm_loc_find(loc, x, SM_LOC_KEY_START);
	__sm_chunk_t chunk;
	__sm_chunk_rank_t rank;
	uint64_t s;
	size_t cap;
	uint64_t to;
	if (i == SIZE_MAX) {
		return (0);
	}
	s = __sm_loc_chunk(loc, i, &chunk);
	cap = __sm_chunk_get_capacity(&chunk);
	to = x - s < (uint64_t)cap ? x - s : (uint64_t)cap - 1;
	return (__sm_loc_set(loc, i) +
	    (uint64_t)__sm_chunk_rank(&rank, true, &chunk, 0, (size_t)to));
}

/* Set bits in [0, x] of a small-set map. */
static uint64_t
__sm_loc_small_rank_upto(const sm_t *map, uint64_t x)
{
	if (x >= (uint64_t)SM_SMALL_MAX_BITS) {
		return ((uint64_t)__sm_small_cardinality(map));
	}
	return ((uint64_t)__sm_batch_small_rank(map, x + 1));
}

/* Set bits in [0, x], whichever mode the (fresh) locator is in. */
static uint64_t
__sm_loc_upto(const sm_locator_t *loc, uint64_t x)
{
	if (loc->small) {
		return (__sm_loc_small_rank_upto(loc->map, x));
	}
	return (__sm_loc_rank_upto(loc, x));
}

/* The k-th set bit, whichever mode the (fresh) locator is in. */
static uint64_t
__sm_loc_select1(const sm_locator_t *loc, uint64_t k)
{
	size_t i;
	__sm_chunk_t chunk;
	uint64_t s;
	ssize_t rem;
	size_t at;
	if (loc->small) {
		return (__sm_batch_small_select(loc->map, k));
	}
	if (k >= loc->total) {
		return (SM_IDX_MAX);
	}
	/* k < total, so chunk i holds the k-th set bit: the next chunk's
	 * prefix (or the total) exceeds k. */
	i = __sm_loc_find(loc, k, SM_LOC_KEY_SET);
	s = __sm_loc_chunk(loc, i, &chunk);
	rem = (ssize_t)(k - __sm_loc_set(loc, i));
	at = __sm_chunk_select(&chunk, rem, &rem, true);
	return (s + at);
}

/* The rem-th unset position at or after `from`, given that the 64-bit
 * word w holds the set bits of [from, from + 64): rem < 64 - popcount(w)
 * on entry. */
static uint64_t
__sm_loc_word_select0(uint64_t from, __sm_bitvec_t w, uint64_t rem)
{
	return (from + (uint64_t)__sm_word_select(~w, (size_t)rem));
}

/* The rem-th unset position at or after s + n, where every position
 * from there on is unset, or SM_IDX_MAX when that is past 2^64 - 2.
 * Taking the start and length rather than their sum keeps "the span
 * reaches 2^64" (no positions left) apart from an empty span at 0. */
static uint64_t
__sm_loc_tail_select0(uint64_t s, uint64_t n, uint64_t rem)
{
	uint64_t tail;
	if (n > UINT64_MAX - s) {
		return (SM_IDX_MAX);
	}
	tail = s + n;
	if (rem >= UINT64_MAX - tail) {
		return (SM_IDX_MAX);
	}
	return (tail + rem);
}

/* The k-th unset position of a small-set map (see sm_locator_select). */
static uint64_t
__sm_loc_small_select0(const sm_t *map, uint64_t k)
{
	const __sm_bitvec_unaligned_t *w = __sm_small_words(map);
	const size_t nw = __sm_small_nwords(map);
	size_t i;
	for (i = 0; i < nw; i++) {
		const uint64_t z = 64 - (uint64_t)SM_POPCOUNT64(w[i]);
		if (k < z) {
			return (__sm_loc_word_select0((uint64_t)i * 64, w[i],
			    k));
		}
		k -= z;
	}
	return (__sm_loc_tail_select0(0, (uint64_t)nw * 64, k));
}

/* The k-th unset position of a fresh chunk-mode locator's map.  Chunk i,
 * the last whose unset-bits-before key is <= k, starts at or before the
 * answer, and the answer lies below the next chunk's start (whose key
 * exceeds k).  Inside chunk i the bits are positional: slot v covers
 * [s + 64 v, s + 64 v + 64), and a NONE slot holds no set bits. */
static uint64_t
__sm_loc_select0(const sm_locator_t *loc, uint64_t k)
{
	const size_t i = __sm_loc_find(loc, k, SM_LOC_KEY_ZERO);
	__sm_chunk_t chunk;
	__sm_bitvec_t words[SM_FLAGS_PER_INDEX];
	int cap_flags[SM_FLAGS_PER_INDEX];
	uint64_t s;
	uint64_t rem;
	size_t v;
	if (i == SIZE_MAX) {
		return (k); /* in the gap before chunk 0 */
	}
	s = __sm_loc_chunk(loc, i, &chunk);
	rem = k - (s - __sm_loc_set(loc, i));
	if (__sm_chunk_is_rle(&chunk)) {
		const uint64_t len = __sm_chunk_rle_get_length(&chunk);
		return (__sm_loc_tail_select0(s, len, rem));
	}
	__sm_expand_sparse_chunk(&chunk, words, cap_flags);
	for (v = 0; v < SM_FLAGS_PER_INDEX; v++) {
		const uint64_t z = 64 - (uint64_t)SM_POPCOUNT64(words[v]);
		if (rem < z) {
			const uint64_t from =
			    s + (uint64_t)v * SM_BITS_PER_VECTOR;
			return (__sm_loc_word_select0(from, words[v], rem));
		}
		rem -= z;
	}
	return (__sm_loc_tail_select0(s, SM_CHUNK_MAX_CAPACITY, rem));
}

bool
sm_locator_contains(const sm_locator_t *loc, uint64_t idx)
{
	size_t i;
	__sm_chunk_t chunk;
	uint64_t s;
	if (__sm_locator_is_stale(loc)) {
		__sm_assert(false);
		return (sm_contains(loc ? loc->map : NULL, idx, NULL));
	}
	if (loc->small) {
		return (__sm_small_contains(loc->map, idx));
	}
	i = __sm_loc_find(loc, idx, SM_LOC_KEY_START);
	if (i == SIZE_MAX) {
		return (false);
	}
	s = __sm_loc_chunk(loc, i, &chunk);
	/* idx - s < cap, not idx < s + cap: the chunk ending at 2^64 wraps
	 * s + cap to 0. */
	if (idx - s >= (uint64_t)__sm_chunk_get_capacity(&chunk)) {
		return (false);
	}
	return (__sm_chunk_is_set(&chunk, (size_t)(idx - s)));
}

size_t
sm_locator_rank(const sm_locator_t *loc, uint64_t lo, uint64_t hi, bool value)
{
	uint64_t set;
	uint64_t span;
	if (__sm_locator_is_stale(loc)) {
		__sm_assert(false);
		/* sm_rank does not accept a NULL map: answer directly. */
		if (loc == NULL || loc->map == NULL) {
			return (0);
		}
		return (sm_rank((sm_t *)loc->map, lo, hi, value));
	}
	if (lo > hi) {
		return (0);
	}
	set = __sm_loc_upto(loc, hi);
	if (lo > 0) {
		set -= __sm_loc_upto(loc, lo - 1);
	}
	if (value) {
		return ((size_t)set);
	}
	/* Unset = width - set, with the width saturated exactly as sm_rank
	 * saturates it for the full 2^64 range. */
	span = hi - lo;
	return ((span == UINT64_MAX ? SIZE_MAX : (size_t)(span + 1)) -
	    (size_t)set);
}

uint64_t
sm_locator_select(const sm_locator_t *loc, uint64_t n, bool value)
{
	if (__sm_locator_is_stale(loc)) {
		__sm_assert(false);
		/* sm_select does not accept a NULL map: answer directly. */
		if (loc == NULL || loc->map == NULL) {
			return (SM_IDX_MAX);
		}
		return (sm_select((sm_t *)loc->map, n, value));
	}
	if (value) {
		return (__sm_loc_select1(loc, n));
	}
	if (loc->small) {
		return (__sm_loc_small_select0(loc->map, n));
	}
	return (__sm_loc_select0(loc, n));
}

/*
 * sm_locator_next_member: the first set bit above prev_idx is the one
 * whose rank is the number of set bits in [0, prev_idx].  Two directory
 * lookups, so a scan in either direction is O(log chunks) per step even
 * across long stretches of one-member chunks.
 */
uint64_t
sm_locator_next_member(const sm_locator_t *loc, uint64_t prev_idx)
{
	if (__sm_locator_is_stale(loc)) {
		__sm_assert(false);
		return (sm_next_member(loc ? loc->map : NULL, prev_idx, NULL));
	}
	if (prev_idx == SM_IDX_MAX) {
		return (__sm_loc_select1(loc, 0));
	}
	return (__sm_loc_select1(loc, __sm_loc_upto(loc, prev_idx)));
}

/*
 * sm_locator_prev_member: the last set bit below prev_idx is the one
 * whose rank is one less than the number of set bits in
 * [0, prev_idx - 1].  SM_IDX_MAX ("from the end") is the exclusive bound
 * 2^64 - 1, as in sm_prev_member.
 */
uint64_t
sm_locator_prev_member(const sm_locator_t *loc, uint64_t prev_idx)
{
	uint64_t below;
	if (__sm_locator_is_stale(loc)) {
		__sm_assert(false);
		return (sm_prev_member(loc ? loc->map : NULL, prev_idx, NULL));
	}
	if (prev_idx == 0) {
		return (SM_IDX_MAX);
	}
	below = __sm_loc_upto(loc, prev_idx - 1);
	if (below == 0) {
		return (SM_IDX_MAX);
	}
	return (__sm_loc_select1(loc, below - 1));
}

/* -------------------------------------------------------------------
 * Batch rank and select: one left-to-right sweep, like sm_contains_many.
 * ------------------------------------------------------------------- */

/*
 * sm_rank_many: out[q] = set bits strictly below idxs[q], for ascending
 * idxs.  One sweep over the chunks carries the set bits in every chunk
 * already passed; a query below a chunk's start takes that running
 * count, a query inside the chunk adds the chunk's set bits below it,
 * and a query at or past the chunk's end waits for a later chunk.
 * O(chunks + n).
 */
void
sm_rank_many(const sm_t *map, const uint64_t *idxs, size_t *out, size_t n)
{
	size_t count;
	uint8_t *base;
	uint8_t *p;
	size_t stream_end;
	size_t running = 0; /* set bits in the chunks before p */
	size_t q = 0;
	size_t i;
	if (n == 0) {
		return;
	}
	if (idxs == NULL || out == NULL) {
		errno = EINVAL;
		return;
	}
	if (map == NULL) {
		for (q = 0; q < n; q++) {
			out[q] = 0;
		}
		return;
	}

#ifdef SPARSEMAP_DIAGNOSTIC
	/* Contract: idxs MUST be sorted ascending.  The check borrows the
	 * query cursor q, which the answer loop below starts from. */
	for (q = 1; q < n; q++) {
		__sm_assert(idxs[q] >= idxs[q - 1]);
	}
	q = 0;
#endif

	if (__sm_is_small(map)) {
		for (q = 0; q < n; q++) {
			out[q] = __sm_batch_small_rank(map, idxs[q]);
		}
		return;
	}

	count = __sm_get_chunk_count(map);
	base = count ? __sm_get_chunk_data(map, 0) : NULL;
	p = base;
	stream_end = (size_t)map->m_data_used - SM_SIZEOF_OVERHEAD;
	for (i = 0; i < count && q < n; i++) {
		const __sm_idx_t s = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_t chunk;
		__sm_chunk_rank_t rank;
		size_t cap;
		size_t next_off;
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		cap = __sm_chunk_get_capacity(&chunk);

		/* Queries at or below this chunk's start: nothing of it is
		 * below them. */
		while (q < n && idxs[q] <= (uint64_t)s) {
			out[q] = running;
			q++;
		}
		/* Queries inside the chunk.  idx - s < cap rather than
		 * idx < s + cap: the chunk that ends at 2^64 wraps s + cap. */
		while (q < n && idxs[q] - (uint64_t)s < cap) {
			out[q] = running + __sm_chunk_rank(&rank, true, &chunk,
			    0, (size_t)(idxs[q] - (uint64_t)s) - 1);
			q++;
		}
		running += __sm_chunk_rank(&rank, true, &chunk, 0, cap - 1);

		next_off = (size_t)(p - base) +
		    SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		if (next_off >= stream_end) {
			break;
		}
		p = base + next_off;
	}

	/* Queries past the last chunk see every set bit. */
	for (; q < n; q++) {
		out[q] = running;
	}
}

/*
 * sm_select_many: out[q] = sm_select(map, ks[q], true), for ascending
 * ks.  One sweep over the chunks carries the set bits before the
 * current chunk; a k below running + this chunk's set bits is answered
 * by __sm_chunk_select inside the chunk, otherwise the sweep advances.
 * O(chunks + n).
 */
void
sm_select_many(const sm_t *map, const uint64_t *ks, uint64_t *out, size_t n)
{
	size_t count;
	uint8_t *base;
	uint8_t *p;
	size_t stream_end;
	uint64_t running = 0; /* set bits in the chunks before p */
	size_t q = 0;
	size_t i;
	if (n == 0) {
		return;
	}
	if (ks == NULL || out == NULL) {
		errno = EINVAL;
		return;
	}
	if (map == NULL) {
		for (q = 0; q < n; q++) {
			out[q] = SM_IDX_MAX;
		}
		return;
	}

#ifdef SPARSEMAP_DIAGNOSTIC
	/* Contract: ks MUST be sorted ascending.  The check borrows the
	 * query cursor q, which the answer loop below starts from. */
	for (q = 1; q < n; q++) {
		__sm_assert(ks[q] >= ks[q - 1]);
	}
	q = 0;
#endif

	if (__sm_is_small(map)) {
		for (q = 0; q < n; q++) {
			out[q] = __sm_batch_small_select(map, ks[q]);
		}
		return;
	}

	count = __sm_get_chunk_count(map);
	base = count ? __sm_get_chunk_data(map, 0) : NULL;
	p = base;
	stream_end = (size_t)map->m_data_used - SM_SIZEOF_OVERHEAD;
	for (i = 0; i < count && q < n; i++) {
		const __sm_idx_t s = __sm_load_idx((const uint8_t *)p);
		__sm_chunk_t chunk;
		__sm_chunk_rank_t rank;
		size_t cap;
		uint64_t set;
		size_t next_off;
		__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
		cap = __sm_chunk_get_capacity(&chunk);
		set = (uint64_t)__sm_chunk_rank(&rank, true, &chunk, 0,
		    cap - 1);

		/* Every k in [running, running + set) is in this chunk. */
		while (q < n && ks[q] >= running && ks[q] - running < set) {
			ssize_t rem = (ssize_t)(ks[q] - running);
			const size_t at =
			    __sm_chunk_select(&chunk, rem, &rem, true);
			out[q] = (uint64_t)s + at;
			q++;
		}
		running += set;

		next_off = (size_t)(p - base) +
		    SM_SIZEOF_OVERHEAD + __sm_chunk_get_size(&chunk);
		if (next_off >= stream_end) {
			break;
		}
		p = base + next_off;
	}

	/* Every remaining k is at or past the cardinality. */
	for (; q < n; q++) {
		out[q] = SM_IDX_MAX;
	}
}

/* -------------------------------------------------------------------
 * Idea 3: sm_cursor_cached_t -- fixed 8-way MRU chunk cache.
 * ------------------------------------------------------------------- */

bool
sm_contains_cached(const sm_t *map, uint64_t idx, sm_cursor_cached_t *cache)
{
	uint8_t w;
	ssize_t offset;
	uint8_t *p;
	__sm_idx_t start;
	__sm_chunk_t chunk;
	size_t cap;
	uint8_t slot;
	if (map == NULL) {
		return (false);
	}
	if (cache == NULL || __sm_is_small(map)) {
		return (sm_contains(map, idx, NULL));
	}

	/* 1. Probe the <=8 valid ways for a covering chunk (a hit). */
	for (w = 0; w < SM_CACHE_WAYS; w++) {
		if ((cache->valid & (uint8_t)(1u << w)) == 0) {
			continue;
		}
		if (idx >= cache->start_idx[w] && idx < cache->end_idx[w]) {
			uint8_t *hp =
			    __sm_get_chunk_data(map, cache->offset[w]);
			__sm_chunk_t hc;
			__sm_chunk_init(&hc, hp + SM_SIZEOF_OVERHEAD);
			return (__sm_chunk_is_set(&hc,
			    idx - cache->start_idx[w]));
		}
	}

	/* 2. Miss: walk from the head, then insert the located chunk. */
	offset = __sm_get_chunk_offset(map, idx, NULL);
	if (offset == -1) {
		return (false);
	}
	p = __sm_get_chunk_data(map, (size_t)offset);
	start = __sm_load_idx((const uint8_t *)p);
	__sm_chunk_init(&chunk, p + SM_SIZEOF_OVERHEAD);
	cap = __sm_chunk_get_capacity(&chunk);

	/* 3. Insert (start, start+cap, offset) at the round-robin slot. */
	slot = cache->mru;
	cache->start_idx[slot] = (uint64_t)start;
	cache->end_idx[slot] = __sm_end(start, cap);
	cache->offset[slot] = (size_t)offset;
	cache->valid |= (uint8_t)(1u << slot);
	cache->mru = (uint8_t)((slot + 1) % SM_CACHE_WAYS);

	/* Out of bounds of the located chunk -> not set (matches
	 * sm_contains). */
	if (idx < (uint64_t)start || idx - (uint64_t)start >= cap) {
		return (false);
	}
	return (__sm_chunk_is_set(&chunk, idx - (uint64_t)start));
}
