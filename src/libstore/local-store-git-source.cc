#include "nix/store/local-store.hh"
#include "nix/util/file-system.hh"
#include "nix/util/signals.hh"
#include "nix/store/git-source-recipe.hh"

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
    experimentalFeatureSettings.require(Xp::GitHashing);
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
        if (!GitSourceMaterializer::destinationExists(realPath))
            throw Error("the external Git source directory does not provide '%s'", realPath.string());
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
