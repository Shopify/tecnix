#include "nix/store/local-store.hh"
#include "nix/util/file-system.hh"
#include "nix/util/signals.hh"
#include "nix/store/git-source-recipe.hh"
#include "nix/store/git-source-filter.hh"
#include "nix/util/posix-source-accessor.hh"
#include "nix/util/strings.hh"
#include "nix/util/worldtree-client.hh"
#include "nix/util/git.hh"
#include "nix/util/archive.hh"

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

bool LocalStore::acceptsGitSourceNars() const
{
#ifndef _WIN32
    // Not a non-fetching materializer's: its helper owns how filtered trees
    // are made, and Nix would rebuild them itself.
    return (gitSourceLocal || (gitSourceMaterializer && gitSourceMaterializerFetches)) && !gitSourceExternal
           && !config->getReadOnly() && typeid(*this) == typeid(LocalStore);
#else
    return false;
#endif
}

bool LocalStore::hasGitSourceProvider() const
{
    // A fetching materializer can be asked for an object as an external
    // provider can: it makes any committed one.
    return (gitSourceExternal || (gitSourceMaterializer && gitSourceMaterializerFetches)) && supportsGitSourceImports();
}

bool LocalStore::provideGitSource(const StorePath & path, RepairFlag repair)
{
    if (!path.isGit() || !hasGitSourceProvider())
        return false;
    auto hex = path.hashPart();
    auto oid = Hash::parseNonSRIUnprefixed(hex, hex.size() == 40 ? HashAlgorithm::SHA1 : HashAlgorithm::SHA256);
    if (!gitSourceExternal) {
        // A fetching materializer: asking is the import. An object it cannot
        // make (not committed anywhere it fetches from) is not available here.
        // A filtered tree is rebuilt from the recipe this store keeps.
        if (gitSourceFetchesRestricted) {
            warn(
                "not asking the Git source materializer for '%s': it fetches with this daemon's identity, for trusted users only",
                printStorePath(path));
            return false;
        }
        try {
            addGitSourceCopy(path, queryGitSourceRecipe(path), repair);
            return true;
        } catch (Error & e) {
            if (repair)
                warn("cannot repair '%s' with the Git source materializer: %s", printStorePath(path), e.info().msg);
            else
                debug("the Git source materializer cannot provide '%s': %s", printStorePath(path), e.msg());
            return false;
        }
    }
    // The lookup is the request: Worldtree fetches a cold object on demand
    // and answers ENOENT only for an object it does not have.
    if (!GitSourceMaterializer::destinationExists(toRealPath(path)))
        return false;
    if (repair) {
        // The provider owns these bytes, and Nix never writes them: a repair
        // can only check them.
        auto served = computeGitSourceHash(path);
        if (served != oid)
            throw Error(
                "cannot repair '%s': the external Git source directory serves Git object '%s' there, and only its provider can change it",
                printStorePath(path),
                served.gitRev());
    }
    addGitSource(StorePath::gitName, GitObjectSource{.oid = oid});
    return true;
}

void LocalStore::restrictGitSourceFetches()
{
    gitSourceFetchesRestricted = true;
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

namespace {

/** The Git object ID of the file or tree at `path`. */
Hash gitObjectIdOf(const std::filesystem::path & path, HashAlgorithm algo)
{
    return git::dumpHash(algo, SourcePath(makeFSSourceAccessor(path))).hash;
}

/**
 * A tree on disk whose identities are computed from its bytes, for
 * `computeFilteredTree` over a base the materializer made (and Nix verified).
 */
struct HashingGitTreeAccessor : PosixSourceAccessor
{
    std::filesystem::path base;
    Hash rootOid;

    HashingGitTreeAccessor(std::filesystem::path root, Hash rootOid)
        : PosixSourceAccessor(std::filesystem::path(root))
        , base(std::move(root))
        , rootOid(rootOid)
    {
    }

    std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
    {
        if (path.isRoot())
            return GitObjectSource{.oid = rootOid};
        auto st = maybeLstat(path);
        if (!st || (st->type != tDirectory && st->type != tRegular && st->type != tSymlink))
            return std::nullopt; // Not representable in Git.
        return GitObjectSource{.oid = gitObjectIdOf(base / std::string(path.rel()), rootOid.algo)};
    }
};

/**
 * Copy what `ignore` keeps of the directory `from` to `to`, as
 * `computeFilteredTree` keeps it: an ignored entry is skipped (everything
 * below an ignored directory with it), a symlink is never followed, and a
 * directory left empty is dropped. Whether anything was kept.
 */
bool copyFilteredTree(
    const std::filesystem::path & from,
    const std::filesystem::path & to,
    const tecnix::GitIgnore & ignore,
    const std::string & rel)
{
    std::filesystem::create_directory(to);
    bool kept = false;
    for (auto & entry : std::filesystem::directory_iterator(from)) {
        checkInterrupt();
        auto name = entry.path().filename().string();
        auto childRel = rel.empty() ? name : rel + "/" + name;
        auto status = entry.symlink_status();
        bool isDir = std::filesystem::is_directory(status);
        if (ignore.isIgnored(childRel, isDir))
            continue;
        auto target = to / name;
        if (isDir) {
            if (copyFilteredTree(entry.path(), target, ignore, childRel))
                kept = true;
            else
                std::filesystem::remove(target);
        } else if (std::filesystem::is_symlink(status)) {
            std::filesystem::create_symlink(std::filesystem::read_symlink(entry.path()), target);
            kept = true;
        } else if (std::filesystem::is_regular_file(status)) {
            std::filesystem::copy_file(entry.path(), target);
            bool executable =
                (status.permissions() & std::filesystem::perms::owner_exec) != std::filesystem::perms::none;
            std::filesystem::permissions(
                target, executable ? std::filesystem::perms(0555) : std::filesystem::perms(0444));
            kept = true;
        } else
            throw Error("'%s' cannot be in a Git tree", entry.path().string());
    }
    return kept;
}

/** Make a regular file read-only (0444), or 0555 if it is executable. */
void makeFileReadOnly(const std::filesystem::path & path, std::filesystem::file_status status)
{
    bool executable = (status.permissions() & std::filesystem::perms::owner_exec) != std::filesystem::perms::none;
    std::filesystem::permissions(path, executable ? std::filesystem::perms(0555) : std::filesystem::perms(0444));
}

/**
 * Canonicalise a Git object Nix wrote, as the store's paths are: files in a
 * tree 0444 or 0555 (their tree entry's mode), a blob on its own 0444 (a blob
 * ID has no mode), directories 0555 (deepest first, so it can still walk
 * them), and the modification time of every entry 1, symlinks' too, so a
 * builder sees the same metadata wherever the object came from.
 */
void canonicaliseGitSource(const std::filesystem::path & root)
{
    constexpr time_t mtime = 1; // As canonicalisePathMetaData sets it.
    auto status = std::filesystem::symlink_status(root);
    if (std::filesystem::is_regular_file(status)) {
        std::filesystem::permissions(root, std::filesystem::perms(0444));
        return setWriteTime(root, mtime, mtime, false);
    }
    if (!std::filesystem::is_directory(status))
        return;
    std::vector<std::filesystem::path> dirs{root};
    for (auto & entry : std::filesystem::recursive_directory_iterator(root)) {
        auto st = entry.symlink_status();
        if (std::filesystem::is_directory(st)) {
            dirs.push_back(entry.path());
            continue;
        }
        if (std::filesystem::is_regular_file(st))
            makeFileReadOnly(entry.path(), st);
        setWriteTime(entry.path(), mtime, mtime, std::filesystem::is_symlink(st));
    }
    for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
        std::filesystem::permissions(*it, std::filesystem::perms(0555));
        setWriteTime(*it, mtime, mtime, false);
    }
}

} // namespace

void LocalStore::materializeGitSource(const GitObjectSource & source, const std::filesystem::path & destination)
{
    if (rebuildsGitSource(source)) {
        // No Git server has a filtered tree: it is rebuilt from its base.
        rebuildFilteredGitSource(source, destination);
        return;
    }
    if (!gitSourceMaterializer)
        throw Error(
            "Git object '%s' is not here, and this store has no Git source provider to make it (it can only be fetched from a binary cache)",
            source.oid.gitRev());
    gitSourceMaterializer->materialize(source, destination);
    if (gitSourceMaterializerFetches) {
        // The bytes may have come from the network: only the object asked for
        // is recorded.
        auto made = gitObjectIdOf(destination, source.oid.algo);
        if (made != source.oid)
            throw Error(
                "the Git source materializer made Git object '%s' at '%s', not '%s'",
                made.gitRev(),
                destination.string(),
                source.oid.gitRev());
    }
}

bool LocalStore::rebuildsGitSource(const GitObjectSource & source) const
{
    return (gitSourceMaterializerFetches || gitSourceLocal) && source.origin == GitObjectSource::Origin::Filtered
           && source.filterBase && *source.filterBase != source.oid;
}

void LocalStore::rebuildFilteredGitSource(const GitObjectSource & source, const std::filesystem::path & destination)
{
    moveGitSourceIntoPlace(stageFilteredGitSource(source), destination);
}

std::filesystem::path LocalStore::stageFilteredGitSource(const GitObjectSource & source)
{
    assert(source.origin == GitObjectSource::Origin::Filtered && source.filterBase);
    auto described = printStorePath(StorePath::fromGitObject(source.oid));
    auto ignore = tecnix::GitIgnore::fromText(source.filterText);
    if (ignore.text() != source.filterText)
        throw Error("cannot rebuild '%s': its filter text is not normalized", described);

    // The base is a committed tree: imported as any other, so the materializer
    // fetches it (and the next filter of it needs nothing).
    auto basePath = addGitSource(StorePath::gitName, GitObjectSource{.oid = *source.filterBase});
    auto baseReal = toRealPath(basePath);
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(baseReal)))
        throw Error("cannot rebuild '%s': its base '%s' is not a tree", described, source.filterBase->gitRev());

    HashingGitTreeAccessor base(baseReal, *source.filterBase);
    auto filtered = tecnix::computeFilteredTree(base, CanonPath::root, ignore);
    if (!filtered)
        throw Error("cannot rebuild '%s': an object identity under its base tree is unavailable", described);
    if (filtered->oid != source.oid)
        throw Error(
            "Git source recipe for '%s' is wrong: filtering '%s' gives '%s'",
            described,
            source.filterBase->gitRev(),
            filtered->oid.gitRev());

    // Copy what the filter keeps beside the destination and check that the
    // copy is the tree the recipe names. Its directories become read-only only
    // in place: moving a directory needs write access to it (macOS), and their
    // modes are no part of the Git ID.
    auto tmp = gitSourceStaging(StorePath::fromGitObject(source.oid), "rebuild");
    deletePath(tmp);
    try {
        copyFilteredTree(baseReal, tmp, ignore, "");
        auto made = gitObjectIdOf(tmp, source.oid.algo);
        if (made != source.oid)
            throw Error(
                "rebuilding '%s' from '%s' gave Git object '%s'",
                described,
                source.filterBase->gitRev(),
                made.gitRev());
    } catch (...) {
        try {
            deletePath(tmp);
        } catch (std::exception & e) {
            warn("cannot remove '%s': %s", tmp.string(), e.what());
        }
        throw;
    }
    debug("rebuilt '%s' from '%s' (%d new trees)", described, source.filterBase->gitRev(), filtered->newTrees.size());
    return tmp;
}

void LocalStore::moveGitSourceIntoPlace(const std::filesystem::path & staged, const std::filesystem::path & destination)
{
    try {
        std::filesystem::rename(staged, destination);
    } catch (...) {
        try {
            deletePath(staged);
        } catch (std::exception & e) {
            warn("cannot remove '%s': %s", staged.string(), e.what());
        }
        throw;
    }
    // A failure here leaves the destination for the caller's cleanup.
    canonicaliseGitSource(destination);
}

void LocalStore::removeGitSourceBytes(const std::filesystem::path & realPath)
{
    if (gitSourceMaterializer)
        gitSourceMaterializer->cleanup(realPath);
    else if (gitSourceLocal)
        deletePath(realPath); // Makes read-only directories writable; follows no symlink.
    else
        throw Unsupported("Git source cleanup requires the daemon-configured Git source executables");
}

std::filesystem::path LocalStore::gitSourceStaging(const StorePath & path, std::string_view use)
{
    return toRealPath(path).parent_path() / ("." + std::string(use) + "-" + std::string(path.hashPart()));
}

void LocalStore::removeGitSourceStaging(const StorePath & path)
{
    // Nix unpacks NARs and rebuilds filtered trees only in these modes.
    if (!gitSourceLocal && !gitSourceMaterializerFetches)
        return;
    for (auto use : {"fetch", "rebuild"})
        deletePath(gitSourceStaging(path, use));
}

void LocalStore::addGitSourceFromNar(const StorePath & path, Source & nar, std::string_view from, RepairFlag repair)
{
    if (!path.isGit())
        throw Error("'%s' is not a Git source path", printStorePath(path));
    if (!acceptsGitSourceNars())
        throw Unsupported(
            "this store does not keep Git source bytes itself, so it cannot record a Git object from a NAR");
    experimentalFeatureSettings.require(Xp::GitSourceImports);
    auto hex = path.hashPart();
    GitObjectSource source{
        .oid = Hash::parseNonSRIUnprefixed(hex, hex.size() == 40 ? HashAlgorithm::SHA1 : HashAlgorithm::SHA256)};
    if (gitSourceMaterializer)
        gitSourceMaterializer->validateSource(source);
    auto info = ValidPathInfo::makeGitSource(*this, StorePath::gitName, source.oid);
    assert(info.path == path);
    auto realPath = toRealPath(path);
    createDirs(realPath.parent_path());
    createDirs(gitSourceLock(path).parent_path());

    addTempRoot(path); // Before the lock: cooperate with an active GC.
    PathLocks lock({gitSourceLock(path)});
    lock.setDeletion(true);
    invalidatePathInfoCacheFor(path);
    auto existing = maybeQueryPathInfo(path);
    if (existing && (existing->ca != info.ca || !existing->references.empty() || existing->narHash))
        throw Error("existing Git source record does not match the requested Git object");
    if (existing && repair) {
        prepareGitSourceDeletion(path);
        invalidatePathChecked(path);
        existing.reset();
    }
    if (existing) {
        if (GitSourceMaterializer::destinationExists(realPath)) {
            GitSourceMaterializer::checkReady(realPath);
            return;
        }
        markGitSource(path); // The record outlived its bytes; normally already marked.
    } else {
        // A marker without validity is an interrupted attempt: never reuse it.
        if (hasGitSourceMarker(path))
            cleanupGitSource(path);
        if (GitSourceMaterializer::destinationExists(realPath))
            throw Error("refusing to replace unregistered, unmanaged destination '%s'", realPath.string());
        markGitSource(path);
    }

    // Unpack beside the destination; only the object asked for is moved into
    // place. A NAR can hold what no Git tree does, and Git modes are all a NAR
    // keeps of the files' metadata: the Git ID check covers both.
    auto tmp = gitSourceStaging(path, "fetch");
    try {
        deletePath(tmp);
        try {
            restorePath(tmp, nar);
            // A blob is a file and a tree a directory. Git hashes a symlink as
            // the blob of its target, so the ID check alone would take one.
            auto type = std::filesystem::symlink_status(tmp).type();
            if (type != std::filesystem::file_type::regular && type != std::filesystem::file_type::directory)
                throw Error(
                    "the NAR of '%s' from '%s' is not a regular file or directory", printStorePath(path), from);
            auto made = gitObjectIdOf(tmp, source.oid.algo);
            if (made != source.oid)
                throw Error(
                    "the NAR of '%s' from '%s' is Git object '%s'", printStorePath(path), from, made.gitRev());
            std::filesystem::rename(tmp, realPath);
        } catch (...) {
            try {
                deletePath(tmp);
            } catch (std::exception & e) {
                warn("cannot remove '%s': %s", tmp.string(), e.what());
            }
            throw;
        }
        canonicaliseGitSource(realPath);
        checkInterrupt();
        if (!existing)
            registerValidPath(info);
    } catch (...) {
        auto failure = std::current_exception();
        invalidatePathInfoCacheFor(path);
        try {
            if (existing) {
                // The record stays: remove only bytes it may not vouch for.
                if (GitSourceMaterializer::destinationExists(realPath))
                    removeGitSourceBytes(realPath);
            } else if (!isValidPathUncached(path))
                cleanupGitSource(path);
        } catch (std::exception & cleanupError) {
            warn(
                "Git source cleanup failed for '%s'; retaining lifecycle marker for retry: %s",
                realPath.string(),
                cleanupError.what());
        }
        std::rethrow_exception(failure);
    }
}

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
    if (!gitSourceMaterializer && !gitSourceExternal && !gitSourceLocal)
        throw Unsupported("Git source cleanup requires the daemon-configured Git source executables");
    // Must survive invalidation: GC removes the validity row before deleting.
    if (!marked)
        markGitSource(path);
}

void LocalStore::cleanupGitSource(const StorePath & path)
{
    if (gitSourceExternal) {
        // The external provider owns the bytes: drop only Nix's record of them.
    } else {
        removeGitSourceBytes(toRealPath(path));
        removeGitSourceStaging(path);
    }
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
    // Local mode makes no object from its ID alone; it records objects already
    // here and rebuilds filtered trees from bases already here.
    if (!supportsGitSourceImports() && !acceptsGitSourceNars())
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
                    materializeGitSource(source, realPath);
                } catch (...) {
                    auto failure = std::current_exception();
                    try {
                        // Remove partial output; the record and marker stay.
                        removeGitSourceBytes(realPath);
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
        // A filtered tree is rebuilt before its record goes, so a base that is
        // not available or a wrong recipe leaves the record and its recipe.
        std::optional<std::filesystem::path> rebuilt;
        if (rebuildsGitSource(source))
            rebuilt = stageFilteredGitSource(source);
        try {
            // PoC repair deliberately refuses a referenced source. Do not drop
            // reference edges or leave a validity row pointing at partial output.
            prepareGitSourceDeletion(info.path);
            invalidatePathChecked(info.path);
            if (rebuilt) {
                // The recipe file stays. A failure from here leaves the
                // marker, which the next import or GC cleans up.
                removeGitSourceBytes(realPath);
                auto staged = std::move(*rebuilt);
                rebuilt.reset();
                moveGitSourceIntoPlace(staged, realPath);
                registerValidPath(info);
                if (recipe)
                    recordGitSourceRecipe(info.path, *recipe);
                return info.path;
            }
        } catch (...) {
            if (rebuilt) {
                try {
                    deletePath(*rebuilt);
                } catch (std::exception & e) {
                    warn("cannot remove '%s': %s", rebuilt->string(), e.what());
                }
            }
            throw;
        }
    }

    // A marker without validity is an interrupted/failed attempt. Never reuse
    // its output, even if a regular file or directory happens to exist.
    if (hasGitSourceMarker(info.path))
        cleanupGitSource(info.path);
    if (GitSourceMaterializer::destinationExists(realPath))
        throw Error("refusing to replace unregistered, unmanaged destination '%s'", realPath.string());

    // A fetching materializer reads with the daemon's identity: it makes no new
    // object for an untrusted client. A filtered tree is rebuilt, not fetched,
    // and its base comes through here.
    if (gitSourceFetchesRestricted && gitSourceMaterializerFetches
        && !(source.origin == GitObjectSource::Origin::Filtered && source.filterBase
             && *source.filterBase != source.oid))
        throw Error(
            "cannot make Git object '%s' here: the Git source materializer fetches with this daemon's identity, for trusted users only",
            source.oid.gitRev());

    markGitSource(info.path);
    try {
        materializeGitSource(source, realPath);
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
