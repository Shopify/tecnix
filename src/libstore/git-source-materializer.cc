#include "nix/store/git-source-materializer.hh"
#include "nix/util/args.hh"
#include "nix/util/config-impl.hh"
#include "nix/util/config-global.hh"
#include "nix/util/abstract-setting-to-json.hh"
#include "nix/util/processes.hh"
#include "nix/util/serialise.hh"

namespace nix {

GitSourceMaterializerSettings gitSourceMaterializerSettings;
static GlobalConfig::Register rGitSourceMaterializerSettings(&gitSourceMaterializerSettings);

bool GitSourceMaterializerSettings::isDaemonOnlySetting(std::string_view name) const
{
    if (name.starts_with("extra-"))
        name.remove_prefix(6);
    for (auto * setting : {&program, &gitDir})
        if (name == setting->name || setting->aliases.contains(std::string(name)))
            return true;
    return false;
}

static std::filesystem::path absolutePath(std::string_view path, std::string_view description)
{
    if (path.find('\0') != path.npos || !std::filesystem::path(path).is_absolute())
        throw Error("%s must be an absolute path without NUL bytes", description);
    // Strip trailing separators too, so libgit2's /repo.git/ matches /repo.git.
    auto normalized = std::filesystem::path(path).lexically_normal();
    while (normalized != normalized.root_path() && normalized.filename().empty())
        normalized = normalized.parent_path();
    return normalized;
}

GitSourceMaterializer::GitSourceMaterializer(const GitSourceMaterializerSettings & settings)
    : program(absolutePath(settings.program.get(), "git-source-materializer"))
    , gitDir(absolutePath(settings.gitDir.get(), "git-source-materializer-git-dir"))
{
    if (program == program.root_path() || gitDir == gitDir.root_path())
        throw Error("Git source materializer executable and Git directory must not be the filesystem root");
}

#ifndef _WIN32
namespace {

static std::filesystem::file_type destinationType(const std::filesystem::path & path)
{
    std::error_code ec;
    auto status = std::filesystem::symlink_status(path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory)
        throw SystemError(ec, "checking Git source destination '%s'", path.string());
    return status.type();
}

/** Bound diagnostic memory without stopping pipe drainage (or blocking a child). */
struct DiagnosticTail : Sink
{
    static constexpr size_t limit = 64 * 1024;
    std::string text;
    bool truncated = false;

    void operator()(std::string_view data) override
    {
        if (data.size() >= limit) {
            truncated |= !text.empty() || data.size() > limit;
            text.assign(data.substr(data.size() - limit));
        } else {
            if (text.size() + data.size() > limit) {
                text.erase(0, text.size() + data.size() - limit);
                truncated = true;
            }
            text.append(data);
        }
    }
};

} // namespace
#endif

void GitSourceMaterializer::materialize(const GitObjectSource & source, const std::filesystem::path & destination) const
{
#ifdef _WIN32
    throw Unsupported("Git source materialization is not supported on Windows");
#else
    // Compare spellings only: never walk a client-selected repository, nor use
    // it as the helper's GIT_DIR. Repository aliases require future negotiation.
    if (absolutePath(source.gitDir.native(), "client Git directory") != gitDir)
        throw Error("Git source repository does not match the daemon-configured Git directory");
    if (source.oid.algo != HashAlgorithm::SHA1 && source.oid.algo != HashAlgorithm::SHA256)
        throw Error("Git source materialization requires a SHA-1 or SHA-256 object ID");

    auto normalized = absolutePath(destination.native(), "Git source destination");
    if (normalized == normalized.root_path() || normalized != destination)
        throw Error("Git source destination must be a normalized non-root path");
    // symlink_status, not exists(): dangling symlinks are occupied too.
    if (destinationType(destination) != std::filesystem::file_type::not_found)
        throw Error("Git source destination '%s' already exists", destination.string());

    DiagnosticTail diagnostics;
    try {
        runProgram2({
            .program = program,
            .lookupPath = false,
            .args = {source.oid.to_string(HashFormat::Base16, false), destination.native()},
            .chdir = "/",
            .environment = OsStringMap{{"GIT_DIR", gitDir.native()}},
            .input = std::string{},
            .standardOut = &diagnostics,
            .mergeStderrToStdout = true,
        });
    } catch (ExecError & e) {
        throw ExecError(
            e.status,
            "Git source materializer '%s' %s for object '%s'%s\n%s",
            program.string(),
            statusToString(e.status),
            source.oid.to_string(HashFormat::Base16, false),
            diagnostics.truncated ? " (last 64 KiB of output)" : "",
            diagnostics.text);
    }

    // Check only readiness of the root, not the object bytes or entry modes.
    // Trees retain their own modes; a root blob must be a regular file.
    auto type = destinationType(destination);
    if (type != std::filesystem::file_type::regular && type != std::filesystem::file_type::directory)
        throw Error("Git source materializer did not create a regular file or directory at '%s'", destination.string());
#endif
}

} // namespace nix
