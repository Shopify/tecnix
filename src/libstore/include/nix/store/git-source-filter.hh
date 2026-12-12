#pragma once
///@file
/**
 * Gitignore filters over Git trees (`builtins.tecnixSource`).
 *
 * A filter is a list of gitignore lines. Unlike a filter function it is data:
 * it has an identity (the Git blob ID of its normalized text) and can be
 * applied to Git tree listings, giving a filtered Git tree whose ID depends
 * only on the base tree and the filter. The evaluator applies it to World
 * sources; daemons apply the same code to reproduce published recipes.
 */

#include "nix/util/hash.hh"
#include "nix/util/source-accessor.hh"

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

    /**
     * The rules of a normalized text (`text()`, as a recipe stores it): one
     * line for each `\n`, blank lines included. Text that no `GitIgnore`
     * writes, such as a last line with no `\n`, gives rules whose `text()`
     * differs from it.
     */
    static GitIgnore fromText(std::string_view text);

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

} // namespace nix::tecnix
