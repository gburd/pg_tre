/*
 * src/query/extract.c - regex AST to trigram Boolean formula.
 *
 * Phase 3 implementation of a simplified Russ Cox style extraction for
 * the k=0 (exact) case.
 *
 * We synthesize, per AST node, a single property: `required_trigrams` --
 * a set of 3-byte strings that MUST appear somewhere in any string the
 * node accepts.  The final TrigramQuery is the AND of all required
 * trigrams at the root (rendered as one disjunct per trigram, each with
 * a single alternative -- so effectively an AND list).
 *
 * Propagation rules, simplified:
 *   LITERAL c           : exact string = [c]
 *   CLASS (<= 8 chars)  : one run position holding any of them; a
 *                         trigram window over it requires one of its
 *                         combinations (an OR-group, <= 64 alternatives)
 *   ANY / larger CLASS  : exact string unknown (special "opaque" byte);
 *                         contribution: break the surrounding literal run
 *   ANCHOR              : no-op
 *   CONCAT(l, r)        : concat exact strings, extract trigrams from the
 *                         combined run; each operand contributes its own
 *                         trigrams too
 *   ALT(l, r)           : require trigrams common to BOTH sides
 *                         (intersection).  Simplification: if either side
 *                         has no trigrams, the alternation contributes
 *                         none either.
 *   REP(x, m, n)        : if m == 0: contribute nothing (could match empty)
 *                         if m >= 1: contribute x's trigrams
 *                         (m-fold concat handled implicitly)
 *   APPROX(sub, k)      : for k=0 extraction: treat as sub.  (Phase 5
 *                         will add edit budget to weaken contributions.)
 *
 * This is conservative: we may fail to extract trigrams that an ideal
 * algorithm could find, but we never require trigrams that a matching
 * string lacks.  The planner relies on amcostestimate to fall back to
 * seq-scan when extraction produces too little selectivity; at Phase 3
 * we force the index path via SET enable_seqscan=off in tests.
 *
 * Phase 3 is ASCII-only (byte trigrams).  Phase 3.5 extends to UTF-8
 * codepoint trigrams.
 *
 * Phase 5 extends this file to handle:
 *   - global max_cost > 0 via Navarro's (k+1)-tiling
 *   - positional constraints (min_offset / max_offset)
 *   - universal-Levenshtein expansion for near-literal patterns
 *   - fanout cap via pg_tre_max_extraction_fanout
 */

#include "postgres.h"

#include <string.h>

#include "miscadmin.h"
#include "utils/memutils.h"

#include "pg_tre/hash.h"
#include "pg_tre/pg_tre.h"
#include "pg_tre/regex_ast.h"
#include "pg_tre/tiling.h"
#include "pg_tre/uleven.h"
#include "pg_tre/utf8.h"

/*
 * Accumulator for building the required-trigram set.  We collect unique
 * trigrams (by their hash + codepoint representation) into a dynamic array.
 * For simple patterns, the set is small (<= dozens), so linear dedup is
 * fine.
 *
 * Phase 3.5: codepoint-based trigrams (3 x int32) instead of byte trigrams.
 */
typedef struct TrigramAccum
{
    int32   (*tris)[3];     /* array of 3-codepoint trigrams */
    int       n;
    int       alloced;
    bool      overflowed;   /* true if we gave up (fanout cap) */

    /*
     * Required OR-groups: at least one trigram of each group occurs in
     * every match (a trigram window over a small character class, e.g.
     * "a[bc]d" -> abd | acd).  Dropping a group only weakens the filter,
     * so the caps below just stop adding them.
     */
    int32   (**or_tris)[3];
    int      *or_n;
    int       n_ors;
    int       ors_alloced;
} TrigramAccum;

/* Members of one character class expanded per pattern position. */
#define CLASS_EXPAND_MAX  8
/* Alternatives per trigram window, and OR-groups per pattern. */
#define OR_ALTS_MAX       64
#define OR_GROUPS_MAX     64
/* Copies of a fixed-count repetition child inlined into the literal run.
 * Covers {2}..{4} fully for a one-character child; bounds the run for
 * larger fixed counts.  See REGEX_AST_REP in lin_append_node. */
#define REP_INLINE_MAX    4
/* Maximum number of concrete strings a single classful run may expand to
 * for exact-pieces (DNF) emission.  aa[bc]c[b-d] is 6.  Above this the
 * run stays CNF (per-window OR-groups), which is looser but bounded. */
#define RUN_PIECES_MAX    64

static void
accum_init(TrigramAccum *a, MemoryContext cxt)
{
    MemoryContext old = MemoryContextSwitchTo(cxt);
    a->alloced = 16;
    a->tris = palloc(a->alloced * sizeof(*a->tris));
    a->n = 0;
    a->overflowed = false;
    a->or_tris = NULL;
    a->or_n = NULL;
    a->n_ors = 0;
    a->ors_alloced = 0;
    MemoryContextSwitchTo(old);
}

static void
accum_add_or(TrigramAccum *a, int32 (*tris)[3], int n, MemoryContext cxt)
{
    MemoryContext old;

    if (a->overflowed || a->n_ors >= OR_GROUPS_MAX)
        return;
    old = MemoryContextSwitchTo(cxt);
    if (a->n_ors >= a->ors_alloced)
    {
        a->ors_alloced = a->ors_alloced ? a->ors_alloced * 2 : 8;
        a->or_tris = a->or_tris
            ? repalloc(a->or_tris, a->ors_alloced * sizeof(*a->or_tris))
            : palloc(a->ors_alloced * sizeof(*a->or_tris));
        a->or_n = a->or_n
            ? repalloc(a->or_n, a->ors_alloced * sizeof(int))
            : palloc(a->ors_alloced * sizeof(int));
    }
    a->or_tris[a->n_ors] = palloc(n * sizeof(int32[3]));
    memcpy(a->or_tris[a->n_ors], tris, n * sizeof(int32[3]));
    a->or_n[a->n_ors] = n;
    a->n_ors++;
    MemoryContextSwitchTo(old);
}

static void
accum_add(TrigramAccum *a, const int32 t[3], MemoryContext cxt)
{
    int i;

    if (a->overflowed)
        return;

    for (i = 0; i < a->n; i++)
    {
        if (a->tris[i][0] == t[0] &&
            a->tris[i][1] == t[1] &&
            a->tris[i][2] == t[2])
            return;
    }

    if (a->n >= pg_tre_max_extraction_fanout)
    {
        a->overflowed = true;
        return;
    }

    if (a->n >= a->alloced)
    {
        MemoryContext old = MemoryContextSwitchTo(cxt);
        a->alloced *= 2;
        a->tris = repalloc(a->tris, a->alloced * sizeof(*a->tris));
        MemoryContextSwitchTo(old);
    }

    a->tris[a->n][0] = t[0];
    a->tris[a->n][1] = t[1];
    a->tris[a->n][2] = t[2];
    a->n++;
}

/*
 * Linearize an AST subtree into a byte sequence of "definite literal
 * bytes" interspersed with OPAQUE markers.  Opaque markers break trigram
 * extraction (we can't see through them).
 *
 * We emit a simple stream to a caller-allocated buffer:
 *   byte value 0..255 = literal byte
 *   -1 (OPAQUE) = "any single byte" or "class that we didn't narrow"
 *   -2 (EMPTY) = "this position contributes nothing, concat passes through"
 *
 * Rep with min=0 or alternation with non-literal sides emit OPAQUE
 * markers so extraction conservatively ignores their interior.
 *
 * Return value is the number of items written; -1 on overflow.
 */
#define OPAQUE_BYTE -1
#define EMPTY_BYTE  -2

/*
 * Linearize and extract trigrams in a single pass: walk the AST,
 * track a "literal run" buffer of codepoints, flush to the accumulator on every
 * break point.
 *
 * Phase 3.5: run buffer contains int32 codepoints, not bytes.
 */
/* One position of a literal run: the codepoints it may hold. */
typedef struct RunPos
{
    int32       n;
    int32       cp[CLASS_EXPAND_MAX];
} RunPos;

typedef struct LinCtx
{
    RunPos     *run;    /* positions of the current literal run */
    int         run_n;
    int         run_cap;
    TrigramAccum *acc;
    MemoryContext cxt;
    int         flushes;    /* run_flush calls so far */
    bool        pieces_unsafe;  /* a class position came from an inexactly
                                 * inlined repetition; the exact-pieces (DNF)
                                 * emission would correlate windows across
                                 * concrete strings and drop real matches, so
                                 * fall back to the sound CNF path */
} LinCtx;

static void lin_append_node(LinCtx *lc, const RegexAst *ast);

static void
run_grow(LinCtx *lc)
{
    MemoryContext old = MemoryContextSwitchTo(lc->cxt);
    lc->run_cap = lc->run_cap == 0 ? 64 : lc->run_cap * 2;
    lc->run = lc->run ? repalloc(lc->run, lc->run_cap * sizeof(RunPos))
                      : palloc(lc->run_cap * sizeof(RunPos));
    MemoryContextSwitchTo(old);
}

static void
run_append_cp(LinCtx *lc, int32 cp)
{
    if (lc->run_n >= lc->run_cap)
        run_grow(lc);
    lc->run[lc->run_n].n = 1;
    lc->run[lc->run_n].cp[0] = cp;
    lc->run_n++;
}

/*
 * A non-negated class of at most CLASS_EXPAND_MAX characters is one run
 * position holding any of them; returns false (caller ends the run) for
 * anything larger.
 */
static bool
run_append_class(LinCtx *lc, const RegexAst *ast)
{
    const RegexClass *cs = ast->u.charclass.cs;
    int32       total = 0;
    RunPos     *p;
    int         i;

    if (ast->u.charclass.negated)
        return false;
    for (i = 0; i < cs->n_ranges; i++)
    {
        total += cs->hi[i] - cs->lo[i] + 1;
        if (total > CLASS_EXPAND_MAX)
            return false;
    }
    if (total < 1)
        return false;
    if (lc->run_n >= lc->run_cap)
        run_grow(lc);
    p = &lc->run[lc->run_n++];
    p->n = 0;
    for (i = 0; i < cs->n_ranges; i++)
    {
        int32       c;

        for (c = cs->lo[i]; c <= cs->hi[i]; c++)
            p->cp[p->n++] = c;
    }
    return true;
}

/*
 * Every trigram window of the run: a window of single characters is one
 * required trigram; one over class positions is an OR-group of all their
 * combinations, if there are at most OR_ALTS_MAX (else it is skipped).
 */
static void
run_emit(LinCtx *lc, TrigramAccum *acc)
{
    int         i;

    for (i = 0; i + 3 <= lc->run_n; i++)
    {
        const RunPos *a = &lc->run[i],
                   *b = &lc->run[i + 1],
                   *c = &lc->run[i + 2];
        int         prod = a->n * b->n * c->n;

        if (prod == 1)
        {
            int32       t[3] = {a->cp[0], b->cp[0], c->cp[0]};

            accum_add(acc, t, lc->cxt);
        }
        else if (prod <= OR_ALTS_MAX)
        {
            int32       alts[OR_ALTS_MAX][3];
            int         n = 0,
                        x, y, z;

            for (x = 0; x < a->n; x++)
                for (y = 0; y < b->n; y++)
                    for (z = 0; z < c->n; z++)
                    {
                        alts[n][0] = a->cp[x];
                        alts[n][1] = b->cp[y];
                        alts[n][2] = c->cp[z];
                        n++;
                    }
            accum_add_or(acc, alts, n, lc->cxt);
        }
    }
}

/*
 * Emit every trigram in the current literal run to the accumulator,
 * then clear the run.  Called on any break point (OPAQUE, alternation,
 * repetition-with-min=0, etc.).
 */
static void
run_flush(LinCtx *lc)
{
    run_emit(lc, lc->acc);
    lc->run_n = 0;
    lc->flushes++;
}

/*
 * Is this AST node a fixed-length, flush-free literal shape -- a literal
 * or a concat of literals?  Only these are safe to inline more than twice
 * for a fixed-count repetition: every copy adds the same number of
 * contiguous run positions and nothing inside breaks the run, so a trigram
 * window spanning copies is genuinely required.  Anything with a class,
 * alternation, ANY, or a nested repetition can change length or flush the
 * run between copies and is handled by the conservative two-copy path.
 */
static bool
rep_child_is_fixed_literal(const RegexAst *ast)
{
    if (ast == NULL)
        return false;
    switch (ast->kind)
    {
        case REGEX_AST_LITERAL:
            return true;
        case REGEX_AST_CONCAT:
            return rep_child_is_fixed_literal(ast->u.concat.left) &&
                   rep_child_is_fixed_literal(ast->u.concat.right);
        default:
            return false;
    }
}

/*
 * Exact-pieces (DNF) emission for a single contiguous run.
 *
 * The default k=0 path emits CNF: each trigram window becomes an AND
 * conjunct, and a window over class positions becomes an OR-group of the
 * window's codepoint combinations.  CNF is sound but loose for a run with
 * several class positions: 'aa[bc]c[b-d]' becomes {aab,aac} AND {abc,acc}
 * AND {bcb..ccd}, which accepts cross-window combinations no single
 * matching string needs (measured: 1026 candidates vs 465 that hold all
 * trigrams of one concrete string -- issue #2).
 *
 * When the whole pattern is ONE contiguous run (no run break -- no ANY,
 * alternation, min=0 repetition, or opaque byte) and it expands to at most
 * RUN_PIECES_MAX concrete strings, we can do better: enumerate the
 * strings, and for each emit the AND of its own contiguous trigrams as one
 * PIECES-mode piece.  A row matches iff it holds every trigram of at least
 * one string, which is exactly the DNF the pattern requires -- tighter
 * than CNF and still sound (every piece's trigrams are genuinely required
 * of that string).
 *
 * Returns true and fills *out in PIECES mode on success; false to leave
 * the caller on the CNF path (run too short, no class position so CNF is
 * already exact, or the product exceeds the cap).
 */
static bool
try_build_run_pieces(const LinCtx *lc, int32 max_cost,
                     TrigramQuery *out, MemoryContext cxt)
{
    long        prod = 1;
    bool        has_class = false;
    int         i, nwin, p;
    int        *digit;      /* mixed-radix counter over run positions */
    MemoryContext old;

    if (lc->run_n < 3)
        return false;       /* no trigram window */

    for (i = 0; i < lc->run_n; i++)
    {
        if (lc->run[i].n > 1)
            has_class = true;
        prod *= lc->run[i].n;
        if (prod > RUN_PIECES_MAX)
            return false;   /* too many concrete strings; stay CNF */
    }
    if (!has_class)
        return false;       /* a pure literal run: CNF is already exact */

    nwin = lc->run_n - 2;   /* trigrams per concrete string */
    old = MemoryContextSwitchTo(cxt);

    out->global_max_cost = max_cost;
    out->min_match_len   = 3;
    out->always_true     = false;
    out->mode            = TRIGRAM_QUERY_PIECES;
    out->n               = (int32) prod;
    out->conjuncts       = palloc((Size) prod * sizeof(TrigramConjunct));

    digit = palloc0(lc->run_n * sizeof(int));
    for (p = 0; p < prod; p++)
    {
        TrigramConjunct *piece = &out->conjuncts[p];
        int              w;

        piece->n    = nwin;
        piece->alts = palloc((Size) nwin * sizeof(TrigramDisjunct));
        for (w = 0; w < nwin; w++)
        {
            int32 t[3] = { lc->run[w].cp[digit[w]],
                           lc->run[w + 1].cp[digit[w + 1]],
                           lc->run[w + 2].cp[digit[w + 2]] };
            piece->alts[w].trigram_hash = pg_tre_hash_trigram_cp(t);
            piece->alts[w].min_offset = 0;
            piece->alts[w].max_offset = INT32_MAX;
        }
        /* increment the mixed-radix counter (least-significant = pos 0) */
        for (i = 0; i < lc->run_n; i++)
        {
            if (++digit[i] < lc->run[i].n)
                break;
            digit[i] = 0;
        }
    }

    MemoryContextSwitchTo(old);
    return true;
}

static void
lin_append_node(LinCtx *lc, const RegexAst *ast)
{
    if (ast == NULL || lc->acc->overflowed)
        return;

    /*
     * Bound recursion against the C stack: a pathologically nested
     * pattern (deeply parenthesized concat/alt/rep) would otherwise
     * recurse until the backend segfaults.  check_stack_depth() raises
     * a clean ereport before that happens.
     */
    check_stack_depth();

    switch (ast->kind)
    {
        case REGEX_AST_LITERAL:
            /*
             * Phase 3.5: append the codepoint directly to the run.
             * We support all Unicode codepoints (0x0000..0x10FFFF), not just ASCII.
             */
            run_append_cp(lc, ast->u.literal.codepoint);
            break;

        case REGEX_AST_CLASS:
            /* A small class is a position of alternatives (see run_emit). */
            if (run_append_class(lc, ast))
                break;
            pg_fallthrough;
        case REGEX_AST_ANY:
            /* Break the run: opaque byte. */
            run_flush(lc);
            break;

        case REGEX_AST_ANCHOR:
            /* Anchor doesn't consume a byte; keep the run intact.  For
             * Phase 3 we don't record anchor positions (Phase 5 does). */
            break;

        case REGEX_AST_CONCAT:
            lin_append_node(lc, ast->u.concat.left);
            lin_append_node(lc, ast->u.concat.right);
            break;

        case REGEX_AST_ALT:
        {
            /* Conservative: compute each side's required trigrams
             * separately, then intersect.  For Phase 3 simplicity we
             * only take the INTERSECTION of trigrams sets: a trigram
             * is required by the alternation iff it's required by
             * BOTH sides.  If either side has no required trigrams,
             * the alternation contributes none.
             *
             * We implement this by flushing the current run, running
             * extraction on each branch into separate accumulators,
             * intersecting, merging the intersection back into lc->acc,
             * and flushing again (so nothing from the branches leaks
             * into an outer literal run).
             */
            TrigramAccum a, b;
            int i, j;
            LinCtx lca = *lc, lcb = *lc;

            run_flush(lc);

            accum_init(&a, lc->cxt);
            lca.acc = &a;
            lca.run = NULL; lca.run_n = 0; lca.run_cap = 0;
            lin_append_node(&lca, ast->u.alt.left);
            run_emit(&lca, &a);     /* final flush for the branch */

            accum_init(&b, lc->cxt);
            lcb.acc = &b;
            lcb.run = NULL; lcb.run_n = 0; lcb.run_cap = 0;
            lin_append_node(&lcb, ast->u.alt.right);
            run_emit(&lcb, &b);
            /* (The branches' OR-groups are dropped: weaker, still sound.) */

            /* Intersection of a and b. */
            for (i = 0; i < a.n; i++)
            {
                for (j = 0; j < b.n; j++)
                {
                    if (a.tris[i][0] == b.tris[j][0] &&
                        a.tris[i][1] == b.tris[j][1] &&
                        a.tris[i][2] == b.tris[j][2])
                    {
                        accum_add(lc->acc, a.tris[i], lc->cxt);
                        break;
                    }
                }
            }
            break;
        }

        case REGEX_AST_REP:
        {
            int32 m = ast->u.rep.min_rep;

            if (m == 0)
            {
                /* Can match empty -- break the run. */
                run_flush(lc);
            }
            else
            {
                /*
                 * Guaranteed at least one occurrence.  Inline the child a
                 * bounded number of times so the literal run carries every
                 * trigram the repetition forces.
                 *
                 * For a FIXED count (max_rep == min_rep) the child occurs
                 * exactly m times in a row, so inlining up to REP_INLINE_MAX
                 * copies keeps the run contiguous and every emitted trigram
                 * is genuinely required.  Two copies were not enough: 'su{3}'
                 * inlined 'u' twice gave the run [s,u,u] and emitted only
                 * "suu", losing "uuu", so the index handed ~10x too many
                 * candidates to the recheck (issue #2).  Four copies cover a
                 * one-character child up to {4} fully and bound the run for
                 * larger counts (the windows inside the first REP_INLINE_MAX
                 * copies are still all required).
                 *
                 * For a VARIABLE count (max_rep != min_rep, e.g. b+, b{1,3})
                 * keep inlining at most two copies and, when a single
                 * one-character copy was inlined, end the run after it: a
                 * trigram must not span from before the repetition through a
                 * copy that may repeat, or 'ab+c' would demand "abc" and drop
                 * "abbc".
                 */
                int k = (ast->u.rep.max_rep == m &&
                         rep_child_is_fixed_literal(ast->u.rep.child))
                        ? (m > REP_INLINE_MAX ? REP_INLINE_MAX : m)
                        : (m > 2 ? 2 : m);
                int i;
                int before = lc->run_n;
                int flushes = lc->flushes;

                for (i = 0; i < k; i++)
                    lin_append_node(lc, ast->u.rep.child);

                /*
                 * The exact-pieces (DNF) emission enumerates the run as a
                 * product of independent positions, which is only sound when
                 * each run position really is one character of every match.
                 * A class position inlined from a repetition that a match may
                 * hold MORE times than we inlined here (a variable count, or a
                 * fixed count whose class child we inlined fewer than m times)
                 * breaks that: 'a[bc]{2,5}d' inlines [a,[bc],[bc],d] and would
                 * emit abbd|abcd|acbd|accd, yet 'abcbd' matches and equals none
                 * of them -- its trigrams come from different concrete strings.
                 * Mark the run pieces-unsafe so extraction keeps the sound CNF
                 * path, which requires each trigram window on its own.  A fully
                 * inlined fixed literal rep (k == m, class-free) stays safe.
                 */
                if ((ast->u.rep.max_rep != m || k < m) &&
                    !lc->pieces_unsafe)
                {
                    int j;

                    for (j = before; j < lc->run_n; j++)
                        if (lc->run[j].n > 1)
                        {
                            lc->pieces_unsafe = true;
                            break;
                        }
                }

                if (ast->u.rep.max_rep != m && k == 1 &&
                    lc->flushes == flushes && lc->run_n - before <= 1)
                    run_flush(lc);
            }
            break;
        }

        case REGEX_AST_APPROX:
            /* Phase 3 (k=0): treat APPROX as its child.  Phase 5 reads
             * ast->u.approx.k and weakens the contribution. */
            lin_append_node(lc, ast->u.approx.child);
            break;
    }
}

/*
 * Convert an extracted TrigramAccum into a TrigramQuery.  Each
 * trigram becomes one conjunct (AND across all), with a single
 * disjunct containing that trigram's hash (OR of size 1).
 *
 * Phase 3.5: use pg_tre_hash_trigram_cp for codepoint trigrams.
 */
static void
accum_to_query(const TrigramAccum *a, int32 max_cost, TrigramQuery *out,
               MemoryContext cxt)
{
    MemoryContext old = MemoryContextSwitchTo(cxt);
    int i;

    out->global_max_cost = max_cost;
    out->min_match_len   = 3;   /* conservative lower bound */
    out->mode            = TRIGRAM_QUERY_CNF;  /* default CNF mode */

    if (a->overflowed || a->n + a->n_ors == 0)
    {
        out->always_true = true;
        out->n = 0;
        out->conjuncts = NULL;
        MemoryContextSwitchTo(old);
        return;
    }

    out->always_true = false;
    out->n = a->n + a->n_ors;
    out->conjuncts = palloc(out->n * sizeof(TrigramConjunct));

    for (i = 0; i < a->n; i++)
    {
        TrigramConjunct *c = &out->conjuncts[i];
        c->n = 1;
        c->alts = palloc(sizeof(TrigramDisjunct));
        c->alts[0].trigram_hash = pg_tre_hash_trigram_cp(a->tris[i]);
        c->alts[0].min_offset = 0;
        c->alts[0].max_offset = INT32_MAX;
    }
    for (i = 0; i < a->n_ors; i++)
    {
        TrigramConjunct *c = &out->conjuncts[a->n + i];
        int         j;

        c->n = a->or_n[i];
        c->alts = palloc(c->n * sizeof(TrigramDisjunct));
        for (j = 0; j < c->n; j++)
        {
            c->alts[j].trigram_hash = pg_tre_hash_trigram_cp(a->or_tris[i][j]);
            c->alts[j].min_offset = 0;
            c->alts[j].max_offset = INT32_MAX;
        }
    }

    MemoryContextSwitchTo(old);
}

/*
 * Detect a required anchored leading literal and, if present, derive the
 * closed trigram-key range its first trigram must occupy.  Returns true and
 * fills lo/hi when the pattern begins with `^` (REGEX_ANCHOR_START)
 * immediately followed by >= 3 literal codepoints; those three codepoints
 * form an exact order-preserving key K, so the range is [K, K].
 *
 * We only walk the leftmost CONCAT spine and only accept LITERAL nodes, so
 * this fires exactly for patterns like `^foobar`, `^error`, and the
 * anchored-prefix form that LIKE 'foo%' lowers to.  Anything else (no
 * anchor, a class/any/rep/alt before three literals, fewer than three
 * leading literals) yields false and no SuRF range -- correctness is never
 * affected, only the opportunity to prefilter.
 *
 * Soundness: for an anchored k=0 pattern, every matching string starts with
 * these codepoints, so its first indexed trigram hashes/keys to exactly K.
 * If the index contains no trigram with key K, no row can match -> safe to
 * reject.  (At k>0 the leading bytes may be edited, so we do NOT set a range
 * there; the tiling path leaves has_surf_range false.)
 */
static bool
extract_anchored_prefix_key(const RegexAst *root, uint64 *lo, uint64 *hi)
{
    const RegexAst *node = root;
    int32       cps[3];
    int         ncp = 0;
    bool        seen_anchor = false;

    /*
     * Walk the leftmost spine.  A pattern `^abc...` parses as nested
     * CONCAT with the anchor as the deepest-left leaf, so we descend
     * left children, visiting nodes in left-to-right order via an
     * explicit stack of "pending right children".
     */
    const RegexAst *stack[64];
    int         sp = 0;

    for (;;)
    {
        if (node == NULL)
        {
            if (sp == 0)
                break;
            node = stack[--sp];
            continue;
        }

        switch (node->kind)
        {
            case REGEX_AST_CONCAT:
                /* visit left, then right */
                if (sp < 64)
                    stack[sp++] = node->u.concat.right;
                node = node->u.concat.left;
                continue;

            case REGEX_AST_ANCHOR:
                if (node->u.anchor.which == REGEX_ANCHOR_START && ncp == 0)
                    seen_anchor = true;
                else if (ncp < 3)
                    return false;   /* mid-run anchor: not a clean prefix */
                node = NULL;
                continue;

            case REGEX_AST_LITERAL:
                if (!seen_anchor)
                    return false;   /* not anchored: no hard prefix */
                if (ncp < 3)
                    cps[ncp] = node->u.literal.codepoint;
                ncp++;
                if (ncp >= 3)
                {
                    /* Got three leading literals: exact first-trigram key. */
                    uint64 k = pg_tre_trigram_key_cp(cps);

                    *lo = k;
                    *hi = k;
                    return true;
                }
                node = NULL;
                continue;

            default:
                /* Any non-literal before 3 literals breaks the prefix. */
                return false;
        }
    }
    return false;
}

bool
regex_extract_query(TreParseCtx *ctx, int32 max_cost, TrigramQuery *out)
{
    TrigramAccum acc;
    LinCtx       lc;

    memset(out, 0, sizeof(*out));

    /* Phase 5: handle k > 0 via Navarro tiling */
    if (max_cost > 0)
    {
        /* Use tiling for k > 0: partition the pattern's trigram spine
         * into k+1 tiles; at least one must match exactly.
         * Phase 5.1: tiling now includes uleven expansion per tile. */
        if (pg_tre_tile_query(ctx->root, max_cost, out, ctx->mcxt))
        {
            /* Tiling succeeded with uleven expansion */
            return true;
        }
        else
        {
            /* Tiling failed (pattern too short, no spine, etc.); fall back to always_true */
            out->always_true = true;
            out->global_max_cost = max_cost;
            out->mode = TRIGRAM_QUERY_CNF;
            return true;
        }
    }

    /* Phase 3 path: k=0 exact extraction */
    accum_init(&acc, ctx->mcxt);

    memset(&lc, 0, sizeof(lc));
    lc.cxt = ctx->mcxt;
    lc.acc = &acc;
    lc.run = NULL;
    lc.run_n = 0;
    lc.run_cap = 0;

    lin_append_node(&lc, ctx->root);

    /*
     * If the whole pattern linearized to one contiguous run (no break),
     * try the tighter exact-pieces (DNF) emission for a classful run
     * before falling back to CNF.  lc.flushes == 0 means no ANY / alt /
     * min=0 rep / opaque byte split the run, so lc.run[0..run_n) is the
     * entire required substring and PIECES is sound.  lc.pieces_unsafe
     * means a class position came from an inexactly inlined repetition, so
     * the per-string product would drop real matches -- keep CNF.
     */
    if (lc.flushes == 0 && !lc.pieces_unsafe && !acc.overflowed &&
        try_build_run_pieces(&lc, max_cost, out, ctx->mcxt))
    {
        /* Same anchored-prefix SuRF range the CNF path records: a
         * piece-able run may still begin with >= 3 leading literals
         * (e.g. 'abc[de]f'), and the range is a sound hard requirement. */
        if (max_cost == 0 && !out->always_true)
        {
            uint64 lo, hi;

            if (extract_anchored_prefix_key(ctx->root, &lo, &hi))
            {
                out->has_surf_range = true;
                out->surf_lo = lo;
                out->surf_hi = hi;
            }
        }
        return true;
    }

    /* Flush any residual literal run. */
    run_emit(&lc, &acc);

    accum_to_query(&acc, max_cost, out, ctx->mcxt);
    out->mode = TRIGRAM_QUERY_CNF;  /* k=0 uses CNF */

    /*
     * v10 SuRF prefilter: if the pattern pins an anchored >= 3-codepoint
     * leading literal, record the exact first-trigram key range so the
     * scan can reject the whole index when no such trigram exists.  Only
     * at k=0 (leading bytes are not editable).
     *
     * Never claim a range when the extraction is already always_true: the
     * recheck is then the only authority on matching, and the key range --
     * derived from raw literal codepoints with NO case folding -- may not
     * describe what the index legitimately stores.  amscan's prefilter
     * enforces this too; both sides matter, because a range that exists is
     * a range some future caller may consult.
     */
    if (max_cost == 0 && !out->always_true)
    {
        uint64  lo,
                hi;

        if (extract_anchored_prefix_key(ctx->root, &lo, &hi))
        {
            out->has_surf_range = true;
            out->surf_lo = lo;
            out->surf_hi = hi;
        }
    }

    return true;
}
