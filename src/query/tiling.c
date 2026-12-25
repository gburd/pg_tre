/*
 * src/query/tiling.c - Navarro pigeonhole k+1 tiling.
 *
 * For a pattern with min-length L and max edit cost k, partition the
 * pattern's required-trigram positions into k+1 disjoint tiles; at
 * least one tile must match exactly for the overall pattern to match
 * within cost k.  Emits an OR of per-tile conjunctions to the query
 * tree.
 *
 * Algorithm:
 *   Given a spine of n trigrams at positions p_0..p_{n-1} and budget k:
 *   1. Compute n_tiles = k + 1
 *   2. Partition spine into n_tiles roughly equal segments
 *   3. For each tile i, emit TrigramConjunct with AND of its trigrams
 *   4. Set TrigramQuery.mode = DNF (OR across tiles)
 *
 * Positional adjustment: each trigram's min_offset / max_offset is
 * widened by +/- k to account for insertions/deletions shifting positions.
 */

#include "postgres.h"

#include "miscadmin.h"
#include "utils/memutils.h"

#include "pg_tre/hash.h"
#include "pg_tre/pg_tre.h"
#include "pg_tre/regex_ast.h"
#include "pg_tre/tiling.h"
#include "pg_tre/uleven.h"
#include "pg_tre/tre_match.h"

/*
 * A spine entry: one trigram at a specific pattern offset.
 */
typedef struct SpineEntry
{
    int32  trigram[3];   /* codepoints, not bytes (UTF-8 aware) */
    int32  pattern_offset;
} SpineEntry;

/*
 * Linearize an AST into a codepoint string of literal characters,
 * tracking positions.  Returns the number of codepoints written.
 * Non-literal nodes (ANY, CLASS, etc.) are treated as opaque breaks.
 *
 * This is a helper for extracting the trigram spine from literal runs.
 * All Unicode codepoints (0x0000..0x10FFFF) are accumulated so the
 * spine trigrams hash identically to how ambuild hashed them
 * (pg_tre_hash_trigram_cp over codepoints), not as raw UTF-8 bytes.
 */
static int
linearize_literals(const RegexAst *ast, int32 *buf, int buf_cap, int *pos)
{
    int n = 0;

    if (ast == NULL)
        return 0;

    /*
     * Bound recursion against the C stack.  The k>0 (tiling)
     * extraction path reaches this walker directly, without the
     * check_stack_depth() that guards the k=0 extractor
     * (lin_append_node, extract.c), so a pathologically long or
     * deeply nested literal concat would otherwise recurse until
     * the backend overflows its stack and crashes.
     */
    check_stack_depth();

    switch (ast->kind)
    {
        case REGEX_AST_LITERAL:
        {
            int32 cp = ast->u.literal.codepoint;
            if (cp >= 0)
            {
                if (n >= buf_cap)
                    return -1;
                buf[n++] = cp;
                (*pos)++;
            }
            break;
        }

        case REGEX_AST_CONCAT:
        {
            int n_left = linearize_literals(ast->u.concat.left, buf, buf_cap, pos);
            if (n_left < 0)
                return -1;
            n += n_left;

            int n_right = linearize_literals(ast->u.concat.right, &buf[n], buf_cap - n, pos);
            if (n_right < 0)
                return -1;
            n += n_right;
            break;
        }

        case REGEX_AST_ANCHOR:
            /* Zero-width: does not separate characters. */
            break;

        default:
            /*
             * Any other node (ANY, CLASS, REP, ALT, APPROX) stands for
             * text the spine cannot see, so it must END the literal run.
             * Before 4.3.0 this case simply contributed nothing and the
             * literals on both sides were glued together: 'xq.zw' gave the
             * spine "xqzw" (trigrams xqz, qzw) that no matching row
             * contains.  At k>=1 the byte-space neighbourhood happened to
             * paper over it for ASCII, so only non-ASCII rows were lost.
             */
            if (n >= buf_cap)
                return -1;
            buf[n++] = -1;          /* run separator */
            break;
    }

    return n;
}

/*
 * Extract the spine more carefully: walk the AST, accumulate literal runs,
 * emit trigrams from each run >= 3 bytes.
 */
static int
extract_spine_from_ast(const RegexAst *ast, SpineEntry *out, int max_out,
                       MemoryContext cxt)
{
    int32 buf[1024];
    int buf_len, i, n = 0;
    int32 pos = 0;

    buf_len = linearize_literals(ast, buf, 1024, &pos);
    if (buf_len < 0)
        return -1;

    /* Extract codepoint trigrams from within each literal run. */
    for (i = 0; i + 3 <= buf_len; i++)
    {
        if (buf[i] < 0 || buf[i + 1] < 0 || buf[i + 2] < 0)
            continue;               /* would straddle a run break */
        if (n >= max_out)
            return -1;
        out[n].trigram[0] = buf[i];
        out[n].trigram[1] = buf[i + 1];
        out[n].trigram[2] = buf[i + 2];
        out[n].pattern_offset = i;
        n++;
    }

    return n;
}

/*
 * Tile a trigram spine into k+1 groups.  Each tile receives roughly
 * spine_n / (k+1) trigrams.  Returns the tiled TrigramQuery in DNF mode.
 *
 * Phase 5.1: After tiling, expand each trigram with universal Levenshtein
 * for k=1 or k=2 (per-tile edit budget = 1, following Navarro's argument).
 */
static bool
pg_tre_tile_spine(const SpineEntry *spine, int spine_n, int32 k,
                  TrigramQuery *out, MemoryContext cxt)
{
    MemoryContext old = MemoryContextSwitchTo(cxt);
    int n_tiles, tile_size, i, t;
    /* Per-tile edit budget: typically 1 regardless of global k, but we'll
     * use min(k, 2) since uleven only supports k <= 2 */
    int32 tile_k = (k > 2) ? 2 : k;

    if (spine_n <= 0 || k < 0)
    {
        out->always_true = true;
        out->mode = TRIGRAM_QUERY_CNF;
        MemoryContextSwitchTo(old);
        return false;
    }

    /*
     * Soundness.  amscan evaluates a tiled (DNF) query as the UNION of every
     * alternative of every tile, so the filter is sound iff every text
     * within k edits of the pattern contains at least one alternative.  An
     * all-ASCII trigram is expanded to its full edit-neighbourhood (radius
     * tile_k) by uleven, which is what made short ASCII patterns work; a
     * trigram with any non-ASCII character is emitted EXACT only.  One edit
     * destroys at most the 3 trigrams that overlap its position (runs are
     * separated, so it cannot reach two runs), hence k edits leave at least
     * one spine trigram intact -- present exactly -- iff spine_n > 3k.
     * Without that, 'xqΩzw' at k=1 (3 trigrams, all containing Ω) lost every
     * row in which Ω was edited.  When the exact-only argument is needed and
     * does not hold, give up on filtering: lossy bitmap, recheck decides.
     */
    /*
     * The ASCII neighbourhood is complete only over characters <= 0xFF
     * (uleven substitutes and inserts BYTES).  Whenever the text can hold a
     * character above that -- any multibyte database encoding, UTF-8
     * included (Ω is U+03A9) -- an edit that replaces or inserts one is
     * outside the neighbourhood too, and the same "one exact trigram must
     * survive" argument is what keeps the filter sound.  Single-byte
     * encodings (LATIN1, KOI8R, ...) keep the full neighbourhood.
     */
    {
        bool    any_exact_only = (pg_tre_db_max_char_len() > 1);

        for (i = 0; i < spine_n && !any_exact_only; i++)
            any_exact_only = (spine[i].trigram[0] > 0x7F ||
                              spine[i].trigram[1] > 0x7F ||
                              spine[i].trigram[2] > 0x7F);
        if (any_exact_only && spine_n <= 3 * k)
        {
            out->always_true = true;
            out->mode = TRIGRAM_QUERY_CNF;
            MemoryContextSwitchTo(old);
            return false;
        }
    }

    n_tiles = k + 1;
    if (n_tiles > spine_n)
    {
        /* More tiles than trigrams; some tiles will be empty.
         * Treat as always_true since we can't guarantee any tile matches. */
        out->always_true = true;
        out->mode = TRIGRAM_QUERY_CNF;
        MemoryContextSwitchTo(old);
        return false;
    }

    tile_size = (spine_n + n_tiles - 1) / n_tiles;  /* ceiling division */

    out->n = n_tiles;
    out->conjuncts = palloc0(n_tiles * sizeof(TrigramConjunct));
    out->mode = TRIGRAM_QUERY_DNF;
    out->always_true = false;
    out->global_max_cost = k;
    out->min_match_len = 3;  /* conservative */

    for (t = 0; t < n_tiles; t++)
    {
        int tile_start = t * tile_size;
        int tile_end = tile_start + tile_size;
        if (tile_end > spine_n)
            tile_end = spine_n;

        int tile_len = tile_end - tile_start;
        if (tile_len <= 0)
            continue;

        /* Phase 5.1: Expand each trigram in this tile with uleven if k > 0.
         * For k=0, no expansion needed (exact match). */
        if (tile_k > 0)
        {
            /* Allocate temporary buffer for expanded trigrams.
             * Each trigram can expand to ~hundreds (k=1) or thousands (k=2). */
            int32 expanded[4096][3];
            int total_alts = 0;

            /* First pass: count total alternatives after expansion */
            for (i = 0; i < tile_len; i++)
            {
                const SpineEntry *e = &spine[tile_start + i];
                int n_expanded = pg_tre_uleven_expand_cp(e->trigram, tile_k,
                                                     expanded, 4096);
                if (n_expanded < 0)
                {
                    /* Expansion overflowed; fall back to always_true */
                    out->always_true = true;
                    out->mode = TRIGRAM_QUERY_CNF;
                    MemoryContextSwitchTo(old);
                    return false;
                }

                if (total_alts + n_expanded > pg_tre_max_extraction_fanout)
                {
                    /* Fanout cap exceeded; fall back to always_true */
                    out->always_true = true;
                    out->mode = TRIGRAM_QUERY_CNF;
                    MemoryContextSwitchTo(old);
                    return false;
                }

                total_alts += n_expanded;
            }

            /* Allocate disjunct array for this tile */
            out->conjuncts[t].n = total_alts;
            out->conjuncts[t].alts = palloc(total_alts * sizeof(TrigramDisjunct));

            /* Second pass: populate disjuncts with expanded trigrams */
            int alt_idx = 0;
            for (i = 0; i < tile_len; i++)
            {
                const SpineEntry *e = &spine[tile_start + i];
                int n_expanded = pg_tre_uleven_expand_cp(e->trigram, tile_k,
                                                     expanded, 4096);
                int j;

                for (j = 0; j < n_expanded; j++)
                {
                    TrigramDisjunct *d = &out->conjuncts[t].alts[alt_idx++];
                    d->trigram_hash = pg_tre_hash_trigram_cp(expanded[j]);
                    /* Widen position range by +/- k for edit distance tolerance */
                    d->min_offset = (e->pattern_offset > k) ? (e->pattern_offset - k) : 0;
                    d->max_offset = e->pattern_offset + k;
                }
            }
        }
        else
        {
            /* k=0: no expansion, just hash the original trigrams */
            out->conjuncts[t].n = tile_len;
            out->conjuncts[t].alts = palloc(tile_len * sizeof(TrigramDisjunct));

            for (i = 0; i < tile_len; i++)
            {
                const SpineEntry *e = &spine[tile_start + i];
                TrigramDisjunct *d = &out->conjuncts[t].alts[i];

                d->trigram_hash = pg_tre_hash_trigram_cp(e->trigram);
                d->min_offset = e->pattern_offset;
                d->max_offset = e->pattern_offset;
            }
        }
    }

    MemoryContextSwitchTo(old);
    return true;
}

/*
 * Exact-piece tiling (Navarro's pigeonhole on pieces, not trigrams).
 *
 * Cut the pattern's literal runs into k+1 disjoint pieces of >= 3
 * characters.  A text within k edits of a pattern match is that match
 * with at most k edits applied, and each edit touches at most one piece
 * (an insertion between two pieces touches none), so at least one piece
 * survives intact -- contiguous, in the text.  The filter is therefore
 * the OR, over pieces, of the AND of each piece's trigrams: exact
 * trigrams only, sound in every encoding and for any edit costs (the
 * matcher caps the number of edits at max_cost), and far more selective
 * than unioning every trigram's edit neighbourhood -- which in a
 * multibyte database had to cover nothing short of the whole table.
 *
 * Returns false (caller falls back) when the runs cannot give k+1
 * pieces of three characters.
 */
static bool
tile_pieces(const RegexAst *ast, int32 k, TrigramQuery *out, MemoryContext cxt)
{
    int32       buf[1024];
    int32       pos = 0;
    int         n;
    int         run_start[512], run_len[512];
    int         n_runs = 0;
    int         pieces[512];        /* pieces per run */
    int         want = k + 1;
    int         i, r, t;
    MemoryContext old;

    if (k < 1 || k > 64)
        return false;
    n = linearize_literals(ast, buf, 1024, &pos);
    if (n < 0)
        return false;

    /* Literal runs (>= 3 characters) between separators. */
    for (i = 0; i < n;)
    {
        int         j = i;

        while (j < n && buf[j] >= 0)
            j++;
        if (j - i >= 3)
        {
            if (n_runs >= 512)
                return false;
            run_start[n_runs] = i;
            run_len[n_runs] = j - i;
            pieces[n_runs] = 0;
            n_runs++;
        }
        i = j + 1;
    }

    /*
     * Hand out k+1 pieces, each time to the run whose pieces would stay
     * longest (largest len / (pieces+1)), so the shortest piece -- the
     * one that bounds selectivity -- is as long as possible.
     */
    for (t = 0; t < want; t++)
    {
        int         best = -1;
        double      best_len = 0;

        for (r = 0; r < n_runs; r++)
        {
            double      l = (double) run_len[r] / (pieces[r] + 1);

            if (l >= 3.0 && l > best_len)
            {
                best = r;
                best_len = l;
            }
        }
        if (best < 0)
            return false;
        pieces[best]++;
    }

    old = MemoryContextSwitchTo(cxt);
    out->n = 0;
    out->conjuncts = palloc0(want * sizeof(TrigramConjunct));
    out->mode = TRIGRAM_QUERY_PIECES;
    out->always_true = false;
    out->global_max_cost = k;
    out->min_match_len = 3;

    for (r = 0; r < n_runs; r++)
    {
        int         p;

        for (p = 0; p < pieces[r]; p++)
        {
            /* Even split of the run; every piece >= 3 by construction. */
            int         a = run_start[r] + (run_len[r] * p) / pieces[r];
            int         b = run_start[r] + (run_len[r] * (p + 1)) / pieces[r];
            TrigramConjunct *c = &out->conjuncts[out->n++];
            int         j;

            c->n = b - a - 2;
            c->alts = palloc(c->n * sizeof(TrigramDisjunct));
            for (j = 0; j < c->n; j++)
            {
                c->alts[j].trigram_hash = pg_tre_hash_trigram_cp(&buf[a + j]);
                c->alts[j].min_offset = 0;
                c->alts[j].max_offset = INT32_MAX;
            }
        }
    }
    Assert(out->n == want);
    MemoryContextSwitchTo(old);
    return true;
}

/*
 * Public entry point: given an AST and edit budget k, build the k>0
 * filter: exact pieces when the pattern is long enough, else the
 * trigram-neighbourhood tiling below.
 */
bool
pg_tre_tile_query(const RegexAst *ast, int32 k, TrigramQuery *out,
                  MemoryContext cxt)
{
    SpineEntry spine[1024];
    int spine_n;

    if (tile_pieces(ast, k, out, cxt))
        return true;

    spine_n = extract_spine_from_ast(ast, spine, 1024, cxt);
    if (spine_n < 0)
    {
        out->always_true = true;
        out->mode = TRIGRAM_QUERY_CNF;
        return false;
    }

    return pg_tre_tile_spine(spine, spine_n, k, out, cxt);
}
