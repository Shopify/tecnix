# shellcheck shell=bash

source common.sh
requireGit
# The extension does not exist in upstream/older compatibility-test daemons.
[[ -z ${NIX_DAEMON_PACKAGE:-} ]] || skipTest "requires the patched Tecnix daemon"
if [[ $(uname) == Darwin ]]; then
    # Git source paths are Linux-only for now: the feature is refused.
    expectStderr 1 nix --extra-experimental-features git-source-imports eval --expr 1 \
        | grepQuiet "not supported on macOS"
    skipTest "Git source paths are Linux-only for now"
fi

repo="$TEST_ROOT/git-source-repo"
git init "$repo"
repo=$(readlink -f "$repo")
mkdir -p "$repo/source" "$repo/.meta" "$repo/.git/info"
printf '%s\n' '{"//source":{"id":"W-100001"}}' > "$repo/.meta/manifest.json"
printf '%s\n' W-100001 > "$repo/.git/info/sparse-checkout-roots"
printf '%s\n' hello > "$repo/source/blob"
printf '#!/bin/sh\necho hi\n' > "$repo/source/run"
chmod +x "$repo/source/run"
ln -s blob "$repo/source/link"
git -C "$repo" add .
git -C "$repo" -c user.name=Test -c user.email=test@example.invalid -c commit.gpgsign=false commit -m fixture
revision=$(git -C "$repo" rev-parse HEAD)
blobOid=$(git -C "$repo" rev-parse HEAD:source/blob)
runOid=$(git -C "$repo" rev-parse HEAD:source/run)
treeOid=$(git -C "$repo" rev-parse HEAD:source)

# Both helpers have absolute interpreters/tools: the daemon supplies no PATH.
# These fixtures do not mount anything. A real cleanup helper must unmount
# and release its resources before deleting the destination.
materializer="$TEST_ROOT/git-source-materialize"
cleanup="$TEST_ROOT/git-source-cleanup"
{
    printf '#!%s\n' "$(type -P bash)"
    printf 'git=%q\ntar=%q\nmkdir=%q\n' "$(type -P git)" "$(type -P tar)" "$(type -P mkdir)"
    cat <<'HELPER'
set -eu -o pipefail
[[ $# == 2 ]]
printf '%s\n' "$1" >> "$GIT_DIR/materializations"
case $("$git" cat-file -t "$1") in
    blob) "$git" cat-file blob "$1" > "$2" ;;
    tree)
        "$mkdir" "$2"
        "$git" archive --format=tar "$1" | "$tar" -xf - -C "$2"
        ;;
    *) exit 1 ;;
esac
HELPER
} > "$materializer"
{
    printf '#!%s\n' "$(type -P bash)"
    printf 'rm=%q\n' "$(type -P rm)"
    cat <<'HELPER'
set -eu -o pipefail
[[ $# == 1 ]]
printf '%s\n' "$1" >> "$GIT_DIR/cleanups"
"$rm" -rf -- "$1"
HELPER
} > "$cleanup"
# Client-side identity resolver: Tecnix never derives IDs from a Git directory.
resolver="$TEST_ROOT/git-source-resolve"
{
    printf '#!%s\n' "$(type -P bash)"
    printf 'git=%q\nrepo=%q\n' "$(type -P git)" "$repo"
    cat <<'HELPER'
set -eu -o pipefail
[[ $# == 2 ]]
printf '%s\n' "$1:$2" >> "$repo/.git/resolutions"
oid=$("$git" -C "$repo" rev-parse --verify --quiet "$1:$2")
case $("$git" -C "$repo" cat-file -t "$oid") in
    blob | tree) printf '%s\n' "$oid" ;;
    *) exit 1 ;;
esac
HELPER
} > "$resolver"
chmod +x "$materializer" "$cleanup" "$resolver"
enableFeatures "git-source-imports" # Implies git-hashing.
printf '\ngit-source-materializer = %s\ngit-source-cleanup = %s\ngit-source-materializer-git-dir = %s\n' \
    "$materializer" "$cleanup" "$repo/.git" >> "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon

import_path() {
    local relative="$1"
    shift
    nix-instantiate --eval --strict --json --read-write-mode \
        --option git-source-imports true \
        --option git-source-object-resolver "$resolver" \
        --option git-source-roots "$repo" \
        --option tectonix-git-dir "$repo/.git" \
        --option tectonix-git-sha "$revision" \
        --option tectonix-checkout-path "$repo" \
        "$@" --expr "toString (builtins.path { path = builtins.toPath \"$repo/$relative\"; name = \"git-source-poc\"; })" | jq -r .
}

# Trusted clients also cannot override either executable.
blob=$(import_path source/blob --option git-source-materializer /must-not-run --option git-source-cleanup /must-not-run)
grep -qxF "$revision:source/blob" "$repo/.git/resolutions"
# Paths outside git-source-roots keep ordinary NAR-backed imports.
mkdir -p "$TEST_ROOT/outside"
echo outside > "$TEST_ROOT/outside/file"
outside=$(nix-instantiate --eval --strict --json --read-write-mode \
    --option git-source-imports true --option git-source-object-resolver "$resolver" \
    --option git-source-roots "$repo" --option tectonix-git-dir "$repo/.git" \
    --option tectonix-git-sha "$revision" --option tectonix-checkout-path "$repo" \
    --expr "toString (builtins.path { path = $TEST_ROOT/outside/file; name = \"outside\"; })" | jq -r .)
[[ $outside == "$NIX_STORE_DIR"/* ]]
nix-store -q --hash "$outside" > /dev/null
# Roots are explicit: import mode without them is refused.
expectStderr 1 nix-instantiate --eval --option git-source-imports true --expr 1 | grepQuiet git-source-roots
# Git sources live beside the store, named by object ID only.
[[ $blob == "$(dirname "$NIX_STORE_DIR")/git/$blobOid" ]]
[[ $(cat "$blob") == hello ]]
[[ ! -x "$blob" ]] # A blob on its own is 0444.
[[ $(cat "$repo/.git/materializations") == "$blobOid" ]]
[[ $(import_path source/blob) == "$blob" ]]
[[ $(wc -l < "$repo/.git/materializations") -eq 1 ]]
[[ $(sqlite3 "$NIX_STATE_DIR/db/db.sqlite" "select hash from ValidPaths where path = '$blob'") == "git:sha1:$blobOid" ]]
[[ $(sqlite3 "$NIX_STATE_DIR/db/db.sqlite" "select narSize is null from ValidPaths where path = '$blob'") == 1 ]]
[[ -z $(nix-store -q --references "$blob") ]]
expect 1 nix-store -q --hash "$blob"
# The record survives a lost output (e.g. a mount after reboot): Nix calls the
# materializer again, and only because the path is absent.
rm "$blob"
[[ $(import_path source/blob) == "$blob" ]]
[[ $(grep -cFx "$blobOid" "$repo/.git/materializations") == 2 ]]
[[ $(import_path source/blob) == "$blob" ]]
[[ $(grep -cFx "$blobOid" "$repo/.git/materializations") == 2 ]]

# Trees preserve their Git entry modes; querying a tagged record uses the
# negotiated protocol, including after daemon restart.
tree=$(import_path source)
[[ -x "$tree/run" && ! -x "$tree/blob" && -L "$tree/link" ]]
[[ $(tail -n 1 "$repo/.git/materializations") == "$treeOid" ]]
# A restart must not re-materialize a present, recorded source.
materializations=$(wc -l < "$repo/.git/materializations")
killDaemon
startDaemon
[[ $(import_path source/blob) == "$blob" ]]
[[ $(wc -l < "$repo/.git/materializations") -eq $materializations ]]

# On its own, an executable or a symlink stays an ordinary store path, since a
# blob ID has no mode; a build runs the imported script itself.
run=$(import_path source/run)
[[ $run == "$NIX_STORE_DIR"/* && -x $run && $(cat "$run") == "$(cat "$repo/source/run")" ]]
link=$(import_path source/link)
[[ $link == "$NIX_STORE_DIR"/* && -L $link && $(readlink "$link") == blob ]]
ran=$(nix-build --no-out-link \
    --option git-source-imports true --option git-source-object-resolver "$resolver" \
    --option git-source-roots "$repo" --option tectonix-git-dir "$repo/.git" \
    --option tectonix-git-sha "$revision" --option tectonix-checkout-path "$repo" \
    -E "with import ${config_nix}; let script = builtins.path { path = builtins.toPath \"$repo/source/run\"; }; in mkDerivation {
          name = \"runs-imported-script\";
          buildCommand = \"\${script} > \$out\";
        }")
[[ $(cat "$ran") == hi ]]
nix-store --delete "$ran" "$(nix-store -q --deriver "$ran")" "$run" "$link"
grep -qxF "$runOid" "$repo/.git/materializations" && fail "the materializer made the script"

# A build output that embeds a Git source path references it (reference
# scanning matches hex object IDs), so GC keeps the source alive.
user=$(nix-build --no-out-link \
    --option git-source-imports true --option git-source-object-resolver "$resolver" \
    --option git-source-roots "$repo" --option tectonix-git-dir "$repo/.git" \
    --option tectonix-git-sha "$revision" --option tectonix-checkout-path "$repo" \
    -E "with import ${config_nix}; mkDerivation {
          name = \"uses-git-source\";
          src = builtins.path { path = builtins.toPath \"$repo/source\"; name = \"git-source-poc\"; };
          buildCommand = \"echo \$src/blob > \$out\";
        }")
[[ $(cat "$user") == "$tree/blob" ]]
nix-store -q --references "$user" | grepQuiet -xF "$tree"
# Without the .drv (which lists the source as an input), the output alone holds it.
nix-store --delete "$(nix-store -q --deriver "$user")"
[[ $(nix-store -q --referrers "$tree") == "$user" ]]
expectStderr 1 nix-store --delete "$tree" | grepQuiet "referenced by path '$user'"
nix-store -q --requisites "$user" | grepQuiet -xF "$tree"
nix-store --delete "$user"

# Store optimisation leaves Git source paths alone: they are the provider's,
# and walking one would hard-link its files into .links.
nix-store --optimise
[[ $(stat -c %h "$tree/blob" 2>/dev/null || stat -f %l "$tree/blob") -eq 1 ]]

# A permanent GC root to a Git source path keeps it alive like any store path:
# an indirect root (a result link) and a direct one in the roots directory.
nix-store --add-root "$TEST_ROOT/tree-result" --realise "$tree" > /dev/null
nix-store -q --roots "$tree" | grepQuiet "$TEST_ROOT/tree-result"
expectStderr 1 nix-store --delete "$tree" | grepQuiet "referenced by the GC root '$TEST_ROOT/tree-result'"
rm "$TEST_ROOT/tree-result"
ln -s "$tree" "$NIX_STATE_DIR/gcroots/git-source-tree"
expectStderr 1 nix-store --delete "$tree" | grepQuiet "referenced by the GC root '$NIX_STATE_DIR/gcroots/git-source-tree'"
rm "$NIX_STATE_DIR/gcroots/git-source-tree"

nix-store --delete "$blob" "$tree"
[[ ! -e "$blob" && ! -e "$tree" ]]
grep -Fx "$blob" "$repo/.git/cleanups"
grep -Fx "$tree" "$repo/.git/cleanups"
[[ ! -e "$NIX_STATE_DIR/git-source-materializations/$(basename "$blob")" ]]
[[ ! -e "$NIX_STATE_DIR/git-source-materializations/$(basename "$tree")" ]]

# Binary caches get recipes, never bytes: a filtered tree is published as
# `<oid>.gitsource` (base tree and filter text), a committed one only as a
# `git/<oid>.published` marker (as is a filtered tree's base).
eval_expr() {
    nix-instantiate --eval --strict --json --read-write-mode \
        --option git-source-imports true --option git-source-object-resolver "$resolver" \
        --option git-source-roots "$repo" --option tectonix-git-dir "$repo/.git" \
        --option tectonix-git-sha "$revision" --option tectonix-checkout-path "$repo" \
        --expr "$1" | jq -r .
}
filteredOid=$(printf '100644 blob %s\tblob\n100755 blob %s\trun\n' "$blobOid" "$runOid" | git -C "$repo" mktree)
filtered=$(eval_expr "toString (builtins.tecnixSource { path = builtins.toPath \"$repo/source\"; ignore = [ \"link\" ]; })")
[[ $filtered == "$(dirname "$NIX_STORE_DIR")/git/$filteredOid" ]]
grep -qxF "GitBase: $treeOid" "$NIX_STATE_DIR/git-source-recipes/$filteredOid"
cache="$TEST_ROOT/recipe-cache"
nix copy --to "file://$cache" "$filtered" "$(import_path source)"
grep -qxF "GitObject: $filteredOid" "$cache/$filteredOid.gitsource"
grep -qxF "GitBase: $treeOid" "$cache/$filteredOid.gitsource"
[[ $(grep '^GitFilter: ' "$cache/$filteredOid.gitsource" | cut -d' ' -f2 | base64 -d) == link ]]
[[ ! -e "$cache/$treeOid.gitsource" && ! -e "$cache/$treeOid.narinfo" && ! -e "$cache/$filteredOid.narinfo" ]]
grep -qxF "GitObject: $treeOid" "$cache/git/$treeOid.published"
[[ ! -e "$cache/git/$filteredOid.published" ]]
# An output that refers to it is published with the Git reference.
filteredUser=$(nix-build --no-out-link \
    --option git-source-imports true --option git-source-object-resolver "$resolver" \
    --option git-source-roots "$repo" --option tectonix-git-dir "$repo/.git" \
    --option tectonix-git-sha "$revision" --option tectonix-checkout-path "$repo" \
    -E "with import ${config_nix}; mkDerivation {
          name = \"uses-filtered-source\";
          src = builtins.tecnixSource { path = builtins.toPath \"$repo/source\"; ignore = [ \"link\" ]; };
          buildCommand = \"echo \$src/blob > \$out\";
        }")
nix copy --to "file://$cache" "$filteredUser"
grep '^References: ' "$cache/$(basename "$filteredUser" | cut -c1-32).narinfo" | grepQuiet "$filteredOid"
nix-store --delete "$filteredUser" "$(nix-store -q --deriver "$filteredUser")" "$filtered"
[[ ! -e "$NIX_STATE_DIR/git-source-recipes/$filteredOid" ]] # Dropped with the record.

# Dirty sources are snapshotted into Git objects of their current bytes (like
# `git add`, without touching refs or the index) and go through the same path.
echo changed > "$repo/source/blob"
expectedTree=$(cd "$repo" && GIT_INDEX_FILE="$TEST_ROOT/snapshot-index" git add -A source \
    && GIT_INDEX_FILE="$TEST_ROOT/snapshot-index" git write-tree --prefix=source/)
dirtyTree=$(import_path source)
[[ $dirtyTree == "$(dirname "$NIX_STORE_DIR")/git/$expectedTree" ]]
[[ $(cat "$dirtyTree/blob") == changed ]] # The materializer serves the snapshot from the repository.
[[ -z $(git -C "$repo" diff --cached --name-only) ]] # The index is untouched.
git -C "$repo" checkout -- source/blob
[[ $(import_path source) == "$(dirname "$NIX_STORE_DIR")/git/$treeOid" ]] # Reverted: the committed tree.
# Snapshots are never published: nothing else can reproduce them.
echo changed > "$repo/source/blob"
dirtyTree=$(import_path source)
grep -qxF 'GitSnapshot: 1' "$NIX_STATE_DIR/git-source-recipes/$(basename "$dirtyTree")"
nix copy --to "file://$cache" "$dirtyTree" 2>&1 | grepQuiet "snapshot of uncommitted files"
[[ ! -e "$cache/$(basename "$dirtyTree").gitsource" ]]
[[ ! -e "$cache/git/$(basename "$dirtyTree").published" ]]
git -C "$repo" checkout -- source/blob
