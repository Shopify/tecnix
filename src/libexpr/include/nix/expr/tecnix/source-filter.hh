#pragma once
///@file
/**
 * Declarative source filters for World sources (`builtins.tecnixSource`): the
 * filtered view as an accessor. The filter semantics are in
 * `nix/store/git-source-filter.hh`.
 */

#include "nix/store/git-source-filter.hh"
#include "nix/util/source-path.hh"

#include <filesystem>

namespace nix::tecnix {

/**
 * The filtered view of `base` as an accessor. Its fingerprint is precise when
 * `filteredOid` is known (`T`), otherwise the base fingerprint combined with
 * the filter ID, so ordinary imports are cached like unfiltered ones.
 *
 * `gitLocation`, if set, is the source location of `base`: the view then
 * reports it so that a Git-source import dispatches to `filteredOid`. Leave it
 * unset when the provider cannot serve `filteredOid`; imports are then
 * ordinary store paths.
 */
ref<SourceAccessor> makeGitIgnoreFilterAccessor(
    const SourcePath & base,
    GitIgnore ignore,
    std::optional<Hash> filteredOid,
    std::optional<std::filesystem::path> gitLocation);

} // namespace nix::tecnix
