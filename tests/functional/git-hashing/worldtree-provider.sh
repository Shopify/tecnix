# shellcheck shell=bash

# A daemon with `git-source-worldtree` links `/nix/git` to the Worldtree object
# index and records Git source paths from it on demand: they are never fetched
# from substituters, and a missing object fails with the provider's answer.

source common.sh
requireGit
# The setting does not exist in upstream/older compatibility-test daemons.
[[ -z ${NIX_DAEMON_PACKAGE:-} ]] || skipTest "requires the patched Tecnix daemon"
[[ $(uname) != Darwin ]] || skipTest "Git source paths are Linux-only for now"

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
expectStderr 1 nix-store --realise "$gitDir/$missingOid" | grepQuiet "the Git source provider does not have that object"
grepQuietInverse "no-such-cache" < <(nix-store --realise "$gitDir/$missingOid" 2>&1 || true)

# GC drops only the record; Worldtree keeps serving, so it can be re-recorded.
nix-store --delete "$gitDir/$treeOid"
nix-store --check-validity "$gitDir/$treeOid" 2> /dev/null && fail "record survived GC"
[[ -d $worldtree/tecnix/objects/$treeOid ]]

# An untrusted client cannot make the daemon record an object the provider
# serves: knowing an object ID must not let it read what only this daemon can,
# as AddGitSource refuses it too. A trusted client then records it.
enableFeatures "daemon-trust-override"
# remote-store=local: the same store, served by this untrusting daemon itself
# rather than forwarded to the test daemon.
untrusted="ssh-ng://localhost?remote-program=$(readlink -e ../nix-daemon-untrusting.sh)&remote-store=local"
expectStderr 1 nix-store --store "$untrusted" --realise "$gitDir/$treeOid" \
    | grepQuiet "the client is not trusted"
nix-store --check-validity "$gitDir/$treeOid" 2> /dev/null && fail "recorded for an untrusted client"
nix-store --realise "$gitDir/$treeOid" > /dev/null
nix-store --check-validity "$gitDir/$treeOid"

# Tools take Git source paths: no NAR hash (null), size 0, the object ID as
# the Git content address, and the bytes checked by their Git object ID.
gitSource="$gitDir/$treeOid"
user=$(nix-instantiate --eval --read-write-mode --raw \
    --expr "builtins.toFile \"uses-git-source\" \"\${builtins.storePath \"$gitSource\"}/file\"")
nix-store -q --references "$user" | grepQuiet -xF "$gitSource"
[[ $(nix path-info --json --json-format 1 "$gitSource" | jq -c '.[] | [.narHash, .narSize]') == '[null,0]' ]]
[[ $(nix path-info --json --json-format 2 "$gitSource" | jq -c '.info[] | [.narHash, .narSize, .ca.method]') == '[null,0,"git"]' ]]
[[ $(nix path-info --json --json-format 1 "$gitSource" | jq -r '.[].ca') == "fixed:git:sha1:"* ]]
nix path-info --json --json-format 1 -r "$user" | jq -e 'length == 2' > /dev/null
nix path-info -sS "$user" > /dev/null
nix path-info --closure-size "$user" > /dev/null
[[ $(nix-store -q --size "$gitSource") == 0 ]]
expectStderr 1 nix-store -q --hash "$gitSource" | grepQuiet "is a Git source path: it has no NAR hash"
nix store diff-closures "$user" "$user" > /dev/null
nix-store -q --graphml "$user" | grepQuiet "$treeOid"
# The Git source directory is a link to the provider: dumping goes through it.
diff <(nix-store --dump "$gitSource") <(nix-store --dump "$worldtree/tecnix/objects/$treeOid")
nix-store --verify --check-contents
nix-store --verify-path "$gitSource"
# A plain verify keeps a Git source record nothing refers to: its path is in
# the Git source directory, not the store directory.
other=$(git -C "$repo" rev-parse HEAD:source/sub)
mkdir -p "$worldtree/tecnix/objects/$other"
git -C "$repo" archive "$other" | tar -xf - -C "$worldtree/tecnix/objects/$other"
nix-store --realise "$gitDir/$other" > /dev/null
nix-store --verify
nix-store --check-validity "$gitDir/$other" "$gitSource"
nix store verify -r "$user"
# A modified object is found by its Git object ID.
echo changed > "$worldtree/tecnix/objects/$treeOid/file"
expect 1 nix-store --verify-path "$gitSource"
expectStderr 1 nix store verify "$gitSource" | grepQuiet "was modified"
expect 1 nix-store --verify --check-contents
# Nix never writes Worldtree's bytes: a repair only checks them.
expectStderr 1 nix-store --store local --repair-path "$gitSource" \
    | grepQuiet "cannot repair '$gitSource': the external Git source directory serves Git object"
expectStderr 1 nix-store --store local --verify --check-contents --repair \
    | grepQuiet "cannot repair '$gitSource': the external Git source directory serves Git object"
echo hello > "$worldtree/tecnix/objects/$treeOid/file"
nix-store --verify-path "$gitSource"
nix-store --store local --repair-path "$gitSource"
# Signing skips it: it is addressed by its content.
nix key generate-secret --key-name test > "$TEST_ROOT/sk"
nix store sign --key-file "$TEST_ROOT/sk" -r "$user"
# A derivation's references graph describes it the same way.
cat > "$TEST_ROOT/graph.nix" <<EOF
with import ${config_nix};
mkDerivation {
  name = "references-graph";
  __structuredAttrs = true;
  exportReferencesGraph.closure = [ (builtins.storePath "$user") ];
  buildCommand = ''cp "\$NIX_ATTRS_JSON_FILE" "''\${outputs[out]}"'';
}
EOF
graph=$(nix-build --no-out-link "$TEST_ROOT/graph.nix")
jq -e --arg p "$gitSource" '.closure[] | select(.path == $p) | .narHash == null and .narSize == 0' "$graph" > /dev/null
# A client without the feature is told what to enable.
expectStderr 1 nix-store -q --references "$user" --option experimental-features nix-command \
    | grepQuiet "enable the 'git-source-imports' experimental feature on the client"
