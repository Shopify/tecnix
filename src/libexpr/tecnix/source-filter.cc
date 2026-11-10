#include "nix/expr/tecnix/source-filter.hh"
#include "nix/fetchers/filtering-source-accessor.hh"
#include "nix/util/sync.hh"

#include <map>

namespace nix::tecnix {

// ============================================================================
// The filtered view
// ============================================================================

namespace {

struct GitIgnoreFilterAccessor : FilteringSourceAccessor
{
    GitIgnore ignore;
    std::optional<Hash> filteredOid;
    std::optional<std::filesystem::path> gitLocation;
    std::string filterId;
    Sync<std::map<CanonPath, bool>> excludedMemo, hasKeptMemo;

    GitIgnoreFilterAccessor(
        const SourcePath & base,
        GitIgnore ignore_,
        std::optional<Hash> filteredOid,
        std::optional<std::filesystem::path> gitLocation)
        : FilteringSourceAccessor(
              base,
              [](const CanonPath & path) {
                  return RestrictedPathError("'%s' is excluded by the builtins.tecnixSource ignore patterns", path);
              })
        , ignore(std::move(ignore_))
        , filteredOid(std::move(filteredOid))
        , gitLocation(std::move(gitLocation))
        , filterId(ignore.id(HashAlgorithm::SHA1).gitRev())
    {
    }

    bool isDirectory(const CanonPath & path)
    {
        auto st = next->maybeLstat(prefix / path);
        return st && st->type == tDirectory;
    }

    /* Matched by a pattern, itself or via an ancestor (Git never looks
       inside an excluded directory). */
    bool excluded(const CanonPath & path)
    {
        if (path.isRoot())
            return false;
        if (auto cached = get(*excludedMemo.lock(), path))
            return *cached;
        auto parent = path.parent();
        bool result = (parent && excluded(*parent)) || ignore.isIgnored(path.rel(), isDirectory(path));
        excludedMemo.lock()->insert_or_assign(path, result);
        return result;
    }

    /* Something below the (non-excluded) directory is kept. */
    bool hasKept(const CanonPath & dir)
    {
        if (auto cached = get(*hasKeptMemo.lock(), dir))
            return *cached;
        bool result = false;
        for (auto & [name, _] : next->readDirectory(prefix / dir)) {
            auto child = dir / name;
            if (!excluded(child) && (!isDirectory(child) || hasKept(child))) {
                result = true;
                break;
            }
        }
        hasKeptMemo.lock()->insert_or_assign(dir, result);
        return result;
    }

    /* Kept: not excluded, and for a directory something below it is kept
       (Git trees have no empty directories). */
    bool isAllowed(const CanonPath & path) override
    {
        if (path.isRoot())
            return true;
        return !excluded(path) && (!isDirectory(path) || hasKept(path));
    }

    std::pair<CanonPath, std::optional<std::string>> getFingerprint(const CanonPath & path) override
    {
        if (!path.isRoot())
            return {path, std::nullopt};
        if (filteredOid)
            return {path, "git:" + filteredOid->gitRev() + ";filtered"};
        auto [subpath, base] = next->getFingerprint(prefix);
        if (!base)
            return {path, std::nullopt};
        return {path, *base + ";" + subpath.abs() + ";tecnix-ignore:" + filterId};
    }

    std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
    {
        if (!path.isRoot() || !filteredOid || !gitLocation)
            return std::nullopt;
        auto base = next->getGitObject(prefix);
        if (!base)
            return std::nullopt;
        // Unchanged: the base's own identity and origin. Over a snapshot the
        // result depends on uncommitted bytes too.
        if (base->oid == *filteredOid || base->origin == GitObjectSource::Origin::Snapshot)
            return GitObjectSource{.oid = *filteredOid, .origin = base->origin};
        return GitObjectSource{
            .oid = *filteredOid,
            .origin = GitObjectSource::Origin::Filtered,
            .filterBase = base->oid,
            .filterText = ignore.text(),
        };
    }

    std::optional<std::filesystem::path> getSourceLocation(const CanonPath & path) override
    {
        if (path.isRoot())
            return gitLocation;
        return std::nullopt;
    }
};

} // namespace

ref<SourceAccessor> makeGitIgnoreFilterAccessor(
    const SourcePath & base,
    GitIgnore ignore,
    std::optional<Hash> filteredOid,
    std::optional<std::filesystem::path> gitLocation)
{
    return make_ref<GitIgnoreFilterAccessor>(base, std::move(ignore), std::move(filteredOid), std::move(gitLocation));
}

} // namespace nix::tecnix
