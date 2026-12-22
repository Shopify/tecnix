#include "nix/store/git-source-recipe.hh"
#include "nix/store/store-dir-config.hh"
#include "nix/util/base-n.hh"
#include "nix/util/strings.hh"

namespace nix {

static Hash parseObjectId(std::string_view hex, std::string_view whence)
{
    if (hex.size() != 40 && hex.size() != 64)
        throw Error("Git source recipe '%s' has an invalid object ID '%s'", whence, hex);
    return Hash::parseNonSRIUnprefixed(hex, hex.size() == 40 ? HashAlgorithm::SHA1 : HashAlgorithm::SHA256);
}

std::optional<GitSourceRecipe> GitSourceRecipe::fromSource(const GitObjectSource & source)
{
    switch (source.origin) {
    case GitObjectSource::Origin::Committed:
        return std::nullopt;
    case GitObjectSource::Origin::Filtered:
        if (!source.filterBase || source.filterBase->algo != source.oid.algo)
            throw Error("filtered Git source '%s' has no valid base tree", source.oid.gitRev());
        return GitSourceRecipe{.base = *source.filterBase, .filter = source.filterText};
    case GitObjectSource::Origin::Snapshot:
        return GitSourceRecipe{};
    }
    unreachable();
}

std::string GitSourceRecipe::to_string(const StoreDirConfig & store, const StorePath & path) const
{
    assert(path.isGit());
    std::string res;
    res += "StorePath: " + store.printStorePath(path) + "\n";
    res += "GitObject: " + std::string(path.hashPart()) + "\n";
    if (!base) {
        res += "GitSnapshot: 1\n";
        return res;
    }
    res += "GitBase: " + base->gitRev() + "\n";
    res += "GitFilter: " + base64::encode(std::span(reinterpret_cast<const std::byte *>(filter.data()), filter.size()))
           + "\n";
    return res;
}

std::pair<StorePath, GitSourceRecipe>
GitSourceRecipe::parse(const StoreDirConfig & store, std::string_view text, std::string_view whence)
{
    std::optional<StorePath> path;
    std::optional<Hash> object, base;
    std::optional<std::string> filter;
    bool snapshot = false;
    for (auto & line : tokenizeString<std::vector<std::string>>(text, "\n")) {
        auto colon = line.find(": ");
        if (colon == std::string::npos)
            throw Error("Git source recipe '%s' is corrupt: expecting ': '", whence);
        auto name = line.substr(0, colon), value = line.substr(colon + 2);
        if (name == "StorePath")
            path = store.parseStorePath(value);
        else if (name == "GitObject")
            object = parseObjectId(value, whence);
        else if (name == "GitBase")
            base = parseObjectId(value, whence);
        else if (name == "GitFilter")
            filter = base64::decode(value);
        else if (name == "GitSnapshot")
            snapshot = value == "1";
        // Unknown fields are ignored, as in `.narinfo`.
    }
    if (!path || !object || (!snapshot && (!base || !filter)) || (snapshot && (base || filter)))
        throw Error("Git source recipe '%s' is incomplete", whence);
    if (!path->isGit() || path->hashPart() != object->gitRev())
        throw Error("Git source recipe '%s' does not describe the Git source path it names", whence);
    if (snapshot)
        return {*path, GitSourceRecipe{}};
    if (base->algo != object->algo)
        throw Error("Git source recipe '%s' mixes object ID algorithms", whence);
    return {*path, GitSourceRecipe{.base = *base, .filter = *filter}};
}

} // namespace nix
