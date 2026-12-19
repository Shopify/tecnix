#!/usr/bin/env bash

# GHSA-jwvx-xq5j-gc56: repairing is not atomic, so a daemon refuses a repair
# from a client it does not trust. Evaluation with --repair adds sources with
# the repair flag set (AddToStore), which an untrusted client may not send.

source common.sh

enableFeatures "daemon-trust-override"

TODO_NixOS
restartDaemon

remoteRoot="$TEST_ROOT/repair-untrusted"
chmod -R u+w "$remoteRoot" 2>/dev/null || true
rm -rf "$remoteRoot"

storeQueryParam="store=${NIX_STORE_DIR}"
untrusted="ssh-ng://localhost?${storeQueryParam}&remote-program=$(readlink -e ./nix-daemon-untrusting.sh)&remote-store=${remoteRoot}%3f${storeQueryParam}%26real=${remoteRoot}${NIX_STORE_DIR}"

echo "repair me" > "$TEST_ROOT/repair-source"
# A filter keeps both source caches out of it, so each evaluation adds the
# path, and the second one with the repair flag.
expr="builtins.toString (builtins.path { path = $TEST_ROOT/repair-source; name = \"repair-source\"; filter = _: _: true; })"

# An untrusted client may add the path.
path=$(nix eval --impure --store "$untrusted" --raw --expr "$expr")
[[ -f "${remoteRoot}${path}" ]]

# It may not repair it.
expectStderr 1 nix eval --impure --store "$untrusted" --raw --repair --expr "$expr" \
    | grepQuiet "you are not privileged to repair paths"

# A trusted store still repairs.
nix eval --impure --store "${remoteRoot}?${storeQueryParam}&real=${remoteRoot}${NIX_STORE_DIR}" --raw --repair --expr "$expr" > /dev/null
