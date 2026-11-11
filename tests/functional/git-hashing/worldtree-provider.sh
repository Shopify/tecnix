# shellcheck shell=bash

# A daemon with `git-source-worldtree` links `/nix/git` to the Worldtree object
# index and records Git source paths from it on demand: they are never fetched
# from substituters, and a missing object fails with the provider's answer.

source common.sh
requireGit
# The setting does not exist in upstream/older compatibility-test daemons.
[[ -z ${NIX_DAEMON_PACKAGE:-} ]] || skipTest "requires the patched Tecnix daemon"

repo="$TEST_ROOT/worldtree-repo"
git init "$repo"
mkdir -p "$repo/source/sub"
echo hello > "$repo/source/file"
echo nested > "$repo/source/sub/n"
git -C "$repo" add .
git -C "$repo" -c user.name=Test -c user.email=test@example.invalid -c commit.gpgsign=false commit -m fixture
treeOid=$(git -C "$repo" rev-parse HEAD:source)
missingOid=$(printf 'a%.0s' {1..40})

# Stand-in for Worldtree's lazy object index: one tree, by object ID.
worldtree="$TEST_ROOT/worldtree"
mkdir -p "$worldtree/tecnix/objects/$treeOid"
git -C "$repo" archive "$treeOid" | tar -xf - -C "$worldtree/tecnix/objects/$treeOid"

# Any substituter query for a Git source path would hit this and fail loudly.
enableFeatures "git-source-imports" # Implies git-hashing.
printf '\ngit-source-worldtree = %s\nsubstituters = file://%s/no-such-cache\n' \
    "$worldtree" "$TEST_ROOT" >> "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon

gitDir="$(dirname "$NIX_STORE_DIR")/git"
# The daemon store links the Git source directory to Worldtree at startup.
nix-store --check-validity "$gitDir/$treeOid" 2> /dev/null && fail "recorded before use"
[[ -L $gitDir ]]
[[ $(readlink "$gitDir") == "$worldtree/tecnix/objects" ]]

# Planning: obtainable from Worldtree, nothing to download or build.
dryRun=$(nix-store --realise --dry-run "$gitDir/$treeOid" 2>&1)
grepQuiet "will be fetched" <<< "$dryRun"
grepQuietInverse "don't know how to build" <<< "$dryRun"

# Realising records it from Worldtree; no substituter is consulted.
out=$(nix-store --realise "$gitDir/$treeOid" 2> "$TEST_ROOT/realise.err")
[[ $out == "$gitDir/$treeOid" ]]
grepQuietInverse "no-such-cache" < "$TEST_ROOT/realise.err"
nix-store --check-validity "$gitDir/$treeOid"
[[ $(cat "$gitDir/$treeOid/file") == hello ]]
expect 1 nix-store -q --hash "$gitDir/$treeOid" # Recorded, not copied: no NAR hash.

# An object Worldtree does not have fails with the provider's answer.
expectStderr 1 nix-store --realise "$gitDir/$missingOid" | grepQuiet "Worldtree) does not have that object"
grepQuietInverse "no-such-cache" < <(nix-store --realise "$gitDir/$missingOid" 2>&1 || true)

# GC drops only the record; Worldtree keeps serving, so it can be re-recorded.
nix-store --delete "$gitDir/$treeOid"
nix-store --check-validity "$gitDir/$treeOid" 2> /dev/null && fail "record survived GC"
[[ -d $worldtree/tecnix/objects/$treeOid ]]
nix-store --realise "$gitDir/$treeOid" > /dev/null
nix-store --check-validity "$gitDir/$treeOid"
