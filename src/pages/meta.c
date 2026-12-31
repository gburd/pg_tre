/*
 * src/pages/meta.c - meta page reader/writer.
 *
 * Meta page is always block 0 of the index.  It carries format
 * version, tree roots, pending-list pointers, and index-wide stats.
 * The layout is declared in include/pg_tre/page.h and serialized
 * byte-exactly; no host-endian conversion is performed.
 */

#include "postgres.h"

#include "access/xact.h"
#include "access/xlog.h"
#include "access/generic_xlog.h"
#include "access/xloginsert.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "storage/lockdefs.h"
#include "access/heapam.h"
#include "access/relation.h"
#include "access/tableam.h"
#include "utils/elog.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include "pg_tre/buffer.h"
#include "pg_tre/meta.h"
#include "pg_tre/page.h"
#include "pg_tre/pg_tre.h"

void
pg_tre_meta_init(Page page)
{
    PgTreMetaPage meta;

    pg_tre_page_init(page, BLCKSZ, PG_TRE_PAGE_META);

    meta = PgTreMetaPageGet(page);
    memset(meta, 0, sizeof(*meta));

    meta->magic              = PG_TRE_META_MAGIC;
    meta->format_version     = PG_TRE_FORMAT_VERSION_LATEST;
    meta->min_page_format_version = PG_TRE_FORMAT_VERSION_LATEST;
    meta->q                  = 3;
    meta->tri_encoding       = 0;                /* byte trigrams for now */
    meta->bloom_range_m_bits = (uint32) PG_TRE_BLOOM_TUPLE_BITS * 16;
    meta->bloom_range_k      = 7;
    meta->bloom_tuple_m_bits = (uint16) PG_TRE_BLOOM_TUPLE_BITS;
    meta->bloom_tuple_k      = 5;

    meta->root_upper         = InvalidBlockNumber;
    meta->root_range         = InvalidBlockNumber;
    meta->pending_head       = InvalidBlockNumber;
    meta->pending_tail       = InvalidBlockNumber;
    meta->pending_n_entries  = 0;
    meta->stats_blk          = InvalidBlockNumber;
    meta->n_trigrams         = 0;
    meta->n_tuples_indexed   = 0;
    meta->created_xid        = GetCurrentTransactionIdIfAny();

    /*
     * Phase B1 (v7) run catalog: a fresh index has one implicit run
     * rooted at root_upper/root_range, so there is no catalog page.
     * Stamp the fields explicitly (rather than rely on read-time
     * normalization) so the on-disk page is self-describing.
     */
    meta->next_run_id        = 1;
    meta->run_catalog_head   = InvalidBlockNumber;
    meta->n_runs             = 0;
    meta->max_levels         = 7;

    /*
     * Blocker 2 deferred page-free log: a fresh index has no logged
     * pages.  Stamp explicitly so the on-disk page is self-describing.
     */
    meta->free_log_head      = InvalidBlockNumber;
    meta->_pad_free_log      = 0;

    /*
     * v10 SuRF filter: a fresh index has none until the build writes it.
     * Stamp InvalidBlockNumber explicitly; a pre-v10 page has zero here,
     * normalized to InvalidBlockNumber on read -> "no SuRF".
     */
    meta->root_surf          = InvalidBlockNumber;
    meta->surf_n_keys        = 0;
    meta->surf_complete      = 0;

    /* pg_tre_build_empty_fork overwrites this with the index's packing. */
    meta->tid_packing        = PG_TRE_TID_LEGACY;

    /*
     * Place the lower/upper pointers past the meta struct so PageAddItem
     * (which we don't use on this page, but which PageInit expects to be
     * valid) remains self-consistent.
     */
    ((PageHeader) page)->pd_lower =
        ((char *) meta - (char *) page) + sizeof(*meta);
}

void
pg_tre_meta_read(Relation index, PgTreMetaPageData *out)
{
    Buffer buf = pg_tre_read(index, PG_TRE_META_BLKNO, PG_TRE_PAGE_META,
                             BUFFER_LOCK_SHARE);
    Page   page = BufferGetPage(buf);
    PgTreMetaPage meta = PgTreMetaPageGet(page);

    memcpy(out, meta, sizeof(*meta));

    if (out->magic != PG_TRE_META_MAGIC)
    {
        UnlockReleaseBuffer(buf);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_tre: meta page magic mismatch (got 0x%08X)",
                        out->magic)));
    }

    /*
     * Indexes built on 1.3.x and earlier left this slot zero in the
     * reserved[] tail.  Treat zero as "unknown, assume index-level
     * format_version".  pg_tre_upgrade_index() will set it explicitly
     * after a sweep.
     */
    if (out->min_page_format_version == 0)
        out->min_page_format_version = out->format_version;

    /*
     * Phase B1 (v7) run catalog.  A pre-v7 (v6) meta page left these
     * fields zero in the former reserved[] tail.  Normalize a v6 (or
     * un-initialized v7) page to the single-implicit-run state:
     * run_catalog_head = InvalidBlockNumber (NOT 0, which is a valid
     * block), n_runs = 0 (meaning "one implicit run rooted at
     * root_upper/root_range"), and a default Hanoi cap.  next_run_id
     * starts at 1 so the first real flushed run gets a nonzero id.
     */
    if (out->n_runs == 0 && out->run_catalog_head == 0)
        out->run_catalog_head = InvalidBlockNumber;
    if (out->max_levels == 0)
        out->max_levels = 7;
    if (out->next_run_id == 0)
        out->next_run_id = 1;

    /*
     * Blocker 2 free log.  An index built before this feature left this
     * slot zero in the former reserved[] tail; 0 is a valid block
     * number, so we cannot distinguish "head is block 0" from "unset".
     * Block 0 is always the meta page and can never be a free-log page,
     * so a zero here unambiguously means "no free log" ->
     * InvalidBlockNumber.
     */
    if (out->free_log_head == 0)
        out->free_log_head = InvalidBlockNumber;

    /*
     * v10 SuRF root.  Pre-v10 pages have zero here; block 0 is the meta
     * page and can never be a SuRF page, so zero means "no SuRF filter".
     */
    if (out->root_surf == 0)
        out->root_surf = InvalidBlockNumber;

    UnlockReleaseBuffer(buf);
}

void
pg_tre_build_empty(Relation index)
{
    pg_tre_build_empty_fork(index, MAIN_FORKNUM);
}

/*
 * Per-index cache, in rd_amcache, of meta page fields that are fixed for the
 * life of a relfilenode.  A new relfilenode means a relcache rebuild, which
 * frees rd_amcache.
 */
typedef struct PgTreAmCache
{
    PgTreTidPacking tid_packing;
    uint16      bloom_tuple_bits;
} PgTreAmCache;

void
pg_tre_tid_packing_set(Relation index, PgTreTidPacking packing)
{
    if (index->rd_amcache == NULL)
        index->rd_amcache = MemoryContextAllocZero(index->rd_indexcxt,
                                                   sizeof(PgTreAmCache));
    ((PgTreAmCache *) index->rd_amcache)->tid_packing = packing;
    ((PgTreAmCache *) index->rd_amcache)->bloom_tuple_bits =
        PG_TRE_BLOOM_TUPLE_BITS;
}

PgTreTidPacking
pg_tre_tid_packing(Relation index)
{
    if (index->rd_amcache == NULL)
    {
        /*
         * Read the field from a pinned meta page WITHOUT the content lock.
         * A relcache invalidation can drop rd_amcache whenever this backend
         * takes a heavyweight lock, so the miss can happen while the caller
         * holds the meta buffer exclusively (a pending-list append, a
         * merge); a shared LockBuffer there would wait on our own LWLock
         * forever.  It is safe because tid_packing (like magic) is written
         * once, when the relfilenode is created, and never changes: every
         * later rewrite of the meta page stores the same bytes there.
         */
        Buffer      buf = ReadBuffer(index, PG_TRE_META_BLKNO);
        PgTreMetaPage meta = PgTreMetaPageGet(BufferGetPage(buf));
        uint32      magic = meta->magic;
        uint32      packing = meta->tid_packing;
        uint16      bloom_bits = meta->bloom_tuple_m_bits;

        ReleaseBuffer(buf);
        if (magic != PG_TRE_META_MAGIC)
            ereport(ERROR,
                    (errcode(ERRCODE_INDEX_CORRUPTED),
                     errmsg("pg_tre: meta page magic mismatch (got 0x%08X) in index \"%s\"",
                            magic, RelationGetRelationName(index))));
        if (packing != PG_TRE_TID_LEGACY && packing != PG_TRE_TID_DENSE)
            ereport(ERROR,
                    (errcode(ERRCODE_INDEX_CORRUPTED),
                     errmsg("pg_tre: unknown TID packing %u in index \"%s\"",
                            packing, RelationGetRelationName(index)),
                     errhint("REINDEX the index.")));
        pg_tre_tid_packing_set(index, (PgTreTidPacking) packing);
        ((PgTreAmCache *) index->rd_amcache)->bloom_tuple_bits = bloom_bits;
    }
    return ((PgTreAmCache *) index->rd_amcache)->tid_packing;
}

Size
pg_tre_payload_bloom_bytes(Relation index)
{
    (void) pg_tre_tid_packing(index);   /* fills the cache */
    return (((PgTreAmCache *) index->rd_amcache)->bloom_tuple_bits + 7) / 8;
}

/*
 * The packing a new index on this table gets: dense for the heap access
 * method, whose offsets never exceed MaxHeapTuplesPerPage; legacy for any
 * other table AM, which may use the whole 16-bit offset range, or when
 * pg_tre.build_legacy_tid_packing asks for it (tests).
 */
static PgTreTidPacking
packing_for_new_index(Relation index)
{
    Relation    heap;
    bool        is_heap;

    if (pg_tre_build_legacy_tids)
        return PG_TRE_TID_LEGACY;
    heap = relation_open(index->rd_index->indrelid, NoLock);
    is_heap = (heap->rd_tableam == GetHeapamTableAmRoutine());
    relation_close(heap, NoLock);
    return is_heap ? PG_TRE_TID_DENSE : PG_TRE_TID_LEGACY;
}

void
pg_tre_build_empty_fork(Relation index, ForkNumber forknum)
{
    Buffer metabuf;
    Page   metapage;
    PgTreTidPacking packing = packing_for_new_index(index);

    /* Allocate block 0 as the meta page in the requested fork. */
    metabuf = pg_tre_extend_fork(index, forknum, PG_TRE_PAGE_META);
    Assert(BufferGetBlockNumber(metabuf) == PG_TRE_META_BLKNO);

    {
        GenericXLogState *state;

        /*
         * Always Finish, never Abort.  GenericXLogAbort DISCARDS the scratch
         * page, so aborting here threw the pg_tre_meta_init() away and left
         * an all-zero meta page -- "meta page magic mismatch (got
         * 0x00000000)" on first read.  That is exactly what happened on
         * temp/unlogged indexes while this was gated on wal_log.
         *
         * Finishing unconditionally is correct: GenericXLogFinish applies the
         * change to the buffer and marks it dirty in every case, and emits no
         * WAL record when the relation does not need one.
         */
        state = GenericXLogStart(index);
        metapage = GenericXLogRegisterBuffer(state, metabuf,
                                             GENERIC_XLOG_FULL_IMAGE);
        pg_tre_meta_init(metapage);
        PgTreMetaPageGet(metapage)->tid_packing = packing;
        GenericXLogFinish(state);
    }

    /*
     * The init fork of an UNLOGGED index is the template crash recovery
     * copies over the main fork, so it must be WAL-logged -- and
     * GenericXLogFinish just skipped that, because RelationNeedsWAL() is
     * false for an UNLOGGED relation, whatever the fork.  Until 4.4.0 the
     * init fork's meta page therefore reached disk only at the next
     * checkpoint: a crash before it left a zeroed template, and every
     * query on the reset index failed "meta page magic mismatch (got
     * 0x00000000)" (an INSERT hung on its own meta-page lock).  Log the
     * page as GIN's ginbuildempty does; the buffer manager treats
     * init-fork buffers as permanent, so a checkpoint writes it too.
     */
    if (forknum == INIT_FORKNUM)
    {
        START_CRIT_SECTION();
        log_newpage_buffer(metabuf, true);
        END_CRIT_SECTION();
    }

    UnlockReleaseBuffer(metabuf);

    /*
     * This relfilenode is new (CREATE INDEX, REINDEX, an UNLOGGED init
     * fork), so anything cached for the relation describes the old one: a
     * REINDEX of a legacy index runs in the same command as the lookups
     * that cached "legacy".  Prime the cache with what was just written.
     */
    pg_tre_tid_packing_set(index, packing);
}

void
pg_tre_meta_set_roots(Relation index, BlockNumber root_upper,
                      BlockNumber root_range, uint64 n_trigrams,
                      uint64 n_tuples_indexed)
{
    Buffer metabuf;
    Page   metapage;
    PgTreMetaPage meta;
    GenericXLogState *state;

    metabuf = pg_tre_read(index, PG_TRE_META_BLKNO, PG_TRE_PAGE_META,
                          BUFFER_LOCK_EXCLUSIVE);

    state = GenericXLogStart(index);
    metapage = GenericXLogRegisterBuffer(state, metabuf, 0);
    meta = PgTreMetaPageGet(metapage);

    /* Update tree roots and stats. */
    meta->root_upper = root_upper;
    meta->root_range = root_range;
    meta->n_trigrams = n_trigrams;
    meta->n_tuples_indexed = n_tuples_indexed;

    GenericXLogFinish(state);

    UnlockReleaseBuffer(metabuf);
}

void
pg_tre_meta_set_surf(Relation index, BlockNumber root_surf, uint32 surf_n_keys)
{
    Buffer metabuf;
    Page   metapage;
    PgTreMetaPage meta;
    GenericXLogState *state;

    metabuf = pg_tre_read(index, PG_TRE_META_BLKNO, PG_TRE_PAGE_META,
                          BUFFER_LOCK_EXCLUSIVE);

    /*
     * Generic WAL: GenericXLogRegisterBuffer hands back a scratch copy of
     * the page; every modification must target THAT pointer, not
     * BufferGetPage(metabuf).  GenericXLogFinish then computes the delta,
     * enters its own critical section, marks the buffer dirty and sets the
     * LSN -- so the explicit START_CRIT_SECTION / MarkBufferDirty /
     * PageSetLSN this replaced are all gone.
     */
    state = GenericXLogStart(index);
    metapage = GenericXLogRegisterBuffer(state, metabuf, 0);
    meta = PgTreMetaPageGet(metapage);

    meta->root_surf = root_surf;
    meta->surf_n_keys = surf_n_keys;
    /* Only ambuild calls this, with every key of the index. */
    meta->surf_complete = BlockNumberIsValid(root_surf) ? 1 : 0;

    GenericXLogFinish(state);

    UnlockReleaseBuffer(metabuf);
}
