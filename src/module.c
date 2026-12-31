/*
 * src/module.c - pg_tre module initialization.
 *
 * PG_MODULE_MAGIC, _PG_init, GUC registration, rmgr registration, and
 * the legacy tre_amatch* UDFs inherited from the 0.1.0 UDF-only extension.
 * The index AM callbacks live under src/am/.
 */

#include "postgres.h"

#include <limits.h>

#include "fmgr.h"
#include "funcapi.h"
#include <ctype.h>
#include <wctype.h>

#include "catalog/pg_collation.h"
#include "common/unicode_case.h"
#include "common/unicode_category.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/pg_locale.h"
#include "utils/timestamp.h"
#include "utils/tuplestore.h"

#include "pg_tre/pg_tre.h"
#include "pg_tre/amapi.h"
#include "pg_tre/tre_match.h"
#include "pg_tre/pattern_cache.h"
#include "pg_tre/sparsemap.h"
#include "pg_tre/utf8.h"

PG_MODULE_MAGIC;

/* ---- GUCs ---- */

int  pg_tre_default_max_cost       = 3;
int  pg_tre_pending_list_limit_kb  = 0;      /* 0 = no limit: only VACUUM merges */
int  pg_tre_min_trigram_freq       = 1;      /* 0 disables */
int  pg_tre_range_size_blocks      = 128;
int  pg_tre_max_extraction_fanout  = 4096;
int  pg_tre_max_nfa_states         = 10000;
int  pg_tre_compile_timeout_ms     = 1000;
int  pg_tre_match_timeout_ms       = 1000;
bool pg_tre_fastupdate             = true;
bool pg_tre_flush_to_run           = false; /* Phase B1.3: gated (see bench) */
bool pg_tre_crack_on_read          = false; /* Phase B1.5: gated (see bench) */
bool pg_tre_coalesce_enable        = false; /* v2.0 coalescing: gated (see bench) */
bool pg_tre_enable_parallel_build  = false; /* experimental: gated (see GUC) */
bool pg_tre_build_legacy_tids      = false; /* testing: build format <=10 TIDs */
int  pg_tre_build_max_entries_mb   = 0;      /* 0 = unlimited (default since 1.8.0) */
double pg_tre_similarity_threshold = 0.3;    /* pg_trgm-compatible %% threshold */

/* pg_tre.min_trigram_freq > 1 made the index under-return; see below. */
static bool
pgt_check_min_trigram_freq(int *newval, void **extra, GucSource source)
{
    if (*newval > 1)
    {
        GUC_check_errdetail("Building without the postings of rare trigrams made the index return no rows for them.");
        GUC_check_errhint("Leave it at 1, and REINDEX any tre index built with a higher value.");
        return false;
    }
    return true;
}

/* pg_tre.fastupdate: there is no path that bypasses the pending list. */
static bool
pgt_check_fastupdate(bool *newval, void **extra, GucSource source)
{
    if (!*newval)
    {
        GUC_check_errdetail("pg_tre indexes always use the pending list.");
        GUC_check_errhint("Set pg_tre.pending_list_limit to have an INSERT merge the list once it grows past that size.");
        return false;
    }
    return true;
}

void
pg_tre_init_guc(void)
{
    DefineCustomIntVariable("pg_tre.default_max_cost",
        "Default maximum approximate-match edit cost when unspecified.",
        NULL,
        &pg_tre_default_max_cost,
        3, 0, INT_MAX, PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomIntVariable("pg_tre.pending_list_limit",
        "Pending list size past which an INSERT merges it into the index.",
        "0 (the default) leaves merging to VACUUM.  The INSERT that pushes"
        " the list past the limit merges it, as VACUUM would, unless a merge"
        " is already running.  Overridden per index by the pending_list_limit"
        " storage parameter.",
        &pg_tre_pending_list_limit_kb,
        0, 0, MAX_KILOBYTES, PGC_USERSET, GUC_UNIT_KB, NULL, NULL, NULL);

    DefineCustomIntVariable("pg_tre.range_size_blocks",
        "Deprecated (3.2.0): the BRIN-style range-bloom tier was removed; "
        "this GUC is accepted but ignored.",
        NULL,
        &pg_tre_range_size_blocks,
        128, 1, 131072, PGC_SIGHUP, 0, NULL, NULL, NULL);

    DefineCustomIntVariable("pg_tre.max_extraction_fanout",
        "Maximum number of trigram disjuncts a query may emit.",
        NULL,
        &pg_tre_max_extraction_fanout,
        4096, 1, 65536, PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomIntVariable("pg_tre.max_nfa_states",
        "Reject patterns whose compiled NFA exceeds this state count.",
        NULL,
        &pg_tre_max_nfa_states,
        10000, 32, 1000000, PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomIntVariable("pg_tre.compile_timeout_ms",
        "Maximum regex-compile time before aborting (milliseconds).",
        NULL,
        &pg_tre_compile_timeout_ms,
        1000, 1, 600000, PGC_USERSET, GUC_UNIT_MS, NULL, NULL, NULL);

    DefineCustomIntVariable("pg_tre.match_timeout_ms",
        "Per-query match-time budget (milliseconds).",
        NULL,
        &pg_tre_match_timeout_ms,
        1000, 1, 600000, PGC_USERSET, GUC_UNIT_MS, NULL, NULL, NULL);

    DefineCustomBoolVariable("pg_tre.fastupdate",
        "Use the fast-update pending list for inserts (must be on).",
        "Every insert is appended to the pending list; off is refused.",
        &pg_tre_fastupdate,
        true, PGC_USERSET, 0, pgt_check_fastupdate, NULL, NULL);

    DefineCustomBoolVariable("pg_tre.flush_to_run",
        "Phase B1.3: flush the pending list into a new LSM run instead"
        " of merging it into the single base structure.",
        "When on, pg_tre_pending_merge builds a pending-only run (its own"
        " upper tree + postings over just the newly-ingested TIDs) and"
        " appends it to the run catalog, leaving the base run untouched;"
        " the multi-run scan unions all runs at query time.  When off"
        " (the default), the historical behavior is used: the pending"
        " list is merged into the single base tree.  Runs accrue and are"
        " bounded by Hanoi leveling + adaptive collapse at VACUUM (B1.4)."
        " Off by default: on a single-run index it adds the multi-run"
        " scan path with no measured benefit (the crack/flush payoff"
        " needs multi-run indexes); cost is ~0 on clean hardware (see"
        " bench/RESULTS-v2.0-ab.md).",
        &pg_tre_flush_to_run,
        false, PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomBoolVariable("pg_tre.crack_on_read",
        "Phase B1.5: coalesce a trigram's postings across runs once per"
        " scan (lazy per-trigram materialization, the cracking payoff).",
        "When on, a multi-run scan materializes each query trigram's"
        " union across all runs at most once and reuses it for every"
        " later touch of the same trigram in the same scan (and for"
        " co-occurring trigrams of the rows touched).  This is a"
        " per-scan, in-memory optimization only: it performs NO disk"
        " write-back, takes no locks, and is a pure no-op on a hot"
        " standby or read-only transaction.  Results are byte-identical"
        " with or without it (the executor still rechecks every row)."
        " The durable run-catalog crack (persisting the coalesced run so"
        " the NEXT scan touches fewer runs) is deferred -- see"
        " doc/specs/phaseB1-run-catalog.md B1.5.  Off by default; only"
        " wins on multi-run or nonselective scans (see bench results).",
        &pg_tre_crack_on_read,
        false, PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomBoolVariable("pg_tre.coalesce_enable",
        "v2.0: pack medium-cardinality trigram postings onto shared"
        " coalesced pages instead of one dedicated page each.",
        "When on, CREATE INDEX places trigram postings whose serialized"
        " size is between pg_tre.inline threshold and the coalesce cap"
        " onto shared PG_TRE_PAGE_POSTING_COALESCED pages, shrinking the"
        " index's page count.  Results are byte-identical (the executor"
        " rechecks every row); only on-disk size changes.  Format v8"
        " (additive: v6/v7 indexes read unchanged, no REINDEX).  Off by"
        " default: maintenance-safe (VACUUM/merge are coalesced-aware)."
        " The coalesce cap is the >=2-slots-per-page boundary (~4056 B),"
        " so the whole medium band packs 2-3 postings per page instead of"
        " one dedicated 8 KB leaf each -- a measured 1.2x-1.6x index-size"
        " reduction on corpora with a medium-cardinality trigram tail."
        " Adds slot-resolution overhead on read and drops the per-tuple"
        " tier-3 pre-filter for coalesced trigrams (recheck still"
        " authoritative).  See doc/specs/posting-page-coalescing.md and"
        " .agent/notes/blocker1-density-brief.md.",
        &pg_tre_coalesce_enable,
        false, PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomBoolVariable("pg_tre.enable_parallel_build",
        "Allow CREATE INDEX to use parallel workers.",
        "When on and the planner assigns parallel workers, the heap scan +"
        " trigram extraction + sort phase is divided across a leader and"
        " background workers feeding one coordinated tuplesort (the leader"
        " then merges and builds the trees serially).  On by default; set"
        " off to force every build down the single-process path.  The"
        " number of workers is still bounded by"
        " max_parallel_maintenance_workers and the planner's heuristics.",
        &pg_tre_enable_parallel_build,
        true, PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomBoolVariable("pg_tre.build_legacy_tid_packing",
        "Developer option: build new indexes with the pre-4.4 TID packing.",
        "Off (the default) packs heap TIDs densely (block * 292 + offset)"
        " in every index built on a heap table.  On builds the legacy"
        " (block << 16 | offset) packing an index from pg_tre 4.3 or"
        " earlier has, so tests can exercise that read path.",
        &pg_tre_build_legacy_tids,
        false, PGC_USERSET, GUC_NOT_IN_SAMPLE | GUC_NO_SHOW_ALL,
        NULL, NULL, NULL);

    DefineCustomIntVariable("pg_tre.build_max_entries_mb",
        "Optional temp-disk safety valve for index builds (0 = unlimited,"
        " the default).",
        "Since 1.8.0 the build sorts trigram tuples with tuplesort, so"
        " peak *memory* is bounded by maintenance_work_mem (spilled to"
        " temp files) regardless of corpus size -- the build no longer"
        " OOMs.  This guard now only bounds the *number* of trigram"
        " tuples (and thus temp-disk use): when the emitted-tuple count"
        " times 24 bytes would exceed this many megabytes the build"
        " fails with ERRCODE_PROGRAM_LIMIT_EXCEEDED instead of filling"
        " the temp tablespace.  Default 0 (disabled) so large but"
        " legitimate builds are not blocked; set it if you want a hard"
        " ceiling on build temp-disk consumption.",
        &pg_tre_build_max_entries_mb,
        0, 0, INT_MAX, PGC_USERSET, GUC_UNIT_MB, NULL, NULL, NULL);

    DefineCustomRealVariable("pg_tre.similarity_threshold",
        "Threshold the %% operator uses for trigram-set similarity.",
        "text %% text is true when tre_trgm_similarity(a, b) >= this"
        " value.  Mirrors pg_trgm.similarity_threshold so queries"
        " port unchanged.",
        &pg_tre_similarity_threshold,
        0.3, 0.0, 1.0, PGC_USERSET, 0, NULL, NULL, NULL);

    /*
     * Cardinality-aware build (1.2.1-4.4.x): posting trees with fewer
     * than this many TIDs were dropped during ambuild.  But a trigram
     * absent from the upper tree means "no row has it" to every scan, so
     * the index returned no rows for rare words -- exactly the rows such
     * a search is for.  Values above 1 are refused since 4.5.0 (and with
     * dense packing a rare trigram's posting is a few inline bytes, so
     * dropping it saved little).  0 and 1 keep every posting.
     */
    DefineCustomIntVariable("pg_tre.min_trigram_freq",
        "Deprecated: must be 0 or 1 (every posting tree is built).",
        "Values above 1 dropped the postings of rare trigrams, and the "
        "index then returned no rows for them.",
        &pg_tre_min_trigram_freq,
        1, 0, INT_MAX, PGC_SIGHUP, 0, pgt_check_min_trigram_freq, NULL, NULL);

    MarkGUCPrefixReserved("pg_tre");
}

/* ====================================================================
 * Match-timeout enforcement.
 *
 * tre_match.c / vendor/tre cannot include postgres.h, so they cannot
 * call GetCurrentTimestamp() or CHECK_FOR_INTERRUPTS().  Instead the
 * matcher's per-position NFA loop calls the plain-C hook installed here.
 * The hook compares the current wall-clock time against a deadline armed
 * by pg_tre_arm_match_deadline() and returns nonzero to abort once the
 * deadline is passed; the abort surfaces as TreMatchResult.timed_out,
 * which pg_tre_check_match_timeout() converts into an ereport(ERROR).
 *
 * Granularity: the hook fires once per input character, so enforcement
 * is exact to within one NFA-position step (sub-millisecond for typical
 * inputs).  GetCurrentTimestamp() is a cheap gettimeofday() wrapper.
 *
 * This is a per-backend, single-threaded mechanism (no re-entrancy):
 * nested matches share one deadline.  Callers must pair every arm with
 * a disarm, preferably via PG_TRY/PG_FINALLY.
 * ==================================================================== */

static TimestampTz pg_tre_match_deadline = 0;     /* 0 == not armed */
static int         pg_tre_match_arm_depth = 0;

/*
 * Progress hook handed to the TRE matcher.  Plain C signature, no
 * arguments, returns nonzero to abort.  Must be cheap and must not throw.
 */
static int
pg_tre_match_progress_hook(void)
{
    if (pg_tre_match_deadline != 0 &&
        GetCurrentTimestamp() >= pg_tre_match_deadline)
        return 1;               /* deadline exceeded: abort the match */
    return 0;
}

/*
 * Arm a wall-clock deadline for subsequent tre_do_match() calls and
 * install the progress hook.  timeout_ms <= 0 means "use the GUC".
 * Re-entrant: nested arms keep the outermost (earliest-disarming) hook
 * installed and tighten the deadline to the soonest one.
 */
void
pg_tre_arm_match_deadline(int timeout_ms)
{
    int          ms = (timeout_ms > 0) ? timeout_ms : pg_tre_match_timeout_ms;
    TimestampTz  deadline;

    if (ms <= 0)
        return;                 /* timeout disabled */

    deadline = TimestampTzPlusMilliseconds(GetCurrentTimestamp(), ms);

    if (pg_tre_match_arm_depth == 0)
    {
        pg_tre_match_deadline = deadline;
        (void) tre_set_progress_hook(pg_tre_match_progress_hook);
    }
    else if (deadline < pg_tre_match_deadline)
    {
        pg_tre_match_deadline = deadline;   /* tighten */
    }
    pg_tre_match_arm_depth++;
}

/* Disarm the deadline; uninstall the hook when the outermost arm exits. */
void
pg_tre_disarm_match_deadline(void)
{
    if (pg_tre_match_arm_depth == 0)
        return;
    if (--pg_tre_match_arm_depth == 0)
    {
        pg_tre_match_deadline = 0;
        (void) tre_set_progress_hook(NULL);
    }
}

/* ====================================================================
 * Compile-timeout enforcement (pg_tre.compile_timeout_ms).
 *
 * Mirrors the match-deadline machinery above but drives the separate
 * compile progress hook (tre_set_compile_progress_hook), which the
 * vendored TRE compiler's AST-expansion loops poll via
 * tre_compile_progress_check().  A pathological bounded-repetition
 * pattern (e.g. a{1000}{1000}{1000}) can otherwise spin the backend for
 * a long time inside tre_regncomp() with no CHECK_FOR_INTERRUPTS reach.
 * ==================================================================== */

static TimestampTz pg_tre_compile_deadline = 0;   /* 0 == not armed */
static int         pg_tre_compile_arm_depth = 0;
static bool        pg_tre_compile_timed_out = false;

static int
pg_tre_compile_progress_hook(void)
{
    if (pg_tre_compile_deadline != 0 &&
        GetCurrentTimestamp() >= pg_tre_compile_deadline)
    {
        pg_tre_compile_timed_out = true;
        return 1;               /* deadline exceeded: abort the compile */
    }
    return 0;
}

/*
 * Arm a wall-clock deadline for a subsequent tre_compile_pattern() call
 * and install the compile progress hook.  timeout_ms <= 0 means "use the
 * GUC".  Re-entrant like the match arm.
 */
void
pg_tre_arm_compile_deadline(int timeout_ms)
{
    int          ms = (timeout_ms > 0) ? timeout_ms : pg_tre_compile_timeout_ms;
    TimestampTz  deadline;

    if (ms <= 0)
        return;                 /* timeout disabled */

    deadline = TimestampTzPlusMilliseconds(GetCurrentTimestamp(), ms);

    if (pg_tre_compile_arm_depth == 0)
    {
        pg_tre_compile_deadline = deadline;
        pg_tre_compile_timed_out = false;
        (void) tre_set_compile_progress_hook(pg_tre_compile_progress_hook);
    }
    else if (deadline < pg_tre_compile_deadline)
    {
        pg_tre_compile_deadline = deadline;   /* tighten */
    }
    pg_tre_compile_arm_depth++;
}

/* Disarm the compile deadline; uninstall the hook at the outermost exit. */
void
pg_tre_disarm_compile_deadline(void)
{
    if (pg_tre_compile_arm_depth == 0)
        return;
    if (--pg_tre_compile_arm_depth == 0)
    {
        pg_tre_compile_deadline = 0;
        (void) tre_set_compile_progress_hook(NULL);
    }
}

/*
 * Raise if the most recent armed compile aborted on the deadline.  Call
 * immediately after tre_compile_pattern() returns NULL while the
 * deadline is (or was just) armed; distinguishes a genuine syntax error
 * from a wall-clock timeout.
 */
void
pg_tre_check_compile_timeout(void)
{
    if (pg_tre_compile_timed_out)
    {
        pg_tre_compile_timed_out = false;
        ereport(ERROR,
                (errcode(ERRCODE_QUERY_CANCELED),
                 errmsg("pg_tre: regex compilation exceeded "
                        "pg_tre.compile_timeout_ms = %d ms",
                        pg_tre_compile_timeout_ms),
                 errhint("Simplify the pattern (reduce nested bounded "
                         "repetitions) or raise pg_tre.compile_timeout_ms "
                         "for trusted callers.")));
    }
}

/*
 * Turn a timed-out or failed match into an error.  Call immediately after
 * each tre_do_match() while the deadline is armed.
 */
void
pg_tre_check_match_timeout(const TreMatchResult *r)
{
    if (r != NULL && r->timed_out)
        ereport(ERROR,
                (errcode(ERRCODE_QUERY_CANCELED),
                 errmsg("pg_tre: regex match exceeded "
                        "pg_tre.match_timeout_ms = %d ms",
                        pg_tre_match_timeout_ms),
                 errhint("Simplify the pattern, reduce max_cost, or raise "
                         "pg_tre.match_timeout_ms for trusted callers.")));

    /*
     * The matcher gave up, which is not the same as no match.  The one
     * pattern error that compiling does not catch is a back-reference in an
     * approximate match.
     */
    if (r != NULL && r->unsupported)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_tre: back-references are not supported in "
                        "approximate matches"),
                 errhint("Use max_cost 0 with this pattern.")));
    if (r != NULL && r->error != 0)
        ereport(ERROR,
                (errcode(ERRCODE_OUT_OF_MEMORY),
                 errmsg("pg_tre: regex match failed: %s",
                        tre_errmsg(r->error))));
}

/*
 * Convenience wrapper used by the legacy UDFs: arm the deadline, run one
 * match, disarm (even on error), and raise on timeout.  Keeps the per-UDF
 * boilerplate to a single call.
 */
static TreMatchResult
pg_tre_match_guarded(void *compiled, Oid collation,
                     const char *str, int str_len,
                     int max_cost, int cost_ins, int cost_del,
                     int cost_subst, int max_ins, int max_del,
                     int max_subst, int max_err, bool want_offsets)
{
    TreMatchResult result;

    /*
     * Per-match interrupt check.  Every match on a heap value -- the
     * %~~ recheck the executor runs once per candidate row, plus every
     * amatch/similarity UDF -- routes through here, so this single guard
     * makes an index scan cancellable at candidate-row granularity.
     * Without it a broad candidate scan over a large index (many cheap
     * rechecks between core's per-page interrupt checks, stalled on heap
     * I/O) ignores statement_timeout / pg_cancel_backend for minutes and
     * cannot be aborted -- a production-safety problem, not just a slow
     * query.  CHECK_FOR_INTERRUPTS is cheap when no interrupt is pending.
     */
    CHECK_FOR_INTERRUPTS();

    pg_tre_set_collation(collation);
    pg_tre_arm_match_deadline(0);
    PG_TRY();
    {
        result = tre_do_match(compiled, str, str_len,
                              max_cost, cost_ins, cost_del, cost_subst,
                              max_ins, max_del, max_subst, max_err, want_offsets);
    }
    PG_FINALLY();
    {
        pg_tre_disarm_match_deadline();
    }
    PG_END_TRY();

    pg_tre_check_match_timeout(&result);
    return result;
}

/*
 * TRE's character decoder (patches/tre-mbdecoder.patch): one character of
 * the database encoding, via the same pg_tre_decode_char the trigram
 * tokenizer uses, so TRE and the index agree on what a character is.
 * Never ereports -- it runs inside TRE, which must unwind normally; an
 * invalid or truncated sequence is reported as mbrtowc would.
 */
size_t
pg_tre_mbdecode(wchar_t *pwc, const char *s, size_t n)
{
    pg_wchar    wc;
    int         len = pg_tre_decode_char(s, (int) Min(n, (size_t) INT_MAX), &wc);

    if (len == -2)
        return (size_t) -2;
    if (len < 0)
        return (size_t) -1;
    *pwc = (wchar_t) wc;
    return (size_t) len;
}

int
pg_tre_db_max_char_len(void)
{
    return pg_database_encoding_max_length();
}

/*
 * TRE's character classification and case mapping
 * (patches/tre-mbdecoder.patch, tre_set_ctype_ops).  TRE's own versions
 * call iswalpha()/towlower(), which follow the backend's LC_CTYPE, not the
 * text: under a C ctype [[:alpha:]], \w and (?i) ignored every non-ASCII
 * letter.  These mirror PostgreSQL's regex engine
 * (src/backend/regex/regc_pg_locale.c) of the major we are built against:
 * pgt_set_collation() is pg_set_regex_collation(), the pgt_* functions are
 * pg_wc_isalpha() and friends, strategy for strategy.  The characters
 * handed in are pg_wchar values from pg_tre_mbdecode, exactly what core's
 * regex engine sees, so for non-UTF-8 encodings only the libc single-byte
 * path classifies non-ASCII, as in core.
 *
 * Strategy names follow PG18.  PG17 additionally distinguishes the default
 * collation of a libc database (no locale_t: plain <wctype.h> / <ctype.h>
 * under the backend's LC_CTYPE) from other libc collations (locale_t);
 * PG18 has a locale_t for the default collation too and marks it
 * is_default.  Either way the default collation forces ASCII case rules.
 * PG19 moved all of this behind the pg_locale_t's ctype methods and
 * exports them (pg_iswalpha() and friends); there pg_tre has two
 * strategies, C and LOCALE, as core's regex does.
 */
typedef enum
{
    PGT_STRATEGY_C,             /* C/POSIX ctype: hard-wired ASCII */
    PGT_STRATEGY_BUILTIN,       /* builtin provider: Unicode properties */
    PGT_STRATEGY_LIBC_WIDE,     /* libc, UTF-8: locale_t <wctype.h> */
    PGT_STRATEGY_LIBC_1BYTE,    /* libc, other encodings: locale_t <ctype.h> */
#if PG_VERSION_NUM < 180000
    PGT_STRATEGY_WIDE,          /* PG17 default collation, UTF-8: <wctype.h> */
    PGT_STRATEGY_1BYTE,         /* PG17 default collation, other: <ctype.h> */
#endif
    PGT_STRATEGY_ICU            /* ICU provider */
#if PG_VERSION_NUM >= 190000
    , PGT_STRATEGY_LOCALE       /* PG19: the pg_locale_t's ctype methods */
#endif
} PgtStrategy;

static PgtStrategy pgt_strategy;
static pg_locale_t pgt_locale;
static Oid  pgt_collation = InvalidOid;    /* what the two above are for */

/*
 * pg_set_regex_collation(), per major, raising the same errors.  Every
 * TRE compile (pattern_cache.c) and match (pg_tre_match_guarded below,
 * amscan.c) calls it first, so the classifiers follow the collation of
 * the call -- the expression's input collation, or the index column's --
 * as core's ~ does.  TRE's hooks are global, but TRE calls are synchronous
 * and nothing runs between this and the TRE call it precedes.  The state
 * is assigned only after the collation is accepted, so an error here
 * leaves the previous, consistent state, and the next compile or match
 * sets it again anyway: an ereport/longjmp cannot leave state that a
 * later call uses.  The classifiers themselves never ereport (they run
 * inside TRE).  pg_newlocale_from_collation() results live as long as the
 * backend, so remembering the last one is safe.
 */
void
pg_tre_set_collation(Oid collation)
{
    PgtStrategy strategy;
    pg_locale_t locale = 0;

    if (collation == pgt_collation && OidIsValid(collation))
        return;

    if (!OidIsValid(collation))
        ereport(ERROR,
                (errcode(ERRCODE_INDETERMINATE_COLLATION),
                 errmsg("could not determine which collation to use for regular expression"),
                 errhint("Use the COLLATE clause to set the collation explicitly.")));

#if PG_VERSION_NUM >= 190000
    /*
     * PG19 regex: no strategies -- the collation's pg_locale_t carries its
     * ctype methods (NULL ctype for a C ctype), which pg_isw*() and
     * pg_tow*() call, exactly as regc_pg_locale.c does.
     */
    locale = pg_newlocale_from_collation(collation);

    if (!locale->deterministic)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("nondeterministic collations are not supported for regular expressions")));
    strategy = locale->ctype_is_c ? PGT_STRATEGY_C : PGT_STRATEGY_LOCALE;
#elif PG_VERSION_NUM >= 180000
    if (collation == C_COLLATION_OID)
        strategy = PGT_STRATEGY_C;
    else
    {
        locale = pg_newlocale_from_collation(collation);

        if (!locale->deterministic)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("nondeterministic collations are not supported for regular expressions")));

        if (locale->ctype_is_c)
        {
            strategy = PGT_STRATEGY_C;
            locale = 0;
        }
        else if (locale->provider == COLLPROVIDER_BUILTIN)
            strategy = PGT_STRATEGY_BUILTIN;
#ifdef USE_ICU
        else if (locale->provider == COLLPROVIDER_ICU)
            strategy = PGT_STRATEGY_ICU;
#endif
        else if (GetDatabaseEncoding() == PG_UTF8)
            strategy = PGT_STRATEGY_LIBC_WIDE;
        else
            strategy = PGT_STRATEGY_LIBC_1BYTE;
    }
#else
    if (lc_ctype_is_c(collation))
        strategy = PGT_STRATEGY_C;
    else
    {
        locale = pg_newlocale_from_collation(collation);

        if (!pg_locale_deterministic(locale))
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("nondeterministic collations are not supported for regular expressions")));

#ifdef USE_ICU
        if (locale && locale->provider == COLLPROVIDER_ICU)
            strategy = PGT_STRATEGY_ICU;
        else
#endif
        if (GetDatabaseEncoding() == PG_UTF8)
        {
            if (locale)
            {
                if (locale->provider == COLLPROVIDER_BUILTIN)
                    strategy = PGT_STRATEGY_BUILTIN;
                else
                    strategy = PGT_STRATEGY_LIBC_WIDE;
            }
            else
                strategy = PGT_STRATEGY_WIDE;
        }
        else
        {
            if (locale)
                strategy = PGT_STRATEGY_LIBC_1BYTE;
            else
                strategy = PGT_STRATEGY_1BYTE;
        }
    }
#endif

    pgt_strategy = strategy;
    pgt_locale = locale;
    pgt_collation = collation;
}

/* regc_pg_locale.c pg_char_properties[] (the C strategy), as code. */
#define PG_ISDIGIT  0x01
#define PG_ISALPHA  0x02
#define PG_ISALNUM  (PG_ISDIGIT | PG_ISALPHA)
#define PG_ISUPPER  0x04
#define PG_ISLOWER  0x08
#define PG_ISGRAPH  0x10
#define PG_ISPRINT  0x20
#define PG_ISPUNCT  0x40
#define PG_ISSPACE  0x80

static int
pgt_c_props(pg_wchar c)
{
    if (c >= '0' && c <= '9')
        return PG_ISDIGIT | PG_ISGRAPH | PG_ISPRINT;
    if (c >= 'A' && c <= 'Z')
        return PG_ISALPHA | PG_ISUPPER | PG_ISGRAPH | PG_ISPRINT;
    if (c >= 'a' && c <= 'z')
        return PG_ISALPHA | PG_ISLOWER | PG_ISGRAPH | PG_ISPRINT;
    if (c >= '!' && c <= '~')
        return PG_ISGRAPH | PG_ISPRINT | PG_ISPUNCT;
    if (c == ' ')
        return PG_ISPRINT | PG_ISSPACE;
    if (c >= '\t' && c <= '\r')
        return PG_ISSPACE;
    return 0;
}

#if PG_VERSION_NUM >= 190000
/*
 * PG19: core's public pg_isw<name>() / pg_tow<x>() (utils/pg_locale.h) for
 * the collation's pg_locale_t -- what regc_pg_locale.c's regc_wc_* call.
 * The ICU provider's methods are in the server, so this follows libicu
 * exactly, with no ICU link in pg_tre.so.  The C strategy keeps
 * pgt_c_props(), as regc_pg_locale.c keeps pg_char_properties[].
 */
#define PGT_CLASS(name, cbits) \
static int \
pgt_is##name(wint_t wc) \
{ \
    pg_wchar    c = (pg_wchar) wc; \
\
    if (pgt_strategy == PGT_STRATEGY_C) \
        return (c <= (pg_wchar) 127 && (pgt_c_props(c) & (cbits))); \
    return pg_isw##name(c, pgt_locale); \
}

PGT_CLASS(digit, PG_ISDIGIT)
PGT_CLASS(alpha, PG_ISALPHA)
PGT_CLASS(alnum, PG_ISALNUM)
PGT_CLASS(upper, PG_ISUPPER)
PGT_CLASS(lower, PG_ISLOWER)
PGT_CLASS(graph, PG_ISGRAPH)
PGT_CLASS(print, PG_ISPRINT)
PGT_CLASS(punct, PG_ISPUNCT)
PGT_CLASS(space, PG_ISSPACE)

#define PGT_CASEMAP(x) \
static wint_t \
pgt_to##x(wint_t wc) \
{ \
    pg_wchar    c = (pg_wchar) wc; \
\
    if (pgt_strategy == PGT_STRATEGY_C) \
        return c <= (pg_wchar) 127 ? pg_ascii_to##x((unsigned char) c) : c; \
    return pg_tow##x(c, pgt_locale); \
}

PGT_CASEMAP(upper)
PGT_CASEMAP(lower)

#else                           /* PG17, PG18 */
/*
 * The builtin provider's "posix" flag: PG18 passes !casemap_full
 * (PG_UNICODE_FAST uses the Unicode definitions of digit / alnum / punct,
 * C.UTF-8 the POSIX-compatible ones); PG17 has only C.UTF-8.
 */
#if PG_VERSION_NUM >= 180000
#define PGT_POSIX (!pgt_locale->info.builtin.casemap_full)
#else
#define PGT_POSIX true
#endif

/*
 * The ICU strategy.  Core calls ICU's u_is*() / u_to*() here; pg_tre.so
 * does not link ICU (it stays loadable into any build of the same major,
 * the binary-overlay deployment the flake documents), and PostgreSQL
 * exposes no ctype method table to call through (PG18's pg_locale_t has
 * collate methods only).  So it uses PostgreSQL's own Unicode tables, the
 * POSIX-compatible definitions builtin C.UTF-8 uses -- the same character
 * data ICU's u_is*() is built from, differing only where ICU's notion of
 * the class differs (LIMITATIONS.md, test/sql/tre_ctype_strategies.sql).
 */
#define PGT_ICU_POSIX true

/*
 * The <wctype.h> / <ctype.h> cases of pg_wc_is<name>(), per major.  Core
 * falls through from WIDE to 1BYTE for code points a 16-bit wchar_t
 * cannot hold; spelled out here because a FALL THRU comment does not
 * survive macro expansion.
 */
#define PGT_WIDE(wexpr, bexpr) \
    return (sizeof(wchar_t) >= 4 || c <= (pg_wchar) 0xFFFF) ? (wexpr) != 0 : \
        (c <= (pg_wchar) UCHAR_MAX && (bexpr))
#define PGT_1BYTE(bexpr) \
    return (c <= (pg_wchar) UCHAR_MAX && (bexpr))

#if PG_VERSION_NUM >= 180000
#define PGT_LIBC_CASES(name) \
        case PGT_STRATEGY_LIBC_WIDE: \
            PGT_WIDE(isw##name##_l((wint_t) c, pgt_locale->info.lt), \
                     is##name##_l((unsigned char) c, pgt_locale->info.lt)); \
        case PGT_STRATEGY_LIBC_1BYTE: \
            PGT_1BYTE(is##name##_l((unsigned char) c, pgt_locale->info.lt));
#else
#define PGT_LIBC_CASES(name) \
        case PGT_STRATEGY_WIDE: \
            PGT_WIDE(isw##name((wint_t) c), is##name((unsigned char) c)); \
        case PGT_STRATEGY_1BYTE: \
            PGT_1BYTE(is##name((unsigned char) c)); \
        case PGT_STRATEGY_LIBC_WIDE: \
            PGT_WIDE(isw##name##_l((wint_t) c, pgt_locale->info.lt), \
                     is##name##_l((unsigned char) c, pgt_locale->info.lt)); \
        case PGT_STRATEGY_LIBC_1BYTE: \
            PGT_1BYTE(is##name##_l((unsigned char) c, pgt_locale->info.lt));
#endif

/* pg_wc_is<name>(): C bits, builtin and ICU expressions, libc functions. */
#define PGT_CLASS(name, cbits, builtin_expr, icu_expr) \
static int \
pgt_is##name(wint_t wc) \
{ \
    pg_wchar    c = (pg_wchar) wc; \
\
    switch (pgt_strategy) \
    { \
        case PGT_STRATEGY_C: \
            return (c <= (pg_wchar) 127 && (pgt_c_props(c) & (cbits))); \
        case PGT_STRATEGY_BUILTIN: \
            return builtin_expr; \
        PGT_LIBC_CASES(name) \
        case PGT_STRATEGY_ICU: \
            return icu_expr; \
    } \
    return 0; \
}

PGT_CLASS(digit, PG_ISDIGIT, pg_u_isdigit(c, PGT_POSIX), pg_u_isdigit(c, PGT_ICU_POSIX))
PGT_CLASS(alpha, PG_ISALPHA, pg_u_isalpha(c),            pg_u_isalpha(c))
PGT_CLASS(alnum, PG_ISALNUM, pg_u_isalnum(c, PGT_POSIX), pg_u_isalnum(c, PGT_ICU_POSIX))
PGT_CLASS(upper, PG_ISUPPER, pg_u_isupper(c),            pg_u_isupper(c))
PGT_CLASS(lower, PG_ISLOWER, pg_u_islower(c),            pg_u_islower(c))
PGT_CLASS(graph, PG_ISGRAPH, pg_u_isgraph(c),            pg_u_isgraph(c))
PGT_CLASS(print, PG_ISPRINT, pg_u_isprint(c),            pg_u_isprint(c))
PGT_CLASS(punct, PG_ISPUNCT, pg_u_ispunct(c, PGT_POSIX), pg_u_ispunct(c, PGT_ICU_POSIX))
PGT_CLASS(space, PG_ISSPACE, pg_u_isspace(c),            pg_u_isspace(c))

/*
 * pg_wc_toupper() / pg_wc_tolower() (x = upper / lower).  The default
 * collation forces ASCII case rules (Turkish I/i), as upper()/lower() do:
 * on PG18 a libc default collation is_default; on PG17 it is the
 * locale_t-less WIDE / 1BYTE strategy.
 */
#if PG_VERSION_NUM >= 180000
#define PGT_FORCE_ASCII (pgt_locale->is_default && c <= (pg_wchar) 127)
#define PGT_CASE_PG17(x)
#else
#define PGT_FORCE_ASCII false
#define PGT_CASE_PG17(x) \
        case PGT_STRATEGY_WIDE: \
            if (c <= (pg_wchar) 127) \
                return pg_ascii_to##x((unsigned char) c); \
            if (sizeof(wchar_t) >= 4 || c <= (pg_wchar) 0xFFFF) \
                return tow##x((wint_t) c); \
            return c <= (pg_wchar) UCHAR_MAX ? to##x((unsigned char) c) : c; \
        case PGT_STRATEGY_1BYTE: \
            if (c <= (pg_wchar) 127) \
                return pg_ascii_to##x((unsigned char) c); \
            return c <= (pg_wchar) UCHAR_MAX ? to##x((unsigned char) c) : c;
#endif

#define PGT_CASEMAP(x, builtin_expr, icu_expr) \
static wint_t \
pgt_to##x(wint_t wc) \
{ \
    pg_wchar    c = (pg_wchar) wc; \
\
    switch (pgt_strategy) \
    { \
        case PGT_STRATEGY_C: \
            if (c <= (pg_wchar) 127) \
                return pg_ascii_to##x((unsigned char) c); \
            return c; \
        case PGT_STRATEGY_BUILTIN: \
            return builtin_expr; \
        PGT_CASE_PG17(x) \
        case PGT_STRATEGY_LIBC_WIDE: \
            if (PGT_FORCE_ASCII) \
                return pg_ascii_to##x((unsigned char) c); \
            if (sizeof(wchar_t) >= 4 || c <= (pg_wchar) 0xFFFF) \
                return tow##x##_l((wint_t) c, pgt_locale->info.lt); \
            return c <= (pg_wchar) UCHAR_MAX ? \
                to##x##_l((unsigned char) c, pgt_locale->info.lt) : c; \
        case PGT_STRATEGY_LIBC_1BYTE: \
            if (PGT_FORCE_ASCII) \
                return pg_ascii_to##x((unsigned char) c); \
            return c <= (pg_wchar) UCHAR_MAX ? \
                to##x##_l((unsigned char) c, pgt_locale->info.lt) : c; \
        case PGT_STRATEGY_ICU: \
            return icu_expr; \
    } \
    return 0; \
}

PGT_CASEMAP(upper, unicode_uppercase_simple(c), unicode_uppercase_simple(c))
PGT_CASEMAP(lower, unicode_lowercase_simple(c), unicode_lowercase_simple(c))

#endif                          /* PG_VERSION_NUM */

/*
 * Classes core hard-wires for every strategy (regc_locale.c, cclasscvec):
 * blank = TAB and SPACE, cntrl = 0x00-0x1F and 0x7F-0x9F, xdigit = ASCII
 * hex digits.  (\w is TRE's [[:alnum:]_], core's pg_wc_isword.)
 */
static int
pgt_isblank(wint_t c)
{
    return c == '\t' || c == ' ';
}

static int
pgt_iscntrl(wint_t c)
{
    return c <= 0x1F || (c >= 0x7F && c <= 0x9F);
}

static int
pgt_isxdigit(wint_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
        (c >= 'A' && c <= 'F');
}

/*
 * Install the classifiers.  Called once per backend, from tre_match.c,
 * before the first compile; the collation they follow is set per call by
 * pg_tre_set_collation().
 */
void
pg_tre_ctype_ops(pg_tre_ctype_ops_t *ops)
{
    ops->ct_isalnum = pgt_isalnum;
    ops->ct_isalpha = pgt_isalpha;
    ops->ct_isblank = pgt_isblank;
    ops->ct_iscntrl = pgt_iscntrl;
    ops->ct_isdigit = pgt_isdigit;
    ops->ct_isgraph = pgt_isgraph;
    ops->ct_islower = pgt_islower;
    ops->ct_isprint = pgt_isprint;
    ops->ct_ispunct = pgt_ispunct;
    ops->ct_isspace = pgt_isspace;
    ops->ct_isupper = pgt_isupper;
    ops->ct_isxdigit = pgt_isxdigit;
    ops->ct_tolower = pgt_tolower;
    ops->ct_toupper = pgt_toupper;
}

/* ---- _PG_init ---- */

void _PG_init(void);

/*
 * Allocator hooks for sparsemap: maps live in CurrentMemoryContext.
 *
 * An allocation failure raises an error here instead of reaching the library
 * as NULL.  That matters because sm_union() and sm_intersection() also return
 * NULL for an empty result: with these hooks NULL means empty and nothing
 * else.  An error or a query cancel frees a map with its context.
 */
static void *
pg_tre_sm_malloc(size_t n)
{
    return MemoryContextAllocExtended(CurrentMemoryContext, n,
                                      MCXT_ALLOC_HUGE);
}

static void *
pg_tre_sm_realloc(void *p, size_t n)
{
    return p == NULL ? pg_tre_sm_malloc(n) : repalloc_huge(p, n);
}

static void
pg_tre_sm_free(void *p)
{
    if (p != NULL)
        pfree(p);
}

void
_PG_init(void)
{
    /*
     * Must precede every sparsemap call: a map is freed by the allocator
     * that made it.
     */
    sm_set_allocator((sm_allocator_t) {
        .malloc = pg_tre_sm_malloc,
        .realloc = pg_tre_sm_realloc,
        .free = pg_tre_sm_free
    });

    pg_tre_init_guc();

    /*
     * Register the index reloption kind so per-index storage params
     * (fastupdate, pending_list_limit, q, ...) are recognized.  Must
     * happen at load time; without it pg_tre_relopt_kind stays 0 and
     * every reloption is silently ignored (with a WARNING from
     * amoptions).  Reloptions work for on-demand CREATE EXTENSION too,
     * so this is NOT gated on shared_preload_libraries.
     */
    pg_tre_init_reloptions();

    /*
     * No preload requirement.  pg_tre used to need
     * shared_preload_libraries purely so RegisterCustomRmgr could run
     * during preload; the write path now uses PostgreSQL's generic WAL
     * facility (access/generic_xlog.h), which needs no registration, so
     * CREATE EXTENSION alone is sufficient -- as for any other index AM.
     */

    tre_cache_init();
}

/* ====================================================================
 * Legacy UDFs preserved from pg_tre 0.1.0.  These keep the UDF-only
 * interface working during the AM transition and will be retained in
 * 1.0.0 as convenience functions.
 * ==================================================================== */

PG_FUNCTION_INFO_V1(pg_tre_amatch);

Datum
pg_tre_amatch(PG_FUNCTION_ARGS)
{
    text   *input    = PG_GETARG_TEXT_PP(0);
    text   *pattern  = PG_GETARG_TEXT_PP(1);
    int32   max_cost = PG_GETARG_INT32(2);
    void   *compiled;
    TreMatchResult result;

    compiled = tre_cache_lookup(VARDATA_ANY(pattern),
                                VARSIZE_ANY_EXHDR(pattern),
                                PG_GET_COLLATION());

    result = pg_tre_match_guarded(compiled, PG_GET_COLLATION(),
                          VARDATA_ANY(input),
                          VARSIZE_ANY_EXHDR(input),
                          max_cost, 1, 1, 1,
                          INT_MAX, INT_MAX, INT_MAX, INT_MAX, false);

    PG_RETURN_BOOL(result.matched != 0);
}

PG_FUNCTION_INFO_V1(pg_tre_amatch_cost);

Datum
pg_tre_amatch_cost(PG_FUNCTION_ARGS)
{
    text   *input    = PG_GETARG_TEXT_PP(0);
    text   *pattern  = PG_GETARG_TEXT_PP(1);
    int32   max_cost = PG_GETARG_INT32(2);
    void   *compiled;
    TreMatchResult result;

    compiled = tre_cache_lookup(VARDATA_ANY(pattern),
                                VARSIZE_ANY_EXHDR(pattern),
                                PG_GET_COLLATION());

    result = pg_tre_match_guarded(compiled, PG_GET_COLLATION(),
                          VARDATA_ANY(input),
                          VARSIZE_ANY_EXHDR(input),
                          max_cost, 1, 1, 1,
                          INT_MAX, INT_MAX, INT_MAX, INT_MAX, false);

    if (!result.matched)
        PG_RETURN_NULL();

    PG_RETURN_INT32(result.cost);
}

PG_FUNCTION_INFO_V1(pg_tre_amatch_with_costs);

Datum
pg_tre_amatch_with_costs(PG_FUNCTION_ARGS)
{
    text   *input      = PG_GETARG_TEXT_PP(0);
    text   *pattern    = PG_GETARG_TEXT_PP(1);
    int32   max_cost   = PG_GETARG_INT32(2);
    int32   cost_ins   = PG_GETARG_INT32(3);
    int32   cost_del   = PG_GETARG_INT32(4);
    int32   cost_subst = PG_GETARG_INT32(5);
    void   *compiled;
    TreMatchResult result;

    compiled = tre_cache_lookup(VARDATA_ANY(pattern),
                                VARSIZE_ANY_EXHDR(pattern),
                                PG_GET_COLLATION());

    result = pg_tre_match_guarded(compiled, PG_GET_COLLATION(),
                          VARDATA_ANY(input),
                          VARSIZE_ANY_EXHDR(input),
                          max_cost, cost_ins, cost_del, cost_subst,
                          INT_MAX, INT_MAX, INT_MAX, INT_MAX, false);

    PG_RETURN_BOOL(result.matched != 0);
}

PG_FUNCTION_INFO_V1(pg_tre_amatch_detail);

Datum
pg_tre_amatch_detail(PG_FUNCTION_ARGS)
{
    ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc       tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext   per_query_ctx;
    MemoryContext   oldcontext;
    text   *input    = PG_GETARG_TEXT_PP(0);
    text   *pattern  = PG_GETARG_TEXT_PP(1);
    int32   max_cost = PG_GETARG_INT32(2);
    void   *compiled;
    TreMatchResult result;

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context "
                        "that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required but not allowed "
                        "in this context")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);

    tupdesc = CreateTupleDescCopy(rsinfo->expectedDesc);
    tupstore = tuplestore_begin_heap(false, false, work_mem);

    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult = tupstore;
    rsinfo->setDesc = tupdesc;

    MemoryContextSwitchTo(oldcontext);

    compiled = tre_cache_lookup(VARDATA_ANY(pattern),
                                VARSIZE_ANY_EXHDR(pattern),
                                PG_GET_COLLATION());

    result = pg_tre_match_guarded(compiled, PG_GET_COLLATION(),
                          VARDATA_ANY(input),
                          VARSIZE_ANY_EXHDR(input),
                          max_cost, 1, 1, 1,
                          INT_MAX, INT_MAX, INT_MAX, INT_MAX, true);

    if (result.matched)
    {
        Datum   values[6];
        bool    nulls[6];

        memset(nulls, 0, sizeof(nulls));
        values[0] = Int32GetDatum(result.cost);
        values[1] = Int32GetDatum(result.num_ins);
        values[2] = Int32GetDatum(result.num_del);
        values[3] = Int32GetDatum(result.num_subst);
        values[4] = Int32GetDatum(result.match_start);
        values[5] = Int32GetDatum(result.match_end);

        tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    }

    return (Datum) 0;
}

/*
 * Similarity score derived from approximate-match edit distance.
 *
 * Definition: similarity = 1 - (cost / max(len(input), len(pattern_text)))
 *
 * Range: [0.0, 1.0] where 1.0 means exact match (cost=0) and 0.0 means
 * the input has been entirely rewritten (cost == max length).  Returns
 * 0.0 when the match exceeds max_cost (i.e. no approximate match was
 * found within the budget).  This formulation matches pg_trgm's
 * similarity() in spirit: higher = more similar.
 *
 * For ranking, prefer ORDER BY tre_distance(...) ASC (smaller cost
 * first) over similarity DESC — the integer cost is more compact and
 * does not depend on input length.
 */
static double
tre_compute_similarity(Oid collation, const char *input, int input_len,
                       const char *pattern, int pattern_len,
                       int max_cost)
{
    void           *compiled;
    TreMatchResult  result;
    int             max_len;

    compiled = tre_cache_lookup(pattern, pattern_len, collation);
    result = pg_tre_match_guarded(compiled, collation, input, input_len,
                          max_cost, 1, 1, 1,
                          INT_MAX, INT_MAX, INT_MAX, INT_MAX, true);

    if (!result.matched)
        return 0.0;

    max_len = input_len > pattern_len ? input_len : pattern_len;
    if (max_len <= 0)
        return 1.0;

    return 1.0 - ((double) result.cost / (double) max_len);
}

PG_FUNCTION_INFO_V1(pg_tre_similarity);

Datum
pg_tre_similarity(PG_FUNCTION_ARGS)
{
    text   *input    = PG_GETARG_TEXT_PP(0);
    text   *pattern  = PG_GETARG_TEXT_PP(1);
    int32   max_cost = PG_GETARG_INT32(2);
    double  sim;

    sim = tre_compute_similarity(PG_GET_COLLATION(),
                                  VARDATA_ANY(input),
                                  VARSIZE_ANY_EXHDR(input),
                                  VARDATA_ANY(pattern),
                                  VARSIZE_ANY_EXHDR(pattern),
                                  max_cost);

    PG_RETURN_FLOAT8(sim);
}

/*
 * tre_distance(input, pattern, max_cost) -> int
 *
 * Returns the actual edit distance of the best alignment, or NULL if
 * no match exists within max_cost.  This is the integer cost as
 * computed by TRE (with default insertion=deletion=substitution=1).
 *
 * Equivalent to tre_amatch_cost() but with a different name to make
 * the ranking-by-distance idiom obvious in EXPLAIN plans.
 *
 * Use ORDER BY tre_distance(...) ASC LIMIT N to emit the N closest
 * matches.
 */
PG_FUNCTION_INFO_V1(pg_tre_distance);

Datum
pg_tre_distance(PG_FUNCTION_ARGS)
{
    text   *input    = PG_GETARG_TEXT_PP(0);
    text   *pattern  = PG_GETARG_TEXT_PP(1);
    int32   max_cost = PG_GETARG_INT32(2);
    void   *compiled;
    TreMatchResult result;

    compiled = tre_cache_lookup(VARDATA_ANY(pattern),
                                VARSIZE_ANY_EXHDR(pattern),
                                PG_GET_COLLATION());
    result = pg_tre_match_guarded(compiled, PG_GET_COLLATION(),
                          VARDATA_ANY(input),
                          VARSIZE_ANY_EXHDR(input),
                          max_cost, 1, 1, 1,
                          INT_MAX, INT_MAX, INT_MAX, INT_MAX, false);

    if (!result.matched)
        PG_RETURN_NULL();

    PG_RETURN_INT32(result.cost);
}

/*
 * Similarity / distance against the strongly-typed tre_pattern.
 *
 * The pattern carries its own max_cost, so these wrappers don't
 * need a separate argument.  Useful for ORDER BY clauses where
 * repeating tre_pattern('foo', 2) twice would parse the regex
 * twice; the indexed lookup uses the cached compile.
 */
PG_FUNCTION_INFO_V1(pg_tre_similarity_pattern);

Datum
pg_tre_similarity_pattern(PG_FUNCTION_ARGS)
{
    text                  *input    = PG_GETARG_TEXT_PP(0);
    struct TrePatternData *pat      = (struct TrePatternData *)
                                       PG_DETOAST_DATUM(PG_GETARG_DATUM(1));
    char                  *pat_text;
    int                    pat_len;
    int32                  max_cost;
    double                 sim;

    pat_text = tre_pattern_get_text(pat, &pat_len);
    max_cost = tre_pattern_get_max_cost(pat);

    sim = tre_compute_similarity(PG_GET_COLLATION(),
                                  VARDATA_ANY(input),
                                  VARSIZE_ANY_EXHDR(input),
                                  pat_text, pat_len,
                                  max_cost);

    PG_RETURN_FLOAT8(sim);
}

PG_FUNCTION_INFO_V1(pg_tre_distance_pattern);

Datum
pg_tre_distance_pattern(PG_FUNCTION_ARGS)
{
    text                  *input    = PG_GETARG_TEXT_PP(0);
    struct TrePatternData *pat      = (struct TrePatternData *)
                                       PG_DETOAST_DATUM(PG_GETARG_DATUM(1));
    char                  *pat_text;
    int                    pat_len;
    int32                  max_cost;
    int32                  cost_ins, cost_del, cost_subst;
    void                  *compiled;
    TreMatchResult         result;

    pat_text = tre_pattern_get_text(pat, &pat_len);
    max_cost = tre_pattern_get_max_cost(pat);
    tre_pattern_get_costs(pat, &cost_ins, &cost_del, &cost_subst);

    compiled = tre_cache_lookup(pat_text, pat_len, PG_GET_COLLATION());
    result = pg_tre_match_guarded(compiled, PG_GET_COLLATION(),
                          VARDATA_ANY(input),
                          VARSIZE_ANY_EXHDR(input),
                          max_cost, cost_ins, cost_del, cost_subst,
                          INT_MAX, INT_MAX, INT_MAX, INT_MAX, false);

    if (!result.matched)
        PG_RETURN_NULL();

    PG_RETURN_INT32(result.cost);
}

PG_FUNCTION_INFO_V1(pg_tre_version);

Datum
pg_tre_version(PG_FUNCTION_ARGS)
{
    /*
     * Report the TRE version the library actually reports, not a literal:
     * this string read "TRE 0.9.0" for as long as it took the submodule to
     * move 18 commits past that tag, which is exactly the sort of quiet
     * drift an operator uses this function to rule out.
     */
    PG_RETURN_TEXT_P(cstring_to_text(psprintf("%s (TRE %s)",
                                              PG_TRE_VERSION_STRING,
                                              pg_tre_tre_version())));
}
