#include "nix/store/local-store.hh"
#include "nix/util/file-system.hh"
#include "nix/util/signals.hh"
#include "nix/store/git-source-recipe.hh"
#include "nix/store/git-source-filter.hh"
#include "nix/util/posix-source-accessor.hh"
#include "nix/util/strings.hh"
#include "nix/util/worldtree-client.hh"

#include <cstring>
#ifndef _WIN32
#  include <sys/xattr.h>
#endif

namespace nix {

bool LocalStore::supportsGitSourceImports() const
{
#ifndef _WIN32
    // Overlay stores need their own lifecycle implementation.
    return (gitSourceMaterializer.has_value() || gitSourceExternal) && !config->getReadOnly()
           && typeid(*this) == typeid(LocalStore);
#else
    return false;
#endif
}

bool LocalStore::hasGitSourceProvider() const
{
    return gitSourceExternal && supportsGitSourceImports();
}

bool LocalStore::provideGitSource(const StorePath & path)
{
    if (!path.isGit() || !hasGitSourceProvider())
        return false;
    // The lookup is the request: Worldtree fetches a cold object on demand
    // and answers ENOENT only for an object it does not have.
    if (!GitSourceMaterializer::destinationExists(toRealPath(path)))
        return false;
    auto hex = path.hashPart();
    auto oid = Hash::parseNonSRIUnprefixed(hex, hex.size() == 40 ? HashAlgorithm::SHA1 : HashAlgorithm::SHA256);
    addGitSource(StorePath::gitName, GitObjectSource{.oid = oid});
    return true;
}

void LocalStore::linkGitSourceDirToWorldtree()
{
    auto target = std::filesystem::path(gitSourceWorldtree) / "tecnix" / "objects";
    if (!target.is_absolute())
        throw Error("git-source-worldtree must be an absolute path, got '%s'", gitSourceWorldtree);
    auto link = getRealGitSourceDir();
    createDirs(link.parent_path());
    std::error_code ec;
    auto st = std::filesystem::symlink_status(link, ec);
    if (std::filesystem::is_symlink(st)) {
        if (std::filesystem::read_symlink(link, ec) == target && !ec)
            return;
    } else if (std::filesystem::exists(st)) {
        // An empty directory is what external or materializer mode left behind.
        if (!std::filesystem::is_directory(st) || !std::filesystem::is_empty(link, ec) || ec)
            throw Error(
                "cannot point the Git source directory '%s' at Worldtree: it exists and is not a symlink",
                link.string());
        std::filesystem::remove(link);
    }
    // Create beside it and rename over: never a moment without a link.
    auto tmp = link.parent_path() / (".git-source-link." + std::to_string(getpid()));
    std::filesystem::remove(tmp, ec);
    std::filesystem::create_directory_symlink(target, tmp);
    std::filesystem::rename(tmp, link);
}

#ifndef _WIN32
namespace {

/** A Git tree served by the Worldtree object index, with exact identities. */
struct WorldtreeObjectTreeAccessor : PosixSourceAccessor
{
    std::filesystem::path base;
    Hash rootOid;

    WorldtreeObjectTreeAccessor(std::filesystem::path root, Hash rootOid)
        : PosixSourceAccessor(std::filesystem::path(root))
        , base(std::move(root))
        , rootOid(rootOid)
    {
    }

    std::optional<Hash> readOidXattr(const std::filesystem::path & path, const char * name)
    {
        std::array<char, 40> value{};
#  ifdef __APPLE__
        auto size = ::getxattr(path.c_str(), name, value.data(), value.size(), 0, XATTR_NOFOLLOW);
#  else
        auto size = ::lgetxattr(path.c_str(), name, value.data(), value.size());
#  endif
        if (size != static_cast<ssize_t>(value.size()))
            return std::nullopt;
        return Hash::parseNonSRIUnprefixed(std::string_view(value.data(), value.size()), rootOid.algo);
    }

    Hash blobId(std::string_view bytes)
    {
        return hashString(
            rootOid.algo, "blob " + std::to_string(bytes.size()) + std::string(1, '\0') + std::string(bytes));
    }

    std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
    {
        if (path.isRoot())
            return GitObjectSource{.oid = rootOid};
        auto real = base / std::string(path.rel());
        auto st = lstat(path);
        std::optional<Hash> oid;
        switch (st.type) {
        case tDirectory:
            oid = readOidXattr(real, "user.worldtree.tree-oid");
            break;
        case tRegular:
            oid = readOidXattr(real, "user.worldtree.blob-oid");
            if (!oid)
                oid = blobId(readFile(path)); // A blob ID is a function of the bytes.
            break;
        case tSymlink:
            oid = blobId(readLink(path)); // Linux serves no xattrs on symlinks.
            break;
        case tChar:
        case tBlock:
        case tSocket:
        case tFifo:
        case tUnknown:
            break; // Not representable in Git.
        }
        if (!oid)
            return std::nullopt;
        return GitObjectSource{.oid = *oid};
    }
};

} // namespace
#endif

bool LocalStore::canReproduceGitSources() const
{
    return hasGitSourceProvider() && !gitSourceMaterializerSettings.worldtreeSocket.get().empty();
}

void LocalStore::reproduceGitSource(const GitObjectSource & source)
{
#ifndef _WIN32
    assert(source.origin == GitObjectSource::Origin::Filtered && source.filterBase);
    auto described = printStorePath(StorePath::fromGitObject(source.oid));
    if (!canReproduceGitSources())
        throw Error(
            "cannot reproduce '%s' from its recipe: the daemon setting 'git-source-worldtree-socket' is not set",
            described);
    if (source.oid.algo != HashAlgorithm::SHA1)
        throw Error("cannot reproduce '%s': Worldtree stores SHA-1 objects only", described);
    auto basePath = toRealPath(StorePath::fromGitObject(*source.filterBase));
    // The lookup fetches the base tree on demand, as for any Git source.
    if (!GitSourceMaterializer::destinationExists(basePath) || !std::filesystem::is_directory(basePath))
        throw Error(
            "cannot reproduce '%s': its base tree '%s' is not available from Worldtree",
            described,
            source.filterBase->gitRev());

    auto ignore = tecnix::GitIgnore::fromText(source.filterText);
    if (ignore.text() != source.filterText)
        throw Error("cannot reproduce '%s': its filter text is not normalized", described);

    WorldtreeObjectTreeAccessor base(basePath, *source.filterBase);
    auto filtered = tecnix::computeFilteredTree(base, CanonPath::root, ignore);
    if (!filtered)
        throw Error("cannot reproduce '%s': an object identity under its base tree is unavailable", described);
    if (filtered->oid != source.oid)
        throw Error(
            "Git source recipe for '%s' is wrong: filtering '%s' gives '%s'",
            described,
            source.filterBase->gitRev(),
            filtered->oid.gitRev());

    try {
        auto client = worldtree::Client::connect(gitSourceMaterializerSettings.worldtreeSocket.get());
        auto ws = gitSourceMaterializerSettings.worldtreeWorkspace.get();
        for (auto & [oid, body] : filtered->newTrees) {
            auto stored = client.uploadTree(ws, body);
            if (std::memcmp(stored.data(), oid.hash, stored.size()) != 0)
                throw Error("Worldtree stored a tree for '%s' under a different object ID", described);
        }
    } catch (worldtree::ProtocolError & e) {
        throw Error("cannot store the reproduced trees of '%s' in Worldtree: %s", described, e.what());
    }
    debug(
        "reproduced '%s' from '%s' (%d new trees)", described, source.filterBase->gitRev(), filtered->newTrees.size());
#else
    throw Unsupported("Git source reproduction");
#endif
}

std::filesystem::path LocalStore::gitSourceRecipeFile(const StorePath & path) const
{
    return config->stateDir.get() / "git-source-recipes" / path.to_string();
}

std::optional<GitSourceRecipe> LocalStore::queryGitSourceRecipe(const StorePath & path)
{
    if (!path.isGit())
        return std::nullopt;
    auto file = gitSourceRecipeFile(path);
    if (!pathExists(file) || !isValidPath(path))
        return std::nullopt;
    return GitSourceRecipe::parse(*this, readFile(file), file.string()).second;
}

void LocalStore::recordGitSourceRecipe(const StorePath & path, const GitSourceRecipe & recipe)
{
    auto file = gitSourceRecipeFile(path);
    if (pathExists(file)) {
        // A committed or filtered description beats "uncommitted bytes": the
        // same object is then reproducible. Never replace one recipe by another.
        auto existing = GitSourceRecipe::parse(*this, readFile(file), file.string()).second;
        if (!existing.isSnapshot() || recipe.isSnapshot())
            return;
    }
    createDirs(file.parent_path());
    auto tmp = file.parent_path() / ("." + path.to_string() + ".tmp");
    writeFile(tmp, recipe.to_string(*this, path), 0644, FsSync::Yes);
    std::filesystem::rename(tmp, file);
    openDirectory(file.parent_path()).fsync();
}

std::filesystem::path LocalStore::gitSourceLock(const StorePath & path) const
{
    return config->stateDir.get() / "git-source-locks" / path.to_string();
}

std::filesystem::path LocalStore::gitSourceMarker(const StorePath & path) const
{
    return gitSourceStateDir / path.to_string();
}

bool LocalStore::hasGitSourceMarker(const StorePath & path) const
{
    return GitSourceMaterializer::destinationExists(gitSourceMarker(path));
}

void LocalStore::markGitSource(const StorePath & path)
{
    if (hasGitSourceMarker(path))
        return;
    createDirs(gitSourceStateDir);
    // Persist the parent entry and marker before the helper can create output.
    // This synchronises only daemon-owned lifecycle metadata, never the source.
    openDirectory(gitSourceStateDir.parent_path()).fsync();
    writeFile(gitSourceMarker(path), "", 0600, FsSync::Yes);
    openDirectory(gitSourceStateDir).fsync();
}

void LocalStore::prepareGitSourceDeletion(const StorePath & path)
{
    auto marked = hasGitSourceMarker(path);
    if (!marked) {
        auto info = maybeQueryPathInfo(path);
        if (!info || info->narHash)
            return;
    }
    if (!gitSourceMaterializer && !gitSourceExternal)
        throw Unsupported("Git source cleanup requires the daemon-configured Git source executables");
    // Must survive invalidation: GC removes the validity row before deleting.
    if (!marked)
        markGitSource(path);
}

void LocalStore::cleanupGitSource(const StorePath & path)
{
    if (gitSourceExternal) {
        // The external provider owns the bytes: drop only Nix's record of them.
    } else if (!gitSourceMaterializer)
        throw Unsupported("Git source cleanup requires the daemon-configured Git source executables");
    else
        gitSourceMaterializer->cleanup(toRealPath(path));
    std::error_code ec;
    // The recipe first: a marker without a record is retried, a recipe is not.
    std::filesystem::remove(gitSourceRecipeFile(path), ec);
    if (ec)
        throw SystemError(ec, "removing Git source recipe");
    std::filesystem::remove(gitSourceMarker(path), ec);
    if (ec)
        throw SystemError(ec, "removing Git source lifecycle marker");
    openDirectory(gitSourceStateDir).fsync();
}

StorePath LocalStore::addGitSource(std::string_view name, const GitObjectSource & source, RepairFlag repair)
{
    if (!supportsGitSourceImports())
        throw Unsupported(
            "Git source imports require a writable local store and either both daemon-configured executables or git-source-dir-external");
    experimentalFeatureSettings.require(Xp::GitSourceImports);
    if (gitSourceMaterializer)
        gitSourceMaterializer->validateSource(source); // Also enforced on cache hits.
    else if (source.oid.algo != HashAlgorithm::SHA1 && source.oid.algo != HashAlgorithm::SHA256)
        throw Error("Git source imports require a SHA-1 or SHA-256 object ID");
    auto info = ValidPathInfo::makeGitSource(*this, name, source.oid);
    auto recipe = GitSourceRecipe::fromSource(source);
    auto realPath = toRealPath(info.path);
    if (!gitSourceExternal)
        createDirs(realPath.parent_path());
    createDirs(gitSourceLock(info.path).parent_path());

    addTempRoot(info.path); // Before the lock: cooperate with an active GC.
    PathLocks lock({gitSourceLock(info.path)});
    lock.setDeletion(true);
    invalidatePathInfoCacheFor(info.path);
    auto existing = maybeQueryPathInfo(info.path);
    if (existing && (existing->ca != info.ca || !existing->references.empty() || existing->narHash))
        throw Error("existing Git source record does not match the requested Git object");
    if (gitSourceExternal) {
        // `/nix/git` is provided externally (e.g. a lazy Worldtree object mount).
        // Never materialize, delete or unmount: only record what it provides.
        // The lookup itself may fetch the object lazily.
        if (!GitSourceMaterializer::destinationExists(realPath)) {
            // Not in Worldtree: a filtered tree is reproduced from its recipe.
            if (source.origin != GitObjectSource::Origin::Filtered || !canReproduceGitSources())
                throw Error("the external Git source directory does not provide '%s'", realPath.string());
            reproduceGitSource(source);
            if (!GitSourceMaterializer::destinationExists(realPath))
                throw Error("Worldtree does not serve the reproduced Git source '%s'", realPath.string());
        }
        GitSourceMaterializer::checkReady(realPath);
        if (!existing) {
            markGitSource(info.path); // Lets GC find and drop the record later.
            registerValidPath(info);
        }
        if (recipe)
            recordGitSourceRecipe(info.path, *recipe);
        return info.path;
    }
    if (existing) {
        if (!repair) {
            // The record outlives the helper's output (e.g. a mount lost on
            // reboot). Only call the materializer when the path is absent.
            if (!GitSourceMaterializer::destinationExists(realPath)) {
                markGitSource(info.path); // Normally already present.
                try {
                    gitSourceMaterializer->materialize(source, realPath);
                } catch (...) {
                    auto failure = std::current_exception();
                    try {
                        // Remove partial output; the record and marker stay.
                        gitSourceMaterializer->cleanup(realPath);
                    } catch (std::exception & cleanupError) {
                        warn("Git source cleanup failed for '%s': %s", realPath.string(), cleanupError.what());
                    }
                    std::rethrow_exception(failure);
                }
            }
            GitSourceMaterializer::checkReady(realPath);
            if (recipe)
                recordGitSourceRecipe(info.path, *recipe);
            return info.path;
        }
        // PoC repair deliberately refuses a referenced source. Do not drop
        // reference edges or leave a validity row pointing at partial output.
        prepareGitSourceDeletion(info.path);
        invalidatePathChecked(info.path);
    }

    // A marker without validity is an interrupted/failed attempt. Never reuse
    // its output, even if a regular file or directory happens to exist.
    if (hasGitSourceMarker(info.path))
        cleanupGitSource(info.path);
    if (GitSourceMaterializer::destinationExists(realPath))
        throw Error("refusing to replace unregistered, unmanaged destination '%s'", realPath.string());

    markGitSource(info.path);
    try {
        gitSourceMaterializer->materialize(source, realPath);
        checkInterrupt();
        registerValidPath(info);
        if (recipe)
            recordGitSourceRecipe(info.path, *recipe);
    } catch (...) {
        auto failure = std::current_exception();
        // Cancellation may also interrupt cleanup. In that case the durable
        // marker remains, and the next import or GC retries the cleanup.
        invalidatePathInfoCacheFor(info.path);
        try {
            // Registration may have committed before an error was observed.
            // Never remove output that is still registered (or whose database
            // state we cannot determine). Also discard optimistic cache entries
            // left by a rolled-back registration transaction.
            if (!isValidPathUncached(info.path))
                cleanupGitSource(info.path);
        } catch (std::exception & cleanupError) {
            warn(
                "Git source cleanup failed for '%s'; retaining lifecycle marker for retry: %s",
                realPath.string(),
                cleanupError.what());
        }
        std::rethrow_exception(failure);
    }
    return info.path;
}

} // namespace nix
