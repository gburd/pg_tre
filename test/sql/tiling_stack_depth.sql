-- A k>0 (approximate) %~~ query whose pattern is a pathologically long
-- literal run must raise a clean "stack depth limit exceeded" error, not
-- crash the backend.  The k>0 extraction path (tiling.c linearize_literals)
-- walks the literal-concat AST recursively; without check_stack_depth() a
-- long pattern overflowed the C stack (SIGSEGV + cluster restart).  The
-- k=0 extractor has guarded this via lin_append_node (extract.c); this
-- test covers the k>0 (tiling) path.
\set VERBOSITY terse
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_tre;

CREATE TABLE tsd_t (body text);
INSERT INTO tsd_t VALUES ('hello world');
CREATE INDEX tsd_idx ON tsd_t USING tre (body);
SET enable_seqscan = off;

-- Rejected cleanly (before the fix this SIGSEGV'd the backend).
SELECT count(*) FROM tsd_t WHERE body %~~ tre_pattern(repeat('a', 200000), 1);

-- The session is still alive and usable after the rejection.
SELECT 1 AS alive;

RESET enable_seqscan;
DROP TABLE tsd_t;
