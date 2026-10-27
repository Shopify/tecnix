#include "nix/store/references.hh"
#include "nix/store/path.hh"
#include "nix/util/hash.hh"
#include "nix/util/base-nix-32.hh"

#include <map>
#include <cstdlib>
#include <mutex>
#include <algorithm>

namespace nix {

static constexpr auto refLength = StorePath::HashLen;

static bool isGitObjectId(std::string_view s)
{
    return (s.size() == 40 || s.size() == 64)
           && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

static bool isLowerHex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

RefScanSink::RefScanSink(StringSet && hashes_)
    : maxLength(refLength)
{
    for (auto & h : hashes_) {
        if (isGitObjectId(h)) {
            hexLengths.insert(h.size());
            maxLength = std::max(maxLength, h.size());
            hexHashes.insert(h);
        } else
            hashes.insert(h);
    }
}

/* Find every window of `len` characters that all satisfy `valid` and are in
   `hashes`, skipping past invalid characters like a Boyer-Moore bad-character rule. */
template<typename Valid>
static void searchWindows(std::string_view s, size_t len, Valid valid, StringSet & hashes, StringSet & seen)
{
    for (size_t i = 0; i + len <= s.size();) {
        int j;
        bool match = true;
        for (j = len - 1; j >= 0; --j)
            if (!valid(s[i + j])) {
                i += j + 1;
                match = false;
                break;
            }
        if (!match)
            continue;
        std::string ref(s.substr(i, len));
        if (hashes.erase(ref)) {
            debug("found reference to '%1%' at offset '%2%'", ref, i);
            seen.insert(ref);
        }
        ++i;
    }
}

void RefScanSink::search(std::string_view s)
{
    if (!hashes.empty())
        searchWindows(s, refLength, [](char c) { return BaseNix32::lookupReverse(c).has_value(); }, hashes, seen);
    for (auto len : hexLengths)
        if (!hexHashes.empty())
            searchWindows(s, len, isLowerHex, hexHashes, seen);
}

void RefScanSink::operator()(std::string_view data)
{
    /* It's possible that a reference spans the previous and current
       fragment, so search in the concatenation of the tail of the
       previous fragment and the start of the current fragment. */
    auto s = tail;
    auto tailLen = std::min(data.size(), maxLength);
    s.append(data.data(), tailLen);
    search(s);

    search(data);

    auto rest = maxLength - tailLen;
    if (rest < tail.size())
        tail = tail.substr(tail.size() - rest);
    tail.append(data.data() + data.size() - tailLen, tailLen);
}

RewritingSink::RewritingSink(const std::string & from, const std::string & to, Sink & nextSink)
    : RewritingSink({{from, to}}, nextSink)
{
}

RewritingSink::RewritingSink(const StringMap & rewrites, Sink & nextSink)
    : rewrites(rewrites)
    , nextSink(nextSink)
{
    std::string::size_type maxRewriteSize = 0;
    for (auto & [from, to] : rewrites) {
        assert(from.size() == to.size());
        maxRewriteSize = std::max(maxRewriteSize, from.size());
    }
    this->maxRewriteSize = maxRewriteSize;
}

void RewritingSink::operator()(std::string_view data)
{
    std::string s(prev);
    s.append(data);

    s = rewriteStrings(s, rewrites);

    prev = s.size() < maxRewriteSize ? s
           : maxRewriteSize == 0     ? ""
                                     : std::string(s, s.size() - maxRewriteSize + 1, maxRewriteSize - 1);

    auto consumed = s.size() - prev.size();

    pos += consumed;

    if (consumed)
        nextSink(s.substr(0, consumed));
}

void RewritingSink::flush()
{
    if (prev.empty())
        return;
    pos += prev.size();
    nextSink(prev);
    prev.clear();
}

HashModuloSink::HashModuloSink(HashAlgorithm ha, const std::string & modulus)
    : hashSink(ha)
    , rewritingSink(modulus, std::string(modulus.size(), 0), hashSink)
{
}

void HashModuloSink::operator()(std::string_view data)
{
    rewritingSink(data);
}

HashResult HashModuloSink::finish()
{
    rewritingSink.flush();

    /* Hash the positions of the self-references. This ensures that a
       NAR with self-references and a NAR with some of the
       self-references already zeroed out do not produce a hash
       collision. FIXME: proof. */
    for (auto & pos : rewritingSink.matches)
        hashSink(fmt("|%d", pos));

    auto h = hashSink.finish();
    return {.hash = h.hash, .numBytesDigested = rewritingSink.pos};
}

} // namespace nix
