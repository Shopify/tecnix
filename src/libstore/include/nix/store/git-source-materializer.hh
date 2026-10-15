#pragma once
///@file

#include "nix/util/configuration.hh"
#include "nix/util/source-accessor.hh"

namespace nix {

/** Separate from client-forwarded Settings: these belong to the daemon. */
struct GitSourceMaterializerSettings : Config
{
    Setting<std::string> program{
        this,
        "",
        "git-source-materializer",
        R"(
          Absolute executable used by the daemon to materialize raw Git trees or
          blobs. Invoked directly as `executable object-id destination`, without
          a shell or PATH lookup. Empty disables Git source materialization.

          This executable is trusted: Nix does not hash or recursively inspect
          its output. It must return only when the destination is ready and
          immutable, and reject objects other than trees or blobs. Standalone
          blobs are regular files, regardless of their original Git entry mode.

          Client overrides, including those of trusted clients, are ignored.
          This is preparatory configuration; store registration and the daemon
          import operation are not implemented yet.
        )"};

    Setting<std::string> gitDir{
        this,
        "",
        "git-source-materializer-git-dir",
        R"(
          Absolute Git object database directory for the daemon's trusted Git
          source materializer. Passed as GIT_DIR in a fresh environment, never
          taken from a client request. The executable must arrange any runtime
          dependencies it needs; the daemon's environment is not inherited.

          For now the client repository must have the same normalized absolute
          spelling. Cross-host repository identity negotiation is not supported.
          Client overrides, including those of trusted clients, are ignored.
        )"};

    /** Includes aliases and extra-* forms, before any client trust decision. */
    bool isDaemonOnlySetting(std::string_view name) const;
};

extern GitSourceMaterializerSettings gitSourceMaterializerSettings;

/**
 * Immutable snapshot of daemon-owned configuration. Not a store import API:
 * the caller must own the path lock, temporary root, destination and cleanup.
 * This class neither registers validity nor removes failed output (which may
 * be a mount). Do not connect it to imports before those pieces are ready.
 */
class GitSourceMaterializer
{
    const std::filesystem::path program;
    const std::filesystem::path gitDir;

public:
    explicit GitSourceMaterializer(const GitSourceMaterializerSettings & settings);

    /**
     * No executable or helper environment is accepted on a request. The
     * destination is chosen by the daemon, not a client-supplied path. It must
     * be absent, absolute, normalized and under a daemon-controlled parent.
     * The helper runs synchronously with empty stdin and a neutral cwd.
     * Only the destination root is stat'ed; content is never walked or hashed.
     */
    void materialize(const GitObjectSource & source, const std::filesystem::path & destination) const;
};

} // namespace nix
