#include "nix/fetchers/filtering-source-accessor.hh"
#include "nix/util/sync.hh"

#include <boost/unordered/unordered_flat_set.hpp>

namespace nix {

std::optional<std::filesystem::path> FilteringSourceAccessor::getPhysicalPath(const CanonPath & path)
{
    checkAccess(path);
    return next->getPhysicalPath(prefix / path);
}

void FilteringSourceAccessor::readFile(const CanonPath & path, Sink & sink, fun<void(uint64_t)> sizeCallback)
{
    checkAccess(path);
    return next->readFile(prefix / path, sink, sizeCallback);
}

bool FilteringSourceAccessor::pathExists(const CanonPath & path)
{
    return isAllowed(path) && next->pathExists(prefix / path);
}

std::optional<SourceAccessor::Stat> FilteringSourceAccessor::maybeLstat(const CanonPath & path)
{
    return isAllowed(path) ? next->maybeLstat(prefix / path) : std::nullopt;
}

SourceAccessor::Stat FilteringSourceAccessor::lstat(const CanonPath & path)
{
    checkAccess(path);
    return next->lstat(prefix / path);
}

SourceAccessor::DirEntries FilteringSourceAccessor::readDirectory(const CanonPath & path)
{
    checkAccess(path);
    DirEntries entries;
    for (auto & entry : next->readDirectory(prefix / path)) {
        if (isAllowed(path / entry.first))
            entries.insert(std::move(entry));
    }
    return entries;
}

std::string FilteringSourceAccessor::readLink(const CanonPath & path)
{
    checkAccess(path);
    return next->readLink(prefix / path);
}

std::string FilteringSourceAccessor::showPath(const CanonPath & path)
{
    return displayPrefix + next->showPath(prefix / path) + displaySuffix;
}

std::pair<CanonPath, std::optional<std::string>> FilteringSourceAccessor::getFingerprint(const CanonPath & path)
{
    if (fingerprint)
        return {path, fingerprint};
    return next->getFingerprint(prefix / path);
}

std::optional<std::filesystem::path> FilteringSourceAccessor::getSourceLocation(const CanonPath & path)
{
    return next->getSourceLocation(prefix / path);
}

std::optional<GitObjectSource> FilteringSourceAccessor::getGitObject(const CanonPath & path)
{
    checkAccess(path);
    // An arbitrary predicate can hide descendants even if this path is
    // allowed. Never certify the unfiltered underlying object as this view.
    throw Error("Git source imports do not support path filtering at '%s'", showPath(path));
}

bool FilteringSourceAccessor::tracksEvalAccesses(const CanonPath & path)
{
    return isAllowed(path) && next->tracksEvalAccesses(prefix / path);
}

void FilteringSourceAccessor::recordEvalAccess(const CanonPath & path)
{
    checkAccess(path);
    next->recordEvalAccess(prefix / path);
}

std::shared_ptr<const Provenance> FilteringSourceAccessor::getProvenance(const CanonPath & path)
{
    if (provenance)
        return SourceAccessor::getProvenance(path);
    return next->getProvenance(prefix / path);
}

void FilteringSourceAccessor::invalidateCache(const CanonPath & path)
{
    next->invalidateCache(prefix / path);
}

void FilteringSourceAccessor::checkAccess(const CanonPath & path)
{
    if (!isAllowed(path))
        throw makeNotAllowedError(path);
}

struct AllowListSourceAccessorImpl : AllowListSourceAccessor
{
    SharedSync<std::set<CanonPath>> allowedPrefixes;
    SharedSync<boost::unordered_flat_set<CanonPath>> allowedPaths;

    SharedSync<boost::unordered_flat_set<CanonPath>> knownAllowed;

    AllowListSourceAccessorImpl(
        ref<SourceAccessor> next,
        std::set<CanonPath> && allowedPrefixes,
        boost::unordered_flat_set<CanonPath> && allowedPaths,
        MakeNotAllowedError && makeNotAllowedError)
        : AllowListSourceAccessor(SourcePath(next), std::move(makeNotAllowedError))
        , allowedPrefixes(std::move(allowedPrefixes))
        , allowedPaths(std::move(allowedPaths))
    {
    }

    bool isAllowed(const CanonPath & path) override
    {
        if (knownAllowed.readLock()->contains(path))
            return true;
        if (!(allowedPaths.readLock()->contains(path) || path.isAllowed(*allowedPrefixes.readLock())))
            return false;
        // Only cache allows since allow may be widened later by `allowPrefix` but not narrowed
        // and `CanonPath::isAllowed` may do more expensive I/O for a hot path (and this struct
        // cannot be inherited/overriden externally)
        knownAllowed.lock()->insert(path);
        return true;
    }

    std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
    {
        checkAccess(path);
        // A prefix grant covers the entire subtree. An exact-path grant
        // only suffices for a leaf; it must not expose excluded descendants.
        if (!path.isAllowed(*allowedPrefixes.readLock()) && next->lstat(prefix / path).type == tDirectory)
            throw Error("Git source imports do not support path filtering at '%s'", showPath(path));
        return next->getGitObject(prefix / path);
    }

    void allowPrefix(CanonPath prefix) override
    {
        allowedPrefixes.lock()->insert(std::move(prefix));
    }
};

ref<AllowListSourceAccessor> AllowListSourceAccessor::create(
    ref<SourceAccessor> next,
    std::set<CanonPath> && allowedPrefixes,
    boost::unordered_flat_set<CanonPath> && allowedPaths,
    MakeNotAllowedError && makeNotAllowedError)
{
    return make_ref<AllowListSourceAccessorImpl>(
        next, std::move(allowedPrefixes), std::move(allowedPaths), std::move(makeNotAllowedError));
}

bool CachingFilteringSourceAccessor::isAllowed(const CanonPath & path)
{
    {
        auto c(cache.readLock());
        auto i = c->find(path);
        if (i != c->end())
            return i->second;
    }
    auto res = isAllowedUncached(path);
    cache.lock()->emplace(path, res);
    return res;
}

} // namespace nix
