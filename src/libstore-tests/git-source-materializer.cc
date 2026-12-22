#include <gtest/gtest.h>

#include "nix/store/daemon.hh"
#include "nix/store/git-source-materializer.hh"
#include "nix/store/globals.hh"
#include "nix/util/current-process.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/file-system.hh"
#include "nix/util/finally.hh"
#include "nix/util/processes.hh"

#ifndef _WIN32
#  include <sys/wait.h>
#endif

namespace nix {

TEST(GitSourceMaterializerSettings, disabled_and_relative_configuration_fails)
{
    GitSourceMaterializerSettings config;
    EXPECT_THROW(GitSourceMaterializer{config}, Error);
    config.gitDir = "/repo.git";
    config.cleanupProgram = "/cleanup";
    config.program = "helper";
    EXPECT_THROW(GitSourceMaterializer{config}, Error);
    config.program = "/helper";
    config.gitDir = "repo.git";
    EXPECT_THROW(GitSourceMaterializer{config}, Error);
    config.gitDir = "/";
    EXPECT_THROW(GitSourceMaterializer{config}, Error);
    config.gitDir = "/repo.git";
    config.program = std::string("/helper\0ignored", 15);
    EXPECT_THROW(GitSourceMaterializer{config}, Error);
}

TEST(GitSourceMaterializerSettings, client_overrides_never_change_daemon_configuration)
{
    auto oldProgram = gitSourceMaterializerSettings.program.get();
    auto oldGitDir = gitSourceMaterializerSettings.gitDir.get();
    auto oldCleanup = gitSourceMaterializerSettings.cleanupProgram.get();
    Finally restore([&]() {
        gitSourceMaterializerSettings.program = oldProgram;
        gitSourceMaterializerSettings.gitDir = oldGitDir;
        gitSourceMaterializerSettings.cleanupProgram = oldCleanup;
    });
    gitSourceMaterializerSettings.cleanupProgram = "/daemon/cleanup";
    gitSourceMaterializerSettings.program = "/daemon/helper";
    gitSourceMaterializerSettings.gitDir = "/daemon/repo.git";
    for (auto trusted : {NotTrusted, Trusted}) {
        daemon::applyClientSettingsOverrides(
            {{"git-source-materializer", "/client/helper"},
             {"git-source-materializer-git-dir", "/client/repo.git"},
             {"extra-git-source-materializer", "/client/extra-helper"},
             {"extra-git-source-materializer-git-dir", "/client/extra-repo.git"},
             {"git-source-cleanup", "/client/cleanup"},
             {"extra-git-source-cleanup", "/client/extra-cleanup"}},
            trusted);
        EXPECT_EQ(gitSourceMaterializerSettings.program.get(), "/daemon/helper");
        EXPECT_EQ(gitSourceMaterializerSettings.gitDir.get(), "/daemon/repo.git");
        EXPECT_EQ(gitSourceMaterializerSettings.cleanupProgram.get(), "/daemon/cleanup");
    }
    EXPECT_FALSE(gitSourceMaterializerSettings.isDaemonOnlySetting("keep-failed"));
}

TEST(GitSourceMaterializerSettings, unrelated_trusted_client_settings_still_apply)
{
    auto old = settings.keepFailed.get();
    Finally restore([&]() { settings.keepFailed = old; });
    settings.keepFailed = false;
    daemon::applyClientSettingsOverrides({{"keep-failed", "true"}}, Trusted);
    EXPECT_TRUE(settings.keepFailed.get());
    daemon::applyClientSettingsOverrides({{"keep-failed", "false"}}, NotTrusted);
    EXPECT_TRUE(settings.keepFailed.get());
}

#ifndef _WIN32
class GitSourceMaterializerTest : public ::testing::Test
{
protected:
    std::filesystem::path root;
    std::unique_ptr<AutoDelete> cleanup;
    GitSourceMaterializerSettings config;
    GitObjectSource source{
        .gitDir = "/daemon/repo.git",
        .oid = Hash::parseNonSRIUnprefixed("1111111111111111111111111111111111111111", HashAlgorithm::SHA1),
    };

    void SetUp() override
    {
        root = createTempDir();
        cleanup = std::make_unique<AutoDelete>(root, true);
        config.gitDir = source.gitDir.string();
        helper("cleanup");
        config.cleanupProgram = config.program.get();
        helper("record");
    }

    void helper(const std::string & mode)
    {
        auto self = getSelfExe();
        ASSERT_TRUE(self);
        auto binary = self->parent_path() / "nix-store-git-source-test-helper";
        ASSERT_TRUE(std::filesystem::is_regular_file(binary)) << binary;
        auto executable = root / mode;
        std::filesystem::create_symlink(binary, executable);
        config.program = executable.string();
    }

    std::string record() const
    {
        return source.oid.to_string(HashFormat::Base16, false) + "\n" + config.gitDir.get() + "\n/\n1\n";
    }
};

TEST_F(GitSourceMaterializerTest, direct_arguments_fresh_environment_and_empty_stdin)
{
    // Neither helper paths nor destination paths are shell command strings.
    helper("record helper; $(false)");
    auto old = getEnv("GIT_OBJECT_DIRECTORY");
    Finally restore([&]() {
        if (old)
            setenv("GIT_OBJECT_DIRECTORY", old->c_str(), 1);
        else
            unsetenv("GIT_OBJECT_DIRECTORY");
    });
    setenv("GIT_OBJECT_DIRECTORY", "/client/objects", 1);
    auto destination = root / "output with spaces; $(false)";
    GitSourceMaterializer(config).materialize(source, destination);
    EXPECT_EQ(readFile(destination), record());
}

TEST_F(GitSourceMaterializerTest, configuration_is_snapshotted_not_read_from_requests)
{
    GitSourceMaterializer materializer(config);
    auto expected = record();
    config.program = "/does-not-exist";
    config.gitDir = "/other.git";
    materializer.materialize(source, root / "output");
    EXPECT_EQ(readFile(root / "output"), expected);
}

TEST_F(GitSourceMaterializerTest, git_dir_is_optional_and_helpers_then_get_an_empty_environment)
{
    config.gitDir = "";
    GitSourceMaterializer materializer(config);
    materializer.materialize(source, root / "output");
    EXPECT_EQ(readFile(root / "output"), source.oid.to_string(HashFormat::Base16, false) + "\n\n/\n0\n");
    EXPECT_NO_THROW(materializer.cleanup(root / "output"));
    EXPECT_FALSE(std::filesystem::exists(root / "output"));
}

TEST_F(GitSourceMaterializerTest, normalized_repository_spelling_and_sha256_objects)
{
    source.gitDir /= ""; // libgit2 returns a trailing separator.
    source.oid = Hash::parseNonSRIUnprefixed(std::string(64, '2'), HashAlgorithm::SHA256);
    GitSourceMaterializer(config).materialize(source, root / "output");
    EXPECT_EQ(readFile(root / "output"), record());
}

TEST_F(GitSourceMaterializerTest, client_repository_is_ignored_and_non_git_hashes_fail_before_execution)
{
    GitSourceMaterializer materializer(config);
    auto other = source;
    other.gitDir = "/client/repo.git"; // Never sent by clients; never trusted.
    materializer.materialize(other, root / "output");
    EXPECT_EQ(readFile(root / "output"), record()); // Helper still sees the daemon's GIT_DIR.
    std::filesystem::remove(root / "output");
    other = source;
    other.oid = Hash(HashAlgorithm::MD5);
    EXPECT_THROW(materializer.materialize(other, root / "output"), Error);
    EXPECT_FALSE(std::filesystem::exists(root / "output"));
}

TEST_F(GitSourceMaterializerTest, invalid_and_occupied_destinations_are_never_overwritten)
{
    GitSourceMaterializer materializer(config);
    for (auto & path : {std::filesystem::path("relative"), std::filesystem::path("/"), root / "x/../output"})
        EXPECT_THROW(materializer.materialize(source, path), Error);
    EXPECT_THROW(materializer.materialize(source, std::string("/tmp/out\0suffix", 15)), Error);
    writeFile(root / "file", "existing");
    std::filesystem::create_directory(root / "directory");
    std::filesystem::create_symlink("missing", root / "link");
    for (auto & path : {root / "file", root / "directory", root / "link"})
        EXPECT_THROW(materializer.materialize(source, path), Error);
    EXPECT_EQ(readFile(root / "file"), "existing");
    EXPECT_EQ(std::filesystem::read_symlink(root / "link"), "missing");
}

TEST_F(GitSourceMaterializerTest, filesystem_errors_remain_nix_errors)
{
    std::filesystem::create_symlink("loop", root / "loop");
    EXPECT_THROW(GitSourceMaterializer(config).materialize(source, root / "loop/output"), SystemError);
}

TEST_F(GitSourceMaterializerTest, trusts_success_without_traversing_or_hashing)
{
    helper("directory");
    GitSourceMaterializer(config).materialize(source, root / "output");
    EXPECT_TRUE(std::filesystem::is_fifo(root / "output/must-not-traverse"));
}

TEST_F(GitSourceMaterializerTest, zero_exit_requires_a_ready_regular_file_or_directory_root)
{
    helper("no-output");
    EXPECT_THROW(GitSourceMaterializer(config).materialize(source, root / "output"), Error);
    helper("symlink");
    EXPECT_THROW(GitSourceMaterializer(config).materialize(source, root / "output"), Error);
    EXPECT_TRUE(std::filesystem::is_symlink(root / "output"));
}

TEST_F(GitSourceMaterializerTest, failure_preserves_exit_status_diagnostics_and_partial_output_for_caller_cleanup)
{
    helper("fail");
    try {
        GitSourceMaterializer(config).materialize(source, root / "output");
        FAIL() << "helper failure was accepted";
    } catch (ExecError & e) {
        ASSERT_TRUE(WIFEXITED(e.status));
        EXPECT_EQ(WEXITSTATUS(e.status), 42);
        EXPECT_NE(e.msg().find("helper-stdout"), std::string::npos);
        EXPECT_NE(e.msg().find("helper-stderr"), std::string::npos);
    }
    EXPECT_EQ(readFile(root / "output"), record());
}

TEST_F(GitSourceMaterializerTest, helper_signal_termination_is_a_failure)
{
    helper("signal");
    try {
        GitSourceMaterializer(config).materialize(source, root / "output");
        FAIL() << "helper signal termination was accepted";
    } catch (ExecError & e) {
        ASSERT_TRUE(WIFSIGNALED(e.status));
        EXPECT_EQ(WTERMSIG(e.status), SIGTERM);
        EXPECT_NE(e.msg().find("helper-terminated"), std::string::npos);
    }
    EXPECT_FALSE(std::filesystem::exists(root / "output"));
}

TEST_F(GitSourceMaterializerTest, diagnostics_are_bounded_but_the_pipe_is_fully_drained)
{
    helper("verbose-fail");
    try {
        GitSourceMaterializer(config).materialize(source, root / "output");
        FAIL() << "helper failure was accepted";
    } catch (ExecError & e) {
        EXPECT_EQ(WEXITSTATUS(e.status), 43);
        EXPECT_NE(e.msg().find("last 64 KiB"), std::string::npos);
        EXPECT_NE(e.msg().find("last-error-from-helper"), std::string::npos);
        EXPECT_EQ(e.msg().find("beginning-that-should-be-truncated"), std::string::npos);
        EXPECT_LT(e.msg().size(), 66 * 1024);
    }
}

TEST_F(GitSourceMaterializerTest, missing_executable_fails_without_fallback)
{
    config.program = (root / "missing-executable").string();
    EXPECT_THROW(GitSourceMaterializer(config).materialize(source, root / "output"), ExecError);
    EXPECT_FALSE(std::filesystem::exists(root / "output"));
}
#endif

#ifndef _WIN32
TEST_F(GitSourceMaterializerTest, cleanup_is_idempotent_and_root_only)
{
    auto destination = root / "output";
    GitSourceMaterializer runner(config);
    runner.materialize(source, destination);
    runner.cleanup(destination);
    EXPECT_FALSE(std::filesystem::exists(destination));
    EXPECT_NO_THROW(runner.cleanup(destination));
}

TEST_F(GitSourceMaterializerTest, cleanup_delegates_directory_and_dangling_symlink_removal)
{
    auto destination = root / "output";
    helper("directory");
    GitSourceMaterializer runner(config);
    runner.materialize(source, destination);
    runner.cleanup(destination); // Nix must not inspect the FIFO inside.
    std::filesystem::create_symlink("missing", destination);
    runner.cleanup(destination);
    EXPECT_EQ(std::filesystem::symlink_status(destination).type(), std::filesystem::file_type::not_found);
}

TEST_F(GitSourceMaterializerTest, cleanup_failure_and_false_success_preserve_output)
{
    auto destination = root / "output";
    writeFile(destination, "keep");
    for (auto mode : {"cleanup-fail", "cleanup-noop"}) {
        helper(mode);
        config.cleanupProgram = config.program.get();
        EXPECT_THROW(GitSourceMaterializer(config).cleanup(destination), Error);
        EXPECT_EQ(readFile(destination), "keep");
    }
}

TEST_F(GitSourceMaterializerTest, cleanup_configuration_is_required_and_snapshotted)
{
    auto destination = root / "output";
    writeFile(destination, "keep");
    GitSourceMaterializer runner(config);
    config.cleanupProgram = "relative";
    EXPECT_THROW(GitSourceMaterializer{config}, Error);
    EXPECT_NO_THROW(runner.cleanup(destination));
    config.cleanupProgram = "";
    EXPECT_THROW(GitSourceMaterializer{config}, Error);
}
#endif

} // namespace nix
