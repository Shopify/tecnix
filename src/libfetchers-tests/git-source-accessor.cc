#include "nix/fetchers/filtering-source-accessor.hh"
#include "nix/fetchers/fetch-to-store.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/store/globals.hh"
#include "nix/store/store-open.hh"
#include "nix/util/forwarding-source-accessor.hh"
#include "nix/util/memory-source-accessor.hh"
#include "nix/util/mounted-source-accessor.hh"
#include "nix/util/file-system.hh"

#include <boost/unordered/unordered_flat_set.hpp>
#include <gtest/gtest.h>

namespace nix {

namespace {

struct IdentityAccessor : MemorySourceAccessor
{
    std::optional<CanonPath> lastLookup;
    size_t lookups = 0;

    GitObjectSource object{
        .gitDir = "/objects/repository.git",
        .oid = Hash::parseNonSRIUnprefixed("1111111111111111111111111111111111111111", HashAlgorithm::SHA1),
    };

    IdentityAccessor()
    {
        // addFile() returns a SourcePath via shared_from_this(), which is not
        // available until make_ref() has finished constructing this accessor.
        MemorySink sink{*this};
        sink.createDirectory(CanonPath::root);
        sink.createDirectory(CanonPath("dir"));
        sink.createRegularFile(CanonPath("dir/file"), [](auto & file) { file("contents"); });
    }

    std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
    {
        lastLookup = path;
        lookups++;
        if (!maybeLstat(path))
            throw FileNotFound("missing test path '%s'", path);
        return object;
    }

    std::pair<CanonPath, std::optional<std::string>> getFingerprint(const CanonPath &) override
    {
        throw Error("unexpected fingerprint lookup during Git source import");
    }

    std::optional<std::filesystem::path> getSourceLocation(const CanonPath & path) override
    {
        return std::filesystem::path("/roots/repo") / std::string(path.rel());
    }

    // Identity forwarding must not fall back to reading/hashing the content.
    void readFile(const CanonPath &, Sink &, fun<void(uint64_t)>) override
    {
        throw Error("unexpected blob read during identity lookup");
    }

    DirEntries readDirectory(const CanonPath &) override
    {
        throw Error("unexpected directory traversal during identity lookup");
    }
};

MakeNotAllowedError denied()
{
    return [](const CanonPath & path) { return RestrictedPathError("test access denied: '%s'", path); };
}

struct PredicateAccessor : FilteringSourceAccessor
{
    using FilteringSourceAccessor::FilteringSourceAccessor;

    bool isAllowed(const CanonPath & path) override
    {
        return path != CanonPath("denied");
    }
};

} // namespace

TEST(GitSourceAccessor, fingerprints_do_not_imply_git_identity)
{
    auto memory = make_ref<MemorySourceAccessor>();
    memory->addFile(CanonPath("file"), "contents");
    memory->fingerprint = "git:1111111111111111111111111111111111111111";
    EXPECT_FALSE(memory->getGitObject(CanonPath("file")));
}

TEST(GitSourceAccessor, forwarding_preserves_identity)
{
    auto source = make_ref<IdentityAccessor>();
    auto forwarded = make_ref<ForwardingSourceAccessor>(source);
    EXPECT_EQ(forwarded->getGitObject(CanonPath("dir/file")), source->object);
    EXPECT_EQ(source->lastLookup, CanonPath("dir/file"));
    EXPECT_EQ(source->lookups, 1);
}

TEST(GitSourceAccessor, mounts_remap_paths_but_reject_composite_subtrees)
{
    auto source = make_ref<IdentityAccessor>();
    auto mounts = makeMountedSourceAccessor({
        {CanonPath::root, makeEmptySourceAccessor()},
        {CanonPath("mount"), source},
    });
    EXPECT_EQ(mounts->getGitObject(CanonPath("mount/dir")), source->object);
    EXPECT_EQ(source->lastLookup, CanonPath("dir"));
    EXPECT_FALSE(mounts->getGitObject(CanonPath::root));

    mounts->mount(CanonPath("mount/dir/other"), makeEmptySourceAccessor());
    EXPECT_FALSE(mounts->getGitObject(CanonPath("mount")));
    EXPECT_FALSE(mounts->getGitObject(CanonPath("mount/dir")));
    EXPECT_EQ(mounts->getGitObject(CanonPath("mount/dir/file")), source->object);
    EXPECT_EQ(source->lookups, 2);
}

TEST(GitSourceAccessor, union_does_not_certify_shadowed_content_or_merged_directories)
{
    auto source = make_ref<IdentityAccessor>();
    auto overlay = make_ref<MemorySourceAccessor>();
    overlay->addFile(CanonPath("dir/file"), "different contents");
    source->addFile(CanonPath("dir/unshadowed"), "clean");
    auto combined = makeUnionSourceAccessor({overlay, source}, nullptr);

    EXPECT_FALSE(combined->getGitObject(CanonPath("dir/file")));
    EXPECT_FALSE(combined->getGitObject(CanonPath("dir")));
    EXPECT_EQ(source->lookups, 0);
    EXPECT_EQ(combined->getGitObject(CanonPath("dir/unshadowed")), source->object);
    EXPECT_EQ(source->lastLookup, CanonPath("dir/unshadowed"));
}

TEST(GitSourceAccessor, union_forwards_an_unmerged_subtree)
{
    auto source = make_ref<IdentityAccessor>();
    auto combined = makeUnionSourceAccessor({makeEmptySourceAccessor(), source}, nullptr);
    EXPECT_EQ(combined->getGitObject(CanonPath("dir")), source->object);
    EXPECT_EQ(source->lastLookup, CanonPath("dir"));
}

TEST(GitSourceAccessor, arbitrary_filters_fail_even_when_the_path_is_allowed)
{
    auto source = make_ref<IdentityAccessor>();
    auto filtered = make_ref<PredicateAccessor>(SourcePath(source), denied());
    EXPECT_THROW(filtered->getGitObject(CanonPath("denied")), RestrictedPathError);
    EXPECT_THROW(filtered->getGitObject(CanonPath("dir")), Error);
    EXPECT_THROW(filtered->getGitObject(CanonPath("dir/file")), Error);
    EXPECT_EQ(source->lookups, 0);
}

TEST(GitSourceAccessor, allowlists_require_a_complete_subtree_grant)
{
    auto source = make_ref<IdentityAccessor>();
    auto filtered = AllowListSourceAccessor::create(source, {}, {CanonPath("dir"), CanonPath("dir/file")}, denied());
    EXPECT_THROW(filtered->getGitObject(CanonPath("denied")), RestrictedPathError);
    EXPECT_THROW(filtered->getGitObject(CanonPath("dir")), Error);
    EXPECT_EQ(source->lookups, 0);
    EXPECT_EQ(filtered->getGitObject(CanonPath("dir/file")), source->object);

    filtered->allowPrefix(CanonPath("dir"));
    EXPECT_EQ(filtered->getGitObject(CanonPath("dir")), source->object);
    EXPECT_EQ(source->lookups, 2);
}

class GitSourceImportTest : public ::testing::Test
{
protected:
    std::set<ExperimentalFeature> previousFeatures;
    fetchers::Settings settings;
    ref<Store> store = openStore("dummy://");

public:
    static void SetUpTestSuite()
    {
        initLibStore(false);
    }

    void SetUp() override
    {
        previousFeatures = experimentalFeatureSettings.experimentalFeatures.get();
        auto enabled = previousFeatures;
        enabled.insert(Xp::GitSourceImports); // Implies git-hashing.
        experimentalFeatureSettings.experimentalFeatures = enabled;
        settings.gitSourceImports = true;
        settings.gitSourceRoots = Strings{"/roots/repo"};
    }

    void TearDown() override
    {
        experimentalFeatureSettings.experimentalFeatures = previousFeatures;
    }
};

TEST_F(GitSourceImportTest, dryRun_uses_only_the_object_id_and_name)
{
    auto source = make_ref<IdentityAccessor>();
    auto expected = StorePath::fromGitObject(source->object.oid);
    for (int i = 0; i < 2; ++i)
        EXPECT_EQ(fetchToStore(settings, *store, {source, CanonPath("dir")}, FetchMode::DryRun, "input"), expected);
    // No source-to-NAR cache or fingerprint path; identity is consulted on
    // every call so dirty checks and dependency recording cannot be skipped.
    EXPECT_EQ(source->lookups, 2);
    // The name is not part of a Git source path (`/nix/git/<oid>`).
    EXPECT_EQ(fetchToStore(settings, *store, {source, CanonPath("dir")}, FetchMode::DryRun, "other"), expected);
}

TEST_F(GitSourceImportTest, copy_requires_the_dedicated_store_operation)
{
    auto source = make_ref<IdentityAccessor>();
    try {
        fetchToStore(settings, *store, {source, CanonPath("dir")}, FetchMode::Copy);
        FAIL() << "dummy store accepted a Git source";
    } catch (Unsupported & e) {
        EXPECT_NE(e.msg().find("addGitSource"), std::string::npos);
    }
}

TEST_F(GitSourceImportTest, filters_flat_ingestion_and_hash_requests_are_ordinary_imports)
{
    // Inside the roots, with a Git identity available.
    struct Located : MemorySourceAccessor
    {
        size_t lookups = 0;

        std::optional<std::filesystem::path> getSourceLocation(const CanonPath & path) override
        {
            return std::filesystem::path("/roots/repo") / std::string(path.rel());
        }

        std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
        {
            lookups++;
            return GitObjectSource{
                .oid = Hash::parseNonSRIUnprefixed("1111111111111111111111111111111111111111", HashAlgorithm::SHA1)};
        }
    };

    auto source = make_ref<Located>();
    source->addFile(CanonPath("dir/file"), "contents");
    SourcePath path{source, CanonPath("dir")};
    ASSERT_TRUE(isGitSourcePath(settings, path));
    bool filtered = false;
    PathFilter filter = [&](const std::string &) {
        filtered = true;
        return true;
    };
    auto withFilter = fetchToStore(
        settings, *store, path, FetchMode::DryRun, "source", ContentAddressMethod::Raw::NixArchive, &filter);
    EXPECT_FALSE(withFilter.isGit());
    EXPECT_TRUE(filtered); // The filter ran.
    SourcePath file{source, CanonPath("dir/file")};
    EXPECT_FALSE(
        fetchToStore(settings, *store, file, FetchMode::DryRun, "file", ContentAddressMethod::Raw::Flat).isGit());
    auto [narPath, narHash] = fetchToStore2(settings, *store, path, FetchMode::DryRun);
    EXPECT_FALSE(narPath.isGit());
    EXPECT_EQ(narHash.algo, HashAlgorithm::SHA256); // A real NAR hash, never an object ID.
    EXPECT_EQ(source->lookups, 0u);                 // Git identity was never consulted.
    // A plain import is still the Git object.
    EXPECT_TRUE(fetchToStore(settings, *store, path, FetchMode::DryRun).isGit());
    EXPECT_EQ(source->lookups, 1u);
}

TEST_F(GitSourceImportTest, executables_and_symlinks_on_their_own_are_ordinary_imports)
{
    // A blob ID has no mode: on its own, an executable would lose its
    // executable bit and a symlink would become a file holding its target.
    struct Located : MemorySourceAccessor
    {
        size_t lookups = 0;

        std::optional<std::filesystem::path> getSourceLocation(const CanonPath & path) override
        {
            return std::filesystem::path("/roots/repo") / std::string(path.rel());
        }

        std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
        {
            lookups++;
            return GitObjectSource{
                .oid = Hash::parseNonSRIUnprefixed("1111111111111111111111111111111111111111", HashAlgorithm::SHA1)};
        }
    };

    auto source = make_ref<Located>();
    source->addFile(CanonPath("dir/file"), "contents");
    {
        MemorySink sink{*source};
        sink.createRegularFile(CanonPath("dir/run"), [](auto & file) {
            file.isExecutable();
            file("#!/bin/sh\n");
        });
        sink.createSymlink(CanonPath("dir/link"), "file");
    }
    auto import = [&](std::string_view rel) {
        return fetchToStore(settings, *store, {source, CanonPath(rel)}, FetchMode::DryRun, "input");
    };
    EXPECT_FALSE(import("dir/run").isGit());
    EXPECT_FALSE(import("dir/link").isGit());
    EXPECT_EQ(source->lookups, 0u); // Git identity was never consulted.
    // A plain file is its blob, and a tree keeps the modes of its entries.
    EXPECT_TRUE(import("dir/file").isGit());
    EXPECT_TRUE(import("dir").isGit());
    EXPECT_EQ(source->lookups, 2u);
}

TEST_F(GitSourceImportTest, paths_outside_roots_use_ordinary_imports)
{
    auto memory = make_ref<MemorySourceAccessor>();
    memory->addFile(CanonPath("file"), "contents");
    SourcePath path{memory, CanonPath("file")};
    EXPECT_FALSE(isGitSourcePath(settings, path));
    auto ordinary = fetchToStore(settings, *store, path, FetchMode::DryRun);
    EXPECT_FALSE(ordinary.isGit());
    EXPECT_NO_THROW(fetchToStore2(settings, *store, path, FetchMode::DryRun));
    PathFilter all = [](const std::string &) { return true; };
    EXPECT_NO_THROW(
        fetchToStore(settings, *store, path, FetchMode::DryRun, "file", ContentAddressMethod::Raw::NixArchive, &all));
}

TEST_F(GitSourceImportTest, paths_inside_roots_never_fall_back)
{
    struct Located : MemorySourceAccessor
    {
        std::optional<std::filesystem::path> getSourceLocation(const CanonPath & path) override
        {
            return std::filesystem::path("/roots/repo/sub/..") / std::string(path.rel());
        }
    };

    auto located = make_ref<Located>();
    located->addFile(CanonPath("file"), "contents");
    SourcePath path{located, CanonPath("file")};
    EXPECT_TRUE(isGitSourcePath(settings, path));                                 // Normalized before matching.
    EXPECT_THROW(fetchToStore(settings, *store, path, FetchMode::DryRun), Error); // No Git identity.
    // A NAR-hash request is an ordinary import, inside the roots too.
    EXPECT_FALSE(fetchToStore2(settings, *store, path, FetchMode::DryRun).first.isGit());
    // Fetcher results never use Git addressing, even inside a root.
    EXPECT_FALSE(fetchToStore(
                     settings,
                     *store,
                     path,
                     FetchMode::DryRun,
                     "file",
                     ContentAddressMethod::Raw::NixArchive,
                     nullptr,
                     NoRepair,
                     false)
                     .isGit());
    settings.gitSourceRoots = Strings{"/roots/repository"}; // A sibling prefix is not a parent.
    EXPECT_FALSE(isGitSourcePath(settings, path));
    settings.gitSourceImports = false;
    settings.gitSourceRoots = Strings{"/roots/repo"};
    EXPECT_FALSE(isGitSourcePath(settings, path));
}

TEST_F(GitSourceImportTest, roots_and_leaves_match_through_symlinks)
{
    struct Located : MemorySourceAccessor
    {
        std::filesystem::path base;

        std::optional<std::filesystem::path> getSourceLocation(const CanonPath & path) override
        {
            return base / std::string(path.rel());
        }
    };

    auto tmp = std::filesystem::path(createTempDir());
    std::filesystem::create_directories(tmp / "real" / "dir");
    std::filesystem::create_directories(tmp / "outside");
    std::filesystem::create_directory_symlink(tmp / "real", tmp / "alias");
    std::filesystem::create_directory_symlink(tmp / "real" / "dir", tmp / "outside" / "leaf");

    auto located = make_ref<Located>();
    located->addFile(CanonPath("file"), "contents");
    SourcePath path{located, CanonPath("file")};

    settings.gitSourceRoots = Strings{(tmp / "alias").string()}; // Root spelled through a symlink.
    located->base = tmp / "real" / "dir";
    EXPECT_TRUE(isGitSourcePath(settings, path));
    located->base = tmp / "outside" / "leaf"; // An ancestor is a symlink into the root.
    EXPECT_TRUE(isGitSourcePath(settings, path));
    located->base = tmp / "outside";
    EXPECT_FALSE(isGitSourcePath(settings, path));
    std::filesystem::remove_all(tmp);
}

} // namespace nix
