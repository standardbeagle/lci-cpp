#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <nlohmann/json.hpp>

#include <lci/core/subprocess.h>

#include "../src/cli/hook.h"
#include "helpers/lci_binary.h"
#include "unique_temp.h"

namespace lci::cli {
namespace {

using nlohmann::json;

std::string lines_of_code(int first, int last) {
    std::string out;
    for (int i = first; i <= last; ++i) {
        out += "    total += rates[" + std::to_string(i) + "] * hours;\n";
    }
    return out;
}

TEST(HookTest, UnderstandsCommandsThatPrintOneFile) {
    struct Case {
        const char* command;
        const char* directory;
        const char* path;
        int first, last, from_end;
        bool numbered;
    };
    for (const Case& c : {
             Case{"cat a/b.go", "", "a/b.go", 1, 0, 0, false},
             Case{"cat -n b.go", "", "b.go", 1, 0, 0, true},
             Case{"nl -ba b.go", "", "b.go", 1, 0, 0, true},
             Case{"cd /src/x && cat 'my file.go'", "/src/x", "my file.go", 1, 0,
                  0, false},
             Case{"sed -n '20,150p' b.go", "", "b.go", 20, 150, 0, false},
             Case{"sed -n 20p b.go", "", "b.go", 20, 20, 0, false},
             Case{"sed -n '20,$p' b.go", "", "b.go", 20, 0, 0, false},
             Case{"head b.go", "", "b.go", 1, 10, 0, false},
             Case{"head -n 200 b.go", "", "b.go", 1, 200, 0, false},
             Case{"head -200 b.go", "", "b.go", 1, 200, 0, false},
             Case{"tail -n 200 b.go", "", "b.go", 1, 0, 200, false},
             Case{"tail -n +200 b.go", "", "b.go", 200, 0, 0, false},
         }) {
        const auto printed = printed_file(c.command);
        ASSERT_TRUE(printed) << c.command;
        EXPECT_EQ(printed->directory, c.directory) << c.command;
        EXPECT_EQ(printed->path, c.path) << c.command;
        EXPECT_EQ(printed->first, c.first) << c.command;
        EXPECT_EQ(printed->last, c.last) << c.command;
        EXPECT_EQ(printed->from_end, c.from_end) << c.command;
        EXPECT_EQ(printed->numbered, c.numbered) << c.command;
    }
}

TEST(HookTest, LeavesEveryOtherCommandAlone) {
    for (const char* command :
         {"", "cat", "cat -A b.go", "cat a.go b.go", "cat b.go | head", "cat *.go",
          "cat $FILE", "cat \"$FILE\"", "cat `ls`", "cat b.go > c.go",
          "cat < b.go", "cat b.go; rm b.go", "cat b.go && rm b.go",
          "cat b.go || true", "cat b.go &", "cat b.go\nrm b.go", "nl b.go",
          "sed -i 's/a/b/' b.go", "sed -n '1,5d' b.go", "sed -n '9,5p' b.go",
          "sed '1,5p' b.go", "sed -n '1,5p;9p' b.go", "head -c 100 b.go",
          "tail -f b.go", "cat 'b.go", "cat ~/b.go", "X=1 cat b.go",
          "git show HEAD:b.go", "cat {a,b}.go", "cat \\b.go", "cat -"}) {
        EXPECT_FALSE(printed_file(command)) << command;
    }
}

TEST(HookTest, ExcerptIsWhatTheCommandPrints) {
    const std::string four = "a\nb\n\nd";
    auto print = [&](const char* command) {
        return excerpt_of(four, *printed_file(command));
    };
    EXPECT_EQ(print("cat f").text, four);
    EXPECT_EQ(print("cat f").total, 4);
    EXPECT_EQ(print("cat -n f").text, "     1\ta\n     2\tb\n     3\t\n     4\td");
    EXPECT_EQ(print("sed -n 2,3p f").text, "b\n\n");
    EXPECT_EQ(print("sed -n 3,9p f").text, "\nd");
    EXPECT_EQ(print("sed -n 7,9p f").text, "");
    EXPECT_EQ(print("head -n 2 f").text, "a\nb\n");
    EXPECT_EQ(print("tail -n 2 f").text, "\nd");
    EXPECT_EQ(print("tail -n 2 f").first, 3);
    EXPECT_EQ(print("tail -n 9 f").first, 1);
    EXPECT_EQ(print("tail -n +4 f").text, "d");
}

std::string call(const char* tool, const json& input) {
    return json{{"type", "assistant"},
                {"message",
                 {{"role", "assistant"},
                  {"content",
                   {{{"type", "tool_use"}, {"name", tool}, {"input", input}}}}}}}
               .dump() +
           "\n";
}

TEST(HookTest, KnowsWhatTheSessionMayHaveWritten) {
    const std::string path = "/p/src/pay.go";
    const std::string reads =
        call("Read", {{"file_path", path}}) +
        call("Bash", {{"command", "cat src/pay.go"}}) +
        call("Bash", {{"command", "grep -n Pay src/pay.go"}}) +
        call("Edit", {{"file_path", "/p/src/other.go"}}) +
        "{\"type\":\"user\",\"message\":{\"content\":\"look at pay.go\"}}\n";
    EXPECT_FALSE(may_have_edited(reads, path));
    for (const std::string& write : {
             call("Edit", {{"file_path", path}}),
             call("Write", {{"file_path", path}, {"content", ""}}),
             call("NotebookEdit", {{"notebook_path", path}}),
             call("some_new_tool", {{"where", path}}),
             call("Bash", {{"command", "sed -i s/a/b/ src/pay.go"}}),
             call("Bash", {{"command", "cat x > src/pay.go"}}),
             call("Bash", {{"command", "grep a b > src/pay.go"}}),
             std::string("{\"type\":\"tool_use\" pay.go \"tool_use\""),
         }) {
        EXPECT_TRUE(may_have_edited(reads + write, path)) << write;
    }
}

json outline_of(std::initializer_list<json> symbols) {
    return {{"symbols", symbols}, {"total", symbols.size()}};
}

TEST(HookTest, WholeFileBecomesItsOutline) {
    const std::string content = lines_of_code(1, 300);
    const auto out = shortened(
        "/p", "/p/pay.go", excerpt_of(content, *printed_file("cat pay.go")), true,
        outline_of({{{"name", "Pay"}, {"type", "function"}, {"line", 1},
                     {"end_line", 180}},
                    {{"name", "kRate"}, {"type", "constant"}, {"line", 190}}}),
        "/run/x.txt");
    ASSERT_TRUE(out);
    EXPECT_EQ(*out,
              "[lci: outline in place of lines 1-300 of 300 in /p/pay.go]\n"
              "1-180  function Pay\n"
              "190  constant kRate\n"
              "[code: lci show -r '/p' '/p/pay.go:NAME' or '/p/pay.go:1-200'; "
              "everything as it was printed: /run/x.txt]");
}

TEST(HookTest, RangeKeepsItsLinesUpToTheLimitOfShow) {
    const std::string content = lines_of_code(1, 900);
    const json outline = outline_of(
        {{{"name", "Early"}, {"type", "function"}, {"line", 1}, {"end_line", 90}},
         {{"name", "Late"}, {"type", "function"}, {"line", 400},
          {"end_line", 650}}});
    EXPECT_FALSE(shortened(
        "/p", "/p/pay.go",
        excerpt_of(content, *printed_file("sed -n 101,300p pay.go")), false,
        outline, "/run/x.txt"));
    const auto out = shortened(
        "/p", "/p/pay.go",
        excerpt_of(content, *printed_file("sed -n 101,800p pay.go")), false,
        outline, "/run/x.txt");
    ASSERT_TRUE(out);
    EXPECT_TRUE(out->starts_with(lines_of_code(101, 300) +
                                 "[lci: outline in place of lines 301-800"));
    EXPECT_EQ(out->find("Early"), std::string::npos);
    EXPECT_NE(out->find("400-650  function Late\n"), std::string::npos);
}

TEST(HookTest, AnOutlineWithHolesReplacesNothing) {
    const Excerpt all =
        excerpt_of(lines_of_code(1, 300), *printed_file("cat pay.go"));
    const json whole = outline_of({{{"name", "Pay"}, {"type", "function"},
                                    {"line", 1}, {"end_line", 180}}});
    ASSERT_TRUE(shortened(
        "/p", "/p/pay.go", all, true, whole, "/run/x.txt"));
    json holes = whole;
    holes["unread_parts"] = 1;
    EXPECT_FALSE(shortened(
        "/p", "/p/pay.go", all, true, holes, "/run/x.txt"));
    json prototypes = whole;
    prototypes["declarations_without_body"] = 200;
    EXPECT_FALSE(shortened("/p", "/p/pay.go", all, true, prototypes, "/run/x.txt"));
    EXPECT_FALSE(shortened("/p", "/p/pay.go", all, true,
                           outline_of({{{"name", "kRate"}, {"type", "constant"},
                                        {"line", 9}, {"end_line", 100}}}),
                           "/run/x.txt"))
        << "most of the file is in no function";
    json capped = whole;
    capped["total"] = 2;
    EXPECT_FALSE(shortened(
        "/p", "/p/pay.go", all, true, capped, "/run/x.txt"));
    EXPECT_FALSE(
        shortened(
        "/p", "/p/pay.go", all, true, outline_of({}), "/run/x.txt"));
}

// The binary, a real index and the events of Claude Code 2.1.358, recorded
// with a hook that wrote its stdin to a file. Paths and texts are the test's.
class HookEventTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = test::unique_temp_dir("lci_hook_");
        std::filesystem::create_directories(root_ / ".git");
        root_ = std::filesystem::canonical(root_);
        std::string source = "package demo\n\n";
        for (int i = 0; i < 20; ++i) {
            source += "func Step" + std::to_string(i) + "(total int) int {\n" +
                      lines_of_code(1, 30) + "\treturn total\n}\n\n";
        }
        write("steps.go", source);
        write("short.go",
              "package demo\n\nfunc Short(total int) int {\n" +
                  lines_of_code(1, 150) + "\treturn total\n}\n");
        write("t.jsonl", "");
        run({"search", "Step1"});
    }
    void TearDown() override {
        run({"shutdown"});
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    std::string path(const std::string& name) const {
        return (root_ / name).generic_string();
    }
    void write(const std::string& name, const std::string& content) {
        std::ofstream(root_ / name, std::ios::binary) << content;
    }
    std::string read(const std::string& file) const {
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    std::string run(std::vector<std::string> args) {
        args.insert(args.begin(), test::lci_binary_path().string());
        args.insert(args.end(), {"-r", root_.string()});
        std::string out;
        EXPECT_TRUE(subprocess::run_capture(args, "", out)) << out;
        return out;
    }
    std::string answer(const json& event) {
        write("event.json", event.dump());
        std::string out;
        EXPECT_TRUE(subprocess::run_capture(
            {"/bin/sh", "-c",
             "\"$0\" hook posttooluse < \"$1\"",
             test::lci_binary_path().string(), path("event.json")},
            "", out));
        return out;
    }
    json bash(const std::string& command, std::string printed) const {
        while (printed.ends_with('\n')) printed.pop_back();
        json event = json::parse(R"({"session_id":"f816ffdc",
            "permission_mode":"default","effort":{"level":"medium"},
            "hook_event_name":"PostToolUse","tool_name":"Bash",
            "tool_input":{"description":"Print steps.go"},
            "tool_response":{"stderr":"","interrupted":false,"isImage":false,
                             "noOutputExpected":false},
            "tool_use_id":"toolu_01","duration_ms":126})");
        event["cwd"] = root_.string();
        event["transcript_path"] = path("t.jsonl");
        event["tool_input"]["command"] = command;
        event["tool_response"]["stdout"] = printed;
        return event;
    }

    std::filesystem::path root_;
};

TEST_F(HookEventTest, PrintOfALargeFileBecomesItsOutline) {
#ifdef _WIN32
    GTEST_SKIP() << "the test pipes the event through /bin/sh";
#endif
    const std::string source = read(path("steps.go"));
    const json event = bash("cat steps.go", source);
    const std::string out = answer(event);
    ASSERT_FALSE(out.empty());
    const json special = json::parse(out).at("hookSpecificOutput");
    EXPECT_EQ(special.at("hookEventName"), "PostToolUse");
    json response = special.at("updatedToolOutput");
    const std::string text = response.at("stdout");
    EXPECT_NE(text.find("  function Step11\n"), std::string::npos) << text;
    EXPECT_LT(text.size() * 2, source.size());

    // What it leaves out is in the file that it names.
    const std::string mark = "everything as it was printed: ";
    const size_t at = text.find(mark);
    ASSERT_NE(at, std::string::npos) << text;
    std::string saved = text.substr(at + mark.size());
    saved.pop_back();
    EXPECT_EQ(read(saved), event["tool_response"]["stdout"].get<std::string>());

    // The command works from any directory.
    EXPECT_NE(text.find("lci show -r '" + root_.generic_string() + "' '" +
                        path("steps.go") + ":NAME'"),
              std::string::npos)
        << text;
    EXPECT_NE(run({"show", path("steps.go") + ":Step3"}).find("func Step3"),
              std::string::npos);

    // Every other field stays as the tool gave it.
    response["stdout"] = event["tool_response"]["stdout"];
    EXPECT_EQ(response, event["tool_response"]);
}

TEST_F(HookEventTest, RangeBeyondTheEndOfTheFileIsStillARange) {
#ifdef _WIN32
    GTEST_SKIP() << "the test pipes the event through /bin/sh";
#endif
    const std::string small = read(path("short.go"));
    EXPECT_NE(answer(bash("cat short.go", small)), "");
    const std::string large = read(path("steps.go"));
    for (const std::string print :
         {"head -n 900 ", "sed -n '1,900p' ", "tail -n 900 "}) {
        EXPECT_EQ(answer(bash(print + "short.go", small)), "") << print;
        const std::string out = answer(bash(print + "steps.go", large));
        ASSERT_NE(out, "") << print;
        const std::string text = json::parse(
            out)["hookSpecificOutput"]["updatedToolOutput"]["stdout"];
        EXPECT_TRUE(text.starts_with("package demo\n")) << text;
        EXPECT_NE(text.find("[lci: outline in place of lines 201-"),
                  std::string::npos)
            << text;
    }
}

TEST_F(HookEventTest, ReadOfALargeFileBecomesItsOutline) {
#ifdef _WIN32
    GTEST_SKIP() << "the test pipes the event through /bin/sh";
#endif
    json event = bash("", "");
    event["tool_name"] = "Read";
    event["tool_input"] = {{"file_path", path("steps.go")}};
    const std::string source = read(path("steps.go"));
    const auto lines = std::count(source.begin(), source.end(), '\n') + 1;
    event["tool_response"] = {{"type", "text"},
                              {"file",
                               {{"filePath", path("steps.go")},
                                {"content", source},
                                {"numLines", lines},
                                {"startLine", 1},
                                {"totalLines", lines}}}};
    const std::string out = answer(event);
    ASSERT_FALSE(out.empty());
    const json file = json::parse(
        out)["hookSpecificOutput"]["updatedToolOutput"]["file"];
    const std::string text = file.at("content");
    EXPECT_TRUE(text.starts_with("[lci: outline in place of lines 1-")) << text;
    EXPECT_EQ(file.at("numLines"),
              std::count(text.begin(), text.end(), '\n') + 1);
    EXPECT_EQ(file.at("startLine"), 1);

    event["tool_response"]["file"]["startLine"] = 0;
    EXPECT_EQ(answer(event), "");
    EXPECT_EQ(file.at("totalLines"), lines);
}

TEST_F(HookEventTest, SaysNothingInDoubt) {
#ifdef _WIN32
    GTEST_SKIP() << "the test pipes the event through /bin/sh";
#endif
    const std::string source = read(path("steps.go"));
    const json good = bash("cat steps.go", source);
    ASSERT_FALSE(answer(good).empty());

    json event = good;
    event["tool_response"]["interrupted"] = true;
    EXPECT_EQ(answer(event), "") << "an interrupted command";
    event = good;
    event["tool_response"]["stderr"] = "cat: gone";
    EXPECT_EQ(answer(event), "") << "a command that complained";
    event = good;
    event["tool_response"]["persistedOutputPath"] = "/x";
    EXPECT_EQ(answer(event), "") << "output that is already a preview";
    event = good;
    event["tool_response"] = source;
    EXPECT_EQ(answer(event), "") << "a response of another shape";
    event = good;
    event["hook_event_name"] = "PostToolUseFailure";
    EXPECT_EQ(answer(event), "") << "a failed command";
    event = good;
    event["transcript_path"] = path("none.jsonl");
    EXPECT_EQ(answer(event), "") << "a session that cannot be checked";
    EXPECT_EQ(answer(bash("cat steps.go", source + "more")), "")
        << "text that is not the file's";
    EXPECT_EQ(answer(json("no event")), "");

    write("t.jsonl", call("Edit", {{"file_path", path("steps.go")}}));
    EXPECT_EQ(answer(good), "") << "a file the session edited";

    write("t.jsonl", "");
    event = good;
    event["agent_id"] = "a1";
    EXPECT_EQ(answer(event), "") << "a subagent without a transcript";
    std::filesystem::create_directories(root_ / "t/subagents");
    write("t/subagents/agent-a1.jsonl", "");
    EXPECT_NE(answer(event), "");
    write("t/subagents/agent-b2.jsonl",
          call("Edit", {{"file_path", path("steps.go")}}));
    EXPECT_EQ(answer(event), "") << "a file another subagent edited";
    EXPECT_EQ(answer(good), "") << "a file a subagent edited";
}

TEST_F(HookEventTest, IndexOfOtherContentGivesNoOutline) {
#ifdef _WIN32
    GTEST_SKIP() << "the test pipes the event through /bin/sh";
#endif
    // Without its watcher the index keeps what it first read.
    write(".lci.kdl", "index {\n  watch_mode false\n}\n");
    run({"shutdown"});
    run({"search", "Step1"});
    ASSERT_FALSE(answer(bash("cat steps.go", read(path("steps.go")))).empty());
    const std::string changed =
        read(path("steps.go")) + "func Late() int { return 1 }\n";
    write("steps.go", changed);
    EXPECT_EQ(answer(bash("cat steps.go", changed)), "");
}

}  // namespace
}  // namespace lci::cli
