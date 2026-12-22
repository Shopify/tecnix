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
    for (const AbstractSetting * setting : std::initializer_list<const AbstractSetting *>{
             &program,
             &cleanupProgram,
             &gitDir,
             &fetches,
             &external,
             &worldtree,
             &worldtreeSocket,
             &worldtreeWorkspace})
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
    , cleanupProgram(absolutePath(settings.cleanupProgram.get(), "git-source-cleanup"))
    , gitDir(
          settings.gitDir.get().empty() ? std::filesystem::path{}
                                        : absolutePath(settings.gitDir.get(), "git-source-materializer-git-dir"))
{
    if (program == program.root_path() || cleanupProgram == cleanupProgram.root_path()
        || (!gitDir.empty() && gitDir == gitDir.root_path()))
        throw Error("Git source executables and Git directory must not be the filesystem root");
}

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

void GitSourceMaterializer::validateSource(const GitObjectSource & source) const
{
    // Requests carry no repository: the daemon's helpers resolve object IDs
    // from their own object source (e.g. a worldtree or Git object database).
    if (source.oid.algo != HashAlgorithm::SHA1 && source.oid.algo != HashAlgorithm::SHA256)
        throw Error("Git source materialization requires a SHA-1 or SHA-256 object ID");
}

static void validateDestination(const std::filesystem::path & destination)
{
    auto normalized = absolutePath(destination.string(), "Git source destination");
    if (normalized == normalized.root_path() || normalized != destination)
        throw Error("Git source destination must be a normalized non-root path");
}

bool GitSourceMaterializer::destinationExists(const std::filesystem::path & destination)
{
    validateDestination(destination);
    return destinationType(destination) != std::filesystem::file_type::not_found;
}

void GitSourceMaterializer::checkReady(const std::filesystem::path & destination)
{
    validateDestination(destination);
    auto type = destinationType(destination);
    if (type != std::filesystem::file_type::regular && type != std::filesystem::file_type::directory)
        throw Error("Git source materializer did not create a regular file or directory at '%s'", destination.string());
}

static void
runGitSourceHelper(const std::filesystem::path & program, const std::filesystem::path & gitDir, const Strings & args)
{
#ifdef _WIN32
    throw Unsupported("Git source materialization is not supported on Windows");
#else
    DiagnosticTail diagnostics;
    try {
        runProgram2({
            .program = program,
            .lookupPath = false,
            .args = args,
            .chdir = "/",
            .environment = gitDir.empty() ? OsStringMap{} : OsStringMap{{"GIT_DIR", gitDir.native()}},
            .input = std::string{},
            .standardOut = &diagnostics,
            .mergeStderrToStdout = true,
        });
    } catch (ExecError & e) {
        throw ExecError(
            e.status,
            "Git source helper '%s' %s%s\n%s",
            program.string(),
            statusToString(e.status),
            diagnostics.truncated ? " (last 64 KiB of output)" : "",
            diagnostics.text);
    }

#endif
}

void GitSourceMaterializer::materialize(const GitObjectSource & source, const std::filesystem::path & destination) const
{
    validateSource(source);
    if (destinationExists(destination))
        throw Error("Git source destination '%s' already exists", destination.string());
    runGitSourceHelper(program, gitDir, {source.oid.to_string(HashFormat::Base16, false), destination.string()});
    checkReady(destination);
}

void GitSourceMaterializer::cleanup(const std::filesystem::path & destination) const
{
    validateDestination(destination);
    // Invoke even if the root is absent: the helper may still own resources.
    runGitSourceHelper(cleanupProgram, gitDir, {destination.string()});
    if (destinationExists(destination))
        throw Error("Git source cleanup did not remove '%s'", destination.string());
}

} // namespace nix
