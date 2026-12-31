/*
 * src/am/amscan.c - scan path.
 *
 * Phase 3 (this file): exact-regex (k=0) scan.
 *
 *   ambeginscan:  allocate scan state (TreScanState) as scan->opaque.
 *   amrescan:     copy keys; decode tre_pattern from scan key's sk_argument;
 *                 parse regex; extract TrigramQuery; stash on scan state.
 *   amgetbitmap:  walk posting trees for each required trigram, AND the
 *                 results, emit to TIDBitmap via tbm_add_tuples.
 *   amendscan:    free scan state.
 *
 * Phase 5 extends amgetbitmap with the tier-1 range bloom and k>0 via
 * Navarro tiling.  (The per-tuple bloom / positional tier-3 filters were
 * removed in 3.0.0; the executor recheck is authoritative.)
 */

#include "postgres.h"

#include <limits.h>
#include <string.h>

#include "access/amapi.h"
#include "access/genam.h"
#include "access/heapam.h"
#include "access/relscan.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/index.h"
#include "executor/executor.h"
#include "executor/tuptable.h"
#include "miscadmin.h"
#include "nodes/tidbitmap.h"
#include "pgstat.h"
#include "storage/bufmgr.h"
#include "utils/elog.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include "pg_tre/like_translate.h"
#include "pg_tre/amapi.h"
#include "pg_tre/bloom.h"
#include "pg_tre/pattern_cache.h"
#include "pg_tre/pg_tre.h"
#include "pg_tre/page.h"
#include "pg_tre/pending.h"
#include "pg_tre/posting.h"
#include "pg_tre/regex_ast.h"
#include "pg_tre/run_catalog.h"
#include "pg_tre/meta.h"
#include "pg_tre/surf.h"
#include "pg_tre/surf_page.h"
#include "pg_tre/sparsemap.h"
#include "pg_tre/tre_match.h"

/*
 * Pinning entrypoints for the compiled-pattern cache.  Declared here
 * because pattern_cache.h is shared and owned elsewhere; the pin/unpin
 * API is consumed only by this translation unit (the KNN scan loop).
 * tre_cache_lookup_pinned() returns a compiled handle whose cache slot
 * is pinned against LRU eviction until tre_cache_release() drops the
 * pin -- without this, a long re-entrant scan that compiles >= 32 other
 * patterns could evict and free the handle still in use (use-after-free).
 */
extern void *tre_cache_lookup_pinned(const char *pattern, int pattern_len,
                                     Oid collation);
extern void tre_cache_release(void *compiled);


/*
 * KNN heap entry: packed TID + computed edit distance.
 * Used for the index-side ORDER BY <@> path; see knn_build /
 * pg_tre_amgettuple below.
 */
typedef struct OrderEntry
{
    uint64  packed_tid;
    int32   dist[FLEXIBLE_ARRAY_MEMBER];    /* one per ORDER BY key */
} OrderEntry;

/* OrderEntry.dist of a row the pattern does not match: a NULL distance. */
#define KNN_NO_MATCH    PG_INT32_MAX

typedef struct TreScanState
{
    MemoryContext  scan_cxt;   /* per-scan memory context */
    TreParseCtx    parse_ctx;
    TrigramQuery   q;
    bool           query_valid;
    bool           null_key;    /* a WHERE key is NULL: no row can match */

    /*
     * KNN / ORDER BY <@> state.  Populated lazily on first amgettuple
     * call.  We compute the candidate sparsemap (same as amgetbitmap),
     * compute exact distance for each candidate by heap-fetching the
     * indexed column, sort by (distance ASC, packed_tid ASC) for
     * deterministic tie-breaking, and stream results in order.
     *
     * Why no online min-heap with early termination?  The pg_tre index
     * does not store the indexed text -- only trigrams and TIDs.  We
     * have no per-row distance lower bound from the index alone, so
     * the closest unexamined candidate could have distance 0.  Any
     * "streaming" approach would still have to examine every
     * candidate before the first emit can be proven safe.  Pre-sorting
     * is functionally identical and simpler than the equivalent heap
     * drain.  Early termination at LIMIT is a property of the executor:
     * once the LIMIT node has its N rows it stops calling amgettuple,
     * leaving any tail of the sorted array untouched.
     */
    bool             knn_ready;
    char            *knn_entries;    /* knn_n OrderEntry, knn_entry_size each */
    Size             knn_entry_size;
    int              knn_n;
    int              knn_pos;
    int              knn_markpos;    /* saved knn_pos for ammarkpos/amrestrpos */
} TreScanState;

IndexScanDesc
pg_tre_ambeginscan(Relation index, int nkeys, int norderbys)
{
    IndexScanDesc  scan = RelationGetIndexScan(index, nkeys, norderbys);
    TreScanState  *st;

    st = (TreScanState *) palloc0(sizeof(*st));
    st->scan_cxt = AllocSetContextCreate(CurrentMemoryContext,
                                         "pg_tre scan",
                                         ALLOCSET_DEFAULT_SIZES);
    st->query_valid = false;
    st->knn_ready = false;
    st->knn_entries = NULL;
    st->knn_n = 0;
    st->knn_pos = 0;
    st->knn_markpos = -1;

    /*
     * RelationGetIndexScan does NOT allocate xs_orderbyvals /
     * xs_orderbynulls in PG18; the AM is expected to do it (see
     * gistscan.c / spgscan.c for the pattern).  Without these
     * allocations, scan->xs_orderbyvals points at randomized
     * memory in --enable-cassert builds and the executor will
     * crash on the first KNN result.
     */
    if (norderbys > 0)
    {
        scan->xs_orderbyvals  = palloc0(sizeof(Datum) * norderbys);
        scan->xs_orderbynulls = palloc(sizeof(bool) * norderbys);
        memset(scan->xs_orderbynulls, true, sizeof(bool) * norderbys);
    }
    scan->opaque = st;
    return scan;
}

void
pg_tre_amrescan(IndexScanDesc scan, ScanKey keys, int nkeys,
                ScanKey orderbys, int norderbys)
{
    TreScanState *st = (TreScanState *) scan->opaque;
    MemoryContext old;
    ScanKey        sk = NULL;
    struct TrePatternData *pat;
    char          *pattern_str;
    int            pattern_len;
    int32          max_cost;

    if (keys && scan->numberOfKeys > 0)
        memcpy(scan->keyData, keys,
               scan->numberOfKeys * sizeof(ScanKeyData));
    if (orderbys && scan->numberOfOrderBys > 0)
        memcpy(scan->orderByData, orderbys,
               scan->numberOfOrderBys * sizeof(ScanKeyData));

    /* Reset per-scan context. */
    MemoryContextReset(st->scan_cxt);
    st->query_valid = false;
    st->null_key = false;
    /* Reset KNN state (memory was in scan_cxt, just freed). */
    st->knn_ready = false;
    st->knn_entries = NULL;
    st->knn_n = 0;
    st->knn_pos = 0;
    st->knn_markpos = -1;

    if (scan->numberOfKeys < 1 && scan->numberOfOrderBys < 1)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_tre: scan requires at least one key or ORDER BY")));

    /*
     * Our operators are strict, so a NULL key matches nothing.  The planner
     * removes a NULL constant, but not a NULL array element, parameter or
     * join key.
     */
    for (int i = 0; i < scan->numberOfKeys; i++)
    {
        if (scan->keyData[i].sk_flags & SK_ISNULL)
        {
            st->null_key = true;
            st->query_valid = true;
            return;
        }
    }

    /*
     * Pick the pattern source.  Prefer the WHERE clause's %~~ argument
     * (which determines the candidate set) over the ORDER BY <@>
     * argument.  When there is no WHERE clause, fall back to ORDER BY
     * so the planner can drive a pure KNN scan.
     */
    if (scan->numberOfKeys >= 1)
    {
        sk = &scan->keyData[0];
        switch (sk->sk_strategy)
        {
            case PG_TRE_STRATEGY_APPROX_MATCH:
            case PG_TRE_STRATEGY_LIKE:
            case PG_TRE_STRATEGY_ILIKE:
            case PG_TRE_STRATEGY_REGEX:
            case PG_TRE_STRATEGY_IREGEX:
            case PG_TRE_STRATEGY_EQUAL:
                break;
            default:
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("pg_tre: unsupported scan strategy %d",
                                sk->sk_strategy)));
        }
    }
    else
    {
        sk = &scan->orderByData[0];
        if (sk->sk_strategy != PG_TRE_STRATEGY_DISTANCE)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pg_tre: unsupported ORDER BY strategy %d",
                            sk->sk_strategy)));
    }

    old = MemoryContextSwitchTo(st->scan_cxt);

    /*
     * Acquire the pattern string + edit-distance budget.
     *
     * Strategy 1 (%~~) and 2 (<@>) carry a tre_pattern RHS with an
     * explicit max_cost.  The A1 parity strategies (LIKE/ILIKE/
     * regex/iregex/=) carry a plain text RHS and always run at k=0
     * (exact); they are lowered into the same regex/trigram engine,
     * and the executor rechecks with the built-in operator so the
     * index is a lossy candidate filter only.
     */
    if (sk->sk_strategy == PG_TRE_STRATEGY_APPROX_MATCH ||
        sk->sk_strategy == PG_TRE_STRATEGY_DISTANCE)
    {
        pat = (struct TrePatternData *) DatumGetPointer(sk->sk_argument);
        pattern_str = tre_pattern_get_text(pat, &pattern_len);
        max_cost = tre_pattern_get_max_cost(pat);
    }
    else
    {
        /* text RHS: detoast, translate to regex by strategy, k=0. */
        text   *rhs = DatumGetTextPP(sk->sk_argument);
        char   *raw = VARDATA_ANY(rhs);
        int     rawlen = VARSIZE_ANY_EXHDR(rhs);

        max_cost = 0;
        switch (sk->sk_strategy)
        {
            case PG_TRE_STRATEGY_LIKE:
            case PG_TRE_STRATEGY_ILIKE:
                pattern_str = pg_tre_like_to_regex(raw, rawlen, '\\');
                pattern_len = (int) strlen(pattern_str);
                break;
            case PG_TRE_STRATEGY_REGEX:
            case PG_TRE_STRATEGY_IREGEX:
                /* already a regex; copy into scan ctx (NUL-safe len). */
                pattern_str = (char *) palloc(rawlen + 1);
                memcpy(pattern_str, raw, rawlen);
                pattern_str[rawlen] = '\0';
                pattern_len = rawlen;
                break;
            case PG_TRE_STRATEGY_EQUAL:
                pattern_str = pg_tre_literal_to_regex(raw, rawlen);
                pattern_len = (int) strlen(pattern_str);
                break;
            default:
                pattern_str = NULL;
                pattern_len = 0;
        }
    }

    /* Phase 5: k > 0 is now supported via tiling + three-tier filtering.
     * Extraction may still return always_true if the pattern defeats tiling
     * (too short, no literal runs, etc.); amgetbitmap handles that case. */

    /*
     * Parse regex into AST.  This parser exists only to find trigrams; the
     * recheck's engine (core regex for ~, TRE for %~~) is the authority on
     * the pattern.  So when this parser does not understand a pattern it
     * must not be the one to reject it: scan lossily and let the recheck
     * match it, or raise that engine's own error.  Raising here made the
     * same query fail or succeed depending on the plan, often with an
     * empty message ("pg_tre: invalid regex pattern:").
     */
    if (!tre_parse_regex(&st->parse_ctx, pattern_str, pattern_len))
    {
        ereport(DEBUG1,
                (errmsg("pg_tre: no trigrams for pattern, scanning lossily: %s",
                        st->parse_ctx.errmsg[0] ? st->parse_ctx.errmsg
                                                : "unsupported syntax")));
        memset(&st->q, 0, sizeof(st->q));
        st->q.always_true = true;
        st->q.global_max_cost = max_cost;
        st->q.mode = TRIGRAM_QUERY_CNF;
    }
    /* Extract trigram query (now handles k > 0 via tiling). */
    else if (!regex_extract_query(&st->parse_ctx, max_cost, &st->q))
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_tre: trigram extraction failed")));

    /*
     * Case-insensitive operators (ILIKE / ~*) cannot be safely
     * trigram-accelerated: the index stores case-sensitive trigrams
     * of the original text, so a differently-cased query would miss
     * real matches (e.g. ILIKE '%NEEDLE%' against indexed 'needle').
     * Force the always-true path so amgetbitmap emits a fully-lossy
     * bitmap and the executor's recheck (texticlike / texticregexeq)
     * filters every row -- correct, if no faster than a seq scan.
     * A case-folded index is future work (would let these accelerate).
     */
    if (sk->sk_strategy == PG_TRE_STRATEGY_ILIKE ||
        sk->sk_strategy == PG_TRE_STRATEGY_IREGEX ||
        st->parse_ctx.force_always_true)
        st->q.always_true = true;

    st->query_valid = true;
    MemoryContextSwitchTo(old);
}

/*
 * Pending-list overlay: for each trigram that appears in the query,
 * collect the set of TIDs referenced in the pending list.  This map
 * is built once per scan, then OR-ed into each disjunct's posting
 * during resolve_conjunct below.
 */
/*
 * Pending-list overlay: for each trigram in the query, collect the set
 * of TIDs found in the pending list.  We collect into a palloc'd uint64
 * array (resilient under repeated grow/shrink) and lazily convert to a
 * sparsemap on first lookup.  An earlier implementation used
 * sm_set_data_size to dynamically grow a calloc-backed sparsemap
 * during collection, which under high-volume pending-list scans hit a
 * heap-corruption path inside the realloc.  See tap/concurrency.pl
 * regression for the gate.
 */
typedef struct PendingOverlayEntry
{
    uint64       trigram_hash;
    uint64      *tids_arr;     /* palloc'd, sorted by insertion order */
    int          tids_n;
    int          tids_cap;
    sm_t *tids;         /* lazily built on first overlay_lookup */
} PendingOverlayEntry;

typedef struct PendingOverlay
{
    PendingOverlayEntry *entries;
    int                  n;
    int                  alloced;
    MemoryContext        mcxt;
    PgTreTidPacking      packing;   /* the index's; TIDs are packed so */
    /* Fast look-up bloom: which trigram_hashes appeared in the query? */
    const TrigramQuery  *q;
} PendingOverlay;

static bool
query_wants_trigram(const TrigramQuery *q, uint64 h)
{
    int i, j;
    for (i = 0; i < q->n; i++)
    {
        const TrigramConjunct *c = &q->conjuncts[i];
        for (j = 0; j < c->n; j++)
            if (c->alts[j].trigram_hash == h)
                return true;
    }
    return false;
}

static PendingOverlayEntry *
overlay_find_or_create(PendingOverlay *ov, uint64 h)
{
    int i;
    MemoryContext old;
    PendingOverlayEntry *e;

    for (i = 0; i < ov->n; i++)
        if (ov->entries[i].trigram_hash == h)
            return &ov->entries[i];

    old = MemoryContextSwitchTo(ov->mcxt);
    if (ov->n >= ov->alloced)
    {
        ov->alloced = (ov->alloced == 0) ? 16 : ov->alloced * 2;
        ov->entries = ov->entries
            ? repalloc(ov->entries, ov->alloced * sizeof(*ov->entries))
            : palloc(ov->alloced * sizeof(*ov->entries));
    }

    e = &ov->entries[ov->n++];
    e->trigram_hash = h;
    e->tids_arr     = palloc(sizeof(uint64) * 64);
    e->tids_n       = 0;
    e->tids_cap     = 64;
    e->tids         = NULL;
    MemoryContextSwitchTo(old);
    return e;
}

static void
overlay_collect_cb(uint64 hash, ItemPointer tid, uint32 position, void *ctx)
{
    PendingOverlay *ov = ctx;
    PendingOverlayEntry *e;
    uint64 packed;

    (void) position;

    if (!query_wants_trigram(ov->q, hash))
        return;

    e = overlay_find_or_create(ov, hash);
    packed = pg_tre_pack_tid(ov->packing, tid);

    if (e->tids_n >= e->tids_cap)
    {
        MemoryContext old = MemoryContextSwitchTo(ov->mcxt);
        e->tids_cap *= 2;
        e->tids_arr = repalloc(e->tids_arr,
                               sizeof(uint64) * e->tids_cap);
        MemoryContextSwitchTo(old);
    }
    e->tids_arr[e->tids_n++] = packed;
}

static void
overlay_build(PendingOverlay *ov, Relation index, const TrigramQuery *q,
              MemoryContext mcxt)
{
    memset(ov, 0, sizeof(*ov));
    ov->mcxt = mcxt;
    ov->packing = pg_tre_tid_packing(index);
    ov->q    = q;
    pg_tre_pending_scan(index, overlay_collect_cb, ov);
}

static int
overlay_uint64_cmp(const void *a, const void *b)
{
    uint64 x = *(const uint64 *) a;
    uint64 y = *(const uint64 *) b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static sm_t *
overlay_lookup(const PendingOverlay *ov, uint64 h)
{
    int i, k;
    PendingOverlayEntry *e;
    sm_t *sm;

    for (i = 0; i < ov->n; i++)
    {
        if (ov->entries[i].trigram_hash != h)
            continue;

        e = (PendingOverlayEntry *) &ov->entries[i];
        if (e->tids != NULL)
            return e->tids;

        if (e->tids_n == 0)
            return NULL;

        /* Lazy materialise: sort + dedupe + build a sparsemap of the
         * exact size needed.  Avoids the dynamic-grow path in
         * sm_set_data_size that triggered heap corruption
         * under heavy concurrent insert load (caught by
         * tap/concurrency.pl). */
        qsort(e->tids_arr, e->tids_n, sizeof(uint64), overlay_uint64_cmp);

        sm = sm_create(16384);  /* Start with larger capacity to reduce grows */

        for (k = 0; k < e->tids_n; k++)
        {
            uint64 packed = e->tids_arr[k];
            uint64 rc;

            if (k > 0 && packed == e->tids_arr[k - 1])
                continue;  /* dedupe */

            /*
             * sm_add_grow geometrically doubles the buffer when sm_add
             * would have returned SM_IDX_MAX, so the only failure mode
             * left here is allocation failure.
             */
            rc = sm_add_grow(&sm, packed);
            if (rc == SM_IDX_MAX)
                elog(ERROR, "pg_tre: could not add a pending TID to a sparsemap");
        }
        e->tids = sm;
        return sm;
    }
    return NULL;
}

static void
overlay_free(PendingOverlay *ov)
{
    int i;
    for (i = 0; i < ov->n; i++)
    {
        if (ov->entries[i].tids)
            sm_free(ov->entries[i].tids);
        ov->entries[i].tids = NULL;
        /* tids_arr is palloc'd in ov->mcxt and freed when context resets. */
    }
    ov->n = 0;      /* idempotent: a second call frees nothing */
}

/*
 * Phase B1.5: per-scan crack cache (lazy per-trigram materialization).
 *
 * A multi-run scan resolves each query trigram by iterating every run
 * and unioning the per-run postings.  When the same trigram_hash recurs
 * across conjuncts/disjuncts of a query, the un-cracked path repeats
 * that whole O(runs) iteration on every touch.  The crack cache
 * materializes a trigram's union-across-runs sparsemap ON FIRST TOUCH
 * and reuses it for every later touch in the same scan (and for the
 * co-occurring trigrams of the rows touched, since they share the
 * cache) -- this is the "cracking payoff" realized as a pure in-memory,
 * read-only optimization.
 *
 * Safety: the cache writes nothing to disk, takes no locks, and is torn
 * down with the scan.  Results are byte-identical to the un-cracked
 * path (it caches the exact same union), so the executor recheck
 * contract is untouched.  It is therefore correct on a hot standby /
 * read-only transaction with no guard.  It is gated behind the
 * default-off pg_tre.crack_on_read GUC only because the durable
 * write-back (which WOULD need standby/crash guards) is deferred; see
 * doc/specs/phaseB1-run-catalog.md B1.5.
 *
 * The cached sparsemaps are malloc'd (sm_t lives in malloc, like every
 * other sm in this file); the cache owns them and frees them in
 * crack_cache_destroy.  The struct itself is palloc'd in scan_cxt.
 * Lookups return a COPY so the caller's union/free bookkeeping is
 * unchanged.  ponytail: linear-probe open addressing -- a scan touches
 * O(query trigrams) distinct hashes (tens), not millions; a tree/hash
 * map would be more code for no measurable win at this size.
 */
typedef struct CrackCacheEntry
{
    uint64  hash;
    bool    used;       /* slot occupied */
    bool    present;    /* trigram resolved to a non-NULL union */
    sm_t   *runs_sm;    /* malloc'd union across runs, or NULL */
} CrackCacheEntry;

typedef struct CrackCache
{
    int               cap;       /* power of two; 0 means disabled */
    int               n;         /* occupied slots */
    CrackCacheEntry  *slots;     /* palloc0'd in mcxt, cap entries */
} CrackCache;

static void
crack_cache_init(CrackCache *cc, const TrigramQuery *q, MemoryContext mcxt)
{
    int total = 0;
    int cap = 8;
    int i;

    cc->cap = 0;
    cc->n = 0;
    cc->slots = NULL;

    if (!pg_tre_crack_on_read || q == NULL || q->n <= 0)
        return;

    for (i = 0; i < q->n; i++)
        total += q->conjuncts[i].n;
    if (total <= 0)
        return;

    /* Size to >= 2x the max distinct hashes so the table stays sparse. */
    while (cap < total * 2)
        cap <<= 1;

    cc->slots = (CrackCacheEntry *)
        MemoryContextAllocZero(mcxt, sizeof(CrackCacheEntry) * cap);
    cc->cap = cap;
}

static void
crack_cache_destroy(CrackCache *cc)
{
    int i;

    if (cc->slots == NULL)
        return;
    for (i = 0; i < cc->cap; i++)
        if (cc->slots[i].used && cc->slots[i].runs_sm != NULL)
            sm_free(cc->slots[i].runs_sm);
    /* slots themselves are palloc'd in the scan context. */
    cc->slots = NULL;
    cc->cap = 0;
    cc->n = 0;
}

/* Find the slot for hash (occupied or the empty slot to fill). */
static inline CrackCacheEntry *
crack_cache_slot(CrackCache *cc, uint64 hash)
{
    uint32 mask = (uint32) (cc->cap - 1);
    uint32 i = (uint32) hash & mask;

    for (;;)
    {
        CrackCacheEntry *e = &cc->slots[i];
        if (!e->used || e->hash == hash)
            return e;
        i = (i + 1) & mask;
    }
}

/*
 * AND of two maps, freeing both.  NULL is the empty map, here and in every
 * function below: sparsemap's allocator raises on failure.
 */
static sm_t *
intersect_free(sm_t *a, sm_t *b)
{
    sm_t   *m = sm_intersection(a, b);

    sm_free(a);
    sm_free(b);
    return m;
}

/* OR of two maps, either of which may be NULL (empty), freeing both. */
static sm_t *
union_free(sm_t *a, sm_t *b)
{
    sm_t   *u;

    if (a == NULL || b == NULL)
        return a != NULL ? a : b;
    u = sm_union(a, b);
    sm_free(a);
    sm_free(b);
    return u;
}

/*
 * Resolve one trigram's union across ALL live runs.
 *
 * Returns a fresh sparsemap the caller owns (or NULL if no
 * run holds the trigram).  When the crack cache is enabled it
 * materializes the union once per trigram per scan and returns a copy
 * on subsequent touches; otherwise it does the run iteration every
 * time (the pre-B1.5 behavior).
 */
static sm_t *
resolve_trigram_runs(Relation index, uint64 h, CrackCache *cc)
{
    CrackCacheEntry *slot = NULL;
    PgTreRunIter    *it;
    PgTreRun         run;
    sm_t            *sm = NULL;

    if (cc != NULL && cc->slots != NULL)
    {
        slot = crack_cache_slot(cc, h);
        if (slot->used)
        {
            /* Cache hit. */
            if (!slot->present || slot->runs_sm == NULL)
                return NULL;            /* known: no run holds this trigram */
            return sm_copy(slot->runs_sm);
        }
    }

    it = pg_tre_run_catalog_open(index);
    while (pg_tre_run_catalog_next(it, &run))
    {
        PgTreUpperRef ref;
        sm_t         *run_sm;

        /* Run-skip range filter (the Surf analogue). */
        if (h < run.min_trigram_hash || h > run.max_trigram_hash)
            continue;

        if (!pg_tre_upper_lookup_root(index, run.root_upper, h, &ref))
            continue;

        run_sm = pg_tre_posting_materialize(index, ref.root,
                                            ref.inline_data,
                                            ref.inline_bytes);
        pg_tre_upper_release(&ref);
        sm = union_free(sm, run_sm);
    }
    pg_tre_run_catalog_close(it);

    /* Cache a copy; the caller owns, and frees, the original. */
    if (slot != NULL)
    {
        slot->used = true;
        slot->hash = h;
        slot->present = (sm != NULL);
        slot->runs_sm = (sm != NULL) ? sm_copy(sm) : NULL;
        cc->n++;
    }
    return sm;
}

/*
 * Build the candidate TID sparsemap for one conjunct: OR of its
 * disjuncts, including the pending-list overlay for each trigram.
 */
static sm_t *
resolve_conjunct_with_overlay(Relation index, const TrigramConjunct *conj,
                              const PendingOverlay *ov, CrackCache *cc)
{
    sm_t *accum = NULL;
    int i;

    for (i = 0; i < conj->n; i++)
    {
        uint64 h = conj->alts[i].trigram_hash;
        sm_t  *sm;
        sm_t  *pend;

        /*
         * Phase B1.2: resolve the trigram across ALL runs and union
         * the per-run postings (newest-run-wins is moot for B1.2
         * inserts-only: a TID present in any run is a candidate; the
         * executor rechecks).  For the common single-run index the
         * iterator yields exactly one run rooted at the index roots,
         * so this is identical to the pre-B1.2 single lookup.
         *
         * Phase B1.5: resolve_trigram_runs memoizes this union per
         * trigram per scan (crack cache) when pg_tre.crack_on_read is
         * on; with the GUC off it iterates the runs every time, exactly
         * as before.
         */
        sm = resolve_trigram_runs(index, h, cc);

        pend = overlay_lookup(ov, h);   /* stays owned by the overlay */
        if (pend != NULL)
            sm = union_free(sm, sm_copy(pend));

        accum = union_free(accum, sm);
    }

    return accum;
}

/*
 * Compute the candidate-TID sparsemap for the current scan.
 *
 * Caller must have st->scan_cxt as the current memory context, which owns
 * the result and everything built on the way, so an error or a cancel leaks
 * nothing.  Returns NULL when the result is empty OR when the query is
 * always_true (in the latter case *out_always_true is set).
 */
static sm_t *
tre_compute_candidate_sm(IndexScanDesc scan, TreScanState *st,
                         bool *out_always_true)
{
    Relation        index = scan->indexRelation;
    sm_t           *result = NULL;
    PendingOverlay  ov;
    CrackCache      crack;
    int             i;

    *out_always_true = false;

    if (st->q.always_true)
    {
        *out_always_true = true;
        return NULL;
    }

    /*
     * Build the pending-list overlay once.  If the index has no pending
     * entries, this is a single metapage read and returns immediately.
     */
    overlay_build(&ov, index, &st->q, st->scan_cxt);

    /*
     * Phase B1.5: per-scan crack cache.  No-op (cap 0) unless
     * pg_tre.crack_on_read is on.  Memoizes each trigram's
     * union-across-runs so a trigram touched K times in this scan
     * iterates the runs once, not K times.
     */
    crack_cache_init(&crack, &st->q, st->scan_cxt);

    for (i = 0; i < st->q.n; i++)
    {
        const TrigramConjunct *conj = &st->q.conjuncts[i];
        sm_t   *sm = NULL;

        CHECK_FOR_INTERRUPTS();

        if (st->q.mode == TRIGRAM_QUERY_PIECES)
        {
            /*
             * Exact pieces: a candidate holds every trigram of at least one
             * piece.  OR across pieces of the AND within each.
             */
            for (int j = 0; j < conj->n; j++)
            {
                TrigramConjunct one = {.n = 1, .alts = &conj->alts[j]};
                sm_t   *alt = resolve_conjunct_with_overlay(index, &one, &ov,
                                                            &crack);

                sm = (j == 0) ? alt : intersect_free(sm, alt);
                if (sm == NULL)
                    break;
            }
            result = union_free(result, sm);
            continue;
        }

        sm = resolve_conjunct_with_overlay(index, conj, &ov, &crack);

        if (st->q.mode == TRIGRAM_QUERY_DNF)
            result = union_free(result, sm);
        else
        {
            /* CNF: AND across conjuncts. */
            result = (i == 0) ? sm : intersect_free(result, sm);
            if (result == NULL)
                break;
        }
    }

    overlay_free(&ov);
    crack_cache_destroy(&crack);
    return result;
}

/*
 * v10 SuRF prefilter.  Returns true if the query carries a hard anchored
 * trigram-key range (q.has_surf_range) AND the index has a SuRF filter that
 * reports NO stored trigram key overlaps that range -- in which case no row
 * can match and the scan can return an empty result immediately.
 *
 * Returns false (do the normal scan) whenever there is no range, no SuRF
 * (old-format index, or built before v10), or the SuRF reports a possible
 * overlap.  Because range_overlaps has no false negatives, a false-return
 * never hides a real match; and because the range is only set for k=0
 * anchored >=3-codepoint prefixes, a true-return is always sound.
 *
 * MUST also refuse to reject whenever q.always_true is set.  always_true
 * means "the index has no usable filter information for this pattern; emit
 * a fully-lossy bitmap and let the executor's recheck decide".  It is set
 * for case-insensitive operators (ILIKE / ~*) -- whose matching is case
 * folded while the index stores trigrams case-sensitively -- and by
 * extraction when a pattern defeats tiling.  The anchored-prefix range is
 * derived from the pattern's literal codepoints with NO case folding, so
 * for `name ~* '^GIT'` it carries the key for "GIT" while the index
 * legitimately stores only "git".  Rejecting on that basis returned ZERO
 * rows for a pattern with real matches, silently and with no error.
 * Reported against 3.2.2; the defect dates to the v10 SuRF tier in 3.2.0.
 */
static bool
pg_tre_surf_prefilter_rejects(IndexScanDesc scan, TreScanState *st)
{
    PgTreMetaPageData meta;
    PgTreSurf  *surf;
    bool        rejects;

    if (!st->q.has_surf_range)
        return false;

    /*
     * Never prefilter a query whose extraction is not authoritative:
     * always_true and has_surf_range can both be set, and always_true wins.
     */
    if (st->q.always_true)
        return false;

    pg_tre_meta_read(scan->indexRelation, &meta);
    if (meta.root_surf == InvalidBlockNumber)
        return false;			/* no filter (pre-v10 or empty) */

    /*
     * The SuRF holds the trigram keys CREATE INDEX saw.  Rows inserted
     * since put new trigrams in the pending list, and merges move them into
     * the trees, but nothing adds them to the SuRF.  Until 4.5.0 this
     * rejected scans whose anchored prefix first appeared after CREATE
     * INDEX: `col ~ '^writ'` returned no rows from the index while a
     * sequential scan found them (since 3.2.0).  Trust the SuRF only when
     * no merge has added a trigram since the build (surf_complete; zero on
     * indexes built before 4.5.0) and the pending list is empty.
     */
    if (!meta.surf_complete || meta.pending_head != InvalidBlockNumber)
        return false;

    surf = pg_tre_surf_read(scan->indexRelation, meta.root_surf);
    if (surf == NULL)
        return false;

    rejects = !pg_tre_surf_range_overlaps(surf, st->q.surf_lo, st->q.surf_hi);
    pg_tre_surf_free(surf);

    /*
     * Guard the invariant that makes a rejection sound.  A rejection is only
     * valid if the key range genuinely characterises what the index stores,
     * and the only thing establishing that is the always_true check above.
     * Assert it so a future change letting an unfoldable pattern through
     * fails loudly in an assert-enabled build (CI, the sanitizer job) rather
     * than silently returning an empty result set in production -- the
     * failure mode that cost this caller three rounds.
     *
     * Deliberately NOT ereport(ERROR): a genuinely-absent prefix must still
     * return zero rows, so erroring here would break correct queries.  The
     * honest split is that "empty" is right when the range is trustworthy;
     * the bug was ever trusting it for a case-folded comparison.
     */
    Assert(!st->q.always_true);

    if (rejects)
        ereport(DEBUG1,
                (errmsg("pg_tre: SuRF prefilter rejected scan "
                        "(no trigram key in [%llu, %llu])",
                        (unsigned long long) st->q.surf_lo,
                        (unsigned long long) st->q.surf_hi)));
    return rejects;
}

/*
 * Count one index search, as every core AM does when it descends the index
 * (pg_stat_user_indexes.idx_scan, and EXPLAIN ANALYZE's "Index Searches",
 * PG 18+).  pg_tre never did, so EXPLAIN reported "Index Searches: 0" for
 * scans that had read the index.
 */
static void
count_index_search(IndexScanDesc scan)
{
    pgstat_count_index_scan(scan->indexRelation);
#if PG_VERSION_NUM >= 180000
    if (scan->instrument)
        scan->instrument->nsearches++;
#endif
}

int64
pg_tre_amgetbitmap(IndexScanDesc scan, TIDBitmap *tbm)
{
    TreScanState *st = (TreScanState *) scan->opaque;
    const PgTreTidPacking pk = pg_tre_tid_packing(scan->indexRelation);
    MemoryContext old;
    sm_t  *result;
    bool          always_true = false;
    int64         ntids = 0;

    if (!st->query_valid)
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_tre: amgetbitmap called without amrescan")));

    count_index_search(scan);

    if (st->null_key)
        return 0;

    /*
     * SuRF prefilter: an anchored-prefix pattern whose leading trigram key
     * is absent from the whole index can be rejected without touching the
     * posting tier or the heap.
     */
    if (pg_tre_surf_prefilter_rejects(scan, st))
        return 0;

    /*
     * If extraction gave up (always_true), the index has no useful
     * filter information for this pattern.  Emit a fully-lossy
     * TIDBitmap covering every block of the heap; the executor's
     * recheck (tre_match_scalar -> pg_tre_amatch) will discard
     * non-matches.  Performance degrades to a sequential scan but
     * correctness is preserved.
     */
    if (st->q.always_true)
    {
        Relation   heap = scan->heapRelation;
        BlockNumber  nblocks;
        BlockNumber  blk;
        int64        emitted = 0;

        if (heap == NULL)
            heap = table_open(scan->indexRelation->rd_index->indrelid,
                              AccessShareLock);

        nblocks = RelationGetNumberOfBlocks(heap);
        for (blk = 0; blk < nblocks; blk++)
        {
            if ((blk & 0x3FFF) == 0)
                CHECK_FOR_INTERRUPTS();
            tbm_add_page(tbm, blk);
            emitted++;
        }

        if (heap != scan->heapRelation)
            table_close(heap, AccessShareLock);

        ereport(DEBUG1,
                (errmsg("pg_tre: extraction always_true; emitted lossy "
                        "bitmap covering %ld blocks (recheck will filter)",
                        (long) emitted)));
        return emitted;
    }

    old = MemoryContextSwitchTo(st->scan_cxt);
    result = tre_compute_candidate_sm(scan, st, &always_true);

    if (result != NULL)
    {
        uint64 card = sm_cardinality(result);

        if (card > 0)
        {
            /*
             * Emit all candidate TIDs in a single tbm_add_tuples() call
             * rather than one per TID.  The 'recheck' flag is true
             * because the index's trigram filters and the range-bloom
             * pre-filter are approximate: the executor must recheck the WHERE
             * clause per row.  (This is recheck, NOT lossy block-level
             * matching - the bitmap stays exact at the TID level until
             * it overflows work_mem.)
             */
            ItemPointer tids = (ItemPointer)
                palloc(sizeof(ItemPointerData) * card);
            uint64 i = SM_IDX_MAX;
            int n = 0;
            sm_cursor_t scur = SM_CURSOR_INIT;

            while ((i = sm_next_member(result, i, &scur)) != SM_IDX_MAX)
            {
                if ((n & 0x3FFF) == 0)
                    CHECK_FOR_INTERRUPTS();
                pg_tre_unpack_tid(pk, i, &tids[n++]);
            }

            tbm_add_tuples(tbm, tids, n, true /* recheck */);
            ntids += n;
            pfree(tids);
        }

        sm_free(result);
    }

    MemoryContextSwitchTo(old);
    return ntids;
}

void
pg_tre_amendscan(IndexScanDesc scan)
{
    TreScanState *st = (TreScanState *) scan->opaque;
    if (st == NULL)
        return;
    MemoryContextDelete(st->scan_cxt);
    pfree(st);
    scan->opaque = NULL;
}

/* ------------------------------------------------------------------
 * KNN / ORDER BY <@>: amgettuple implementation.
 *
 * The planner picks this path when the index is asked to return rows
 * sorted by an ordering operator whose strategy is registered in the
 * opclass (here, strategy 2 = `<@>` -> tre_distance).  See amapi.c
 * (amcanorderbyop = true) and the ORDER BY clause in the
 * tre_text_ops opclass for the catalog wiring.
 *
 * Algorithm:
 *   1. On first call after amrescan, build the candidate sparsemap
 *      (same logic as amgetbitmap).
 *   2. For each candidate TID, fetch the visible row of its HOT chain,
 *      compute the indexed value and its exact edit distance to each
 *      ORDER BY pattern.  Skip TIDs with no visible row (the executor
 *      would skip them too).  Keep a row that a pattern does not match:
 *      its distance is NULL, which sorts last.
 *   3. Sort by (distance ASC, packed_tid ASC).  Tie-breaking on the
 *      TID gives a stable, repeatable ordering for tests.
 *   4. Stream entries one at a time on subsequent calls.
 *
 * Recheck flags:
 *   xs_recheck = true        -- the index uses approximate filtering
 *                              (trigram + range bloom), so the
 *                              executor must recompute body %~~ pat.
 *   xs_recheckorderby = false -- the distance we returned is exact;
 *                              no Sort is needed above us.
 *
 * Why no streaming online min-heap?  See the design comment on
 * TreScanState.  Without an index-side distance lower bound, every
 * candidate must be examined before the first emit can be safely
 * proven minimum.  Pre-sorting is functionally identical and simpler.
 * The win over the existing executor sort is structural, not
 * algorithmic: pg_tre owns the distance computation, eliminates the
 * Sort node, and lets the LIMIT node terminate the scan after N
 * results without paying the full sort.
 * ------------------------------------------------------------------ */

/* qsort_arg comparator; arg points to the number of ORDER BY keys. */
static int
knn_entry_cmp(const void *a, const void *b, void *arg)
{
    const OrderEntry *ea = a;
    const OrderEntry *eb = b;
    int         nkeys = *(const int *) arg;

    for (int i = 0; i < nkeys; i++)
        if (ea->dist[i] != eb->dist[i])
            return (ea->dist[i] < eb->dist[i]) ? -1 : 1;
    if (ea->packed_tid < eb->packed_tid) return -1;
    if (ea->packed_tid > eb->packed_tid) return 1;
    return 0;
}

/* One ORDER BY key: its pattern, compiled and pinned, and its costs. */
typedef struct KnnKey
{
    void   *compiled;       /* NULL for a NULL key: every distance is NULL */
    int32   max_cost;
    int32   cost_ins;
    int32   cost_del;
    int32   cost_subst;
} KnnKey;

/* What knn_build needs to compute the distances of one row. */
typedef struct KnnState
{
    int         nkeys;      /* 0 when the scan has no ORDER BY */
    KnnKey     *keys;
    Oid         collation;
    IndexInfo  *index_info;
    EState     *estate;
    TupleTableSlot *slot;   /* the row, stored by the caller */
    ExprState  *predicate;  /* of a partial index, or NULL */
} KnnState;

/*
 * Pin each ORDER BY pattern.  The handles are held across a loop that can
 * run arbitrary expressions and compile other patterns, which would evict,
 * and free, an unpinned one.
 */
static void
knn_open_keys(IndexScanDesc scan, KnnState *ks)
{
    for (int i = 0; i < ks->nkeys; i++)
    {
        KnnKey     *key = &ks->keys[i];
        struct TrePatternData *pat;
        char       *text;
        int         len;

        if (scan->orderByData[i].sk_flags & SK_ISNULL)
            continue;
        pat = (struct TrePatternData *)
            PG_DETOAST_DATUM(scan->orderByData[i].sk_argument);
        text = tre_pattern_get_text(pat, &len);
        key->max_cost = tre_pattern_get_max_cost(pat);
        tre_pattern_get_costs(pat, &key->cost_ins, &key->cost_del,
                              &key->cost_subst);
        /*
         * Match under the index column's collation, which is what the
         * planner matched against the operator's input collation, so the
         * distances here and the executor's %~~ recheck agree.
         */
        key->compiled = tre_cache_lookup_pinned(text, len, ks->collation);
    }
}

/* Fill dist[] with the distance of ks->slot's row to each ORDER BY pattern. */
static void
knn_distances(KnnState *ks, int32 *dist)
{
    Datum       values[INDEX_MAX_KEYS];
    bool        isnull[INDEX_MAX_KEYS];
    MemoryContext old;
    text       *body = NULL;

    ResetPerTupleExprContext(ks->estate);
    old = MemoryContextSwitchTo(GetPerTupleMemoryContext(ks->estate));

    /* FormIndexDatum, because the index can be on an expression. */
    GetPerTupleExprContext(ks->estate)->ecxt_scantuple = ks->slot;
    FormIndexDatum(ks->index_info, ks->slot, ks->estate, values, isnull);
    if (!isnull[0])
        body = DatumGetTextPP(values[0]);

    for (int i = 0; i < ks->nkeys; i++)
    {
        KnnKey     *key = &ks->keys[i];
        TreMatchResult r;

        dist[i] = KNN_NO_MATCH;
        if (body == NULL || key->compiled == NULL)
            continue;
        pg_tre_set_collation(ks->collation);
        r = tre_do_match(key->compiled,
                         VARDATA_ANY(body), VARSIZE_ANY_EXHDR(body),
                         key->max_cost, key->cost_ins, key->cost_del,
                         key->cost_subst,
                         INT_MAX, INT_MAX, INT_MAX, INT_MAX, false);
        pg_tre_check_match_timeout(&r);
        if (r.matched)
            dist[i] = r.cost;
    }
    MemoryContextSwitchTo(old);
}

/* Append an entry for tid and return it, for the caller to set dist[]. */
static OrderEntry *
knn_add_entry(TreScanState *st, int *cap, uint64 packed_tid)
{
    OrderEntry *e;

    if (st->knn_n >= *cap)
    {
        *cap *= 2;
        st->knn_entries = repalloc_huge(st->knn_entries,
                                        st->knn_entry_size * *cap);
    }
    e = (OrderEntry *) (st->knn_entries + st->knn_entry_size * st->knn_n);
    e->packed_tid = packed_tid;
    st->knn_n++;
    return e;
}

/*
 * The index has no filter for this pattern: consider every heap row.  This
 * degrades to a sequential scan but preserves correctness; the cost
 * estimator should already have steered the planner away when it can.
 */
static void
knn_scan_heap(IndexScanDesc scan, TreScanState *st, KnnState *ks,
              Relation heap, int *cap)
{
    const PgTreTidPacking pk = pg_tre_tid_packing(scan->indexRelation);
    TableScanDesc heapscan;
    HeapTuple     htup;
    /*
     * HOT-chain root map for the page currently being scanned.
     *
     * An index scan must hand the executor the TID of a HOT chain's
     * ROOT, never a heap-only successor.  index_fetch_heap ->
     * heap_hot_search_buffer walks forward from the TID it is given
     * and bails immediately if that TID is itself a HEAP_ONLY tuple
     * (at_chain_start && HeapTupleIsHeapOnly), so returning a
     * successor's own t_self silently yields nothing.
     *
     * heap_getnext hands back the CURRENT version, which after any
     * HOT update IS a heap-only successor -- so this loop was
     * emitting unreachable TIDs and the executor dropped every one.
     * Effect scaled with churn: one no-VACUUM `UPDATE t SET c = c`
     * pass lost a row, three lost 16 of 1473, and a production heap
     * with 27.2M lifetime updates lost 169 of 185.  amgetbitmap was
     * unaffected because it reports whole blocks and lets the
     * executor recheck, so the index's tuple-level TIDs never matter.
     *
     * Same fix heapam_index_build_range_scan uses: build a
     * per-page root map with heap_get_root_tuples() and translate.
     */
    OffsetNumber *root_offsets = palloc(MaxHeapTuplesPerPage *
                                        sizeof(OffsetNumber));
    BlockNumber   root_blkno = InvalidBlockNumber;

    heapscan = table_beginscan_strat(heap, scan->xs_snapshot, 0, NULL,
                                     true /* allow_strat */, true /* allow_sync */);
    while ((htup = heap_getnext(heapscan, ForwardScanDirection)) != NULL)
    {
        HeapScanDesc    hscan = (HeapScanDesc) heapscan;
        ItemPointerData tid = htup->t_self;
        OrderEntry     *e;

        CHECK_FOR_INTERRUPTS();

        /*
         * The index expression need not be computable for a row that a
         * partial index leaves out.
         */
        if (ks->nkeys > 0)
        {
            ExecStoreBufferHeapTuple(htup, ks->slot, hscan->rs_cbuf);
            ResetPerTupleExprContext(ks->estate);
            GetPerTupleExprContext(ks->estate)->ecxt_scantuple = ks->slot;
            if (!ExecQual(ks->predicate, GetPerTupleExprContext(ks->estate)))
                continue;
        }

        /*
         * Translate a heap-only tuple to its HOT chain root, which is
         * the only TID an index scan may hand the executor.  The root
         * map is (re)built per page; it is also rebuilt when a
         * heap-only tuple maps to InvalidOffsetNumber, which can
         * happen because we hold only AccessShareLock and a
         * concurrent HOT update may have extended a chain since the
         * map was taken (heapam_index_build_range_scan documents the
         * same case under ShareUpdateExclusiveLock).
         */
        if (HeapTupleIsHeapOnly(htup))
        {
            BlockNumber  blk = ItemPointerGetBlockNumber(&tid);
            OffsetNumber off = ItemPointerGetOffsetNumber(&tid);

            if (root_blkno != blk ||
                root_offsets[off - 1] == InvalidOffsetNumber)
            {
                LockBuffer(hscan->rs_cbuf, BUFFER_LOCK_SHARE);
                heap_get_root_tuples(BufferGetPage(hscan->rs_cbuf),
                                     root_offsets);
                LockBuffer(hscan->rs_cbuf, BUFFER_LOCK_UNLOCK);
                root_blkno = blk;
            }

            if (root_offsets[off - 1] != InvalidOffsetNumber)
                ItemPointerSetOffsetNumber(&tid, root_offsets[off - 1]);
            /*
             * Still unmapped: the chain root is genuinely
             * unreachable.  Emit the tuple's own TID rather than
             * dropping it -- the executor's recheck decides, and a
             * false positive is recoverable where a lost row is not.
             */
        }

        e = knn_add_entry(st, cap, pg_tre_pack_tid(pk, &tid));
        if (ks->nkeys > 0)
            knn_distances(ks, e->dist);
    }
    if (ks->nkeys > 0)
        ExecClearTuple(ks->slot);
    table_endscan(heapscan);
    pfree(root_offsets);
}

/* Consider the rows in the candidate map. */
static void
knn_scan_candidates(IndexScanDesc scan, TreScanState *st, KnnState *ks,
                    Relation heap, const sm_t *candidates, int *cap)
{
    const PgTreTidPacking pk = pg_tre_tid_packing(scan->indexRelation);
    IndexFetchTableData *fetch = NULL;
    uint64      idx = SM_IDX_MAX;
    sm_cursor_t cur = SM_CURSOR_INIT;

    if (ks->nkeys > 0)
#if PG_VERSION_NUM >= 190000
        fetch = table_index_fetch_begin(heap, 0);
#else
        fetch = table_index_fetch_begin(heap);
#endif

    while ((idx = sm_next_member(candidates, idx, &cur)) != SM_IDX_MAX)
    {
        OrderEntry *e;

        CHECK_FOR_INTERRUPTS();

        if (ks->nkeys > 0)
        {
            ItemPointerData tid;
            bool        call_again = false;

            /*
             * The index stores the root of a HOT chain; this finds the
             * member the snapshot sees.
             */
            pg_tre_unpack_tid(pk, idx, &tid);
            if (!table_index_fetch_tuple(fetch, &tid, scan->xs_snapshot,
                                         ks->slot, &call_again, NULL))
                continue;
            e = knn_add_entry(st, cap, idx);
            knn_distances(ks, e->dist);
        }
        else
            (void) knn_add_entry(st, cap, idx);
    }

    if (fetch != NULL)
        table_index_fetch_end(fetch);
}

/* Collect, and for ORDER BY sort, every row amgettuple will return. */
static void
knn_build(IndexScanDesc scan, TreScanState *st)
{
    MemoryContext old;
    Relation    heap = scan->heapRelation;
    bool        opened_heap = false;
    bool        always_true = false;
    int         cap = 64;
    KnnState   *ks;
    volatile bool armed = false;

    if (!st->query_valid)
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_tre: amgettuple called without amrescan")));

    st->knn_entries = NULL;
    st->knn_n = 0;
    st->knn_pos = 0;
    st->knn_ready = true;

    /*
     * Nothing can match a NULL key, nor (SuRF prefilter, same as
     * amgetbitmap) an anchored prefix whose trigram key is absent from the
     * whole index.
     */
    if (st->null_key || pg_tre_surf_prefilter_rejects(scan, st))
        return;

    if (heap == NULL)
    {
        heap = table_open(scan->indexRelation->rd_index->indrelid,
                          AccessShareLock);
        opened_heap = true;
    }

    old = MemoryContextSwitchTo(st->scan_cxt);
    ks = palloc0(sizeof(KnnState));
    ks->collation = scan->indexRelation->rd_indcollation[0];
    /* No ORDER BY: emit the candidates, for the executor to recheck. */
    if (scan->orderByData != NULL)
        ks->nkeys = scan->numberOfOrderBys;
    if (ks->nkeys > 0)
    {
        ks->keys = palloc0(sizeof(KnnKey) * ks->nkeys);
        ks->index_info = BuildIndexInfo(scan->indexRelation);
        ks->estate = CreateExecutorState();
        ks->slot = table_slot_create(heap, NULL);
        ks->predicate = ExecPrepareQual(ks->index_info->ii_Predicate,
                                        ks->estate);
    }
    st->knn_entry_size = MAXALIGN(offsetof(OrderEntry, dist) +
                                  sizeof(int32) * ks->nkeys);
    st->knn_entries = palloc(st->knn_entry_size * cap);

    /*
     * The match deadline and the pinned patterns outlive an error unless
     * released here; everything else belongs to the scan's memory context
     * or resource owner.
     */
    PG_TRY();
    {
        sm_t   *result;

        knn_open_keys(scan, ks);
        result = tre_compute_candidate_sm(scan, st, &always_true);
        if (ks->nkeys > 0)
        {
            pg_tre_arm_match_deadline(0);   /* one budget for the scan */
            armed = true;
        }
        if (always_true)
            knn_scan_heap(scan, st, ks, heap, &cap);
        else if (result != NULL)
            knn_scan_candidates(scan, st, ks, heap, result, &cap);
        sm_free(result);
    }
    PG_FINALLY();
    {
        if (armed)
            pg_tre_disarm_match_deadline();
        for (int i = 0; i < ks->nkeys; i++)
            if (ks->keys[i].compiled != NULL)
                tre_cache_release(ks->keys[i].compiled);
    }
    PG_END_TRY();

    if (ks->nkeys > 0)
    {
        qsort_arg(st->knn_entries, st->knn_n, st->knn_entry_size,
                  knn_entry_cmp, &ks->nkeys);
        ExecDropSingleTupleTableSlot(ks->slot);
        FreeExecutorState(ks->estate);
    }

    /*
     * EXPLAIN cannot tell the ways this path returns no rows apart: an
     * empty candidate set, or a heap scan that found nothing.
     */
    ereport(DEBUG1,
            (errmsg("pg_tre: amgettuple emitting %d TIDs "
                    "(always_true=%d, orderby=%d)",
                    st->knn_n, always_true ? 1 : 0, ks->nkeys)));

    MemoryContextSwitchTo(old);

    if (opened_heap)
        table_close(heap, AccessShareLock);
}

bool
pg_tre_amgettuple(IndexScanDesc scan, ScanDirection dir)
{
    TreScanState *st = (TreScanState *) scan->opaque;
    OrderEntry *e;

    /*
     * pg_tre supports only forward scans for KNN ordering.  The result
     * is sorted by distance ascending; backward iteration would be
     * order-by-distance-descending which is meaningless for typical
     * KNN queries.  amcanbackward = false in the AM handler keeps the
     * planner from asking for it; if it does, fail loudly.
     */
    if (dir != ForwardScanDirection)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_tre: backward index scan not supported")));

    if (!st->knn_ready)
    {
        count_index_search(scan);
        knn_build(scan, st);
    }

    if (st->knn_pos >= st->knn_n)
        return false;

    e = (OrderEntry *) (st->knn_entries + st->knn_entry_size * st->knn_pos++);
    pg_tre_unpack_tid(pg_tre_tid_packing(scan->indexRelation), e->packed_tid,
                      &scan->xs_heaptid);

    /* The trigram filter is approximate: the executor rechecks WHERE. */
    scan->xs_recheck = true;

    /* The distances are exact, so it need not recompute those. */
    if (scan->xs_orderbyvals != NULL)
    {
        for (int i = 0; i < scan->numberOfOrderBys; i++)
        {
            scan->xs_orderbynulls[i] = (e->dist[i] == KNN_NO_MATCH);
            scan->xs_orderbyvals[i] = Int32GetDatum(e->dist[i]);
        }
    }
    scan->xs_recheckorderby = false;

    return true;
}

/*
 * ammarkpos / amrestrpos - save and restore the current scan position.
 *
 * These are exercised when a plan node above the index scan needs to
 * rewind (e.g. a merge join over the KNN-ordered <@> output).  The KNN
 * path materializes all candidate rows in distance order into
 * st->knn_entries and walks them with the st->knn_pos cursor, so a
 * mark/restore is just a save/restore of that cursor -- O(1), no
 * re-scan.  For the bitmap (%~~) path the executor never calls these
 * (bitmap scans do not support mark/restore), so guarding on knn_ready
 * keeps the operation well-defined either way.
 */
void
pg_tre_ammarkpos(IndexScanDesc scan)
{
    TreScanState *st = (TreScanState *) scan->opaque;

    st->knn_markpos = st->knn_ready ? st->knn_pos : -1;
}

void
pg_tre_amrestrpos(IndexScanDesc scan)
{
    TreScanState *st = (TreScanState *) scan->opaque;

    if (st->knn_markpos >= 0)
        st->knn_pos = st->knn_markpos;
}
