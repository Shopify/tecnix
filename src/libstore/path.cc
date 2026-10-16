#include <algorithm>
#include <nlohmann/json.hpp>

#include "nix/store/store-dir-config.hh"
#include "nix/util/hash.hh"
#include "nix/util/json-utils.hh"

namespace nix {

void checkName(std::string_view name)
{
    if (name.empty())
        throw BadStorePathName("name must not be empty");
    if (name.size() > StorePath::MaxPathLen)
        throw BadStorePathName("name '%s' must be no longer than %d characters", name, StorePath::MaxPathLen);
    // See nameRegexStr for the definition
    if (name[0] == '.') {
        // check against "." and "..", followed by end or dash
        if (name.size() == 1)
            throw BadStorePathName("name '%s' is not valid", name);
        if (name[1] == '-')
            throw BadStorePathName(
                "name '%s' is not valid: first dash-separated component must not be '%s'", name, ".");
        if (name[1] == '.') {
            if (name.size() == 2)
                throw BadStorePathName("name '%s' is not valid", name);
            if (name[2] == '-')
                throw BadStorePathName(
                    "name '%s' is not valid: first dash-separated component must not be '%s'", name, "..");
        }
    }
    for (auto c : name)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '+' || c == '-'
              || c == '.' || c == '_' || c == '?' || c == '='))
            throw BadStorePathName("name '%s' contains illegal character '%s'", name, c);
}

static void checkPathName(std::string_view path, std::string_view name)
{
    try {
        checkName(name);
    } catch (BadStorePathName & e) {
        throw BadStorePath("path '%s' is not a valid store path: %s", path, Uncolored(e.message()));
    }
}

StorePath::StorePath(std::string_view _baseName)
    : baseName(_baseName)
{
    if (baseName.size() < HashLen + 1)
        throw BadStorePath("'%s' is too short to be a valid store path", baseName);
    for (auto c : hashPart())
        if (c == 'e' || c == 'o' || c == 'u' || c == 't' || !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')))
            throw BadStorePath("store path '%s' contains illegal base-32 character '%s'", baseName, c);
    checkPathName(baseName, name());
}

StorePath::StorePath(const Hash & hash, std::string_view _name)
    : baseName((hash.to_string(HashFormat::Nix32, false) + "-").append(std::string(_name)))
{
    checkPathName(baseName, name());
}

StorePath::StorePath(GitTag, std::string baseName)
    : baseName(std::move(baseName))
    , git(true)
{
}

StorePath StorePath::fromGitObject(const Hash & oid)
{
    if (oid.algo != HashAlgorithm::SHA1 && oid.algo != HashAlgorithm::SHA256)
        throw BadStorePath("Git source paths require a SHA-1 or SHA-256 object ID");
    return StorePath(GitTag{}, oid.to_string(HashFormat::Base16, false) + std::string(gitSuffix));
}

StorePath StorePath::parseGitBaseName(std::string_view baseName)
{
    if (!baseName.ends_with(gitSuffix))
        throw BadStorePath("'%s' is not a Git source path: missing '%s' suffix", baseName, gitSuffix);
    auto oid = baseName.substr(0, baseName.size() - gitSuffix.size());
    if ((oid.size() != 40 && oid.size() != 64)
        || !std::ranges::all_of(oid, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
        throw BadStorePath("'%s' is not a Git source path: expected a full lowercase hex object ID", baseName);
    return StorePath(GitTag{}, std::string(baseName));
}

StorePath StorePath::fromBaseName(std::string_view baseName)
{
    if (baseName.ends_with(gitSuffix) && baseName.size() > HashLen && baseName[HashLen] != '-')
        return parseGitBaseName(baseName);
    return StorePath(baseName);
}

bool StorePath::isDerivation() const noexcept
{
    return hasSuffix(name(), drvExtension);
}

void StorePath::requireDerivation() const
{
    if (!isDerivation())
        throw FormatError("store path '%s' is not a valid derivation path", to_string());
}

StorePath StorePath::dummy("ffffffffffffffffffffffffffffffff-x");

StorePath StorePath::random(std::string_view name)
{
    return StorePath(Hash::random(HashAlgorithm::SHA1), name);
}

} // namespace nix

namespace nlohmann {

using namespace nix;

StorePath adl_serializer<StorePath>::from_json(const json & json)
{
    return StorePath::fromBaseName(getString(json));
}

void adl_serializer<StorePath>::to_json(json & json, const StorePath & storePath)
{
    json = storePath.to_string();
}

} // namespace nlohmann
