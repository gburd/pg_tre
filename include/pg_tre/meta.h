/*
 * include/pg_tre/meta.h - meta page access.
 */

#ifndef PG_TRE_META_H
#define PG_TRE_META_H

#include "postgres.h"
#include "storage/block.h"
#include "common/relpath.h"
#include "utils/rel.h"

#include "pg_tre/page.h"

/*
 * Initialize a freshly-extended meta page with default field values.
 * Caller holds the exclusive buffer lock on the meta page.
 */
extern void pg_tre_meta_init(Page page);

/*
 * Read the meta page with shared lock, copy its contents into *out,
 * release the lock and return.  Short-lived -- callers that need to
 * re-read must call again rather than caching the result across
 * buffer-lock release.
 */
extern void pg_tre_meta_read(Relation index, PgTreMetaPageData *out);

/*
 * How this index packs heap TIDs (meta.tid_packing), cached per relation.
 * pg_tre_tid_packing_set primes the cache; only the meta-page writer calls it.
 */
extern PgTreTidPacking pg_tre_tid_packing(Relation index);
extern void pg_tre_tid_packing_set(Relation index, PgTreTidPacking packing);

/*
 * Size of the bloom in each pre-3.0 payload entry of this index.  It was a
 * setting (pg_tre.bloom_tuple_bits) in the releases that wrote payloads.
 */
extern Size pg_tre_payload_bloom_bytes(Relation index);

/*
 * Build an empty index: meta page (block 0) only.  Invoked by
 * ambuildempty.  Emits WAL record a generic WAL record if the index
 * is WAL-logged (standard nbtree pattern).
 */
extern void pg_tre_build_empty(Relation index);

/*
 * Same as pg_tre_build_empty but populates the named fork.  Used by
 * pg_tre_ambuildempty to set up the init fork for UNLOGGED indexes:
 * the init fork is the WAL-logged template that gets copied to the
 * main fork during crash recovery.  WAL logging fires unconditionally
 * for INIT_FORKNUM regardless of RelationNeedsWAL, since the init
 * fork must be replayable even on UNLOGGED indexes.
 */
extern void pg_tre_build_empty_fork(Relation index, ForkNumber forknum);

/*
 * Update the meta page's root pointers and stats.  Used by ambuild
 * after bulk-loading the upper and range trees.
 */
extern void pg_tre_meta_set_roots(Relation index, BlockNumber root_upper,
                                  BlockNumber root_range, uint64 n_trigrams,
                                  uint64 n_tuples_indexed);

/* v10: record the SuRF filter root (or InvalidBlockNumber for none). */
extern void pg_tre_meta_set_surf(Relation index, BlockNumber root_surf,
                                 uint32 surf_n_keys);

/*
 * Planner selectivity estimate for a lowered TrigramQuery against an
 * open pg_tre index (Phase A / A3).  Uses real per-trigram posting
 * cardinalities read from the index.  Declared with opaque struct
 * pointers to avoid pulling regex_ast.h into every meta.h consumer.
 */
struct TrigramQuery;
extern double pg_tre_estimate_trigram_selectivity(Relation index,
                                                  struct TrigramQuery *q,
                                                  PgTreMetaPageData *meta);

#endif /* PG_TRE_META_H */
