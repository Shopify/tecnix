# shellcheck shell=bash

# Using Git source paths without producing them: with the `git-source-imports`
# experimental feature and a Git source provider (`git-source-worldtree`), but
# the `git-source-imports` setting off, evaluation is exactly what it is
# without either, while closures and derivations that other machines produced
# with `/nix/git` paths substitute, instantiate and build.

source common.sh
requireGit
# The feature does not exist in upstream/older compatibility-test daemons.
[[ -z ${NIX_DAEMON_PACKAGE:-} ]] || skipTest "requires the patched Tecnix daemon"
[[ $(uname) != Darwin ]] || skipTest "Git source paths are Linux-only for now"

repo="$TEST_ROOT/consume-repo"
git init "$repo"
repo=$(readlink -f "$repo")
mkdir -p "$repo/source" "$repo/.meta" "$repo/.git/info"
printf '%s\n' '{"//source":{"id":"W-100001"}}' > "$repo/.meta/manifest.json"
printf '%s\n' W-100001 > "$repo/.git/info/sparse-checkout-roots"
echo hello > "$repo/source/file"
git -C "$repo" add .
git -C "$repo" -c user.name=Test -c user.email=test@example.invalid -c commit.gpgsign=false commit -m fixture
revision=$(git -C "$repo" rev-parse HEAD)
treeOid=$(git -C "$repo" rev-parse HEAD:source)

# Stand-in for Worldtree's lazy object index: the tree, by object ID.
worldtree="$TEST_ROOT/consume-worldtree"
mkdir -p "$worldtree/tecnix/objects/$treeOid"
git -C "$repo" archive "$treeOid" | tar -xf - -C "$worldtree/tecnix/objects/$treeOid"

# The producer's identity resolver (a plain checkout).
resolver="$TEST_ROOT/consume-resolve"
{
    printf '#!%s\n' "$(type -P bash)"
    printf 'git=%q\nrepo=%q\n' "$(type -P git)" "$repo"
    cat <<'HELPER'
set -eu -o pipefail
[[ $# == 2 ]]
"$git" -C "$repo" rev-parse --verify --quiet "$1:$2"
HELPER
} > "$resolver"
chmod +x "$resolver"

enableFeatures "git-source-imports" # Implies git-hashing.
# The daemon substitutes from the cache the producer publishes to below; a
# client cannot lift the signature check of a daemon.
cache="file://$TEST_ROOT/consume-cache"
printf '\ngit-source-worldtree = %s\nsubstituters = %s\nrequire-sigs = false\n' \
    "$worldtree" "$cache" >> "$NIX_CONF_DIR/nix.conf"
killDaemon
startDaemon

gitDir="$(dirname "$NIX_STORE_DIR")/git"
gitSource="$gitDir/$treeOid"
tectonix=(--option tectonix-git-dir "$repo/.git" --option tectonix-git-sha "$revision"
    --option tectonix-checkout-path "$repo")
expr="with import ${config_nix}; mkDerivation {
  name = \"uses-source\";
  src = builtins.path { path = builtins.toPath \"$repo/source\"; name = \"source\"; };
  buildCommand = \"cat \$src/file > \$out; echo \$src >> \$out\";
}"
# The daemon keeps a lifecycle marker for every Git source record.
gitRecords() {
    local markers="$NIX_STATE_DIR/git-source-materializations"
    if [[ -d $markers ]]; then find "$markers" -type f | wc -l; else echo 0; fi
}

# 1. Evaluation with the feature but not the setting is the evaluation
#    without any Git feature at all, and creates no Git source path.
records=$(gitRecords)
drvOff=$(nix-instantiate "${tectonix[@]}" --expr "$expr")
drvPlain=$(nix-instantiate "${tectonix[@]}" --option experimental-features 'nix-command' --expr "$expr")
[[ $drvOff == "$drvPlain" ]]
grepQuietInverse "$gitDir" < "$drvOff"
[[ $(gitRecords) == "$records" ]]
nix-store --check-validity "$gitSource" 2> /dev/null && fail "evaluation recorded a Git source path"

# 2. Another machine produces with the setting on and publishes to a cache.
out=$(nix-build --no-out-link "${tectonix[@]}" \
    --option git-source-imports true --option git-source-object-resolver "$resolver" \
    --option git-source-roots "$repo" --expr "$expr")
drvGit=$(nix-store -q --deriver "$out")
[[ $drvGit != "$drvOff" ]]
grepQuiet "$gitSource" < "$drvGit"
nix-store -q --references "$out" | grepQuiet -xF "$gitSource"
[[ $(head -n 1 "$out") == hello ]]
nix copy --to "$cache" "$drvGit" "$out"
[[ ! -e "$TEST_ROOT/consume-cache/$treeOid.narinfo" ]] # Never a NAR.
outHash=$(basename "$out" | cut -c1-32)
grep '^References: ' "$TEST_ROOT/consume-cache/$outHash.narinfo" | grepQuiet "$treeOid"

# This machine has none of it. (A process's environment can name the output,
# which GC takes as a root on Linux.)
nix-store --delete --ignore-liveness "$out" "$drvGit" "$gitSource"
for p in "$out" "$drvGit" "$gitSource"; do
    nix-store --check-validity "$p" 2> /dev/null && fail "'$p' is still valid"
done

# 3. Substituting the output: its Git source reference comes from the
#    provider, never from the cache.
[[ $(nix-store --realise "$out") == "$out" ]]
nix-store --check-validity "$gitSource"
[[ $(tail -n 1 "$out") == "$gitSource" ]]
[[ $(cat "$(tail -n 1 "$out")/file") == hello ]]
nix-store --delete --ignore-liveness "$out" "$gitSource"

# 4. Instantiating and building the producer's derivation: the .drv comes
#    from the cache, its Git source input from the provider, and the output
#    is built here (the cache no longer has it).
rm "$TEST_ROOT/consume-cache/$outHash.narinfo"
nix-store --check-validity "$drvGit" 2> /dev/null && fail "derivation still valid"
[[ $(nix-store --realise "$drvGit") == "$out" ]]
nix-store --check-validity "$drvGit" "$gitSource"
[[ $(head -n 1 "$out") == hello ]]
nix-store -q --references "$out" | grepQuiet -xF "$gitSource"

# 5. Throughout, evaluation on this machine still never produced a Git source.
[[ $(nix-instantiate "${tectonix[@]}" --expr "$expr") == "$drvOff" ]]
