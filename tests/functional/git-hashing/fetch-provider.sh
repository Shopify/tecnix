# shellcheck shell=bash

# The Git-fetching provider (misc/git-source) with git-source-materializer-fetches:
# Git source paths are fetched by object ID from a Git server (here a local bare
# repository standing in for a Git server) into a daemon-owned cache, written as plain
# files dated 1 as in the store and verified by Git ID; filtered trees are
# rebuilt from their recipes, blank filter lines included, for imports,
# substitution, copies and repairs; an untrusted client makes nothing fetch; a
# repair makes a corrupted object again; a wrong recipe or a materializer that
# makes the wrong object records nothing.

source common.sh
requireGit
[[ -z ${NIX_DAEMON_PACKAGE:-} ]] || skipTest "requires the patched Tecnix daemon"
[[ $(uname) != Darwin ]] || skipTest "Git source paths are Linux-only for now"

helpers=$(readlink -f "$_NIX_TEST_SOURCE_DIR/../../misc/git-source")
[[ -x $helpers/git-source-fetch-materialize && -x $helpers/git-source-fetch-cleanup ]]

commit() {
    git -C "$repo" add -A .
    git -C "$repo" -c user.name=Test -c user.email=test@example.invalid -c commit.gpgsign=false commit -q -m "$1"
    revision=$(git -C "$repo" rev-parse HEAD)
}

# The checkout an evaluator imports from, and the server it was pushed to.
repo="$TEST_ROOT/fetch-repo"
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
# Attributes git archive would apply: the files must keep the blobs' bytes.
printf 'ignored export-ignore\nsubst export-subst\n*.txt text eol=crlf\n' > "$repo/source/.gitattributes"
printf 'kept\n' > "$repo/source/ignored"
printf "\$Format:%%H\$\n" > "$repo/source/subst"
commit fixture
treeOid=$(git -C "$repo" rev-parse HEAD:source)
server="$TEST_ROOT/fetch-server.git"
git init -q --bare "$server"
git -C "$repo" push -q "$server" HEAD:refs/heads/main

# The daemon's cache: fetched from the server, never from the checkout.
gitCache="$TEST_ROOT/git-source-cache.git"
newCache() {
    rm -rf "$gitCache"
    git init -q --bare "$gitCache"
    git -C "$gitCache" config tecnix.remote "file://$server"
}
newCache

# The daemon runs helpers with no environment: wrappers give them a PATH, as
# an installed wrapper would.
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
resolver="$TEST_ROOT/git-source-resolve"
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

binaryCache="$TEST_ROOT/fetch-binary-cache"
enableFeatures "git-source-imports"
cat >> "$NIX_CONF_DIR/nix.conf" <<EOF
git-source-materializer = $TEST_ROOT/git-source-fetch-materialize
git-source-cleanup = $TEST_ROOT/git-source-fetch-cleanup
git-source-materializer-git-dir = $gitCache
git-source-materializer-fetches = true
substituters = file://$binaryCache
require-sigs = false
EOF
killDaemon
startDaemon

gitDir="$(dirname "$NIX_STORE_DIR")/git"
eval_expr() {
    nix-instantiate --eval --strict --json --read-write-mode \
        --option git-source-imports true --option git-source-object-resolver "$resolver" \
        --option git-source-roots "$repo" --option tectonix-git-dir "$repo/.git" \
        --option tectonix-git-sha "$revision" --option tectonix-checkout-path "$repo" \
        --expr "$1" | jq -r .
}
import_source() {
    eval_expr "toString (builtins.path { path = builtins.toPath \"$repo/source\"; name = \"fetch-source\"; })"
}
filter_source() {
    eval_expr "toString (builtins.tecnixSource { path = builtins.toPath \"$repo/source\"; ignore = [ \"\" \"ignored\" \"\" \"*.md\" \"\" ]; })"
}
cached() { git --git-dir="$gitCache" cat-file -e "$1" 2> /dev/null; }
valid() { nix-store --check-validity "$1" 2> /dev/null; }
# Negative checks as plain commands, which fail under errexit (a bare `! cmd` never does).
invalid() { if valid "$1"; then return 1; fi; }
uncached() { if cached "$1"; then return 1; fi; }
# Each entry's type, mode and time: the same for every materialization.
metadata() { (cd "$1" && find . -printf '%p %y %m %T@\n' | sort); }

# 1. A committed tree is fetched by ID and written with its blobs' own bytes:
# no attribute changed or dropped anything.
tree=$(import_source)
[[ $tree == "$gitDir/$treeOid" ]]
cached "$treeOid"
[[ -e $tree/ignored && $(cat "$tree/subst") == "\$Format:%H\$" ]]
cmp "$tree/a.txt" <(git -C "$repo" cat-file blob "HEAD:source/a.txt")
[[ -x $tree/run.sh && ! -x $tree/a.txt && -L $tree/link && $(readlink "$tree/link") == a.txt ]]
# Dated 1 as in the store, not when git archive ran.
[[ -z $(find "$tree" -newermt @1) ]]
treeMetadata=$(metadata "$tree")
[[ $(sqlite3 "$NIX_STATE_DIR/db/db.sqlite" "select hash from ValidPaths where path = '$tree'") == "git:sha1:$treeOid" ]]
nix-store --verify --check-contents

# 2. A filtered tree is rebuilt from its base, never fetched: no server has it.
filteredOid=$(git -C "$repo" ls-tree HEAD:source | grep -v -P '\t(ignored|README\.md)$' | git -C "$repo" mktree)
filtered=$(filter_source)
[[ $filtered == "$gitDir/$filteredOid" ]]
uncached "$filteredOid"
[[ ! -e $filtered/ignored && ! -e $filtered/README.md && -e $filtered/sub/b.txt && -x $filtered/run.sh ]]
[[ -z $(find "$filtered" -newermt @1) ]]
grep -qxF "GitBase: $treeOid" "$NIX_STATE_DIR/git-source-recipes/$filteredOid"
grep -qxF "GitFilter: $(printf '\nignored\n\n*.md\n\n' | base64 | tr -d '\n')" "$NIX_STATE_DIR/git-source-recipes/$filteredOid"
nix-store --verify --check-contents

# 3. Substitution: a filtered tree from a binary cache's recipe, rebuilt here.
nix copy --to "file://$binaryCache" "$filtered"
[[ -e $binaryCache/$filteredOid.gitsource && ! -e $binaryCache/$filteredOid.narinfo ]]
nix-store --delete "$filtered" "$tree"
invalid "$filtered"
invalid "$tree"
nix-store --realise "$gitDir/$filteredOid"
valid "$gitDir/$filteredOid" && [[ ! -e $gitDir/$filteredOid/ignored ]]
[[ -z $(find "$gitDir/$filteredOid" -newermt @1) ]]
grep -qxF "GitBase: $treeOid" "$NIX_STATE_DIR/git-source-recipes/$filteredOid"

# 4. Substitution: a committed object, fetched from the server again.
nix-store --delete "$gitDir/$filteredOid" "$gitDir/$treeOid"
newCache
nix-store --realise "$gitDir/$treeOid"
valid "$gitDir/$treeOid" && cached "$treeOid"
[[ $(metadata "$gitDir/$treeOid") == "$treeMetadata" ]]

# 5. A recipe whose filter does not give the object it names is refused.
fakeOid=$(printf '%s' "$filteredOid" | tr 0-9a-f 1-9a-f0)
sed "s/$filteredOid/$fakeOid/g" "$binaryCache/$filteredOid.gitsource" > "$binaryCache/$fakeOid.gitsource"
expectStderr 1 nix-store --realise "$gitDir/$fakeOid" | grepQuiet "Git source recipe for '$gitDir/$fakeOid' is wrong: filtering '$treeOid' gives '$filteredOid'"
invalid "$gitDir/$fakeOid"
[[ ! -e $gitDir/$fakeOid ]]

# 6. An object no server has is not available.
missingOid=1111111111111111111111111111111111111111
expectStderr 1 nix-store --realise "$gitDir/$missingOid" | grepQuiet "is not available"
[[ ! -e $gitDir/$missingOid ]]

# 7. Local first: an unpushed commit's tree fails until the cache may read the
# checkout's objects (alternates), which also serve its snapshots.
printf 'new\n' > "$repo/source/new.txt"
commit unpushed
unpushedOid=$(git -C "$repo" rev-parse HEAD:source)
expectStderr 1 import_source | grepQuiet "cannot fetch Git object $unpushedOid"
invalid "$gitDir/$unpushedOid"
echo "$repo/.git/objects" > "$gitCache/objects/info/alternates"
[[ $(import_source) == "$gitDir/$unpushedOid" ]]
echo changed > "$repo/source/a.txt"
snapshot=$(import_source)
[[ $snapshot != "$gitDir/$unpushedOid" && $(cat "$snapshot/a.txt") == changed ]]
git -C "$repo" checkout -q -- source/a.txt

# 8. An untrusted client gets what is here or in a binary cache, and makes
# nothing fetch: the materializer reads with the daemon's identity.
nix-store --delete "$gitDir/$treeOid"
echo "trusted-users =" >> "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon
err=$(expectStderr 1 nix-store --realise "$gitDir/$treeOid")
grepQuiet "the client is not trusted" <<< "$err"
valid "$gitDir/$treeOid" && fail "an untrusted client made the materializer fetch"
[[ ! -e $gitDir/$treeOid ]]
nix-store --realise "$gitDir/$unpushedOid" # Recorded already.
# Nor does a filtered tree's recipe, whose base is not here.
err=$(expectStderr 1 nix-store --realise "$gitDir/$filteredOid")
grepQuiet "cannot make Git object '$treeOid' here" <<< "$err"
valid "$gitDir/$filteredOid" && fail "an untrusted client made the materializer fetch a base"
valid "$gitDir/$treeOid" && fail "an untrusted client made the materializer fetch a base"
sed -i '/^trusted-users =$/d' "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon
nix-store --realise "$gitDir/$treeOid"
valid "$gitDir/$treeOid"

# 9. A repair makes a corrupted object again and checks its Git ID. Only a
# local store repairs, as for any store path.
chmod u+w "$gitDir/$treeOid" "$gitDir/$treeOid/a.txt"
echo corrupt > "$gitDir/$treeOid/a.txt"
chmod a-w "$gitDir/$treeOid/a.txt" "$gitDir/$treeOid"
expectStderr 1 nix-store --verify --check-contents | grepQuiet "Git source path '$gitDir/$treeOid' was modified"
nix-store --store local --repair-path "$gitDir/$treeOid"
cmp "$gitDir/$treeOid/a.txt" <(git -C "$repo" cat-file blob "$treeOid:a.txt")
[[ $(metadata "$gitDir/$treeOid") == "$treeMetadata" ]]
nix-store --verify --check-contents
# So does a verification that repairs.
chmod u+w "$gitDir/$treeOid" "$gitDir/$treeOid/a.txt"
echo corrupt > "$gitDir/$treeOid/a.txt"
chmod a-w "$gitDir/$treeOid/a.txt" "$gitDir/$treeOid"
nix-store --store local --verify --check-contents --repair
cmp "$gitDir/$treeOid/a.txt" <(git -C "$repo" cat-file blob "$treeOid:a.txt")
nix-store --verify --check-contents
# A filtered tree that no binary cache publishes is rebuilt from the recipe
# kept here. A rebuild that fails keeps the record and that recipe. No server
# has the tree: the checkout, where mktree wrote it, is no alternate here.
mv "$gitCache/objects/info/alternates" "$TEST_ROOT/alternates"
uncached "$filteredOid"
nix-store --realise "$gitDir/$filteredOid"
grep -qxF "GitBase: $treeOid" "$NIX_STATE_DIR/git-source-recipes/$filteredOid"
mv "$binaryCache/$filteredOid.gitsource" "$TEST_ROOT/published.gitsource"
for oid in "$treeOid" "$filteredOid"; do
    chmod u+w "$gitDir/$oid" "$gitDir/$oid/a.txt"
    echo corrupt > "$gitDir/$oid/a.txt"
    chmod a-w "$gitDir/$oid/a.txt" "$gitDir/$oid"
done
expectStderr 1 nix-store --store local --repair-path "$gitDir/$filteredOid" \
    | grepQuiet "cannot repair '$gitDir/$filteredOid' with the Git source materializer: Git source recipe for '$gitDir/$filteredOid' is wrong"
valid "$gitDir/$filteredOid"
[[ ! -e $gitDir/.rebuild-$filteredOid ]]
grep -qxF "GitBase: $treeOid" "$NIX_STATE_DIR/git-source-recipes/$filteredOid"
nix-store --store local --repair-path "$gitDir/$treeOid"
nix-store --store local --repair-path "$gitDir/$filteredOid"
cmp "$gitDir/$filteredOid/a.txt" <(git -C "$repo" cat-file blob "$treeOid:a.txt")
[[ ! -e $gitDir/$filteredOid/ignored && -z $(find "$gitDir/$filteredOid" -newermt @1) ]]
grep -qxF "GitBase: $treeOid" "$NIX_STATE_DIR/git-source-recipes/$filteredOid"
nix-store --verify --check-contents
mv "$TEST_ROOT/published.gitsource" "$binaryCache/$filteredOid.gitsource"
mv "$TEST_ROOT/alternates" "$gitCache/objects/info/alternates"

# 10. A materializer that makes the wrong object records nothing.
{
    printf '#!%s\n' "$(type -P bash)"
    printf 'export PATH=%q\n' "$PATH"
    cat <<'SCRIPT'
mkdir "$2"; echo wrong > "$2/file"
SCRIPT
} > "$TEST_ROOT/bad-materialize"
chmod +x "$TEST_ROOT/bad-materialize"
sed -i "s|^git-source-materializer = .*|git-source-materializer = $TEST_ROOT/bad-materialize|" "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon
nix-store --delete "$gitDir/$treeOid"
expectStderr 1 nix-store --realise "$gitDir/$treeOid" | grepQuiet "is not available"
invalid "$gitDir/$treeOid"
[[ ! -e $gitDir/$treeOid ]]
# An import asks the materializer only for a path not recorded yet.
nix-store --delete "$gitDir/$unpushedOid"
expectStderr 1 import_source | grepQuiet "the Git source materializer made Git object"
invalid "$gitDir/$unpushedOid"
[[ ! -e $gitDir/$unpushedOid ]]
