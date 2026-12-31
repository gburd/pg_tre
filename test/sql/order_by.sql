-- test/sql/order_by.sql
-- Regression test for the index-side ORDER BY <@> path added in
-- 1.4.0-dev (amcanorderbyop=true + amgettuple).
--
-- The pg_tre access method now answers
--     SELECT ... WHERE body %~~ pat ORDER BY body <@> pat LIMIT N
-- by streaming TIDs in ascending distance order from the index AM
-- itself, with no executor-side Sort.

CREATE EXTENSION IF NOT EXISTS pg_tre;

DROP TABLE IF EXISTS ob_t CASCADE;
CREATE TABLE ob_t (id serial PRIMARY KEY, body text);

-- A controlled mix:  rows with exact-match 'foobar' (dist 0), one-edit
-- variants 'fobar'/'foobaar'/'fooba'/'fooobar' (dist 1), two-edit
-- variants (dist 2), and a large pool of bystander rows that contain
-- entirely unrelated trigrams (no match within k=2 budget).
INSERT INTO ob_t (body) VALUES
    ('exact foobar match alpha'),         -- dist 0
    ('exact foobar match beta'),          -- dist 0
    ('exact foobar match gamma'),         -- dist 0
    ('one-edit fobar variant'),           -- dist 1 (deletion)
    ('one-edit foobaar variant'),         -- dist 1 (insertion)
    ('one-edit fooba variant'),           -- dist 1 (deletion at end)
    ('one-edit fooxbar variant'),         -- dist 1 (insertion middle)
    ('two-edit fxxbar variant'),          -- dist 2
    ('two-edit fboar variant'),           -- dist 2
    ('two-edit foxbat variant');          -- dist 2

-- Filler rows that share no useful trigrams with 'foobar'.
INSERT INTO ob_t (body)
SELECT 'unrelated bystander row ' || g || ' xyzzy'
FROM generate_series(1, 200) AS g;

-- Suppress the version-varying build-progress NOTICEs (trigram/posting
-- counts) so the expected file is stable across PG majors.
SET client_min_messages = warning;
CREATE INDEX ob_idx ON ob_t USING tre (body);
ANALYZE ob_t;

-- ----------------------------------------------------------------
-- 1. Plan shape: index-driven ordered scan, no executor Sort.
--    With k=0 the trigram extraction is non-trivial so the index
--    drives the scan (no always_true fallback).  Version-robust:
--    probe the plan tree for an Index Scan carrying an Order By and
--    the absence of any Sort node, via a single text token (no exact
--    plan-shape dump, which differs across PG majors).
-- ----------------------------------------------------------------
SET enable_seqscan = off;
SET enable_bitmapscan = off;

CREATE FUNCTION ob_index_ordered(q text) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE r record; plan jsonb; txt text;
BEGIN
  FOR r IN EXECUTE 'EXPLAIN (FORMAT JSON) ' || q LOOP
    plan := r."QUERY PLAN";
  END LOOP;
  txt := plan::text;
  RETURN txt ILIKE '%Index Scan%'
     AND txt ILIKE '%Order By%'
     AND txt NOT ILIKE '%"Node Type": "Sort"%';
END $$;
SELECT CASE WHEN ob_index_ordered($$
         SELECT id FROM ob_t
         WHERE body %~~ tre_pattern('foobar', 0)
         ORDER BY body <@> tre_pattern('foobar', 0)
         LIMIT 5$$)
            THEN 'index_ordered_no_sort' ELSE 'sort_or_seq' END AS plan_shape;
DROP FUNCTION ob_index_ordered(text);

-- ----------------------------------------------------------------
-- 2. Result correctness: rows in ascending distance order.
--    With k=0 we only see exact-substring matches (dist 0 rows).
--    Tie-break on id for deterministic output.
-- ----------------------------------------------------------------
SELECT id, body, body <@> tre_pattern('foobar', 0) AS dist
FROM ob_t
WHERE body %~~ tre_pattern('foobar', 0)
ORDER BY body <@> tre_pattern('foobar', 0) ASC, id ASC
LIMIT 10;

-- ----------------------------------------------------------------
-- 3. Cross-check against seq-scan + executor sort: same top-N rows.
-- ----------------------------------------------------------------
SET enable_seqscan = on;
SET enable_indexscan = off;
SET enable_bitmapscan = off;

SELECT id, body, body <@> tre_pattern('foobar', 0) AS dist
FROM ob_t
WHERE body %~~ tre_pattern('foobar', 0)
ORDER BY body <@> tre_pattern('foobar', 0) ASC, id ASC
LIMIT 10;

-- ----------------------------------------------------------------
-- 4. The two paths must agree on the top-5 ID list.
-- ----------------------------------------------------------------
SET enable_seqscan = off;
SET enable_indexscan = on;
SET enable_bitmapscan = off;

WITH idx AS (
    SELECT id FROM ob_t
    WHERE body %~~ tre_pattern('foobar', 0)
    ORDER BY body <@> tre_pattern('foobar', 0) ASC, id ASC
    LIMIT 5
), seq AS (
    SELECT id FROM ob_t
    WHERE body %~~ tre_pattern('foobar', 0)
    ORDER BY tre_distance(body, tre_pattern('foobar', 0)) ASC, id ASC
    LIMIT 5
)
SELECT (SELECT array_agg(id ORDER BY id) FROM idx) =
       (SELECT array_agg(id ORDER BY id) FROM seq)
       AS top5_matches;

-- ----------------------------------------------------------------
-- 5. The index order must equal the sort's in every case below: rows
--    updated since the index was built, rows that the ORDER BY pattern
--    does not match (NULL distance, last), a second sort key, weighted
--    edit costs, and an index on an expression.
-- ----------------------------------------------------------------
CREATE TABLE ob_u (id int, s text, n int) WITH (fillfactor = 50);
INSERT INTO ob_u VALUES (1, 'Needle timexxt'), (2, 'Needle timeout'),
    (3, 'Needle timxout'), (4, 'Needle timeot'), (5, 'Needle timeoout'),
    (6, 'Needle zzz');
INSERT INTO ob_u SELECT g, md5(g::text) FROM generate_series(7, 5000) g;
CREATE INDEX ob_u_s ON ob_u USING tre (s);
CREATE INDEX ob_u_lower ON ob_u USING tre (lower(s));
UPDATE ob_u SET n = 1 WHERE id IN (2, 5);
ANALYZE ob_u;

CREATE FUNCTION ob_agree(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE idx text; srt text; line text; ordered bool := false;
BEGIN
  q := 'SELECT string_agg(id || '':'' || coalesce(d::text, ''null''), '' '') '
       'FROM (' || q || ' LIMIT 10) x';
  PERFORM set_config('enable_seqscan', 'off', true),
          set_config('enable_bitmapscan', 'off', true),
          set_config('enable_sort', 'off', true),
          set_config('enable_incremental_sort', 'off', true),
          set_config('enable_indexscan', 'on', true);
  FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    ordered := ordered OR line LIKE '%Order By%';
  END LOOP;
  EXECUTE q INTO idx;
  PERFORM set_config('enable_seqscan', 'on', true),
          set_config('enable_sort', 'on', true),
          set_config('enable_indexscan', 'off', true);
  EXECUTE q INTO srt;
  RETURN CASE WHEN NOT ordered THEN 'not index-ordered'
              WHEN idx = srt THEN 'agree: ' || idx
              ELSE 'DIFFER: index ' || idx || ' sort ' || srt END;
END $$;
SELECT ob_agree($$SELECT id, s <@> tre_pattern('timeout', 2) AS d FROM ob_u
  WHERE s %~~ tre_pattern('Needle', 0)
  ORDER BY s <@> tre_pattern('timeout', 2), s <@> tre_pattern('oout', 1)$$);
SELECT ob_agree($$SELECT id, s <@> tre_pattern('timeout', 6, 1, 3, 5) AS d
  FROM ob_u WHERE s %~~ tre_pattern('Needle', 0)
  ORDER BY s <@> tre_pattern('timeout', 6, 1, 3, 5)$$);
SELECT ob_agree($$SELECT id, lower(s) <@> tre_pattern('needle timeout', 1) AS d
  FROM ob_u WHERE lower(s) %~~ tre_pattern('needle', 0)
  ORDER BY lower(s) <@> tre_pattern('needle timeout', 1)$$);

-- A partial index: its expression fails on the rows it leaves out.
CREATE TABLE ob_j (id int, kind text, s text);
INSERT INTO ob_j VALUES (1, 'json', '{"a": "Needle timeout"}'),
    (2, 'json', '{"a": "Needle timxout"}'), (3, 'text', 'Needle, not json');
CREATE INDEX ob_j_a ON ob_j USING tre ((s::jsonb ->> 'a')) WHERE kind = 'json';
SELECT ob_agree($$SELECT id, (s::jsonb ->> 'a') <@> tre_pattern('timeout', 1) AS d
  FROM ob_j WHERE kind = 'json' AND (s::jsonb ->> 'a') ILIKE '%needle%'
  ORDER BY (s::jsonb ->> 'a') <@> tre_pattern('timeout', 1)$$);

-- A pattern stored in a table has a short varlena header.
CREATE TABLE ob_p AS SELECT tre_pattern('timeout', 2) AS p;
SELECT 'Needle timxout' <@> p AS stored_pattern FROM ob_p;
DROP TABLE ob_u, ob_p, ob_j;
DROP FUNCTION ob_agree(text);

-- Cleanup
RESET enable_seqscan;
RESET enable_indexscan;
RESET enable_bitmapscan;
DROP TABLE ob_t CASCADE;
