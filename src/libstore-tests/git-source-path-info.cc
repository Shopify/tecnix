#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "nix/store/nar-info.hh"
#include "nix/store/store-api.hh"
#include "nix/store/worker-protocol.hh"
#include "nix/store/worker-protocol-impl.hh"
#include "nix/store/serve-protocol.hh"
#include "nix/store/serve-protocol-impl.hh"

namespace nix {

class GitSourcePathInfoTest : public ::testing::Test
{
protected:
    std::string storeDir = "/nix/store";
    StoreDirConfig store{storeDir};
    std::set<ExperimentalFeature> previousFeatures;

    void SetUp() override
    {
        previousFeatures = experimentalFeatureSettings.experimentalFeatures.get();
        auto enabled = previousFeatures;
        enabled.insert(Xp::GitHashing);
        experimentalFeatureSettings.experimentalFeatures = enabled;
    }

    void TearDown() override
    {
        experimentalFeatureSettings.experimentalFeatures = previousFeatures;
    }

    ValidPathInfo gitInfo(HashAlgorithm algo = HashAlgorithm::SHA1)
    {
        return ValidPathInfo::makeGitSource(store, "source", hashString(algo, "object identity"));
    }

    ValidPathInfo narInfo()
    {
        return ValidPathInfo{gitInfo().path, UnkeyedValidPathInfo{store, hashString(HashAlgorithm::SHA256, "NAR")}};
    }
};

TEST_F(GitSourcePathInfoTest, legacyHashEncodingUnchanged)
{
    auto info = narInfo();
    auto expected = info.requireNarHash();
    EXPECT_EQ(info.databaseHash(), expected.to_string(HashFormat::Base16, true));
    info.setDatabaseHash(expected.to_string(HashFormat::Nix32, true));
    EXPECT_EQ(info.requireNarHash(), expected);
    EXPECT_THROW(info.requireGitSourceHash(), Error);
}

TEST_F(GitSourcePathInfoTest, legacyGitCAWithNarMetadataIsStillNarBacked)
{
    auto info = gitInfo();
    info.narHash = hashString(HashAlgorithm::SHA256, "real NAR");
    info.narSize = 100;
    auto encoded = info.databaseHash();
    EXPECT_TRUE(encoded.starts_with("sha256:"));
    info.setDatabaseHash(encoded);
    EXPECT_TRUE(info.narHash.has_value());
    EXPECT_NO_THROW(info.fingerprint(store));
}

TEST_F(GitSourcePathInfoTest, taggedSha1AndSha256RoundTrip)
{
    for (auto algo : {HashAlgorithm::SHA1, HashAlgorithm::SHA256}) {
        auto info = gitInfo(algo);
        auto encoded = "git:" + info.ca->hash.to_string(HashFormat::Base16, true);
        EXPECT_EQ(info.databaseHash(), encoded);
        EXPECT_FALSE(info.narHash.has_value());
        EXPECT_EQ(info.narSize, 0u);
        auto decoded = narInfo();
        decoded.path = info.path;
        decoded.ca = info.ca;
        decoded.setDatabaseHash(encoded);
        EXPECT_FALSE(decoded.narHash.has_value());
        EXPECT_EQ(decoded.requireGitSourceHash(), info.ca->hash);
        EXPECT_NO_THROW(decoded.validateGitSource(store));
    }
}

TEST_F(GitSourcePathInfoTest, rejectsMalformedAndNonCanonicalTags)
{
    auto info = gitInfo();
    for (auto encoded : {
             std::string("git:"),
             std::string("git:sha1:abc"),
             std::string("git:sha1:") + std::string(40, 'A'),
             "git:" + info.ca->hash.to_string(HashFormat::Nix32, true),
             "git:" + info.ca->hash.to_string(HashFormat::SRI, true),
             std::string("git:md5:") + std::string(32, '0'),
             std::string("git:sha512:") + std::string(128, '0'),
         }) {
        SCOPED_TRACE(encoded);
        EXPECT_THROW(info.setDatabaseHash(encoded), Error);
    }
}

TEST_F(GitSourcePathInfoTest, rejectsMissingOrNonGitContentAddress)
{
    auto info = gitInfo();
    auto encoded = info.databaseHash();
    info.ca.reset();
    EXPECT_THROW(info.setDatabaseHash(encoded), Error);
    EXPECT_THROW(info.databaseHash(), Error);
    info.ca = ContentAddress{
        .method = ContentAddressMethod::Raw::NixArchive, .hash = hashString(HashAlgorithm::SHA256, "NAR")};
    EXPECT_THROW(info.setDatabaseHash(encoded), Error);
}

TEST_F(GitSourcePathInfoTest, rejectsMismatchedObjectAndAlgorithm)
{
    auto info = gitInfo();
    EXPECT_THROW(
        info.setDatabaseHash("git:" + hashString(HashAlgorithm::SHA1, "different").to_string(HashFormat::Base16, true)),
        Error);
    EXPECT_THROW(info.setDatabaseHash(gitInfo(HashAlgorithm::SHA256).databaseHash()), Error);
}

TEST_F(GitSourcePathInfoTest, failedDecodeDoesNotEraseExistingNarMetadata)
{
    auto info = narInfo();
    auto oldHash = info.narHash;
    EXPECT_THROW(info.setDatabaseHash(gitInfo().databaseHash()), Error);
    EXPECT_EQ(info.narHash, oldHash);
}

TEST_F(GitSourcePathInfoTest, rejectsNarSizeReferencesAndDeriver)
{
    auto pristine = gitInfo();
    auto encoded = pristine.databaseHash();
    for (int field = 0; field != 3; ++field) {
        auto info = pristine;
        if (field == 0)
            info.narSize = 1;
        else if (field == 1)
            info.references.insert(narInfo().path);
        else
            info.deriver = StorePath("g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-drv.drv");
        EXPECT_THROW(info.databaseHash(), Error);
        EXPECT_THROW(info.setDatabaseHash(encoded), Error);
    }
}

TEST_F(GitSourcePathInfoTest, rejectsNarSignaturesAndUltimateFlag)
{
    auto info = gitInfo();
    auto encoded = info.databaseHash();
    info.sigs.insert(Signature{.keyName = "key", .sig = std::string(64, '\0')});
    EXPECT_THROW(info.databaseHash(), Error);
    EXPECT_THROW(info.setDatabaseHash(encoded), Error);
    info.sigs.clear();
    info.ultimate = true;
    EXPECT_THROW(info.databaseHash(), Error);
    EXPECT_THROW(info.setDatabaseHash(encoded), Error);
}

TEST_F(GitSourcePathInfoTest, validatesStorePathAndStoreDirectory)
{
    auto info = gitInfo();
    info.path = gitInfo(HashAlgorithm::SHA256).path;
    EXPECT_THROW(info.validateGitSource(store), Error);
    info = gitInfo();
    info.storeDir = "/other/store";
    EXPECT_THROW(info.validateGitSource(store), Error);
    // The name is not part of a Git source path; only the object ID is.
    EXPECT_EQ(ValidPathInfo::makeGitSource(store, "source.drv", info.ca->hash).path, info.path);
    info = gitInfo();
    info.path = StorePath::dummy; // A /nix/store path cannot hold a Git-only record.
    EXPECT_THROW(info.validateGitSource(store), Error);
}

TEST_F(GitSourcePathInfoTest, gitSourcePathsLiveBesideTheStore)
{
    auto oid = hashString(HashAlgorithm::SHA1, "object");
    auto hex = oid.to_string(HashFormat::Base16, false);
    auto path = StorePath::fromGitObject(oid);
    EXPECT_TRUE(path.isGit());
    EXPECT_EQ(path.name(), "nixgit");
    EXPECT_EQ(path.hashPart(), hex);
    EXPECT_FALSE(path.isDerivation());
    EXPECT_EQ(store.gitSourceDir(), "/nix/git");
    auto printed = store.printStorePath(path);
    EXPECT_EQ(printed, "/nix/git/" + hex + "-nixgit");
    EXPECT_EQ(store.parseStorePath(printed), path);
    EXPECT_EQ(store.maybeParseStorePath(printed), path);
    EXPECT_EQ(StorePath::parseGitBaseName(hex + "-nixgit"), path);
    // String context and JSON carry base names; the kind must survive.
    EXPECT_EQ(StorePath::fromBaseName(path.to_string()), path);
    EXPECT_FALSE(StorePath::fromBaseName(StorePath::dummy.to_string()).isGit());
    EXPECT_FALSE(StorePath::fromBaseName("g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-x-nixgit").isGit());
    auto sha256 = StorePath::fromGitObject(hashString(HashAlgorithm::SHA256, "object"));
    EXPECT_EQ(sha256.hashPart().size(), 64u);
    EXPECT_NE(sha256, path);
    EXPECT_THROW(StorePath::fromGitObject(hashString(HashAlgorithm::MD5, "object")), BadStorePath);
    for (auto bad : {"/nix/git/" + hex, "/nix/git/" + hex.substr(1) + "-nixgit", "/nix/git/" + hex + "-other"})
        EXPECT_FALSE(store.maybeParseStorePath(bad)) << bad;
    std::string upper = hex;
    for (auto & c : upper)
        c = std::toupper(c);
    EXPECT_FALSE(store.maybeParseStorePath("/nix/git/" + upper + "-nixgit"));
    EXPECT_FALSE(store.maybeParseStorePath("/elsewhere/" + hex + "-nixgit"));
    EXPECT_FALSE(StorePath::dummy.isGit());
}

TEST_F(GitSourcePathInfoTest, rejectsNarDependentRepresentations)
{
    auto info = gitInfo();
    EXPECT_THROW(info.requireNarHash(), Unsupported);
    EXPECT_THROW(info.fingerprint(store), Unsupported);
    EXPECT_THROW(info.toJSON(&store, true, PathInfoJsonFormat::V1), Unsupported);
    EXPECT_THROW(info.toJSON(nullptr, true, PathInfoJsonFormat::V2), Unsupported);
    EXPECT_THROW(NarInfo(info).to_string(store), Unsupported);
}

TEST_F(GitSourcePathInfoTest, workerProtocolRejectsBeforeWritingAnyBytes)
{
    auto info = gitInfo();
    for (uint8_t minor : {16, 38}) {
        StringSink sink;
        WorkerProto::WriteConn conn{.to = sink, .version = {.number = {1, minor}}};
        EXPECT_THROW(WorkerProto::write(store, conn, info), Unsupported);
        EXPECT_TRUE(sink.s.empty());
        EXPECT_THROW(WorkerProto::write(store, conn, static_cast<const UnkeyedValidPathInfo &>(info)), Unsupported);
        EXPECT_TRUE(sink.s.empty());
    }
}

TEST_F(GitSourcePathInfoTest, serveProtocolRejectsEvenVersionsWithoutHashFields)
{
    auto info = gitInfo();
    for (uint8_t minor : {0, 4}) {
        StringSink sink;
        ServeProto::WriteConn conn{.to = sink, .version = {.major = 2, .minor = minor}};
        EXPECT_THROW(ServeProto::write(store, conn, static_cast<const UnkeyedValidPathInfo &>(info)), Unsupported);
        EXPECT_TRUE(sink.s.empty());
    }
}

TEST_F(GitSourcePathInfoTest, legacyWorkerBytesUnchanged)
{
    auto info = narInfo();
    info.narSize = 100;
    info.registrationTime = 123;
    StringSink sink, expected;
    WorkerProto::WriteConn conn{.to = sink, .version = {.number = {1, 16}}};
    WorkerProto::write(store, conn, static_cast<const UnkeyedValidPathInfo &>(info));
    // Original 1.16 layout: deriver, hash, references, time, size, ultimate,
    // signatures, CA. The hash is hexadecimal without its algorithm prefix.
    expected << "" << info.requireNarHash().to_string(HashFormat::Base16, false) << 0 << info.registrationTime
             << info.narSize << false << 0 << "";
    EXPECT_EQ(sink.s, expected.s);
    StringSource source(sink.s);
    auto decoded = WorkerProto::Serialise<UnkeyedValidPathInfo>::read(store, {.from = source, .version = conn.version});
    EXPECT_EQ(decoded, static_cast<const UnkeyedValidPathInfo &>(info));
}

TEST_F(GitSourcePathInfoTest, legacyServeBytesUnchanged)
{
    auto info = narInfo();
    info.narSize = 100;
    for (uint8_t minor : {0, 4}) {
        StringSink sink, expected;
        ServeProto::WriteConn conn{.to = sink, .version = {2, minor}};
        ServeProto::write(store, conn, static_cast<const UnkeyedValidPathInfo &>(info));
        expected << "" << 0 << info.narSize << info.narSize;
        if (minor >= 4)
            expected << info.requireNarHash().to_string(HashFormat::Nix32, true) << "" << 0;
        EXPECT_EQ(sink.s, expected.s);
    }
}

TEST_F(GitSourcePathInfoTest, legacyJsonRoundTrip)
{
    auto info = narInfo();
    info.narSize = 100;
    for (auto format : {PathInfoJsonFormat::V1, PathInfoJsonFormat::V2}) {
        auto json = info.toJSON(&store, true, format);
        if (format == PathInfoJsonFormat::V1)
            EXPECT_EQ(json["narHash"], info.requireNarHash().to_string(HashFormat::SRI, true));
        else
            EXPECT_EQ(json["narHash"], nlohmann::json(info.requireNarHash()));
        auto decoded = UnkeyedValidPathInfo::fromJSON(&store, nlohmann::json::parse(json.dump()));
        EXPECT_EQ(decoded, static_cast<const UnkeyedValidPathInfo &>(info));
    }
}

static WorkerProto::Version gitMetadataVersion()
{
    return {.number = {1, 38}, .features = {std::string(WorkerProto::featureGitSourceMetadata)}};
}

TEST_F(GitSourcePathInfoTest, negotiatedGitMetadataRoundTrip)
{
    auto version = gitMetadataVersion();
    for (auto algo : {HashAlgorithm::SHA1, HashAlgorithm::SHA256}) {
        auto info = gitInfo(algo);
        StringSink sink;
        WorkerProto::write(store, {.to = sink, .version = version}, info);
        StringSource source(sink.s);
        auto decoded = WorkerProto::Serialise<ValidPathInfo>::read(store, {.from = source, .version = version});
        EXPECT_EQ(decoded, info);
        EXPECT_FALSE(decoded.narHash.has_value());
        EXPECT_EQ(decoded.narSize, 0u);
    }
}

TEST_F(GitSourcePathInfoTest, negotiatedOrdinaryMetadataBytesUnchanged)
{
    auto version = gitMetadataVersion();
    auto legacy = version;
    legacy.features.clear();
    auto info = narInfo();
    StringSink a, b;
    WorkerProto::write(store, {.to = a, .version = version}, info);
    WorkerProto::write(store, {.to = b, .version = legacy}, info);
    EXPECT_EQ(a.s, b.s);
}

TEST_F(GitSourcePathInfoTest, unnegotiatedAndCorruptDescriptorsAreRejected)
{
    auto version = gitMetadataVersion();
    auto legacy = version;
    legacy.features.clear();
    auto info = gitInfo();
    StringSink sink;
    WorkerProto::write(store, {.to = sink, .version = version}, info);
    StringSource unnegotiated(sink.s);
    EXPECT_THROW(WorkerProto::Serialise<ValidPathInfo>::read(store, {.from = unnegotiated, .version = legacy}), Error);
    auto start = sink.s.find("git:sha1:");
    ASSERT_NE(start, std::string::npos);
    sink.s[start + 9] = sink.s[start + 9] == '0' ? '1' : '0';
    StringSource corrupt(sink.s);
    EXPECT_THROW(WorkerProto::Serialise<ValidPathInfo>::read(store, {.from = corrupt, .version = version}), Error);
}

TEST_F(GitSourcePathInfoTest, negotiatedWriterRejectsIncorrectStorePathBeforeWriting)
{
    auto version = gitMetadataVersion();
    auto info = gitInfo();
    info.path = gitInfo(HashAlgorithm::SHA256).path;
    StringSink sink;
    EXPECT_THROW(WorkerProto::write(store, {.to = sink, .version = version}, info), Error);
    EXPECT_TRUE(sink.s.empty());
}

TEST_F(GitSourcePathInfoTest, importRequestRequiresBothCapabilitiesBeforeWriting)
{
    WorkerProto::GitSourceRequest request{
        .name = "source", .source = {.gitDir = "/repo.git", .oid = gitInfo().ca->hash}};
    auto version = gitMetadataVersion();
    StringSink sink;
    EXPECT_THROW(WorkerProto::write(store, {.to = sink, .version = version}, request), Unsupported);
    EXPECT_TRUE(sink.s.empty());
    version.features = {std::string(WorkerProto::featureGitSourceImport)};
    EXPECT_THROW(WorkerProto::write(store, {.to = sink, .version = version}, request), Unsupported);
    EXPECT_TRUE(sink.s.empty());
    version.features.insert(std::string(WorkerProto::featureGitSourceMetadata));
    version.number.minor = 37;
    EXPECT_THROW(WorkerProto::write(store, {.to = sink, .version = version}, request), Unsupported);
    EXPECT_TRUE(sink.s.empty());
}

TEST_F(GitSourcePathInfoTest, importRequestRoundTripAndInvalidName)
{
    auto version = gitMetadataVersion();
    version.features.insert(std::string(WorkerProto::featureGitSourceImport));
    for (auto algo : {HashAlgorithm::SHA1, HashAlgorithm::SHA256}) {
        WorkerProto::GitSourceRequest request{
            .name = "source", .source = {.gitDir = "/repo.git", .oid = gitInfo(algo).ca->hash}, .repair = true};
        StringSink sink;
        WorkerProto::write(store, {.to = sink, .version = version}, request);
        StringSource source(sink.s);
        auto decoded =
            WorkerProto::Serialise<WorkerProto::GitSourceRequest>::read(store, {.from = source, .version = version});
        EXPECT_EQ(decoded.name, request.name);
        // The wire carries the object ID only: no repository spelling.
        EXPECT_TRUE(decoded.source.gitDir.empty());
        EXPECT_EQ(sink.s.find("/repo.git"), std::string::npos);
        EXPECT_EQ(decoded.source.oid, request.source.oid);
        EXPECT_TRUE(decoded.repair);
        request.name = "../outside";
        StringSink invalid;
        EXPECT_THROW(WorkerProto::write(store, {.to = invalid, .version = version}, request), Error);
        EXPECT_TRUE(invalid.s.empty());
    }
}

} // namespace nix
