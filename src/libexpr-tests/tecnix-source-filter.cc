#include <gtest/gtest.h>

#include "nix/expr/tecnix/source-filter.hh"

namespace nix::tecnix {

// Cases from Git's t3070-wildmatch.sh. The implementation was also checked
// against real `git` on random trees and pattern sets (ignored file sets and
// `git write-tree` of what `git add` keeps).
TEST(TecnixSourceFilter, wildmatch_agrees_with_git)
{
    struct Case
    {
        const char * pattern;
        const char * text;
        bool pathname;
        bool expected;
    };

    for (auto & c : std::initializer_list<Case>{
             {"foo", "foo", true, true},
             {"???", "foo", true, true},
             {"*f", "foo", true, false},
             {"*ob*a*r*", "foobar", true, true},
             {"foo\\*", "foo*", true, true},
             {"foo\\*bar", "foobar", true, false},
             {"**[!te]", "ten", true, true},
             {"t[!a-g]n", "ton", true, true},
             {"t[^a-g]n", "ton", true, true},
             {"a[]-]b", "a]b", true, true},
             {"a[]-]b", "aab", true, false},
             {"foo*bar", "foo/baz/bar", true, false},
             {"foo**bar", "foo/baz/bar", true, false},
             {"foo/**/bar", "foo/bar", true, true},
             {"foo/**/bar", "foo/b/a/z/bar", true, true},
             {"foo?bar", "foo/bar", true, false},
             {"foo[/]bar", "foo/bar", true, false},
             {"**/foo", "foo", true, true},
             {"**/foo", "bar/baz/foo", true, true},
             {"*/foo", "bar/baz/foo", true, false},
             {"**/bar/*", "deep/foo/bar/baz", true, true},
             {"**/bar/**", "deep/foo/bar/", true, true},
             {"*/bar/**", "deep/foo/bar/baz/x", true, false},
             {"[[:digit:][:upper:][:space:]]", "A", true, true},
             {"[[:digit:][:upper:][:space:]]", "a", true, false},
             {"*.c", "mozilla-sha1/sha1.c", false, true},
             {"*.c", "mozilla-sha1/sha1.c", true, false},
             {"*/*/*", "foo/bb/aa/rr", true, false},
             {"**/**/**", "foo/bb/aa/rr", true, true},
         })
        EXPECT_EQ(wildmatch(c.pattern, c.text, c.pathname), c.expected)
            << c.pattern << " vs " << c.text << " (pathname " << c.pathname << ")";
}

TEST(TecnixSourceFilter, gitignore_semantics)
{
    GitIgnore ignore({
        "# a comment",
        "",
        "*.test.nix",
        "!keep.test.nix",
        "/docs/",
        "build/",
        "src/**/gen",
        "\\#literal",
        "trailing   ",
    });
    EXPECT_EQ(
        ignore.text(),
        "# a comment\n\n*.test.nix\n!keep.test.nix\n/docs/\nbuild/\nsrc/**/gen\n\\#literal\ntrailing   \n");
    // Unanchored patterns match base names at any depth.
    EXPECT_TRUE(ignore.isIgnored("a.test.nix", false));
    EXPECT_TRUE(ignore.isIgnored("x/y/a.test.nix", false));
    EXPECT_FALSE(ignore.isIgnored("x/keep.test.nix", false)); // The last matching pattern decides.
    // A leading slash anchors to the filter root; a trailing slash means directories only.
    EXPECT_TRUE(ignore.isIgnored("docs", true));
    EXPECT_FALSE(ignore.isIgnored("docs", false));
    EXPECT_FALSE(ignore.isIgnored("x/docs", true));
    EXPECT_TRUE(ignore.isIgnored("x/build", true));
    EXPECT_FALSE(ignore.isIgnored("x/build", false));
    EXPECT_TRUE(ignore.isIgnored("src/gen", false));
    EXPECT_TRUE(ignore.isIgnored("src/a/b/gen", true));
    EXPECT_FALSE(ignore.isIgnored("x/src/gen", false));
    EXPECT_TRUE(ignore.isIgnored("#literal", false));
    EXPECT_TRUE(ignore.isIgnored("trailing", false)); // Unescaped trailing spaces are ignored.
    EXPECT_FALSE(ignore.empty());
    EXPECT_TRUE(GitIgnore({"# only a comment", ""}).empty());
    EXPECT_THROW(GitIgnore({"a\nb"}), Error);
    EXPECT_THROW(GitIgnore({"a\r"}), Error);
}

TEST(TecnixSourceFilter, filter_identity_is_the_git_blob_of_the_normalized_text)
{
    // printf '*.test.nix\n!keep.test.nix\n/docs/\n' | git hash-object --stdin
    EXPECT_EQ(
        GitIgnore({"*.test.nix", "!keep.test.nix", "/docs/"}).id(HashAlgorithm::SHA1).gitRev(),
        "c25d17e8ee43ee91407a57b8b0f317157cb0d689");
    EXPECT_EQ(GitIgnore({}).id(HashAlgorithm::SHA1).gitRev(), "e69de29bb2d1d6434b8b29ae775ad8c2e48c5391");
}

// A recipe stores the normalized text; rebuilding or reproducing a filtered
// tree reads the rules back from it, blank lines included.
TEST(TecnixSourceFilter, rules_read_back_from_their_text_keep_blank_lines)
{
    for (auto & lines : std::vector<std::vector<std::string>>{
             {"", "*.log"},
             {"*.log", "", "/docs/"},
             {"*.log", ""},
             {"", "", ""},
             {""},
             {},
         }) {
        GitIgnore ignore(lines);
        auto read = GitIgnore::fromText(ignore.text());
        EXPECT_EQ(read.text(), ignore.text());
        EXPECT_EQ(read.id(HashAlgorithm::SHA1), ignore.id(HashAlgorithm::SHA1));
    }
    EXPECT_EQ(GitIgnore::fromText("\n*.log\n").text(), "\n*.log\n");
    EXPECT_TRUE(GitIgnore::fromText("\n*.log\n").isIgnored("a.log", false));
    // A last line with no terminator is no normalized text: callers refuse it.
    EXPECT_EQ(GitIgnore::fromText("*.log").text(), "*.log\n");
    EXPECT_THROW(GitIgnore::fromText("a\r\n"), Error);
}

} // namespace nix::tecnix
