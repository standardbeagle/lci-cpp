#include <gtest/gtest.h>

#include <lci/update/updater.h>

#include <lci/core/portable.h>

#include <filesystem>
#include <system_error>

using lci::update::Arch;
using lci::update::Asset;
using lci::update::Os;
using lci::update::Platform;
using lci::update::compare_versions;
using lci::update::make_private_workdir;
using lci::update::select_asset;

namespace {

// A realistic asset list as published by the release workflow.
std::vector<Asset> sample_assets() {
    return {
        {"lci-0.5.0-Linux.tar.gz", "https://example/lin.tgz"},
        {"lci-0.5.0-Linux.deb", "https://example/lin.deb"},
        {"lci-0.5.0-Linux.rpm", "https://example/lin.rpm"},
        {"lci-0.5.0-Darwin.tar.gz", "https://example/mac.tgz"},
        {"lci-0.5.0-win64.tar.gz", "https://example/win.tgz"},
    };
}

}  // namespace

TEST(UpdaterAssetSelect, LinuxX86PicksLinuxTarball) {
    auto a = select_asset(sample_assets(), Platform{Os::Linux, Arch::X86_64});
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(a->name, "lci-0.5.0-Linux.tar.gz");
}

TEST(UpdaterAssetSelect, LinuxArm64Unsupported) {
    auto a = select_asset(sample_assets(), Platform{Os::Linux, Arch::Arm64});
    EXPECT_FALSE(a.has_value());
}

TEST(UpdaterAssetSelect, MacosX86HasNoArtifact) {
    auto a = select_asset(sample_assets(), Platform{Os::Macos, Arch::X86_64});
    EXPECT_FALSE(a.has_value());
}

TEST(UpdaterAssetSelect, MacosArm64PicksDarwin) {
    auto a = select_asset(sample_assets(), Platform{Os::Macos, Arch::Arm64});
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(a->name, "lci-0.5.0-Darwin.tar.gz");
}

TEST(UpdaterAssetSelect, WindowsX86PicksWin64Tarball) {
    auto a = select_asset(sample_assets(), Platform{Os::Windows, Arch::X86_64});
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(a->name, "lci-0.5.0-win64.tar.gz");
}

TEST(UpdaterAssetSelect, WindowsMatchesWindowsNamedTarball) {
    // CPack may emit "Windows" instead of "win64"; both must match.
    std::vector<Asset> assets = {
        {"lci-0.5.0-Windows.tar.gz", "https://example/win.tgz"},
    };
    auto a = select_asset(assets, Platform{Os::Windows, Arch::X86_64});
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(a->name, "lci-0.5.0-Windows.tar.gz");
}

// A release holds a setup program beside the Windows tarball. `lci update` takes the
// tarball, also when the setup program comes first in the list.
TEST(UpdaterAssetSelect, WindowsPassesOverTheSetupProgram) {
    std::vector<Asset> assets = {
        {"lci-0.5.0-win64-setup.exe", "https://example/setup.exe"},
        {"lci-0.5.0-win64.tar.gz", "https://example/win.tgz"},
    };
    auto a = select_asset(assets, Platform{Os::Windows, Arch::X86_64});
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(a->name, "lci-0.5.0-win64.tar.gz");
}

TEST(UpdaterAssetSelect, UnsupportedOsReturnsNullopt) {
    auto a = select_asset(sample_assets(),
                          Platform{Os::Unsupported, Arch::X86_64});
    EXPECT_FALSE(a.has_value());
}

TEST(UpdaterAssetSelect, NoMatchingAssetReturnsNullopt) {
    std::vector<Asset> assets = {
        {"lci-0.5.0-Darwin.tar.gz", "https://example/mac.tgz"},
    };
    auto a = select_asset(assets, Platform{Os::Linux, Arch::X86_64});
    EXPECT_FALSE(a.has_value());
}

TEST(UpdaterAssetSelect, DoesNotPickDebOrRpmForLinux) {
    // Only the tarball is a valid self-update artifact.
    std::vector<Asset> assets = {
        {"lci-0.5.0-Linux.deb", "https://example/lin.deb"},
        {"lci-0.5.0-Linux.rpm", "https://example/lin.rpm"},
    };
    auto a = select_asset(assets, Platform{Os::Linux, Arch::X86_64});
    EXPECT_FALSE(a.has_value());
}

using lci::update::expected_hash_for;

namespace {
constexpr const char* kSums =
    "1111111111111111111111111111111111111111111111111111111111111111  "
    "lci-0.5.0-Linux.tar.gz\n"
    "2222222222222222222222222222222222222222222222222222222222222222  "
    "lci-0.5.0-Darwin.tar.gz\n"
    "3333333333333333333333333333333333333333333333333333333333333333  "
    "lci-0.5.0-win64.tar.gz\n";
}  // namespace

TEST(UpdaterChecksum, FindsHashForAsset) {
    EXPECT_EQ(expected_hash_for(kSums, "lci-0.5.0-Darwin.tar.gz"),
              "2222222222222222222222222222222222222222222222222222222222222222");
}

TEST(UpdaterChecksum, HandlesCrlfLineEndings) {
    std::string crlf =
        "4444444444444444444444444444444444444444444444444444444444444444  "
        "lci-0.5.0-Linux.tar.gz\r\n";
    EXPECT_EQ(expected_hash_for(crlf, "lci-0.5.0-Linux.tar.gz"),
              "4444444444444444444444444444444444444444444444444444444444444444");
}

TEST(UpdaterChecksum, MissingAssetReturnsEmpty) {
    EXPECT_TRUE(expected_hash_for(kSums, "lci-0.5.0-nope.tar.gz").empty());
}

TEST(UpdaterChecksum, RejectsNonHexDigest) {
    std::string bad = "zzzz  lci-0.5.0-Linux.tar.gz\n";  // not 64 hex chars
    EXPECT_TRUE(expected_hash_for(bad, "lci-0.5.0-Linux.tar.gz").empty());
}

TEST(UpdaterChecksum, ExactFilenameMatchNotSuffix) {
    // A line for a longer, similarly-suffixed filename must NOT satisfy a
    // request for the canonical name.
    std::string sums =
        "5555555555555555555555555555555555555555555555555555555555555555  "
        "extra-lci-0.5.0-Linux.tar.gz\n";
    EXPECT_TRUE(expected_hash_for(sums, "lci-0.5.0-Linux.tar.gz").empty());
    EXPECT_EQ(expected_hash_for(sums, "extra-lci-0.5.0-Linux.tar.gz"),
              "5555555555555555555555555555555555555555555555555555555555555555");
}

using lci::update::is_safe_asset_name;
using lci::update::is_safe_download_url;

TEST(UpdaterSafeUrl, AcceptsGitHubReleaseAndCdnUrls) {
    EXPECT_TRUE(is_safe_download_url(
        "https://github.com/standardbeagle/lci-cpp/releases/download/v0.5.0/"
        "lci-0.5.0-Linux.tar.gz"));
    EXPECT_TRUE(is_safe_download_url(
        "https://objects.githubusercontent.com/abc?token=1&x=2"));
}

TEST(UpdaterSafeUrl, RejectsNonHttpsAndNonGitHub) {
    EXPECT_FALSE(is_safe_download_url(
        "http://github.com/x/y/releases/download/v1/a.tar.gz"));
    EXPECT_FALSE(is_safe_download_url("https://evil.com/a.tar.gz"));
    EXPECT_FALSE(is_safe_download_url(
        "https://github.com.evil.com/a.tar.gz"));
}

TEST(UpdaterSafeUrl, RejectsShellInjectionPayloads) {
    EXPECT_FALSE(is_safe_download_url(
        "https://github.com/$(rm -rf ~)/a.tar.gz"));
    EXPECT_FALSE(is_safe_download_url(
        "https://github.com/`id`/a.tar.gz"));
    EXPECT_FALSE(is_safe_download_url(
        "https://github.com/a\";rm -rf ~;\".tar.gz"));
}

TEST(UpdaterSafeName, AcceptsNormalAssetNames) {
    EXPECT_TRUE(is_safe_asset_name("lci-0.5.0-Linux.tar.gz"));
    EXPECT_TRUE(is_safe_asset_name("SHA256SUMS"));
}

TEST(UpdaterSafeName, RejectsPathsAndMetachars) {
    EXPECT_FALSE(is_safe_asset_name(""));
    EXPECT_FALSE(is_safe_asset_name(".."));
    EXPECT_FALSE(is_safe_asset_name("../etc/passwd"));
    EXPECT_FALSE(is_safe_asset_name("a b.tar.gz"));
    EXPECT_FALSE(is_safe_asset_name("$(id).tar.gz"));
}

// --- Work directory ---------------------------------------------------------
//
// The staging directory holds the tarball and the extracted binary between
// checksum verification and install, so on a multi-user host its name must
// not be guessable and its mode must exclude everyone else.

TEST(UpdaterWorkdir, IsPrivateUniqueAndOwned) {
    namespace fs = std::filesystem;

    auto a = make_private_workdir();
    auto b = make_private_workdir();
    ASSERT_FALSE(a.empty());
    ASSERT_FALSE(b.empty());
    EXPECT_NE(a, b) << "workdir name is predictable across calls";
    EXPECT_TRUE(fs::is_directory(a));
    EXPECT_TRUE(fs::is_directory(b));

    // The old name was "lci-update-<pid>": derivable by any local process.
    EXPECT_NE(a.filename().string(),
              "lci-update-" + std::to_string(lci::portable::process_id()));

#if !defined(_WIN32)
    auto perms = fs::status(a).permissions();
    EXPECT_EQ(perms & fs::perms::group_all, fs::perms::none);
    EXPECT_EQ(perms & fs::perms::others_all, fs::perms::none);
    EXPECT_NE(perms & fs::perms::owner_all, fs::perms::none);
#endif

    std::error_code ec;
    fs::remove_all(a, ec);
    fs::remove_all(b, ec);
}

TEST(UpdaterDetect, DetectPlatformIsConsistent) {
    Platform p = lci::update::detect_platform();
    // On the CI/dev host this must resolve to a real, supported triple.
    EXPECT_NE(p.os, Os::Unsupported);
}

// -- compare_versions -------------------------------------------------------
//
// String equality treated "0.10.1" != "0.7.0" as an upgrade because "0.10.1"
// sorts before "0.7.0" lexicographically -- a real downgrade offer. These pin
// numeric compare instead.

TEST(UpdaterCompareVersions, NumericNotLexicographic) {
    // "0.10.1" > "0.7.0" numerically, even though '1' < '7' lexicographically.
    EXPECT_GT(compare_versions("0.10.1", "0.7.0"), 0);
    EXPECT_LT(compare_versions("0.7.0", "0.10.1"), 0);
}

TEST(UpdaterCompareVersions, EqualVersionsCompareEqual) {
    EXPECT_EQ(compare_versions("0.10.1", "0.10.1"), 0);
    EXPECT_EQ(compare_versions("v0.10.1", "0.10.1"), 0);
}

TEST(UpdaterCompareVersions, MajorMinorPatchOrdering) {
    EXPECT_LT(compare_versions("1.0.0", "2.0.0"), 0);
    EXPECT_LT(compare_versions("1.2.0", "1.3.0"), 0);
    EXPECT_LT(compare_versions("1.2.3", "1.2.4"), 0);
    EXPECT_GT(compare_versions("2.0.0", "1.9.9"), 0);
}

TEST(UpdaterCompareVersions, ReleaseIsGreaterThanItsOwnPrerelease) {
    EXPECT_GT(compare_versions("1.0.0", "1.0.0-rc1"), 0);
    EXPECT_LT(compare_versions("1.0.0-rc1", "1.0.0"), 0);
}
