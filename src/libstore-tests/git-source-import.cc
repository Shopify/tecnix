#include <gtest/gtest.h>
#include <future>

#include "nix/store/local-store.hh"
#include "nix/store/binary-cache-store.hh"
#include "nix/store/store-open.hh"
#include "nix/util/source-path.hh"
#include "nix/util/posix-source-accessor.hh"
#include "nix/store/gc-store.hh"
#include "nix/store/globals.hh"
#include "nix/store/sqlite.hh"
#include "nix/util/current-process.hh"
#include "nix/util/file-system.hh"
#include "nix/util/finally.hh"
#include "nix/util/processes.hh"

namespace nix {

#ifndef _WIN32
/* Integration tests: require a fully rebuilt libstore, never the cached ABI.
   All data and helper executables are confined to this temporary root. */
class GitSourceImportTest : public ::testing::Test
{
protected:
    std::filesystem::path root = createTempDir();
    AutoDelete cleanup{root};
    std::set<ExperimentalFeature> oldFeatures;
    std::string oldProgram, oldCleanup, oldGitDir;
    GitObjectSource source{.gitDir = root / "repo.git", .oid = hashString(HashAlgorithm::SHA1, "fixture")};

    void SetUp() override
    {
        oldFeatures = experimentalFeatureSettings.experimentalFeatures.get();
        oldProgram = gitSourceMaterializerSettings.program.get();
        oldCleanup = gitSourceMaterializerSettings.cleanupProgram.get();
        oldGitDir = gitSourceMaterializerSettings.gitDir.get();
        auto features = oldFeatures;
        features.insert(Xp::GitSourceImports); // Implies git-hashing.
        experimentalFeatureSettings.experimentalFeatures = features;
        createDirs(source.gitDir);
        gitSourceMaterializerSettings.gitDir = source.gitDir.string();
        configure("record-count", "cleanup-count");
    }

    void TearDown() override
    {
        gitSourceMaterializerSettings.program = oldProgram;
        gitSourceMaterializerSettings.cleanupProgram = oldCleanup;
        gitSourceMaterializerSettings.gitDir = oldGitDir;
        experimentalFeatureSettings.experimentalFeatures = oldFeatures;
    }

    void configure(const std::string & materialize, const std::string & remove)
    {
        auto self = getSelfExe();
        ASSERT_TRUE(self);
        auto helper = self->parent_path() / "nix-store-git-source-test-helper";
        ASSERT_TRUE(std::filesystem::is_regular_file(helper));
        for (auto mode : {materialize, remove})
            if (!pathExists(root / mode))
                std::filesystem::create_symlink(helper, root / mode);
        gitSourceMaterializerSettings.program = (root / materialize).string();
        gitSourceMaterializerSettings.cleanupProgram = (root / remove).string();
    }

    ref<LocalStore> open()
    {
        return make_ref<LocalStore>(make_ref<LocalStoreConfig>(root / "store-root", StringMap{}));
    }

    StorePath expected(const StoreDirConfig & store)
    {
        return ValidPathInfo::makeGitSource(store, "source", source.oid).path;
    }

    void collect(LocalStore & store, const StorePath & path)
    {
        GCOptions options;
        options.action = GCOptions::gcDeleteSpecific;
        options.pathsToDelete.insert(path);
        GCResults results;
        store.collectGarbage(options, results);
        EXPECT_TRUE(results.paths.contains(store.printStorePath(path)));
    }
};

TEST_F(GitSourceImportTest, importsCachesAndReopensWithoutNarHash)
{
    std::optional<StorePath> path;
    {
        auto store = open();
        path = store->addGitSource("source", source);
        EXPECT_EQ(*path, expected(*store));
        auto info = store->queryPathInfo(*path);
        EXPECT_FALSE(info->narHash.has_value());
        EXPECT_EQ(info->requireGitSourceHash(), source.oid);
        EXPECT_EQ(info->narSize, 0u);
        EXPECT_TRUE(pathExists(store->gitSourceStateDir / path->to_string()));
        EXPECT_EQ(store->addGitSource("source", source), *path);
        // A client-side repository is not part of identity and is ignored.
        auto otherRepo = source;
        otherRepo.gitDir = root / "other.git";
        EXPECT_EQ(store->addGitSource("source", otherRepo), *path);
    }
    {
        auto store = open();
        EXPECT_EQ(store->addGitSource("source", source), *path);
        EXPECT_EQ(readFile(source.gitDir / "calls"), "call\n");
    }
}

TEST_F(GitSourceImportTest, directoryIsTrustedWithoutTraversal)
{
    configure("directory", "cleanup-count");
    auto store = open();
    auto path = store->addGitSource("source", source);
    EXPECT_FALSE(store->queryPathInfo(path)->narHash.has_value());
    EXPECT_EQ(
        std::filesystem::symlink_status(store->toRealPath(path) / "must-not-traverse").type(),
        std::filesystem::file_type::fifo);
    StringSink sink;
    EXPECT_THROW(store->narFromPath(path, sink), Unsupported);
    EXPECT_TRUE(sink.s.empty());
}

TEST_F(GitSourceImportTest, failedMaterializationUsesCleanupAndNeverRegisters)
{
    configure("fail", "cleanup-count");
    auto store = open();
    auto path = expected(*store);
    EXPECT_THROW(store->addGitSource("source", source), ExecError);
    EXPECT_FALSE(store->isValidPathUncached(path));
    EXPECT_FALSE(pathExists(store->toRealPath(path)));
    EXPECT_FALSE(pathExists(store->gitSourceStateDir / path.to_string()));
    EXPECT_EQ(readFile(source.gitDir / "cleanups"), "cleanup\n");
}

TEST_F(GitSourceImportTest, failedCleanupSurvivesRestartAndIsRetriedBeforeImport)
{
    configure("fail", "cleanup-fail");
    {
        auto store = open();
        auto path = expected(*store);
        EXPECT_THROW(store->addGitSource("source", source), ExecError);
        EXPECT_FALSE(store->isValidPathUncached(path));
        EXPECT_TRUE(pathExists(store->toRealPath(path)));
        EXPECT_TRUE(pathExists(store->gitSourceStateDir / path.to_string()));
    }
    configure("record-count", "cleanup-count");
    auto store = open();
    auto path = store->addGitSource("source", source);
    EXPECT_TRUE(store->isValidPath(path));
    EXPECT_EQ(readFile(source.gitDir / "cleanups"), "cleanup\n");
    EXPECT_EQ(readFile(source.gitDir / "calls"), "call\n");
}

TEST_F(GitSourceImportTest, garbageCollectionDelegatesCleanup)
{
    std::optional<StorePath> path;
    {
        auto store = open();
        path = store->addGitSource("source", source);
    } // Release the temporary root before GC.
    auto store = open();
    collect(*store, *path);
    EXPECT_FALSE(store->isValidPathUncached(*path));
    EXPECT_FALSE(pathExists(store->toRealPath(*path)));
    EXPECT_FALSE(pathExists(store->gitSourceStateDir / path->to_string()));
    EXPECT_EQ(readFile(source.gitDir / "cleanups"), "cleanup\n");
}

TEST_F(GitSourceImportTest, garbageCollectionFailureRetainsMarkerAndCanRetry)
{
    std::optional<StorePath> path;
    {
        auto store = open();
        path = store->addGitSource("source", source);
    }
    configure("record-count", "cleanup-fail");
    {
        auto store = open();
        EXPECT_THROW(collect(*store, *path), ExecError);
        EXPECT_FALSE(store->isValidPathUncached(*path));
        EXPECT_TRUE(pathExists(store->toRealPath(*path)));
        EXPECT_TRUE(pathExists(store->gitSourceStateDir / path->to_string()));
    }
    configure("record-count", "cleanup-count");
    auto store = open();
    collect(*store, *path);
    EXPECT_FALSE(pathExists(store->toRealPath(*path)));
    EXPECT_FALSE(pathExists(store->gitSourceStateDir / path->to_string()));
}

TEST_F(GitSourceImportTest, concurrentImportsRunHelperOnce)
{
    auto store = open();
    auto first = std::async(std::launch::async, [&] { return store->addGitSource("source", source); });
    auto second = std::async(std::launch::async, [&] { return store->addGitSource("source", source); });
    EXPECT_EQ(first.get(), second.get());
    EXPECT_EQ(readFile(source.gitDir / "calls"), "call\n");
}

TEST_F(GitSourceImportTest, repairDelegatesCleanupBeforeRematerializing)
{
    auto store = open();
    auto path = store->addGitSource("source", source);
    EXPECT_EQ(store->addGitSource("source", source, Repair), path);
    EXPECT_EQ(readFile(source.gitDir / "calls"), "call\ncall\n");
    EXPECT_EQ(readFile(source.gitDir / "cleanups"), "cleanup\n");
    EXPECT_TRUE(store->isValidPathUncached(path));
}

TEST_F(GitSourceImportTest, repairRefusesReferencedSourceWithoutDeletingIt)
{
    auto store = open();
    auto path = store->addGitSource("source", source);
    auto hash = hashString(HashAlgorithm::SHA256, "referrer");
    ValidPathInfo referrer{store->makeStorePath("source", hash, "referrer"), {*store, hash}};
    referrer.references.insert(path);
    store->registerValidPath(referrer);
    EXPECT_THROW(store->addGitSource("source", source, Repair), Error);
    EXPECT_TRUE(store->isValidPathUncached(path));
    EXPECT_TRUE(pathExists(store->toRealPath(path)));
    EXPECT_FALSE(pathExists(source.gitDir / "cleanups"));
}

TEST_F(GitSourceImportTest, unmanagedCollisionIsNotDeleted)
{
    auto store = open();
    auto path = expected(*store);
    writeFile(store->toRealPath(path), "unmanaged");
    EXPECT_THROW(store->addGitSource("source", source), Error);
    EXPECT_EQ(readFile(store->toRealPath(path)), "unmanaged");
    EXPECT_FALSE(pathExists(source.gitDir / "calls"));
    EXPECT_FALSE(pathExists(source.gitDir / "cleanups"));
}

TEST_F(GitSourceImportTest, pendingHelperOutputCannotBeReusedByNarIngestion)
{
    configure("fail", "cleanup-fail");
    auto store = open();
    auto path = expected(*store);
    EXPECT_THROW(store->addGitSource("source", source), ExecError);
    auto before = readFile(store->toRealPath(path));
    auto info = ValidPathInfo::makeGitSource(*store, "source", source.oid);
    info.narHash = hashString(HashAlgorithm::SHA256, "NAR");
    info.narSize = 1;
    StringSource nar(std::string_view{});
    EXPECT_THROW(store->addToStore(info, nar, Repair, NoCheckSigs), Unsupported);
    // A stale legacy .unpacked marker must not bypass the same guard in bulk
    // imports. The source must never be read or accepted as a valid NAR.
    auto unpacked = store->toRealPath(path);
    unpacked += ".unpacked";
    writeFile(unpacked, "");
    Store::PathsSource sources;
    sources.emplace_back(info, std::make_unique<StringSource>(std::string_view{}));
    Activity act(*logger, actCopyPaths);
    EXPECT_THROW(store->addMultipleToStore(std::move(sources), act, NoRepair, NoCheckSigs), Unsupported);
    EXPECT_EQ(readFile(store->toRealPath(path)), before);
    EXPECT_FALSE(store->isValidPathUncached(path));
}

TEST_F(GitSourceImportTest, garbageCollectionRetriesMarkerWithoutDestination)
{
    auto store = open();
    auto path = expected(*store);
    createDirs(store->gitSourceStateDir);
    writeFile(store->gitSourceStateDir / path.to_string(), "");
    GCOptions options;
    GCResults results;
    store->collectGarbage(options, results);
    EXPECT_FALSE(pathExists(store->gitSourceStateDir / path.to_string()));
    EXPECT_EQ(readFile(source.gitDir / "cleanups"), "cleanup\n");
}

TEST_F(GitSourceImportTest, externalGitSourceDirectoryIsRecordedNotMaterialized)
{
    auto oldExternal = gitSourceMaterializerSettings.external.get();
    Finally restore([&]() { gitSourceMaterializerSettings.external = oldExternal; });
    gitSourceMaterializerSettings.program = "";
    gitSourceMaterializerSettings.cleanupProgram = "";
    gitSourceMaterializerSettings.external = true;
    std::optional<StorePath> imported;
    {
        auto store = open();
        auto path = expected(*store);
        EXPECT_THROW(store->addGitSource("source", source), Error); // Not provided (yet).
        EXPECT_FALSE(store->isValidPathUncached(path));
        writeFile(store->toRealPath(path), "provided"); // E.g. a lazy Worldtree object mount.
        EXPECT_EQ(store->addGitSource("source", source), path);
        EXPECT_TRUE(store->isValidPathUncached(path));
        EXPECT_EQ(store->addGitSource("source", source), path);
        EXPECT_FALSE(pathExists(source.gitDir / "calls")); // No helper ever ran.
        // Readable through the store at its real (relocated) location, as
        // the evaluator does for `/nix/git/<oid>/...` in pure mode.
        auto git = store->getGitSourceFSAccessor(true);
        ASSERT_TRUE(git);
        EXPECT_EQ(git->readFile(CanonPath(path.to_string())), "provided");
        EXPECT_EQ(git->lstat(CanonPath::root).type, SourceAccessor::tDirectory);
        EXPECT_EQ( // Logical, not the relocated directory.
            git->getSourceLocation(CanonPath(path.to_string())),
            std::filesystem::path(store->printStorePath(path)));
        auto other = StorePath::parseGitBaseName(std::string(40, 'a'));
        writeFile(store->toRealPath(other), "unrecorded");
        EXPECT_THROW(git->readFile(CanonPath(other.to_string())), InvalidPath); // Present, not recorded.
        EXPECT_THROW(git->lstat(CanonPath("not-an-object-id")), BadStorePath);
        imported = path;
    } // Release the temporary root before GC.
    auto store = open();
    auto path = *imported;
    collect(*store, path); // GC drops only Nix's record.
    EXPECT_FALSE(store->isValidPathUncached(path));
    EXPECT_EQ(readFile(store->toRealPath(path)), "provided");
    EXPECT_FALSE(pathExists(store->gitSourceStateDir / path.to_string()));
    EXPECT_FALSE(pathExists(source.gitDir / "cleanups"));
}

/* External mode, objects provided under `<real git dir>/<oid>`. */
struct ExternalGitSources
{
    bool oldExternal = gitSourceMaterializerSettings.external.get();

    ExternalGitSources()
    {
        gitSourceMaterializerSettings.program = "";
        gitSourceMaterializerSettings.cleanupProgram = "";
        gitSourceMaterializerSettings.external = true;
    }

    ~ExternalGitSources()
    {
        gitSourceMaterializerSettings.external = oldExternal;
    }
};

TEST_F(GitSourceImportTest, recipesAreRecordedWithTheRecordAndDroppedByGc)
{
    ExternalGitSources external;
    auto base = hashString(HashAlgorithm::SHA1, "base tree");
    GitObjectSource filtered{
        .oid = source.oid, .origin = GitObjectSource::Origin::Filtered, .filterBase = base, .filterText = "*.o\n"};
    GitObjectSource snapshot{.oid = source.oid, .origin = GitObjectSource::Origin::Snapshot};
    GitObjectSource committed{.oid = source.oid};
    std::optional<StorePath> imported;
    {
        auto store = open();
        auto path = expected(*store);
        writeFile(store->toRealPath(path), "provided");

        store->addGitSource("source", committed);
        EXPECT_FALSE(store->queryGitSourceRecipe(path));
        store->addGitSource("source", snapshot);
        ASSERT_TRUE(store->queryGitSourceRecipe(path));
        EXPECT_TRUE(store->queryGitSourceRecipe(path)->isSnapshot());
        // A recipe supersedes "uncommitted bytes", never the reverse.
        store->addGitSource("source", filtered);
        EXPECT_EQ(store->queryGitSourceRecipe(path), (GitSourceRecipe{.base = base, .filter = "*.o\n"}));
        store->addGitSource("source", snapshot);
        store->addGitSource("source", committed);
        EXPECT_EQ(store->queryGitSourceRecipe(path)->base, base);
        imported = path;
    }
    auto store = open(); // Durable across restarts.
    EXPECT_EQ(store->queryGitSourceRecipe(*imported)->base, base);
    collect(*store, *imported);
    EXPECT_FALSE(store->queryGitSourceRecipe(*imported));
    EXPECT_FALSE(pathExists(store->gitSourceRecipeFile(*imported)));
}

TEST_F(GitSourceImportTest, binaryCachesGetRecipesNeverBytes)
{
    ExternalGitSources external;
    auto store = open();
    auto base = hashString(HashAlgorithm::SHA1, "base tree");
    auto makeSource = [&](std::string_view seed, GitObjectSource::Origin origin, std::string filter = "") {
        GitObjectSource s{.oid = hashString(HashAlgorithm::SHA1, seed), .origin = origin};
        if (origin == GitObjectSource::Origin::Filtered) {
            s.filterBase = base;
            s.filterText = filter;
        }
        auto path = ValidPathInfo::makeGitSource(*store, "source", s.oid).path;
        writeFile(store->toRealPath(path), "provided");
        store->addGitSource("source", s);
        return path;
    };
    auto committed = makeSource("committed", GitObjectSource::Origin::Committed);
    auto filtered = makeSource("filtered", GitObjectSource::Origin::Filtered, "build/\n");
    auto snapshot = makeSource("snapshot", GitObjectSource::Origin::Snapshot);

    // An ordinary output referring to all three.
    writeFile(root / "output", "uses sources");
    auto output = static_cast<Store &>(*store).addToStore(
        "output",
        SourcePath(makeFSSourceAccessor(root / "output")),
        ContentAddressMethod::Raw::NixArchive,
        HashAlgorithm::SHA256,
        {committed, filtered, snapshot});

    auto cacheDir = root / "cache";
    auto cache = openStore("file://" + cacheDir.string() + "?compression=none");
    copyClosure(*store, *cache, RealisedPath::Set{RealisedPath(output)});

    EXPECT_FALSE(pathExists(cacheDir / (std::string(committed.hashPart()) + ".gitsource")));
    EXPECT_FALSE(pathExists(cacheDir / (std::string(snapshot.hashPart()) + ".gitsource")));
    EXPECT_TRUE(pathExists(cacheDir / (std::string(filtered.hashPart()) + ".gitsource")));
    for (auto & git : {committed, filtered, snapshot})
        EXPECT_FALSE(pathExists(cacheDir / (std::string(git.hashPart()) + ".narinfo")));

    // Published markers: the committed object and the filtered tree's base,
    // which a reader fetches to rebuild it; never a snapshot or a filtered tree.
    auto marked = [&](const StorePath & p) {
        return pathExists(cacheDir / "git" / (std::string(p.hashPart()) + ".published"));
    };
    EXPECT_TRUE(marked(committed));
    EXPECT_TRUE(marked(StorePath::fromGitObject(base)));
    EXPECT_FALSE(marked(filtered));
    EXPECT_FALSE(marked(snapshot));
    EXPECT_EQ(
        readFile(cacheDir / "git" / (std::string(committed.hashPart()) + ".published")),
        "GitObject: " + std::string(committed.hashPart()) + "\n");

    auto published = cache->queryPathInfo(output);
    EXPECT_EQ(published->references, (StorePathSet{committed, filtered, snapshot}));
    EXPECT_EQ(cache->queryGitSourceRecipe(filtered), (GitSourceRecipe{.base = base, .filter = "build/\n"}));
    EXPECT_FALSE(cache->queryGitSourceRecipe(committed));
}

TEST_F(GitSourceImportTest, filteredTreesAreReproducedFromRecipesAndVerified)
{
    auto oldWorldtree = gitSourceMaterializerSettings.worldtree.get();
    auto oldSocket = gitSourceMaterializerSettings.worldtreeSocket.get();
    Finally restore([&]() {
        gitSourceMaterializerSettings.worldtree = oldWorldtree;
        gitSourceMaterializerSettings.worldtreeSocket = oldSocket;
    });
    gitSourceMaterializerSettings.program = "";
    gitSourceMaterializerSettings.cleanupProgram = "";
    auto objects = root / "wt" / "tecnix" / "objects";
    createDirs(objects);
    gitSourceMaterializerSettings.worldtree = (root / "wt").string();

    // The base tree B as the object index serves it: {a.txt, b.log, build/x}.
    auto baseOid = hashString(HashAlgorithm::SHA1, "base tree");
    auto baseDir = objects / baseOid.gitRev();
    createDirs(baseDir / "build");
    writeFile(baseDir / "a.txt", "hello");
    writeFile(baseDir / "b.log", "noise");
    writeFile(baseDir / "build" / "x", "artifact");

    // T = tree {100644 a.txt}, computed from raw Git object bytes.
    auto blob = hashString(HashAlgorithm::SHA1, std::string("blob 5\0hello", 12));
    auto entry = std::string("100644 a.txt\0", 13) + std::string((const char *) blob.hash, blob.hashSize);
    auto tree = hashString(HashAlgorithm::SHA1, "tree " + std::to_string(entry.size()) + std::string(1, '\0') + entry);
    GitObjectSource filtered{
        .oid = tree,
        .origin = GitObjectSource::Origin::Filtered,
        .filterBase = baseOid,
        .filterText = "*.log\nbuild/\n"};

    {
        auto store = open();
        // Without a control socket there is nowhere to store the trees.
        EXPECT_FALSE(store->canReproduceGitSources());
        EXPECT_THROW(store->addGitSource("source", filtered), Error);
    }
    gitSourceMaterializerSettings.worldtreeSocket = (root / "no-such.sock").string();
    auto store = open();
    ASSERT_TRUE(store->canReproduceGitSources());
    auto message = [&](const GitObjectSource & s) -> std::string {
        try {
            store->addGitSource("source", s);
        } catch (Error & e) {
            return e.msg();
        }
        return "";
    };
    // A correct recipe passes verification and fails only at the upload.
    EXPECT_NE(message(filtered).find("worldtree"), std::string::npos) << message(filtered);
    EXPECT_EQ(message(filtered).find("recipe"), std::string::npos) << message(filtered);
    // A wrong recipe is an error, never a fallback.
    auto wrong = filtered;
    wrong.filterText = "build/\n"; // Keeps b.log: a different tree.
    EXPECT_NE(message(wrong).find("is wrong"), std::string::npos) << message(wrong);
    // A kept directory needs its identity (the index's xattr; none here).
    auto unknown = filtered;
    unknown.filterText = "*.log\n";
    EXPECT_NE(message(unknown).find("unavailable"), std::string::npos) << message(unknown);
    // Non-normalized filter text, or an unavailable base.
    auto unnormalized = filtered;
    unnormalized.filterText = "*.log\nbuild/";
    EXPECT_NE(message(unnormalized).find("normalized"), std::string::npos) << message(unnormalized);
    auto noBase = filtered;
    noBase.filterBase = hashString(HashAlgorithm::SHA1, "not in worldtree");
    EXPECT_NE(message(noBase).find("base tree"), std::string::npos) << message(noBase);
    EXPECT_FALSE(store->isValidPathUncached(StorePath::fromGitObject(tree)));
    // A committed object Worldtree lacks is never "reproduced".
    EXPECT_THROW(store->addGitSource("source", GitObjectSource{.oid = tree}), Error);
}

TEST_F(GitSourceImportTest, worldtreeSettingLinksTheGitSourceDirectory)
{
    auto oldWorldtree = gitSourceMaterializerSettings.worldtree.get();
    Finally restore([&]() { gitSourceMaterializerSettings.worldtree = oldWorldtree; });
    gitSourceMaterializerSettings.program = "";
    gitSourceMaterializerSettings.cleanupProgram = "";
    createDirs(root / "wt" / "tecnix" / "objects");
    createDirs(root / "wt2" / "tecnix" / "objects");

    gitSourceMaterializerSettings.worldtree = (root / "wt").string();
    std::filesystem::path link;
    {
        auto store = open();
        link = store->getRealGitSourceDir();
        EXPECT_TRUE(std::filesystem::is_symlink(link));
        EXPECT_EQ(std::filesystem::read_symlink(link), root / "wt" / "tecnix" / "objects");
        EXPECT_TRUE(store->hasGitSourceProvider());
    }
    gitSourceMaterializerSettings.worldtree = (root / "wt2").string(); // Retargeted at startup.
    open();
    EXPECT_EQ(std::filesystem::read_symlink(link), root / "wt2" / "tecnix" / "objects");

    // An empty directory (left by external or materializer mode) is replaced;
    // anything else is refused rather than hidden behind the link.
    std::filesystem::remove(link);
    createDirs(link);
    open();
    EXPECT_TRUE(std::filesystem::is_symlink(link));
    std::filesystem::remove(link);
    createDirs(link / "unmanaged");
    EXPECT_THROW(open(), Error);
    std::filesystem::remove_all(link);
    gitSourceMaterializerSettings.worldtree = "relative/mount";
    EXPECT_THROW(open(), Error);
}

TEST_F(GitSourceImportTest, worldtreeProvidesGitSourcesInsteadOfSubstituters)
{
    auto oldWorldtree = gitSourceMaterializerSettings.worldtree.get();
    Finally restore([&]() { gitSourceMaterializerSettings.worldtree = oldWorldtree; });
    gitSourceMaterializerSettings.program = "";
    gitSourceMaterializerSettings.cleanupProgram = "";
    auto objects = root / "wt" / "tecnix" / "objects";
    createDirs(objects);
    gitSourceMaterializerSettings.worldtree = (root / "wt").string();

    auto store = open();
    auto path = expected(*store);
    auto missing = StorePath::fromGitObject(hashString(HashAlgorithm::SHA1, "not in worldtree"));
    writeFile(objects / path.to_string(), "provided"); // What Worldtree serves for the object ID.

    // Planning: obtainable without a download, never asked of substituters.
    SubstitutablePathInfos infos;
    store->querySubstitutablePathInfos({{path, std::nullopt}, {missing, std::nullopt}}, infos);
    EXPECT_TRUE(infos.contains(path));
    EXPECT_EQ(infos.at(path).downloadSize, 0u);
    EXPECT_EQ(store->querySubstitutablePaths({path}), StorePathSet{path});

    EXPECT_FALSE(store->isValidPathUncached(path));
    EXPECT_TRUE(store->provideGitSource(path));
    EXPECT_TRUE(store->isValidPathUncached(path));
    EXPECT_EQ(store->queryPathInfo(path)->requireGitSourceHash(), source.oid);
    EXPECT_FALSE(store->queryPathInfo(path)->narHash.has_value()); // Recorded, not copied.
    EXPECT_TRUE(store->provideGitSource(path));                    // Idempotent.

    EXPECT_FALSE(store->provideGitSource(missing)); // Worldtree answers ENOENT.
    EXPECT_FALSE(store->isValidPathUncached(missing));
    EXPECT_FALSE(store->provideGitSource(StorePath::dummy)); // Not a Git source path.
}

TEST_F(GitSourceImportTest, withoutAProviderGitSourcesAreNotSubstitutable)
{
    auto store = open(); // Materializer mode: imports work, but no on-demand provider.
    auto path = expected(*store);
    EXPECT_FALSE(store->hasGitSourceProvider());
    SubstitutablePathInfos infos;
    store->querySubstitutablePathInfos({{path, std::nullopt}}, infos);
    EXPECT_TRUE(infos.empty());
    EXPECT_TRUE(store->querySubstitutablePaths({path}).empty());
    EXPECT_FALSE(store->provideGitSource(path));
}

TEST_F(GitSourceImportTest, gitSourcePathsCannotCarryNarMetadata)
{
    auto store = open();
    auto info = ValidPathInfo::makeGitSource(*store, "source", source.oid);
    info.narHash = hashString(HashAlgorithm::SHA256, "legacy NAR");
    info.narSize = 100;
    EXPECT_THROW(store->registerValidPath(info), Error);
    EXPECT_FALSE(store->isValidPathUncached(info.path));
}

TEST_F(GitSourceImportTest, recordsLiveBesideTheStoreAndMaterializeOnlyWhenAbsent)
{
    auto store = open();
    auto path = store->addGitSource("source", source);
    EXPECT_TRUE(path.isGit());
    EXPECT_EQ(store->printStorePath(path), "/nix/git/" + source.oid.to_string(HashFormat::Base16, false));
    EXPECT_EQ(store->toRealPath(path).parent_path(), root / "store-root" / "nix" / "git");
    EXPECT_EQ(store->addGitSource("source", source), path); // Present: no helper call.
    EXPECT_EQ(readFile(source.gitDir / "calls"), "call\n");
    std::filesystem::remove(store->toRealPath(path)); // E.g. a mount lost on reboot.
    EXPECT_EQ(store->addGitSource("source", source), path);
    EXPECT_EQ(readFile(source.gitDir / "calls"), "call\ncall\n");
    EXPECT_TRUE(store->isValidPathUncached(path));
    SQLite db(store->dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = settings.useSQLiteWAL});
    SQLiteStmt query(db, "select count(*) from ValidPaths where path = ?");
    auto row(query.use().apply(store->printStorePath(path)));
    ASSERT_TRUE(row.next());
    EXPECT_EQ(row.getInt(0), 1);
}
#endif

} // namespace nix
