#pragma once
///@file

#include "nix/util/serialise.hh"
#include "nix/store/store-api.hh"

namespace nix::daemon {

enum RecursiveFlag : bool { NotRecursive = false, Recursive = true };

/** Apply SetOptions overrides; daemon-only settings remain protected even for trusted clients. */
void applyClientSettingsOverrides(const StringMap & overrides, TrustedFlag trusted);

void processConnection(ref<Store> store, FdSource && from, FdSink && to, TrustedFlag trusted, RecursiveFlag recursive);

} // namespace nix::daemon
