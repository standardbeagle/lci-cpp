// An agent reads lci's answer in place of the file and acts on it. These
// tests index real source and hold the answers against that source: nothing
// invented, and whatever is left out is named in the answer.

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <lci/analysis/side_effect_analyzer.h>
#include <lci/config.h>
#include <lci/core/reference_tracker.h>
#include <lci/core/symbol_filter.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_context.h>
#include <lci/mcp/handlers_core.h>
#include <lci/mcp/handlers_explore.h>
#include <lci/mcp/handlers_side_effects.h>

#include "unique_temp.h"

namespace lci {
namespace {

class AnswerCompletenessTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = lci::test::unique_temp_dir("lci_answers_");
        std::filesystem::create_directories(root_);
    }
    void TearDown() override {
        index_.reset();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    void write(const std::string& path, const std::string& text) {
        std::filesystem::create_directories((root_ / path).parent_path());
        std::ofstream(root_ / path, std::ios::binary) << text;
    }

    void index() {
        config_.project.root = root_.string();
        index_ = std::make_unique<MasterIndex>(config_);
        index_->index_directory(root_.string());
    }

    nlohmann::json browse(nlohmann::json params) {
        auto result = mcp::handle_browse_file(params, *index_);
        EXPECT_FALSE(result.is_error) << result.text;
        return nlohmann::json::parse(result.text);
    }

    nlohmann::json callers(const std::string& name) {
        auto result = mcp::handle_callers({{"name", name}}, *index_);
        EXPECT_FALSE(result.is_error) << result.text;
        return nlohmann::json::parse(result.text);
    }

    nlohmann::json inspect(const std::string& name, const std::string& levels) {
        auto result = mcp::handle_inspect_symbol(
            {{"name", name}, {"levels", levels}}, *index_);
        EXPECT_FALSE(result.is_error) << result.text;
        return nlohmann::json::parse(result.text)["symbols"];
    }

    /// Of how many declarations an answer says that they share the name; 0
    /// where it says nothing.
    static int sharing(const nlohmann::json& answer) {
        if (!answer.contains("shared_name")) return 0;
        const auto& shared = answer["shared_name"];
        EXPECT_NE(shared["note"].get<std::string>().find(
                      "may belong to another declaration"),
                  std::string::npos)
            << shared;
        return shared["declarations"];
    }

    /// The files of the definitions that a callers report lists.
    static std::set<std::string> defined_in(const nlohmann::json& report) {
        std::set<std::string> out;
        for (const auto& d : report["definitions"]) {
            out.insert(std::filesystem::path(d["file_path"].get<std::string>())
                           .filename()
                           .string());
        }
        return out;
    }

    static std::set<std::string> names(const nlohmann::json& answer) {
        std::set<std::string> out;
        for (const auto& s : answer["symbols"]) out.insert(s["name"]);
        return out;
    }

    static std::set<std::string> exported(const nlohmann::json& answer) {
        std::set<std::string> out;
        for (const auto& s : answer["symbols"]) {
            if (s.at("is_exported").get<bool>()) out.insert(s["name"]);
        }
        return out;
    }

    /// "file:name" of everything the function `name` is resolved to call.
    std::set<std::string> callees(const std::string& name) {
        auto snap = index_->ref_tracker().pin();
        std::set<std::string> out;
        for (const auto& sym : snap->find_symbols_by_name(name)) {
            for (SymbolID id :
                 index_->ref_tracker().get_callee_symbols(sym->id)) {
                auto callee = snap->get_enhanced_symbol(id);
                std::filesystem::path file(
                    index_->get_file_path(callee->symbol.file_id));
                out.insert(file.filename().string() + ":" +
                           callee->symbol.name);
            }
        }
        return out;
    }

    std::filesystem::path root_;
    Config config_;
    std::unique_ptr<MasterIndex> index_;
};

using Names = std::set<std::string>;

TEST_F(AnswerCompletenessTest, BrowseSaysHowManySymbolsItLeftOut) {
    std::string src = "package main\n";
    for (int i = 0; i < 130; ++i) {
        src += "func F" + std::to_string(i) + "() {}\n";
    }
    write("many.go", src);
    index();

    auto cut = browse({{"file", "many.go"}});
    EXPECT_EQ(cut["total"], 130);
    EXPECT_EQ(cut["showing"], 100);
    EXPECT_EQ(cut["symbols"].size(), 100u);
    EXPECT_TRUE(cut["has_more"].get<bool>());
    const std::string hint = cut.value("more_hint", "");
    EXPECT_NE(hint.find("30 of 130"), std::string::npos) << hint;
    EXPECT_NE(hint.find("max=130"), std::string::npos) << hint;

    auto whole = browse({{"file", "many.go"}, {"max", 130}});
    EXPECT_EQ(whole["symbols"].size(), 130u);
    EXPECT_FALSE(whole["has_more"].get<bool>());
    EXPECT_FALSE(whole.contains("more_hint"));
}

TEST_F(AnswerCompletenessTest, BrowseMaxNamedByTheHintIsAccepted) {
    std::string src = "package main\n";
    for (int i = 0; i < 1200; ++i) {
        src += "func F" + std::to_string(i) + "() {}\n";
    }
    write("many.go", src);
    index();
    EXPECT_EQ(browse({{"file", "many.go"}, {"max", 1200}})["symbols"].size(),
              1200u);
}

TEST_F(AnswerCompletenessTest, CSharpVisibilityFollowsTheLanguage) {
    write("Service.cs", R"(namespace App;
public class Service
{
    private readonly object _gate = new();
    int _first, _second;
    protected int Shield;
    public int Open;
    public string Name { get; private set; }
    string Hidden { get; set; }
    public event Action Changed;
    event Action Quiet;
    Service() { }
    public Service(int size) { }
    void Helper() { }
    public void Run() { }
    class Nested { }
    public class Shown { }
}
class Plain { }
partial class Split { }
public record Row(string Id);
record Local(string Id);
public interface IThing { void Move(); int Size { get; } }
)");
    index();
    auto answer = browse({{"file", "Service.cs"},
                          {"max", 1000},
                          {"levels", "name,meta"}});
    const Names all = names(answer);
    const Names shown = exported(answer);
    for (const char* name : {"Service", "Open", "Name", "Changed", "Run",
                             "Shown", "Row", "IThing", "Move", "Size",
                             // its other part may say public
                             "Split"}) {
        EXPECT_TRUE(shown.count(name)) << name;
    }
    for (const char* name :
         {"_gate", "_first", "_second", "Shield", "Hidden", "Quiet", "Helper",
          "Nested", "Plain", "Local"}) {
        EXPECT_TRUE(all.count(name)) << name << " is missing";
        EXPECT_FALSE(shown.count(name)) << name << " is not exported";
    }
}

TEST_F(AnswerCompletenessTest, CSharpMembersWithoutModifierArePrivate) {
    // One file per case: the names of a class and its constructor are equal.
    write("Ctor.cs", "public class Ctor\n{\n    Ctor() { }\n}\n");
    write("Part.cs",
          "public partial class Part\n{\n    partial void OnChanged();\n"
          "    partial void OnChanged() { }\n}\n");
    index();
    int constructors = 0;
    const auto ctor = browse({{"file", "Ctor.cs"}, {"levels", "name,meta"}});
    for (const auto& s : ctor["symbols"]) {
        if (s["type"] == "class") continue;
        ++constructors;
        EXPECT_FALSE(s.at("is_exported").get<bool>()) << s.dump();
    }
    EXPECT_EQ(constructors, 1);
    auto part = browse({{"file", "Part.cs"}, {"levels", "name,meta"}});
    EXPECT_TRUE(names(part).count("OnChanged"));
    EXPECT_FALSE(exported(part).count("OnChanged"));
}

TEST_F(AnswerCompletenessTest, PrivateFieldsOfOtherLanguagesAreNotExported) {
    write("a.ts",
          "export class A {\n  private secret = 1;\n  open = 2;\n}\n");
    write("B.java",
          "public class B {\n  private int secret;\n  public int open;\n}\n");
    index();
    for (const char* file : {"a.ts", "B.java"}) {
        const Names shown = exported(
            browse({{"file", file}, {"levels", "name,meta"}}));
        EXPECT_FALSE(shown.count("secret")) << file;
        EXPECT_TRUE(shown.count("open")) << file;
    }
}

TEST_F(AnswerCompletenessTest, BrowseLeavesLocalsOutAndCountsThem) {
    write("Layout.cs", R"(public class Layout
{
    private int _width;
    public Layout() { var inCtor = 1; }
    public int Width { get { var inGetter = 2; return inGetter; } }
    public void Fit()
    {
        var bound = 3;
        Run(() => { var inLambda = 4; });
    }
}
)");
    write("layout.ts",
          "export const LIMIT = 10;\n"
          "export function fit() {\n  const bound = 3;\n  return bound;\n}\n"
          "export const wrap = () => {\n  let idx = 1;\n  return idx;\n};\n");
    write("layout.cpp",
          "int fit(int width) {\n  int bound = width;\n  return bound;\n}\n");
    write("layout.go",
          "package layout\n\nvar Limit = 1\n\nfunc Fit() int {\n"
          "\tvar bound = 2\n\treturn bound\n}\n");
    index();

    struct Case {
        const char* file;
        Names kept;
        Names locals;
    };
    const std::vector<Case> cases = {
        {"Layout.cs",
         {"Layout", "_width", "Width", "Fit"},
         {"inCtor", "inGetter", "bound", "inLambda"}},
        {"layout.ts", {"LIMIT", "fit", "wrap"}, {"bound", "idx"}},
        {"layout.cpp", {"fit"}, {"width", "bound"}},
        {"layout.go", {"Limit", "Fit"}, {"bound"}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.file);
        auto outline = browse({{"file", c.file}});
        auto full = browse({{"file", c.file}, {"locals", true}});
        const Names shown = names(outline);
        const Names all = names(full);
        for (const auto& n : c.kept) EXPECT_TRUE(shown.count(n)) << n;
        for (const auto& n : c.locals) {
            EXPECT_FALSE(shown.count(n)) << n;
            EXPECT_TRUE(all.count(n)) << n;
        }
        EXPECT_EQ(outline["locals_left_out"].get<int>(),
                  full["total"].get<int>() - outline["total"].get<int>());
        EXPECT_FALSE(full.contains("locals_left_out"));
    }
}

TEST_F(AnswerCompletenessTest, ADestructuringListsEachNameItDeclares) {
    const std::string script =
        "let {\n"
        "  file,\n"
        "  onSave: save = () => {},\n"
        "  size: { width, height = 2 },\n"
        "  [computed]: value,\n"
        "  theme = fallback,\n"
        "  ...rest\n"
        "} = $props();\n"
        "const [first, , [second], ...others] = list;\n"
        "const {} = nothing;\n";
    write("Editor.svelte", "<script lang=\"ts\">\n" + script + "</script>\n");
    write("editor.ts", script);
    write("editor.js", script);
    index();
    const std::map<std::string, int> lines = {
        {"file", 2},  {"save", 3},   {"width", 4}, {"height", 4},
        {"value", 5}, {"theme", 6},  {"rest", 7},  {"first", 9},
        {"second", 9}, {"others", 9}};
    for (const auto& [name, offset] :
         std::map<std::string, int>{
             {"Editor.svelte", 1}, {"editor.ts", 0}, {"editor.js", 0}}) {
        SCOPED_TRACE(name);
        std::map<std::string, int> got;
        const auto answer = browse({{"file", name}, {"kind", "variable"}});
        for (const auto& s : answer["symbols"])
            got[s["name"]] = s["line"].get<int>() - offset;
        EXPECT_EQ(got, lines);
    }
}

TEST_F(AnswerCompletenessTest, ATupleInCSharpListsEachNameItDeclares) {
    write("a.cs",
          "class A\n{\n    void Run()\n    {\n"
          "        var (left, (right, _)) = Pair();\n    }\n}\n");
    index();
    std::set<std::string> got;
    const auto answer =
        browse({{"file", "a.cs"}, {"kind", "variable"}, {"locals", true}});
    for (const auto& s : answer["symbols"]) got.insert(s["name"]);
    EXPECT_TRUE(got.contains("left")) << answer.dump();
    EXPECT_TRUE(got.contains("right")) << answer.dump();
}

TEST_F(AnswerCompletenessTest, AttributesOfSelfAreListed) {
    write("session.py",
          "class Session:\n"
          "    def __init__(self):\n"
          "        self.user = None\n"
          "        self._token = None\n"
          "    def login(self, user):\n"
          "        self.user = user\n"
          "        self.since = 1\n");
    index();
    const auto outline = browse({{"file", "session.py"},
                                 {"kind", "field"},
                                 {"levels", "name,meta"}});
    EXPECT_EQ(names(outline), (Names{"user", "_token", "since"}));
    EXPECT_EQ(exported(outline), (Names{"user", "since"}));
    EXPECT_EQ(outline["total"], 3);
    const auto listed = mcp::handle_list_symbols(
        {{"kind", "field"}, {"file", "session.py"}}, *index_);
    EXPECT_EQ(names(nlohmann::json::parse(listed.text)), names(outline));
    const auto found = index_->ref_tracker().pin()->find_symbols_by_name("user");
    EXPECT_TRUE(std::any_of(found.begin(), found.end(), [](const auto& s) {
        return s->symbol.type == SymbolType::Field && s->symbol.line == 3;
    }));
}

TEST_F(AnswerCompletenessTest, FunctionsOfAnObjectLiteralAreListed) {
    const std::string script =
        "export const door = {\n"
        "  open() {},\n"
        "  close: () => {},\n"
        "  size: 3,\n"
        "};\n";
    write("door.ts", script);
    write("door.js", script);
    index();
    for (const char* file : {"door.ts", "door.js"}) {
        SCOPED_TRACE(file);
        EXPECT_EQ(names(browse({{"file", file}})),
                  (Names{"door", "open", "close"}));
        const auto listed = mcp::handle_list_symbols(
            {{"kind", "method"}, {"file", file}}, *index_);
        EXPECT_EQ(names(nlohmann::json::parse(listed.text)),
                  (Names{"open", "close"}));
    }
    EXPECT_EQ(index_->ref_tracker().pin()->find_symbols_by_name("close").size(),
              2u);
}

TEST_F(AnswerCompletenessTest, AFunctionInAnObjectLiteralIsNotOfTheClassAround) {
    write("form.ts",
          "class Form {\n"
          "  bind() {\n"
          "    connect({ save: () => {} });\n"
          "  }\n"
          "  submit() { this.save(); }\n"
          "  save() { store(); }\n"
          "}\n"
          "function store() {}\n");
    index();
    auto snap = index_->ref_tracker().pin();
    for (const auto& sym : snap->find_symbols_by_name("submit")) {
        std::vector<int> lines;
        for (SymbolID id : index_->ref_tracker().get_callee_symbols(sym->id))
            lines.push_back(snap->get_enhanced_symbol(id)->symbol.line);
        EXPECT_EQ(lines, std::vector<int>{6});
    }
}

TEST_F(AnswerCompletenessTest, AnUnknownKindIsAnErrorNotEveryKind) {
    write("a.cs", "public class A\n{\n    public int Size { get; set; }\n}\n");
    index();
    for (const char* kind : {"propperty", "func,propperty"}) {
        SCOPED_TRACE(kind);
        const std::vector<mcp::ToolResult> results = {
            mcp::handle_browse_file({{"file", "a.cs"}, {"kind", kind}},
                                    *index_),
            mcp::handle_list_symbols({{"kind", kind}}, *index_),
            mcp::handle_inspect_symbol({{"name", "A"}, {"type", kind}},
                                       *index_)};
        for (const auto& r : results) {
            EXPECT_TRUE(r.is_error) << r.text;
            EXPECT_NE(r.text.find("propperty"), std::string::npos) << r.text;
            EXPECT_NE(r.text.find("property"), std::string::npos) << r.text;
        }
    }
    EXPECT_EQ(names(browse({{"file", "a.cs"}, {"kind", "property"}})),
              Names{"Size"});
}

TEST_F(AnswerCompletenessTest, EveryKindInAnAnswerCanBeAskedFor) {
    for (int i = 0; i < kSymbolTypeCount; ++i) {
        const auto type = static_cast<SymbolType>(i);
        const std::string name(to_string(type));
        std::string error;
        const auto kinds = parse_symbol_kinds(name, error);
        EXPECT_EQ(error, "") << name;
        EXPECT_TRUE(!kinds.empty() && kind_matches(type, kinds)) << name;
    }
}

TEST_F(AnswerCompletenessTest, CallTreeStaysInItsLanguage) {
    write("web/desktop.ts",
          "export interface Desktop { id: string; }\n"
          "export class DesktopLayout { id = ''; }\n");
    write("src/Types.cs",
          "public record Desktop(string Id);\n");
    write("src/Secrets.cs",
          "public class Secrets\n{\n    public int List() { return 0; }\n}\n");
    write("src/Service.cs", R"(public class Service
{
    public void Persist()
    {
        var d = new Desktop("a");
        var l = new DesktopLayout();
        var all = new List<string>();
    }
}
)");
    index();
    // DesktopLayout exists in TypeScript only and List<T> not at all: neither
    // has a target here, and none is better than a wrong one.
    EXPECT_EQ(callees("Persist"), Names{"Types.cs:Desktop"});
}

TEST_F(AnswerCompletenessTest, TypeScriptAndSvelteAreOneFamily) {
    write("store.ts",
          "export class Store {\n  load() { return 1; }\n}\n");
    write("App.svelte",
          "<script lang=\"ts\">\nimport { Store } from './store';\n"
          "function start() {\n  const s = new Store();\n  s.load();\n}\n"
          "</script>\n<p>hi</p>\n");
    index();
    EXPECT_TRUE(callees("start").count("store.ts:load"));
}

TEST_F(AnswerCompletenessTest, ACallWithoutReceiverReachesNoMember) {
    write("timer.ts",
          "export class Timer {\n  clearTimeout() { return 1; }\n"
          "  restart() { this.clearTimeout(); clearTimeout(3); }\n}\n");
    write("pin.ts",
          "export class Pin {\n  onpaste = () => {\n"
          "    const newValue = () => 1;\n    newValue();\n  };\n}\n");
    write("agent.ts",
          "export function stopAgent() { clearTimeout(1); blink(); }\n");
    write("lamp.ts", "export class Lamp {\n  blink = () => 1;\n}\n");
    write("delay.ts", "export function delay(ms: number) { return ms; }\n");
    write("runtime.ts",
          "import {setTimeout  as  delay} from 'node:timers/promises';\n"
          "export function withinTwoSeconds() { return delay(2000); }\n"
          "export function ofAnother(o: any) { o.delay(); o.setTimeout(); }\n");
    write("late.ts", "export class Late {\n  setTimeout() { return 1; }\n}\n");
    write("own.ts",
          "import {delay} from './delay';\n"
          "export function withinOne() { return delay(1000); }\n");
    write("box.py",
          "class Box:\n    def shrink(self):\n        def once():\n"
          "            return 1\n        return once()\n");
    write("rules.py",
          "class Rules:\n    def make():\n        return []\n\n"
          "    ALL = make()\n\n    def parse(self, rules=make()):\n"
          "        return rules\n\n    def again(self):\n"
          "        return make()\n");
    write("use.py", "def squeeze():\n    return shrink()\n");
    write("a/box.go",
          "package a\n\ntype Box struct{}\n\nfunc (b *Box) Drain() {}\n");
    write("a/use.go", "package a\n\nfunc Empty() { Drain() }\n");
    index();
    EXPECT_EQ(callees("stopAgent"), Names{});
    EXPECT_EQ(callers("newValue")["total_call_sites"], 1);
    EXPECT_EQ(callees("restart"), Names{"timer.ts:clearTimeout"});
    // The function `delay` of the project is not the one of the runtime.
    EXPECT_EQ(callees("withinTwoSeconds"), Names{});
    EXPECT_EQ(callees("withinOne"), Names{"delay.ts:delay"});
    EXPECT_EQ(callees("ofAnother"), Names{});
    EXPECT_EQ(callees("squeeze"), Names{});
    // In the body of a class its functions have bare names, in a method not.
    EXPECT_EQ(callers("make")["total_call_sites"], 2);
    EXPECT_EQ(callees("again"), Names{});
    EXPECT_EQ(callees("shrink"), Names{"box.py:once"});
    EXPECT_EQ(callees("Empty"), Names{});
}

TEST_F(AnswerCompletenessTest, ACallInALocalsInitializerBelongsToItsFunction) {
    // The variable is the smallest symbol around the call, but it calls
    // nothing: crediting it drops the call from the function's tree.
    write("A.cs", R"(public class A
{
    public int Helper() { return 1; }
    public int Outer()
    {
        var got = Helper();
        return got;
    }
}
)");
    write("a.ts",
          "export function helperTs() { return 1; }\n"
          "export function outerTs() {\n  const got = helperTs();\n"
          "  return got;\n}\n");
    write("A.svelte",
          "<script lang=\"ts\">\nfunction helperSv() { return 1; }\n"
          "function outerSv() {\n  const got = helperSv();\n"
          "  return got;\n}\n</script>\n<p>hi</p>\n");
    write("a.go",
          "package a\n\nfunc helperGo() int { return 1 }\n\n"
          "func outerGo() int {\n\tvar got = helperGo()\n\treturn got\n}\n");
    write("a.py",
          "def helper_py():\n    return 1\n\n\ndef outer_py():\n"
          "    got = helper_py()\n    return got\n");
    write("a.cpp",
          "int helper_cpp() { return 1; }\n"
          "int outer_cpp() {\n  int got = helper_cpp();\n  return got;\n}\n");
    index();
    EXPECT_EQ(callees("Outer"), Names{"A.cs:Helper"});
    EXPECT_EQ(callees("outerTs"), Names{"a.ts:helperTs"});
    EXPECT_EQ(callees("outerSv"), Names{"A.svelte:helperSv"});
    EXPECT_EQ(callees("outerGo"), Names{"a.go:helperGo"});
    EXPECT_EQ(callees("outer_py"), Names{"a.py:helper_py"});
    EXPECT_EQ(callees("outer_cpp"), Names{"a.cpp:helper_cpp"});
    EXPECT_EQ(callers("helperTs")["callers"][0]["caller"], "outerTs");
}

constexpr const char* kLayoutService = R"(public class LayoutService
{
    public void MoveProcess(int id) { }
}
)";

TEST_F(AnswerCompletenessTest, CallersCountsTheOnlyMethodsDynamicCalls) {
    write("LayoutService.cs", kLayoutService);
    write("Host.cs", R"(public class Host
{
    private readonly LayoutService _layout;
    public void First() { _layout.MoveProcess(1); }
    public void Second() { _layout.MoveProcess(2); }
}
)");
    write("other.ts", "export function go(x: any) { x.MoveProcess(3); }\n");
    index();
    auto report = callers("MoveProcess");
    const std::string summary = report["summary"];
    const int found = report["total_call_sites"].get<int>() +
                      report.value("dynamic_count", 0);
    EXPECT_EQ(found, 2) << report.dump(2);
    EXPECT_EQ(summary.find("0 callers"), std::string::npos) << summary;
    EXPECT_NE(summary.find("2 probable call sites"), std::string::npos)
        << summary;
    EXPECT_EQ(report["dynamic_certainty"], "probable");
    // The TypeScript call is no candidate, and the answer says it was seen.
    EXPECT_EQ(report["other_language_call_sites"], 1);
    EXPECT_NE(summary.find("1 call site of the same name in other languages"),
              std::string::npos)
        << summary;
}

TEST_F(AnswerCompletenessTest, CallersOfASharedNameAreOnlyPossible) {
    write("LayoutService.cs", kLayoutService);
    write("Other.cs",
          "public class Other\n{\n    public void MoveProcess() { }\n}\n");
    write("Host.cs", R"(public class Host
{
    public void First() { Find().MoveProcess(1); }
}
)");
    index();
    auto report = callers("MoveProcess");
    EXPECT_EQ(report["dynamic_certainty"], "possible") << report.dump(2);
    const std::string summary = report["summary"];
    EXPECT_NE(summary.find("1 possible call site "), std::string::npos)
        << summary;
}

TEST_F(AnswerCompletenessTest, AnInterfaceMethodIsNoSecondImplementation) {
    write("a.cs", R"(public interface ILayout { void MoveCs(int id); }
public abstract class Base { public abstract void MoveCs(int id); }
public class Layout : ILayout { public void MoveCs(int id) => Go(id); }
public class Host
{
    private readonly ILayout _layout;
    public void First() { _layout.MoveCs(1); }
}
)");
    write("A.java",
          "interface ILayout { void moveJava(int id); }\n"
          "class Layout implements ILayout {\n"
          "  public void moveJava(int id) { }\n}\n"
          "class Host {\n  void first() { find().moveJava(1); }\n}\n");
    write("a.php",
          "<?php\ninterface ILayout { function movePhp($id); }\n"
          "class Layout implements ILayout {\n"
          "  public function movePhp($id) { }\n}\n"
          "class Host {\n  function first() { $this->find()->movePhp(1); }\n"
          "}\n");
    write("a.kt",
          "interface ILayout { fun moveKt(id: Int) }\n"
          "class Layout : ILayout {\n  override fun moveKt(id: Int) { }\n}\n"
          "class Host {\n  fun first() { find().moveKt(1) }\n}\n");
    index();
    for (const char* name : {"MoveCs", "moveJava", "movePhp", "moveKt"}) {
        auto report = callers(name);
        EXPECT_EQ(report["dynamic_certainty"], "probable")
            << name << "\n" << report.dump(2);
    }
}

TEST_F(AnswerCompletenessTest, AConstructorIsCountedWithItsType) {
    write("Service.cs",
          "public class Service\n{\n    public Service(int x) { }\n}\n"
          "public class Host\n{\n"
          "    public void First() { Find().Service(1); }\n}\n");
    index();
    auto report = callers("Service");
    EXPECT_EQ(report["dynamic_certainty"], "probable") << report.dump(2);
}

TEST_F(AnswerCompletenessTest, CppMethodsOfOtherClassesShareTheName) {
    // An untyped x->clear() may mean any of them, in the class body or out of
    // it, however the question names the method.
    write("a.cpp",
          "struct A { void clear(); };\nvoid A::clear() { }\n"
          "struct B { void clear(); };\nvoid B::clear() { }\n"
          "struct C { void wipe(); };\nvoid C::wipe() { }\n"
          "struct D { void reset() { } };\n"
          "struct E { void reset(); };\nvoid E::reset() { }\n"
          "void go(A* x, C* y, D* z) {\n"
          "  x->clear();\n  y->wipe();\n  z->reset();\n}\n");
    index();
    for (const char* name : {"A::clear", "clear", "E::reset", "reset"}) {
        auto report = callers(name);
        EXPECT_EQ(report["dynamic_certainty"], "possible")
            << name << "\n" << report.dump(2);
    }
    EXPECT_EQ(callers("reset")["definitions"].size(), 2u);
    for (const char* name : {"C::wipe", "wipe"}) {
        auto report = callers(name);
        EXPECT_EQ(report["dynamic_certainty"], "probable")
            << name << "\n" << report.dump(2);
    }
}

TEST_F(AnswerCompletenessTest, ANameInAnotherLanguageHidesNoCppMethod) {
    write("ui.ts",
          "export function clear() {}\nexport function Foo() {}\n");
    write("cache.cpp",
          "struct Cache { void clear(); };\nvoid Cache::clear() { }\n"
          "void flush(Cache* p) {\n  Cache c;\n  c.clear();\n"
          "  p->clear();\n}\n"
          "Foo::Foo() { }\nvoid make(Bar* x) { x->Foo(); }\n");
    index();
    auto report = callers("clear");
    EXPECT_EQ(report["definitions"].size(), 2u) << report.dump(2);
    EXPECT_EQ(report["total_call_sites"], 1) << report.dump(2);
    EXPECT_EQ(report.value("dynamic_count", 0), 1);
    EXPECT_FALSE(report.contains("other_language_call_sites"));
    // The class is not in the index: its constructor is the implementation.
    EXPECT_EQ(callers("Foo::Foo")["dynamic_certainty"], "probable")
        << callers("Foo::Foo").dump(2);
}

TEST_F(AnswerCompletenessTest, ANativeMethodIsAnImplementation) {
    write("A.java",
          "class A {\n\t@Deprecated\n\tnative void runJava();\n"
          "  void first() { find().runJava(); }\n}\n"
          "abstract class B {\n"
          "  @SuppressWarnings(\"use native code\") abstract void goJava();\n"
          "}\n"
          "class C extends B {\n  void goJava() { }\n"
          "  void second() { find().goJava(); }\n}\n");
    write("a.kt",
          "class K {\n  @JsName(\"foo\")\n  external fun runKt()\n"
          "  fun first() { find().runKt() }\n}\n");
    index();
    for (const char* name : {"runJava", "goJava", "runKt"}) {
        auto report = callers(name);
        EXPECT_EQ(report["dynamic_certainty"], "probable")
            << name << "\n" << report.dump(2);
    }
}

TEST_F(AnswerCompletenessTest, InspectCountsCallsOfItsOwnLanguage) {
    write("Service.cs",
          "public class Service\n{\n    public void Save() { }\n}\n");
    write("Host.cs",
          "public class Host\n{\n"
          "    public void First() { Find().Save(); }\n}\n");
    write("editor.ts", "export function Save() { return 1; }\n");
    index();
    auto result = mcp::handle_inspect_symbol(
        {{"name", "Save"}, {"levels", "name,meta"}}, *index_);
    ASSERT_FALSE(result.is_error) << result.text;
    const auto answer = nlohmann::json::parse(result.text);
    int seen = 0;
    for (const auto& s : answer["symbols"]) {
        ++seen;
        const std::string file = s.value("file_path", s.value("file", ""));
        if (file.ends_with(".ts")) {
            EXPECT_FALSE(s.contains("dynamic_callers")) << s.dump(2);
        } else {
            EXPECT_EQ(s.value("dynamic_callers", 0), 1) << s.dump(2);
            EXPECT_EQ(s.value("dynamic_certainty", ""), "probable");
        }
    }
    EXPECT_EQ(seen, 2) << result.text;
}

TEST_F(AnswerCompletenessTest, CallersWithoutAnySiteStillSaysNone) {
    write("LayoutService.cs", kLayoutService);
    index();
    EXPECT_EQ(callers("MoveProcess")["summary"], "0 callers, 0 call sites");
}

TEST_F(AnswerCompletenessTest, ACppMemberIsFoundByItsBareName) {
    write("a.cc",
          "namespace n {\nvoid Log::Open() {}\nvoid Store::Open() {}\n"
          "void Store::Close() {}\n}\n");
    index();
    const auto lines = [](const nlohmann::json& found) {
        std::set<int> out;
        for (const auto& s : found) out.insert(s["line"].get<int>());
        return out;
    };
    auto result = mcp::handle_inspect_symbol({{"name", "Open"}}, *index_);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(lines(nlohmann::json::parse(result.text)["symbols"]),
              (std::set<int>{2, 3}));

    result = mcp::handle_get_context({{"name", "Close"}}, *index_);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(lines(nlohmann::json::parse(result.text)["contexts"]),
              (std::set<int>{4}));
}

TEST_F(AnswerCompletenessTest, ACallOnAnEmbeddedTypeFindsItsMethod) {
    write("model.go",
          "package p\n\ntype Model struct{ data map[string]string }\n\n"
          "func (m *Model) Set(k, v string) { m.data[k] = v }\n");
    write("other.go",
          "package p\n\ntype Other struct{}\n\n"
          "func (o *Other) Set(k, v string) {}\n");
    write("origin.go",
          "package p\n\ntype Origin struct {\n\t*Model\n}\n\n"
          "func (o *Origin) SetName(v string) { o.Set(\"name\", v) }\n");
    index();
    auto snap = index_->ref_tracker().pin();
    for (const auto& sym : snap->find_symbols_by_name("Set")) {
        const auto path = index_->get_file_path(sym->symbol.file_id);
        EXPECT_EQ(sym->incoming_ref_count, path.ends_with("model.go") ? 1 : 0)
            << path;
    }
}

TEST_F(AnswerCompletenessTest, TreeHoldsTheCallsOfFunctionLiterals) {
    write("a.go",
          "package a\n\nfunc Next() {}\n\nfunc Log() {}\n\n"
          "func Handler() func() {\n\treturn func() {\n"
          "\t\tdefer func() { Log() }()\n\t\tNext()\n\t}\n}\n");
    index();
    auto handler = index_->ref_tracker().pin()->find_symbol_by_name("Handler");
    ASSERT_NE(handler, nullptr);
    const auto tree =
        index_->ref_tracker().build_function_tree(handler->id, 1, {});
    std::set<std::string> calls;
    for (const auto& child : tree.children) calls.insert(child.name);
    EXPECT_EQ(calls, (std::set<std::string>{"Log", "Next"}));
}

TEST_F(AnswerCompletenessTest, BrowseListsDeclarationsAndCountsForwardClasses) {
    write("util.h",
          "class Edge;\nclass Edge* edge;\n"
          "#define NORETURN\nNORETURN void Fatal(const char* msg, ...);\n"
          "int size, *Find(int), (*done)(int);\n"
          "struct Plan {\n  bool more() const;\n  int left;\n"
          "  void stop() { Plan other(left); }\n"
          "  Plan(int);\n  ~Plan();\n  FRIEND_TEST(Suite, Case);\n};\n");
    write("a.ts",
          "export function size(x: string): number;\n"
          "export function size(x: number): number;\n"
          "export function size(x: any): number { return 1; }\n"
          "interface Shape { area(): number }\n"
          "abstract class S { abstract area(): number; }\n"
          "declare module \"m\" { export function f(x: string): void; }\n");
    write("a.go", "package a\n\nfunc Run() {}\n");
    index();
    // "line type name" of what is marked as a declaration.
    const auto declared = [](const nlohmann::json& answer) {
        std::set<std::string> out;
        for (const auto& s : answer["symbols"]) {
            if (!s.value("declaration", false)) continue;
            out.insert(std::to_string(s["line"].get<int>()) + " " +
                       s["type"].get<std::string>() + " " +
                       s["name"].get<std::string>());
        }
        return out;
    };
    const Names in_header = {"4 function Fatal", "5 function Find",
                             "7 method more", "10 constructor Plan",
                             "11 method ~Plan"};
    const auto header = browse({{"file", "util.h"}});
    EXPECT_EQ(declared(header), in_header) << header;
    EXPECT_TRUE(names(header).contains("stop"));
    // `class Edge;` has no symbol: there is nothing in it to find.
    EXPECT_EQ(header.value("declarations_without_body", 0), 1);
    const auto listed = nlohmann::json::parse(
        mcp::handle_list_symbols({{"file", "util.h"}}, *index_).text);
    EXPECT_EQ(declared(listed), in_header) << listed;
    EXPECT_EQ(listed.value("declarations_without_body", 0), 1);

    const auto script = browse({{"file", "a.ts"}});
    EXPECT_EQ(declared(script),
              (Names{"1 function size", "2 function size", "5 method area",
                     "6 function f"}))
        << script;
    EXPECT_FALSE(script.contains("declarations_without_body"));
    EXPECT_FALSE(
        browse({{"file", "a.go"}}).contains("declarations_without_body"));
}

// A header declares what a source file defines: a call means the definition.
TEST_F(AnswerCompletenessTest, ACallReachesTheDefinitionNotItsPrototype) {
    write("a/util.h",
          "int Find(int);\nnamespace app { int Seek(int); }\n"
          "struct Plan {\n  Plan(int);\n  void Stop();\n  void Go();\n"
          "  void Go(int);\n};\n");
    write("z/util.cc",
          "int Find(int a) { return a; }\nint app::Seek(int a) { return a; }\n"
          "Plan::Plan(int a) {}\nvoid Plan::Stop() {}\n"
          "void Plan::Go() { Stop(); }\nvoid Plan::Go(int n) { Go(); }\n");
    write("a/main.cc",
          "int Find(int);\n"
          "void Use() { Find(1); Seek(2); Plan* p = new Plan(1); p->Stop(); }\n"
          "void Typed() { Plan plan(2); plan.Go(3); }\n");
    write("a/size.ts",
          "export function size(x: string): number;\n"
          "export function size(x: any): number { return 1; }\n"
          "export function useSize() { return size(\"a\"); }\n");
    index();
    EXPECT_EQ(callees("Use"),
              (Names{"util.cc:Find", "util.cc:app::Seek", "util.cc:Plan::Plan",
                     "util.cc:Plan::Stop"}));
    EXPECT_EQ(callees("Typed"), (Names{"util.cc:Plan::Go"}));
    EXPECT_EQ(callees("Plan::Go"),
              (Names{"util.cc:Plan::Stop", "util.cc:Plan::Go"}));
    auto snap = index_->ref_tracker().pin();
    const auto sizes = snap->find_symbols_by_name("size");
    ASSERT_EQ(sizes.size(), 2u);
    for (const auto& sym : sizes) {
        EXPECT_EQ(sym->incoming_ref_count, sym->symbol.line == 2 ? 1 : 0)
            << "line " << sym->symbol.line;
    }
}

// A test defines a stand-in for a library that is not in the index. Production
// code does not run it, but the test does.
TEST_F(AnswerCompletenessTest, AStubInATestIsNoBodyForProductionCode) {
    write("include/ext.h",
          "namespace ext { int Seek(int); }\nint Load(int);\n");
    write("tests/ext_stub.cc",
          "int ext::Seek(int a) { return 0; }\nint Load(int a) { return 0; }\n"
          "void Check() { Seek(1); Load(1); }\n");
    write("src/main.cc", "void Use() { Seek(1); Load(1); }\n");
    index();
    EXPECT_EQ(callees("Use"), (Names{"ext.h:Seek", "ext.h:Load"}));
    EXPECT_EQ(callees("Check"),
              (Names{"ext_stub.cc:ext::Seek", "ext_stub.cc:Load"}));
    // Both calls count, and what each of them reaches is listed.
    for (const char* name : {"Seek", "Load"}) {
        const auto report = callers(name);
        EXPECT_EQ(report["total_call_sites"], 2) << report;
        EXPECT_EQ(defined_in(report), (Names{"ext.h", "ext_stub.cc"}))
            << report;
    }

    // The real body arrives while the index follows the changes on the disk.
    write("src/ext.cc", "int ext::Seek(int a) { return a; }\n");
    index_->index_file((root_ / "src/ext.cc").string());
    EXPECT_EQ(callees("Use"), (Names{"ext.cc:ext::Seek", "ext.h:Load"}));
}

TEST_F(AnswerCompletenessTest, AMockDoesNotHideTheRealBodyFromProductionCode) {
    write("include/ext.h", "namespace ext { int Seek(int); }\n");
    write("src/ext.cc", "int ext::Seek(int a) { return a; }\n");
    write("tests/ext_mock.cc",
          "int ext::Seek(int a) { return 0; }\nvoid Check() { Seek(1); }\n");
    write("src/main.cc", "void Use() { Seek(1); }\n");
    index();
    EXPECT_EQ(callees("Use"), (Names{"ext.cc:ext::Seek"}));
    // Which of the two a test is linked with is not known.
    EXPECT_EQ(callees("Check"), (Names{"ext.h:Seek"}));
    const auto report = callers("Seek");
    EXPECT_EQ(report["total_call_sites"], 2) << report;
    EXPECT_EQ(defined_in(report), (Names{"ext.cc", "ext_mock.cc"})) << report;
}

TEST_F(AnswerCompletenessTest, ACallReachesThePrototypeWithoutADefinition) {
    write("lib.h",
          "int Find(int);\nstruct Plan {\n  void Stop();\n};\n"
          "struct Other {\n  void Halt();\n};\n");
    write("main.cc",
          "void Use(Plan p) { Find(1); }\n"
          "void Typed() { Plan plan; plan.Stop(); }\n"
          // No receiver, and not in Other: some other Halt.
          "void Bare() { Halt(); }\n"
          // The type of the receiver is unknown.
          "void Unknown() { made().Stop(); }\n");
    // Two types named Iterator: which one is meant is not known.
    write("iterator.h",
          "class Iterator {\n  virtual bool Valid() = 0;\n};\n"
          "class List {\n  class Iterator {\n    bool Valid();\n  };\n};\n"
          "bool List::Iterator::Valid() { return true; }\n");
    write("other.h", "class Iterator {\n  virtual bool Valid() = 0;\n};\n");
    write("iterate.cc", "bool Walk(Iterator* it) { return it->Valid(); }\n");
    // The macro hides the class Cursor, not the one in Table.
    write("cursor.h",
          "class EXPORTED Cursor {\n  virtual bool Good() = 0;\n};\n"
          "class Table {\n  class Cursor {\n    bool Good();\n  };\n};\n"
          "bool Table::Cursor::Good() { return true; }\n");
    write("scan.cc", "bool Scan(Cursor* it) { return it->Good(); }\n");
    // TypeScript reaches a member only through `this`.
    write("a.ts",
          "declare class Shape {\n  inspect(): void;\n}\n"
          "class Box {\n  open(): void;\n  open(x?: any): void { inspect(); }\n"
          "}\n");
    index();
    EXPECT_EQ(callees("Use"), (Names{"lib.h:Find"}));
    EXPECT_EQ(callees("open"), Names{});
    EXPECT_FALSE(callees("Walk").contains("iterator.h:List::Iterator::Valid"));
    EXPECT_FALSE(callees("Scan").contains("cursor.h:Table::Cursor::Good"));
    EXPECT_EQ(callees("Typed"), (Names{"lib.h:Stop"}));
    EXPECT_EQ(callees("Bare"), Names{});
    EXPECT_EQ(callees("Unknown"), Names{});
    const auto report = callers("Find");
    EXPECT_EQ(report["total_call_sites"], 1) << report;
    EXPECT_NE(report.dump().find("\"declaration\":true"), std::string::npos)
        << report;

    // The definition arrives while the index follows the changes on the disk.
    write("lib.cc", "int Find(int a) { return a; }\n");
    index_->index_file((root_ / "lib.cc").string());
    EXPECT_EQ(callees("Use"), (Names{"lib.cc:Find"}));
}

// `friend` declares a function outside of the class that it stands in.
TEST_F(AnswerCompletenessTest, AFriendIsNoMemberOfItsClass) {
    write("box.h",
          "namespace ns {\nstruct Box {\n  friend void Helper(const Box&);\n"
          "};\n}\n");
    write("box.cc", "void ns::Helper(const Box& box) {}\n");
    write("main.cc",
          "void Use(const ns::Box& box) { Helper(box); }\n"
          "void Typed() { Box box; box.Helper(); }\n");
    index();
    EXPECT_EQ(callees("Use"), (Names{"box.cc:ns::Helper"}));
    EXPECT_EQ(callees("Typed"), Names{});
    const auto snap = index_->ref_tracker().pin();
    for (const auto& helper : snap->find_symbols_by_name("Helper")) {
        EXPECT_NE(helper->receiver_type, "Box");
    }
}

// In a class, a template wraps another node than a plain member has.
TEST_F(AnswerCompletenessTest, AMemberTemplateBelongsToItsClass) {
    write("service.h",
          "struct Service {\n  template <typename T>\n  void handle(T x);\n"
          "};\n");
    write("service.cc",
          "template <typename T>\nvoid Service::handle(T x) {}\n"
          "void Use() { Service s; s.handle(1); }\n");
    write("other.cc", "void Unrelated() { handle(1); }\n");
    index();
    EXPECT_EQ(callees("Use"), (Names{"service.cc:Service::handle"}));
    EXPECT_EQ(callees("Unrelated"), Names{});
}

TEST_F(AnswerCompletenessTest, EachPrototypeOfAStatementHasItsParameters) {
    write("both.h", "struct Both {\n  void One(int), Two(int, int);\n};\n");
    write("both.cc",
          "void Both::One(int a) {}\nvoid Both::Two(int a, int b) {}\n"
          "void Use() { Both both; both.Two(1, 2); }\n");
    index();
    EXPECT_EQ(callees("Use"), (Names{"both.cc:Both::Two"}));
    const auto snap = index_->ref_tracker().pin();
    const auto two = snap->find_symbols_by_name("Two");
    ASSERT_EQ(two.size(), 2u);
    EXPECT_EQ(two[1]->parameter_count, 2);
}

TEST_F(AnswerCompletenessTest, AClassDoesNotExtendAFunction) {
    write("base.ts", "declare function Base(): void;\n");
    write("child.ts", "class Child extends Base {}\n");
    index();
    const auto snap = index_->ref_tracker().pin();
    const auto base = snap->find_symbols_by_name("Base");
    ASSERT_EQ(base.size(), 1u);
    EXPECT_TRUE(snap->get_symbol_references(base[0]->id, "incoming").empty());
}

// A name means its code first, then the places that only declare it.
TEST_F(AnswerCompletenessTest, TheDefinitionStandsBeforeItsPrototype) {
    write("a.h",
          "/// Finds it.\nint Find(int);\nstruct Plan {\n  Plan(int);\n"
          "  void Stop();\n};\n");
    write("b.cc",
          "int total;\nint Find(int a) { total = a; return a; }\n"
          "void Plan::Stop() {}\n");
    index();
    SearchOptions all;
    all.declaration_only = true;
    const auto found = index_->search_with_options("Find", all);
    ASSERT_EQ(found.size(), 2u);
    EXPECT_NE(found[0].path.find("b.cc"), std::string::npos) << found[0].path;
    EXPECT_NE(found[1].path.find("a.h"), std::string::npos) << found[1].path;

    const auto snap = index_->ref_tracker().pin();
    const auto stop = snap->find_symbols_by_name("Stop");
    ASSERT_EQ(stop.size(), 2u);
    EXPECT_EQ(stop[0]->symbol.name, "Plan::Stop");
    EXPECT_TRUE(stop[1]->symbol.declaration_only);

    SideEffectAnalyzer effects("cpp");
    effects.populate_from_index(*index_);
    const auto said = mcp::handle_side_effects(
        {{"mode", "symbol"}, {"symbol_name", "Find"}}, effects, index_.get());
    EXPECT_EQ(nlohmann::json::parse(said.text).value("total_count", 0), 1)
        << said.text;

    const auto context = nlohmann::json::parse(
        mcp::handle_get_context({{"name", "Find"}}, *index_).text);
    ASSERT_EQ(context["contexts"].size(), 2u) << context;
    EXPECT_FALSE(context["contexts"][0].contains("declaration")) << context;
    EXPECT_TRUE(context["contexts"][1].value("declaration", false)) << context;

    // `Plan` in a.h is the class, not its constructor.
    std::ofstream(root_ / "manifest.json")
        << R"({"r":[{"f":"a.h","s":"Plan"},{"s":"Find"}]})";
    const auto loaded = nlohmann::json::parse(
        mcp::handle_context({{"operation", "load"},
                             {"from_file", "manifest.json"}},
                            *index_, root_.string())
            .text);
    ASSERT_EQ(loaded["refs"].size(), 2u) << loaded;
    EXPECT_EQ(loaded["refs"][0]["source"].get<std::string>().rfind("struct", 0),
              0u)
        << loaded;
    EXPECT_NE(loaded["refs"][1]["source"].get<std::string>().find("return a"),
              std::string::npos)
        << loaded;
}

TEST_F(AnswerCompletenessTest, CppReferencesHaveNamesAndTypes) {
    write("a.cc",
          "struct Log {\n  void Open() {}\n"
          "  const int& Count() const { return n; }\n  int n;\n};\n"
          "Log& Shared() { static Log log; return log; }\n"
          "void Use() { Log& log = Shared(); log.Open(); }\n");
    write("b.cc", "struct Store {\n  void Open() {}\n};\n");
    index();
    const auto listed = names(browse({{"file", "a.cc"}}));
    EXPECT_TRUE(listed.contains("Count"));
    EXPECT_TRUE(listed.contains("Shared"));
    EXPECT_EQ(callees("Use"),
              (std::set<std::string>{"a.cc:Open", "a.cc:Shared"}));
}

// A file too big for the indexer's parser is not parsed per request either.
TEST_F(AnswerCompletenessTest, BrowseParsesNoFileTheIndexerRefused) {
    write("small.h", "int Find(int);\n");
    write("big.h", "int Find(int);\n" + std::string(4096, '\n'));
    write("big.json", "{}\n" + std::string(4096, '\n'));
    config_.index.max_parse_file_size = 1024;
    index();
    EXPECT_EQ(names(browse({{"file", "small.h"}})), Names{"Find"});
    const auto big = browse({{"file", "big.h"}});
    EXPECT_FALSE(big.contains("declarations_without_body"));
    // No symbols listed is not "no symbols".
    EXPECT_EQ(big.value("symbols_unknown", ""), "oversize");
    EXPECT_FALSE(browse({{"file", "small.h"}}).contains("symbols_unknown"));
    EXPECT_EQ(browse({{"file", "big.json"}}).value("symbols_unknown", ""),
              "unsupported_grammar");
}

TEST_F(AnswerCompletenessTest, BrowseTakesTheWholePathAtItsWord) {
    write("examples/tests/conftest.py", "def example():\n    pass\n");
    write("tests/conftest.py", "def app():\n    pass\n");
    write("obj/left_out.py", "def gone():\n    pass\n");
    config_.exclude.push_back("**/obj/**");
    index();
    const auto own = browse({{"file", "tests/conftest.py"}});
    EXPECT_EQ(names(own), std::set<std::string>{"app"});
    EXPECT_FALSE(own.contains("ambiguous"));
    EXPECT_EQ(browse({{"file", "conftest.py"}}).value("ambiguous_total", 0), 2);

    const std::string left_out =
        browse({{"file", "obj/left_out.py"}}).value("reason", "");
    EXPECT_NE(left_out.find("leaves it out"), std::string::npos) << left_out;
    const std::string missing =
        browse({{"file", "obj/none.py"}}).value("reason", "");
    EXPECT_NE(missing.find("file not found"), std::string::npos) << missing;

    EXPECT_EQ(names(browse({{"file", ".\\tests\\conftest.py"}})),
              std::set<std::string>{"app"});
    // Whether a file outside the project exists is not told.
    const auto outside = root_.parent_path() / (root_.filename().string() + ".x");
    std::ofstream(outside) << "x";
    // Where the platform refuses the link, "link" is a file that is not there.
    std::error_code no_link;
    std::filesystem::create_symlink(outside, root_ / "link", no_link);
    for (const std::string& asked :
         {outside.generic_string(), "../" + outside.filename().string(),
          std::string("link")}) {
        const std::string said = browse({{"file", asked}}).value("reason", "");
        EXPECT_NE(said.find("file not found"), std::string::npos) << said;
    }
    std::filesystem::remove(outside);
}

TEST_F(AnswerCompletenessTest, BrowseSaysWhatTheParserCouldNotRead) {
    write("a.cs",
          "class Map\n{\n    public void Find(\n#if SPAN\n"
          "        ReadOnlySpan<char> name,\n#else\n        string name,\n"
          "#endif\n        int level)\n    {\n    }\n}\n");
    write("b.cs", "class Map\n{\n    public void Find(int level) { }\n}\n");
    write("c.svelte", "<script>\nfunction run( {\n</script>\n<p>a < b</p>\n");
    write("d.svelte", "<script>\nfunction run() {}\n</script>\n<p>a < b</p>\n");
    index();
    const auto cut = browse({{"file", "a.cs"}});
    EXPECT_GT(cut.value("unread_parts", 0), 0);
    EXPECT_GE(cut.value("first_unread_line", 0), 1);
    EXPECT_TRUE(browse({{"file", "c.svelte"}}).contains("unread_parts"));
    EXPECT_FALSE(browse({{"file", "b.cs"}}).contains("unread_parts"));
    EXPECT_FALSE(browse({{"file", "d.svelte"}}).contains("unread_parts"));
}

TEST_F(AnswerCompletenessTest, AFunctionCutByIfIsFoundWithItsCallers) {
    write("Map.cs",
          "class Map\n{\n    public void Find(\n#if SPAN\n"
          "        ReadOnlySpan<char> name,\n#else\n        string name,\n"
          "#endif\n        int level)\n    {\n        Check(level);\n    }\n"
          "    void Check(int level) { }\n}\n");
    index();
    const auto map = browse({{"file", "Map.cs"}});
    for (const char* name : {"Map", "Find", "Check"}) {
        EXPECT_TRUE(names(map).contains(name)) << name;
    }
    // The other branch has no symbols: the answer still says so.
    EXPECT_TRUE(map.contains("unread_parts"));
    EXPECT_EQ(callees("Find"), (Names{"Map.cs:Check"}));
}

TEST_F(AnswerCompletenessTest, ATypeOfAnotherHasItsOwnName) {
    write("a.go", "package a\n\ntype Key string\n\ntype Keys []Key\n");
    write("a.h",
          "struct Edge { int id; };\ntypedef Edge* EdgePtr;\n"
          "typedef const char* const_iterator;\n"
          "typedef int (*Compare)(Edge* a, Edge* b);\n"
          "typedef struct { int x; } Point, *PointPtr;\n"
          "typedef unsigned long long uint64_t;\n"
          "typedef int (/* how */ *Order)(Edge* a);\n"
          "typedef int (__stdcall *Callback)(int);\n"
          "typedef int OldInt [[deprecated]];\n");
    index();
    EXPECT_EQ(names(browse({{"file", "a.go"}})),
              (std::set<std::string>{"Key", "Keys"}));
    EXPECT_EQ(names(browse({{"file", "a.h"}, {"kind", "type"}})),
              (std::set<std::string>{"Edge", "EdgePtr", "const_iterator", "Compare",
                                     "Point", "PointPtr", "uint64_t", "Order",
                                     "Callback", "OldInt"}));
}

TEST_F(AnswerCompletenessTest, AMemberDoesNotStandBeforeTheNameItself) {
    write("a.cc", "void Store::Open() {}\nvoid Log::Open() {}\n");
    write("z.cc", "void Open() {}\nvoid File::Open() {}\n");
    index();
    SearchOptions one;
    one.declaration_only = true;
    one.max_results = 1;
    const auto found = index_->search_with_options("Open", one);
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].match_text, "Open");

    const auto file = root_ / "manifest.json";
    std::ofstream(file) << R"({"r":[{"f":"z.cc","s":"Open"},{"s":"Open"}]})";
    auto result = mcp::handle_context(
        {{"operation", "load"}, {"from_file", "manifest.json"}}, *index_,
        root_.string());
    ASSERT_FALSE(result.is_error) << result.text;
    const auto loaded = nlohmann::json::parse(result.text);
    ASSERT_EQ(loaded["refs"].size(), 2u) << result.text;
    for (const auto& ref : loaded["refs"]) {
        EXPECT_EQ(ref["source"], "void Open() {}") << result.text;
    }
}

TEST_F(AnswerCompletenessTest, AMemberDoesNotTakeTheUsesOfItsNamesake) {
    write("base.go", "package p\n\ntype Base struct{}\n");
    write("service.go",
          "package p\n\ntype Service struct {\n\tBase\n}\n\n"
          "func Use(b *Base) {}\n");
    write("other.go", "package p\n\nfunc Other(b *Base) {}\n");
    write("c/act.cc",
          "enum Action { Reset, Stop };\nvoid Reset() {}\n"
          "void run() { Reset(); }\n");
    write("reader.go", "package p\n\ntype Reader struct{ copy int }\n");
    write("args.go", "package p\n\nfunc Args(a, b []int) { copy(a, b) }\n");
    write("replace.cc", "int Replace(int find) { return find; }\n");
    write("split.cc", "int Split(int a) { return find(a); }\n");
    index();
    auto snap = index_->ref_tracker().pin();
    const auto uses = [&](const std::string& name, SymbolType type) {
        int count = -1;
        for (const auto& sym : snap->find_symbols_by_name(name)) {
            if (sym->symbol.type == type) count = sym->incoming_ref_count;
        }
        return count;
    };
    EXPECT_EQ(uses("Base", SymbolType::Struct), 3);
    EXPECT_EQ(uses("Base", SymbolType::Field), 0);
    EXPECT_EQ(uses("Reset", SymbolType::Function), 1);
    EXPECT_EQ(uses("Reset", SymbolType::EnumMember), 0);
    EXPECT_EQ(uses("copy", SymbolType::Field), 0);
    EXPECT_EQ(uses("find", SymbolType::Variable), 1);
}

TEST_F(AnswerCompletenessTest, APatternThatDeclaresIsNoUse) {
    write("a.ts",
          "for (const [key, value] of pairs) {}\n"
          "for (const one in map) {}\nconst [left, right] = pair;\n");
    write("a.py", "(first, *rest) = parts\n[third, (fourth, fifth)] = more\n");
    index();
    auto snap = index_->ref_tracker().pin();
    for (const char* name : {"key", "value", "one", "left", "right", "first",
                             "rest", "third", "fourth", "fifth"}) {
        const auto found = snap->find_symbols_by_name(name);
        ASSERT_EQ(found.size(), 1u) << name;
        EXPECT_EQ(found[0]->incoming_ref_count, 0) << name;
    }
}

TEST_F(AnswerCompletenessTest, AUseCountsOnceAndADeclarationIsNoUse) {
    write("a.py",
          "LIMIT = 3\n\n\ndef load(size):\n    return size\n\n\n"
          "def run():\n    load(LIMIT)\n    return load(size=1)\n");
    write("a.go",
          "package a\n\ntype Store struct{ Size int }\n\n"
          "func Fill(s Store) int {\n\treturn s.Size\n}\n\n"
          "func Both() int {\n\ts := Store{}\n\treturn Fill(s) + Fill(s)\n}\n");
    write("a.ts",
          "export function area(w: number) { return w; }\n"
          "export function twice() { return area(1) + area(2); }\n");
    index();
    auto snap = index_->ref_tracker().pin();
    const std::map<std::string, int> uses = {
        {"load", 2}, {"LIMIT", 1}, {"Fill", 2}, {"Store", 2}, {"area", 2}};
    for (const auto& [name, count] : uses) {
        const auto found = snap->find_symbols_by_name(name);
        ASSERT_EQ(found.size(), 1u) << name;
        EXPECT_EQ(static_cast<int>(found[0]->incoming_ref_count), count)
            << name;
    }
}

TEST_F(AnswerCompletenessTest, AUseBesideACallOrAnAssignmentIsKept) {
    write("a.cc",
          "class S { public: S(int n) {} };\n"
          "S* make() { return new S(1); }\n");
    write("a.go",
          "package a\n\nvar target int\n\nfunc last(xs []int) {\n"
          "\tfor _, target = range xs {\n\t}\n}\n");
    write("a.py",
          "limit = 1\n\n\ndef raise_it():\n    global limit\n    limit = 2\n\n\n"
          "def other():\n    limit = 3\n    return 0\n");
    index();
    auto snap = index_->ref_tracker().pin();
    const auto lines = [&](const std::string& name, SymbolType type) {
        std::set<int> out;
        for (const auto& sym : snap->find_symbols_by_name(name)) {
            if (sym->symbol.type != type) continue;
            for (const auto& ref :
                 snap->get_symbol_references(sym->id, "incoming")) {
                out.insert(ref.line);
            }
        }
        return out;
    };
    EXPECT_TRUE(lines("S", SymbolType::Class).contains(2));
    EXPECT_EQ(lines("target", SymbolType::Variable), (std::set<int>{6}));
    EXPECT_EQ(lines("limit", SymbolType::Variable), (std::set<int>{5, 6}));
}

TEST_F(AnswerCompletenessTest, LinesWithTheNameCountsLinesNotOccurrences) {
    std::string text = "package a\n\nfunc run() {}\n\nfunc all() {\n";
    for (int i = 0; i < 1996; ++i) text += "\trun(); run(); run()\n";
    write("a.go", text + "}\n// run\n// run\n");
    index();
    auto held = index_->count_lines_with_name("run");
    EXPECT_EQ(held.count, 1999);
    EXPECT_FALSE(held.more);

    write("b.go", "package a\n\n// run\n// run\n");
    index();
    held = index_->count_lines_with_name("run");
    EXPECT_EQ(held.count, 2000);
    EXPECT_TRUE(held.more);
}

TEST_F(AnswerCompletenessTest, CallersAndInspectSayHowManyLinesHoldTheName) {
    // Line 3 uses the function as a value and calls nothing.
    write("a.go",
          "package a\n\nvar handlers = map[string]func(){\"x\": handle}\n\n"
          "func handle() {}\n\nfunc handleAll() {}\n");
    index();
    EXPECT_EQ(callers("handle")["lines_with_name"], 2);
    auto result = mcp::handle_inspect_symbol(
        {{"name", "handle"}, {"include", "refs"}}, *index_);
    ASSERT_FALSE(result.is_error) << result.text;
    EXPECT_EQ(nlohmann::json::parse(result.text)["symbols"][0]["lines_with_name"],
              2);
}

// Which overload a call means needs the types of its arguments, and lci does
// not resolve them: the count belongs to the name, and the answer says so.
TEST_F(AnswerCompletenessTest, UsesOfASharedNameMayBelongToAnotherDeclaration) {
    write("Log.cs",
          "public class Log\n{\n"
          "    public void Write(int level) { }\n"
          "    public void Write(string text) { }\n"
          "    public void Close() { }\n"
          "    public void Use() { Write(1); Write(\"a\"); Close(); Only(); }\n"
          "    public void Only() { }\n}\n");
    // A property in one class, a method in another.
    write("Page.cs",
          "public class Page\n{\n    public int Close { get; set; }\n}\n");
    // Another language does not share the name.
    write("only.ts", "export function Only() {}\n");
    index();
    for (const char* name : {"Write", "Close"}) {
        const auto report = callers(name);
        EXPECT_EQ(sharing(report), 2) << name << "\n" << report.dump(2);
        const std::string summary = report["summary"];
        EXPECT_NE(summary.find("2 declarations named " + std::string(name)),
                  std::string::npos)
            << summary;
        for (const char* levels : {"related", "meta"}) {
            const auto symbols = inspect(name, levels);
            EXPECT_EQ(symbols.size(), 2u) << symbols.dump(2);
            for (const auto& s : symbols) {
                EXPECT_EQ(sharing(s), 2) << levels << "\n" << s.dump(2);
            }
        }
        // No callers and no counts, so nothing to say of them.
        for (const auto& s : inspect(name, "name,signature")) {
            EXPECT_EQ(sharing(s), 0) << s.dump(2);
        }
    }
    const auto report = callers("Only");
    EXPECT_EQ(report["total_call_sites"], 1) << report.dump(2);
    EXPECT_EQ(sharing(report), 0) << report.dump(2);
    EXPECT_EQ(report["summary"].get<std::string>().find("declaration"),
              std::string::npos)
        << report["summary"];
    for (const auto& s : inspect("Only", "related,meta")) {
        EXPECT_EQ(sharing(s), 0) << s.dump(2);
    }
}

TEST_F(AnswerCompletenessTest, OneDeclarationInSeveralPiecesSharesNoName) {
    write("plan.h",
          "int Find(int);\nstruct Plan {\n  Plan(int);\n  void Stop();\n"
          "  void Go();\n  void Go(int);\n};\n");
    write("plan.cc",
          "#include \"plan.h\"\nint Find(int a) { return a; }\n"
          "Plan::Plan(int a) {}\nvoid Plan::Stop() {}\n"
          "void Plan::Go() {}\nvoid Plan::Go(int n) {}\n"
          "void Use() { int Stop = Find(1); Plan plan(Stop); plan.Stop(); "
          "plan.Go(); }\n");
    write("size.ts",
          "export function size(x: string): number;\n"
          "export function size(x: any): number { return 1; }\n"
          "export function useSize() { return size(\"a\"); }\n");
    write("Service.cs",
          "public class Service\n{\n    public Service(int x) { }\n"
          "    public static Service Make() { return new Service(1); }\n}\n");
    write("node.c",
          "typedef struct Node { int v; } Node;\n"
          "int area(Node* n) { return n->v; }\n");
    index();
    // The prototype and its body, the type with its constructor or typedef,
    // and a local.
    for (const char* name :
         {"Find", "Plan", "Stop", "size", "Service", "Node"}) {
        const auto report = callers(name);
        EXPECT_EQ(sharing(report), 0) << name << "\n" << report.dump(2);
        for (const auto& s : inspect(name, "related,meta")) {
            EXPECT_EQ(sharing(s), 0) << name << "\n" << s.dump(2);
        }
    }
    EXPECT_GT(callers("Find")["total_call_sites"], 0);
    // Two overloads stay two, however often each is declared and however the
    // question names them.
    for (const char* name : {"Go", "Plan::Go"}) {
        EXPECT_EQ(sharing(callers(name)), 2) << callers(name).dump(2);
    }
}

}  // namespace
}  // namespace lci
