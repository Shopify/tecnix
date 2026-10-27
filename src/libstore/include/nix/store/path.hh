#pragma once
///@file

#include <string_view>

#include "nix/util/types.hh"
#include "nix/util/json-impls.hh"
#include "nix/util/json-non-null.hh"

namespace nix {

struct Hash;

/**
 * Check whether a name is a valid store path name.
 *
 * @throws BadStorePathName if the name is invalid. The message is of the format "name %s is not valid, for this
 * specific reason".
 */
void checkName(std::string_view name);

/**
 * \ref StorePath "Store path" is the fundamental reference type of Nix.
 * A store paths refers to a Store object.
 *
 * See store/store-path.html for more information on a
 * conceptual level.
 */
class StorePath
{
    std::string baseName;
    /**
     * Git source paths live in the Git source directory (the store
     * directory's sibling `git`, e.g. `/nix/git`), not in the store. Their
     * base name is the bare hex object ID (`/nix/git/<oid>`). The kind is explicit and never
     * inferred from a base name.
     */
    bool git = false;

    struct GitTag
    {};

    StorePath(GitTag, std::string baseName);

public:

    /** The name() of every Git source path; not part of its base name. */
    constexpr static std::string_view gitName = "git";

    /** Whether `baseName` is a Git source base name: 40 or 64 lowercase hex digits. */
    static bool isGitBaseName(std::string_view baseName) noexcept;

    /** The Git source path of a SHA-1/SHA-256 blob or tree ID. */
    static StorePath fromGitObject(const Hash & oid);

    /** Parse `<40|64 lowercase hex>` as a Git source path. */
    static StorePath parseGitBaseName(std::string_view baseName);

    /**
     * Parse a base name of either kind. Unambiguous: a store base name has
     * `-` at index `HashLen`, a Git source base name is hex there.
     */
    static StorePath fromBaseName(std::string_view baseName);

    bool isGit() const noexcept
    {
        return git;
    }

    /**
     * Size of the hash part of store paths, in base-32 characters.
     */
    constexpr static size_t HashLen = 32; // i.e. 160 bits

    constexpr static size_t MaxPathLen = 211;

    StorePath() = delete;

    /** @throws BadStorePath */
    StorePath(std::string_view baseName);

    /** @throws BadStorePath */
    StorePath(const Hash & hash, std::string_view name);

    std::string_view to_string() const noexcept
    {
        return baseName;
    }

    bool operator==(const StorePath & other) const noexcept = default;
    auto operator<=>(const StorePath & other) const noexcept = default;

    /**
     * Check whether a file name ends with the extension for derivations.
     */
    bool isDerivation() const noexcept;

    /**
     * Throw an exception if `isDerivation` is false.
     */
    void requireDerivation() const;

    std::string_view name() const
    {
        return git ? gitName : std::string_view(baseName).substr(HashLen + 1);
    }

    /** For Git source paths, the hex object ID. */
    std::string_view hashPart() const
    {
        return std::string_view(baseName).substr(0, git ? baseName.size() : HashLen);
    }

    static StorePath dummy;

    static StorePath random(std::string_view name);
};

typedef std::set<StorePath> StorePathSet;
typedef std::vector<StorePath> StorePaths;

/**
 * The file extension of \ref nix::Derivation derivations when serialized
 * into store objects.
 */
constexpr std::string_view drvExtension = ".drv";

template<>
struct json_avoids_null<StorePath> : std::true_type
{};

} // namespace nix

namespace std {

template<>
struct hash<nix::StorePath>
{
    std::size_t operator()(const nix::StorePath & path) const noexcept
    {
        return *(std::size_t *) path.to_string().data();
    }
};

} // namespace std

namespace nix {

inline std::size_t hash_value(const StorePath & path)
{
    return std::hash<StorePath>{}(path);
}

} // namespace nix

JSON_IMPL(nix::StorePath)
