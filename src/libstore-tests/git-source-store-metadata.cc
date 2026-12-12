#include <gtest/gtest.h>

#include "nix/store/local-store.hh"
#include "nix/store/nar-info-disk-cache.hh"
#include "nix/store/nar-info.hh"
#include "nix/store/globals.hh"
#include "nix/store/sqlite.hh"
#include "nix/util/file-system.hh"

namespace nix {

/* These tests require a fully rebuilt libstore: ValidPathInfo's layout changed.
   They use an isolated temporary store, never the machine's default store. */
class GitSourceStoreMetadataTest : public ::testing::Test
{
protected:
    std::filesystem::path root = createTempDir();
    AutoDelete cleanup{root};
    std::set<ExperimentalFeature> previousFeatures;
    ref<LocalStoreConfig> config = make_ref<LocalStoreConfig>(root, StringMap{});

    void SetUp() override
    {
        previousFeatures = experimentalFeatureSettings.experimentalFeatures.get();
        auto enabled = previousFeatures;
        enabled.insert(Xp::GitSourceImports); // Implies git-hashing.
        experimentalFeatureSettings.experimentalFeatures = enabled;
    }

    void TearDown() override
    {
        experimentalFeatureSettings.experimentalFeatures = previousFeatures;
    }

    ValidPathInfo gitInfo(const StoreDirConfig & store)
    {
        return ValidPathInfo::makeGitSource(store, "source", hashString(HashAlgorithm::SHA1, "object identity"));
    }
};

TEST_F(GitSourceStoreMetadataTest, registerAndReopenLegacyAndTaggedRows)
{
    auto oid = hashString(HashAlgorithm::SHA1, "object identity");
    auto narHash = hashString(HashAlgorithm::SHA256, "NAR");
    {
        LocalStore store(config);
        auto git = gitInfo(store);
        ValidPathInfo ordinary{store.makeStorePath("source", narHash, "ordinary"), {store, narHash}};
        ordinary.narSize = 100;
        store.registerValidPath(ordinary);
        store.registerValidPath(git);
        store.registerValidPath(git); // Exercise UpdatePathInfo as well.

        SQLite db(store.dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = settings.useSQLiteWAL});
        SQLiteStmt query(db, "select hash, narSize, ca from ValidPaths where path = ?");
        {
            auto row(query.use().apply(store.printStorePath(git.path)));
            ASSERT_TRUE(row.next());
            EXPECT_EQ(row.getStr(0), "git:" + oid.to_string(HashFormat::Base16, true));
            EXPECT_TRUE(row.isNull(1));
            EXPECT_EQ(row.getStr(2), renderContentAddress(git.ca));
        }
        {
            auto row(query.use().apply(store.printStorePath(ordinary.path)));
            ASSERT_TRUE(row.next());
            EXPECT_EQ(row.getStr(0), narHash.to_string(HashFormat::Base16, true));
            EXPECT_EQ(row.getInt(1), 100);
        }
    }
    {
        LocalStore store(config);
        auto git = store.queryPathInfo(gitInfo(store).path);
        EXPECT_FALSE(git->narHash.has_value());
        EXPECT_EQ(git->requireGitSourceHash(), oid);
        EXPECT_EQ(git->narSize, 0u);
        auto ordinary = store.queryPathInfo(store.makeStorePath("source", narHash, "ordinary"));
        EXPECT_EQ(ordinary->requireNarHash(), narHash);
        EXPECT_EQ(ordinary->narSize, 100u);
    }
}

TEST_F(GitSourceStoreMetadataTest, rejectsCorruptRowsOnReopen)
{
    for (auto assignment : {
             "narSize = 0",
             "ca = NULL",
             "hash = 'git:sha1:0000000000000000000000000000000000000000'",
             "path = '/nix/store/g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-source'",
         }) {
        SCOPED_TRACE(assignment);
        std::optional<StorePath> corrupted;
        {
            LocalStore store(config);
            auto info = gitInfo(store);
            store.registerValidPath(info);
            SQLite db(store.dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = settings.useSQLiteWAL});
            db.exec("update ValidPaths set " + std::string(assignment));
            SQLiteStmt query(db, "select path from ValidPaths");
            auto row(query.use());
            ASSERT_TRUE(row.next());
            corrupted = store.parseStorePath(row.getStr(0));
        }
        {
            LocalStore store(config);
            EXPECT_THROW(store.queryPathInfo(*corrupted), Error);
            // Clear only this isolated fixture, then test a fresh corrupted row.
            SQLite db(store.dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = settings.useSQLiteWAL});
            db.exec("delete from ValidPaths");
        }
    }
}

TEST_F(GitSourceStoreMetadataTest, doesNotDiscardKnownNarMetadata)
{
    LocalStore store(config);
    auto git = gitInfo(store);
    auto ordinary = git;
    ordinary.narHash = hashString(HashAlgorithm::SHA256, "real NAR");
    ordinary.narSize = 100;
    // A Git source path can never be NAR-backed, so no NAR metadata to lose.
    EXPECT_THROW(store.registerValidPath(ordinary), Error);
    store.registerValidPath(git);
    EXPECT_FALSE(store.queryPathInfo(git.path)->narHash);
}

TEST_F(GitSourceStoreMetadataTest, gitOnlyEntriesAreNotCachedInTheNarInfoDiskCache)
{
    std::string storeDir = "/nix/store";
    StoreDirConfig store{storeDir};
    auto git = std::make_shared<ValidPathInfo>(gitInfo(store));
    auto narHash = hashString(HashAlgorithm::SHA256, "real NAR");
    auto ordinary = std::make_shared<NarInfo>(store, store.makeStorePath("source", narHash, "ordinary"), narHash);
    ordinary->url = "nar/fixture.nar";
    ordinary->compression = "none";
    ordinary->narSize = 100;
    auto cache =
        NarInfoDiskCache::getTest(settings.getNarInfoDiskCacheSettings(), {.useWAL = false}, root / "cache.sqlite");
    std::string uri = "https://cache.invalid";
    cache->createCache(uri, storeDir, {});
    cache->upsertNarInfo(uri, std::string(git->path.hashPart()), git);
    EXPECT_EQ(cache->lookupNarInfo(uri, std::string(git->path.hashPart())).first, NarInfoDiskCache::oUnknown);
    // Normal records are still cached.
    auto hashPart = std::string(ordinary->path.hashPart());
    cache->upsertNarInfo(uri, hashPart, ordinary);
    EXPECT_EQ(cache->lookupNarInfo(uri, hashPart).second->requireNarHash(), narHash);
}

} // namespace nix
