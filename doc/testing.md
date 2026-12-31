# pg_tre Testing Guide

This document describes how to run the pg_tre test suite,
which consists of SQL regression tests, TAP tests (Test
Anything Protocol), and shell-based tests for replication
and stress.

## Overview

pg_tre has three test suites:

1. **SQL Regression Tests** (`test/sql/*.sql`) — Functional
   correctness tests that run SQL queries and compare
   output against expected results.  Driven by
   `scripts/run-regress.sh` or `make localcheck`.
2. **TAP Tests** (`tap/*.pl`) — Integration tests for
   durability, concurrency, and replication using
   `PostgreSQL::Test::Cluster`.  Driven by `make tap`.
3. **Shell Tests** (`test/scripts/*.sh`) — Multi-cluster
   tests modeled on `pg_textsearch`'s shell-test pattern,
   sharing infrastructure via `test/scripts/lib.sh`.
   Currently:
   - `wal_audit.sh` — verifies WAL records are well-formed
     and that crash recovery preserves the index.
   - `replication.sh` — primary + streaming standby
     differential check across catchup, restart, and
     incremental writes.
   - `stress.sh` — N-iteration mixed-workload run with
     RSS ceiling, postmaster-alive check, and
     differential idx-vs-seq check at the end of every
     iteration.

## Prerequisites

### For Regression Tests

- PostgreSQL 18+ built and installed (via PG_CONFIG)
- pg_tre extension compiled and installed
- Running PostgreSQL instance

### For TAP Tests

- All regression test prerequisites
- Perl 5.x with Test::More and Test::Harness
- PostgreSQL::Test::Cluster module (the `make tap` target
  picks up the right path via `PG_TAP_PERL5LIB`).
- `prove` command-line test runner

### For Shell Tests

- All regression test prerequisites
- `pg_basebackup`, `pg_walinspect` (for `replication.sh`
  and `wal_audit.sh`)
- The shell tests `initdb` their own clusters on private
  ports under `$TMPDIR` (or `/tmp`); they do not require
  a running PG instance.

## Running Regression Tests

### Method 1: Using the Convenience Script

```bash
PG_CONFIG=~/.pgrx/18.3/pgrx-install/bin/pg_config scripts/run-regress.sh
```

This script:
- Creates a temporary database `contrib_regression`
- Runs each test SQL file through psql
- Compares output against expected results
- Reports ok/FAIL for each test

### Method 2: Using the Makefile

```bash
PG_CONFIG=~/.pgrx/18.3/pgrx-install/bin/pg_config make localcheck
```

This invokes `scripts/run-regress.sh` via the Makefile.

### Current Regression Tests

| Test | Coverage |
|------|----------|
| `pg_tre.sql` | Extension creation, legacy UDFs, basic index creation |
| `parser.sql` | Regex parser, AST construction, tokenization |
| `scan_exact.sql` | k=0 exact regex scanning, differential tests |
| `incremental.sql` | INSERT, pending list, VACUUM, overlay scans |
| `p5_read.sql` | k>0 approximate matching, tiling, tier-3 bloom |
| `planner.sql` | Cost estimation, selectivity, plan choice |
| `planner_auto.sql` | Planner auto-tuning, metapage cardinalities |
| `p6_safety.sql` | DoS limits, pattern validation, error handling |
| `utf8.sql` | UTF-8 text handling, multibyte characters |
| `tier3.sql` | Per-tuple bloom filter validation |
| `dnf_resolution.sql` | DNF (tiled alternatives) AND/OR correctness |

Expected result: all tests report `ok`.

## Running TAP Tests

```bash
PG_CONFIG=/path/to/pg_config make tap
```

This runs every `tap/*.pl`:

| Test | Coverage |
|------|----------|
| `build_memory.pl` | `CREATE INDEX` memory does not grow with the size of toasted text (Linux only) |
| `concurrency.pl` | 4 writers, 2 readers, and a vacuumer for 15 seconds, then index vs. seq scan |
| `crash_recovery.pl` | 2 cycles of `kill -9` under write load, then index vs. seq scan after WAL replay |
| `fsm_stale.pl` | INSERT does not hang on a stale free space map after a crash (needs `pg_freespacemap`) |
| `pending_limit.pl` | `pending_list_limit` merges under concurrent writers, readers, and VACUUM |
| `replication.pl` | A streaming standby answers like its primary, before and after promotion |
| `scan_cancel.pl` | A cancelled pending-list scan does not crash the backend |
| `sm_short_len.pl` | A corrupt posting length raises an error instead of an over-read (needs `pageinspect`) |
| `unlogged_crash.pl` | An UNLOGGED index is usable after crash recovery |

Together they take 4 to 5 minutes.

### Phase 7 Tests (test/t/)

The `test/t/` directory contains the earlier Phase 7 tests that are currently blocked by bugs:

```bash
PG_CONFIG=~/.pgrx/18.3/pgrx-install/bin/pg_config make tapcheck
```

These tests (`001_crash_recovery.pl`, `002_replica.pl`, etc.) were written during Phase 7 but cannot run yet due to pre-existing issues in ambuild and function exports. They are retained for historical context and will be re-enabled once those bugs are fixed.

**Do not use `make tapcheck` for v1.0.0 validation.** Use `make tap` instead.

## Full Test Suite

To run everything (regression + TAP):

```bash
PG_CONFIG=~/.pgrx/18.3/pgrx-install/bin/pg_config scripts/release-check.sh
```

This script runs:
1. Clean build with warning check
2. Installation
3. All regression tests
4. All TAP tests (tap/), only with `RELEASE_CHECK_TAP=1`
5. Quick benchmark smoke test
6. Git artifact check

Expected result: `All checks passed. Ready to tag.`

## Troubleshooting

### "prove not found"

Install Test::Harness:
```bash
cpan Test::Harness
# or on Debian/Ubuntu:
sudo apt-get install libtest-harness-perl
```

### "Can't locate PostgreSQL/Test/Cluster.pm"

The PostgreSQL TAP modules are usually installed with PostgreSQL. Check:
```bash
find $(pg_config --libdir) -name Cluster.pm
```

If missing, you may need to install PostgreSQL development packages or rebuild PostgreSQL with `--enable-tap-tests`.

### TAP test hangs

TAP tests create temporary PostgreSQL instances. If a test hangs:
1. Check available ports (tests auto-assign ports)
2. Check disk space (each test creates a temp data directory)
3. Check for orphaned postgres processes (`ps aux | grep postgres`)

### TAP test fails with "could not connect"

Ensure your firewall allows local connections and that PostgreSQL can bind to loopback interfaces.

### "Index scan != seq scan"

This indicates a correctness bug in the index. The test output will show which pattern failed and the mismatched row counts. File an issue with:
- The failing pattern
- The full test log
- Output of `git log --oneline -10`

## Test Development

### Adding a Regression Test

1. Create `test/sql/my_test.sql`
2. Run `scripts/run-regress.sh my_test`.  It fails because there is no expected
   file yet, and leaves the output in `test/results/my_test.out`
3. Check that output, then copy it to `test/expected/my_test.out`
4. Add `my_test` to `REGRESS` in the Makefile and to the test list in
   `scripts/run-regress.sh`
5. Run `make localcheck` to verify

### Adding a TAP Test

1. Create `tap/my_test.pl` following the structure of existing tests
2. Use `PostgreSQL::Test::Cluster->new('my_test')` for isolation
3. Add `use Test::More; done_testing();` for proper TAP output
4. Verify with `prove -v tap/my_test.pl`

## Continuous Integration

The workflows run on the GitHub mirror:

- `ci.yml`, `build-and-test`: `scripts/run-regress.sh` on PostgreSQL 17, 18,
  and 19, built with gcc and clang.
- `ci.yml`, `nix-clang-tap`: every `tap/*.pl` on PostgreSQL 17, 18, and 19,
  against the extension the flake builds.
- `nightly-stress.yml`: the shell tests, and `tap/crash_recovery.pl` against
  the PGDG PostgreSQL 18 server.

## Performance Notes

- Regression tests run in **< 10 seconds** (single psql session, small fixtures)
- TAP tests take 4 to 5 minutes
- Use `make localcheck` for quick iteration during development
- Use `scripts/release-check.sh` for full gate before commits

## Test Coverage Summary

| Area | Regression | TAP | Total |
|------|------------|-----|-------|
| Index creation | ✓ | | 1 |
| Exact regex (k=0) | ✓ | | 1 |
| Approximate (k>0) | ✓ | | 1 |
| Incremental writes | ✓ | ✓ | 2 |
| VACUUM | ✓ | ✓ | 2 |
| Planner integration | ✓ | | 2 |
| Concurrency | | ✓ | 1 |
| Streaming replication | | ✓ | 1 |
| Crash recovery | | ✓ | 1 |
| UTF-8 | ✓ | | 1 |
| Bloom filters | ✓ | | 1 |
| DNF correctness | ✓ | | 1 |
