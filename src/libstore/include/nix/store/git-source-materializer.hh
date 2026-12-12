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

          The PoC import RPC requires a trusted daemon client. An object ID is
          not repository-level authorization.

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
          empty stdin, cwd /, and no environment except the optional
          configured GIT_DIR.

          It must be idempotent, handle partial/absent destinations, stop any
          writers/detached workers, release mounts/resources, and return only
          when the destination is absent and cannot reappear from old work.
          Used for failed imports, retries, repair and garbage collection.
          Nix never recursively removes helper output. A failed cleanup leaves
          a durable marker for retry. Client overrides are always ignored.
        )"};

    Setting<bool> external{
        this,
        false,
        "git-source-dir-external",
        R"(
          Treat the Git source directory (`/nix/git`, beside the store) as
          provided externally, e.g. a lazy Worldtree mount of every Git object by
          ID. Imports then call no materializer: a source is recorded when
          `/nix/git/<oid>` already exists, and GC only drops the record, never
          deleting or unmounting anything. Only a trusted client can have such
          a path recorded. The helpers are not required.
          Client overrides, including those of trusted clients, are ignored.
        )"};

    Setting<std::string> worldtree{
        this,
        "",
        "git-source-worldtree",
        R"(
          Absolute path of a Worldtree mount (a workspace root). The Git source
          directory (`/nix/git`, beside the store) is then a symlink to
          `<path>/tecnix/objects`, which the store creates or retargets at
          startup, and is treated as external (see `git-source-dir-external`).

          Git source paths are never fetched from substituters. A missing
          `/nix/git/<oid>` is looked up in Worldtree, which fetches that one
          object on demand, and is recorded if it exists, for a trusted client
          only: knowing an object ID does not let an untrusted client read what
          Worldtree serves this daemon. Client overrides, including those of
          trusted clients, are ignored.
        )"};

    Setting<std::string> worldtreeSocket{
        this,
        "",
        "git-source-worldtree-socket",
        R"(
          Control socket of the Worldtree daemon serving `git-source-worldtree`.
          With it, the store reproduces Git source paths that Worldtree does not
          have from their recipes (a base tree and gitignore text, published by
          binary caches): it computes the filtered tree from `/nix/git/<base>`,
          stores the rewritten tree objects in Worldtree, and records the path
          only if the result is exactly the requested object ID. Client
          overrides, including those of trusted clients, are ignored.
        )"};

    Setting<uint64_t> worldtreeWorkspace{
        this,
        0,
        "git-source-worldtree-workspace",
        R"(
          The Worldtree workspace whose object store receives reproduced tree
          objects: the one mounted at `git-source-worldtree`. Client overrides,
          including those of trusted clients, are ignored.
        )"};

    Setting<bool> fetches{
        this,
        false,
        "git-source-materializer-fetches",
        R"(
          The materializer can make any committed Git object on request, for
          example by fetching it from a Git server (`git-source-fetch-materialize`
          does). Then:

          - Nix verifies the Git object ID of everything the materializer makes
            before recording it, since the bytes may come from the network;
          - substitution and copies ask the materializer for Git source paths
            they need, as they ask an external provider;
          - a filtered tree (`builtins.tecnixSource`), which no Git server has,
            is rebuilt from its recipe: Nix imports its base tree, applies the
            filter to it and records the result only if its ID is the one the
            recipe names.

          Requires `git-source-materializer` and `git-source-cleanup`. Client
          overrides, including those of trusted clients, are ignored.
        )"};

    Setting<std::string> gitDir{
        this,
        "",
        "git-source-materializer-git-dir",
        R"(
          Optional absolute directory passed to the daemon's helpers as GIT_DIR.
          Import requests carry only an object ID, never a repository, and Nix
          never reads this directory itself. Helpers resolve objects from their
          own trusted source (a Git object database, worldtree, etc.) and must
          arrange their runtime dependencies; the daemon's environment is not
          inherited. Client overrides, including trusted clients', are ignored.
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
