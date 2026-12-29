// Symbol contract suite: annotated source fixtures are the oracle.
//
// Each file under tests/fixtures/symbol_contract/<lang>/ is a small, real
// source file whose comments declare what lci must extract. The expectations
// are written from the LANGUAGE's semantics, never from lci output, so the
// oracle does not share the extractor's blind spots
// (.claude/rules/bench-harness-oracle-independence.md rules 1, 6).
//
// Directives (one per line, anywhere in the file, inside any comment form):
//
//   @expect sym <name> <kind> [parent=<Name>|parent=-] [vis=<v>] [params=N]
//               [static] [const] [async] [exported] [virtual] [abstract]
//               [override] [sealed] [readonly]
//     parent= is required; vis defaults to "default", params to 0, and the
//     flag set must match exactly (a flag not listed must be absent).
//   @expect extends <Sub> <Base>
//   @expect implements <Type> <Interface>
//   @expect members <Type> methods=N fields=N
//
// Closed world: every symbol lci emits must match exactly one `sym`
// directive, and every Extends/Implements/Inheritance reference must match
// one `extends`/`implements` directive. A duplicate, a local typed as a
// field, a missed member, or an undeclared extra symbol all fail. Attributes
// lci does not model yet FAIL with "unmodelled" — they never skip.
//
// `members` checks every layer that counts a type's members against the
// same numbers: get_context child_objects + class_variables, and the health
// analyzer's god-class method count.

#include <gtest/gtest.h>
#include <lci/config.h>
#include <lci/core/context_lookup.h>
#include <lci/core/context_lookup_types.h>
#include <lci/idcodec.h>
#include <lci/indexing/master_index.h>
#include <lci/reference.h>
#include <lci/symbol.h>
#include "unique_temp.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace lci {

// Defined in symbol_contract_health.cpp: health_analyzer.h and
// context_lookup_types.h both define lci::ComplexityMetrics, so the health
// count lives in its own translation unit.
int contract_health_method_count(
    const std::vector<const EnhancedSymbol*>& symbols,
    const EnhancedSymbol& parent);

namespace {

using SymbolHandle = ReferenceTracker::Snapshot::SymbolHandle;

const std::filesystem::path kContractRoot =
    std::filesystem::path(LCI_TESTS_SOURCE_DIR) / "fixtures" /
    "symbol_contract";

struct SymExpect {
    int line = 0;  // directive line, for messages
    std::string name;
    std::string kind;
    std::map<std::string, std::string> attrs;  // parent, vis, params
    std::vector<std::string> flags;
};

struct EdgeExpect {
    int line = 0;
    std::string relation;  // extends | implements
    std::string from;
    std::string to;
};

struct MembersExpect {
    int line = 0;
    std::string type;
    int methods = -1;
    int fields = -1;
};

struct Contract {
    std::vector<SymExpect> syms;
    std::vector<EdgeExpect> edges;
    std::vector<MembersExpect> members;
    std::vector<std::string> errors;  // malformed directives
};

std::vector<std::string> split_ws(const std::string& s) {
    std::istringstream in(s);
    std::vector<std::string> out;
    for (std::string t; in >> t;) out.push_back(t);
    return out;
}

const char* const kModelledFlags[] = {"static", "const", "async", "exported"};
const char* const kUnmodelledFlags[] = {"virtual", "abstract", "override",
                                        "sealed", "readonly"};

Contract parse_contract(const std::filesystem::path& file) {
    Contract c;
    std::ifstream in(file);
    std::string text;
    int line_no = 0;
    while (std::getline(in, text)) {
        ++line_no;
        auto at = text.find("@expect ");
        if (at == std::string::npos) continue;
        auto tok = split_ws(text.substr(at + 8));
        // Trailing comment closers (`*/`, `-->`) are not directive tokens.
        while (!tok.empty() && (tok.back() == "*/" || tok.back() == "-->")) {
            tok.pop_back();
        }
        auto bad = [&](const std::string& why) {
            c.errors.push_back("line " + std::to_string(line_no) + ": " + why);
        };
        if (tok.empty()) { bad("empty directive"); continue; }
        if (tok[0] == "sym") {
            if (tok.size() < 3) { bad("sym needs <name> <kind>"); continue; }
            SymExpect e;
            e.line = line_no;
            e.name = tok[1];
            e.kind = tok[2];
            for (size_t i = 3; i < tok.size(); ++i) {
                auto eq = tok[i].find('=');
                if (eq == std::string::npos) {
                    e.flags.push_back(tok[i]);
                } else {
                    e.attrs[tok[i].substr(0, eq)] = tok[i].substr(eq + 1);
                }
            }
            if (!e.attrs.count("parent")) bad("sym " + e.name + " needs parent=");
            for (const auto& [k, v] : e.attrs) {
                if (k != "parent" && k != "vis" && k != "params") bad("unknown attribute " + k);
            }
            for (const auto& f : e.flags) {
                bool known = false;
                for (const auto* m : kModelledFlags) known |= f == m;
                for (const auto* m : kUnmodelledFlags) known |= f == m;
                if (!known) bad("unknown flag " + f);
            }
            c.syms.push_back(std::move(e));
        } else if (tok[0] == "extends" || tok[0] == "implements") {
            if (tok.size() != 3) { bad(tok[0] + " needs <from> <to>"); continue; }
            c.edges.push_back({line_no, tok[0], tok[1], tok[2]});
        } else if (tok[0] == "members") {
            if (tok.size() < 3) { bad("members needs <type> counts"); continue; }
            MembersExpect m;
            m.line = line_no;
            m.type = tok[1];
            for (size_t i = 2; i < tok.size(); ++i) {
                auto eq = tok[i].find('=');
                if (eq == std::string::npos) { bad("bad count " + tok[i]); continue; }
                int v = std::stoi(tok[i].substr(eq + 1));
                auto k = tok[i].substr(0, eq);
                if (k == "methods") m.methods = v;
                else if (k == "fields") m.fields = v;
                else bad("unknown count " + k);
            }
            c.members.push_back(m);
        } else {
            bad("unknown directive " + tok[0]);
        }
    }
    return c;
}

std::string_view vis_name(SymbolVisibility v) {
    switch (v) {
        case SymbolVisibility::Default: return "default";
        case SymbolVisibility::Public: return "public";
        case SymbolVisibility::Private: return "private";
        case SymbolVisibility::Protected: return "protected";
        case SymbolVisibility::Internal: return "internal";
        case SymbolVisibility::Package: return "package";
    }
    return "unknown";
}

// Nearest enclosing named declaration scope, excluding the symbol's own scope
// entry and file/folder/package/block scopes. "-" when there is none.
std::string parent_of(const EnhancedSymbol& s) {
    const auto& chain = s.scope_chain;
    for (size_t i = chain.size(); i-- > 0;) {
        const auto& sc = chain[i];
        if (sc.type == ScopeType::File || sc.type == ScopeType::Folder ||
            sc.type == ScopeType::Package || sc.type == ScopeType::Block) {
            continue;
        }
        if (sc.name.empty()) continue;
        if (sc.name == s.symbol.name && sc.start_line == s.symbol.line) continue;
        return sc.name;
    }
    return "-";
}

std::string describe(const EnhancedSymbol& s) {
    std::ostringstream os;
    os << s.symbol.name << " " << to_string(s.symbol.type)
       << " parent=" << parent_of(s) << " vis=" << vis_name(s.symbol.visibility)
       << " params=" << static_cast<int>(s.parameter_count) << " L"
       << s.symbol.line;
    if (s.is_static()) os << " static";
    if (s.is_const()) os << " const";
    if (s.is_async_func()) os << " async";
    if (s.is_exported) os << " exported";
    return os.str();
}

bool actual_flag(const EnhancedSymbol& s, const std::string& f) {
    if (f == "static") return s.is_static();
    if (f == "const") return s.is_const();
    if (f == "async") return s.is_async_func();
    if (f == "exported") return s.is_exported;
    return false;
}

// Returns "" when `s` satisfies `e`, else the first mismatch. Every modelled
// property is compared EXACTLY: an omitted vis means "default", an omitted
// params means 0, and a flag absent from the directive must be absent from
// the symbol. Nothing an author leaves out goes unchecked.
std::string mismatch(const SymExpect& e, const EnhancedSymbol& s) {
    if (s.symbol.name != e.name) return "name";
    if (to_string(s.symbol.type) != e.kind) {
        return "kind " + std::string(to_string(s.symbol.type));
    }
    auto attr = [&](const char* k, const char* dflt) {
        auto it = e.attrs.find(k);
        return it == e.attrs.end() ? std::string(dflt) : it->second;
    };
    if (parent_of(s) != attr("parent", "")) return "parent " + parent_of(s);
    if (vis_name(s.symbol.visibility) != attr("vis", "default")) {
        return "vis " + std::string(vis_name(s.symbol.visibility));
    }
    if (std::to_string(s.parameter_count) != attr("params", "0")) {
        return "params " + std::to_string(s.parameter_count);
    }
    for (const auto* f : kModelledFlags) {
        bool want = std::find(e.flags.begin(), e.flags.end(), f) != e.flags.end();
        if (actual_flag(s, f) != want) {
            return std::string(want ? "missing " : "extra ") + f;
        }
    }
    for (const auto* f : kUnmodelledFlags) {
        if (std::find(e.flags.begin(), e.flags.end(), f) != e.flags.end()) {
            return std::string("unmodelled attribute ") + f;
        }
    }
    return "";
}

struct ContractCase {
    std::string lang;
    std::filesystem::path file;
};

std::vector<ContractCase> discover_cases() {
    std::vector<ContractCase> out;
    std::error_code ec;
    if (!std::filesystem::is_directory(kContractRoot, ec)) return out;
    for (const auto& lang_dir :
         std::filesystem::directory_iterator(kContractRoot)) {
        if (!lang_dir.is_directory()) continue;
        for (const auto& f : std::filesystem::directory_iterator(lang_dir)) {
            if (f.is_regular_file()) {
                out.push_back({lang_dir.path().filename().string(), f.path()});
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.file < b.file;
    });
    return out;
}

class SymbolContractTest : public ::testing::TestWithParam<ContractCase> {};

TEST_P(SymbolContractTest, MatchesAnnotations) {
    const auto& cc = GetParam();
    Contract contract = parse_contract(cc.file);
    ASSERT_TRUE(contract.errors.empty()) << [&] {
        std::string m;
        for (const auto& e : contract.errors) m += e + "\n";
        return m;
    }();
    ASSERT_FALSE(contract.syms.empty())
        << "fixture declares no @expect sym directives";

    auto dir = lci::test::unique_temp_dir("lci_contract_");
    std::filesystem::create_directories(dir);
    std::filesystem::copy_file(cc.file, dir / cc.file.filename());
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
    } cleanup{dir};

    Config config;
    config.project.root = dir.string();
    MasterIndex index(config);
    index.index_directory(dir.string());
    auto snap = index.ref_tracker().pin();
    auto ids = index.get_all_file_ids();
    ASSERT_EQ(ids.size(), 1u) << "fixture not indexed (unsupported extension?)";
    auto symbols = snap->get_file_enhanced_symbols(ids.front());

    std::string emitted;
    for (const auto& s : symbols) emitted += "    " + describe(*s) + "\n";

    // ---- symbols: closed world, one-to-one --------------------------------
    std::vector<bool> used(symbols.size(), false);
    std::string failures;
    for (const auto& e : contract.syms) {
        int exact = -1;
        std::string near;
        for (size_t i = 0; i < symbols.size(); ++i) {
            if (used[i]) continue;
            auto why = mismatch(e, *symbols[i]);
            if (why.empty()) { exact = static_cast<int>(i); break; }
            if (symbols[i]->symbol.name == e.name && near.empty()) near = why;
        }
        if (exact >= 0) {
            used[static_cast<size_t>(exact)] = true;
        } else {
            failures += "  line " + std::to_string(e.line) + ": sym " + e.name +
                        " " + e.kind +
                        (near.empty() ? " not emitted" : " mismatch: " + near) +
                        "\n";
        }
    }
    for (size_t i = 0; i < symbols.size(); ++i) {
        if (!used[i]) failures += "  unexpected: " + describe(*symbols[i]) + "\n";
    }

    // ---- inheritance edges: closed world ----------------------------------
    std::vector<std::tuple<std::string, std::string, std::string>> actual_edges;
    for (const auto& s : symbols) {
        for (const auto& r : snap->get_symbol_references(s->id, "outgoing")) {
            std::string rel;
            if (r.type == ReferenceType::Extends ||
                r.type == ReferenceType::Inheritance) {
                rel = "extends";
            } else if (r.type == ReferenceType::Implements) {
                rel = "implements";
            } else {
                continue;
            }
            actual_edges.emplace_back(rel, std::string(s->symbol.name),
                                      r.referenced_name);
        }
    }
    std::vector<bool> edge_used(actual_edges.size(), false);
    for (const auto& e : contract.edges) {
        bool found = false;
        for (size_t i = 0; i < actual_edges.size(); ++i) {
            if (edge_used[i]) continue;
            if (actual_edges[i] == std::make_tuple(e.relation, e.from, e.to)) {
                edge_used[i] = found = true;
                break;
            }
        }
        if (!found) {
            failures += "  line " + std::to_string(e.line) + ": " + e.relation +
                        " " + e.from + " " + e.to + " not emitted\n";
        }
    }
    for (size_t i = 0; i < actual_edges.size(); ++i) {
        if (!edge_used[i]) {
            failures += "  unexpected edge: " + std::get<0>(actual_edges[i]) +
                        " " + std::get<1>(actual_edges[i]) + " " +
                        std::get<2>(actual_edges[i]) + "\n";
        }
    }

    // ---- member counts across layers --------------------------------------
    std::vector<const EnhancedSymbol*> raw;
    for (const auto& s : symbols) raw.push_back(s.get());
    for (const auto& m : contract.members) {
        SymbolHandle type_sym;
        for (const auto& s : symbols) {
            if (s->symbol.name == m.type &&
                (s->symbol.type == SymbolType::Class ||
                 s->symbol.type == SymbolType::Struct ||
                 s->symbol.type == SymbolType::Record ||
                 s->symbol.type == SymbolType::Interface ||
                 s->symbol.type == SymbolType::Trait ||
                 s->symbol.type == SymbolType::Object ||
                 s->symbol.type == SymbolType::Enum)) {
                type_sym = s;
                break;
            }
        }
        auto where = "  line " + std::to_string(m.line) + ": members " + m.type;
        if (!type_sym) { failures += where + " type not emitted\n"; continue; }

        CodeObjectID oid;
        oid.file_id = type_sym->symbol.file_id;
        oid.symbol_id = encode_symbol_id(type_sym->id);
        oid.name = std::string(type_sym->symbol.name);
        oid.type = type_sym->symbol.type;
        ContextLookupEngine engine(index);
        bool ok = false;
        auto ctx = engine.get_context(oid, ok);
        if (!ok) { failures += where + " get_context failed\n"; continue; }

        int ctx_methods = 0, ctx_fields = 0;
        for (const auto& ch : ctx.direct_relationships.child_objects) {
            if (ch.context == "method") ++ctx_methods;
            else if (ch.context == "field") ++ctx_fields;
        }
        int class_vars =
            static_cast<int>(ctx.variable_context.class_variables.size());
        int health = contract_health_method_count(raw, *type_sym);

        auto check = [&](const char* layer, int got, int want) {
            if (want >= 0 && got != want) {
                failures += where + " " + layer + "=" + std::to_string(got) +
                            " want " + std::to_string(want) + "\n";
            }
        };
        check("get_context.child_objects.methods", ctx_methods, m.methods);
        check("get_context.child_objects.fields", ctx_fields, m.fields);
        check("get_context.class_variables", class_vars, m.fields);
        check("health.count_child_methods", health, m.methods);
    }

    EXPECT_TRUE(failures.empty())
        << cc.file.lexically_relative(kContractRoot).string() << "\n"
        << failures << "  emitted:\n" << emitted;
}

INSTANTIATE_TEST_SUITE_P(
    Fixtures, SymbolContractTest, ::testing::ValuesIn(discover_cases()),
    [](const ::testing::TestParamInfo<ContractCase>& info) {
        std::string n = info.param.lang + "_" + info.param.file.stem().string();
        for (auto& ch : n) {
            if (!std::isalnum(static_cast<unsigned char>(ch))) ch = '_';
        }
        return n;
    });

}  // namespace
}  // namespace lci
