#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "nix/expr/tests/libexpr.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/eval-settings.hh"
#include "nix/expr/eval-cache.hh"
#include "nix/expr/tecnix/source-accessors.hh"
#include "nix/expr/tecnix/source-filter.hh"
#include "nix/fetchers/git-utils.hh"
#include "nix/store/globals.hh"
#include "nix/util/file-system.hh"
#include "nix/util/finally.hh"
#include "nix/util/environment-variables.hh"

#include <git2/global.h>
#include <git2/repository.h>
#include <git2/signature.h>
#include <git2/commit.h>
#include <git2/blob.h>
#include <git2/tree.h>
#include <git2/index.h>
#include <nlohmann/json.hpp>
#include <fstream>
#include <sys/xattr.h>
#include <thread>
#include <mutex>
#include <map>

namespace nix {

// ============================================================================
// Test Fixture for Tectonix Tests
// ============================================================================

class TectonixTest : public ::testing::Test
{
protected:
    std::unique_ptr<AutoDelete> delTmpDir;
    std::filesystem::path repoPath;
    std::string commitSha;

    // Manifest content for test repo
    static constexpr std::string_view TEST_MANIFEST = R"({
        "//areas/tools/dev": { "id": "W-000001" },
        "//areas/tools/tec": { "id": "W-000002" },
        "//areas/platform/core": { "id": "W-000003" }
    })";

public:
    static void SetUpTestSuite()
    {
        initLibStore(false);
        initGC();
    }

    void SetUp() override
    {
        // Create temp directory for git repo
        repoPath = createTempDir();
        delTmpDir = std::make_unique<AutoDelete>(repoPath, true);

        // The fetcher cache must be writable and must not dirty the repository.
        cacheDir = createTempDir();
        delCacheDir = std::make_unique<AutoDelete>(cacheDir, true);
        setEnv("XDG_CACHE_HOME", cacheDir.string().c_str());

        // Initialize git repo and create test structure
        git_libgit2_init();
        createTestRepository();
    }

    void TearDown() override
    {
        delTmpDir.reset();
        delCacheDir.reset();
    }

    std::filesystem::path cacheDir;
    std::unique_ptr<AutoDelete> delCacheDir;

    void createTestRepository()
    {
        git_repository * repo = nullptr;
        ASSERT_EQ(git_repository_init(&repo, repoPath.string().c_str(), 0), 0);

        // Create directory structure with files
        createDir(".meta");
        writeFile(".meta/manifest.json", std::string(TEST_MANIFEST));

        createDir("areas");
        createDir("areas/tools");
        createDir("areas/tools/dev");
        createDir("areas/tools/tec");
        createDir("areas/platform");
        createDir("areas/platform/core");

        writeFile("areas/tools/dev/zone.nix", "{ }");
        writeFile("areas/tools/dev/README.md", "Dev zone");
        writeFile("areas/tools/tec/zone.nix", "{ }");
        writeFile("areas/platform/core/zone.nix", "{ }");
        writeFile("README.md", "Test World");

        // Create git tree from files
        git_index * index = nullptr;
        ASSERT_EQ(git_repository_index(&index, repo), 0);

        // Add all files to index
        ASSERT_EQ(git_index_add_bypath(index, ".meta/manifest.json"), 0);
        ASSERT_EQ(git_index_add_bypath(index, "areas/tools/dev/zone.nix"), 0);
        ASSERT_EQ(git_index_add_bypath(index, "areas/tools/dev/README.md"), 0);
        ASSERT_EQ(git_index_add_bypath(index, "areas/tools/tec/zone.nix"), 0);
        ASSERT_EQ(git_index_add_bypath(index, "areas/platform/core/zone.nix"), 0);
        ASSERT_EQ(git_index_add_bypath(index, "README.md"), 0);
        ASSERT_EQ(git_index_write(index), 0);

        git_oid treeOid;
        ASSERT_EQ(git_index_write_tree(&treeOid, index), 0);

        git_tree * tree = nullptr;
        ASSERT_EQ(git_tree_lookup(&tree, repo, &treeOid), 0);

        // Create commit
        git_signature * sig = nullptr;
        ASSERT_EQ(git_signature_now(&sig, "test", "test@example.com"), 0);

        git_oid commitOid;
        ASSERT_EQ(git_commit_create_v(&commitOid, repo, "HEAD", sig, sig, nullptr, "Initial commit", tree, 0), 0);

        // Store commit SHA
        char sha[GIT_OID_SHA1_HEXSIZE + 1];
        git_oid_tostr(sha, sizeof(sha), &commitOid);
        commitSha = sha;

        git_signature_free(sig);
        git_tree_free(tree);
        git_index_free(index);
        git_repository_free(repo);
    }

    void createDir(const std::string & path)
    {
        std::filesystem::create_directories(repoPath / path);
    }

    void writeFile(const std::string & path, const std::string & content)
    {
        auto fullPath = repoPath / path;
        std::ofstream f(fullPath);
        f << content;
    }

    // Create EvalState with tectonix settings configured
    struct TectonixEvalContext
    {
        bool readOnlyMode = true;
        fetchers::Settings fetchSettings{};
        EvalSettings evalSettings{readOnlyMode};
        ref<Store> store;
        std::unique_ptr<EvalState> state;

        TectonixEvalContext(
            const std::filesystem::path & repoPath,
            const std::string & commitSha,
            bool withCheckout = false,
            const std::filesystem::path & worldtreeMount = {},
            bool gitSources = false)
            : store(openStore("dummy://"))
        {
            fetchSettings.gitSourceImports = gitSources;
            if (gitSources) {
                // The resolver contract's reference implementation: plain Git.
                auto resolver = repoPath / ".git" / "tecnix-test-resolver";
                std::ofstream(resolver) << "#!/bin/sh\nexec git -C '" << repoPath.string()
                                        << "' rev-parse --verify --quiet \"$1:$2\"\n";
                std::filesystem::permissions(resolver, std::filesystem::perms::owner_all);
                fetchSettings.gitSourceObjectResolver = resolver.string();
                fetchSettings.gitSourceRoots = Strings{repoPath.string()};
            }
            evalSettings.nixPath = {};
            evalSettings.tectonixGitDir = (repoPath / ".git").string();
            evalSettings.tectonixGitSha = commitSha;
            if (withCheckout) {
                evalSettings.tectonixCheckoutPath = repoPath.string();
            }
            if (!worldtreeMount.empty()) {
                // Deliberately nonexistent: historical mode must never connect to it.
                evalSettings.tectonixWorldtreeSocket = (repoPath / "unused-worldtree.sock").string();
                evalSettings.tectonixWorldtreeMount = worldtreeMount.string();
            }

            state = std::make_unique<EvalState>(LookupPath{}, store, fetchSettings, evalSettings, nullptr);
        }

        Value eval(const std::string & input, std::optional<SourcePath> base = std::nullopt)
        {
            Value v;
            Expr * e = state->parseExprFromString(input, base.value_or(state->rootPath(CanonPath::root)));
            state->eval(e, v);
            state->forceValue(v, noPos);
            return v;
        }
    };

    std::unique_ptr<TectonixEvalContext> createTectonixContext(bool withCheckout = false)
    {
        return std::make_unique<TectonixEvalContext>(repoPath, commitSha, withCheckout);
    }

    std::unique_ptr<TectonixEvalContext> createHistoricalWorldtreeContext(std::string_view manifest)
    {
        auto mount = repoPath / "worldtree";
        auto manifestDir = mount / "tecnix" / commitSha / "W-000000";
        std::filesystem::create_directories(manifestDir);
        std::ofstream(manifestDir / "manifest.json") << manifest;
        return std::make_unique<TectonixEvalContext>(repoPath, commitSha, false, mount);
    }
};

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalManifest
// ============================================================================

TEST_F(TectonixTest, gitObjectSource_matches_the_pinned_tree)
{
    auto ctx = createTectonixContext();
    auto accessor = getTecnixRepoAccessor(*ctx->state);
    auto repo = getWorldRepo(*ctx->state);
    auto tree = repo->getCommitTree(Hash::parseNonSRIUnprefixed(commitSha, HashAlgorithm::SHA1));
    for (auto path : {CanonPath::root, CanonPath("areas/tools/dev"), CanonPath("areas/tools/dev/zone.nix")}) {
        auto source = accessor->getGitObject(path);
        ASSERT_TRUE(source);
        auto expected = repo->getPathInfo(tree, std::string(path.rel()));
        ASSERT_TRUE(expected);
        EXPECT_EQ(source->oid, expected->oid);
    }
}

TEST_F(TectonixTest, gitObjectSource_is_absent_for_dirty_paths_without_a_snapshot_writer)
{
    writeFile("areas/tools/dev/zone.nix", "{ changed = true; }");
    writeFile("areas/tools/dev/new.txt", "untracked");
    std::filesystem::remove(repoPath / "areas/tools/dev/README.md");
    auto ctx = createTectonixContext(true); // Not Git-source mode: no snapshot writer.
    auto accessor = getTecnixRepoAccessor(*ctx->state);

    // Dirty bytes have no Git identity here; callers import them ordinarily.
    for (auto path : {
             CanonPath("areas/tools/dev/zone.nix"),
             CanonPath("areas/tools/dev/new.txt"),
             CanonPath("areas/tools/dev/README.md"),
             CanonPath("areas/tools/dev"),
             CanonPath("areas/tools"),
             CanonPath::root,
             CanonPath("areas/tools/dev/zone.nix/child"),
         })
        EXPECT_FALSE(accessor->getGitObject(path)) << path;
    EXPECT_TRUE(accessor->getGitObject(CanonPath("areas/tools/tec/zone.nix")));
    EXPECT_TRUE(accessor->getGitObject(CanonPath("areas/tools/tec")));
    EXPECT_EQ(accessor->readFile(CanonPath("areas/tools/dev/zone.nix")), "{ changed = true; }");
}

class TectonixGitSourceTest : public TectonixTest
{
    std::set<ExperimentalFeature> previousFeatures;

public:
    void SetUp() override
    {
        TectonixTest::SetUp();
        previousFeatures = experimentalFeatureSettings.experimentalFeatures.get();
        auto enabled = previousFeatures;
        enabled.insert(Xp::GitSourceImports); // Implies git-hashing.
        experimentalFeatureSettings.experimentalFeatures = enabled;
    }

    void TearDown() override
    {
        experimentalFeatureSettings.experimentalFeatures = previousFeatures;
        TectonixTest::TearDown();
    }

    std::unique_ptr<TectonixEvalContext> gitContext()
    {
        return std::make_unique<TectonixEvalContext>(repoPath, commitSha, true, std::filesystem::path{}, true);
    }

    std::filesystem::path fakeResolver(const std::string & body)
    {
        auto path = repoPath / ".git" / "fake-resolver";
        std::ofstream(path) << "#!/bin/sh\n" << body << "\n";
        std::filesystem::permissions(path, std::filesystem::perms::owner_all);
        return path;
    }
};

TEST_F(TectonixGitSourceTest, resolver_is_required_and_matches_the_pinned_tree)
{
    {
        auto ctx = gitContext();
        ctx->fetchSettings.gitSourceObjectResolver = "";
        EXPECT_THROW(getTecnixRepoAccessor(*ctx->state), Error);
    }
    {
        auto ctx = gitContext();
        ctx->fetchSettings.gitSourceObjectResolver = "relative-resolver";
        EXPECT_THROW(getTecnixRepoAccessor(*ctx->state), Error);
    }
    auto ctx = gitContext();
    auto accessor = getTecnixRepoAccessor(*ctx->state);
    auto repo = getWorldRepo(*ctx->state);
    auto tree = repo->getCommitTree(Hash::parseNonSRIUnprefixed(commitSha, HashAlgorithm::SHA1));
    for (auto path : {CanonPath::root, CanonPath("areas/tools/dev"), CanonPath("areas/tools/dev/zone.nix")}) {
        auto source = accessor->getGitObject(path);
        ASSERT_TRUE(source);
        EXPECT_TRUE(source->gitDir.empty());
        EXPECT_EQ(source->oid, repo->getPathInfo(tree, std::string(path.rel()))->oid);
    }
    EXPECT_THROW(accessor->getGitObject(CanonPath("areas/tools/missing")), Error);
}

TEST_F(TectonixGitSourceTest, worldtree_projection_uses_the_resolver_without_a_git_dir)
{
    auto mount = repoPath / "worldtree";
    auto manifestDir = mount / "tecnix" / commitSha / "W-000000";
    std::filesystem::create_directories(manifestDir);
    std::ofstream(manifestDir / "manifest.json") << TEST_MANIFEST;
    auto log = repoPath / ".git" / "resolver.log";
    auto oid = std::string(40, 'a');
    auto resolver = fakeResolver("printf '%s:%s\\n' \"$1\" \"$2\" >> '" + log.string() + "'\necho " + oid);
    auto ctx = std::make_unique<TectonixEvalContext>(repoPath, commitSha, false, mount, true);
    ctx->evalSettings.tectonixGitDir = (repoPath / "no-such-git-dir").string();
    ctx->fetchSettings.gitSourceObjectResolver = resolver.string();
    auto accessor = getTecnixRepoAccessor(*ctx->state);
    auto expected = Hash::parseNonSRIUnprefixed(oid, HashAlgorithm::SHA1);
    EXPECT_EQ(accessor->getGitObject(CanonPath("areas/tools/dev"))->oid, expected);
    EXPECT_EQ(accessor->getGitObject(CanonPath("areas/tools/dev"))->oid, expected); // Cached per path.
    EXPECT_EQ(accessor->getGitObject(CanonPath::root)->oid, expected);
    EXPECT_EQ(readFile(log), commitSha + ":areas/tools/dev\n" + commitSha + ":\n");
    EXPECT_FALSE(std::filesystem::exists(repoPath / "no-such-git-dir"));
}

TEST_F(TectonixGitSourceTest, worldtree_view_xattrs_supply_identities_without_the_resolver)
{
    auto mount = repoPath / "worldtree";
    auto revision = mount / "tecnix" / commitSha;
    std::filesystem::create_directories(revision / "W-000000");
    std::ofstream(revision / "W-000000" / "manifest.json") << TEST_MANIFEST;
    auto zone = revision / "W-000001"; // //areas/tools/dev
    std::filesystem::create_directories(zone / "sub");
    std::ofstream(zone / "zone.nix") << "{ }";
    std::filesystem::create_symlink("zone.nix", zone / "link");
    auto treeOid = std::string(40, 'b'), subOid = std::string(40, 'c'), blobOid = std::string(40, 'd');
    auto set = [](const std::filesystem::path & p, const char * name, const std::string & value) {
#ifdef __APPLE__
        return ::setxattr(p.c_str(), name, value.data(), value.size(), 0, 0) == 0;
#else
        return ::setxattr(p.c_str(), name, value.data(), value.size(), 0) == 0;
#endif
    };
    if (!set(zone, "user.worldtree.tree-oid", treeOid))
        GTEST_SKIP() << "file system does not support user xattrs";
    ASSERT_TRUE(set(zone / "sub", "user.worldtree.tree-oid", subOid));
    ASSERT_TRUE(set(zone / "zone.nix", "user.worldtree.blob-oid", blobOid));

    auto log = repoPath / ".git" / "resolver.log";
    auto resolved = std::string(40, 'a');
    auto resolver = fakeResolver("printf '%s\\n' \"$2\" >> '" + log.string() + "'\necho " + resolved);
    auto ctx = std::make_unique<TectonixEvalContext>(repoPath, commitSha, false, mount, true);
    ctx->evalSettings.tectonixGitDir = (repoPath / "no-such-git-dir").string();
    ctx->fetchSettings.gitSourceObjectResolver = resolver.string();
    auto accessor = getTecnixRepoAccessor(*ctx->state);
    auto sha1 = [](const std::string & s) { return Hash::parseNonSRIUnprefixed(s, HashAlgorithm::SHA1); };
    EXPECT_EQ(accessor->getGitObject(CanonPath("areas/tools/dev"))->oid, sha1(treeOid));
    EXPECT_EQ(accessor->getGitObject(CanonPath("areas/tools/dev/sub"))->oid, sha1(subOid));
    EXPECT_EQ(accessor->getGitObject(CanonPath("areas/tools/dev/zone.nix"))->oid, sha1(blobOid));
    EXPECT_FALSE(std::filesystem::exists(log)); // No process for any of them.
    // Where the view has no xattr, the resolver still answers.
    EXPECT_EQ(accessor->getGitObject(CanonPath("areas/tools/dev/link"))->oid, sha1(resolved)); // Symlink.
    EXPECT_EQ(accessor->getGitObject(CanonPath("areas/tools"))->oid, sha1(resolved));          // Synthesized.
    EXPECT_EQ(readFile(log), "areas/tools/dev/link\nareas/tools\n");
}

TEST_F(TectonixGitSourceTest, invalid_or_failed_resolver_output_is_rejected)
{
    for (auto body : {
             std::string("echo not-an-object-id"),
             "echo " + std::string(40, 'A'),
             "echo " + std::string(39, 'a'),
             "printf '%s\\n%s\\n' " + std::string(40, 'a') + " " + std::string(40, 'b'),
             std::string("exit 3"),
         }) {
        SCOPED_TRACE(body);
        auto ctx = gitContext();
        ctx->fetchSettings.gitSourceObjectResolver = fakeResolver(body).string();
        EXPECT_THROW(getTecnixRepoAccessor(*ctx->state)->getGitObject(CanonPath("areas/tools/dev")), Error);
    }
}

TEST_F(TectonixGitSourceTest, literals_and_builtins_path_use_git_addresses)
{
    auto ctx = gitContext();
    auto base = ctx->state->rootPath((repoPath / "areas/tools/dev").string());
    auto source = getTecnixRepoAccessor(*ctx->state)->getGitObject(CanonPath("areas/tools/dev/zone.nix"));
    ASSERT_TRUE(source);
    auto expected = ctx->store->printStorePath(StorePath::fromGitObject(source->oid));
    EXPECT_EQ(ctx->eval("\"${./zone.nix}\"", base).string_view(), expected);
    EXPECT_EQ(ctx->eval("builtins.path { path = ./zone.nix; }", base).string_view(), expected);
    EXPECT_EQ(ctx->eval("builtins.readFile ./zone.nix", base).string_view(), "{ }");
    auto dirSource = getTecnixRepoAccessor(*ctx->state)->getGitObject(CanonPath("areas/tools/dev"));
    ASSERT_TRUE(dirSource);
    auto dirExpected = ctx->store->printStorePath(StorePath::fromGitObject(dirSource->oid));
    EXPECT_EQ(ctx->eval("\"${./.}\"", base).string_view(), dirExpected);
}

/* libgit2 helpers for the expected IDs of snapshot objects. */
static Hash toNixHash(const git_oid & oid)
{
    char hex[41];
    git_oid_tostr(hex, sizeof(hex), &oid);
    return Hash::parseNonSRIUnprefixed(hex, HashAlgorithm::SHA1);
}

/* Git's blob framing: SHA-1 of "blob <size>\0<bytes>". */
static git_oid blobOid(std::string_view bytes)
{
    auto object = fmt("blob %d", bytes.size()) + std::string(1, '\0') + std::string(bytes);
    auto hex = hashString(HashAlgorithm::SHA1, object).gitRev();
    git_oid oid;
    EXPECT_EQ(git_oid_fromstr(&oid, hex.c_str()), 0);
    return oid;
}

/* `tree` at `rel` (a directory of the committed tree) with entries replaced or added. */
static git_oid treeWith(
    git_repository * repo,
    const std::string & commitSha,
    const std::string & rel,
    const std::vector<std::tuple<std::string, git_oid, git_filemode_t>> & entries)
{
    // Entries may name objects not (yet) in the repository.
    git_libgit2_opts(GIT_OPT_ENABLE_STRICT_OBJECT_CREATION, 0);
    git_oid commitOid;
    EXPECT_EQ(git_oid_fromstr(&commitOid, commitSha.c_str()), 0);
    git_commit * commit = nullptr;
    EXPECT_EQ(git_commit_lookup(&commit, repo, &commitOid), 0);
    git_tree * root = nullptr;
    EXPECT_EQ(git_commit_tree(&root, commit), 0);
    git_tree_entry * entry = nullptr;
    EXPECT_EQ(git_tree_entry_bypath(&entry, root, rel.c_str()), 0);
    git_tree * tree = nullptr;
    EXPECT_EQ(git_tree_lookup(&tree, repo, git_tree_entry_id(entry)), 0);
    git_treebuilder * builder = nullptr;
    EXPECT_EQ(git_treebuilder_new(&builder, repo, tree), 0);
    for (auto & [name, oid, mode] : entries)
        EXPECT_EQ(git_treebuilder_insert(nullptr, builder, name.c_str(), &oid, mode), 0);
    git_oid out;
    EXPECT_EQ(git_treebuilder_write(&out, builder), 0);
    git_treebuilder_free(builder);
    git_tree_free(tree);
    git_tree_entry_free(entry);
    git_tree_free(root);
    git_commit_free(commit);
    return out;
}

TEST_F(TectonixGitSourceTest, dirty_paths_are_snapshotted_into_git_objects)
{
    auto dev = [&](TectonixEvalContext & ctx) { return ctx.state->rootPath((repoPath / "areas/tools/dev").string()); };
    auto oidOf = [](std::string_view gitPath) {
        return Hash::parseNonSRIUnprefixed(gitPath.substr(gitPath.rfind('/') + 1), HashAlgorithm::SHA1);
    };
    std::string committedDev, cleanFiltered;
    {
        auto ctx = gitContext();
        committedDev = std::string(ctx->eval("\"${./.}\"", dev(*ctx)).string_view());
        cleanFiltered = std::string(
            ctx->eval("builtins.tecnixSource { path = ./.; ignore = [ \"README.md\" ]; }", dev(*ctx)).string_view());
    }
    writeFile("areas/tools/dev/zone.nix", "{ changed = true; }");
    {
        auto ctx = gitContext();
        auto base = dev(*ctx);
        // Reads see the dirty bytes.
        EXPECT_EQ(ctx->eval("builtins.readFile ./zone.nix", base).string_view(), "{ changed = true; }");
        EXPECT_TRUE(ctx->eval("builtins.pathExists ./zone.nix", base).boolean());
        auto file = std::string(ctx->eval("\"${./zone.nix}\"", base).string_view());
        auto dir = std::string(ctx->eval("\"${./.}\"", base).string_view());
        // Tecnix wrote them into the repository (like `git add`) for the materializer.
        EXPECT_TRUE(getWorldRepo(*ctx->state)->hasObject(oidOf(file)));
        EXPECT_TRUE(getWorldRepo(*ctx->state)->hasObject(oidOf(dir)));
        // They are the Git objects of what the accessor shows.
        git_repository * repo = nullptr;
        ASSERT_EQ(git_repository_open(&repo, repoPath.string().c_str()), 0);
        auto blob = blobOid("{ changed = true; }");
        auto tree = treeWith(repo, commitSha, "areas/tools/dev", {{"zone.nix", blob, GIT_FILEMODE_BLOB}});
        git_repository_free(repo);
        EXPECT_EQ(file, ctx->store->printStorePath(StorePath::fromGitObject(toNixHash(blob))));
        EXPECT_EQ(dir, ctx->store->printStorePath(StorePath::fromGitObject(toNixHash(tree))));
        EXPECT_NE(dir, committedDev);
        EXPECT_NO_THROW(getTecnixRepoAccessor(*ctx->state)->getFingerprint(CanonPath("areas/tools/dev")));
        EXPECT_EQ(ctx->eval("builtins.readFile ../tec/zone.nix", base).string_view(), "{ }");
    }
    // A filter that excludes the only edited file gives the clean filtered tree.
    writeFile("areas/tools/dev/zone.nix", "{ }");
    writeFile("areas/tools/dev/README.md", "edited");
    {
        auto ctx = gitContext();
        EXPECT_EQ(
            ctx->eval("builtins.tecnixSource { path = ./.; ignore = [ \"README.md\" ]; }", dev(*ctx)).string_view(),
            cleanFiltered);
    }
    // Reverting the edits gives the committed identity again.
    writeFile("areas/tools/dev/README.md", "Dev zone");
    auto ctx = gitContext();
    EXPECT_EQ(ctx->eval("\"${./.}\"", dev(*ctx)).string_view(), committedDev);
}

TEST_F(TectonixGitSourceTest, canonical_checkout_alias_sees_dirty_bytes)
{
    auto aliasDir = createTempDir();
    AutoDelete deleteAlias(aliasDir, true);
    auto alias = aliasDir / "checkout";
    std::filesystem::create_directory_symlink(repoPath, alias);
    writeFile("areas/tools/dev/zone.nix", "{ changed = true; }");
    auto ctx = std::make_unique<TectonixEvalContext>(alias, commitSha, true, std::filesystem::path{}, true);
    auto physical = std::filesystem::canonical(repoPath) / "areas/tools/dev";
    auto base = ctx->state->rootPath(physical.string());
    // The canonical spelling maps to the same dirty-aware accessor: never the committed bytes.
    EXPECT_EQ(ctx->eval("builtins.readFile ./zone.nix", base).string_view(), "{ changed = true; }");
    EXPECT_EQ(
        ctx->eval("\"${./zone.nix}\"", base).string_view(),
        ctx->store->printStorePath(StorePath::fromGitObject(toNixHash(blobOid("{ changed = true; }")))));
    EXPECT_EQ(ctx->eval("builtins.readFile ../tec/zone.nix", base).string_view(), "{ }");
}

TEST_F(TectonixGitSourceTest, newly_added_directories_are_part_of_the_snapshot)
{
    createDir("areas/tools/dev/new");
    writeFile("areas/tools/dev/new/file", "untracked");
    auto ctx = gitContext();
    auto accessor = getTecnixRepoAccessor(*ctx->state);
    EXPECT_EQ(accessor->maybeLstat(CanonPath("areas/tools/dev/new"))->type, SourceAccessor::tDirectory);
    auto newDirOid = accessor->getGitObject(CanonPath("areas/tools/dev/new"))->oid;
    auto devOid = accessor->getGitObject(CanonPath("areas/tools/dev"))->oid;
    EXPECT_TRUE(getWorldRepo(*ctx->state)->hasObject(newDirOid));
    EXPECT_TRUE(getWorldRepo(*ctx->state)->hasObject(devOid));

    git_libgit2_opts(GIT_OPT_ENABLE_STRICT_OBJECT_CREATION, 0);
    git_repository * repo = nullptr;
    ASSERT_EQ(git_repository_open(&repo, repoPath.string().c_str()), 0);
    git_treebuilder * builder = nullptr;
    ASSERT_EQ(git_treebuilder_new(&builder, repo, nullptr), 0);
    auto file = blobOid("untracked");
    ASSERT_EQ(git_treebuilder_insert(nullptr, builder, "file", &file, GIT_FILEMODE_BLOB), 0);
    git_oid newDir;
    ASSERT_EQ(git_treebuilder_write(&newDir, builder), 0);
    git_treebuilder_free(builder);
    auto dev = treeWith(repo, commitSha, "areas/tools/dev", {{"new", newDir, GIT_FILEMODE_TREE}});
    git_repository_free(repo);
    EXPECT_EQ(newDirOid, toNixHash(newDir));
    EXPECT_EQ(devOid, toNixHash(dev));
}

TEST_F(TectonixGitSourceTest, filters_hashes_and_flat_imports_are_ordinary_store_paths)
{
    // builtins.path's ordinary branch follows the global read-only flag: only
    // compute store paths, the dummy store cannot hold any.
    auto oldReadOnly = settings.readOnlyMode;
    settings.readOnlyMode = true;
    Finally restoreReadOnly([&]() { settings.readOnlyMode = oldReadOnly; });
    auto ctx = gitContext();
    auto base = ctx->state->rootPath((repoPath / "areas/tools/dev").string());
    auto plain = std::string(ctx->eval("\"${./.}\"", base).string_view());
    EXPECT_TRUE(plain.starts_with(ctx->store->printStorePath(
        StorePath::fromGitObject(
            getTecnixRepoAccessor(*ctx->state)->getGitObject(CanonPath("areas/tools/dev"))->oid))));
    // A filter, an expected hash or flat ingestion asks for Nix semantics:
    // ordinary store paths, inside `git-source-roots` too. Nothing breaks.
    for (auto expr : {
             "builtins.filterSource (p: t: true) ./.",
             "builtins.path { path = ./.; filter = p: t: baseNameOf p != \"zone.nix\"; }",
             "builtins.path { path = ./zone.nix; recursive = false; }",
         }) {
        auto result = std::string(ctx->eval(expr, base).string_view());
        EXPECT_TRUE(result.starts_with(ctx->store->storeDir + "/")) << expr << " gave " << result;
    }
    // The filter runs and changes the result.
    EXPECT_NE(
        ctx->eval("builtins.path { path = ./.; name = \"s\"; filter = p: t: true; }", base).string_view(),
        ctx->eval("builtins.path { path = ./.; name = \"s\"; filter = p: t: false; }", base).string_view());
    // sha256 is checked as for any ordinary import.
    EXPECT_THROW(
        ctx->eval(
            "builtins.path { path = ./.; sha256 = \"0000000000000000000000000000000000000000000000000000\"; }", base),
        Error);
    EXPECT_EQ(ctx->eval("\"${./.}\"", base).string_view(), plain); // Plain imports stay Git objects.
}

/* The expected filtered tree, built independently with libgit2's tree builder:
   kept entries copied from the base tree, excluded directories not entered,
   directories left empty dropped. */
static git_oid libgit2FilteredTree(
    git_repository * repo,
    const git_oid & treeOid,
    const std::string & prefix,
    const tecnix::GitIgnore & ignore,
    bool & empty)
{
    git_tree * tree = nullptr;
    EXPECT_EQ(git_tree_lookup(&tree, repo, &treeOid), 0);
    git_treebuilder * builder = nullptr;
    EXPECT_EQ(git_treebuilder_new(&builder, repo, nullptr), 0);
    for (size_t i = 0; i < git_tree_entrycount(tree); ++i) {
        auto entry = git_tree_entry_byindex(tree, i);
        std::string name = git_tree_entry_name(entry);
        auto rel = prefix.empty() ? name : prefix + "/" + name;
        bool isDir = git_tree_entry_type(entry) == GIT_OBJECT_TREE;
        if (ignore.isIgnored(rel, isDir))
            continue;
        git_oid oid = *git_tree_entry_id(entry);
        if (isDir) {
            bool subEmpty = false;
            oid = libgit2FilteredTree(repo, oid, rel, ignore, subEmpty);
            if (subEmpty)
                continue;
        }
        EXPECT_EQ(git_treebuilder_insert(nullptr, builder, name.c_str(), &oid, git_tree_entry_filemode(entry)), 0);
    }
    empty = git_treebuilder_entrycount(builder) == 0;
    git_oid out;
    EXPECT_EQ(git_treebuilder_write(&out, builder), 0);
    git_treebuilder_free(builder);
    git_tree_free(tree);
    return out;
}

TEST_F(TectonixGitSourceTest, tecnixSource_filters_into_a_git_tree)
{
    auto ctx = gitContext();
    auto base = ctx->state->rootPath((repoPath / "areas").string());
    auto plain = std::string(ctx->eval("\"${./.}\"", base).string_view());
    // Without patterns, or when nothing is excluded, it is the plain path.
    EXPECT_EQ(ctx->eval("builtins.tecnixSource { path = ./.; }", base).string_view(), plain);
    EXPECT_EQ(
        ctx->eval("builtins.tecnixSource { path = ./.; ignore = [ \"no-such-file\" ]; }", base).string_view(), plain);

    git_repository * repo = nullptr;
    ASSERT_EQ(git_repository_open(&repo, repoPath.string().c_str()), 0);
    git_oid commitOid;
    ASSERT_EQ(git_oid_fromstr(&commitOid, commitSha.c_str()), 0);
    git_commit * commit = nullptr;
    ASSERT_EQ(git_commit_lookup(&commit, repo, &commitOid), 0);
    git_tree * root = nullptr;
    ASSERT_EQ(git_commit_tree(&root, commit), 0);
    git_oid areas = *git_tree_entry_id(git_tree_entry_byname(root, "areas"));

    for (auto lines : std::vector<std::vector<std::string>>{
             {"README.md"},                    // A file at one depth: only its ancestors are rewritten.
             {"/platform/"},                   // A whole directory.
             {"*.nix", "!tools/tec/zone.nix"}, // Negation; platform/core and platform become empty.
         }) {
        tecnix::GitIgnore ignore(lines);
        std::string list;
        for (auto & l : lines)
            list += " \"" + l + "\"";
        auto result = std::string(
            ctx->eval("builtins.tecnixSource { path = ./.; ignore = [" + list + " ]; }", base).string_view());
        bool empty = false;
        auto expected = libgit2FilteredTree(repo, areas, "", ignore, empty);
        char hex[41];
        git_oid_tostr(hex, sizeof(hex), &expected);
        auto expectedHash = Hash::parseNonSRIUnprefixed(hex, HashAlgorithm::SHA1);
        EXPECT_EQ(result, ctx->store->printStorePath(StorePath::fromGitObject(expectedHash))) << list;
        EXPECT_NE(result, plain) << list;
        // Written into the repository (like `git add`) for the materializer.
        EXPECT_TRUE(getWorldRepo(*ctx->state)->hasObject(expectedHash)) << list;
    }
    git_tree_free(root);
    git_commit_free(commit);
    git_repository_free(repo);

    EXPECT_THROW(ctx->eval("builtins.tecnixSource { path = /no-such-world-path; }", base), Error);
    EXPECT_THROW(ctx->eval("builtins.tecnixSource { path = ./.; ignore = [ \"a\\nb\" ]; }", base), Error);
    EXPECT_THROW(ctx->eval("builtins.tecnixSource { path = ./.; bogus = 1; }", base), Error);
}

TEST_F(TectonixTest, tecnixSource_without_git_sources_is_an_ordinary_filtered_import)
{
    // builtins.path's ordinary branch follows the global read-only flag: only
    // compute store paths, the dummy store cannot hold any.
    auto oldReadOnly = settings.readOnlyMode;
    settings.readOnlyMode = true;
    Finally restoreReadOnly([&]() { settings.readOnlyMode = oldReadOnly; });
    auto ctx = createTectonixContext(true);
    auto base = ctx->state->rootPath((repoPath / "areas/tools/dev").string());
    auto filtered =
        std::string(ctx->eval("builtins.tecnixSource { path = ./.; ignore = [ \"README.md\" ]; }", base).string_view());
    // Same content and name as the equivalent filter function: an ordinary store path.
    EXPECT_EQ(
        filtered,
        ctx->eval("builtins.path { path = ./.; name = \"dev\"; filter = p: t: baseNameOf p != \"README.md\"; }", base)
            .string_view());
    EXPECT_TRUE(filtered.starts_with(ctx->store->storeDir + "/"));
    EXPECT_NE(filtered, ctx->eval("builtins.path { path = ./.; name = \"dev\"; }", base).string_view());
    EXPECT_EQ(
        ctx->eval("builtins.tecnixSource { path = ./.; }", base).string_view(),
        ctx->eval("builtins.path { path = ./.; }", base).string_view());
    EXPECT_THROW(ctx->eval("builtins.tecnixSource { path = /no-such-world-path; }", base), Error);
}

TEST_F(TectonixGitSourceTest, dirty_manifest_and_zone_are_read_and_snapshotted)
{
    writeFile("areas/tools/dev/zone.nix", "{ changed = true; }");
    {
        auto ctx = gitContext();
        // A dirty zone is snapshotted like any other source, not refused.
        EXPECT_NO_THROW(getLegacyTectonixZoneStorePath(*ctx->state, "//areas/tools/dev"));
    }
    writeFile(".meta/manifest.json", "{}");
    auto ctx = gitContext();
    EXPECT_EQ(getManifestContent(*ctx->state), "{}"); // What the checkout shows, as in every mode.
}

TEST_F(TectonixGitSourceTest, lazy_zone_devirtualization_uses_the_shared_git_dispatch)
{
    auto ctx = gitContext();
    ctx->evalSettings.lazyTrees = true;
    auto mounted = getLegacyTectonixZoneStorePath(*ctx->state, "//areas/tools/dev");
    auto source = getTecnixRepoAccessor(*ctx->state)->getGitObject(CanonPath("areas/tools/dev"));
    ASSERT_TRUE(source);
    auto expected = StorePath::fromGitObject(source->oid);
    EXPECT_EQ(ctx->state->devirtualize(mounted), expected);
    EXPECT_EQ(ctx->state->devirtualize(mounted), expected);
    ctx->readOnlyMode = false;
    EXPECT_THROW(ctx->state->devirtualize(mounted), Unsupported);
}

TEST_F(TectonixGitSourceTest, copy_mode_does_not_fall_back_to_native_import)
{
    auto ctx = gitContext();
    ctx->readOnlyMode = false;
    auto base = ctx->state->rootPath((repoPath / "areas/tools/dev").string());
    try {
        ctx->eval("\"${./zone.nix}\"", base);
        FAIL() << "dummy store materialized a source";
    } catch (Unsupported & e) {
        EXPECT_THAT(e.msg(), testing::HasSubstr("addGitSource"));
    }
}

TEST_F(TectonixGitSourceTest, ordinary_attribute_caches_do_not_persist_git_mode_results)
{
    auto ctx = gitContext();
    auto fingerprint = hashString(HashAlgorithm::SHA256, repoPath.string());
    unsigned int loads = 0;
    for (int i = 0; i < 2; ++i) {
        auto cache = std::make_shared<eval_cache::EvalCache>(std::cref(fingerprint), *ctx->state, [&]() {
            loads++;
            auto value = ctx->state->allocValue();
            value->mkString("result", ctx->state->mem);
            return value;
        });
        EXPECT_EQ(cache->getRoot()->getString(), "result");
    }
    EXPECT_EQ(loads, 2);
}

TEST_F(TectonixGitSourceTest, fetchers_keep_ordinary_nix_behaviour)
{
    auto ctx = gitContext();
    for (auto expr : {
             "builtins.fetchurl \"https://example.invalid/file\"",
             "builtins.fetchTarball \"https://example.invalid/archive\"",
             "builtins.fetchGit \"https://example.invalid/repo\"",
         }) {
        try {
            ctx->eval(expr);
        } catch (std::exception & e) {
            // They may fail to download or to create their cache in a sandbox,
            // but never because of Git source imports.
            EXPECT_THAT(std::string(e.what()), testing::Not(testing::HasSubstr("git-source-imports")));
        }
    }
}

TEST_F(TectonixGitSourceTest, paths_outside_roots_import_normally)
{
    auto outside = createTempDir();
    AutoDelete deleteOutside(outside, true);
    std::ofstream(outside / "file") << "outside";
    auto ctx = gitContext();
    auto base = ctx->state->rootPath(outside.string());
    auto copied = ctx->eval("\"${./file}\"", base).string_view();
    EXPECT_TRUE(copied.starts_with(ctx->store->storeDir + "/")) << copied;
    // Filters keep their ordinary meaning outside roots: not refused as a Git
    // source import (the dummy store may still lack the ordinary operation).
    try {
        ctx->eval("builtins.path { path = ./.; filter = p: t: true; }", base);
    } catch (std::exception & e) {
        EXPECT_THAT(std::string(e.what()), testing::Not(testing::HasSubstr("Git source imports")));
    }
    // Inside the root, the same literal is Git-addressed.
    auto inside = ctx->state->rootPath((repoPath / "areas/tools/dev").string());
    EXPECT_TRUE(ctx->eval("\"${./zone.nix}\"", inside).string_view().starts_with("/nix/git/"));
}

TEST_F(TectonixTest, manifest_returns_path_to_metadata_mapping)
{
    auto ctx = createTectonixContext();
    auto v = ctx->eval("builtins.unsafeTectonixInternalManifest");

    ASSERT_THAT(v, IsAttrs());
    ASSERT_EQ(v.attrs()->size(), 3u);

    // Check //areas/tools/dev maps to W-000001
    auto dev = v.attrs()->get(ctx->state->symbols.create("//areas/tools/dev"));
    ASSERT_NE(dev, nullptr);
    ASSERT_THAT(*dev->value, IsAttrs());
    auto devId = dev->value->attrs()->get(ctx->state->symbols.create("id"));
    ASSERT_NE(devId, nullptr);
    ASSERT_THAT(*devId->value, IsStringEq("W-000001"));

    // Check //areas/tools/tec maps to W-000002
    auto tec = v.attrs()->get(ctx->state->symbols.create("//areas/tools/tec"));
    ASSERT_NE(tec, nullptr);
    ASSERT_THAT(*tec->value, IsAttrs());
    auto tecId = tec->value->attrs()->get(ctx->state->symbols.create("id"));
    ASSERT_NE(tecId, nullptr);
    ASSERT_THAT(*tecId->value, IsStringEq("W-000002"));

    // Check //areas/platform/core maps to W-000003
    auto core = v.attrs()->get(ctx->state->symbols.create("//areas/platform/core"));
    ASSERT_NE(core, nullptr);
    ASSERT_THAT(*core->value, IsAttrs());
    auto coreId = core->value->attrs()->get(ctx->state->symbols.create("id"));
    ASSERT_NE(coreId, nullptr);
    ASSERT_THAT(*coreId->value, IsStringEq("W-000003"));
}

TEST_F(TectonixTest, historical_worldtree_manifest_and_dirty_set_are_filesystem_only)
{
    static constexpr std::string_view historicalManifest = R"({
        "//historical/only": { "id": "W-123456" }
    })";
    auto ctx = createHistoricalWorldtreeContext(historicalManifest);

    ASSERT_EQ(getManifestContent(*ctx->state), historicalManifest);
    auto & manifest = getManifestJson(*ctx->state);
    ASSERT_EQ(manifest.size(), 1u);
    ASSERT_EQ(manifest.at("//historical/only").at("id"), "W-123456");

    auto & dirty = getTectonixDirtyZones(*ctx->state);
    ASSERT_EQ(dirty.size(), 1u);
    ASSERT_FALSE(dirty.at("//historical/only").dirty);
}

TEST_F(TectonixTest, historical_worldtree_explains_malformed_manifest)
{
    auto ctx = createHistoricalWorldtreeContext("{");

    try {
        getManifestJson(*ctx->state);
        FAIL() << "expected malformed manifest to fail";
    } catch (const Error & e) {
        ASSERT_THAT(e.what(), testing::HasSubstr("historical World manifest '.meta/manifest.json'"));
        ASSERT_THAT(e.what(), testing::HasSubstr(commitSha));
        ASSERT_THAT(e.what(), testing::HasSubstr("missing or malformed"));
    }
}

TEST_F(TectonixTest, historical_worldtree_explains_missing_manifest)
{
    auto mount = repoPath / "worldtree-without-manifest";
    auto ctx = std::make_unique<TectonixEvalContext>(repoPath, commitSha, false, mount);

    try {
        getManifestContent(*ctx->state);
        FAIL() << "expected missing manifest to fail";
    } catch (const Error & e) {
        ASSERT_THAT(e.what(), testing::HasSubstr("historical World manifest '.meta/manifest.json'"));
        ASSERT_THAT(e.what(), testing::HasSubstr(commitSha));
        ASSERT_THAT(e.what(), testing::HasSubstr("missing or malformed"));
    }
}

TEST_F(TectonixTest, historical_worldtree_rejects_noncanonical_revision)
{
    auto mount = repoPath / "worldtree";
    auto ctx = std::make_unique<TectonixEvalContext>(repoPath, "../escape", false, mount);

    ASSERT_THROW(getManifestContent(*ctx->state), Error);
}

TEST_F(TectonixTest, historical_worldtree_rejects_noncanonical_zone_id)
{
    auto ctx = createHistoricalWorldtreeContext(R"({
        "//historical/only": { "id": "../escape" }
    })");

    ASSERT_THROW(getLegacyTectonixZoneStorePath(*ctx->state, "//historical/only"), Error);
}

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalManifestInverted
// ============================================================================

TEST_F(TectonixTest, manifest_inverted_returns_id_to_path_mapping)
{
    auto ctx = createTectonixContext();
    auto v = ctx->eval("builtins.unsafeTectonixInternalManifestInverted");

    ASSERT_THAT(v, IsAttrs());
    ASSERT_EQ(v.attrs()->size(), 3u);

    // Check W-000001 maps to //areas/tools/dev
    auto w1 = v.attrs()->get(ctx->state->symbols.create("W-000001"));
    ASSERT_NE(w1, nullptr);
    ASSERT_THAT(*w1->value, IsStringEq("//areas/tools/dev"));

    // Check W-000002 maps to //areas/tools/tec
    auto w2 = v.attrs()->get(ctx->state->symbols.create("W-000002"));
    ASSERT_NE(w2, nullptr);
    ASSERT_THAT(*w2->value, IsStringEq("//areas/tools/tec"));

    // Check W-000003 maps to //areas/platform/core
    auto w3 = v.attrs()->get(ctx->state->symbols.create("W-000003"));
    ASSERT_NE(w3, nullptr);
    ASSERT_THAT(*w3->value, IsStringEq("//areas/platform/core"));
}

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalTreeSha
// ============================================================================

TEST_F(TectonixTest, treeSha_returns_sha_string)
{
    auto ctx = createTectonixContext();
    auto v = ctx->eval(R"(builtins.unsafeTectonixInternalTreeSha "//areas/tools/dev")");

    ASSERT_THAT(v, IsString());
    // SHA should be 40 hex characters
    ASSERT_EQ(v.string_view().size(), 40u);
    for (char c : v.string_view()) {
        ASSERT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }
}

TEST_F(TectonixTest, treeSha_different_zones_have_different_shas)
{
    auto ctx = createTectonixContext();

    auto devSha = ctx->eval(R"(builtins.unsafeTectonixInternalTreeSha "//areas/tools/dev")");
    auto tecSha = ctx->eval(R"(builtins.unsafeTectonixInternalTreeSha "//areas/tools/tec")");

    ASSERT_THAT(devSha, IsString());
    ASSERT_THAT(tecSha, IsString());
    // Different zones should have different tree SHAs (different content)
    ASSERT_NE(devSha.string_view(), tecSha.string_view());
}

TEST_F(TectonixTest, treeSha_invalid_path_throws)
{
    auto ctx = createTectonixContext();

    ASSERT_THROW(ctx->eval(R"(builtins.unsafeTectonixInternalTreeSha "//does/not/exist")"), Error);
}

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalTree
// ============================================================================

// Disabled: requires real store (dummy:// doesn't support fetchToStore)
TEST_F(TectonixTest, DISABLED_tree_returns_store_path)
{
    auto ctx = createTectonixContext();
    // Get a tree SHA first, then fetch it as a store path
    auto sha = ctx->eval(R"(builtins.unsafeTectonixInternalTreeSha "//areas/tools/dev")");
    ASSERT_THAT(sha, IsString());

    auto expr = "builtins.unsafeTectonixInternalTree \"" + std::string(sha.string_view()) + "\"";
    auto v = ctx->eval(expr);

    ASSERT_THAT(v, IsString());
    // Should be a store path
    auto pathStr = v.string_view();
    ASSERT_TRUE(pathStr.find("/nix/store/") == 0 || pathStr.find(ctx->store->storeDir) == 0);
}

TEST_F(TectonixTest, tree_invalid_sha_throws)
{
    auto ctx = createTectonixContext();

    // Invalid SHA (not 40 hex chars)
    ASSERT_THROW(ctx->eval(R"(builtins.unsafeTectonixInternalTree "invalid")"), Error);
}

TEST_F(TectonixTest, tree_nonexistent_sha_throws)
{
    auto ctx = createTectonixContext();

    // Valid format but non-existent SHA
    ASSERT_THROW(
        ctx->eval(R"(builtins.unsafeTectonixInternalTree "0000000000000000000000000000000000000000")"), EvalError);
}

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalZoneSrc
// ============================================================================

// Disabled: requires real store (dummy:// doesn't support addToStoreFromDump)
TEST_F(TectonixTest, DISABLED_zoneSrc_returns_store_path)
{
    auto ctx = createTectonixContext();
    auto v = ctx->eval(R"(builtins.unsafeTectonixInternalZoneSrc "//areas/tools/dev")");

    ASSERT_THAT(v, IsString());
    // Should be a store path
    auto pathStr = v.string_view();
    ASSERT_TRUE(pathStr.find("/nix/store/") == 0 || pathStr.find(ctx->store->storeDir) == 0);
}

TEST_F(TectonixTest, zoneSrc_validates_zone_path)
{
    auto ctx = createTectonixContext();

    // Parent of zone should fail validation
    ASSERT_THROW(ctx->eval(R"(builtins.unsafeTectonixInternalZoneSrc "//areas/tools")"), EvalError);
}

TEST_F(TectonixTest, zoneSrc_non_zone_path_throws)
{
    auto ctx = createTectonixContext();

    ASSERT_THROW(ctx->eval(R"(builtins.unsafeTectonixInternalZoneSrc "//not/a/zone")"), EvalError);
}

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalZoneRoot
// ============================================================================

TEST_F(TectonixTest, zoneRoot_returns_path)
{
    auto ctx = createTectonixContext(false); // no checkout path
    auto v = ctx->eval(R"(builtins.unsafeTectonixInternalZoneRoot "//areas/tools/dev")");

    // Check root is null
    ASSERT_THAT(v, IsNull());
}

TEST_F(TectonixTest, zone_invalid_path_throws)
{
    auto ctx = createTectonixContext();

    ASSERT_THROW(ctx->eval(R"(builtins.unsafeTectonixInternalZoneRoot "//not/a/zone")"), EvalError);
}

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalZoneIsDirty
// ============================================================================

TEST_F(TectonixTest, zoneIsDirty_returns_false)
{
    auto ctx = createTectonixContext();
    auto v = ctx->eval(R"(builtins.unsafeTectonixInternalZoneIsDirty "//areas/tools/dev")");

    // Check dirty is false (clean repo)
    ASSERT_THAT(v, IsFalse());
}

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalSparseCheckoutRoots
// ============================================================================

TEST_F(TectonixTest, sparseCheckoutRoots_returns_list)
{
    auto ctx = createTectonixContext();
    auto v = ctx->eval("builtins.unsafeTectonixInternalSparseCheckoutRoots");

    ASSERT_THAT(v, IsList());
}

TEST_F(TectonixTest, sparseCheckoutRoots_empty_without_checkout)
{
    auto ctx = createTectonixContext(false); // no checkout path
    auto v = ctx->eval("builtins.unsafeTectonixInternalSparseCheckoutRoots");

    ASSERT_THAT(v, IsListOfSize(0));
}

// ============================================================================
// Phase 4: Builtin Tests - __unsafeTectonixInternalDirtyZones
// ============================================================================

TEST_F(TectonixTest, dirtyZones_returns_attrset)
{
    auto ctx = createTectonixContext(true); // with checkout
    auto v = ctx->eval("builtins.unsafeTectonixInternalDirtyZones");

    ASSERT_THAT(v, IsAttrs());
}

TEST_F(TectonixTest, dirtyZones_empty_without_checkout)
{
    auto ctx = createTectonixContext(false); // no checkout
    auto v = ctx->eval("builtins.unsafeTectonixInternalDirtyZones");

    ASSERT_THAT(v, IsAttrsOfSize(0));
}

// ============================================================================
// Phase 3: EvalState Method Tests - getWorldRepo
// ============================================================================

TEST_F(TectonixTest, getWorldRepo_returns_repo)
{
    auto ctx = createTectonixContext();
    auto repo = getWorldRepo(*ctx->state);
    ASSERT_NE(&*repo, nullptr);
}

TEST_F(TectonixTest, getWorldRepo_caches_instance)
{
    auto ctx = createTectonixContext();
    auto repo1 = getWorldRepo(*ctx->state);
    auto repo2 = getWorldRepo(*ctx->state);
    // Should return same instance
    ASSERT_EQ(&*repo1, &*repo2);
}

// ============================================================================
// Phase 3: EvalState Method Tests - getWorldTreeSha
// ============================================================================

TEST_F(TectonixTest, getWorldTreeSha_returns_hash)
{
    auto ctx = createTectonixContext();
    auto hash = getWorldTreeSha(*ctx->state, "//areas/tools/dev");
    // SHA1 hash is 40 hex chars
    ASSERT_EQ(hash.gitRev().size(), 40u);
}

TEST_F(TectonixTest, getWorldTreeSha_caches_results)
{
    auto ctx = createTectonixContext();
    auto hash1 = getWorldTreeSha(*ctx->state, "//areas/tools/dev");
    auto hash2 = getWorldTreeSha(*ctx->state, "//areas/tools/dev");
    ASSERT_EQ(hash1, hash2);
}

TEST_F(TectonixTest, getWorldTreeSha_root_returns_commit_tree)
{
    auto ctx = createTectonixContext();
    // Root path should work
    auto hash = getWorldTreeSha(*ctx->state, "//");
    ASSERT_EQ(hash.gitRev().size(), 40u);
}

// ============================================================================
// Phase 3: EvalState Method Tests - getManifestJson
// ============================================================================

TEST_F(TectonixTest, getManifestJson_parses_correctly)
{
    auto ctx = createTectonixContext();
    auto & json = getManifestJson(*ctx->state);

    ASSERT_TRUE(json.contains("//areas/tools/dev"));
    ASSERT_EQ(json["//areas/tools/dev"]["id"], "W-000001");
}

TEST_F(TectonixTest, getManifestJson_caches_result)
{
    auto ctx = createTectonixContext();
    auto & json1 = getManifestJson(*ctx->state);
    auto & json2 = getManifestJson(*ctx->state);
    // Should return same instance
    ASSERT_EQ(&json1, &json2);
}

// ============================================================================
// Phase 3: EvalState Method Tests - isTectonixSourceAvailable
// ============================================================================

TEST_F(TectonixTest, isTectonixSourceAvailable_false_without_checkout)
{
    auto ctx = createTectonixContext(false);
    ASSERT_FALSE(isTectonixSourceAvailable(*ctx->state));
}

TEST_F(TectonixTest, isTectonixSourceAvailable_true_with_checkout)
{
    auto ctx = createTectonixContext(true);
    ASSERT_TRUE(isTectonixSourceAvailable(*ctx->state));
}

// ============================================================================
// Phase 7: Error Handling Tests
// ============================================================================

TEST_F(TectonixTest, missing_git_dir_throws)
{
    bool readOnly = true;
    fetchers::Settings fetchSettings{};
    EvalSettings evalSettings{readOnly};
    evalSettings.nixPath = {};
    evalSettings.tectonixGitDir = ""; // empty
    evalSettings.tectonixGitSha = commitSha;

    EvalState evalState(LookupPath{}, openStore("dummy://"), fetchSettings, evalSettings, nullptr);

    ASSERT_THROW(getWorldRepo(evalState), Error);
}

TEST_F(TectonixTest, missing_git_sha_throws)
{
    bool readOnly = true;
    fetchers::Settings fetchSettings{};
    EvalSettings evalSettings{readOnly};
    evalSettings.nixPath = {};
    evalSettings.tectonixGitDir = (repoPath / ".git").string();
    evalSettings.tectonixGitSha = ""; // empty

    EvalState evalState(LookupPath{}, openStore("dummy://"), fetchSettings, evalSettings, nullptr);

    ASSERT_THROW(getWorldGitAccessor(evalState), Error);
}

TEST_F(TectonixTest, missing_git_sha_tree_sha_throws)
{
    bool readOnly = true;
    fetchers::Settings fetchSettings{};
    EvalSettings evalSettings{readOnly};
    evalSettings.nixPath = {};
    evalSettings.tectonixGitDir = (repoPath / ".git").string();
    evalSettings.tectonixGitSha = ""; // empty

    EvalState evalState(LookupPath{}, openStore("dummy://"), fetchSettings, evalSettings, nullptr);

    ASSERT_THROW(getWorldTreeSha(evalState, "//areas/tools/dev"), Error);
}

TEST_F(TectonixTest, invalid_sha_throws)
{
    bool readOnly = true;
    fetchers::Settings fetchSettings{};
    EvalSettings evalSettings{readOnly};
    evalSettings.nixPath = {};
    evalSettings.tectonixGitDir = (repoPath / ".git").string();
    evalSettings.tectonixGitSha = "0000000000000000000000000000000000000000"; // nonexistent

    EvalState evalState(LookupPath{}, openStore("dummy://"), fetchSettings, evalSettings, nullptr);

    ASSERT_THROW(getWorldGitAccessor(evalState), Error);
}

// ============================================================================
// Phase 5: Thread-Safety Tests
// ============================================================================

TEST_F(TectonixTest, concurrent_manifest_access)
{
    auto ctx = createTectonixContext();

    std::vector<std::thread> threads;
    std::vector<const nlohmann::json *> results(8);

    // Multiple threads calling getManifestJson
    for (size_t i = 0; i < 8; i++) {
        threads.emplace_back([&, i]() { results[i] = &getManifestJson(*ctx->state); });
    }

    for (auto & t : threads) {
        t.join();
    }

    // Verify all got same instance
    for (size_t i = 1; i < 8; i++) {
        ASSERT_EQ(results[0], results[i]);
    }
}

TEST_F(TectonixTest, concurrent_tree_sha_computation)
{
    auto ctx = createTectonixContext();

    std::vector<std::thread> threads;
    std::vector<std::string> results(8); // Store as gitRev strings

    // Multiple threads computing tree SHAs for same path
    for (size_t i = 0; i < 8; i++) {
        threads.emplace_back([&, i]() { results[i] = getWorldTreeSha(*ctx->state, "//areas/tools/dev").gitRev(); });
    }

    for (auto & t : threads) {
        t.join();
    }

    // Verify all got same hash
    for (size_t i = 1; i < 8; i++) {
        ASSERT_EQ(results[0], results[i]);
    }
}

TEST_F(TectonixTest, concurrent_world_repo_access)
{
    auto ctx = createTectonixContext();

    std::vector<std::thread> threads;
    std::vector<GitRepo *> results(8);

    // Multiple threads calling getWorldRepo
    for (size_t i = 0; i < 8; i++) {
        threads.emplace_back([&, i]() { results[i] = &*getWorldRepo(*ctx->state); });
    }

    for (auto & t : threads) {
        t.join();
    }

    // Verify all got same instance
    for (size_t i = 1; i < 8; i++) {
        ASSERT_EQ(results[0], results[i]);
    }
}

TEST_F(TectonixTest, concurrent_different_tree_shas)
{
    auto ctx = createTectonixContext();

    std::vector<std::thread> threads;
    std::vector<std::string> zonePaths = {"//areas/tools/dev", "//areas/tools/tec", "//areas/platform/core"};
    std::map<std::string, std::string> results; // Store as string (gitRev)
    std::mutex resultsMutex;

    // Multiple threads computing different tree SHAs
    for (const auto & path : zonePaths) {
        for (int i = 0; i < 3; i++) {
            threads.emplace_back([&, path]() {
                auto hash = getWorldTreeSha(*ctx->state, path);
                auto hashStr = hash.gitRev();
                std::lock_guard<std::mutex> lock(resultsMutex);
                auto it = results.find(path);
                if (it != results.end()) {
                    // Verify consistency
                    ASSERT_EQ(it->second, hashStr);
                } else {
                    results.emplace(path, hashStr);
                }
            });
        }
    }

    for (auto & t : threads) {
        t.join();
    }

    // Verify we got results for all zones
    ASSERT_EQ(results.size(), 3u);
}

// ============================================================================
// Phase 7: Additional Error Handling Tests
// ============================================================================

TEST_F(TectonixTest, manifest_non_string_id_throws)
{
    // Create a repo with invalid manifest (id is number not string)
    std::filesystem::path badRepoPath = createTempDir();
    AutoDelete delBadRepo(badRepoPath, true);

    git_repository * repo = nullptr;
    ASSERT_EQ(git_repository_init(&repo, badRepoPath.string().c_str(), 0), 0);

    std::filesystem::create_directories(badRepoPath / ".meta");
    std::ofstream manifest(badRepoPath / ".meta/manifest.json");
    manifest << R"({"//zone": {"id": 12345}})"; // id is number, not string
    manifest.close();

    git_index * index = nullptr;
    ASSERT_EQ(git_repository_index(&index, repo), 0);
    ASSERT_EQ(git_index_add_bypath(index, ".meta/manifest.json"), 0);
    ASSERT_EQ(git_index_write(index), 0);

    git_oid treeOid;
    ASSERT_EQ(git_index_write_tree(&treeOid, index), 0);

    git_tree * tree = nullptr;
    ASSERT_EQ(git_tree_lookup(&tree, repo, &treeOid), 0);

    git_signature * sig = nullptr;
    ASSERT_EQ(git_signature_now(&sig, "test", "test@test.com"), 0);

    git_oid commitOid;
    ASSERT_EQ(git_commit_create_v(&commitOid, repo, "HEAD", sig, sig, nullptr, "test", tree, 0), 0);

    char sha[GIT_OID_SHA1_HEXSIZE + 1];
    git_oid_tostr(sha, sizeof(sha), &commitOid);

    git_signature_free(sig);
    git_tree_free(tree);
    git_index_free(index);
    git_repository_free(repo);

    // Create EvalState with bad manifest
    bool readOnly = true;
    fetchers::Settings fetchSettings{};
    EvalSettings evalSettings{readOnly};
    evalSettings.nixPath = {};
    evalSettings.tectonixGitDir = (badRepoPath / ".git").string();
    evalSettings.tectonixGitSha = sha;

    EvalState evalState(LookupPath{}, openStore("dummy://"), fetchSettings, evalSettings, nullptr);

    // Should throw when accessing manifest
    Value v;
    Expr * e =
        evalState.parseExprFromString("builtins.unsafeTectonixInternalManifest", evalState.rootPath(CanonPath::root));

    ASSERT_THROW(
        {
            evalState.eval(e, v);
            evalState.forceValue(v, noPos);
        },
        Error);
}

TEST_F(TectonixTest, zone_path_traversal_throws)
{
    auto ctx = createTectonixContext();

    // Path traversal attempt should fail
    ASSERT_THROW(getWorldTreeSha(*ctx->state, "//areas/../.git"), Error);
}

TEST_F(TectonixTest, nonexistent_git_dir_throws)
{
    bool readOnly = true;
    fetchers::Settings fetchSettings{};
    EvalSettings evalSettings{readOnly};
    evalSettings.nixPath = {};
    evalSettings.tectonixGitDir = "/nonexistent/path/to/repo/.git";
    evalSettings.tectonixGitSha = "0000000000000000000000000000000000000000";

    EvalState evalState(LookupPath{}, openStore("dummy://"), fetchSettings, evalSettings, nullptr);

    ASSERT_THROW(getWorldRepo(evalState), Error);
}

TEST_F(TectonixTest, treeSha_for_nonexistent_subpath_throws)
{
    auto ctx = createTectonixContext();

    // Path that doesn't exist in the tree
    ASSERT_THROW(getWorldTreeSha(*ctx->state, "//areas/tools/dev/nonexistent/deep/path"), Error);
}

TEST_F(TectonixTest, manifest_missing_id_field_throws)
{
    // Create a repo with manifest missing id field
    std::filesystem::path badRepoPath = createTempDir();
    AutoDelete delBadRepo(badRepoPath, true);

    git_repository * repo = nullptr;
    ASSERT_EQ(git_repository_init(&repo, badRepoPath.string().c_str(), 0), 0);

    std::filesystem::create_directories(badRepoPath / ".meta");
    std::ofstream manifest(badRepoPath / ".meta/manifest.json");
    manifest << R"({"//zone": {"name": "test"}})"; // missing "id" field
    manifest.close();

    git_index * index = nullptr;
    ASSERT_EQ(git_repository_index(&index, repo), 0);
    ASSERT_EQ(git_index_add_bypath(index, ".meta/manifest.json"), 0);
    ASSERT_EQ(git_index_write(index), 0);

    git_oid treeOid;
    ASSERT_EQ(git_index_write_tree(&treeOid, index), 0);

    git_tree * tree = nullptr;
    ASSERT_EQ(git_tree_lookup(&tree, repo, &treeOid), 0);

    git_signature * sig = nullptr;
    ASSERT_EQ(git_signature_now(&sig, "test", "test@test.com"), 0);

    git_oid commitOid;
    ASSERT_EQ(git_commit_create_v(&commitOid, repo, "HEAD", sig, sig, nullptr, "test", tree, 0), 0);

    char sha[GIT_OID_SHA1_HEXSIZE + 1];
    git_oid_tostr(sha, sizeof(sha), &commitOid);

    git_signature_free(sig);
    git_tree_free(tree);
    git_index_free(index);
    git_repository_free(repo);

    // Create EvalState with bad manifest
    bool readOnly = true;
    fetchers::Settings fetchSettings{};
    EvalSettings evalSettings{readOnly};
    evalSettings.nixPath = {};
    evalSettings.tectonixGitDir = (badRepoPath / ".git").string();
    evalSettings.tectonixGitSha = sha;

    EvalState evalState(LookupPath{}, openStore("dummy://"), fetchSettings, evalSettings, nullptr);

    // Should throw when accessing manifest
    Value v;
    Expr * e =
        evalState.parseExprFromString("builtins.unsafeTectonixInternalManifest", evalState.rootPath(CanonPath::root));

    ASSERT_THROW(
        {
            evalState.eval(e, v);
            evalState.forceValue(v, noPos);
        },
        Error);
}

} // namespace nix
