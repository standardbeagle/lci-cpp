// Code at a commit: `at` on /show, /browse-file and /search, and /changed.
// Real git, a real server. The answer must be that of the commit, whatever
// the files on the disk say.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <lci/config.h>
#include <lci/core/subprocess.h>
#include <lci/indexing/master_index.h>
#include <lci/search/search_engine.h>
#include <lci/server/client.h>
#include <lci/server/server.h>

#include "test_socket.h"
#include "unique_temp.h"

namespace lci {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

class CommitIndexTest : public ::testing::Test {
  protected:
    void SetUp() override {
        repo_ = test::unique_temp_dir("lci_commit_");
        fs::create_directories(repo_);
        git({"init", "-q", "-b", "trunk"});
        write("app/move.go",
              "package app\n\nfunc Move() int {\n\treturn old_way()\n}\n\n"
              "func Stop() {\n}\n");
        write("app/gone.go", "package app\n\nfunc Gone() {\n\tMove()\n}\n");
        write("app/same.go", "package app\n\nfunc Same() {\n\tMove()\n}\n");
        write("other/far.go", "package other\n\nfunc Far() {\n}\n");
        write("app/.gitignore", "left_out.go\n");
        write("app/left_out.go", "package app\n\nfunc LeftOut() {\n}\n");
        git({"add", "-f", "."});
        commit("first");
        git({"tag", "one"});

        write("app/move.go",
              "package app\n\nfunc Stop() {\n}\n\n"
              "func Move() int {\n\tx := 1\n\treturn new_way(x)\n}\n");
        fs::remove(repo_ / "app/gone.go");
        write("app/new.go", "package app\n\nfunc New() {\n\tMove()\n}\n");
        git({"add", "-A", "."});
        commit("second");
        git({"tag", "two"});

        // Not committed.
        write("app/move.go",
              "package app\n\nfunc Move() int {\n\treturn not_yet_in()\n}\n");
    }

    void TearDown() override {
        client_.reset();
        if (server_ && server_->is_running()) server_->shutdown();
        std::error_code ec;
        fs::remove(address_, ec);
        fs::remove_all(repo_, ec);
    }

    void write(const std::string& path, const std::string& text) const {
        fs::create_directories((repo_ / path).parent_path());
        std::ofstream(repo_ / path, std::ios::binary) << text;
    }
    void git(std::vector<std::string> args) const {
        args.insert(args.begin(), "git");
        std::string out;
        ASSERT_TRUE(subprocess::run_capture(args, repo_.string(), out))
            << args[1];
    }
    void commit(const std::string& subject) const {
        git({"-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c",
             "commit.gpgsign=false", "commit", "-q", "-m", subject});
    }

    /// Indexes `directory` of the repository and serves it.
    void serve(const std::string& directory) {
        config_.project.root = (repo_ / directory).string();
        index_ = std::make_unique<MasterIndex>(config_);
        ASSERT_TRUE(index_->index_directory(config_.project.root))
            << index_->build_error();
        engine_ = std::make_unique<SearchEngine>(*index_);
        server_ = std::make_unique<IndexServer>(config_, *index_, engine_.get());
        address_ = test::next_test_server_address();
        server_->set_socket_path(address_);
        ASSERT_TRUE(server_->start());
        client_ = std::make_unique<Client>(address_);
    }

    std::string show(const std::string& target, const std::string& at) {
        std::string error;
        const auto shown = client_->show({target}, 200, at, error);
        return shown ? shown->at("text").get<std::string>() : error;
    }
    std::vector<std::string> outline(const std::string& file,
                                     const std::string& at) {
        BrowseFileRequest request;
        request.file = file;
        request.at = at;
        std::string error;
        const auto found = client_->browse_file(request, error);
        if (!found) return {error};
        std::vector<std::string> names;
        for (const auto& s : found->at("symbols")) names.push_back(s.at("name"));
        return names;
    }
    size_t hits(const std::string& text, const std::string& at) {
        std::string error;
        const auto found =
            client_->search(text, 100, false, false, error, {}, at);
        EXPECT_TRUE(found) << error;
        return found ? found->at("results").size() : 0;
    }
    json changed(const std::string& range) {
        std::string error;
        const auto found = client_->changed(range, error);
        return found ? *found : json(error);
    }

    fs::path repo_;
    Config config_;
    std::unique_ptr<MasterIndex> index_;
    std::unique_ptr<SearchEngine> engine_;
    std::unique_ptr<IndexServer> server_;
    std::unique_ptr<Client> client_;
    std::string address_;
};

constexpr auto npos = std::string::npos;

TEST_F(CommitIndexTest, ShowsTheCodeOfTheCommit) {
    serve("app");
    EXPECT_NE(show("Move", "one").find("old_way"), npos);
    EXPECT_NE(show("Move", "two").find("new_way"), npos);
    EXPECT_NE(show("Move", "HEAD~1").find("old_way"), npos);
    EXPECT_NE(show("Move", "").find("not_yet_in"), npos);
    EXPECT_NE(show("move.go:3-4", "one").find("old_way"), npos);
    EXPECT_NE(show("Gone", "one").find("func Gone"), npos);
    EXPECT_NE(show("Gone", "two").find("no symbol named Gone"), npos);
    // The disk has other text there, which is no reason for a warning.
    EXPECT_EQ(show("Move", "one").find("has changed since"), npos);
}

TEST_F(CommitIndexTest, CommandsInTheAnswerNameTheCommit) {
    serve("app");
    EXPECT_NE(show("nothing_here", "one").find("lci search --at 'one'"), npos);
    EXPECT_NE(show("gone.go:Nope", "one").find("lci browse --at 'one'"), npos);
    const std::string missing = show("new.go:New", "one");
    EXPECT_NE(missing.find("no file new.go in one"), npos) << missing;
}

TEST_F(CommitIndexTest, OutlineAndSearchReadTheCommit) {
    serve("app");
    EXPECT_EQ(outline("move.go", "one"),
              (std::vector<std::string>{"Move", "Stop"}));
    EXPECT_EQ(outline("move.go", "two"),
              (std::vector<std::string>{"Stop", "Move"}));
    EXPECT_EQ(outline("move.go", ""), (std::vector<std::string>{"Move"}));
    EXPECT_EQ(hits("old_way", "one"), 1U);
    EXPECT_EQ(hits("old_way", "two"), 0U);
    EXPECT_EQ(hits("not_yet_in", "two"), 0U);
    EXPECT_EQ(hits("not_yet_in", ""), 1U);
}

TEST_F(CommitIndexTest, HoldsTheFilesTheIndexWouldHold) {
    serve("app");
    // Another directory of the repository, and one that is ignored.
    EXPECT_NE(show("Far", "one").find("no symbol named"), npos);
    EXPECT_NE(show("LeftOut", "one").find("no symbol named"), npos);
}

TEST_F(CommitIndexTest, ARefThatIsNoCommitIsAnError) {
    serve("app");
    EXPECT_NE(show("Move", "no_such_ref").find("git knows no commit"), npos);
    EXPECT_NE(show("Move", "--output=x").find("git knows no commit"), npos);
    EXPECT_FALSE(fs::exists(repo_ / "x^{commit}"));
    EXPECT_FALSE(fs::exists(repo_ / "x"));
}

TEST_F(CommitIndexTest, AMovedBranchIsReadAnew) {
    serve("app");
    EXPECT_NE(show("Move", "trunk").find("new_way"), npos);
    git({"add", "-A", "."});
    commit("third");
    EXPECT_NE(show("Move", "trunk").find("not_yet_in"), npos);
}

TEST_F(CommitIndexTest, ListsTheChangedFunctions) {
    serve("app");
    const json expected = json::array(
        {{{"change", "removed"},
          {"file", "gone.go"},
          {"name", "Gone"},
          {"line", 3},
          {"lines_before", 3}},
         {{"change", "changed"},
          {"file", "move.go"},
          {"name", "Move"},
          {"line", 6},
          {"lines_before", 3},
          {"lines_after", 4}},
         {{"change", "added"},
          {"file", "new.go"},
          {"name", "New"},
          {"line", 3},
          {"lines_after", 3}}});
    // Stop only moved.
    EXPECT_EQ(changed("one..two").value("functions", json()), expected);
    EXPECT_EQ(changed("one...two").value("functions", json()), expected);
    EXPECT_EQ(changed("two..two").value("functions", json()), json::array());

    // Without a head: the files as they are, edits included.
    const json now = changed("two").value("functions", json());
    ASSERT_EQ(now.size(), 2U) << now;
    EXPECT_EQ(now[0].at("name"), "Move");
    EXPECT_EQ(now[0].at("lines_after"), 3);
    EXPECT_EQ(now[1].at("name"), "Stop");
    EXPECT_EQ(now[1].at("change"), "removed");
}

TEST_F(CommitIndexTest, NamesAFileThatChangedOutsideOfFunctions) {
    write("app/same.go", "package app\n\n// new\nfunc Same() {\n\tMove()\n}\n");
    git({"checkout", "-q", "app/move.go"});
    serve("app");
    const json found = changed("two");
    EXPECT_EQ(found.value("functions", json()), json::array());
    EXPECT_EQ(found.value("other_files", json()), json::array({"same.go"}));
}

TEST_F(CommitIndexTest, OutsideARepositoryIsAnError) {
    fs::remove_all(repo_ / ".git");
    serve("app");
    EXPECT_NE(show("Move", "one").find("in no git repository"), npos);
}

}  // namespace
}  // namespace lci
