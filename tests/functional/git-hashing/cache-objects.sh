# shellcheck shell=bash

# Git source paths from binary caches, into a store in local mode (the
# `git-source-imports` feature and no provider): a cache serves an object as
# `git/<oid>.nar`, which the daemon records only if it hashes to the object's
# Git ID, read-only and dated 1 as in the store, and GC deletes; a filtered tree
# is rebuilt from its recipe with its base fetched the same way, and copies
# publish that recipe again, for any client; a NAR of another object, a broken
# one or a symlink records nothing; and local mode imports nothing by object ID
# alone.
#
# The objects come from a producer: the same daemon with the Git-fetching
# provider (misc/git-source) and a local bare repository standing in for a Git server.

source common.sh
requireGit
[[ -z ${NIX_DAEMON_PACKAGE:-} ]] || skipTest "requires the patched Tecnix daemon"
[[ $(uname) != Darwin ]] || skipTest "Git source paths are Linux-only for now"

helpers=$(readlink -f "$_NIX_TEST_SOURCE_DIR/../../misc/git-source")
[[ -x $helpers/git-source-fetch-materialize && -x $helpers/git-source-fetch-cleanup ]]

repo="$TEST_ROOT/objects-repo"
git init -q "$repo"
repo=$(readlink -f "$repo")
mkdir -p "$repo/source/sub" "$repo/.meta" "$repo/.git/info"
printf '%s\n' '{"//source":{"id":"W-100001"}}' > "$repo/.meta/manifest.json"
printf '%s\n' W-100001 > "$repo/.git/info/sparse-checkout-roots"
printf 'hello\n' > "$repo/source/a.txt"
printf '#!/bin/sh\necho hi\n' > "$repo/source/run.sh"
chmod +x "$repo/source/run.sh"
ln -s a.txt "$repo/source/link"
printf 'b\n' > "$repo/source/sub/b.txt"
printf 'readme\n' > "$repo/source/README.md"
printf 'kept\n' > "$repo/source/ignored"
git -C "$repo" add -A .
git -C "$repo" -c user.name=Test -c user.email=test@example.invalid -c commit.gpgsign=false commit -q -m fixture
revision=$(git -C "$repo" rev-parse HEAD)
treeOid=$(git -C "$repo" rev-parse HEAD:source)
blobOid=$(git -C "$repo" rev-parse HEAD:source/run.sh)
filteredOid=$(git -C "$repo" ls-tree HEAD:source | grep -v -P '\t(ignored|README\.md)$' | git -C "$repo" mktree)
server="$TEST_ROOT/objects-server.git"
git init -q --bare "$server"
git -C "$repo" push -q "$server" HEAD:refs/heads/main
gitCache="$TEST_ROOT/objects-git-cache.git"
git init -q --bare "$gitCache"
git -C "$gitCache" config tecnix.remote "file://$server"

wrap() {
    {
        printf '#!%s\n' "$(type -P bash)"
        printf 'export PATH=%q\n' "$PATH"
        printf 'exec %q %q "$@"\n' "$(type -P bash)" "$helpers/$1"
    } > "$TEST_ROOT/$1"
    chmod +x "$TEST_ROOT/$1"
}
wrap git-source-fetch-materialize
wrap git-source-fetch-cleanup
resolver="$TEST_ROOT/objects-resolve"
{
    printf '#!%s\n' "$(type -P bash)"
    printf 'git=%q\nrepo=%q\n' "$(type -P git)" "$repo"
    cat <<'HELPER'
set -eu -o pipefail
[[ $# == 2 ]]
oid=$("$git" -C "$repo" rev-parse --verify --quiet "$1:$2")
case $("$git" -C "$repo" cat-file -t "$oid") in
    blob | tree) printf '%s\n' "$oid" ;;
    *) exit 1 ;;
esac
HELPER
} > "$resolver"
chmod +x "$resolver"

gitDir="$(dirname "$NIX_STORE_DIR")/git"
binaryCache="$TEST_ROOT/objects-binary-cache"
eval_expr() {
    nix-instantiate --eval --strict --json --read-write-mode \
        --option git-source-imports true --option git-source-object-resolver "$resolver" \
        --option git-source-roots "$repo" --option tectonix-git-dir "$repo/.git" \
        --option tectonix-git-sha "$revision" --option tectonix-checkout-path "$repo" \
        --expr "$1" | jq -r .
}
valid() { nix-store --check-validity "$1" 2> /dev/null; }
# A negative check as a plain command, which fails under errexit (a bare `! cmd` never does).
invalid() { if valid "$1"; then return 1; fi; }
datedAsInTheStore() { [[ -z $(find "$1" -newermt @1) ]]; }
noLeftovers() { [[ -z $(find "$gitDir" -mindepth 1 -maxdepth 1 -name '.*') ]]; }
# What a daemon killed while it unpacked or rebuilt an object leaves: the
# object's lifecycle marker and a partial copy beside its destination.
killedAttempt() {
    mkdir -p "$gitDir/.$1-$2/sub" "$NIX_STATE_DIR/git-source-materializations"
    echo partial > "$gitDir/.$1-$2/sub/part"
    chmod -R a-w "$gitDir/.$1-$2"
    touch "$NIX_STATE_DIR/git-source-materializations/$2"
}

enableFeatures "git-source-imports"
cat >> "$NIX_CONF_DIR/nix.conf" <<EOF
substituters = file://$binaryCache
require-sigs = false
EOF

# The producer: the objects, their NARs as a cache would serve them, and the
# filtered tree's recipe (what `nix copy` publishes).
cat >> "$NIX_CONF_DIR/nix.conf" <<EOF
git-source-materializer = $TEST_ROOT/git-source-fetch-materialize
git-source-cleanup = $TEST_ROOT/git-source-fetch-cleanup
git-source-materializer-git-dir = $gitCache
git-source-materializer-fetches = true
EOF
killDaemon
startDaemon
nix-store --realise "$gitDir/$treeOid" "$gitDir/$blobOid"
filtered=$(eval_expr "toString (builtins.tecnixSource { path = builtins.toPath \"$repo/source\"; ignore = [ \"ignored\" \"*.md\" ]; })")
[[ $filtered == "$gitDir/$filteredOid" ]]
mkdir -p "$binaryCache/git"
for oid in "$treeOid" "$blobOid"; do
    nix-store --dump "$gitDir/$oid" > "$binaryCache/git/$oid.nar"
done
nix copy --to "file://$binaryCache" "$filtered"
[[ -e $binaryCache/$filteredOid.gitsource && ! -e $binaryCache/git/$filteredOid.nar ]]
nix-store --delete "$filtered" "$gitDir/$treeOid" "$gitDir/$blobOid"
[[ ! -e $gitDir/$treeOid && ! -e $gitDir/$blobOid && ! -e $filtered ]]

# Local mode: no provider settings.
sed -i '/^git-source-/d' "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon

# 1. A committed tree from the cache's NAR: its bytes, its Git modes, read-only,
# recorded by Git ID.
tree="$gitDir/$treeOid"
nix-store --realise "$tree"
valid "$tree"
cmp "$tree/a.txt" <(git -C "$repo" cat-file blob HEAD:source/a.txt)
[[ -x $tree/run.sh && ! -x $tree/a.txt && -L $tree/link && $(readlink "$tree/link") == a.txt && -e $tree/sub/b.txt ]]
[[ -z $(find "$tree" ! -type l -perm -200) ]]
datedAsInTheStore "$tree"
[[ $(sqlite3 "$NIX_STATE_DIR/db/db.sqlite" "select hash from ValidPaths where path = '$tree'") == "git:sha1:$treeOid" ]]
noLeftovers
nix-store --verify --check-contents

# 2. A blob: a single file, 0444 whatever mode its NAR has (a blob ID has none).
nix-store --realise "$gitDir/$blobOid"
[[ -f $gitDir/$blobOid && ! -x $gitDir/$blobOid && -z $(find "$gitDir/$blobOid" -perm -200) ]]
datedAsInTheStore "$gitDir/$blobOid"
cmp "$gitDir/$blobOid" "$repo/source/run.sh"

# 3. GC deletes what local mode wrote, read-only directories included.
nix-store --delete "$tree"
invalid "$tree"
[[ ! -e $tree ]]

# 4. A filtered tree no cache serves: rebuilt from its recipe, with its base
# fetched from the cache first. What a killed unpack of the base and a killed
# rebuild left beside their destinations goes first.
killedAttempt fetch "$treeOid"
killedAttempt rebuild "$filteredOid"
nix-store --realise "$gitDir/$filteredOid"
valid "$gitDir/$filteredOid" && valid "$tree"
[[ ! -e $gitDir/$filteredOid/ignored && ! -e $gitDir/$filteredOid/README.md && -x $gitDir/$filteredOid/run.sh ]]
datedAsInTheStore "$gitDir/$filteredOid"
grep -qxF "GitBase: $treeOid" "$NIX_STATE_DIR/git-source-recipes/$filteredOid"
noLeftovers
nix-store --verify --check-contents

# 5. A copy publishes its recipe again, though local mode imports nothing, and
# for an untrusted client too: asking for a recipe only reads.
nix copy --to "file://$TEST_ROOT/republished-trusted" "$gitDir/$filteredOid"
grep -qxF "GitBase: $treeOid" "$TEST_ROOT/republished-trusted/$filteredOid.gitsource"
echo "trusted-users =" >> "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon
nix copy --to "file://$TEST_ROOT/republished-untrusted" "$gitDir/$filteredOid"
grep -qxF "GitBase: $treeOid" "$TEST_ROOT/republished-untrusted/$filteredOid.gitsource"
sed -i '/^trusted-users =$/d' "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon

# 6. A NAR of another object records nothing.
wrongOid=$(printf '%s' "$treeOid" | tr 0-9a-f 1-9a-f0)
cp "$binaryCache/git/$treeOid.nar" "$binaryCache/git/$wrongOid.nar"
err=$(expectStderr 1 nix-store --realise "$gitDir/$wrongOid")
grepQuiet "is Git object '$treeOid'" <<< "$err"
grepQuiet "no substituter serves that object" <<< "$err"
invalid "$gitDir/$wrongOid"
[[ ! -e $gitDir/$wrongOid ]]
noLeftovers

# 7. Neither does a broken one.
brokenOid=2222222222222222222222222222222222222222
head -c 100 "$binaryCache/git/$treeOid.nar" > "$binaryCache/git/$brokenOid.nar"
expectStderr 1 nix-store --realise "$gitDir/$brokenOid" | grepQuiet "is not available"
invalid "$gitDir/$brokenOid"
[[ ! -e $gitDir/$brokenOid ]]
noLeftovers

# 8. Nor does a symlink, though Git hashes one as the blob of its target: a
# blob is a file.
linkOid=$(git -C "$repo" rev-parse HEAD:source/link)
ln -s a.txt "$TEST_ROOT/root-symlink"
nix-store --dump "$TEST_ROOT/root-symlink" > "$binaryCache/git/$linkOid.nar"
err=$(expectStderr 1 nix-store --realise "$gitDir/$linkOid")
grepQuiet "is not a regular file or directory" <<< "$err"
valid "$gitDir/$linkOid" && fail "a symlink was recorded as a blob"
[[ ! -e $gitDir/$linkOid && ! -L $gitDir/$linkOid ]]
noLeftovers
# The same blob as a file is recorded, and verification finds it swapped for
# that symlink.
printf a.txt > "$TEST_ROOT/link-blob"
nix-store --dump "$TEST_ROOT/link-blob" > "$binaryCache/git/$linkOid.nar"
nix-store --realise "$gitDir/$linkOid"
[[ -f $gitDir/$linkOid && $(cat "$gitDir/$linkOid") == a.txt ]]
rm -f "$gitDir/$linkOid"
ln -s a.txt "$gitDir/$linkOid"
expectStderr 1 nix-store --verify --check-contents | grepQuiet "Git source path '$gitDir/$linkOid' is not a regular file or directory"
nix-store --delete "$gitDir/$linkOid"
[[ ! -L $gitDir/$linkOid ]]

# 9. An object no cache has.
missingOid=1111111111111111111111111111111111111111
expectStderr 1 nix-store --realise "$gitDir/$missingOid" | grepQuiet "no substituter serves that object, and none has a recipe for it"

# 10. Local mode imports nothing by object ID: a client's import is refused.
expectStderr 1 eval_expr "toString (builtins.path { path = builtins.toPath \"$repo/source\"; })" \
    | grepQuiet "peer does not support Git source imports"

# 11. GC removes what killed attempts left of objects nobody asks for again.
killedAttempt fetch "$missingOid"
killedAttempt rebuild "$wrongOid"
nix-store --gc
noLeftovers
[[ ! -e $NIX_STATE_DIR/git-source-materializations/$missingOid && ! -e $NIX_STATE_DIR/git-source-materializations/$wrongOid ]]
