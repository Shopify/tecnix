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
          immutable, retain any objects/resources it needs until cleanup, and
          reject objects other than trees or blobs. Standalone blobs are regular
          files, regardless of their original Git entry mode.

          The PoC import RPC requires a trusted daemon client. A repository path
          and object ID are not repository-level authorization.

          Client overrides, including those of trusted clients, are ignored.
          Requires git-source-cleanup as well. The helper must create the
          destination safely without following a pre-existing symlink.
        )"};

    Setting<std::string> cleanupProgram{
        this,
        "",
        "git-source-cleanup",
        R"(
          Absolute daemon-owned executable for unmounting and deleting Git source
          materializations. Invoked directly as `executable destination`, with
          empty stdin, cwd /, and only the configured GIT_DIR in its environment.

          It must be idempotent, handle partial/absent destinations, stop any
          writers/detached workers, release mounts/resources, and return only
          when the destination is absent and cannot reappear from old work.
          Used for failed imports, retries, repair and garbage collection.
          Nix never recursively removes helper output. A failed cleanup leaves
          a durable marker for retry. Client overrides are always ignored.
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
 * This class does not register validity. Cleanup is delegated to a separate
 * trusted executable, never to native recursive removal.
 */
class GitSourceMaterializer
{
    const std::filesystem::path program;
    const std::filesystem::path cleanupProgram;
    const std::filesystem::path gitDir;

public:
    explicit GitSourceMaterializer(const GitSourceMaterializerSettings & settings);

    /** Validate repository agreement even on a cache hit. */
    void validateSource(const GitObjectSource & source) const;

    /** Root-only checks; symlinks (including dangling ones) count as occupied. */
    static bool destinationExists(const std::filesystem::path & destination);
    static void checkReady(const std::filesystem::path & destination);

    /** Delegate all unmount/removal, then require absence of the destination root. */
    void cleanup(const std::filesystem::path & destination) const;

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
