#pragma once
///@file
/**
 * Declarative source filters for World sources (`builtins.tecnixSource`).
 *
 * A filter is a list of gitignore lines. Unlike a filter function it is data:
 * it has an identity (the Git blob ID of its normalized text) and can be
 * applied to Git tree listings, giving a filtered Git tree whose ID depends
 * only on the base tree and the filter. Worldtree applies the same rules
 * (gitoxide `gix-ignore`), so both must stay in exact agreement with Git.
 */

#include "nix/util/hash.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/source-path.hh"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nix::tecnix {

/**
 * Git's `wildmatch()`: glob matching with `*`, `?`, `[...]` (including
 * `[!...]`/`[^...]`, ranges and `[:class:]`), `\` escapes and, in
 * `pathname` mode, `**` spanning directories.
 */
bool wildmatch(std::string_view pattern, std::string_view text, bool pathname);

/** The ignore rules of one `.gitignore` file located at the filter root. */
class GitIgnore
{
public:
    /**
     * @param lines gitignore lines, in order. Lines containing `\n` or `\r`
     * are rejected.
     */
    explicit GitIgnore(const std::vector<std::string> & lines);

    /** The normalized text: each line terminated by `\n`. */
    const std::string & text() const
    {
        return normalized;
    }

    /** Whether there are no effective patterns. */
    bool empty() const
    {
        return patterns.empty();
    }

    /**
     * Whether `relPath` (relative to the filter root, no leading `/`) is
     * excluded by the patterns alone. Callers must also exclude everything
     * below an excluded directory, as Git does.
     */
    bool isIgnored(std::string_view relPath, bool isDir) const;

    /** `F`: the Git blob ID of `text()`. */
    Hash id(HashAlgorithm algo) const;

private:
    struct Pattern
    {
        std::string glob;
        bool negated = false;
        bool dirOnly = false;
        /** Contains a `/`: matched against the whole path, not the base name. */
        bool anchored = false;
    };

    std::vector<Pattern> patterns;
    std::string normalized;
};

/** A filtered Git tree and the tree objects it needs that are not in the base. */
struct FilteredTree
{
    /** `T`. */
    Hash oid;
    /** Whether anything was excluded (`T` differs from the base tree). */
    bool changed = false;
    /** Rewritten tree objects (bodies without the `tree <size>\0` header), by ID. */
    std::vector<std::pair<Hash, std::string>> newTrees;
};

/**
 * Apply `ignore` to the directory `base` of `repo`, using directory listings,
 * modes and `SourceAccessor::getGitObject()` identities only; file contents are
 * never read. Directories with nothing excluded below them keep their IDs;
 * rewritten directories are standard Git tree objects in the base tree's hash
 * algorithm. Directories that become empty are dropped.
 *
 * @return nullopt if a needed Git identity is unavailable (e.g. a dirty path,
 * or one the accessor cannot certify).
 */
std::optional<FilteredTree>
computeFilteredTree(SourceAccessor & repo, const CanonPath & base, const GitIgnore & ignore);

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
