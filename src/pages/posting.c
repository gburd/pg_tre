/*
 * src/pages/posting.c - posting-tree read/write implementation.
 *
 * A trigram's posting is a sparsemap over packed heap TIDs.  The builder
 * accumulates TIDs and, on finish(), stores the encoded sparsemap one of
 * three ways: inline in the upper-tree entry (<= PG_TRE_INLINE_POSTING_MAX
 * bytes), in a slot of a shared coalesced page, or in a chain of posting
 * leaves linked by right_link -- one leaf when it fits a page, else
 * slices of at most a page each (the multi-leaf path).  Readers
 * (materialize, scan_begin/next) follow the same three forms.
 */

#include "postgres.h"

#include <inttypes.h>
#include <limits.h>
#include <string.h>

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/transam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xloginsert.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "storage/indexfsm.h"
#include "storage/lockdefs.h"
#include "utils/elog.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#include "pg_tre/buffer.h"
#include "pg_tre/coalesced.h"
#include "pg_tre/meta.h"
#include "pg_tre/page.h"
#include "pg_tre/posting.h"
#include "pg_tre/pg_tre.h"
#include "pg_tre/run_catalog.h"
#include "pg_tre/sparsemap.h"

/* Usable bytes per posting leaf for the sparsemap blob. */
static inline Size
posting_leaf_budget(void)
{
    return BLCKSZ
         - MAXALIGN(SizeOfPageHeaderData)
         - MAXALIGN(sizeof(PgTrePostingLeafHeader))
         - MAXALIGN(sizeof(PageTreOpaqueData));
}

/*
 * Validate a posting-leaf header's self-describing size/offset fields
 * against the physical page budget.  A corrupt or truncated page (e.g.
 * after a torn write or hostile input) could otherwise drive memcpy /
 * sparsemap walks past the end of the buffer.  Returns true if the
 * header is internally consistent and all regions fit within the page.
 *
 * Layout invariants (see page.h):
 *   header end  = MAXALIGN(SizeOfPageHeaderData) + MAXALIGN(sizeof(hdr))
 *   sparsemap   occupies [header_end, header_end + sparsemap_bytes)
 *   payload     occupies [payload_offset, payload_offset + payload_bytes)
 *   everything  must stay below BLCKSZ - MAXALIGN(sizeof(PageTreOpaqueData))
 */
/*
 * Every serialized sparsemap is at least its 8-byte header (the empty map
 * is exactly 8), and pg_tre stores lengths straight from sm_get_size().
 * A shorter stored length can only be page corruption -- and must be
 * caught BEFORE the map is opened: sparsemap reads the 8-byte
 * header unconditionally, so a 1..7-byte buffer is over-read, and for a
 * stored length 0 the library would trust a header the page never held
 * (found while qualifying sparsemap 5.8.1; present in every version).
 */
#define PG_TRE_SM_MIN_BYTES 8

static inline void
posting_check_sm_len(Size n, const char *what, BlockNumber blk)
{
    if (n < PG_TRE_SM_MIN_BYTES)
        ereport(ERROR,
                (errcode(ERRCODE_DATA_CORRUPTED),
                 errmsg("pg_tre: corrupt %s sparsemap length %zu",
                        what, (size_t) n),
                 BlockNumberIsValid(blk) ? errdetail("Posting leaf block %u.", blk) : 0,
                 errhint("REINDEX the index to rebuild it.")));
}

/*
 * Open a stored sparsemap as a private, library-owned copy.  Returns NULL
 * when the bytes are not a valid map; the caller reports the corruption.
 *
 * sparsemap 5.10.0 rewrites shapes its releases up to 5.2.0 could write
 * (pg_tre <= 3.2.1 vendored them) into the current form on load, which can
 * shrink the stream: so sm_get_size() may differ from the stored length.
 * A size mismatch over a byte-identical prefix means no rewrite happened,
 * so the stored length runs past the map (or its chunk count was lowered):
 * corrupt.  A truncated or inflated stream already fails sm_open_copy(),
 * but only with no slack: sparsemap walks the slack too, and would take its
 * zeros for the cut-off payload words and rewrite them as a legacy shape.
 */
static sm_t *
posting_open_stored_sm(const uint8 *bytes, Size n)
{
    sm_t   *sm = sm_open_copy(bytes, n, 0);
    Size    sz;

    if (sm == NULL)
        return NULL;
    sz = sm_get_size(sm);
    if (sz != n && memcmp(sm_get_data(sm), bytes, Min(sz, n)) == 0)
    {
        sm_free(sm);
        return NULL;
    }
    return sm;
}

/*
 * The stored length of the sparsemap at the front of an inline blob that
 * may carry a pre-3.0 per-TID payload after it, or 0 when no prefix of
 * the blob is a valid map.
 *
 * sm_get_size() of the opened map cannot answer this: sparsemap may have
 * rewritten (and shrunk) a legacy stream on load.  A prefix shorter than
 * the stored map cuts a chunk, which sm_open_copy() rejects, and any longer
 * prefix opens; so the stored length is the shortest prefix that opens.
 * Every map is a whole number of 8-byte words.  The common case (no
 * payload, nothing rewritten) costs one open.
 */
static Size
posting_stored_sm_len(const uint8 *blob, Size n)
{
    sm_t   *whole = sm_open_copy(blob, n, 0);
    Size    lo = 1;
    Size    hi = n / 8;

    if (whole == NULL)
        return 0;
    if (sm_get_size(whole) == n)
    {
        sm_free(whole);
        return n;
    }
    sm_free(whole);

    while (lo < hi)
    {
        Size    mid = lo + (hi - lo) / 2;
        sm_t   *sm = sm_open_copy(blob, mid * 8, 0);

        if (sm != NULL)
        {
            sm_free(sm);
            hi = mid;
        }
        else
            lo = mid + 1;
    }
    return lo * 8;
}

/*
 * Do the n bytes at p parse as exactly n_tids pre-3.0 payload entries?
 * Each entry is a uint16 position count, that many uint32 positions, and
 * the per-tuple bloom.  This is what tells an old payload-bearing inline
 * blob from a damaged one whose map ends early.
 */
static bool
posting_payload_valid(const uint8 *p, Size n, uint64 n_tids)
{
    Size    bloom_bytes = (PG_TRE_BLOOM_TUPLE_BITS + 7) / 8;

    for (; n_tids > 0; n_tids--)
    {
        uint16  n_pos;
        Size    step;

        if (n < sizeof(uint16))
            return false;
        memcpy(&n_pos, p, sizeof(uint16));
        step = sizeof(uint16) + (Size) n_pos * sizeof(uint32) + bloom_bytes;
        if (step > n)
            return false;
        p += step;
        n -= step;
    }
    return n == 0;
}

static inline bool
posting_leaf_header_valid(const PgTrePostingLeafHeader *hdr)
{
    Size header_end = MAXALIGN(SizeOfPageHeaderData)
                    + MAXALIGN(sizeof(PgTrePostingLeafHeader));
    Size usable_end = BLCKSZ - MAXALIGN(sizeof(PageTreOpaqueData));

    if (hdr->sparsemap_bytes > posting_leaf_budget())
        return false;

    if (hdr->payload_bytes > 0 || hdr->payload_offset != 0)
    {
        /* payload region, when present, must start past the header and
         * fully fit before the opaque trailer */
        if (hdr->payload_offset < header_end)
            return false;
        if (hdr->payload_offset > usable_end)
            return false;
        if (hdr->payload_bytes > usable_end - hdr->payload_offset)
            return false;
    }

    return true;
}

/* ================================================================
 * Page deletion / recycle (FSM page-freeing, issue: emptied posting
 * leaves were repacked but never physically reclaimed).
 *
 * Posting trees are flat right-link leaf chains.  When VACUUM empties a
 * non-head leaf it is spliced out of the chain (left sibling's
 * right_link is advanced past it) and marked PG_TRE_LEAF_DELETED, but
 * NOT immediately freed: a concurrent scan may have copied a stale
 * right_link pointing at it before the unlink (scans follow right_link
 * without lock coupling -- see pg_tre_posting_scan_next).  The deleted
 * page therefore stays a coherent waypoint -- empty sparsemap (matches
 * no TIDs), preserved right_link (a stale scanner continues correctly to
 * the real successor).  We stamp the full XID at unlink time; a later
 * VACUUM recycles the page into the index FSM only once that XID is old
 * enough that no snapshot could still be mid-traversal (nbtree's safexid
 * discipline, GlobalVisCheckRemovableFullXid).
 * ================================================================ */

/*
 * Offset within a deleted posting leaf where the 8-byte deletion XID is
 * stored: immediately past the leaf header and the (empty) sparsemap
 * blob.  A normal-leaf reader never looks here (it reads only
 * sparsemap_bytes of sparsemap and, for a deleted page, payload_bytes ==
 * 0), so the stamp is invisible to stale scanners that still treat the
 * page as a live leaf.
 */
static inline Size
posting_deleted_xid_offset(const PgTrePostingLeafHeader *hdr)
{
    Size header_end = MAXALIGN(SizeOfPageHeaderData)
                    + MAXALIGN(sizeof(PgTrePostingLeafHeader));
    return header_end + MAXALIGN(hdr->sparsemap_bytes);
}

/* Serialize an empty sparsemap into a freshly-palloc'd buffer; returns
 * the blob and writes its size.  Used to turn a leaf into a coherent
 * empty waypoint. */
static uint8 *
posting_make_empty_sparsemap(Size *out_size)
{
    sm_t *sm = sm_create(64);
    uint8  *blob;
    Size    sz;

    if (sm == NULL)
        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
            errmsg("pg_tre: failed to allocate empty sparsemap")));
    sz = sm_get_size(sm);
    blob = (uint8 *) palloc(sz + 16);
    memcpy(blob, sm_get_data(sm), sz);
    sm_free(sm);
    *out_size = sz;
    return blob;
}

/*
 * Unlink an emptied leaf `cur` (held EXCLUSIVE in cur_buf) from its
 * predecessor `prev` (held EXCLUSIVE in prev_buf).  After the call:
 *   - prev->right_link == cur->right_link (cur is out of the chain),
 *   - cur is rewritten as an empty waypoint with PG_TRE_LEAF_DELETED set
 *     and a deletion XID stamped,
 * and both pages are WAL-logged as a single 2-FPI record.  Both buffers
 * remain locked and pinned (caller releases).
 */
static void
posting_leaf_unlink(Relation index, Buffer prev_buf, Buffer cur_buf,
                    BlockNumber cur_blk)
{
    Page    prev_page;
    Page    cur_page;
    PgTrePostingLeafHeader *prev_hdr;
    PgTrePostingLeafHeader *cur_hdr;
    PageTreOpaque cur_opq;
    BlockNumber cur_right;
    FullTransactionId del_xid;
    uint8  *empty_sm;
    Size    empty_sm_sz;
    char   *sm_area;
    Size    xid_off;
    GenericXLogState *state;

    /* Read cur_right + del_xid before GenericXLogRegisterBuffer. */
    cur_page = BufferGetPage(cur_buf);
    cur_hdr = (PgTrePostingLeafHeader *) PageGetContents(cur_page);
    cur_right = cur_hdr->right_link;
    del_xid = ReadNextFullTransactionId();

    state = GenericXLogStart(index);
    prev_page = GenericXLogRegisterBuffer(state, prev_buf, 0);
    /* FULL_IMAGE: the page is being reinitialised as a deleted waypoint,
     * so a delta against the pre-image saves nothing.  (Passing a bare 1
     * happened to work only because GENERIC_XLOG_FULL_IMAGE == 0x0001.) */
    cur_page  = GenericXLogRegisterBuffer(state, cur_buf,
                                          GENERIC_XLOG_FULL_IMAGE);

    prev_hdr = (PgTrePostingLeafHeader *) PageGetContents(prev_page);
    cur_hdr  = (PgTrePostingLeafHeader *) PageGetContents(cur_page);
    cur_opq  = PageTreGetOpaque(cur_page);

    /* 1. Splice cur out of the chain. */
    prev_hdr->right_link = cur_right;

    /* 2. Rewrite cur as an empty, still-linked waypoint. */
    empty_sm = posting_make_empty_sparsemap(&empty_sm_sz);

    cur_hdr->right_link     = cur_right;     /* preserved for stale scanners */
    cur_hdr->min_tid        = 0;
    cur_hdr->max_tid        = 0;
    cur_hdr->sparsemap_bytes = (uint32) empty_sm_sz;
    cur_hdr->payload_bytes  = 0;
    cur_hdr->payload_offset = 0;
    cur_hdr->n_entries      = 0;
    cur_hdr->_pad           = 0;

    sm_area = (char *) cur_hdr + MAXALIGN(sizeof(*cur_hdr));
    memcpy(sm_area, empty_sm, empty_sm_sz);
    pfree(empty_sm);

    /* Stamp the deletion XID just past the empty sparsemap. */
    xid_off = posting_deleted_xid_offset(cur_hdr);
    Assert(xid_off + sizeof(uint64) <= (Size) (BLCKSZ - MAXALIGN(sizeof(PageTreOpaqueData))));
    memcpy((char *) cur_page + xid_off, &del_xid.value, sizeof(uint64));

    cur_opq->flags |= PG_TRE_LEAF_DELETED;

    /* pd_lower covers header + sparsemap + the 8-byte XID stamp so the
     * stamp survives REGBUF_STANDARD hole-stripping in the FPI; pd_upper
     * resets to the opaque trailer (no payload). */
    ((PageHeader) cur_page)->pd_lower = xid_off + sizeof(uint64);
    ((PageHeader) cur_page)->pd_upper =
        BLCKSZ - MAXALIGN(sizeof(PageTreOpaqueData));

    GenericXLogFinish(state);
    (void) cur_blk;
}

/*
 * Read the deletion XID of a leaf currently marked PG_TRE_LEAF_DELETED.
 */
static FullTransactionId
posting_leaf_deleted_xid(Page page)
{
    PgTrePostingLeafHeader *hdr =
        (PgTrePostingLeafHeader *) PageGetContents(page);
    FullTransactionId fxid;
    uint64  v;

    memcpy(&v, (char *) page + posting_deleted_xid_offset(hdr), sizeof(uint64));
    fxid.value = v;
    return fxid;
}

/*
 * Per-TID payload entry (positions + bloom).
 *
 * 3.0.0: the per-tuple positional bloom/payload WRITE path is removed,
 * so this is no longer used by the builder; new posting leaves are
 * emitted payload-free (payload_bytes == 0).  The READ side (the
 * vacuum repack paths below) still understands OLD payload-bearing
 * leaves by walking the on-disk byte stream directly, without this
 * struct.
 */
struct PgTrePostingBuilder
{
    Relation        index;
    uint64          trigram_hash;
    bool            with_payload;

    /*
     * Phase 4.1: accumulate TIDs into a palloc'd dynamic array instead of
     * a dynamically-grown malloc-backed sparsemap.  The sparsemap dynamic
     * resize path (sm_set_data_size with data=NULL) triggers glibc
     * heap corruption for certain size transitions; palloc/repalloc is
     * solid.  The array is converted to a sparsemap once at finish time
     * when we know the final cardinality.
     */
    uint64         *tids;           /* palloc'd uint64 array */
    PgTreTidPacking packing;        /* the index's (meta.tid_packing) */
    int             n_tids;
    int             tids_alloced;
    uint64          min_tid;
    uint64          max_tid;
};

PgTrePostingBuilder *
pg_tre_posting_build_begin(Relation index, uint64 trigram_hash,
                           bool with_payload)
{
    /* Default initial size: 1024 bytes.  Callers that know the TID count
     * up-front should call pg_tre_posting_build_begin_sized() instead to
     * avoid the dynamic-resize path through sm_set_data_size(),
     * which has a latent bug on repeated grows.  The sized variant is
     * used by the pending-list merge path where cardinality is known. */
    return pg_tre_posting_build_begin_sized(index, trigram_hash,
                                             with_payload, 1024);
}

PgTrePostingBuilder *
pg_tre_posting_build_begin_sized(Relation index, uint64 trigram_hash,
                                 bool with_payload, size_t expected_bytes)
{
    PgTrePostingBuilder *b;
    int initial_cap;

    /* Use expected_bytes as a hint for the uint64 array capacity:
     * each TID is 8 bytes in the array.  Minimum 64 slots. */
    initial_cap = expected_bytes / 8;
    if (initial_cap < 64) initial_cap = 64;

    b = (PgTrePostingBuilder *) palloc0(sizeof(*b));
    b->index        = index;
    b->packing      = pg_tre_tid_packing(index);
    b->trigram_hash = trigram_hash;
    b->with_payload = with_payload;   /* accepted for ABI; never produces payload */
    b->min_tid      = UINT64_MAX;
    b->max_tid      = 0;
    b->n_tids       = 0;

    b->tids         = (uint64 *) palloc(initial_cap * sizeof(uint64));
    b->tids_alloced = initial_cap;

    return b;
}

void
pg_tre_posting_build_add(PgTrePostingBuilder *b, ItemPointer tid,
                         const uint32 *positions, int n_positions,
                         const uint8 *tuple_bloom_bits)
{
    uint64 packed = pg_tre_pack_tid(b->packing, tid);

    /*
     * 3.0.0: the per-tuple positional bloom/payload path is removed.
     * positions / tuple_bloom_bits are accepted for ABI compatibility
     * but never stored -- new posting leaves carry no payload region.
     */
    (void) positions;
    (void) n_positions;
    (void) tuple_bloom_bits;

    /* Grow the uint64 array if needed (palloc-based, proven reliable). */
    if (b->n_tids >= b->tids_alloced)
    {
        if (b->tids_alloced > INT_MAX / 2)
            ereport(ERROR,
                    (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                     errmsg("pg_tre: posting builder TID array too large")));
        b->tids_alloced *= 2;
        b->tids = (uint64 *) repalloc(b->tids,
                      (Size) b->tids_alloced * sizeof(uint64));
    }
    b->tids[b->n_tids] = packed;

    if (packed < b->min_tid) b->min_tid = packed;
    if (packed > b->max_tid) b->max_tid = packed;
    b->n_tids++;
}

/*
 * Allocate a single posting leaf page and write the sparsemap blob
 * and optional payload into it, WAL-logged as a full-page image.
 * Returns the leaf's block number.
 *
 * Phase 5: payload_data is the serialized payload region (positions + blooms).
 */
static BlockNumber
write_single_leaf(Relation index, uint64 trigram_hash,
                  const uint8 *data, Size sz,
                  const uint8 *payload_data, Size payload_sz,
                  uint64 min_tid, uint64 max_tid, uint64 n_tids,
                  BlockNumber right_link)
{
    Buffer  buf;
    Page    page;
    PgTrePostingLeafHeader *hdr;
    BlockNumber blkno;
    char   *sparsemap_area;
    char   *payload_area;
    Size    total_sz;
    GenericXLogState *state;

    /*
     * Every caller sizes the blob to one page first: the builder sends a
     * posting that does not fit down the multi-leaf path, which cuts it into
     * slices of at most a page, and VACUUM's inline-to-leaf migration writes
     * survivors of an inline blob, which is far smaller than a page.  So
     * this is an internal error, not a user-facing limit.
     */
    total_sz = sz + payload_sz;
    if (total_sz > posting_leaf_budget())
        elog(ERROR,
             "pg_tre: posting leaf for trigram %016llx would hold %zu bytes "
             "(sparsemap %zu + payload %zu), over the %zu-byte page budget",
             (unsigned long long) trigram_hash, total_sz, sz, payload_sz,
             posting_leaf_budget());

    buf   = pg_tre_extend(index, PG_TRE_PAGE_POSTING_L);
    blkno = BufferGetBlockNumber(buf);

    state = GenericXLogStart(index);
    page = GenericXLogRegisterBuffer(state, buf, 0);

    /* PgTrePostingLeafHeader lives right after the PageHeader, before the
     * line-pointer area (we don't use line pointers on this page).  Store
     * it at the start of the lower-free region. */
    hdr = (PgTrePostingLeafHeader *) PageGetContents(page);
    hdr->right_link      = right_link;
    hdr->min_tid         = min_tid;
    hdr->max_tid         = max_tid;
    hdr->sparsemap_bytes = (uint32) sz;
    hdr->n_entries       = (n_tids > UINT16_MAX) ? UINT16_MAX : (uint16) n_tids;
    hdr->_pad            = 0;

    sparsemap_area = (char *) hdr + MAXALIGN(sizeof(*hdr));
    memcpy(sparsemap_area, data, sz);

    if (payload_sz > 0 && payload_data != NULL)
    {
        /* Payload grows downward from the end of the page (before opaque). */
        payload_area = (char *) page + BLCKSZ
                     - MAXALIGN(sizeof(PageTreOpaqueData))
                     - payload_sz;
        memcpy(payload_area, payload_data, payload_sz);
        hdr->payload_bytes  = (uint32) payload_sz;
        hdr->payload_offset = payload_area - (char *) page;

        /* Advance pd_lower past sparsemap, pd_upper before payload. */
        ((PageHeader) page)->pd_lower = (sparsemap_area + sz) - (char *) page;
        ((PageHeader) page)->pd_upper = payload_area - (char *) page;
    }
    else
    {
        hdr->payload_bytes  = 0;
        hdr->payload_offset = 0;

        /* Advance pd_lower past our content so PageAddItem sees a
         * self-consistent page if we ever add line-pointered entries. */
        ((PageHeader) page)->pd_lower = (sparsemap_area + sz) - (char *) page;
    }

    GenericXLogFinish(state);

    UnlockReleaseBuffer(buf);
    return blkno;
}

/*
 * How many of the ascending TIDs tids[0..avail) fit one serialized
 * sparsemap of at most `budget` bytes (at least 1).  Appends through a
 * cursor -- O(1) each at the tail -- into a map whose buffer is exactly
 * `budget`; the first TID that makes it grow does not fit.  The test is
 * conservative (it keeps slack for the chunk-count header), so the count
 * may fall a few TIDs short of the exact maximum, never over it.
 */
static int
leaf_fill_count(const uint64 *tids, int avail, Size budget)
{
    sm_t       *fill = sm_create(budget);
    sm_cursor_t cur = SM_CURSOR_INIT;
    size_t      cap0;
    int         n = 0;
    bool        oom = false;

    if (fill == NULL)
        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
            errmsg("pg_tre: failed to allocate leaf sparsemap")));
    cap0 = sm_get_capacity(fill);
    while (n < avail)
    {
        if (sm_add_grow_cursor(&fill, (uint64_t) tids[n], &cur) == SM_IDX_MAX)
        {
            oom = true;
            break;
        }
        if (sm_get_capacity(fill) > cap0)
            break;              /* this TID overflowed the page */
        n++;
    }
    sm_free(fill);
    if (oom)
        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
            errmsg("pg_tre: failed to grow leaf sparsemap")));
    return n > 0 ? n : 1;
}

BlockNumber
pg_tre_posting_build_finish(PgTrePostingBuilder *b,
                            const uint8 **inline_data_out,
                            Size *inline_bytes_out)
{
    bool        coalesced;
    BlockNumber cblk;
    uint16      cslot;

    return pg_tre_posting_build_finish_ex(b, inline_data_out, inline_bytes_out,
                                          NULL, &coalesced, &cblk, &cslot);
}

BlockNumber
pg_tre_posting_build_finish_ex(PgTrePostingBuilder *b,
                               const uint8 **inline_data_out,
                               Size *inline_bytes_out,
                               struct PgTreCoalescedWriter *cw,
                               bool *coalesced_out,
                               BlockNumber *cblk_out,
                               uint16 *cslot_out)
{
    const uint8 *bytes = NULL;
    uint8      *copy;
    Size        sz = 0;
    bool        multi;

    /*
     * 3.0.0: new builds emit posting leaves with NO payload region.
     * OLD payload-bearing leaves are still READ tolerantly (see the
     * vacuum repack paths and pg_tre_posting_materialize).
     */

    *coalesced_out = false;
    *cblk_out = InvalidBlockNumber;
    *cslot_out = 0;

    /*
     * A posting that cannot fit one page goes straight to the multi-leaf
     * split, which encodes each leaf itself.  Encoding the whole posting
     * first only to measure it -- millions of TIDs for a hot trigram of
     * a big table -- was most of the remaining posting-phase time.  One
     * page-sized fill answers "does it fit" in O(page).
     */
    multi = (b->n_tids > 0 &&
             leaf_fill_count(b->tids, b->n_tids,
                             posting_leaf_budget()) < b->n_tids);

    copy = NULL;

    /*
     * Phase 4.1: convert the collected uint64 array of TIDs to a canonical
     * sparsemap serialization.  We allocate a fresh sparsemap with a
     * generous initial capacity (16 bytes per TID + 1 KiB overhead;
     * sparsemap RLE will compress further) and use sm_add_grow() so the
     * buffer doubles geometrically on ENOSPC.
     *
     * Why grow rather than pre-size: sparsemap's per-chunk overhead is
     * data-dependent (very sparse / scattered TID streams can incur a
     * fresh chunk header for every TID), so any static "bytes per TID"
     * estimate is wrong on some inputs.  On ~165k-row tables with a
     * regex-trigram-heavy column distribution we reproducibly hit
     * SM_IDX_MAX with the previous static 16 B/TID estimate; the
     * geometric grow eliminates this class of failure.  The serialized
     * on-disk bytes are unchanged — only the in-memory cap differs.
     */
    if (!multi)
    {
        size_t cap = (size_t) b->n_tids * 16 + 1024;
        sm_t *fresh = sm_create(cap);
        if (fresh == NULL)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                errmsg("pg_tre: failed to allocate sparsemap for serialization")));
        /*
         * Bulk-load via sm_add_many_grow rather than a per-TID
         * sm_add_grow loop.  The per-add path re-walks the chunk
         * directory from the front on every insertion
         * (__sm_get_chunk_offset), which is O(N^2) for the
         * tens-of-thousands of TIDs a hot trigram accumulates -- the
         * profile showed a 100k-row dense 'the' posting spending
         * ~99%% of CREATE INDEX in __sm_add_grow/__sm_get_chunk_offset.
         * sm_add_many_grow sorts a private copy ascending and appends
         * with a retained tail cursor (the same fix the merge path got
         * in v2.0.2), turning the build back into O(N log N).
         */
        CHECK_FOR_INTERRUPTS();
        if (!sm_add_many_grow(&fresh, (const uint64_t *) b->tids, (size_t) b->n_tids))
        {
            size_t final_cap = sm_get_capacity(fresh);
            sm_free(fresh);
            ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                errmsg("pg_tre: sm_add_many_grow failed (n_tids=%d, cap=%zu)",
                       b->n_tids, final_cap),
                errhint("File a bug with the table size and column statistics.")));
        }
        sz = sm_get_size(fresh);
        {
            const uint8_t *smap_data = (const uint8_t *) sm_get_data(fresh);
            if (sz > 0)
            {
                copy = (uint8 *) palloc(sz + 16);
                memcpy(copy, smap_data, sz);
                memset(copy + sz, 0, 16);
            }
            else
            {
                copy = (uint8 *) palloc0(16);
            }
        }
        sm_free(fresh);
        bytes = copy;
    }

    /* Inline case: sparsemap fits in PG_TRE_INLINE_POSTING_MAX. */
    if (!multi && sz <= PG_TRE_INLINE_POSTING_MAX)
    {
        *inline_data_out  = bytes;      /* palloc'd; outlives builder */
        *inline_bytes_out = sz;
        return InvalidBlockNumber;
    }

    /* On-disk case: write the sparsemap to leaf page(s). */
    {
        Size budget = posting_leaf_budget();

        /*
         * Coalescing (v2.0): a medium-bucket posting packs onto a
         * shared coalesced page instead of a dedicated single leaf.
         * Only the sparsemap (sz) gates eligibility, since that is what
         * a coalesced slot stores.
         */
        if (!multi && cw != NULL
            && sz > PG_TRE_INLINE_POSTING_MAX
            && sz <= PG_TRE_COALESCE_MAX)
        {
            BlockNumber cblk;
            uint16      cslot;

            pg_tre_coalesced_add(cw, b->trigram_hash, bytes, sz,
                                 NULL, 0, &cblk, &cslot);
            pfree(copy);
            *inline_data_out  = NULL;
            *inline_bytes_out = 0;
            *coalesced_out = true;
            *cblk_out = cblk;
            *cslot_out = cslot;
            return InvalidBlockNumber;
        }

        /* Single-leaf case: everything fits in one page */
        if (!multi && sz <= budget)
        {
            BlockNumber blk = write_single_leaf(b->index, b->trigram_hash,
                                                bytes, sz,
                                                NULL, 0,
                                                b->min_tid, b->max_tid,
                                                b->n_tids,
                                                InvalidBlockNumber);
            pfree(copy);
            *inline_data_out  = NULL;
            *inline_bytes_out = 0;
            return blk;
        }

        /* Multi-leaf case: partition TIDs and write right-to-left chain,
         * each leaf the longest TID prefix that fits the page budget. */
        {
            int n_tids = b->n_tids;
            int tid_idx = 0;
            BlockNumber right_link = InvalidBlockNumber;
            BlockNumber leftmost_blk = InvalidBlockNumber;

            /* Process TIDs right-to-left, building leaves from the end. */
            while (tid_idx < n_tids)
            {
                /*
                 * Size each leaf by SERIALIZED bytes, not a fixed TID
                 * count: dense trigrams RLE-compress to <1 B/TID, so a
                 * fixed estimate under-fills leaves badly (the v2.0.2
                 * density blowup).  b->tids is ascending (tuplesort
                 * order), so each leaf is a contiguous prefix of what is
                 * left.
                 *
                 * Fill greedily: append TIDs through a cursor (O(1) each
                 * at the tail) to a map whose buffer is exactly one page
                 * budget; the first TID that makes it grow does not fit
                 * and ends the leaf.  One pass per leaf.  The previous
                 * scheme re-encoded candidate prefixes with
                 * sm_add_many_grow -- first the whole remainder of the
                 * posting for every leaf, O(N^2 / leaf) for a posting of
                 * N TIDs, which kept a 30 GB build (issue #1) in this
                 * loop for hours.
                 */
                int avail = n_tids - tid_idx;
                int tids_in_leaf = 0;
                uint8 *slice_bytes = NULL;
                Size slice_sz = 0;

                CHECK_FOR_INTERRUPTS();
                tids_in_leaf = leaf_fill_count(b->tids + tid_idx, avail, budget);

                /*
                 * Encode the leaf exactly as before.  The capacity test is
                 * conservative (it keeps slack for the chunk-count
                 * header), so this fits; if a pathological input ever
                 * says otherwise, give the leaf fewer TIDs rather than
                 * fail the build.
                 */
                for (;;)
                {
                    sm_t *exact = sm_create((size_t) tids_in_leaf * 4 + 1024);
                    if (exact == NULL)
                        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                            errmsg("pg_tre: failed to allocate slice sparsemap")));
                    if (!sm_add_many_grow(&exact, (const uint64_t *) b->tids + tid_idx,
                                          (size_t) tids_in_leaf))
                    {
                        sm_free(exact);
                        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                            errmsg("pg_tre: multi-leaf exact slice sm_add_many_grow failed (tids_in_leaf=%d)",
                                   tids_in_leaf)));
                    }
                    slice_sz = sm_get_size(exact);
                    if (slice_sz <= budget || tids_in_leaf == 1)
                    {
                        slice_bytes = (uint8 *) palloc(slice_sz + 16);
                        memcpy(slice_bytes, sm_get_data(exact), slice_sz);
                        sm_free(exact);
                        break;
                    }
                    sm_free(exact);
                    tids_in_leaf -= (tids_in_leaf + 7) / 8;
                    if (tids_in_leaf < 1)
                        tids_in_leaf = 1;
                }
                memset(slice_bytes + slice_sz, 0, 16);

                /* Slice is bounded <= budget by construction above. */
                if (slice_sz > budget)
                    ereport(ERROR,
                            (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                             errmsg("pg_tre: multi-leaf slice exceeds budget (%zu > %zu)",
                                    slice_sz, budget)));

                /* Write this leaf */
                uint64 leaf_min_tid = b->tids[tid_idx];
                uint64 leaf_max_tid = b->tids[tid_idx + tids_in_leaf - 1];
                BlockNumber leaf_blk = write_single_leaf(
                    b->index, b->trigram_hash,
                    slice_bytes, slice_sz,
                    NULL, 0,
                    leaf_min_tid, leaf_max_tid,
                    tids_in_leaf,
                    right_link);

                pfree(slice_bytes);

                /* This leaf becomes the new leftmost */
                leftmost_blk = leaf_blk;
                right_link = leaf_blk;
                tid_idx += tids_in_leaf;
            }

            /* Cleanup original buffers */
            if (copy != NULL)
                pfree(copy);
            *inline_data_out  = NULL;
            *inline_bytes_out = 0;
            return leftmost_blk;
        }
    }
}

void
pg_tre_posting_build_free(PgTrePostingBuilder *b)
{
    if (b == NULL)
        return;
    if (b->tids != NULL)
        pfree(b->tids);
    pfree(b);
}

int
pg_tre_posting_build_n_tids(const PgTrePostingBuilder *b)
{
    if (b == NULL)
        return 0;
    return b->n_tids;
}

/* ================================================================
 * Reader
 * ================================================================ */

struct PgTrePostingScan
{
    Relation    index;
    PgTreTidPacking packing;   /* the index's TID packing */
    BlockNumber cur_blk;       /* InvalidBlockNumber when done */
    const uint8 *inline_data;
    Size        inline_bytes;
    bool        served_inline;
    Buffer      pinned_buf;    /* pinned while *smap is live */
    sm_t *smap;
};

PgTrePostingScan *
pg_tre_posting_scan_begin(Relation index, BlockNumber root,
                          const uint8 *inline_data, Size inline_bytes)
{
    PgTrePostingScan *s = (PgTrePostingScan *) palloc0(sizeof(*s));
    s->index       = index;
    s->packing     = pg_tre_tid_packing(index);
    s->cur_blk     = root;
    s->inline_data = inline_data;
    s->inline_bytes= inline_bytes;
    s->served_inline = false;
    s->pinned_buf  = InvalidBuffer;
    s->smap        = NULL;
    return s;
}

static void
scan_release_current(PgTrePostingScan *s)
{
    if (s->smap != NULL)
    {
        sm_free(s->smap);
        s->smap = NULL;
    }
    if (BufferIsValid(s->pinned_buf))
    {
        UnlockReleaseBuffer(s->pinned_buf);
        s->pinned_buf = InvalidBuffer;
    }
}

bool
pg_tre_posting_scan_next(PgTrePostingScan *s, sm_t **out,
                         BlockNumber *min_tid_blk, BlockNumber *max_tid_blk)
{
    scan_release_current(s);

    /* Inline case: serve exactly once. */
    if (s->inline_data != NULL && !s->served_inline)
    {
        /*
         * Guard the inline posting blob.  This is the COMMON case -- most
         * postings live inline in an upper leaf and never occupy a
         * posting_leaf page at all -- so it is the site that matters most.
         * Unchecked, a damaged blob would read as zero TIDs with no error.
         * Indexes built before 3.0.0 have a payload after the map; a
         * dense index (4.4.0 or later) never does, so there the map must
         * fill the blob.
         */
        Size    sm_len;

        posting_check_sm_len(s->inline_bytes, "inline", InvalidBlockNumber);
        sm_len = posting_stored_sm_len(s->inline_data, s->inline_bytes);
        s->smap = (sm_len > 0)
            ? posting_open_stored_sm(s->inline_data, sm_len) : NULL;
        if (s->smap == NULL ||
            (sm_len < s->inline_bytes &&
             (s->packing != PG_TRE_TID_LEGACY ||
              !posting_payload_valid(s->inline_data + sm_len,
                                     s->inline_bytes - sm_len,
                                     sm_cardinality(s->smap)))))
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_tre: corrupt inline sparsemap in posting "
                            "for this trigram"),
                     errhint("REINDEX the index to rebuild it.")));
        s->served_inline = true;
        *out = s->smap;
        if (min_tid_blk) *min_tid_blk = 0;
        if (max_tid_blk) *max_tid_blk = InvalidBlockNumber;
        return true;
    }

    if (!BlockNumberIsValid(s->cur_blk))
        return false;

    {
        Buffer  buf = pg_tre_read(s->index, s->cur_blk, PG_TRE_PAGE_POSTING_L,
                                  BUFFER_LOCK_SHARE);
        Page    page = BufferGetPage(buf);
        PgTrePostingLeafHeader *hdr =
            (PgTrePostingLeafHeader *) PageGetContents(page);
        uint8  *sm_bytes = (uint8 *) hdr + MAXALIGN(sizeof(*hdr));

        if (!posting_leaf_header_valid(hdr))
        {
            UnlockReleaseBuffer(buf);
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_tre: corrupt posting leaf at block %u",
                            s->cur_blk)));
        }

        if (hdr->sparsemap_bytes < PG_TRE_SM_MIN_BYTES)
        {
            BlockNumber bad_blk = s->cur_blk;

            UnlockReleaseBuffer(buf);
            posting_check_sm_len(hdr->sparsemap_bytes, "leaf", bad_blk);
        }

        /* A private copy, so the caller's sparsemap survives unlock. */
        s->smap = posting_open_stored_sm(sm_bytes, hdr->sparsemap_bytes);
        if (s->smap == NULL)
        {
            BlockNumber bad_blk = s->cur_blk;

            UnlockReleaseBuffer(buf);
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_tre: corrupt sparsemap in posting leaf "
                            "at block %u", bad_blk),
                     errhint("REINDEX the index to rebuild it.")));
        }
        s->pinned_buf = InvalidBuffer;   /* already copied; release */
        UnlockReleaseBuffer(buf);

        if (min_tid_blk || max_tid_blk)
        {
            ItemPointerData lo, hi;

            pg_tre_unpack_tid(s->packing, hdr->min_tid, &lo);
            pg_tre_unpack_tid(s->packing, hdr->max_tid, &hi);
            if (min_tid_blk)
                *min_tid_blk = ItemPointerGetBlockNumberNoCheck(&lo);
            if (max_tid_blk)
                *max_tid_blk = ItemPointerGetBlockNumberNoCheck(&hi);
        }

        s->cur_blk = hdr->right_link;
        *out = s->smap;
        return true;
    }
}

void
pg_tre_posting_scan_end(PgTrePostingScan *s)
{
    if (s == NULL)
        return;
    scan_release_current(s);
    pfree(s);
}

/*
 * Total cardinality (distinct TID count) of a posting tree, for
 * planner selectivity estimation (Phase A / A3).  Walks the
 * right-link leaf chain (or the inline blob) summing each leaf's
 * sparsemap cardinality.  To bound plan-time I/O on pathologically
 * common trigrams, stops once `cap` is exceeded and returns `cap`
 * (the caller only needs "this trigram is common" past that point).
 * A cap <= 0 means no cap.
 */
uint64
pg_tre_posting_cardinality(Relation index, BlockNumber root,
                           const uint8 *inline_data, Size inline_bytes,
                           uint64 cap)
{
    PgTrePostingScan *s;
    sm_t   *sm;
    uint64  total = 0;

    s = pg_tre_posting_scan_begin(index, root, inline_data, inline_bytes);
    while (pg_tre_posting_scan_next(s, &sm, NULL, NULL))
    {
        if (sm != NULL)
            total += (uint64) sm_cardinality(sm);
        if (cap > 0 && total >= cap)
        {
            total = cap;
            break;
        }
    }
    pg_tre_posting_scan_end(s);
    return total;
}

sm_t *
pg_tre_posting_materialize(Relation index, BlockNumber root,
                           const uint8 *inline_data, Size inline_bytes)
{
    /*
     * Return an OWNED sparsemap (allocated by sm_create()) so the
     * caller can safely pass it to sm_union, which may need
     * to grow via sm_set_data_size.  The earlier wrap-based
     * implementation looked correct in isolation but caused heap
     * corruption when the consumer grew the wrap'd map: the wrap'd
     * struct's m_data points at a foreign buffer, so
     * sm_set_data_size cannot in-place realloc and instead
     * silently bumps m_capacity, after which sm_add writes
     * past the actual buffer.  Caught by tap/concurrency.pl.
     */
    if (inline_data != NULL)
    {
        sm_t *sm = sm_open_copy(inline_data, inline_bytes, 64);
        if (sm == NULL)
            return NULL;
        return sm;
    }

    /*
     * Coalesced entry (v8): inline_data is NULL but inline_bytes carries
     * PG_TRE_COALESCED_FLAG | slot, and `root` is the coalesced page
     * block (NOT a posting-tree root).  Resolve the slot to its inline
     * sparsemap bytes and materialize from those.  Without this branch
     * the BlockNumberIsValid(root) path below reads the coalesced page
     * as a POSTING_L leaf -- the "page has kind 9, expected 5" error.
     * The marker came from the index's own upper tree, so resolve with
     * HASH_ANY (the slot's stored hash is authoritative).
     */
    if (BlockNumberIsValid(root) &&
        (((uint32) inline_bytes) & PG_TRE_COALESCED_FLAG) != 0)
    {
        uint16        slot = (uint16) (((uint32) inline_bytes)
                                       & PG_TRE_COALESCED_SLOT_MASK);
        uint8        *blob;
        Size          blob_len = 0;
        sm_t         *sm;

        blob = pg_tre_coalesced_resolve_slot(index, root, slot,
                                             PG_TRE_COALESCED_HASH_ANY,
                                             &blob_len);
        if (blob == NULL || blob_len == 0)
            return NULL;
        sm = sm_open_copy(blob, blob_len, 64);
        pfree(blob);
        return sm;
    }

    if (BlockNumberIsValid(root))
    {
        Buffer  buf = pg_tre_read(index, root, PG_TRE_PAGE_POSTING_L,
                                  BUFFER_LOCK_SHARE);
        Page    page = BufferGetPage(buf);
        PgTrePostingLeafHeader *hdr =
            (PgTrePostingLeafHeader *) PageGetContents(page);
        uint8  *sm_bytes = (uint8 *) hdr + MAXALIGN(sizeof(*hdr));
        Size    bytes;
        sm_t *sm;

        if (!posting_leaf_header_valid(hdr))
        {
            UnlockReleaseBuffer(buf);
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_tre: corrupt posting leaf at block %u",
                            root)));
        }

        bytes = hdr->sparsemap_bytes;
        sm = sm_open_copy(sm_bytes, bytes, 64);

        if (sm == NULL)
        {
            UnlockReleaseBuffer(buf);
            return NULL;
        }

        /*
         * Phase 4.2: traverse the right-link chain and union all leaves.
         *
         * Merge like a binary counter: slot i holds the union of 2^i
         * leaves, and a new leaf carries up through the occupied slots.
         * Unioning each leaf into one growing map copied the accumulated
         * map per leaf -- O(N * L) for L leaves of N TIDs, tens of seconds
         * for the hot trigrams of a big table, which have thousands of
         * leaves.  This is O(N log L).
         */
        {
            sm_t   *slots[64];
            int     nslots = 0;
            int     i;
            BlockNumber next_blk = hdr->right_link;

            memset(slots, 0, sizeof(slots));
            UnlockReleaseBuffer(buf);

#define MERGE_FAIL() \
            do { \
                for (i = 0; i < nslots; i++) \
                    if (slots[i] != NULL) sm_free(slots[i]); \
                if (sm != NULL) sm_free(sm); \
            } while (0)

            for (;;)
            {
                /* carry `sm` (one leaf, or a merged run of them) upward */
                for (i = 0; i < 64 && slots[i] != NULL; i++)
                {
                    sm_t   *merged = sm_union(slots[i], sm);

                    sm_free(slots[i]);
                    slots[i] = NULL;
                    sm_free(sm);
                    sm = merged;
                    if (sm == NULL)
                    {
                        MERGE_FAIL();
                        return NULL;
                    }
                }
                if (i == 64)
                {
                    MERGE_FAIL();
                    ereport(ERROR,
                            (errcode(ERRCODE_DATA_CORRUPTED),
                             errmsg("pg_tre: posting chain from block %u is too long",
                                    root)));
                }
                slots[i] = sm;
                sm = NULL;
                if (i + 1 > nslots)
                    nslots = i + 1;

                if (!BlockNumberIsValid(next_blk))
                    break;

                CHECK_FOR_INTERRUPTS();
                {
                    Buffer next_buf = pg_tre_read(index, next_blk,
                                                  PG_TRE_PAGE_POSTING_L,
                                                  BUFFER_LOCK_SHARE);
                    Page next_page = BufferGetPage(next_buf);
                    PgTrePostingLeafHeader *next_hdr =
                        (PgTrePostingLeafHeader *) PageGetContents(next_page);
                    uint8 *next_sm_bytes = (uint8 *) next_hdr +
                        MAXALIGN(sizeof(*next_hdr));

                    if (!posting_leaf_header_valid(next_hdr))
                    {
                        UnlockReleaseBuffer(next_buf);
                        MERGE_FAIL();
                        ereport(ERROR,
                                (errcode(ERRCODE_DATA_CORRUPTED),
                                 errmsg("pg_tre: corrupt posting leaf at block %u",
                                        next_blk)));
                    }
                    sm = sm_open_copy(next_sm_bytes, next_hdr->sparsemap_bytes, 64);
                    next_blk = next_hdr->right_link;
                    UnlockReleaseBuffer(next_buf);
                    if (sm == NULL)
                    {
                        MERGE_FAIL();
                        return NULL;
                    }
                }
            }

            /* fold the occupied slots, smallest first */
            for (i = 0; i < nslots; i++)
            {
                if (slots[i] == NULL)
                    continue;
                if (sm == NULL)
                    sm = slots[i];
                else
                {
                    sm_t   *merged = sm_union(slots[i], sm);

                    sm_free(slots[i]);
                    sm_free(sm);
                    sm = merged;
                    if (sm == NULL)
                    {
                        slots[i] = NULL;
                        MERGE_FAIL();
                        return NULL;
                    }
                }
                slots[i] = NULL;
            }
#undef MERGE_FAIL
        }

        return sm;
    }

    /* Empty posting: a 64-byte zeroed sparsemap is a valid empty map. */
    return sm_create(64);
}

/* ================================================================
 * Bulk delete (VACUUM)
 * ================================================================
 *
 * Local mirror of the upper-tree internal-page entry layout.  The
 * canonical definition lives in src/pages/upper.c (not exported via a
 * header); we replicate the on-disk struct here so the vacuum walk can
 * descend internal upper-tree levels.  Keep in sync with upper.c.
 */
typedef struct PgTreVacUpperInternalEntry
{
    uint64      first_key;
    BlockNumber child_blk;
} PgTreVacUpperInternalEntry;

/*
 * C2: remove dead heap TIDs from posting trees.  ambulkdelete()
 * (src/am/amvacuum.c) drives this: for every TID stored in every
 * reachable posting tree we invoke the IndexBulkDeleteCallback; TIDs
 * the callback reports dead are stripped from the leaf sparsemap and
 * their parallel payload entries are dropped.  Surviving TIDs (and
 * their payload) are repacked in place and the leaf is WAL-logged as a
 * full-page image (a generic WAL record, which routes through the generic
 * FPI redo path in src/wal/xlog.c).
 *
 * Enumeration: posting roots live in the upper-tree leaf entries
 * (PgTreUpperLeafEntry.posting_root).  We walk the upper tree from
 * meta.root_upper -- descending internal levels to the leftmost leaf is
 * not enough because upper leaves are NOT right-linked (they are
 * bulk-loaded and addressed only via internal pages), so we perform a
 * full recursive descent collecting every leaf's posting roots, then
 * delete from each posting tree (following its right-link chain).
 *
 * Residual gap (documented for the orchestrator): postings stored
 * INLINE in the upper-tree leaf entry (posting_root ==
 * InvalidBlockNumber, inline_bytes > 0) ARE now cleaned as of 1.5.4:
 * the upper-tree leaf page is taken EXCLUSIVE, every inline blob is
 * repacked (dead TIDs stripped from its sparsemap and parallel payload),
 * the entry array's inline_bytes fields are refreshed, the whole inline
 * region is rewritten in place (it only ever shrinks), and the page is
 * WAL-logged as a full-page image (a generic WAL record).
 */

/*
 * Repack a single inline posting blob, dropping dead TIDs.  The blob is
 * laid out exactly like pg_tre_posting_build_finish() produces it:
 *   [ serialized sparsemap ][ optional payload stream ]
 * where the sparsemap's own serialized length is self-describing (so we
 * split the payload off after sm_open_copy).  Payload entries are in
 * sparsemap rank order, identical to an on-disk leaf.
 *
 * Writes the repacked blob into out_buf (capacity out_cap bytes).  When
 * the result still fits the original inline slot (<= in_bytes), writes it
 * there, sets *needs_migration = false, and returns its length via
 * *out_len.  When the repacked survivors would be LARGER than in_bytes
 * (an interior RLE-run split can grow a smaller posting), it instead
 * serializes the survivor blob into out_buf (which must be >= the
 * posting-leaf budget) and sets *needs_migration = true plus the
 * survivor (min_tid, max_tid, n_tids) so the caller can migrate the
 * posting out-of-line to a dedicated leaf; *out_len is the migrated
 * blob length.  Returns the number of TIDs removed; *out_remaining
 * receives the surviving count.
 */
static uint64
repack_inline_posting(PgTreTidPacking pk, const uint8 *in, Size in_bytes,
                      uint8 *out_buf, Size out_cap, Size *out_len,
                      IndexBulkDeleteCallback callback, void *callback_state,
                      uint64 *out_remaining,
                      bool *needs_migration,
                      uint64 *mig_min_tid, uint64 *mig_max_tid,
                      uint64 *mig_n_tids)
{
    Size    bloom_bytes = (PG_TRE_BLOOM_TUPLE_BITS + 7) / 8;
    sm_t *smap;
    Size    sm_size;
    bool    has_payload;
    const uint8 *payload_base = NULL;
    const uint8 *payload_end = NULL;
    const uint8 *entry_ptr = NULL;

    uint64 *keep_tids = NULL;
    int     keep_n = 0;
    int     keep_cap = 0;
    uint64  removed = 0;
    uint64  member;

    uint8  *new_payload = NULL;
    Size    new_payload_used = 0;

    if (needs_migration)
        *needs_migration = false;

    sm_size = posting_stored_sm_len(in, in_bytes);
    smap = (sm_size > 0) ? sm_open_copy(in, sm_size, 64) : NULL;
    if (smap == NULL)
        ereport(ERROR,
                (errcode(ERRCODE_DATA_CORRUPTED),
                 errmsg("pg_tre: corrupt inline posting (sparsemap open failed)")));

    has_payload = (in_bytes > sm_size);
    if (has_payload)
    {
        payload_base = in + sm_size;
        payload_end  = in + in_bytes;
        entry_ptr    = payload_base;
        new_payload  = (uint8 *) palloc(in_bytes - sm_size);
    }

    member = SM_IDX_MAX;
    {
    sm_cursor_t mcur = SM_CURSOR_INIT;
    while ((member = sm_next_member(smap, member, &mcur)) != SM_IDX_MAX)
    {
        ItemPointerData iptr;
        bool    dead;
        const uint8 *this_entry = NULL;
        Size    this_entry_len = 0;

        CHECK_FOR_INTERRUPTS();

        if (has_payload)
        {
            uint16 n_pos;
            Size   step;

            if (entry_ptr + sizeof(uint16) > payload_end)
                goto corrupt;
            memcpy(&n_pos, entry_ptr, sizeof(uint16));
            step = sizeof(uint16) + (Size) n_pos * sizeof(uint32) + bloom_bytes;
            if (step > (Size) (payload_end - entry_ptr))
                goto corrupt;
            this_entry = entry_ptr;
            this_entry_len = step;
            entry_ptr += step;
        }

        pg_tre_unpack_tid(pk, member, &iptr);
        dead = callback(&iptr, callback_state);

        if (dead)
        {
            removed++;
            continue;
        }

        if (keep_n >= keep_cap)
        {
            keep_cap = keep_cap ? keep_cap * 2 : 64;
            keep_tids = (uint64 *) (keep_tids
                ? repalloc(keep_tids, (Size) keep_cap * sizeof(uint64))
                : palloc((Size) keep_cap * sizeof(uint64)));
        }
        keep_tids[keep_n++] = member;

        if (has_payload)
        {
            memcpy(new_payload + new_payload_used, this_entry, this_entry_len);
            new_payload_used += this_entry_len;
        }
    }
    }

    sm_free(smap);

    if (out_remaining)
        *out_remaining = (uint64) keep_n;

    /* Nothing dead: hand back the original blob verbatim. */
    if (removed == 0)
    {
        memcpy(out_buf, in, in_bytes);
        *out_len = in_bytes;
        if (keep_tids)
            pfree(keep_tids);
        if (new_payload)
            pfree(new_payload);
        return 0;
    }

    /* Rebuild the sparsemap from survivors. */
    {
        sm_t *fresh;
        Size    new_sm_size;
        int     k;

        fresh = sm_create((size_t) keep_n * 16 + 1024);
        if (fresh == NULL)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                errmsg("pg_tre: failed to allocate sparsemap for inline vacuum repack")));
        for (k = 0; k < keep_n; k++)
        {
            int retries = 0;
            CHECK_FOR_INTERRUPTS();
            while (sm_add_grow(&fresh, keep_tids[k]) == SM_IDX_MAX)
            {
                if (++retries > 16)
                {
                    sm_free(fresh);
                    ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("pg_tre: inline vacuum repack sm_add_grow exhausted retries")));
                }
            }
        }
        new_sm_size = sm_get_size(fresh);

        if (new_sm_size + new_payload_used > in_bytes)
        {
            /*
             * The repacked survivors are LARGER than the original inline
             * slot, even though we only removed TIDs: dropping a TID from
             * the interior of an RLE run splits it, so a sparsemap with
             * fewer members can serialize a few bytes longer.  Rather
             * than keep the bloated original inline (which never shrinks
             * -- the split is deterministic, so dead TIDs would be stuck
             * until REINDEX), MIGRATE the posting out-of-line: hand the
             * survivor blob back to the caller, which writes it to a
             * dedicated posting leaf (full page budget) and repoints the
             * upper-tree entry.  This actually removes the dead TIDs.
             *
             * out_buf is sized by the caller to the posting-leaf budget,
             * so the (modest) growth fits; guard anyway.
             */
            if (new_sm_size + new_payload_used > out_cap)
            {
                /* Should not happen: a posting that fit an inline slot
                 * cannot exceed a full leaf after only removals.  Be
                 * safe -- keep the original inline, remove nothing. */
                sm_free(fresh);
                memcpy(out_buf, in, in_bytes);
                *out_len = in_bytes;
                if (out_remaining)
                    *out_remaining = (uint64) (keep_n + (int) removed);
                if (keep_tids)
                    pfree(keep_tids);
                if (new_payload)
                    pfree(new_payload);
                return 0;
            }
            memcpy(out_buf, sm_get_data(fresh), new_sm_size);
            if (new_payload_used > 0)
                memcpy(out_buf + new_sm_size, new_payload, new_payload_used);
            *out_len = new_sm_size + new_payload_used;
            if (needs_migration)
                *needs_migration = true;
            /* Survivors were appended in ascending sm_next_member order,
             * so keep_tids is sorted: min = first, max = last. */
            if (mig_min_tid)
                *mig_min_tid = (keep_n > 0) ? keep_tids[0] : 0;
            if (mig_max_tid)
                *mig_max_tid = (keep_n > 0) ? keep_tids[keep_n - 1] : 0;
            if (mig_n_tids)
                *mig_n_tids = (uint64) keep_n;
            if (out_remaining)
                *out_remaining = (uint64) keep_n;
            sm_free(fresh);
            if (keep_tids)
                pfree(keep_tids);
            if (new_payload)
                pfree(new_payload);
            return removed;
        }

        memcpy(out_buf, sm_get_data(fresh), new_sm_size);
        if (new_payload_used > 0)
            memcpy(out_buf + new_sm_size, new_payload, new_payload_used);
        *out_len = new_sm_size + new_payload_used;
        sm_free(fresh);
    }

    if (keep_tids)
        pfree(keep_tids);
    if (new_payload)
        pfree(new_payload);
    return removed;

corrupt:
    sm_free(smap);
    if (keep_tids)
        pfree(keep_tids);
    if (new_payload)
        pfree(new_payload);
    ereport(ERROR,
            (errcode(ERRCODE_DATA_CORRUPTED),
             errmsg("pg_tre: corrupt inline posting payload")));
    return 0;                   /* unreachable */
}

/*
 * Repack all inline postings on one upper-tree leaf page, dropping dead
 * TIDs.  The caller holds an EXCLUSIVE lock on buf.  Rewrites the inline
 * region (concatenated blobs after the entry array) in place -- output
 * is always <= input since we only remove -- refreshes each entry's
 * inline_bytes, fixes pd_lower, WAL-logs the page, and leaves the lock
 * held (caller releases).  Returns the number of TIDs removed across all
 * inline entries; accumulates surviving inline TIDs into *out_remaining.
 */
static uint64
posting_leaf_inline_delete(Relation index, Buffer buf, BlockNumber blkno,
                           IndexBulkDeleteCallback callback,
                           void *callback_state, uint64 *out_remaining)
{
    Page    page;
    PageTreOpaque opq;
    PgTreUpperLeafEntry *entries;
    int     n_entries;
    uint8  *inline_region;
    Size    old_region_used = 0;
    Size    new_region_used = 0;
    uint8  *new_region = NULL;
    uint64  removed = 0;
    int     i;
    bool    any_inline = false;
    GenericXLogState *state;

    /* Read n_entries before GenericXLogRegisterBuffer (to check if empty),
     * but delay reading entries[].inline_bytes until after. */
    page = BufferGetPage(buf);
    opq = PageTreGetOpaque(page);
    n_entries = opq->flags;

    if (n_entries == 0)
        n_entries = (((PageHeader) page)->pd_lower - sizeof(PageHeaderData))
                  / sizeof(PgTreUpperLeafEntry);
    if (n_entries <= 0)
        return 0;

    /* Acquire scratch page. */
    state = GenericXLogStart(index);
    page = GenericXLogRegisterBuffer(state, buf, 0);
    opq = PageTreGetOpaque(page);
    entries = (PgTreUpperLeafEntry *) PageGetContents(page);

    for (i = 0; i < n_entries; i++)
    {
        /*
         * A coalesced entry (PG_TRE_COALESCED_FLAG set in inline_bytes)
         * carries a (flag | slot) marker, NOT a blob length -- it has
         * NO inline blob in this leaf.  Treating its marker as a byte
         * count would read/write far past the page.  Skip it here and
         * preserve it verbatim in the repack loop below.
         */
        if ((entries[i].inline_bytes & PG_TRE_COALESCED_FLAG) != 0)
            continue;
        if (entries[i].inline_bytes > 0)
        {
            any_inline = true;
            old_region_used += entries[i].inline_bytes;
        }
    }
    if (!any_inline)
    {
        GenericXLogAbort(state);
        return 0;
    }

    /* Inline region begins immediately after the entry array. */
    inline_region = (uint8 *) &entries[n_entries];

    /*
     * Bounds-check the region against pd_lower before touching it.  The
     * entry array + inline region together end at pd_lower.
     */
    {
        Size content_off = (char *) inline_region - (char *) page;
        if (content_off + old_region_used > (Size) ((PageHeader) page)->pd_lower)
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_tre: corrupt upper leaf inline region at block %u",
                            blkno)));
    }

    /* Repack each blob into a fresh contiguous region (<= old size for
     * the inline-fit case; a migrated entry contributes 0 inline bytes). */
    new_region = (uint8 *) palloc(old_region_used);
    {
        Size    in_off = 0;
        Size    leaf_budget = posting_leaf_budget();
        uint8  *scratch = (uint8 *) palloc(leaf_budget);
        for (i = 0; i < n_entries; i++)
        {
            Size    blob_in = entries[i].inline_bytes;
            Size    blob_out = 0;
            uint64  blob_remaining = 0;
            bool    needs_migration = false;
            uint64  mig_min = 0, mig_max = 0, mig_n = 0;

            /* Coalesced marker: no inline blob to repack; leave the
             * entry (and its flag|slot inline_bytes) untouched. */
            if ((entries[i].inline_bytes & PG_TRE_COALESCED_FLAG) != 0)
                continue;
            if (blob_in == 0)
                continue;

            removed += repack_inline_posting(pg_tre_tid_packing(index),
                                             inline_region + in_off, blob_in,
                                             scratch, leaf_budget,
                                             &blob_out, callback,
                                             callback_state, &blob_remaining,
                                             &needs_migration,
                                             &mig_min, &mig_max, &mig_n);
            if (needs_migration)
            {
                /*
                 * Survivors don't fit the inline slot after the RLE
                 * split.  Migrate the posting out-of-line: write the
                 * survivor blob to a dedicated posting leaf (full page
                 * budget) and repoint this entry (posting_root = new
                 * leaf, inline_bytes = 0).  The blob contributes 0 bytes
                 * to the inline region now.  The new leaf is WAL'd by
                 * write_single_leaf; the entry rewrite is WAL'd by the
                 * a generic WAL record FPI below.  A crash between leaves the
                 * leaf orphaned (harmless leak) and the entry still
                 * inline (correct), so re-vacuum migrates again.
                 *
                 * The migrated posting drops the per-tuple payload (the
                 * scratch blob is sparsemap + whatever payload survived;
                 * write_single_leaf stores both).  Split the blob the
                 * same way the reader does: sparsemap prefix is
                 * self-describing via sm_open_copy.
                 */
                Size sm_only;
                {
                    sm_t *probe = sm_open_copy(scratch, blob_out, 64);
                    sm_only = (probe != NULL) ? sm_get_size(probe) : blob_out;
                    if (probe != NULL)
                        sm_free(probe);
                }
                BlockNumber mig_blk = write_single_leaf(
                    index, entries[i].trigram_hash,
                    scratch, sm_only,
                    (blob_out > sm_only) ? scratch + sm_only : NULL,
                    (blob_out > sm_only) ? blob_out - sm_only : 0,
                    mig_min, mig_max, mig_n,
                    InvalidBlockNumber);
                entries[i].posting_root = mig_blk;
                entries[i].inline_bytes = 0;
                in_off += blob_in;
                if (out_remaining)
                    *out_remaining += blob_remaining;
                continue;   /* nothing copied into new_region for this entry */
            }
            memcpy(new_region + new_region_used, scratch, blob_out);
            entries[i].inline_bytes = (uint32) blob_out;
            new_region_used += blob_out;
            in_off += blob_in;
            if (out_remaining)
                *out_remaining += blob_remaining;
        }
        pfree(scratch);
    }

    /* Nothing actually removed: drop the rebuilt copy, leave page as-is. */
    if (removed == 0)
    {
        /* entries[].inline_bytes are unchanged on the no-removal path
         * (repack_inline_posting copies the blob verbatim and returns the
         * same length), so the page content is byte-identical. */
        pfree(new_region);
        return 0;
    }

    /* Write the repacked inline region back in place and shrink pd_lower. */
    memcpy(inline_region, new_region, new_region_used);
    ((PageHeader) page)->pd_lower =
        ((char *) inline_region + new_region_used) - (char *) page;
    pfree(new_region);

    GenericXLogFinish(state);

    return removed;
}

/*
 * Repack one posting leaf, dropping dead TIDs.  Returns the number of
 * TIDs removed from this leaf (0 if nothing changed).  *out_remaining
 * receives the surviving TID count.  The caller holds an EXCLUSIVE lock
 * on buf; this routine writes back in place, WAL-logs, and leaves the
 * lock held (the caller releases).
 */
static uint64
posting_leaf_delete(Relation index, Buffer buf, BlockNumber blkno,
                    IndexBulkDeleteCallback callback, void *callback_state,
                    uint64 *out_remaining)
{
    const PgTreTidPacking pk = pg_tre_tid_packing(index);
    Page    page;
    PgTrePostingLeafHeader *hdr;
    uint8  *sm_bytes;
    sm_t *smap;
    Size    bloom_bytes = (PG_TRE_BLOOM_TUPLE_BITS + 7) / 8;
    Size    smap_size;

    /* surviving state */
    uint64 *keep_tids = NULL;
    int     keep_n = 0;
    int     keep_cap = 0;
    uint64  new_min = UINT64_MAX;
    uint64  new_max = 0;
    uint64  removed = 0;

    /* surviving payload, rebuilt as a flat byte stream in rank order */
    bool    has_payload;
    const uint8 *payload_base = NULL;
    const uint8 *payload_end = NULL;
    const uint8 *entry_ptr = NULL;
    uint8  *new_payload = NULL;
    Size    new_payload_used = 0;
    Size    new_payload_cap = 0;

    uint64  member;
    GenericXLogState *state;

    /* Read original page for analysis. */
    page = BufferGetPage(buf);
    hdr = (PgTrePostingLeafHeader *) PageGetContents(page);

    if (!posting_leaf_header_valid(hdr))
        ereport(ERROR,
                (errcode(ERRCODE_DATA_CORRUPTED),
                 errmsg("pg_tre: corrupt posting leaf at block %u", blkno)));

    sm_bytes = (uint8 *) hdr + MAXALIGN(sizeof(*hdr));
    smap_size = hdr->sparsemap_bytes;

    has_payload = (hdr->payload_bytes > 0 && hdr->payload_offset != 0);
    if (has_payload)
    {
        payload_base = (const uint8 *) page + hdr->payload_offset;
        payload_end  = payload_base + hdr->payload_bytes;
        entry_ptr    = payload_base;
        new_payload_cap = hdr->payload_bytes;
        new_payload = (uint8 *) palloc(new_payload_cap > 0 ? new_payload_cap : 1);
    }

    /*
     * Wrap (read-only) the on-page sparsemap to iterate its members in
     * ascending order.  Payload entries are stored in this same rank
     * order, so we walk both in lockstep.
     */
    posting_check_sm_len(smap_size, "leaf", blkno);

    /*
     * Open a copy, never the page itself: sparsemap rewrites legacy shapes
     * (and zeroes the header of bytes it rejects) in the buffer it opens,
     * which on the shared page would be an unlogged change.  A corrupt map
     * must fail loudly; repacking it as though it held no TIDs would turn a
     * corrupt page into permanent silent data loss.
     */
    smap = posting_open_stored_sm(sm_bytes, smap_size);
    if (smap == NULL)
        ereport(ERROR,
                (errcode(ERRCODE_DATA_CORRUPTED),
                 errmsg("pg_tre: corrupt sparsemap in posting leaf "
                        "at block %u during vacuum", blkno),
                 errhint("REINDEX the index to rebuild it.")));

    member = SM_IDX_MAX;
    {
    sm_cursor_t mcur = SM_CURSOR_INIT;
    while ((member = sm_next_member(smap, member, &mcur)) != SM_IDX_MAX)
    {
        ItemPointerData iptr;
        bool    dead;
        const uint8 *this_entry = NULL;
        Size    this_entry_len = 0;

        CHECK_FOR_INTERRUPTS();

        /* Locate this TID's payload entry (variable-length) before we
         * decide to keep or drop, so we can copy it on the keep path. */
        if (has_payload)
        {
            uint16 n_pos;
            Size   step;

            if (entry_ptr + sizeof(uint16) > payload_end)
                goto corrupt;
            memcpy(&n_pos, entry_ptr, sizeof(uint16));
            step = sizeof(uint16)
                 + (Size) n_pos * sizeof(uint32)
                 + bloom_bytes;
            if (step > (Size) (payload_end - entry_ptr))
                goto corrupt;
            this_entry = entry_ptr;
            this_entry_len = step;
            entry_ptr += step;
        }

        pg_tre_unpack_tid(pk, member, &iptr);
        dead = callback(&iptr, callback_state);

        if (dead)
        {
            removed++;
            continue;
        }

        /* Keep this TID. */
        if (keep_n >= keep_cap)
        {
            keep_cap = keep_cap ? keep_cap * 2 : 64;
            keep_tids = (uint64 *) (keep_tids
                ? repalloc(keep_tids, (Size) keep_cap * sizeof(uint64))
                : palloc((Size) keep_cap * sizeof(uint64)));
        }
        keep_tids[keep_n++] = member;
        if (member < new_min) new_min = member;
        if (member > new_max) new_max = member;

        if (has_payload)
        {
            /* Append the preserved entry to the rebuilt payload stream.
             * new_payload_cap == old payload_bytes is always sufficient
             * since we only ever drop entries. */
            Assert(new_payload_used + this_entry_len <= new_payload_cap);
            memcpy(new_payload + new_payload_used, this_entry, this_entry_len);
            new_payload_used += this_entry_len;
        }
    }
    }

    sm_free(smap);

    if (out_remaining)
        *out_remaining = (uint64) keep_n;

    /* Nothing dead in this leaf: leave the page untouched. */
    if (removed == 0)
    {
        if (keep_tids)
            pfree(keep_tids);
        if (new_payload)
            pfree(new_payload);
        return 0;
    }

    /*
     * Rebuild the leaf in place.  Serialize the surviving TIDs into a
     * fresh sparsemap, then lay out header / sparsemap / payload exactly
     * as write_single_leaf() does.  The new content is always <= the old
     * content (we only removed entries), so it fits on the same page.
     */
    {
        uint8  *new_sm_bytes;
        Size    new_sm_size;
        char   *sm_area;
        sm_t *fresh;
        int     k;

        if (keep_n > 0)
        {
            size_t cap = (size_t) keep_n * 16 + 1024;
            fresh = sm_create(cap);
            if (fresh == NULL)
                ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                    errmsg("pg_tre: failed to allocate sparsemap for vacuum repack")));
            for (k = 0; k < keep_n; k++)
            {
                int retries = 0;
                CHECK_FOR_INTERRUPTS();
                while (sm_add_grow(&fresh, keep_tids[k]) == SM_IDX_MAX)
                {
                    if (++retries > 16)
                    {
                        sm_free(fresh);
                        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                            errmsg("pg_tre: vacuum repack sm_add_grow exhausted retries")));
                    }
                }
            }
            new_sm_size = sm_get_size(fresh);
            new_sm_bytes = (uint8 *) palloc(new_sm_size + 16);
            memcpy(new_sm_bytes, sm_get_data(fresh), new_sm_size);
            sm_free(fresh);
        }
        else
        {
            /* Leaf emptied entirely.  Keep a valid empty sparsemap blob;
             * the leaf stays linked in the chain (we do not unlink/free
             * pages in this pass) but matches no TIDs. */
            fresh = sm_create(64);
            if (fresh == NULL)
                ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                    errmsg("pg_tre: failed to allocate empty sparsemap for vacuum repack")));
            new_sm_size = sm_get_size(fresh);
            new_sm_bytes = (uint8 *) palloc(new_sm_size + 16);
            memcpy(new_sm_bytes, sm_get_data(fresh), new_sm_size);
            sm_free(fresh);
            new_min = 0;
            new_max = 0;
        }

        /*
         * The repacked content must never exceed the page budget.  As
         * with the inline path, removing interior TIDs can split an RLE
         * run and make the survivor sparsemap a few bytes larger, so
         * even "only removed" content can grow.  This is checked BEFORE
         * any page mutation, so on (the rare, full-page-budget)
         * overflow we leave the leaf UNTOUCHED rather than abort VACUUM
         * (the "vacuum repack overflow" bug).  The dead TIDs stay in the
         * leaf and are filtered by the authoritative executor recheck (a
         * superset, never a missed match); they are reclaimed on a later
         * VACUUM or by REINDEX.
         */
        if (new_sm_size + new_payload_used > posting_leaf_budget())
        {
            pfree(new_sm_bytes);
            if (keep_tids)
                pfree(keep_tids);
            if (new_payload)
                pfree(new_payload);
            if (out_remaining)
                *out_remaining = (uint64) (keep_n + (int) removed);
            return 0;   /* leaf unchanged; dead TIDs deferred to recheck */
        }

        /* Acquire scratch page for modifications. */
        state = GenericXLogStart(index);
        page = GenericXLogRegisterBuffer(state, buf, 0);
        hdr = (PgTrePostingLeafHeader *) PageGetContents(page);

        /* Header: preserve right_link; refresh min/max/sizes/counts. */
        hdr->min_tid         = new_min;
        hdr->max_tid         = new_max;
        hdr->sparsemap_bytes = (uint32) new_sm_size;
        hdr->n_entries       = (keep_n > UINT16_MAX) ? UINT16_MAX : (uint16) keep_n;
        hdr->_pad            = 0;

        sm_area = (char *) hdr + MAXALIGN(sizeof(*hdr));
        memcpy(sm_area, new_sm_bytes, new_sm_size);
        pfree(new_sm_bytes);

        if (has_payload && new_payload_used > 0)
        {
            char *payload_area = (char *) page + BLCKSZ
                               - MAXALIGN(sizeof(PageTreOpaqueData))
                               - new_payload_used;
            memcpy(payload_area, new_payload, new_payload_used);
            hdr->payload_bytes  = (uint32) new_payload_used;
            hdr->payload_offset = payload_area - (char *) page;
            ((PageHeader) page)->pd_lower = (sm_area + new_sm_size) - (char *) page;
            ((PageHeader) page)->pd_upper = payload_area - (char *) page;
        }
        else
        {
            hdr->payload_bytes  = 0;
            hdr->payload_offset = 0;
            ((PageHeader) page)->pd_lower = (sm_area + new_sm_size) - (char *) page;
            /* Reclaim the former payload region: reset pd_upper to the
             * end of the usable area (start of the opaque trailer) so the
             * whole gap is free space and REGBUF_STANDARD strips it from
             * the FPI. */
            ((PageHeader) page)->pd_upper =
                BLCKSZ - MAXALIGN(sizeof(PageTreOpaqueData));
        }
    }

    if (keep_tids)
        pfree(keep_tids);
    if (new_payload)
        pfree(new_payload);

    GenericXLogFinish(state);

    return removed;

corrupt:
    sm_free(smap);
    if (keep_tids)
        pfree(keep_tids);
    if (new_payload)
        pfree(new_payload);
    ereport(ERROR,
            (errcode(ERRCODE_DATA_CORRUPTED),
             errmsg("pg_tre: corrupt posting payload at block %u", blkno)));
    return 0;                   /* unreachable */
}

/*
 * Delete dead TIDs from one posting tree (the right-link chain rooted at
 * `root`).  Walks the chain with lock coupling: the predecessor leaf is
 * held EXCLUSIVE while the current leaf is locked, repacked and (if it
 * emptied) unlinked.  Coupling is required so an emptied non-head leaf
 * can be spliced out of the chain atomically with respect to other
 * vacuums; concurrent scanners only ever hold one leaf lock at a time so
 * there is no lock-order deadlock.  The chain head is never unlinked (it
 * is referenced from the upper-tree leaf entry); an emptied head simply
 * stays as an empty leaf, as before.
 *
 * Accumulates removed / remaining counts and bumps *pages_visited per
 * leaf seen and *pages_deleted per leaf unlinked (deferred-recycle).
 */
static void
posting_tree_delete(Relation index, BlockNumber root,
                    IndexBulkDeleteCallback callback, void *callback_state,
                    uint64 *tuples_removed, uint64 *tuples_remaining,
                    BlockNumber *pages_visited, BlockNumber *pages_deleted)
{
    BlockNumber cur = root;
    Buffer      prev_buf = InvalidBuffer;   /* predecessor, kept locked */

    while (BlockNumberIsValid(cur))
    {
        Buffer  buf = pg_tre_read(index, cur, PG_TRE_PAGE_POSTING_L,
                                  BUFFER_LOCK_EXCLUSIVE);
        Page    page = BufferGetPage(buf);
        PgTrePostingLeafHeader *hdr =
            (PgTrePostingLeafHeader *) PageGetContents(page);
        BlockNumber next;
        uint64  remaining = 0;
        uint64  removed;
        bool    unlinked = false;

        if (!posting_leaf_header_valid(hdr))
        {
            UnlockReleaseBuffer(buf);
            if (BufferIsValid(prev_buf))
                UnlockReleaseBuffer(prev_buf);
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_tre: corrupt posting leaf at block %u", cur)));
        }
        next = hdr->right_link;

        removed = posting_leaf_delete(index, buf, cur, callback,
                                      callback_state, &remaining);
        if (tuples_removed)
            *tuples_removed += removed;
        if (tuples_remaining)
            *tuples_remaining += remaining;
        if (pages_visited)
            (*pages_visited)++;

        /*
         * If this non-head leaf is now empty, splice it out of the chain
         * and mark it deleted (deferred recycle).  We need the
         * predecessor still locked to retarget its right_link.  The head
         * (prev_buf == Invalid) is never unlinked.
         */
        if (remaining == 0 && BufferIsValid(prev_buf))
        {
            posting_leaf_unlink(index, prev_buf, buf, cur);
            unlinked = true;
            if (pages_deleted)
                (*pages_deleted)++;
        }

        if (unlinked)
        {
            /*
             * prev_buf->right_link now points at `next`; keep prev_buf
             * locked as the predecessor for the next iteration and drop
             * the just-unlinked page.
             */
            UnlockReleaseBuffer(buf);
        }
        else
        {
            /* Advance the coupling window: this leaf becomes prev. */
            if (BufferIsValid(prev_buf))
                UnlockReleaseBuffer(prev_buf);
            prev_buf = buf;
        }
        cur = next;
    }

    if (BufferIsValid(prev_buf))
        UnlockReleaseBuffer(prev_buf);
}

/*
 * Physically reclaim deleted posting leaves into the index FSM.  Called
 * from amvacuumcleanup.  Sweeps every block of the main fork; any
 * POSTING_L page flagged PG_TRE_LEAF_DELETED whose deletion XID is old
 * enough that no snapshot could still reach it via a pre-unlink
 * right_link is re-initialized as a blank page (WAL-logged) and recorded
 * free.  Returns the number of pages recycled into the FSM; *out_pending
 * (optional) receives the count of deleted pages NOT yet recyclable
 * (still within the visibility horizon).
 */
BlockNumber
pg_tre_posting_recycle_deleted(Relation index, Relation heaprel,
                               BlockNumber *out_pending)
{
    BlockNumber nblocks = RelationGetNumberOfBlocks(index);
    BlockNumber blk;
    BlockNumber recycled = 0;
    BlockNumber pending = 0;
    bool        any_recorded = false;

    for (blk = 1; blk < nblocks; blk++)   /* block 0 is meta */
    {
        Buffer  buf;
        Page    page;
        PageTreOpaque opq;

        CHECK_FOR_INTERRUPTS();

        buf = ReadBuffer(index, blk);
        LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
        page = BufferGetPage(buf);

        if (PageIsNew(page))
        {
            UnlockReleaseBuffer(buf);
            continue;
        }

        opq = PageTreGetOpaque(page);
        if (opq->page_kind != PG_TRE_PAGE_POSTING_L ||
            !(opq->flags & PG_TRE_LEAF_DELETED))
        {
            UnlockReleaseBuffer(buf);
            continue;
        }

        /*
         * Deleted leaf.  Recyclable only once its deletion XID is below
         * the global removable horizon -- i.e. no snapshot still running
         * could have begun a scan that copied a right_link pointing here
         * before the unlink.  This is exactly nbtree's safexid gate.
         */
        if (!GlobalVisCheckRemovableFullXid(heaprel, posting_leaf_deleted_xid(page)))
        {
            pending++;
            UnlockReleaseBuffer(buf);
            continue;
        }

        /* Re-initialize as a blank page and WAL-log, then record free. */
        {
            GenericXLogState *state;

            state = GenericXLogStart(index);
            page = GenericXLogRegisterBuffer(state, buf, 0);
            pg_tre_page_init(page, BLCKSZ, PG_TRE_PAGE_POSTING_L);
            GenericXLogFinish(state);
        }
        UnlockReleaseBuffer(buf);

        RecordFreeIndexPage(index, blk);
        any_recorded = true;
        recycled++;
    }

    if (any_recorded)
        IndexFreeSpaceMapVacuum(index);

    if (out_pending)
        *out_pending = pending;
    return recycled;
}

/*
 * Recursively walk the upper tree collecting posting roots and deleting
 * dead TIDs from each.  `blk` is the current upper-tree page.  Internal
 * pages dispatch to children; leaf pages enumerate their entries.
 *
 * Inline postings (posting_root == InvalidBlockNumber, inline_bytes > 0)
 * are repacked in place on the leaf page itself (see
 * posting_leaf_inline_delete); their surviving TIDs are counted into
 * *tuples_remaining, so num_index_tuples is now exact.
 */
static void
posting_upper_walk(Relation index, BlockNumber blk,
                   IndexBulkDeleteCallback callback, void *callback_state,
                   uint64 *tuples_removed, uint64 *tuples_remaining,
                   BlockNumber *posting_pages, BlockNumber *pages_deleted)
{
    Buffer  buf;
    Page    page;
    PageTreOpaque opq;

    CHECK_FOR_INTERRUPTS();

    /*
     * Lock EXCLUSIVE up front: internal pages downgrade-by-releasing
     * before recursing, but leaf pages may need to rewrite inline blobs
     * in place, so we cannot use a SHARE lock for them.  We do not know
     * the page kind until we read it; taking EXCLUSIVE unconditionally is
     * simplest and the upper tree is tiny relative to posting trees.
     */
    buf = pg_tre_read(index, blk, PG_TRE_PAGE_INVALID, BUFFER_LOCK_EXCLUSIVE);
    page = BufferGetPage(buf);
    opq = PageTreGetOpaque(page);

    if (opq->page_kind == PG_TRE_PAGE_UPPER)
    {
        /* Internal node: collect child block numbers, then recurse after
         * releasing this page's lock (avoid holding locks across the
         * descent / posting-tree exclusive locks). */
        PgTreVacUpperInternalEntry *entries =
            (PgTreVacUpperInternalEntry *) PageGetContents(page);
        int n = (((PageHeader) page)->pd_lower - sizeof(PageHeaderData))
              / sizeof(PgTreVacUpperInternalEntry);
        BlockNumber *children = NULL;
        int i;

        if (n > 0)
        {
            children = (BlockNumber *) palloc((Size) n * sizeof(BlockNumber));
            for (i = 0; i < n; i++)
                children[i] = entries[i].child_blk;
        }
        UnlockReleaseBuffer(buf);

        for (i = 0; i < n; i++)
            posting_upper_walk(index, children[i], callback, callback_state,
                               tuples_removed, tuples_remaining, posting_pages,
                               pages_deleted);
        if (children)
            pfree(children);
        return;
    }

    if (opq->page_kind == PG_TRE_PAGE_UPPER_L)
    {
        /* Leaf node: collect posting roots, repack inline postings in
         * place (while we still hold the exclusive lock), then release
         * before descending into the out-of-line posting trees. */
        PgTreUpperLeafEntry *entries =
            (PgTreUpperLeafEntry *) PageGetContents(page);
        int n = opq->flags;
        BlockNumber *roots = NULL;
        int roots_n = 0;
        uint64 inline_removed;
        int i;

        if (n == 0)
            n = (((PageHeader) page)->pd_lower - sizeof(PageHeaderData))
              / sizeof(PgTreUpperLeafEntry);

        if (n > 0)
        {
            roots = (BlockNumber *) palloc((Size) n * sizeof(BlockNumber));
            for (i = 0; i < n; i++)
            {
                /*
                 * Skip coalesced entries: their posting_root is the
                 * block of a shared PG_TRE_PAGE_POSTING_COALESCED page,
                 * NOT a posting-tree root, so it must not be fed to
                 * posting_tree_delete (which would walk it as a posting
                 * tree -- wrong page kind).  Dead TIDs in a coalesced
                 * posting are not reclaimed here; they are filtered by
                 * the executor recheck (correct, just not space-
                 * reclaimed), and a later merge that touches the
                 * trigram rebuilds it as a dedicated leaf.  Full
                 * coalesced-page reclaim is posting-page-coalescing
                 * Phase 4.
                 */
                if ((entries[i].inline_bytes & PG_TRE_COALESCED_FLAG) != 0)
                    continue;
                /* Out-of-line posting trees are handled after release. */
                if (BlockNumberIsValid(entries[i].posting_root))
                    roots[roots_n++] = entries[i].posting_root;
            }
        }

        /* Repack inline postings in place under the exclusive lock. */
        inline_removed = posting_leaf_inline_delete(index, buf, blk, callback,
                                                    callback_state,
                                                    tuples_remaining);
        if (tuples_removed)
            *tuples_removed += inline_removed;

        UnlockReleaseBuffer(buf);

        for (i = 0; i < roots_n; i++)
            posting_tree_delete(index, roots[i], callback, callback_state,
                                tuples_removed, tuples_remaining,
                                posting_pages, pages_deleted);
        if (roots)
            pfree(roots);
        return;
    }

    /* Unexpected page kind: release and ignore (defensive). */
    UnlockReleaseBuffer(buf);
}

/*
 * Top-level bulk delete entry point used by ambulkdelete().  Walks every
 * posting tree reachable from the upper tree, stripping TIDs the
 * callback reports dead.  Returns the number of TIDs removed; reports
 * the surviving TID count via *out_remaining, the number of posting leaf
 * pages visited via *out_pages, and the number of emptied leaves unlinked
 * from their chains (marked deleted, awaiting recycle) via *out_deleted.
 * All out-params are optional.
 */
uint64
pg_tre_posting_bulk_delete(Relation index,
                           IndexBulkDeleteCallback callback,
                           void *callback_state,
                           uint64 *out_remaining,
                           BlockNumber *out_pages,
                           BlockNumber *out_deleted)
{
    uint64  tuples_removed = 0;
    uint64  tuples_remaining = 0;
    BlockNumber posting_pages = 0;
    BlockNumber pages_deleted = 0;

    PgTreRunIter *it;
    PgTreRun    run;
    BlockNumber *seen = NULL;
    int         n_seen = 0, cap_seen = 0, i;

    /*
     * Every live run, not just the base tree: with pg_tre.flush_to_run the
     * pending list drains into catalog runs, and a dead TID left in one
     * outlives its heap tuple exactly as an unmerged pending entry did.
     * Runs can share a root (tre_debug_append_run aliases the base), so
     * walk each root once.
     */
    it = pg_tre_run_catalog_open(index);
    while (pg_tre_run_catalog_next(it, &run))
    {
        if (!BlockNumberIsValid(run.root_upper))
            continue;
        for (i = 0; i < n_seen; i++)
            if (seen[i] == run.root_upper)
                break;
        if (i < n_seen)
            continue;
        if (n_seen == cap_seen)
        {
            cap_seen = cap_seen ? cap_seen * 2 : 8;
            seen = seen ? repalloc(seen, cap_seen * sizeof(BlockNumber))
                        : palloc(cap_seen * sizeof(BlockNumber));
        }
        seen[n_seen++] = run.root_upper;

        posting_upper_walk(index, run.root_upper, callback, callback_state,
                           &tuples_removed, &tuples_remaining, &posting_pages,
                           &pages_deleted);
    }
    pg_tre_run_catalog_close(it);
    if (seen)
        pfree(seen);

    if (out_remaining)
        *out_remaining = tuples_remaining;
    if (out_pages)
        *out_pages = posting_pages;
    if (out_deleted)
        *out_deleted = pages_deleted;
    return tuples_removed;
}
