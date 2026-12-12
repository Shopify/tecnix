#pragma once
///@file
/**
 * How to reproduce a Git source path that exists nowhere in the trunk: a
 * filtered view (`builtins.tecnixSource { ignore = ...; }`) of a committed
 * tree. Binary caches carry recipes instead of bytes; a daemon with a Git
 * source provider recomputes the tree and records it only if it matches.
 */

#include "nix/store/path.hh"
#include "nix/util/hash.hh"
#include "nix/util/source-accessor.hh"

#include <optional>
#include <string>

namespace nix {

struct StoreDirConfig;

struct GitSourceRecipe
{
    /** `B`: the Git tree that was filtered; absent for a snapshot of uncommitted files. */
    std::optional<Hash> base;
    /** The normalized gitignore text (each line terminated by `\n`). */
    std::string filter;

    /** The recipe a daemon records for an import of `source`, if any. */
    static std::optional<GitSourceRecipe> fromSource(const GitObjectSource & source);

    bool isSnapshot() const
    {
        return !base;
    }

    bool operator==(const GitSourceRecipe &) const = default;

    /**
     * The recipe of the Git source path `path` (`/nix/git/<T>`) in `.narinfo`
     * syntax, with no URL or NAR fields:
     *
     *     StorePath: /nix/git/<T>
     *     GitObject: <T>
     *     GitBase: <B>
     *     GitFilter: <base64 of the filter text>
     *
     * A snapshot has `GitSnapshot: 1` instead of `GitBase` and `GitFilter`.
     * Daemons keep it locally; it is never published.
     */
    std::string to_string(const StoreDirConfig & store, const StorePath & path) const;

    /** Parse `to_string()` output; checks that it describes a Git source path. */
    static std::pair<StorePath, GitSourceRecipe>
    parse(const StoreDirConfig & store, std::string_view text, std::string_view whence);
};

} // namespace nix
