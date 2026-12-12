#pragma once

#include "source-accessor.hh"

namespace nix {

/**
 * A source accessor that just forwards every operation to another
 * accessor. This is not useful in itself but can be used as a
 * superclass for accessors that do change some operations.
 */
struct ForwardingSourceAccessor : SourceAccessor
{
    ref<SourceAccessor> next;

    ForwardingSourceAccessor(ref<SourceAccessor> next)
        : next(next)
    {
    }

    void readFile(const CanonPath & path, Sink & sink, fun<void(uint64_t)> sizeCallback) override
    {
        next->readFile(path, sink, sizeCallback);
    }

    std::optional<Stat> maybeLstat(const CanonPath & path) override
    {
        return next->maybeLstat(path);
    }

    DirEntries readDirectory(const CanonPath & path) override
    {
        return next->readDirectory(path);
    }

    std::string readLink(const CanonPath & path) override
    {
        return next->readLink(path);
    }

    std::string showPath(const CanonPath & path) override
    {
        return next->showPath(path);
    }

    bool tracksEvalAccesses(const CanonPath & path) override
    {
        return next->tracksEvalAccesses(path);
    }

    /**
     * A forwarding accessor presents `next`'s content verbatim, so its path
     * fingerprints (and any access recording done by computing them) forward
     * too. Accessors that change the presented content must not derive from
     * this class.
     */
    std::pair<CanonPath, std::optional<std::string>> getFingerprint(const CanonPath & path) override
    {
        return next->getFingerprint(path);
    }

    std::optional<std::filesystem::path> getSourceLocation(const CanonPath & path) override
    {
        return next->getSourceLocation(path);
    }

    std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
    {
        return next->getGitObject(path);
    }

    void recordEvalAccess(const CanonPath & path) override
    {
        next->recordEvalAccess(path);
    }

    std::optional<std::filesystem::path> getPhysicalPath(const CanonPath & path) override
    {
        return next->getPhysicalPath(path);
    }
};

} // namespace nix
