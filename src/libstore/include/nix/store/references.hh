#pragma once
///@file

#include "nix/util/hash.hh"

#include <set>

namespace nix {

/**
 * Finds which of a set of hash parts occur in a byte stream. Besides
 * 32-character Nix base-32 store hashes, it finds 40- and 64-character
 * lowercase hex Git object IDs: the hash parts of Git source paths
 * (`/nix/git/<oid>`), so outputs that embed one reference it.
 */
class RefScanSink : public Sink
{
    StringSet hashes;
    /** Git object IDs, searched separately with the hex alphabet. */
    StringSet hexHashes;
    /** The distinct lengths in `hexHashes`. */
    std::set<size_t> hexLengths;
    /** The longest hash looked for: how much of a fragment to carry over. */
    size_t maxLength;
    StringSet seen;

    std::string tail;

    void search(std::string_view s);

public:

    RefScanSink(StringSet && hashes);

    StringSet & getResult()
    {
        return seen;
    }

    void operator()(std::string_view data) override;
};

struct RewritingSink : Sink
{
    const StringMap rewrites;
    std::string::size_type maxRewriteSize;
    std::string prev;
    Sink & nextSink;
    uint64_t pos = 0;

    std::vector<uint64_t> matches;

    RewritingSink(const std::string & from, const std::string & to, Sink & nextSink);
    RewritingSink(const StringMap & rewrites, Sink & nextSink);

    void operator()(std::string_view data) override;

    void flush();
};

struct HashModuloSink : AbstractHashSink
{
    HashSink hashSink;
    RewritingSink rewritingSink;

    HashModuloSink(HashAlgorithm ha, const std::string & modulus);

    void operator()(std::string_view data) override;

    HashResult finish() override;
};

} // namespace nix
