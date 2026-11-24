#!/usr/bin/env bash

# Test that a path rooted while the collector is deleting the batch of
# garbage that contains it is either kept or already gone once the root
# is acknowledged. The collector walks a batch before deleting it, and
# it used to delete a path rooted in between even though the client had
# its ack and had seen the path valid.
source common.sh

TODO_NixOS

needLocalStore "the GC test needs a synchronisation point"

clearStore

# One derivation with outputs a, b and c, where c refers to a, and a to
# b. With keep-derivations and keep-outputs the derivation and its
# outputs are one batch, whichever of them the collector reaches first,
# and a is never the last path the walk checks. So when the collector
# stops after the walk, a is not the path it names as pending, and a
# client that roots a gets its ack at once.
a=$(nix-build --no-out-link gc-temp-root-race.nix -A a)
b=$(nix-build --no-out-link gc-temp-root-race.nix -A b)
c=$(nix-build --no-out-link gc-temp-root-race.nix -A c)
[[ $(readlink "$a/b") == "$b" ]]
grepQuiet "$a" "$c/a"

# Garbage in a batch of its own.
dummy=$(nix store add-path ./simple.nix)

# This FIFO is read after the walk of the batch that contains a, before
# any of that batch is deleted.
fifo=$TEST_ROOT/gc-sync-3.fifo
stopped=$TEST_ROOT/gc-stopped
mkfifo "$fifo"

# Nothing alive during the collector's root scan may name a store path
# in its environment, open files or working directory: on Linux that
# makes the path a runtime root. So the collector gets a's base name,
# and a, b and c stay unexported shell variables.
holder=
gc=
trap 'kill $holder $gc 2> /dev/null || true' EXIT

# Holds the FIFO's write end. Opening it returns once the collector has
# opened the read end, and the collector waits there until this exits.
(
    exec 3> "$fifo"
    touch "$stopped"
    exec sleep 600
) &
holder=$!

# timeout bounds the collector, and so the final wait for it, to the two
# 60 second waits below plus a minute to delete.
_NIX_TEST_GC_SYNC_3=$fifo _NIX_TEST_GC_SYNC_3_NAME=$(basename "$a") \
    timeout 180 nix-store --gc --keep-derivations --keep-outputs &
gc=$!

# Wait at most 60 seconds for the collector to stop after the walk of
# a's batch, and fail at once if it exits first.
for ((i = 0; ; i++)); do
    if [[ -e $stopped ]]; then
        break
    fi
    if ! kill -0 "$gc" 2> /dev/null; then
        fail "the collector exited without stopping after the walk of a's batch"
    fi
    if ((i == 600)); then
        fail "the collector did not stop after the walk of a's batch within 60 seconds"
    fi
    sleep 0.1
done

# Root a the way a build does, and see it valid. The timeout turns a
# client stuck waiting for its ack into a failure instead of a hang.
timeout 60 nix-store --realise "$a" --add-root "$TEST_ROOT/result-a"
[[ $(readlink "$TEST_ROOT/result-a") == "$a" ]]

# Let the collector delete the batch.
kill "$holder"
wait "$holder" || true
wait "$gc"

# a and its closure are still there.
nix-store --check-validity "$a" "$b"
[[ $(cat "$TEST_ROOT/result-a/b/data") == b ]]

# The paths nobody rooted are gone, in a's batch and outside it.
expect 1 nix-store --check-validity "$c"
[[ ! -e $c ]]
expect 1 nix-store --check-validity "$dummy"
[[ ! -e $dummy ]]
