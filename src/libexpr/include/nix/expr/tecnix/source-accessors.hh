#pragma once
///@file

#include "nix/expr/eval.hh"

namespace nix {

void configureTectonixContext(EvalState & state, std::string gitDir, std::string rev, std::string checkoutPath);
ref<GitRepo> getWorldRepo(const EvalState & state);
const std::string & requireTectonixGitSha(const EvalState & state);
ref<SourceAccessor> getWorldGitAccessor(const EvalState & state);
Hash getWorldTreeSha(const EvalState & state, std::string_view worldPath);
bool isTectonixSourceAvailable(const EvalState & state);
const std::set<std::string> & getTectonixSparseCheckoutRoots(const EvalState & state);
const std::map<std::string, EvalState::ZoneDirtyInfo> & getTectonixDirtyZones(const EvalState & state);
const std::string & getManifestContent(const EvalState & state);
const nlohmann::json & getManifestJson(const EvalState & state);
StorePath getLegacyTectonixZoneStorePath(EvalState & state, std::string_view zonePath);
ref<SourceAccessor> getTecnixRepoAccessor(EvalState & state);
/**
 * `.meta/manifest.json` as the Tecnix repo accessor serves it (the view that
 * also fingerprints Tecnix dependencies), parsed once per evaluation. The
 * read records nothing: callers record the part of the manifest they observe.
 */
const nlohmann::json & getTecnixManifestJson(EvalState & state);
/** `.meta/manifest.json`'s bytes from the Tecnix repo accessor, recording nothing. */
std::string readTecnixManifestUnrecorded(EvalState & state);

/**
 * The World-relative path of `path`, if it denotes a World path: a path of
 * the Tecnix repository accessor, one below its mount (`world-repo`), or a
 * physical path below the checkout. nullopt otherwise.
 */
std::optional<CanonPath> getTecnixRepoRelPath(EvalState & state, const SourcePath & path);

/**
 * In a Worldtree workspace: store a Git object (a blob's bytes, or a tree payload
 * without header) where Worldtree's object index serves it, returning its ID.
 * Empty outside Worldtree.
 */
std::function<Hash(bool isTree, std::string_view body)> getWorldtreeObjectWriter(const EvalState & state);

/** Route physical checkout paths through the pinned, dirty-checked Git accessor. */
ref<SourceAccessor> makeGitSourceRootAccessor(EvalState & state, ref<SourceAccessor> next);

/** Resolve a checkout's HEAD to a commit SHA (throws if it has none). */
std::string resolveCheckoutHeadRev(const std::string & checkoutPath);
StorePath mountTecnixRepoAccessor(EvalState & state);
std::string getTecnixRepoPath(EvalState & state, std::string_view repoRelPath);

} // namespace nix
