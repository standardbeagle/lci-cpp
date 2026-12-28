#include "hook.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>
#include <xxhash.h>

#include <lci/cli/commands.h>
#include <lci/core/symbol_source.h>
#include <lci/server/client.h>
#include <lci/server/server.h>

namespace lci::cli {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

/// The words of a simple command as the shell would pass them, or nothing
/// when the shell would do anything else with it. "&&" is a word of its own.
std::optional<std::vector<std::string>> shell_words(std::string_view command) {
    std::vector<std::string> words;
    std::string word;
    bool in_word = false;
    auto end_word = [&] {
        if (in_word) words.push_back(std::move(word));
        word.clear();
        in_word = false;
    };
    for (size_t i = 0; i < command.size(); ++i) {
        const char c = command[i];
        if (c == ' ' || c == '\t') {
            end_word();
        } else if (c == '\'' || c == '"') {
            const size_t close = command.find(c, i + 1);
            if (close == std::string_view::npos) return std::nullopt;
            const auto quoted = command.substr(i + 1, close - i - 1);
            if (c == '"' && quoted.find_first_of("$`\\!") != quoted.npos) {
                return std::nullopt;
            }
            word += quoted;
            in_word = true;
            i = close;
        } else if (command.substr(i, 2) == "&&") {
            end_word();
            words.emplace_back("&&");
            ++i;
        } else if (std::string_view("$`\\;|&<>*?()[]{}~#!=\n\r").find(c) !=
                   std::string_view::npos) {
            return std::nullopt;
        } else {
            word += c;
            in_word = true;
        }
    }
    end_word();
    return words;
}

/// All of `text` as a number of 1 or more.
std::optional<int> count(std::string_view text) {
    int value = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < 1) {
        return std::nullopt;
    }
    return value;
}

/// "120,180p", "120p" or "120,$p".
bool sed_range(std::string_view script, PrintedFile& out) {
    if (!script.ends_with('p')) return false;
    script.remove_suffix(1);
    const size_t comma = script.find(',');
    const auto first = count(script.substr(0, comma));
    if (!first) return false;
    out.first = out.last = *first;
    if (comma == std::string_view::npos) return true;
    const auto end = script.substr(comma + 1);
    if (end == "$") {
        out.last = 0;
        return true;
    }
    const auto last = count(end);
    if (!last || *last < *first) return false;
    out.last = *last;
    return true;
}

/// The N of head and tail: "-n N", "-nN" or "-N"; `rest` is what follows.
std::optional<std::string> line_option(std::vector<std::string>& rest) {
    if (rest.empty() || !rest[0].starts_with('-')) return "10";
    std::string value = rest[0].substr(1);
    rest.erase(rest.begin());
    if (value.starts_with('n')) value.erase(0, 1);
    if (value.empty()) {
        if (rest.empty()) return std::nullopt;
        value = rest[0];
        rest.erase(rest.begin());
    }
    return value;
}

std::vector<size_t> line_starts(std::string_view content) {
    std::vector<size_t> starts;
    for (size_t at = 0; at < content.size();) {
        starts.push_back(at);
        const size_t end = content.find('\n', at);
        if (end == std::string_view::npos) break;
        at = end + 1;
    }
    return starts;
}

std::string_view without_last_newlines(std::string_view text) {
    while (text.ends_with('\n')) text.remove_suffix(1);
    return text;
}

std::optional<std::string> file_bytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::string bytes{std::istreambuf_iterator<char>(in), {}};
    if (in.bad()) return std::nullopt;
    return bytes;
}

std::string hex(uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx",
                  static_cast<unsigned long long>(value));
    return text;
}

/// Where the text of a print is kept: out of the sight of the index, and the
/// same place for the same text.
fs::path place_for(const std::string& text) {
    return fs::path(user_runtime_dir()) / "printed" /
           (hex(XXH64(text.data(), text.size(), 0)) + ".txt");
}

/// Keeps a print so that the agent can read all of it, for a day.
bool save_printed(const std::string& text, const fs::path& file) {
    constexpr auto kKeptFor = std::chrono::hours(24);
    const fs::path dir = file.parent_path();
    std::error_code ec;
    fs::create_directory(dir, ec);
    const auto now = fs::file_time_type::clock::now();
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code gone;
        const auto written = entry.last_write_time(gone);
        if (!gone && now - written > kKeptFor) fs::remove(entry.path(), gone);
    }
    std::random_device random;
    const fs::path partial = file.string() + "." +
                             hex((uint64_t{random()} << 32) | random());
    bool kept = false;
    {
        std::ofstream out(partial, std::ios::binary);
        out << text;
        kept = static_cast<bool>(out.flush());
    }
    if (kept) {
        fs::rename(partial, file, ec);
        kept = !ec;
    }
    if (!kept) fs::remove(partial, ec);
    return kept;
}

/// The directory whose index would hold the file.
std::optional<fs::path> project_of(const fs::path& file) {
    std::error_code ec;
    for (fs::path dir = file.parent_path();; dir = dir.parent_path()) {
        if (fs::exists(dir / ".lci.kdl", ec) || fs::exists(dir / ".git", ec)) {
            return dir;
        }
        if (dir == dir.parent_path()) return std::nullopt;
    }
}

/// The outline of the file, if the index holds exactly these bytes of it.
std::optional<json> indexed_outline(const fs::path& root, const fs::path& file,
                                    const std::string& content) {
    GlobalFlags flags;
    flags.root = root.string();
    Config cfg;
    if (!load_config_with_overrides(flags, cfg).empty()) return std::nullopt;
    std::string error;
    // Starts one where there is none; the next event finds its index built.
    const auto client = ensure_server_running(
        cfg, flags, error, ServerWait::Listening, OtherBuild::Keep);
    if (!client) return std::nullopt;
    BrowseFileRequest request;
    request.file = file.generic_string();
    request.max = 1000;
    request.if_content_hash = hex(XXH64(content.data(), content.size(), 0));
    auto outline = client->browse_file(request, error);
    if (!outline ||
        outline->value("content_hash", "") != request.if_content_hash) {
        return std::nullopt;
    }
    return outline;
}

/// The transcripts of the session and of all its subagents, or nothing when
/// one of them cannot be read.
std::optional<std::string> transcripts_of(const json& event) {
    const fs::path main = event.at("transcript_path").get<std::string>();
    auto all = file_bytes(main);
    if (!all) return std::nullopt;
    const fs::path subagents = fs::path(main).replace_extension() / "subagents";
    if (event.contains("agent_id") &&
        !fs::exists(subagents / ("agent-" +
                                 event["agent_id"].get<std::string>() +
                                 ".jsonl"))) {
        return std::nullopt;
    }
    if (!fs::exists(subagents)) return all;
    for (const auto& entry : fs::recursive_directory_iterator(subagents)) {
        if (entry.path().extension() != ".jsonl") continue;
        const auto one = file_bytes(entry.path());
        if (!one) return std::nullopt;
        *all += "\n" + *one;
    }
    return all;
}

/// The tool's output with the shorter text in it, or nothing.
std::optional<json> shorter_output(const json& event) {
    if (event.at("hook_event_name") != "PostToolUse") return std::nullopt;
    const std::string tool = event.at("tool_name");
    const json& input = event.at("tool_input");
    json output = event.at("tool_response");
    if (!output.is_object()) return std::nullopt;

    PrintedFile printed;
    std::string* text = nullptr;
    std::vector<fs::path> candidates;
    const fs::path cwd = event.at("cwd").get<std::string>();
    if (tool == "Bash") {
        if (output.value("interrupted", false) ||
            output.value("isImage", false) ||
            !output.value("stderr", "").empty() ||
            output.contains("persistedOutputPath") ||
            output.contains("backgroundTaskId")) {
            return std::nullopt;
        }
        auto parsed =
            printed_file(input.at("command").get_ref<const std::string&>());
        if (!parsed) return std::nullopt;
        printed = std::move(*parsed);
        candidates = {cwd / printed.directory / printed.path};
        // The event's directory may be the one before or after the `cd`.
        if (!printed.directory.empty() &&
            fs::path(printed.directory).is_relative()) {
            candidates.push_back(cwd / printed.path);
        }
        text = output.at("stdout").get_ptr<std::string*>();
    } else if (tool == "Read") {
        if (output.value("type", "") != "text") return std::nullopt;
        json& file = output.at("file");
        candidates = {input.at("file_path").get<std::string>()};
        const int lines = file.at("numLines");
        if (lines < 1) return std::nullopt;
        printed.first = file.at("startLine");
        if (printed.first < 1) return std::nullopt;
        printed.last = printed.first + lines - 1;
        text = file.at("content").get_ptr<std::string*>();
    }
    // Cheap first: most output is short.
    constexpr size_t kLargeBytes = 6 * 1024;
    constexpr int kLargeLines = 100;
    if (text == nullptr ||
        (text->size() < kLargeBytes &&
         std::count(text->begin(), text->end(), '\n') < kLargeLines)) {
        return std::nullopt;
    }

    for (const fs::path& candidate : candidates) {
        std::error_code ec;
        const fs::path file = fs::canonical(candidate, ec);
        if (ec || !fs::is_regular_file(file, ec)) continue;
        const auto content = file_bytes(file);
        if (!content) continue;
        const Excerpt asked = excerpt_of(*content, printed);
        if (without_last_newlines(*text) != without_last_newlines(asked.text)) {
            continue;
        }
        const auto transcript = transcripts_of(event);
        if (!transcript || may_have_edited(*transcript, file.string()) ||
            may_have_edited(*transcript, candidate.string())) {
            return std::nullopt;
        }
        const auto root = project_of(file);
        if (!root) return std::nullopt;
        const auto outline = indexed_outline(*root, file, *content);
        if (!outline) return std::nullopt;
        // By what was asked: a range that covers a short file is a range.
        const bool whole_file =
            tool == "Read"
                ? !input.contains("offset") && !input.contains("limit")
                : printed.first == 1 && printed.last == 0 &&
                      printed.from_end == 0;
        const fs::path saved = place_for(*text);
        auto shorter =
            shortened(root->generic_string(), file.generic_string(), asked,
                      whole_file, *outline, saved.string());
        if (!shorter || !save_printed(*text, saved)) return std::nullopt;
        *text = std::move(*shorter);
        if (tool == "Read") {
            output["file"]["numLines"] =
                std::count(text->begin(), text->end(), '\n') + 1;
        }
        return output;
    }
    return std::nullopt;
}

}  // namespace

std::optional<PrintedFile> printed_file(std::string_view command) {
    auto words = shell_words(command);
    if (!words) return std::nullopt;
    PrintedFile out;
    if (words->size() > 3 && (*words)[0] == "cd" && (*words)[2] == "&&") {
        out.directory = (*words)[1];
        words->erase(words->begin(), words->begin() + 3);
    }
    if (words->size() < 2 ||
        std::find(words->begin(), words->end(), "&&") != words->end()) {
        return std::nullopt;
    }
    const std::string program = std::move(words->front());
    words->erase(words->begin());
    auto take = [&](std::string_view option) {
        if (words->front() != option) return false;
        words->erase(words->begin());
        return !words->empty();
    };
    if (program == "cat") {
        out.numbered = take("-n");
    } else if (program == "nl") {
        // Without -ba it gives empty lines no number.
        if (!take("-ba")) return std::nullopt;
        out.numbered = true;
    } else if (program == "sed") {
        if (!take("-n") || !sed_range(words->front(), out)) return std::nullopt;
        words->erase(words->begin());
    } else if (program == "head") {
        const auto lines = line_option(*words);
        const auto last = lines ? count(*lines) : std::nullopt;
        if (!last) return std::nullopt;
        out.last = *last;
    } else if (program == "tail") {
        const auto lines = line_option(*words);
        if (!lines) return std::nullopt;
        const bool from_start = lines->starts_with('+');
        const auto n = count(std::string_view(*lines).substr(from_start));
        if (!n) return std::nullopt;
        (from_start ? out.first : out.from_end) = *n;
    } else {
        return std::nullopt;
    }
    if (words->size() != 1 || words->front().empty() ||
        words->front().starts_with('-')) {
        return std::nullopt;
    }
    out.path = std::move(words->front());
    return out;
}

bool may_have_edited(std::string_view transcript, const std::string& path) {
    const std::string name = fs::path(path).filename().string();
    for (size_t at = 0; at < transcript.size();) {
        size_t end = transcript.find('\n', at);
        if (end == std::string_view::npos) end = transcript.size();
        const auto line = transcript.substr(at, end - at);
        at = end + 1;
        // Parsing every line of a long session takes too long.
        if (line.find(name) == line.npos ||
            line.find("\"tool_use\"") == line.npos) {
            continue;
        }
        const json entry = json::parse(line, nullptr, false);
        if (!entry.is_object()) return true;  // Being written, or damaged.
        const json content =
            entry.value("message", json::object()).value("content", json());
        if (!content.is_array()) continue;
        for (const json& block : content) {
            if (!block.is_object() || block.value("type", "") != "tool_use") {
                continue;
            }
            const std::string tool = block.value("name", "");
            const json input = block.value("input", json::object());
            if (tool == "Read" || tool == "Grep" || tool == "Glob") continue;
            const std::string said = input.dump();
            if (said.find(name) == said.npos) continue;
            if (tool != "Bash") return true;
            const std::string command = input.value("command", "");
            if (printed_file(command)) continue;
            // Searches cannot write either, unless their output goes there.
            const bool searches =
                command.starts_with("lci ") || command.starts_with("grep ") ||
                command.starts_with("rg ");
            if (!searches || command.find_first_of(">;&|`$\n") != command.npos) {
                return true;
            }
        }
    }
    return false;
}

Excerpt excerpt_of(std::string_view content, const PrintedFile& printed) {
    const auto starts = line_starts(content);
    Excerpt out;
    out.total = static_cast<int>(starts.size());
    out.first = printed.from_end > 0
                    ? std::max(1, out.total - printed.from_end + 1)
                    : printed.first;
    out.last =
        printed.last == 0 ? out.total : std::min(printed.last, out.total);
    for (int line = out.first; line <= out.last; ++line) {
        const size_t from = starts[static_cast<size_t>(line) - 1];
        const size_t to = line < out.total ? starts[static_cast<size_t>(line)]
                                           : content.size();
        if (printed.numbered) {
            char number[24];
            std::snprintf(number, sizeof(number), "%6d\t", line);
            out.text += number;
        }
        out.text += content.substr(from, to - from);
    }
    return out;
}

std::optional<std::string> shortened(const std::string& root,
                                     const std::string& path,
                                     const Excerpt& asked, bool whole_file,
                                     const json& outline,
                                     const std::string& saved_as) {
    // An outline with holes would hide code without a word.
    if (outline.contains("symbols_unknown") || outline.contains("unread_parts") ||
        outline.contains("declarations_without_body") ||
        outline.at("symbols").empty() ||
        outline.value("total", 0) !=
            static_cast<int>(outline.at("symbols").size())) {
        return std::nullopt;
    }
    const int printed = asked.last - asked.first + 1;
    // Whoever names a range gets its lines, as many as `lci show` gives.
    const int shown = whole_file ? 0 : std::min(printed, kShowMaxLines);
    if (printed <= shown) return std::nullopt;

    std::string out;
    size_t end = 0;
    for (int i = 0; i < shown; ++i) end = asked.text.find('\n', end) + 1;
    out.append(asked.text, 0, end);

    const std::string from = std::to_string(asked.first + shown);
    out += "[lci: outline in place of lines " + from + "-" +
           std::to_string(asked.last) + " of " + std::to_string(asked.total) +
           " in " + path + "]\n";
    // The lines of the outline's functions and types, each counted once.
    std::vector<bool> told(static_cast<size_t>(printed - shown));
    for (const json& symbol : outline.at("symbols")) {
        const int line = symbol.value("line", 0);
        const int last = symbol.value("end_line", line);
        if (last < asked.first + shown || line > asked.last) continue;
        for (int i = std::max(line, asked.first + shown);
             i <= std::min(last, asked.last); ++i) {
            told[static_cast<size_t>(i - asked.first - shown)] = true;
        }
        out += std::to_string(line);
        if (last > line) out += "-" + std::to_string(last);
        out += "  " + symbol.value("type", "") + " " + symbol.value("name", "") +
               "\n";
    }
    if (std::count(told.begin(), told.end(), true) * 2 < printed - shown) {
        return std::nullopt;
    }
    const std::string range =
        from + "-" +
        std::to_string(
            std::min(asked.last, asked.first + shown + kShowMaxLines - 1));
    out += "[code: lci show -r " + shell_quoted(root) + " " +
           shell_quoted(path + ":NAME") + " or " +
           shell_quoted(path + ":" + range) +
           "; everything as it was printed: " + saved_as + "]";
    if (out.size() * 2 > asked.text.size()) return std::nullopt;
    return out;
}

int run_hook_posttooluse() {
    // The agent waits for the answer, and none is always right.
    static std::atomic<bool> decided{false};
    std::string answer;
    try {
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (!decided.exchange(true)) std::_Exit(0);
        }).detach();
        if (auto output = shorter_output(json::parse(std::cin))) {
            answer = json{{"hookSpecificOutput",
                           {{"hookEventName", "PostToolUse"},
                            {"updatedToolOutput", std::move(*output)}}}}
                         .dump(-1, ' ', false, json::error_handler_t::replace);
        }
    } catch (const std::exception&) {
        // An event of another shape than the ones known here, or no room.
        answer.clear();
    }
    if (decided.exchange(true)) {
        // Out of time: the other thread ends the process.
        std::this_thread::sleep_for(std::chrono::seconds(5));
    }
    std::cout << answer << std::flush;
    return 0;
}

}  // namespace lci::cli
