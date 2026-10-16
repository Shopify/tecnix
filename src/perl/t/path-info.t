use strict;
use warnings;
use Test2::V0;
use Cwd qw(abs_path);
use File::Temp qw(tempdir);
use DBI;
use Nix::Store;

# Use a private store/database, never the user's store or configuration.
my $root = abs_path(tempdir(TMPDIR => 1, CLEANUP => 1));
local $ENV{NIX_CONF_DIR} = $root;
local $ENV{NIX_USER_CONF_FILES} = "";
local $ENV{NIX_CONFIG} = "experimental-features = git-hashing\nbuild-users-group =\n";
local $ENV{XDG_CACHE_HOME} = "$root/cache";
my $store = new Nix::Store("local?root=$root&store=/nix/store");

# Seed metadata fixtures directly: these queries must not read source contents.
# Git sources live beside the store: /nix/git/<object ID>-nixgit (here the empty blob).
my $ordinary = "/nix/store/g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-nar-backed";
my $git = "/nix/git/e69de29bb2d1d6434b8b29ae775ad8c2e48c5391-nixgit";
my $oid = "e69de29bb2d1d6434b8b29ae775ad8c2e48c5391";
my $narHex = hashString("sha256", 0, "ordinary NAR metadata fixture");
my $narBase32 = convertHash("sha256", $narHex, 1);
my $db = DBI->connect("dbi:SQLite:dbname=$root/nix/var/nix/db/db.sqlite", "", "", {
    RaiseError => 1,
    PrintError => 0,
});
my $insert = $db->prepare(
    "INSERT INTO ValidPaths (path, hash, registrationTime, narSize, ca) VALUES (?, ?, ?, ?, ?)"
);
$insert->execute($ordinary, "sha256:$narHex", 123, 64, undef);
$insert->execute($git, "git:sha1:$oid", 123, undef,
    "fixed:git:sha1:j59qrr62v1d7gbi9id5l7mninady57g6");
$insert->finish;
$db->disconnect;

ok($store->isValidPath($ordinary), "ordinary metadata remains valid");
is($store->queryPathHash($ordinary), "sha256:$narBase32", "ordinary Nix32 NAR hash");
for my $base32 (0, 1) {
    my $hash = $base32 ? $narBase32 : $narHex;
    is([$store->queryPathInfo($ordinary, $base32)],
        [undef, "sha256:$hash", 123, 64, [], []],
        "ordinary path-info tuple is unchanged (base32=$base32)");
}

ok($store->isValidPath($git), "Git-only metadata remains valid");
is([$store->queryReferences($git)], [], "reference-only Git query still works");
is($store->queryDeriver($git), undef, "Git-only source has no deriver");
like(dies { $store->queryPathHash($git) },
    qr/NAR metadata is unavailable for this Git-only source/,
    "Git-only queryPathHash throws a Perl exception");
for my $base32 (0, 1) {
    like(dies { $store->queryPathInfo($git, $base32) },
        qr/NAR metadata is unavailable for this Git-only source/,
        "Git-only queryPathInfo throws a Perl exception (base32=$base32)");
}
is([$store->queryPathInfo($ordinary, 0)],
    [undef, "sha256:$narHex", 123, 64, [], []],
    "ordinary query still works after Git-only exceptions");

undef $store;
done_testing;
