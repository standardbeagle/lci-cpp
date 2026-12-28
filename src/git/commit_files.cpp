#include <lci/git/commit_files.h>

#include <charconv>

namespace lci::git {

bool list_commit_files(const Provider& git, const std::string& commit,
                       const std::string& directory,
                       std::vector<CommitFile>& out) {
    out.clear();
    std::string listing;
    if (!git.run_git({"ls-tree", "-r", "-l", "-z", commit + ":" + directory},
                     listing)) {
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
        if (!entry.starts_with("100")) continue;  // a link or a submodule

        std::string_view about = entry.substr(0, tab);
        const std::string_view size = about.substr(about.rfind(' ') + 1);
        about = about.substr(0, about.find_last_not_of(
                                    ' ', about.size() - size.size() - 1) + 1);
        CommitFile file;
        file.path = entry.substr(tab + 1);
        file.blob = about.substr(about.rfind(' ') + 1);
        const auto [stop, error] =
            std::from_chars(size.data(), size.data() + size.size(), file.size);
        if (error != std::errc{} || stop != size.data() + size.size()) {
            return false;
        }
        out.push_back(std::move(file));
    }
    return true;
}

bool read_commit_files(
    const Provider& git, const std::vector<CommitFile>& files,
    const std::function<void(const CommitFile&, std::string_view)>& take) {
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
        if (!git.run_git(args, bytes) ||
            static_cast<int64_t>(bytes.size()) != expected) {
            return false;
        }
        std::string_view rest = bytes;
        for (; from < to; ++from) {
            const auto size = static_cast<size_t>(files[from].size);
            take(files[from], rest.substr(0, size));
            rest.remove_prefix(size);
        }
    }
    return true;
}

}  // namespace lci::git
