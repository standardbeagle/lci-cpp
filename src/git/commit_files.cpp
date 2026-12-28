#include <lci/git/commit_files.h>

#include <charconv>

namespace lci::git {
namespace {

/// A request waits for each of these, and so does the server when it stops.
constexpr subprocess::CaptureLimits kLimits{std::chrono::seconds(30)};

}  // namespace

bool list_commit_files(const Provider& git, const std::string& commit,
                       const std::string& directory, CommitFiles& out,
                       std::string& error) {
    out = {};
    const std::string tree = commit + ":" + directory;
    std::string listing;
    if (git.run_git({"config", "--get-regexp", R"(^remote\..*\.promisor$)"},
                    listing, kLimits)) {
        // Lists what is missing, one "?<object>" per line, without a download.
        if (!git.run_git({"rev-list", "--objects", "--missing=print", tree},
                         listing, kLimits) ||
            listing.starts_with('?') ||
            listing.find("\n?") != std::string::npos) {
            error = "this partial clone does not have all files of the commit";
            return false;
        }
    }
    error = "git cannot list the files of the commit" +
            (directory.empty() ? std::string() : " in " + directory);
    if (!git.run_git({"ls-tree", "-r", "-l", "-z", tree}, listing, kLimits)) {
        return false;
    }
    // Per file: "<mode> <type> <object> <size, padded>\t<path>\0".
    std::string_view rest = listing;
    while (!rest.empty()) {
        const size_t end = rest.find('\0');
        const std::string_view entry = rest.substr(0, end);
        const size_t tab = entry.find('\t');
        if (end == rest.npos || tab == entry.npos) return false;
        rest.remove_prefix(end + 1);
        if (entry.starts_with("160000")) {
            out.submodules.emplace_back(entry.substr(tab + 1));
        }
        if (!entry.starts_with("100")) continue;

        std::string_view about = entry.substr(0, tab);
        const std::string_view size = about.substr(about.rfind(' ') + 1);
        about = about.substr(0, about.find_last_not_of(
                                    ' ', about.size() - size.size() - 1) + 1);
        CommitFile file;
        file.path = entry.substr(tab + 1);
        file.blob = about.substr(about.rfind(' ') + 1);
        const auto [stop, failed] =
            std::from_chars(size.data(), size.data() + size.size(), file.size);
        if (failed != std::errc{} || stop != size.data() + size.size()) {
            return false;
        }
        out.files.push_back(std::move(file));
    }
    error.clear();
    return true;
}

bool read_commit_files(
    const Provider& git, const std::vector<CommitFile>& files,
    const std::function<bool(const CommitFile&, std::string_view)>& take) {
    // `git show` prints blobs one after the other with nothing between them.
    // As many as fit a Windows command line, and not too much text at once.
    constexpr size_t kFilesAtOnce = 400;
    constexpr int64_t kBytesAtOnce = 32 << 20;
    std::string bytes;
    for (size_t from = 0; from < files.size();) {
        std::vector<std::string> args{"show", "--no-textconv", "--no-ext-diff"};
        int64_t expected = 0;
        size_t to = from;
        do {
            args.push_back(files[to].blob);
            expected += files[to++].size;
        } while (to < files.size() && to - from < kFilesAtOnce &&
                 expected + files[to].size <= kBytesAtOnce);
        if (!git.run_git(args, bytes, kLimits) ||
            static_cast<int64_t>(bytes.size()) != expected) {
            return false;
        }
        std::string_view rest = bytes;
        for (; from < to; ++from) {
            const auto size = static_cast<size_t>(files[from].size);
            if (!take(files[from], rest.substr(0, size))) return false;
            rest.remove_prefix(size);
        }
    }
    return true;
}

}  // namespace lci::git
