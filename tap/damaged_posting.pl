#!/usr/bin/env perl
# tap/damaged_posting.pl -- a damaged posting must raise DATA_CORRUPTED in the
# scan and in the pending-list merge.  Reading it as "this trigram has no rows"
# would drop rows from a query, and a merge would drop them for good.
#
# Planning also reads postings, to estimate selectivity, but stops at a cap;
# so the test damages the last leaf of each long chain, which only the scan and
# the merge reach.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('pg_tre_damaged');
$node->init(extra => $node->pg_version >= 18 ? ['--no-data-checksums'] : []);
$node->append_conf('postgresql.conf', "autovacuum = off\n");
$node->start;
$node->safe_psql('postgres', q{
    CREATE EXTENSION pg_tre;
    CREATE EXTENSION pageinspect;
    CREATE TABLE t (id int, s text);
    -- Irregular gaps keep the posting from collapsing into runs.
    INSERT INTO t SELECT g, CASE WHEN hashint4(g) % 3 = 0 THEN 'hotword'
                                 ELSE 'other' END || repeat(' pad', 8)
      FROM generate_series(1, 400000) g;
    CREATE INDEX t_tre ON t USING tre (s);
    CHECKPOINT;
});

my $count = q{SELECT count(*) FROM t WHERE s ~ 'hotword'};
my $truth = $node->safe_psql('postgres',
    "SET enable_indexscan = off; SET enable_bitmapscan = off; $count");
my $scan = "SET enable_seqscan = off; $count";
is($node->safe_psql('postgres', $scan), $truth, "healthy index: $truth rows");

# Posting leaves (page_kind 5) with their right_link, the header's first field.
my $nblocks = $node->safe_psql('postgres',
    q{SELECT pg_relation_size('t_tre') / 8192});
my %next = map { split /\|/ } split /\n/, $node->safe_psql('postgres', qq{
    SELECT b, get_byte(p, 24) + 256 * get_byte(p, 25) + 65536 * get_byte(p, 26)
      FROM generate_series(1, $nblocks - 1) b,
           LATERAL get_raw_page('t_tre', b) p
     WHERE get_byte(p, 8192 - 8) + 256 * get_byte(p, 8192 - 7) = 5});
my @tails = grep { !exists $next{ $next{$_} } } keys %next;
my %linked = map { $_ => 1 } grep { exists $next{$_} } values %next;
@tails = grep { $linked{$_} } @tails;
cmp_ok(scalar @tails, '>', 0,
       scalar(@tails) . " chains of two or more leaves");

my $path = $node->data_dir . '/' . $node->safe_psql('postgres',
    q{SELECT pg_relation_filepath('t_tre')});
my $hdr_off = 24;              # PgTrePostingLeafHeader, after the page header
my $map_off = $hdr_off + 40;   # the sparsemap, after that

# Rewrite bytes of the index with the server down.  Takes [offset, bytes] pairs.
sub patch_index
{
    my ($file, @edits) = @_;
    $node->stop;
    open my $fh, '+<', $file or die "open $file: $!";
    binmode $fh;
    for my $e (@edits)
    {
        seek $fh, $e->[0], 0;
        print $fh $e->[1];
    }
    close $fh;
    $node->start;
}

sub fails_like
{
    my ($sql, $re, $what) = @_;
    my ($ret, $out, $err) = $node->psql('postgres', $sql);
    isnt($ret, 0, "$what fails") or diag("returned: $out");
    like($err, $re, "$what reports the damage");
}

# Not damage: two neighbouring leaves with no rows left.  A scan sees this when
# it follows a link that it read before VACUUM emptied and unlinked them.  It
# must still return the rows of the other leaves.
my @heads = grep { my $b = $_; !grep { $_ == $b } values %next } keys %next;
my @empty;
for my $h (@heads)
{
    my @chain = ($h);
    push @chain, $next{ $chain[-1] } while exists $next{ $next{ $chain[-1] } };
    push @empty, @chain[2, 3] if @chain > 4;
}
cmp_ok(scalar @empty, '>', 0, scalar(@empty) . ' leaves to empty');
$node->stop;
my $pristine = "$path.pristine";
PostgreSQL::Test::Utils::system_or_bail('cp', $path, $pristine);
$node->start;
patch_index($path, map { ([ $_ * 8192 + $hdr_off + 24, pack('V', 8) ],
                          [ $_ * 8192 + $map_off, pack('V V', 0, 0) ]) } @empty);
my $partial = $node->safe_psql('postgres', $scan);
cmp_ok($partial, '>', $truth / 2, "two empty leaves in a row hide nothing else ($partial)");

# An impossible chunk count, and a map cut short by one word.
my $leaf_error = qr/corrupt sparsemap in posting leaf at block \d+/;
my %damage = (
    'bad chunk count' => sub { [ $_[0] * 8192 + $map_off, pack('V V', 0x00FFFFFF, 0) ] },
    'truncated map' => sub { [ $_[0] * 8192 + $hdr_off + 24, pack('V', $_[1] - 8) ] });
my %len = map { split /\|/ } split /\n/, $node->safe_psql('postgres', qq{
    SELECT b, get_byte(p, 48) + 256 * get_byte(p, 49)
      FROM unnest(ARRAY[@{[ join ',', @tails ]}]) b,
           LATERAL get_raw_page('t_tre', b) p});
for my $kind (sort keys %damage)
{
    $node->stop;
    PostgreSQL::Test::Utils::system_or_bail('cp', $pristine, $path);
    $node->start;
    patch_index($path, map { $damage{$kind}->($_, $len{$_}) } @tails);
    fails_like($scan, $leaf_error, "$kind: scan");
}

# The merge unions pending rows into the existing posting and rewrites it.
$node->safe_psql('postgres', q{INSERT INTO t VALUES (0, 'hotword new')});
fails_like('VACUUM t', $leaf_error, 'merge into a damaged posting');

# Rows are still in the heap, so REINDEX recovers.
$node->safe_psql('postgres', 'REINDEX INDEX t_tre');
is($node->safe_psql('postgres', $scan), $truth + 1, 'REINDEX recovers');

# A pending-list page that claims more entries than fit.
$node->safe_psql('postgres', q{
    CREATE TABLE q (s text);
    CREATE INDEX q_tre ON q USING tre (s);
    INSERT INTO q SELECT 'pending ' || g FROM generate_series(1, 50) g;
    CHECKPOINT;});
my $qpath = $node->data_dir . '/' . $node->safe_psql('postgres',
    q{SELECT pg_relation_filepath('q_tre')});
my $qn = $node->safe_psql('postgres', q{SELECT pg_relation_size('q_tre') / 8192});
my @pend = split /\n/, $node->safe_psql('postgres', qq{
    SELECT b FROM generate_series(1, $qn - 1) b, LATERAL get_raw_page('q_tre', b) p
     WHERE get_byte(p, 8192 - 8) + 256 * get_byte(p, 8192 - 7) = 7});
cmp_ok(scalar @pend, '>', 0, scalar(@pend) . ' pending pages');
patch_index($qpath, map { [ $_ * 8192 + 24 + 4, pack('V', 100000) ] } @pend);
fails_like(q{SET enable_seqscan = off; SELECT count(*) FROM q WHERE s ~ 'pending'},
           qr/corrupt pending-list page at block \d+/, 'bad pending count: scan');

$node->stop;
done_testing();
