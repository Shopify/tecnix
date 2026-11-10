#include "nix/expr/tecnix/source-filter.hh"
#include "nix/fetchers/filtering-source-accessor.hh"
#include "nix/util/configuration.hh"
#include "nix/util/experimental-features.hh"
#include "nix/util/git.hh"
#include "nix/util/sync.hh"

#include <cctype>
#include <cstring>
#include <map>

namespace nix::tecnix {

// ============================================================================
// wildmatch: a port of Git's wildmatch.c (WM_PATHNAME optional, no WM_CASEFOLD)
// ============================================================================

namespace {

enum : int { WM_MATCH = 0, WM_NOMATCH = 1, WM_ABORT_ALL = -1, WM_ABORT_TO_STARSTAR = -2 };

bool matchClass(std::string_view cls, unsigned char c)
{
    if (cls == "alnum")
        return std::isalnum(c);
    if (cls == "alpha")
        return std::isalpha(c);
    if (cls == "blank")
        return c == ' ' || c == '\t';
    if (cls == "cntrl")
        return std::iscntrl(c);
    if (cls == "digit")
        return std::isdigit(c);
    if (cls == "graph")
        return std::isgraph(c);
    if (cls == "lower")
        return std::islower(c);
    if (cls == "print")
        return std::isprint(c);
    if (cls == "punct")
        return std::ispunct(c);
    if (cls == "space")
        return std::isspace(c);
    if (cls == "upper")
        return std::isupper(c);
    if (cls == "xdigit")
        return std::isxdigit(c);
    return false;
}

bool isKnownClass(std::string_view cls)
{
    for (auto known :
         {"alnum", "alpha", "blank", "cntrl", "digit", "graph", "lower", "print", "punct", "space", "upper", "xdigit"})
        if (cls == known)
            return true;
    return false;
}

/* `p` and `text` are NUL-terminated; `pstart` is the start of the pattern. */
int dowild(const unsigned char * p, const unsigned char * text, const unsigned char * pstart, bool pathname)
{
    unsigned char p_ch;
    for (; (p_ch = *p) != '\0'; text++, p++) {
        unsigned char t_ch = *text;
        if (t_ch == '\0' && p_ch != '*')
            return WM_ABORT_ALL;
        switch (p_ch) {
        case '\\':
            /* Literal match with the following character. */
            p_ch = *++p;
            [[fallthrough]];
        default:
            if (t_ch != p_ch)
                return WM_NOMATCH;
            continue;
        case '?':
            if (pathname && t_ch == '/')
                return WM_NOMATCH;
            continue;
        case '*': {
            bool matchSlash;
            if (*++p == '*') {
                const unsigned char * prev_p = p - 2;
                while (*++p == '*') {
                }
                if (!pathname)
                    matchSlash = true;
                else if (
                    (prev_p < pstart || *prev_p == '/') && (*p == '\0' || *p == '/' || (p[0] == '\\' && p[1] == '/'))) {
                    // A double star as a whole path component may also match
                    // zero directories, e.g. "a/<double star>/b" matches "a/b".
                    if (p[0] == '/' && dowild(p + 1, text, pstart, pathname) == WM_MATCH)
                        return WM_MATCH;
                    matchSlash = true;
                } else
                    matchSlash = false; /* `**` elsewhere behaves like `*`. */
            } else
                matchSlash = !pathname;
            if (*p == '\0') {
                /* Trailing `*` matches the rest, unless it would cross a slash. */
                if (!matchSlash && std::strchr(reinterpret_cast<const char *>(text), '/'))
                    return WM_NOMATCH;
                return WM_MATCH;
            } else if (!matchSlash && *p == '/') {
                /* A single `*` followed by `/` matches up to the next slash. */
                auto slash =
                    reinterpret_cast<const unsigned char *>(std::strchr(reinterpret_cast<const char *>(text), '/'));
                if (!slash)
                    return WM_NOMATCH;
                text = slash;
                break; /* The slash is consumed by the loop increment. */
            }
            while (true) {
                if (t_ch == '\0')
                    break;
                int matched = dowild(p, text, pstart, pathname);
                if (matched != WM_NOMATCH) {
                    if (!matchSlash || matched != WM_ABORT_TO_STARSTAR)
                        return matched;
                } else if (!matchSlash && t_ch == '/')
                    return WM_ABORT_TO_STARSTAR;
                t_ch = *++text;
            }
            return WM_ABORT_ALL;
        }
        case '[': {
            p_ch = *++p;
            if (p_ch == '^')
                p_ch = '!';
            bool negated = p_ch == '!';
            if (negated)
                p_ch = *++p;
            unsigned char prev_ch = 0;
            bool matched = false;
            do {
                if (!p_ch)
                    return WM_ABORT_ALL;
                if (p_ch == '\\') {
                    p_ch = *++p;
                    if (!p_ch)
                        return WM_ABORT_ALL;
                    if (t_ch == p_ch)
                        matched = true;
                } else if (p_ch == '-' && prev_ch && p[1] && p[1] != ']') {
                    p_ch = *++p;
                    if (p_ch == '\\') {
                        p_ch = *++p;
                        if (!p_ch)
                            return WM_ABORT_ALL;
                    }
                    if (t_ch <= p_ch && t_ch >= prev_ch)
                        matched = true;
                    p_ch = 0; /* Resets prev_ch after a range. */
                } else if (p_ch == '[' && p[1] == ':') {
                    const unsigned char * s = p + 2;
                    const unsigned char * e = s;
                    while (*e && *e != ']')
                        e++;
                    if (!*e)
                        return WM_ABORT_ALL;
                    if (e - s < 1 || e[-1] != ':') {
                        /* Not a class: a literal '['. */
                        if (t_ch == '[')
                            matched = true;
                    } else {
                        std::string_view cls(reinterpret_cast<const char *>(s), e - s - 1);
                        if (!isKnownClass(cls))
                            return WM_ABORT_ALL; /* Malformed class name. */
                        if (matchClass(cls, t_ch))
                            matched = true;
                        p = e;
                        p_ch = 0;
                    }
                } else if (t_ch == p_ch)
                    matched = true;
            } while (prev_ch = p_ch, (p_ch = *++p) != ']');
            if (matched == negated || (pathname && t_ch == '/'))
                return WM_NOMATCH;
            continue;
        }
        }
    }
    return *text ? WM_NOMATCH : WM_MATCH;
}

} // namespace

bool wildmatch(std::string_view pattern, std::string_view text, bool pathname)
{
    std::string p(pattern), t(text);
    auto pp = reinterpret_cast<const unsigned char *>(p.c_str());
    return dowild(pp, reinterpret_cast<const unsigned char *>(t.c_str()), pp, pathname) == WM_MATCH;
}

// ============================================================================
// GitIgnore
// ============================================================================

GitIgnore::GitIgnore(const std::vector<std::string> & lines)
{
    for (auto & line : lines) {
        if (line.find_first_of("\n\r") != std::string::npos)
            throw Error("tecnixSource ignore patterns must not contain newlines: '%s'", line);
        normalized += line;
        normalized += '\n';

        std::string s = line;
        if (s.empty() || s[0] == '#')
            continue;
        /* Trailing spaces are ignored unless escaped with a backslash. */
        while (!s.empty() && s.back() == ' ' && !(s.size() >= 2 && s[s.size() - 2] == '\\'))
            s.pop_back();
        if (s.empty())
            continue;

        Pattern pat;
        if (s[0] == '!') {
            pat.negated = true;
            s.erase(0, 1);
        } else if (s.starts_with("\\!") || s.starts_with("\\#"))
            s.erase(0, 1);
        if (s.size() > 1 && s.back() == '/') {
            pat.dirOnly = true;
            s.pop_back();
        }
        if (s.empty() || s == "/")
            continue;
        pat.anchored = s.find('/') != std::string::npos;
        if (s[0] == '/')
            s.erase(0, 1);
        pat.glob = std::move(s);
        patterns.push_back(std::move(pat));
    }
}

bool GitIgnore::isIgnored(std::string_view relPath, bool isDir) const
{
    auto slash = relPath.rfind('/');
    auto baseName = slash == std::string_view::npos ? relPath : relPath.substr(slash + 1);
    /* The last matching pattern decides. */
    for (auto it = patterns.rbegin(); it != patterns.rend(); ++it) {
        if (it->dirOnly && !isDir)
            continue;
        if (it->anchored ? wildmatch(it->glob, relPath, true) : wildmatch(it->glob, baseName, false))
            return !it->negated;
    }
    return false;
}

Hash GitIgnore::id(HashAlgorithm algo) const
{
    HashSink sink(algo);
    sink(fmt("blob %d", normalized.size()));
    sink(std::string_view("\0", 1));
    sink(normalized);
    return sink.finish().hash;
}

// ============================================================================
// Filtered trees
// ============================================================================

namespace {

struct TreeWalk
{
    SourceAccessor & repo;
    const GitIgnore & ignore;
    HashAlgorithm algo;
    ExperimentalFeatureSettings xp;
    std::vector<std::pair<Hash, std::string>> newTrees;
    bool unavailable = false;

    std::optional<Hash> identity(const CanonPath & path)
    {
        auto source = repo.getGitObject(path);
        if (!source) {
            unavailable = true;
            return std::nullopt;
        }
        return source->oid;
    }

    struct Result
    {
        bool changed = false;
        bool empty = false;
        /** Set when changed; otherwise resolved by the parent if it needs it. */
        std::optional<Hash> oid;
    };

    Result walk(const CanonPath & path, const std::string & rel)
    {
        git::Tree tree;
        std::vector<std::pair<std::string, git::Mode>> files;
        std::vector<std::string> unchangedDirs;
        bool changed = false;

        for (auto & [name, type] : repo.readDirectory(path)) {
            if (unavailable)
                return {};
            auto childPath = path / name;
            auto childRel = rel.empty() ? name : rel + "/" + name;
            auto st = repo.lstat(childPath);
            bool isDir = st.type == SourceAccessor::tDirectory;
            if (ignore.isIgnored(childRel, isDir)) {
                changed = true;
                continue;
            }
            if (isDir) {
                auto sub = walk(childPath, childRel);
                if (unavailable)
                    return {};
                if (sub.empty) {
                    changed = true;
                    continue;
                }
                if (sub.changed) {
                    changed = true;
                    tree.insert_or_assign(name + "/", git::TreeEntry{.mode = git::Mode::Directory, .hash = *sub.oid});
                } else
                    unchangedDirs.push_back(name);
            } else
                files.emplace_back(
                    name,
                    st.type == SourceAccessor::tSymlink ? git::Mode::Symlink
                    : st.isExecutable                   ? git::Mode::Executable
                                                        : git::Mode::Regular);
        }

        if (tree.empty() && files.empty() && unchangedDirs.empty())
            return {.changed = true, .empty = true};
        if (!changed)
            return {.changed = false};

        /* Rewritten: every kept child needs its identity. */
        for (auto & name : unchangedDirs) {
            auto oid = identity(path / name);
            if (!oid)
                return {};
            tree.insert_or_assign(name + "/", git::TreeEntry{.mode = git::Mode::Directory, .hash = *oid});
        }
        for (auto & [name, mode] : files) {
            auto oid = identity(path / name);
            if (!oid)
                return {};
            tree.insert_or_assign(name, git::TreeEntry{.mode = mode, .hash = *oid});
        }
        StringSink object;
        git::dumpTree(tree, object, xp);
        auto oid = hashString(algo, object.s);
        newTrees.emplace_back(oid, object.s.substr(object.s.find('\0') + 1));
        return {.changed = true, .oid = oid};
    }
};

} // namespace

std::optional<FilteredTree> computeFilteredTree(SourceAccessor & repo, const CanonPath & base, const GitIgnore & ignore)
{
    auto baseSource = repo.getGitObject(base);
    if (!baseSource)
        return std::nullopt;
    TreeWalk walk{.repo = repo, .ignore = ignore, .algo = baseSource->oid.algo};
    walk.xp.experimentalFeatures = {Xp::GitHashing};
    auto result = walk.walk(base, "");
    if (walk.unavailable)
        return std::nullopt;
    if (!result.changed)
        return FilteredTree{.oid = baseSource->oid};
    if (result.empty) {
        /* Everything excluded: the empty tree. */
        StringSink object;
        git::dumpTree({}, object, walk.xp);
        auto oid = hashString(walk.algo, object.s);
        return FilteredTree{.oid = oid, .changed = true, .newTrees = {{oid, ""}}};
    }
    return FilteredTree{.oid = *result.oid, .changed = true, .newTrees = std::move(walk.newTrees)};
}

// ============================================================================
// The filtered view
// ============================================================================

namespace {

struct GitIgnoreFilterAccessor : FilteringSourceAccessor
{
    GitIgnore ignore;
    std::optional<Hash> filteredOid;
    std::optional<std::filesystem::path> gitLocation;
    std::string filterId;
    Sync<std::map<CanonPath, bool>> excludedMemo, hasKeptMemo;

    GitIgnoreFilterAccessor(
        const SourcePath & base,
        GitIgnore ignore_,
        std::optional<Hash> filteredOid,
        std::optional<std::filesystem::path> gitLocation)
        : FilteringSourceAccessor(
              base,
              [](const CanonPath & path) {
                  return RestrictedPathError("'%s' is excluded by the builtins.tecnixSource ignore patterns", path);
              })
        , ignore(std::move(ignore_))
        , filteredOid(std::move(filteredOid))
        , gitLocation(std::move(gitLocation))
        , filterId(ignore.id(HashAlgorithm::SHA1).gitRev())
    {
    }

    bool isDirectory(const CanonPath & path)
    {
        auto st = next->maybeLstat(prefix / path);
        return st && st->type == tDirectory;
    }

    /* Matched by a pattern, itself or via an ancestor (Git never looks
       inside an excluded directory). */
    bool excluded(const CanonPath & path)
    {
        if (path.isRoot())
            return false;
        if (auto cached = get(*excludedMemo.lock(), path))
            return *cached;
        auto parent = path.parent();
        bool result = (parent && excluded(*parent)) || ignore.isIgnored(path.rel(), isDirectory(path));
        excludedMemo.lock()->insert_or_assign(path, result);
        return result;
    }

    /* Something below the (non-excluded) directory is kept. */
    bool hasKept(const CanonPath & dir)
    {
        if (auto cached = get(*hasKeptMemo.lock(), dir))
            return *cached;
        bool result = false;
        for (auto & [name, _] : next->readDirectory(prefix / dir)) {
            auto child = dir / name;
            if (!excluded(child) && (!isDirectory(child) || hasKept(child))) {
                result = true;
                break;
            }
        }
        hasKeptMemo.lock()->insert_or_assign(dir, result);
        return result;
    }

    /* Kept: not excluded, and for a directory something below it is kept
       (Git trees have no empty directories). */
    bool isAllowed(const CanonPath & path) override
    {
        if (path.isRoot())
            return true;
        return !excluded(path) && (!isDirectory(path) || hasKept(path));
    }

    std::pair<CanonPath, std::optional<std::string>> getFingerprint(const CanonPath & path) override
    {
        if (!path.isRoot())
            return {path, std::nullopt};
        if (filteredOid)
            return {path, "git:" + filteredOid->gitRev() + ";filtered"};
        auto [subpath, base] = next->getFingerprint(prefix);
        if (!base)
            return {path, std::nullopt};
        return {path, *base + ";" + subpath.abs() + ";tecnix-ignore:" + filterId};
    }

    std::optional<GitObjectSource> getGitObject(const CanonPath & path) override
    {
        if (!path.isRoot() || !filteredOid || !gitLocation)
            return std::nullopt;
        auto base = next->getGitObject(prefix);
        if (!base)
            return std::nullopt;
        // Unchanged: the base's own identity and origin. Over a snapshot the
        // result depends on uncommitted bytes too.
        if (base->oid == *filteredOid || base->origin == GitObjectSource::Origin::Snapshot)
            return GitObjectSource{.oid = *filteredOid, .origin = base->origin};
        return GitObjectSource{
            .oid = *filteredOid,
            .origin = GitObjectSource::Origin::Filtered,
            .filterBase = base->oid,
            .filterText = ignore.text(),
        };
    }

    std::optional<std::filesystem::path> getSourceLocation(const CanonPath & path) override
    {
        if (path.isRoot())
            return gitLocation;
        return std::nullopt;
    }
};

} // namespace

ref<SourceAccessor> makeGitIgnoreFilterAccessor(
    const SourcePath & base,
    GitIgnore ignore,
    std::optional<Hash> filteredOid,
    std::optional<std::filesystem::path> gitLocation)
{
    return make_ref<GitIgnoreFilterAccessor>(base, std::move(ignore), std::move(filteredOid), std::move(gitLocation));
}

} // namespace nix::tecnix
