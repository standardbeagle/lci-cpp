#include <gtest/gtest.h>

#include <lci/config.h>
#include <lci/core/element_levels.h>
#include <lci/core/project_dictionary.h>
#include <lci/core/semantic_annotator.h>
#include <lci/indexing/master_index.h>
#include <lci/mcp/handlers_explore.h>

#include <nlohmann/json.hpp>

#include "unique_temp.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>

namespace lci {
namespace {

using nlohmann::json;

class ElementLevelsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = test::unique_temp_dir("lci_element_levels_");
        std::filesystem::create_directories(root_ / "orders");
        write("orders/Queue.cs",
              "namespace Shop.Orders;\n"
              "\n"
              "/// <summary>Holds what waits for a <see cref=\"Worker\"/>. "
              "More.</summary>\n"
              "public class WaitingLine\n"
              "{\n"
              "    // @lci:name hand out the next order\n"
              "    // @lci:desc Gives one waiting order to a free worker.\n"
              "    // @lci:labels[fulfilment,critical]\n"
              "    public Order TakeNext(Worker worker)\n"
              "    {\n"
              "        File.ReadFile(\"x\");\n"
              "        return Find(worker);\n"
              "    }\n"
              "\n"
              "    private Order Find(Worker worker)\n"
              "    {\n"
              "        return null;\n"
              "    }\n"
              "}\n"
              "\n"
              "public class Order { public int Id; }\n"
              "public class Worker { public int Id; }\n");
        index();
    }
    void TearDown() override {
        index_.reset();
        std::filesystem::remove_all(root_);
    }
    void write(const std::string& name, const std::string& text) {
        std::ofstream(root_ / name) << text;
    }
    void index() {
        Config config;
        config.project.root = root_.string();
        index_ = std::make_unique<MasterIndex>(config);
        index_->index_directory(root_.string());
    }
    json inspect(json params) {
        const auto result = mcp::handle_inspect_symbol(params, *index_);
        EXPECT_FALSE(result.is_error) << result.text;
        return json::parse(result.text);
    }
    json one(const std::string& name, const std::string& levels) {
        json params{{"name", name}, {"type", "method"}};
        if (!levels.empty()) params["levels"] = levels;
        const json answer = inspect(params);
        EXPECT_EQ(answer["count"], 1) << answer;
        return answer["symbols"].at(0);
    }
    static std::set<std::string> fields(const json& element) {
        std::set<std::string> out;
        for (const auto& [key, value] : element.items()) out.insert(key);
        return out;
    }

    std::filesystem::path root_;
    std::unique_ptr<MasterIndex> index_;
};

using Fields = std::set<std::string>;

TEST_F(ElementLevelsTest, EachLevelComesAloneWithNothingButTheId) {
    EXPECT_EQ(fields(one("TakeNext", "ids")), Fields{"object_id"});
    EXPECT_EQ(fields(one("TakeNext", "tags")), (Fields{"object_id", "tags"}));
    EXPECT_EQ(fields(one("TakeNext", "name")),
              (Fields{"object_id", "name", "type", "file", "line",
                      "author_name"}));
    EXPECT_EQ(fields(one("TakeNext", "signature")),
              (Fields{"object_id", "signature", "signature_types"}));
    EXPECT_EQ(fields(one("TakeNext", "summary")),
              (Fields{"object_id", "summary"}));
    EXPECT_EQ(fields(one("TakeNext", "body")), (Fields{"object_id", "body"}));
    const Fields parent = fields(one("TakeNext", "parent"));
    EXPECT_TRUE(parent.contains("parent"));
    EXPECT_FALSE(parent.contains("name"));
    const Fields related = fields(one("TakeNext", "related"));
    EXPECT_TRUE(related.contains("callees"));
    EXPECT_FALSE(related.contains("signature"));
    const Fields meta = fields(one("TakeNext", "meta"));
    EXPECT_TRUE(meta.contains("complexity"));
    EXPECT_FALSE(meta.contains("callees"));
}

TEST_F(ElementLevelsTest, AnyCombinationIsTheSumOfItsLevels) {
    for (int bits = 0; bits < 1 << kLevelCount; ++bits) {
        std::string list = "ids";
        json sum = one("TakeNext", "ids");
        for (int i = 0; i < kLevelCount; ++i) {
            if ((bits >> i & 1) == 0) continue;
            const std::string word(to_string(static_cast<Level>(i)));
            list += "," + word;
            sum.update(one("TakeNext", word));
        }
        EXPECT_EQ(one("TakeNext", list), sum) << list;
    }
}

TEST_F(ElementLevelsTest, DefaultIsTagsNameAndSignature) {
    EXPECT_EQ(one("TakeNext", ""), one("TakeNext", "tags,name,signature"));
}

TEST_F(ElementLevelsTest, OlderWordsAreOtherNamesForLevels) {
    EXPECT_EQ(one("TakeNext", "doc"), one("TakeNext", "summary"));
    EXPECT_EQ(one("TakeNext", "scope"), one("TakeNext", "parent"));
    EXPECT_EQ(one("TakeNext", "callers"), one("TakeNext", "related"));
    EXPECT_EQ(one("TakeNext", "refs"), one("TakeNext", "meta"));
    EXPECT_FALSE(one("TakeNext", "all").contains("body"));
    // `include` always named the element.
    const json by_include =
        inspect({{"name", "TakeNext"}, {"include", "callees"}});
    EXPECT_EQ(by_include["symbols"][0]["name"], "TakeNext");
}

TEST_F(ElementLevelsTest, AnUnknownLevelIsAnErrorThatNamesTheKnownOnes) {
    const auto result = mcp::handle_inspect_symbol(
        {{"name", "TakeNext"}, {"levels", "name,boddy"}}, *index_);
    EXPECT_TRUE(result.is_error);
    EXPECT_NE(result.text.find("boddy"), std::string::npos);
    EXPECT_NE(result.text.find("summary"), std::string::npos);
}

TEST_F(ElementLevelsTest, TagsSayWhoGaveThem) {
    const json tags = one("TakeNext", "tags")["tags"];
    EXPECT_EQ(tags["author"], (json{"fulfilment", "critical"}));
    const json& computed = tags["computed"];
    EXPECT_EQ(computed["words"], (json{"take", "next", "orders", "waiting", "line"}));
    EXPECT_EQ(computed["module"], "orders");
    EXPECT_EQ(computed["effects"], json{"io"});

    const json none = one("Find", "tags")["tags"];
    EXPECT_FALSE(none.contains("author"))
        << "an element without a word of its author must not claim one";
    EXPECT_TRUE(none.contains("computed"));
}

TEST_F(ElementLevelsTest, NameAndDescOfTheAuthor) {
    const json element = one("TakeNext", "name,summary");
    EXPECT_EQ(element["name"], "TakeNext");
    EXPECT_EQ(element["author_name"], "hand out the next order");
    EXPECT_EQ(element["summary"]["text"],
              "Gives one waiting order to a free worker.");
    EXPECT_EQ(element["summary"]["from"], "author");
}

TEST_F(ElementLevelsTest, SummaryIsTheFirstSentenceOfTheCommentOrNone) {
    const json line =
        inspect({{"name", "WaitingLine"}, {"levels", "summary"}});
    EXPECT_EQ(line["symbols"][0]["summary"],
              (json{{"from", "comment"},
                    {"text", "Holds what waits for a Worker."}}));
    EXPECT_EQ(one("Find", "summary")["summary"], (json{{"from", "none"}}));
}

TEST_F(ElementLevelsTest, SignatureNamesItsTypesAndWhereTheyAre) {
    const json types = one("TakeNext", "signature")["signature_types"];
    ASSERT_EQ(types.size(), 2u) << types;
    EXPECT_EQ(types[0], (json{{"name", "Order"},
                              {"file", "orders/Queue.cs"},
                              {"line", 21}}));
    EXPECT_EQ(types[1]["name"], "Worker");
}

TEST_F(ElementLevelsTest, ParentSaysWhatItIsFor) {
    const json parent = one("Find", "parent")["parent"];
    EXPECT_EQ(parent["name"], "WaitingLine");
    EXPECT_EQ(parent["summary"]["text"], "Holds what waits for a Worker.");
}

TEST_F(ElementLevelsTest, CostsSayWhatTheOtherLevelsAdd) {
    const json without = inspect({{"name", "Find"}, {"levels", "name"}});
    EXPECT_FALSE(without["costs"].contains("name"));
    const json with = inspect({{"name", "Find"}, {"levels", "name,body"}});
    EXPECT_FALSE(with["costs"].contains("body"));
    const size_t added = with["symbols"].dump().size() -
                         without["symbols"].dump().size();
    // The comma that joins the fields is the difference.
    EXPECT_NEAR(static_cast<double>(added),
                without["costs"]["body"].get<double>(), 1.0);
}

TEST_F(ElementLevelsTest, SeveralElementsAtOnceByIdAndByTarget) {
    const std::string ids =
        one("Find", "ids")["object_id"].get<std::string>() + "," +
        one("TakeNext", "ids")["object_id"].get<std::string>();
    EXPECT_EQ(inspect({{"id", ids}, {"levels", "name"}})["count"], 2);

    const auto shown = mcp::handle_show(
        {{"targets", "WaitingLine.Find,orders/Queue.cs:10,Nothing"},
         {"levels", "name"}},
        *index_);
    EXPECT_FALSE(shown.is_error);
    const json answer = json::parse(shown.text);
    ASSERT_EQ(answer["symbols"].size(), 2u) << answer;
    EXPECT_EQ(answer["symbols"][0]["name"], "Find");
    EXPECT_EQ(answer["symbols"][1]["name"], "TakeNext");
    EXPECT_EQ(answer["not_found"], json{"Nothing"});
}

TEST_F(ElementLevelsTest, ShowWithoutLevelsIsTheCode) {
    const auto shown = mcp::handle_show({{"targets", "Find"}}, *index_);
    EXPECT_NE(shown.text.find("return null;"), std::string::npos);
}

TEST_F(ElementLevelsTest, LastChangeComesFromGitOrIsLeftOut) {
    EXPECT_FALSE(one("Find", "meta").contains("last_change"));
#ifndef _WIN32
    const std::string git = "git -C " + root_.string() +
                            " -c user.name=t -c user.email=t@example.com ";
    ASSERT_EQ(std::system((git + "init -q && " + git + "add . && " + git +
                           "commit -q -m first").c_str()), 0);
    const json change = one("Find", "meta")["last_change"];
    EXPECT_EQ(change["commit"].get<std::string>().size(), 10u) << change;
    EXPECT_EQ(change["date"].get<std::string>().size(), 10u);
#endif
}

TEST_F(ElementLevelsTest, ManifestSpeaksForTheAuthor) {
    std::filesystem::create_directories(root_ / ".lci");
    write(".lci/annotations.json",
          R"({"annotations":[{"file":"orders/Queue.cs","symbol":"Find",)"
          R"("display_name":"choose an order","desc":"Picks by age."}]})");
    index();
    const json element = one("Find", "name,summary");
    EXPECT_EQ(element["author_name"], "choose an order");
    EXPECT_EQ(element["summary"]["text"], "Picks by age.");
}

TEST_F(ElementLevelsTest, ManifestAddsToWhatTheCodeSays) {
    std::filesystem::create_directories(root_ / ".lci");
    write("orders/Stock.cs",
          "public class Shelf {\n  // @lci:labels[stock]\n"
          "  // @lci:tags[team=core]\n  public int Refill() { return 1; }\n}\n");
    write(".lci/annotations.json",
          R"({"annotations":[{"file":"orders/Stock.cs","symbol":"Refill",)"
          R"("desc":"From the manifest."}]})");
    index();
    SemanticAnnotator annotator;
    annotator.populate_from_index(*index_);
    annotator.load_project_manifest(*index_, nullptr);
    const auto labelled = annotator.get_symbols_by_label("stock");
    ASSERT_EQ(labelled.size(), 1u);
    EXPECT_EQ(labelled[0]->annotation.desc, "From the manifest.");
    EXPECT_EQ(labelled[0]->annotation.tags.at("team"), "core");
    EXPECT_EQ(one("Refill", "summary")["summary"]["text"],
              "From the manifest.");
}

TEST_F(ElementLevelsTest, RelatedIsOfTheGenerationThatIsRead) {
    const auto then = index_->ref_tracker().pin();
    const auto find = then->find_symbol_by_name("Find");
    ASSERT_TRUE(find);
    // The next one gives the same ids to other elements.
    write("orders/Queue.cs",
          "class A {\n  void Other() { Second(); }\n  void Second() { Third(); }\n"
          "  void Third() { Other(); }\n}\n");
    ASSERT_TRUE(index_->index_directory(root_.string()));
    json out;
    ElementLevels(*index_, *then)
        .write(out, *find, "", {Level::Related}, ElementLevels::Detail::Full);
    EXPECT_EQ(out["callers"], json{"TakeNext"});
    EXPECT_EQ(out["callees"], json::array());
}

TEST_F(ElementLevelsTest, ShowWithLevelsNeedsATarget) {
    for (const char* none : {"", " , "}) {
        const auto result = mcp::handle_show(
            {{"targets", none}, {"levels", "name"}}, *index_);
        EXPECT_TRUE(result.is_error);
        EXPECT_NE(result.text.find("'targets' parameter is required"),
                  std::string::npos)
            << result.text;
    }
}

TEST_F(ElementLevelsTest, AChangeOfTheIndexChangesTheWords) {
    EXPECT_EQ(one("Find", "summary")["summary"]["from"], "none");
    const std::string text =
        "class A {\n  // Looks one up.\n  int Find() { return 1; }\n}\n";
    write("orders/Queue.cs", text);
    ASSERT_TRUE(index_->update_file((root_ / "orders/Queue.cs").string(),
                                    text));
    EXPECT_EQ(one("Find", "summary")["summary"]["text"], "Looks one up.");
}

TEST(PlainDocTest, FirstSentence) {
    const auto first = [](std::string_view comment) {
        return std::string(first_sentence(plain_doc(comment)));
    };
    EXPECT_EQ(first("/** Reads it. Then more. */"), "Reads it.");
    EXPECT_EQ(first("// Reads it, e.g. from disk. Then more."),
              "Reads it, e.g. from disk.");
    EXPECT_EQ(first("/**\n * Reads\n * it\n *\n * @param x y\n */"),
              "Reads it");
    EXPECT_EQ(first("\"\"\"Reads it.\n\n    More.\n    \"\"\""), "Reads it.");
    EXPECT_EQ(first("/// Keeps a < b and c.d alone"),
              "Keeps a < b and c.d alone");
    EXPECT_EQ(first("//"), "");
}

TEST(ForEachWordTest, SplitsNames) {
    const auto words = [](std::string_view text) {
        std::string out;
        for_each_word(text, [&](std::string_view w) {
            out += std::string(w) + " ";
        });
        return out;
    };
    EXPECT_EQ(words("readJSONFile"), "read json file ");
    EXPECT_EQ(words("snake_case_2x"), "snake case 2x ");
    EXPECT_EQ(words("HTTPServer::Run"), "http server run ");
    EXPECT_EQ(words(""), "");
}

}  // namespace
}  // namespace lci
