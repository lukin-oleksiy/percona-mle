# Waits until this server's JVM workers (processes named mle_worker below mysqld) have used less than
# 10 % of a CPU for three half-second samples in a row: what they do between requests (the vector
# helper's warm-up, mle.pool_prewarm=vectors, and the JIT after it) is over. A fixed sleep was too
# short for the warm-up under parallel load in a debug build. At most 120 s, then the test fails.
--let $mle_quiet_pid_file = `SELECT @@pid_file`
--let MLE_QUIET_PID_FILE = $mle_quiet_pid_file
--perl
use strict;
use warnings;
use Time::HiRes qw(sleep);
open(my $f, '<', $ENV{MLE_QUIET_PID_FILE}) or die "cannot read $ENV{MLE_QUIET_PID_FILE}: $!";
my $mysqld = <$f>;
close($f);
chomp($mysqld);
# The CPU time (clock ticks) of the mle_worker processes below mysqld.
sub workers_cpu {
  my (%parent, %name, %cpu);
  for my $dir (glob('/proc/[0-9]*')) {
    open(my $s, '<', "$dir/stat") or next;
    my $line = <$s>;
    close($s);
    next unless defined $line && $line =~ /^(\d+) \((.*)\) \S+ (\d+)(.*)$/;
    my ($pid, $comm, $ppid, @rest) = ($1, $2, $3, split(' ', $4));
    $parent{$pid} = $ppid;
    $name{$pid} = $comm;
    $cpu{$pid} = $rest[10] + $rest[11];  # utime, stime (fields 14 and 15)
  }
  my $total = 0;
  for my $pid (keys %name) {
    next unless $name{$pid} eq 'mle_worker';
    for (my $p = $parent{$pid}; defined $p && $p > 1; $p = $parent{$p}) {
      if ($p == $mysqld) { $total += $cpu{$pid}; last; }
    }
  }
  return $total;
}
my $per_sample = 0.1 * 0.5 * 100;  # 10 % of a CPU over half a second, in 1/100 s ticks
my ($quiet, $last) = (0, workers_cpu());
for (my $waited = 0; $waited < 120; $waited += 0.5) {
  sleep(0.5);
  my $now = workers_cpu();
  $quiet = $now - $last < $per_sample ? $quiet + 1 : 0;
  $last = $now;
  exit(0) if $quiet >= 3;
}
die "the MLE workers were still busy after 120 s\n";
EOF
