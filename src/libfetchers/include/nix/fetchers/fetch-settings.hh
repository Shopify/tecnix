#pragma once
///@file

#include "nix/util/types.hh"
#include "nix/util/configuration.hh"
#include "nix/util/ref.hh"
#include "nix/util/sync.hh"

#include <map>
#include <limits>

#include <sys/types.h>

namespace nix {

struct GitRepo;
struct SrcToStore;

} // namespace nix

namespace nix::fetchers {

struct Cache;

struct Settings : public Config
{
    Settings();

    Setting<StringMap> accessTokens{
        this,
        {},
        "access-tokens",
        R"(
          Access tokens used to access protected GitHub, GitLab, or
          other locations requiring token-based authentication.

          Access tokens are specified as a string made up of
          space-separated `host=token` values.  The specific token
          used is selected by matching the `host` portion against the
          "host" specification of the input. The `host` portion may
          contain a path element which matches against the prefix
          URL for the input. (eg: `github.com/org=token`). The actual use
          of the `token` value is determined by the type of resource
          being accessed:

          * Github: the token value is the OAUTH-TOKEN string obtained
            as the Personal Access Token from the Github server (see
            https://docs.github.com/en/developers/apps/building-oauth-apps/authorizing-oauth-apps).

          * Gitlab: the token value is either the OAuth2 token or the
            Personal Access Token (these are different types tokens
            for gitlab, see
            https://docs.gitlab.com/12.10/ee/api/README.html#authentication).
            The `token` value should be `type:tokenstring` where
            `type` is either `OAuth2` or `PAT` to indicate which type
            of token is being specified.

          Example `~/.config/nix/nix.conf`:

          ```
          access-tokens = github.com=23ac...b289 gitlab.mycompany.com=PAT:A123Bp_Cd..EfG gitlab.com=OAuth2:1jklw3jk
          ```

          Example `~/code/flake.nix`:

          ```nix
          input.foo = {
            type = "gitlab";
            host = "gitlab.mycompany.com";
            owner = "mycompany";
            repo = "pro";
          };
          ```

          This example specifies three tokens, one each for accessing
          github.com, gitlab.mycompany.com, and gitlab.com.

          The `input.foo` uses the "gitlab" fetcher, which might
          requires specifying the token type along with the token
          value.
          )"};

    Setting<bool> gitSourceImports{
        this,
        false,
        "git-source-imports",
        R"(
          Address source paths by existing raw Git tree/blob IDs instead of NAR
          hashes. Requires the `git-source-imports` experimental feature (which
          implies `git-hashing`). Without this setting, that feature still lets
          the store hold and substitute Git source paths others produced, while
          evaluation imports paths ordinarily. Dirty sources are
          snapshotted into Git objects of their current bytes where the Git source
          provider can serve them: the repository, or the Worldtree workspace.
          Failing to write them there is an error, never an ordinary import, which
          would make the same source a different derivation on another machine.
          Filtered imports (`builtins.path` with
          `filter`, `builtins.filterSource`), `sha256`, `recursive = false` and
          NAR-hash requests are ordinary store paths.

          Materialization requires a store with `addGitSource` support and a
          trusted daemon-configured materializer; clients cannot supply a helper.
          Object identities come only from `git-source-object-resolver`; no local
          Git object database is required.
        )"};

    Setting<Strings> gitSourceRoots{
        this,
        {},
        "git-source-roots",
        R"(
          Absolute directories whose sources `git-source-imports` addresses by
          Git object ID (as `/nix/git/<oid>`). Required in that mode; there
          is no default. A path is inside a root if its location (after resolving
          symlinks) is within one: physical paths by path, Tecnix World paths by
          their checkout or Worldtree view. Inside a root, plain imports are Git
          objects (dirty ones snapshotted); filtered, `sha256`, flat and NAR-hash
          requests are ordinary store paths. Everything outside the roots,
          including all fetcher results, uses ordinary Nix imports.
        )"};

    Setting<std::string> gitSourceObjectResolver{
        this,
        "",
        "git-source-object-resolver",
        R"(
          Absolute path of the executable that `git-source-imports` uses to
          resolve source identities. Required in that mode. It is run directly as
          `executable <commit> <path>`, where `path` is relative to the repository
          root and empty for the root tree. Its cwd is the configured checkout, or
          `/` when there is none, and stdin is empty. Git discovery variables
          (`GIT_DIR`, `GIT_WORK_TREE`, `GIT_COMMON_DIR`, `GIT_INDEX_FILE`) are
          removed from its environment.

          It must print exactly one full lowercase SHA-1 or SHA-256 blob or tree
          ID, optionally followed by a newline, and fail for missing paths and
          gitlinks. Tecnix trusts the result and never hashes the source. For
          example, run `git rev-parse --verify --quiet "$1:$2"` in the checkout
          and refuse IDs whose `git cat-file -t` is not `blob` or `tree`. A
          worldtree checkout's `git` answers both without a local object
          database.
        )"};

    Setting<bool> allowDirty{this, true, "allow-dirty", "Whether to allow dirty Git/Mercurial trees."};

    Setting<bool> warnDirty{this, true, "warn-dirty", "Whether to warn about dirty Git/Mercurial trees."};

    Setting<bool> allowDirtyLocks{
        this,
        false,
        "allow-dirty-locks",
        R"(
          Whether to allow dirty inputs (such as dirty Git workdirs)
          to be locked via their NAR hash. This is generally bad
          practice since Nix has no way to obtain such inputs if they
          are subsequently modified. Therefore lock files with dirty
          locks should generally only be used for local testing, and
          should not be pushed to other users.
        )"};

    Setting<bool> trustTarballsFromGitForges{
        this,
        true,
        "trust-tarballs-from-git-forges",
        R"(
          If enabled (the default), Nix considers tarballs from
          GitHub and similar Git forges to be locked if a Git revision
          is specified,
          e.g. `github:NixOS/patchelf/7c2f768bf9601268a4e71c2ebe91e2011918a70f`.
          This requires Nix to trust that the provider returns the
          correct contents for the specified Git revision.

          If disabled, such tarballs are only considered locked if a
          `narHash` attribute is specified,
          e.g. `github:NixOS/patchelf/7c2f768bf9601268a4e71c2ebe91e2011918a70f?narHash=sha256-PPXqKY2hJng4DBVE0I4xshv/vGLUskL7jl53roB8UdU%3D`.
        )"};

    Setting<std::string> flakeRegistry{
        this,
        "https://install.determinate.systems/flake-registry/stable/flake-registry.json",
        "flake-registry",
        R"(
          Path or URI of the global flake registry.

          When empty, disables the global flake registry.
        )"};

    Setting<bool> nix219Compat{
        this,
        false,
        "nix-219-compat",
        R"(
          If enabled, Nix will generate lock files that are compatible with Nix 2.19.
          In particular, Nix will use `git archive` rather than `libgit2` to copy Git inputs.
          The resulting locks may not be compatible with Nix >= 2.20.
        )"};

    Setting<unsigned int> tarballTtl{
        this,
        60 * 60,
        "tarball-ttl",
        R"(
          The number of seconds a downloaded tarball is considered fresh. If
          the cached tarball is stale, Nix checks whether it is still up
          to date using the ETag header. Nix downloads a new version if
          the ETag header is unsupported, or the cached ETag doesn't match.

          Setting the TTL to `0` forces Nix to always check if the tarball is
          up to date.

          Nix caches tarballs in `$XDG_CACHE_HOME/nix/tarballs`.

          Files fetched via `NIX_PATH`, `fetchGit`, `fetchMercurial`,
          `fetchTarball`, and `fetchurl` respect this TTL.
        )"};

    ref<Cache> getCache() const;

    ref<GitRepo> getTarballCache() const;

    /**
     * In-memory cache for calls to fetchToStore(); maps source paths to their store
     * paths / hashes.
     */
    static ref<SrcToStore> createSrcToStore();

    const ref<SrcToStore> srcToStore = createSrcToStore();


private:
    mutable Sync<std::shared_ptr<Cache>> _cache;

    mutable Sync<std::shared_ptr<GitRepo>> _tarballCache;
};

} // namespace nix::fetchers

namespace nix {

/**
 * @todo Get rid of global setttings variables
 */
extern fetchers::Settings fetchSettings;

} // namespace nix
