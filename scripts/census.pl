#!/usr/bin/perl
# Counts file IDs, hard links and extended attributes below one folder of a Mac in real use.
#   /usr/bin/perl census.pl [FOLDER]          default: your home folder
# Prints numbers only: no names, no paths, no volume identifiers. Reads names and metadata, never file
# contents or attribute values. Writes nothing, sends nothing, needs no administrator and no Xcode.
# Stays on the folder's own volume and skips "Mobile Documents" and "CloudStorage", where cloud files live.
# If Desktop or Documents are kept in iCloud, macOS may still fetch the list of a folder it had not downloaded.
# For all users' files pass /System/Volumes/Data, for the system volume pass / (they are two volumes).
use strict;
no warnings;                                         # a warning could quote a file name
$| = 1;

sub quit { print STDERR "census: $_[0]\n"; exit 2 }
quit("usage: census.pl [FOLDER]") if @ARGV > 1 or (@ARGV and $ARGV[0] =~ /^-/);
my $root = @ARGV ? $ARGV[0] : $ENV{HOME};
quit("cannot open that folder") unless defined $root and length $root and chdir $root;
my @top = lstat ".";
quit("cannot read that folder") unless @top;
my $mac = $^O eq "darwin";

sub lines { my @cmd = @_;                            # output of a command, without its error messages
    my $pid = open my $out, "-|"; return unless defined $pid;
    if (!$pid) { open STDERR, ">", "/dev/null"; exec { $cmd[0] } @cmd; exit 127 }
    my @l = <$out>; close $out; return @l }

# --- One walk: IDs, kinds and link counts ---
my ($files, $folders, $others, $unreadable, $gone, $elsewhere, $cloud) = (0) x 7;
my ($entries, $high, $low, $too_wide) = (0, 0, undef, 0);
my (%group, %linked);
my $show = -t STDERR;

sub add { my ($id) = @_;                             # each file once, whatever its number of names
    $high = $id if $id > $high; $low = $id if !defined $low or $id < $low;
    $too_wide++ if ($id + 24) >> 48;                 # 24: the offset used in the layout model
    $group{$id >> 8}++ }                             # shifts keep all 64 bits, a division would not

add($top[1]); $folders++; $entries++;
my @todo = (".");
while (defined(my $dir = pop @todo)) {
    my $d;
    unless (opendir $d, $dir) { $!{ENOENT} ? $gone++ : $unreadable++; next }
    while (1) {
        $! = 0;
        my $name = readdir $d;
        unless (defined $name) { $unreadable++ if $!; last }      # the list broke off
        next if $name eq "." or $name eq "..";
        my $path = "$dir/$name";
        my ($dev, $id, $mode, $links) = lstat $path;
        unless (defined $dev) { $!{ENOENT} ? $gone++ : $unreadable++; next }
        if ($dev != $top[0]) { $elsewhere++; next }
        my $kind = $mode & 0170000;
        $entries++;
        print STDERR "\r$entries entries" if $show and $entries % 50000 == 0;
        if ($kind == 0040000) {
            $folders++; add($id);
            if ($name eq "Mobile Documents" or $name eq "CloudStorage") { $cloud++ } else { push @todo, $path }
            next;
        }
        if ($links > 1) { my $l = $linked{$id}; if ($l) { $l->[1]++; next } $linked{$id} = [$links, 1] }
        add($id);
        $kind == 0100000 ? $files++ : $others++;
    }
    closedir $d;
}

# --- Second walk: files with any extended attribute. Perl cannot ask, the system's find can ---
my $tagged;
if ($mac) {
    print STDERR "\rcounting attributes ..." if $show;
    my $pid = open my $try, "-|";
    if (defined $pid and !$pid) { open STDERR, ">", "/dev/null"; exec "/usr/bin/find", "-x", ".", "-maxdepth", "0", "-xattr"; exit 127 }
    my @ignored = <$try>;
    if (close $try) {                                # this find knows -xattr
        $pid = open my $out, "-|";
        if (defined $pid and !$pid) {
            open STDERR, ">", "/dev/null";
            exec "/usr/bin/find", "-x", ".", "-type", "d", "(", "-name", "Mobile Documents", "-o", "-name", "CloudStorage", ")", "-prune",
                 "-o", "-type", "f", "-xattr", "-print0";
            exit 127;
        }
        local $/ = "\0"; $tagged = 0; $tagged++ while <$out>; close $out;
    }
}
print STDERR "\r                              \r" if $show;

# --- Numbers ---
my $objects = $files + $folders + $others;
my ($names_here, $names_all, $outside) = (0, 0, 0);
for (values %linked) { $names_here += $_->[1]; $names_all += $_->[0]; $outside++ if $_->[0] > $_->[1] }
my $linked = keys %linked; my $extra = $names_here - $linked;
my $bits = 0;
for (my $x = $high; $x; $x >>= 1) { $bits++ }

sub pct { my ($n, $of) = @_; $of ? sprintf("%.2f%%", 100 * $n / $of) : "n/a" }
sub row { printf "%-46s %s\n", @_ }

my ($type, $used) = ("unknown", "unknown");
if ($mac) {
    my ($line) = (lines("/bin/df", "-i", "."))[-1];
    if ($line =~ /^(\S+)\s+\d+\s+\d+\s+-?\d+\s+\d+%\s+(\d+)\s+\d+\s+\d+%/) {
        my $dev = $1; $used = $2;
        for (lines("/sbin/mount")) { $type = $1 if /^\Q$dev\E on .* \((\w+)/ }
    }
}
my ($version) = $mac ? lines("/usr/bin/sw_vers", "-productVersion") : ("not a Mac"); chomp $version;
my ($arch) = lines("/usr/bin/uname", "-m"); chomp $arch;

print "census 1: counts only\n\n";
row("macOS", "$version $arch"); row("file system", $type); row("file IDs in use on the whole volume", $used);
print "\nSeen below the chosen folder\n";
row("files", $files); row("folders", $folders); row("links and others", $others);
row("folders or entries without access", $unreadable); row("vanished during the count", $gone);
row("entries on other volumes, skipped", $elsewhere); row("cloud folders, skipped", $cloud);
print "\nFile IDs\n";
row("lowest", $low); row("highest", $high); row("bits needed", $bits); row("too large for a 48-bit record", $too_wide);
row("ID range per object", sprintf("%.1f", ($high - $low + 1) / $objects));

# The cost of one page per group of IDs, with the same model as id_page_cost in src/model.c.
print "\nPages of IDs (model)\n";
printf "%8s %10s %9s %8s  %-14s %-14s %s\n", "IDs/page", "pages", "objects", "filled", "direct B/obj", "packed B/obj", "pages with 1 / 2-9 / 10-99 / 100+ objects";
for my $slots (256, 1024, 4096) {
    my $pages = keys %group; my @fill = (0) x 4;
    for (values %group) { $fill[$_ == 1 ? 0 : $_ < 10 ? 1 : $_ < 100 ? 2 : 3]++ }
    my $index = 1; $index *= 2 while $index < 2 * $pages;
    my $over = $pages * ($slots / 8 + 16) + $index * 12;
    printf "%8d %10d %9.1f %8s  %-14.2f %-14.2f %s\n", $slots, $pages, $objects / $pages, pct($objects, $pages * $slots),
        ($pages * $slots * 4 + $over) / $objects, 4 + $over / $objects, join " / ", @fill;
    my %wider; while (my ($g, $n) = each %group) { $wider{$g >> 2} += $n } %group = %wider;
}
print "\nFiles with several names\n";
row("files", "$linked (" . pct($linked, $files + $others) . ")"); row("their names below the folder", $names_here);
row("extra names below the folder", "$extra (" . pct($extra, $files + $others) . ")");
row("their names anywhere on the volume", $names_all); row("files with a name outside the folder", $outside);
print "\nExtended attributes\n";
row("file names with any attribute", defined $tagged ? "$tagged (" . pct($tagged, $files + $extra) . ")" : "not counted");
print "\nIncomplete: some places could not be read. The numbers cover the rest.\n" if $unreadable;
print "\nThis is not APFS, so the numbers say nothing about it.\n" if $type ne "apfs" and $type ne "unknown";
