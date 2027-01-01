# MCP Tools Reference

What each tool of `lci mcp` answers. To start from a question, read
[I want to ...](I-WANT-TO.md); [REFERENCE.md](REFERENCE.md) lists the options of
every command and tool as the program states them.

## Conventions

- **Invocation**: standard MCP `tools/call` with a `name` and an `arguments`
  object. Every tool returns its payload as the text of a single
  `content[]` entry.
- **Output formats**: most tools emit **JSON**. The analysis tools
  (`code_insight`) emit **LCF** (LCI Compact Format) — a token-dense,
  section-based text format (`LCF/1.0\nmode=...\ntier=...\ntokens=...\n---\n`
  followed by `== SECTION ==` blocks).
- **Object IDs**: `search`, `list_symbols`, `inspect_symbol`, `code_insight`,
  etc. emit short encoded `object_id` strings (e.g. `VE`, `tG`). Feed them to
  `get_context {"id": "..."}` (comma-separated for several) to drill in.
- **Errors**: failures return a structured error result
  `{"operation": "<tool>", "error": "...", "success": false}` with the
  result flagged as an error. Tools **fail fast** — no fake/zeroed payloads.
  A parameter outside the tool's table below is rejected at dispatch with
  `unknown parameter(s): <list>` and an allowlist, so removed parameters
  (`browse_file.show_imports`, `inspect_symbol.max_depth`, both removed as
  unread in S6) error loudly instead of silently returning unmodified output.
- **Determinism**: all list output is sorted with total-order tiebreakers
  (no hash-iteration order in user-visible output).
- **Narrowed sessions**: `lci mcp --tools a,b,c` lists and serves only the
  named tools; a call to any other tool (or `info` about one) gets `-32602`
  naming the tools the session serves, the `info` overview lists only the
  served tools, and an unknown or empty name fails at startup. See
  `site/src/content/docs/mcp-server.mdx` ("Serving a subset of tools").


### Not-applicable answers (all tools)

A well-formed request whose environmental precondition is absent — index
still warming, empty index, analyzer unpopulated, non-git root, feature
gated off — or a definitive lookup miss (symbol/file not found) returns a
**successful** payload with `available: false` (or `found: false`) plus a
`reason` and `hint`, never an error result. Error results are reserved for
caller mistakes (bad parameters) and genuine internal failures.

## Levels of an element

`list_symbols`, `inspect_symbol`, `browse_file`, `show`, `dict` and the
`elements` of `search` say as much of a function or type as `levels` asks for:
a comma-separated list, in any combination.

| Level | Fields |
|-------|--------|
| tags | `tags.author`: what the source or a manifest says with `@lci:`. `tags.computed`: `words` (of its name and the names around it), `module`, `effects`, `cluster` (the part of the call graph it is in) |
| name | `name`, `type`, `file`, `line`, `author_name` (`@lci:name`) |
| signature | `signature`, `signature_types[]` with the `file` and `line` of each type of the project in it. In a list of many: the first line only |
| summary | `summary{from, text}`: the first sentence of its comment, else `@lci:desc`; `from` is `comment`, `author` or `none` |
| body | `body`: the comment and the code; `body_lines_left_out`, `body_stale` |
| parent | `scope_chain[]`, `parent` with its `object_id`, name, place and summary |
| related | `callers[]`, `shared_name`, `callees[]`, `type_hierarchy`, `types[]`, `tests[]` |
| meta | `end_line`, `lines_of_code`, `is_exported`, `complexity`, `incoming_refs`, `outgoing_refs`, `shared_name`, `parameter_count`, `receiver_type`, flags; for one element also `lines_with_name` and `last_change` |

`shared_name{declarations, note}` comes where several declarations of one
language have the name: overloads, or a method and a property. lci does not
resolve the types that tell them apart, so a use counted for one may belong to
another, and a count of 0 does not mean unused. A prototype with its body, and a
type with its constructors or its C typedef, are one declaration; locals do not count.
`callers` and `get_context` give the same field.

Without `levels` the answer has tags, name and signature. `all` is every level
but the body. The `object_id` always comes. `costs` says how many characters
each level that was not asked for would add to this answer. The older `include`
words still work: `doc` is summary, `scope` is parent, `callers`, `callees` and
`type_hierarchy` are related, `refs` and `flags` are meta, `annotations` is
tags.

The options that say how much an answer holds have other words elsewhere:

| Tool | Option | Values, from little to much |
|------|--------|-----------------------------|
| `list_symbols`, `inspect_symbol`, `browse_file`, `show`, `dict`, `elements` of `search` | `levels` | the table above |
| `search` | `output` | `count`, `files`, `line` (default), `ctx`, `ctx:N`, `full`; `graph` is another form |
| `search` | `include` | adds to strong matches: `object_ids`, `breadcrumbs`, `refs`, `signature` |
| `get_context` | `mode` | `quick`, none (default), `full`; `relationships`, `semantic`, `usage`, `variables` pick one part |
| `get_context` | `include_sections` | `relationships`, `variables`, `semantic`, `structure`, `usage`, `ai` |
| `context` (load) | `format` | `outline`, `signatures`, `full` (default) |
| `code_insight` | `mode` | `overview` (default), `unified`; `statistics`, `structure`, `detailed`, `git_analyze`, `git_hotspots` are reports of their own |
| `index_stats` | `mode` | `summary` (default), `health`, `detailed`; `progress` |

## Where the command line and MCP differ

| Question | Command | MCP tool | Difference |
|----------|---------|----------|------------|
| Search by one word | `lci search` | `search` | The command finds the text as it is written. MCP also tries synonyms, unless `semantic` is false. |
| Search by several words | `lci search` | `search` | Both name the functions and types meant (`elements`). For the lines, the command wants the whole text; MCP also takes lines with one of the words. |
| Case | `lci search` | `search` | The command heeds it unless `-i`, and names `-i` when it finds nothing; MCP ignores it unless `flags=cs`. Meant so. |
| Regex | `lci search -E` | `search` with `flags=rx` | MCP also tries a pattern that looks like one. The command takes it as literal text, and names `-E` when it finds nothing. Meant so. |
| Check a name | `lci name-check NAME` | `dict` with `name` | None in the answer; the command exits with 1 on a finding. |
| Faults in a change | `lci git-analyze` | `git_analysis` | None: both look at staged changes unless given a scope. |
| What a change affects | none | `code_insight`, `analysis=impact` | Only through MCP, on purpose. Starts from all uncommitted changes. |
| Changed functions, code at a commit | `lci changed`, `--at` | none | |
| Functions by label | none | `semantic_annotations` | Only through MCP, on purpose. |
| Side effects, the report on the project | none | `side_effects`, `code_insight` | |
| Files by path | `lci list` (all of them) | `find_files` | |

## Tool index

| Tool | Output | Purpose | Since |
|------|--------|---------|-------|
| [`info`](#info) | JSON | Per-tool help + server version | 0.6.0 |
| [`search`](#search) | JSON | Semantic + literal + regex content search | 0.6.0 |
| [`find_files`](#find_files) | JSON | File-path search (fuzzy / glob) | 0.6.0 |
| [`get_context`](#get_context) | JSON | Detailed context for object IDs or names, with call hierarchy + purity | 0.6.0 |
| [`context`](#context) | JSON | Save / load code-context manifests for agent handoff | 0.6.0 |
| [`list_symbols`](#list_symbols) | JSON | Enumerate + filter symbols (the "ls" for code) | 0.6.0 |
| [`inspect_symbol`](#inspect_symbol) | JSON | Deep inspect one symbol | 0.6.0 |
| [`browse_file`](#browse_file) | JSON | Symbol outline for a file | 0.6.0 |
| [`show`](#show) | text | Whole code of functions and types, by name or line range | after 0.10.6 |
| [`dict`](#dict) | JSON | What this project calls something, and the elements meant | after 0.10.6 |
| [`callers`](#callers) | JSON | Resolved call sites for a symbol | 0.10.0 |
| [`index_stats`](#index_stats) | JSON | Index status + health | 0.6.0 |
| [`debug_info`](#debug_info) | JSON | Deep diagnostics | 0.6.0 |
| [`semantic_annotations`](#semantic_annotations) | JSON | Query `@lci:` labels / categories | 0.6.0 |
| [`side_effects`](#side_effects) | JSON | Function purity + side-effect analysis | 0.6.0 |
| [`code_insight`](#code_insight) | LCF | Codebase intelligence (overview / stats / structure / git) | 0.6.0 |
| [`git_analysis`](#git_analysis) | JSON | Git change analysis (duplicates / naming / metrics) | 0.6.0 |

Everything here is built. `0.6.0` stands for that version or an older one, "after 0.10.6" for the next release.
`levels`, the `elements` of `search` and `@lci:name`/`@lci:desc` came after 0.10.6; `analysis=errors` and
`analysis=resources` of `code_insight` are a beta that is off until `.lci.kdl` says `insight { error_report "on" }`.

---

## info

Help for a specific tool, or server version. Case-insensitive `tool` arg.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `tool` | string | (empty) | The name of a tool, `version`, or omitted for an overview |

- `tool=version` → `{name, server_name, server_version, mcp_version, capabilities}`.
- `tool=<name>` → `{name, description, parameters, parameter_aliases?}`.
- omitted → `{available_tools[], quick_start, server, tagline, why_use_lci[]}`.

No errors; unknown tool names fall back to the overview.

---

## search

In-memory content search (not file paths), designed for fast interactive use.
Multi-layer: literal match → semantic term and synonym expansion → regex fallback.
Results are grouped per file, each hit carrying the enclosing symbol's
metadata.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `pattern` | string | — | Search pattern (required unless `patterns` set). Literal, or regex with `flags=rx`. Case-insensitive by default. |
| `patterns` | string | (empty) | Several patterns in one call, comma-separated, e.g. `parseConfig,loadConfig,ConfigError` (OR search). Use it instead of one call per pattern. Replaces `pattern` and semantic expansion. A pattern that contains a comma goes in `pattern`. |
| `max` | integer | 15 | Max results, clamped [1, 100]. |
| `output` | string | `line` | `line` (1 ctx line), `ctx` (5), `ctx:N`, `full` (10), `files`, `count`, `graph` (compact Graphify-style nodes). |
| `flags` | string | (empty) | Comma list: `cs` case-sensitive, `wb` word-boundary, `nt` no-tests, `nc` no-comments, `iv` invert, `rx` regex. |
| `include` | string | (empty) | Add-ons for strong matches (score ≥ 0.5): `breadcrumbs`, `refs`, `object_ids`/`ids`, `signature`. Unknown token → error. |
| `symbol_types` | string | (empty) | Comma list filter, e.g. `function,class`. |
| `max_per_file` | integer | 0 | Cap matches per file (0 = no cap). |
| `semantic` | boolean | true | Split-term and synonym fan-out when `patterns` is empty. Split terms match case-insensitively so `export dialog` finds `ExportDialog`. |
| `languages` | array | (empty) | Language filter (aliases ok), e.g. `["go","python"]`. |
| `filter` | string | (empty) | Include ONLY matching files: comma-separated languages, extensions or globs, e.g. `go`, `md,*.yml`, `src/**/*.py`. |
| `path` | string | (empty) | Root-relative scope: directory prefix (`src/http`) or glob (`**/*.kt`). |
| `levels` | string | `tags,name,signature` | What to say of each entry of `elements`; see [Levels](#levels-of-an-element). |

**Output** (default): `{results[], other_files{}, showing, total_matches}`.
`results[]` groups hits per file: `{file, hits[]}`. Each hit: `line`, `match`
(omitted when every hit shares one uniform match, hoisted to top-level
`match` instead), and — deduped across consecutive hits inside the same
symbol — `sym`, `type`, `id` (object ID), `exported`, `callers`
(incoming-reference count excluding the symbol's own definition-site
self-reference; omitted at zero), optional `signature`, optional
`references`
{`incoming_count`,`outgoing_count`}, optional `breadcrumbs[]`, and `text`
(trimmed matched source line) or `ctx[]` when `output` requests full
context. Non-code files with hits collapse into `other_files{path: count}`
instead of a `results[]` entry. `output=files` → `{files[], total_matches,
unique_files}`. `output=count` → `{total_matches, unique_files, counts{}}`.
`output=graph` → `{mode:"graph", traversal:"ranked-search", start[],
nodes[]}` where each node carries `label`, `src`, `loc`, and indexed symbol
metadata when a search hit belongs to a symbol.

### Elements

A pattern of two or more plain words, such as `worktree folder`, also gets
`elements[]`: up to 10 functions and types whose names, tags, summaries and
parents have those words, best first, with `matched` saying which words were
found where, and `costs`. The words go through the project's dictionary (see
[`dict`](#dict)) first. One word, `patterns`, a regex, and the `cs`, `wb` and
`iv` flags search text only.

### Semantic ranking

For `semantic=true`, an input such as `export dialog` searches the original
phrase plus the individual terms. Results are merged by file and line. A line
matching both terms ranks above lines matching only `export` or only `dialog`.
When one identifier contains every term as camelCase, PascalCase, or
snake_case components, it receives an additional identifier-coverage boost.
The expected order is therefore:

1. `ExportDialog`, `exportDialog`, or `export_dialog`
2. A line containing separate `export` and `dialog` identifiers
3. A line containing only one term

For example, given files containing `ExportDialog`, `export const dialog`,
and `export const unrelated`, `search {"pattern":"export dialog"}` returns
the file containing `ExportDialog` first. The compound matches both split
terms case-insensitively and receives both line coverage and identifier
coverage; the separate-term line receives line coverage only.

The order is one of lines, not a promise that the right function is among them:
words that stand neither in the line nor in a synonym of lci's list find
nothing, and `max` cuts the list. `elements` is the part that looks at names,
comments and parents; [its rate](../benchmarks/findability/README.md) is 31 of
48 questions with the right one among the first three.

Synonym matches remain lower priority than matches on words supplied by the
caller. `patterns=` is an explicit OR query and does not apply semantic-term or
identifier-coverage ranking. Its patterns share `max` evenly, so a common one
does not push out the others; places that a rare one leaves go to the rest.

**Notable**: case-insensitive by default; regex auto-fallback (0.7 score
penalty) when a pattern *looks* regex-y; `refs`/`breadcrumbs` only attach to
matches with normalized score ≥ 0.5; the enclosing symbol is the innermost
symbol whose line range covers the match (a local variable only when nothing
else covers the line), resolved by a scan of the file's symbols in the pinned
snapshot (stable empty fields when a match is outside any symbol).

**Errors**: missing `pattern` and `patterns`; unrecognized `include` token.

**Not applicable**: index unavailable.

---

## find_files

File-path search (like `find`/`fd`): fuzzy, glob, type filter.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `pattern` | string | — | Required. Path pattern; spaces → multi-word boost. |
| `max` | integer | 50 | Clamped [1, 200]. |
| `filter` | string | (empty) | Language name (`go`, `py`) or glob (`*.ts`). |
| `flags` | string | (empty) | `ci` case-insensitive, `exact` exact-path only. |
| `include_hidden` | boolean | false | Include dot-prefixed components. |
| `directory` / `path` | string | (empty) | Restrict to a path prefix. `path` is an alias, matching `search`'s parameter name. |

**Output**: `{results[], total_matches, pattern}`, plus `hidden_left_out` (how
many matches a dot-prefixed name keeps out) when there are any and
`include_hidden` is false. Each result: `path`, `score`,
`match_type` (`exact`, `exact_filename`, `exact_filename_noext`, `substring`,
`fuzzy`, `path_component`, `word_substring`), `file_id`.

**Notable**: scoring hierarchy exact → filename → substring → fuzzy
(Levenshtein); multi-word patterns add +0.15/word (cap +0.5); deterministic
sort score desc, then `file_id`, then path.

**Errors**: missing `pattern`.

**Not applicable**: no files in index; index unavailable.

---

## get_context

Detailed context for object IDs (from `search`) or a symbol name, with call
hierarchy and purity. `id` and `name` are mutually exclusive.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `id` | string | (empty) | Comma-separated object IDs. Aliases: `symbol_id`, `object_id`, `object_ids`, `oid`. Accepts `oid=VE,tG` form. |
| `name` | string | (empty) | Symbol name (enables name path + call hierarchy). Works with or without `mode`; `mode` only tunes depth/sections. |
| `mode` | string | (empty) | `full` (depth 5, ai text), `quick` (depth 2, sections relationships+structure), `relationships`, `semantic`, `usage`, `variables`. |
| `include_call_hierarchy` | boolean | false | Adds `caller_names[]`/`callees[]`/`call_tree`; integer `callers` is unaffected. |
| `max_depth` | int | 1 (or mode preset) | Call-tree depth, clamped [1, 10]. |
| `include_sections` / `exclude_sections` | array | — | Whitelist/blacklist of `relationships`, `variables`, `semantic`, `structure`, `usage`, `ai`; `callers`/`callees` also name the call hierarchy (relationships). The rich `context` holds only the requested sections. |
| `include_ai_text` | boolean | true (`quick`: false) | Fill the `ai` section's prose fields. |
| `confidence_threshold` | number | 0.3 | Drop relationship references scored below it. A value outside [0, 1] is an error. |
| `symbol` + `path` | string | (empty) | Auto-search path: if both set with no `id`, returns a workflow hint, not context. |

**Output**: `{count, contexts[], errors[]}` (`errors[]` on the id path only). Each context:
`file_path`, `line`, `object_id`, `symbol_name`, `symbol_type`, `is_exported`,
`signature` (if any), `definition`, `context[]`, `callers` (integer
incoming-reference count excluding the definition's own self-reference,
omitted at zero; always an integer, never an array), `shared_name` (where
other declarations have the name and the count may be theirs, see
[levels](#levels-of-an-element)), and `purity`
{`is_pure`, `purity_score`, `unknown_calls[]`, `confidence`, `local_effects[]`,
`transitive_effects[]`, `reasons[]`} for functions/methods.
`include_call_hierarchy` adds `caller_names[]`, `callees[]`, `call_tree`
(cycle-marked) and `lines_with_name` (indexed lines holding the name, also
those of a call whose receiver type is unknown and that has no entry in
`caller_names`); the trees of one answer hold at most 10000 nodes together, and
one cut short has `call_tree_truncated`: true; the hierarchy lists are separate keys so `callers` keeps one
type in every mode. `id` and `name` take the same options; the rich `context`
is of the first symbol they resolve to.

A rich (mode/section) request adds `context`, `metadata` and `performance`
{`total_time_ms`, `component_breakdown`: measured milliseconds for each section
filled, including those filled because a requested one reads them}.

**Errors**: neither `id` nor `name`; both `id` and `name`; an unknown `mode` or
section name; `include_call_hierarchy` with more than 100 ids; per-id resolution
errors collected in `errors[]`; index unavailable.

---

## context

Save / load code-context manifests for agent handoff. Compact (2–5 KB)
manifests of references (files, symbols, line ranges, roles, expansion
directives) that hydrate back into full source + call graph + purity.

| Param | Type | Req | Description |
|-------|------|-----|-------------|
| `operation` | string | yes | `save` or `load`. |
| `refs` | array | save | Each: `f` (file, req), `s` (symbol), `l`{`s`,`e`} (1-indexed lines), `role`, `n` (note), `x` (expansion directives). |
| `task` | string | no | Free-form task text, persisted. |
| `to_file` / `to_string` | string / bool | save | Write manifest to file, or return JSON string. One required. |
| `append` | bool | no | Merge with existing manifest at `to_file`. |
| `from_file` / `from_string` | string | load | Read manifest. One required. |
| `format` | string | no | Load output: `full` (source), `signatures`, `outline`. Default `full`. |
| `filter` / `exclude` | array | no | Include / exclude refs by role, before expansion. |
| `max_tokens` | int | no | Token budget; hydration stops + sets `truncated`. 0 = unlimited. |

**Manifest** (compact Go-shape keys): `t` task, `c` created (RFC3339Nano),
`v` version, `p` project_root, `r` refs[], `s` stats {`rc`,`tl`,`fc`,`rb`}.
A saved ref also carries `h`, a hash of its code at that moment.
Files written atomically (temp + rename). Verbose key aliases accepted on load
only (warn once on stderr).

**save output**: `{saved | manifest, stats{ref_count,file_count,total_lines}, ref_count, file_count}`.
**load output**: `{task, refs[] (with source, symbol_type, signature, is_exported, is_external), stats{refs_loaded,symbols_hydrated,tokens_approx,expansions_applied,truncated}, warnings[]}`.

A loaded ref has `"changed": true` when its code is another than when it was
saved; its `source` is the code of now. After a compaction, `load` thus gives
back the saved functions alone and says which of them to read again. Code that
only moved to other lines is not changed. Manifests without `h` load as before.

Expansion directives in `x`: `callers[:N]`, `callees[:N]`, `implementations`,
`interface`, `siblings`, `tests`, `doc`, `signature` — applied within the
remaining token budget. Unknown directives are skipped. On every load, bounded
or not, a directive's depth is clamped to 5 and one load expands at most 512
targets; either clamp sets `stats.traversal_truncated` and adds a warning.
`tests` adds the test code that references the symbol. `doc` replaces a
symbol's source with its comment or docstring, empty when it has none. A
bounded load (`max_tokens` > 0) also refuses more than 128 input refs.

**Errors**: empty `refs`; no `to_file`/`to_string`; no `from_file`/`from_string`;
file not found; invalid JSON / manifest; invalid `operation`; a `to_file` that
resolves outside the project root, lies under a `.git` directory, or names an
existing file that is not a manifest (a save creates a new file or replaces a
manifest, nothing else).

**Not applicable**: index unavailable.

---

## list_symbols

Enumerate + filter symbols across the index. The "ls" for code.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `kind` | string | — | **Required.** Comma list: `func`/`fn`, `type`, `struct`, `interface`/`iface`, `method`, `class`/`cls`, `enum`, `variable`/`var`, `constant`/`const`, `field`, `property`, `module`, `namespace`, `constructor`, `trait` and every other `type` an answer shows, or `all`. An unknown kind is an error that lists the known ones. |
| `file` | string | (empty) | Glob path filter (exact / basename / suffix). |
| `exported` | boolean | (omit) | true = exported only; false = unexported only. |
| `name` | string | (empty) | Case-insensitive substring on name. |
| `receiver` | string | (empty) | Filter methods by receiver type. |
| `min_complexity` / `max_complexity` | int | — | Cyclomatic complexity bounds. |
| `min_params` / `max_params` | int | — | Parameter-count bounds. |
| `flags` | string | (empty) | `async`, `variadic`, `generator`, `method` (AND). |
| `sort` | string | `name` | `name`, `complexity`, `refs`, `line`, `params` (file/line tiebreak). |
| `max` | integer | 50 | Clamped [1, 500]. |
| `offset` | integer | 0 | Pagination offset. |
| `levels` | string | `tags,name,signature` | See [Levels](#levels-of-an-element). |
| `include` | string | (empty) | Older name of `levels`. |

**Output**: `{symbols[], total, showing, has_more,
declarations_without_body?, symbols_unknown?, unread_parts?,
first_unread_line?}` (the last four, as in `browse_file`, when `file`
names one file), and `costs`. Each symbol has its `object_id` and the fields of
the levels asked for.

**Errors**: missing `kind`.

**Not applicable**: index unavailable.

---

## inspect_symbol

Deep inspection of one symbol by name or ID.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `name` | string | (empty) | Exact name (may be ambiguous). One of name/id required. |
| `id` | string | (empty) | Encoded object ID(s), comma-separated. |
| `file` | string | (empty) | Glob disambiguator. |
| `type` | string | (empty) | Symbol-type disambiguator. |
| `levels` | string | `tags,name,signature` | See [Levels](#levels-of-an-element). |
| `include` | string | (empty) | Older name of `levels`. |

**Output**: `{symbols[], count, costs}`. Each symbol has its `object_id` and the
fields of the levels asked for.

**Errors**: neither `name` nor `id`.

**Not applicable**: index unavailable.

---

## browse_file

Symbol outline for a single file, with optional stats.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `file` / `path` / `file_id` | string / int | — | One required (file path glob, or numeric id). `path` is an alias for `file`. |
| `kind` | string | (empty) | Symbol-kind filter (as `list_symbols`). |
| `exported` | boolean | (omit) | Export filter. |
| `sort` | string | `line` | `line`, `name`, `type`, `complexity`, `refs`. |
| `max` | integer | 100 | Clamped [1, 100000]. |
| `locals` | boolean | false | Also list variables and parameters inside functions. |
| `levels` | string | `tags,name,signature` | See [Levels](#levels-of-an-element). |
| `include` | string | (empty) | Older name of `levels`. |
| `show_stats` | boolean | false | Append file-level stats. |

**Output**: `{file{path,file_id,language}, symbols[], total, showing,
has_more, more_hint?, declarations_without_body?, declarations_hint?,
symbols_unknown?, symbols_unknown_hint?,
unread_parts?, first_unread_line?, unread_parts_hint?,
locals_left_out?, locals_hint?, stats?}`. A cut list says
so: `total` counts every match, `showing` the listed ones, and `more_hint`
names the `max` that lists them all. `locals_left_out` counts the matches that
only `locals=true` lists. `symbols_unknown` (`oversize`, `minified_bundle` or
`unsupported_grammar`) says that the file was indexed as text only: an empty
list is then no proof of a file without symbols. A symbol with
`"declaration": true` has its body elsewhere: a C or C++ prototype, a TypeScript
overload signature, a method that a Go interface or a Rust trait declares.
`def`, `get_context`, `list_symbols` and `inspect_symbol` say the same.
`declarations_without_body` counts the C and C++ classes that the file only
names (`class Edge;`), which have no symbol. `unread_parts` counts the parts
that the parser could not read, often a declaration cut in two by `#if`: symbols
in or around them can be missing. `stats`:
`symbol_count`, `function_count`, `type_count`, `exported_count`,
`max_complexity`, `avg_complexity` (computed over the whole file, not the
filtered subset).

Two declarations without a keyword of their own are listed as well, here and in
`list_symbols`, `inspect_symbol` and `def`:

- **Python**: the first `self.name = ...` (or `self.name: T`) in the methods of
  a class, in the order of the file, declares a `field` of that class. Not only
  `__init__` counts, and `self.a, self.b = ...` declares both. A later
  assignment is a use of the field, and so is every assignment to a name that
  the class body declares. `cls.name = ...`, `other.name = ...`,
  `self.name += ...`, and `self` outside of a class declare nothing.
- **JavaScript, TypeScript**: a function written in an object literal is a
  `method`, wherever the literal stands: `{ open() {} }`, `{ close: () => {} }`,
  `{ run: function () {} }`. The property name must be written out: under a
  computed key only the short form is listed (`{ [key]() {} }`, as `[key]`).
  Properties with any other value (`size: 3`, `close: shut`, `save: wrap(() => {})`)
  are not listed.

A `file` that is the whole path from the root means that file. When it only
matches the end of more than one indexed path, the lexicographically
smallest root-relative path is browsed and the response adds `ambiguous`
(the first 20 matching paths, sorted), `ambiguous_total` (the full count)
and `ambiguous_hint`.

**Errors**: neither `file` nor `file_id`.

**Not applicable**: file not found (`found: false` + `hint`); index
unavailable.

---

## show

The code behind names, in place of reading the file: each target's doc comment,
attributes and whole body, as plain text.
`lci show` and `POST /show` give the same text.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `targets` | string | — | Required. One or more, comma-separated; see below. |
| `max_lines` | integer | 200 | Most lines for one target. |
| `levels` | string | (empty) | Answer as JSON with these levels of each target instead of its code; see [Levels](#levels-of-an-element). |

A target is one of:

- `Name`, `Type.Name`, `Type::Name`: every definition of the name (in that type)
- `path/File.cs:Name`: those in this file; the end of the path is enough
- `path/File.cs:120-180`: these lines, widened to the functions they touch

**Output**: per piece of code a header `path:first-last kind name`, then its
lines as they are in the file, each ended by LF. After the lines that the
header names, a line that starts with `...` is a note, not code. Nothing is cut
without one:

- A definition over `max_lines` answers with its first quarter of `max_lines`,
  an outline of the rest and the targets that show the next part and all of it.
- Definitions of the same name that no longer fit are listed with their lines.
- A function that a range touches and that does not fit is named with its lines.
- A file that changed since it was indexed is marked, because the lines may no
  longer be its code.

With `levels`: `{symbols[], not_found[], costs, text?}`, where `text` says why a
target named nothing.

**Errors**: missing `targets`; `max_lines` under 1; no target named anything.
A target that names nothing beside others that do is explained in the text.

---

## dict

What this project calls something. Ask before you name a new function or look
for one with words of your own.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `word` | string | — | One word or several. Either this or `name`. |
| `name` | string | — | A name to check before you use it. |
| `kind` | string | (empty) | With `name`: what it is for, such as `function` or `class`. |
| `file` | string | (empty) | With `name`: the file it is for. |
| `levels` | string | `tags,name,signature` | What to say of each element; see [Levels](#levels-of-an-element). |
| `path` | string | (empty) | Only elements under this folder. |
| `max` | integer | 10 | Most elements, at most 100. |

**Output**: `{words[], elements[], costs}`. Each of `words`:

- `word`, `elements_named`: how many elements have it in their name
- `term{name, meaning, in_code[], avoid[], file}`: when the project's glossary
  has it, as the term itself, as its name in the code or as a word to avoid.
  The glossary is `glossary.md`, `domain-dictionary.md` or
  `ubiquitous-language.md`, in any case, at the root or under `docs/`, or
  `CONTEXT.md` at the root. `in_code` is there when the entry names any
- `names_where_comments_say_it[]`: words in the names of the elements whose
  comments have this word, with how many `elements`
- `guesses[]`: words that often mean the same elsewhere, only when the project
  says nothing about it

`elements[]` are as in `search`.

With `name`: `{name, findings[], elements[], costs}`. A finding has `issue_type`,
`issue`, `suggestion` and an example in `similar_names`:

- `synonym_split`: the project has another word for this
- `mixed_terms`: the name has two words for one concept
- `same_words`: an element has the same words in another form or order
- `case_mismatch`: not the case of the language; a test may have the case of the
  project's other tests
- `hard_to_find`: for an element that exists: a search for what its comment says
  shows others first

**Errors**: neither or both of `word` and `name`; an unknown level.

---

## callers

Resolved call-graph query for a symbol — confirmed callers grouped by
enclosing function, with call-site lines and counts. Not a text scan;
dynamic-dispatch and unresolved call sites are listed separately, never
mixed into confirmed callers.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `name` | string | — | Required. Exact symbol name. |
| `max` | integer | 50 | Max caller groups, clamped [1, 1000]. Sets `truncated=true` when the cap is hit. |

**Output**: `{symbol, summary, definitions[], callers[], total_callers,
total_call_sites, truncated, dynamic_call_sites[]?, dynamic_count?,
dynamic_certainty?, unresolved_call_sites[]?, unresolved_count?,
other_language_call_sites?, shared_name?}`. `summary` is one line that counts every kind of
site. `total_callers` and `total_call_sites` count confirmed ones only, so 0
there does not mean unused. `dynamic_certainty` is `probable` when the index
holds one implementation of the name in the calling language and `possible`
otherwise; a method that an interface or abstract class only declares is none.
`other_language_call_sites` counts sites that share only the name with a
definition in another language; they are not listed. `shared_name` says that
several declarations have the name, so a site may belong to another one than
the one you mean, see [levels](#levels-of-an-element). `definitions[]`: `name`,
`type`, `file_path`, `line`. `callers[]` is grouped by enclosing function
(file-scope call sites group per file under `caller: "<file scope>"`):
`caller`, `caller_type` (omitted for file scope), `file_path`, `line`
(caller's declaration line), `call_lines[]`, `call_count`. Groups sort by
`file_path`, then `line`, then `caller`. `dynamic_call_sites[]` /
`unresolved_call_sites[]` (when non-empty) each carry `caller?`, `file_path`,
`line` for sites that could not be attributed to a confirmed caller.

**Errors**: missing `name`.

**Not applicable**: no callable definition of `name` found — returns
`hint` plus `similar_symbols[]` when a fuzzy near-miss exists; index
unavailable.

---

## index_stats

Index status + health.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `mode` | string | `summary` | `summary`, `detailed`, `progress`, `health`. |
| `include_memory` | boolean | false | Append `memory_usage`. |
| `include_components` | boolean | false | Force `component_health` in summary. |

- **summary** → core metrics: `file_count`, `symbol_count`, `reference_count`,
  `total_size_bytes`, `index_time_ms`, plus `timestamp`, `server_ready` (a
  whole index is published), `status` (`ready`/`indexing`), `progress` (when
  indexing) and `watcher` `{enabled, pending_events}` (only while the server
  watches the root; `pending_events` counts changes not yet taken into a
  batch).
- **detailed** / **health** → adds `component_health`
  (`symbol_index_ready`, `trigram_index_ready`, `ref_tracker_ready`,
  `call_graph_populated`, `file_content_store_ready`,
  `trigram_filtered_files`, `content_store_files`, `reference_stats`) +
  `warnings[]`; **detailed** also adds `memory_usage`. The index publishes in
  one commit, so the `*_ready` flags change together.
- **progress** → summary with the `progress` object, also when idle:
  `is_indexing`, `phase` (`scanning`/`indexing`/`merging`/`idle`),
  `total_files`, `files_scanned`, `files_processed`, `elapsed_ms`,
  `overall_progress` (percent of files parsed; absent while the total is not
  known).
- `memory_usage` → `rss_bytes` of the process, `rss_anon_bytes` (Linux), and
  `index` bytes by component: `postings_bytes`, `references_bytes`,
  `symbols_bytes`, `trigram_bloom_bytes`, `content_store_bytes`,
  `total_bytes` (`index_size_bytes` of `/stats`).

**Errors**: unknown mode.

**Not applicable**: index unavailable. `include_watch_mode` is not a
parameter; passing it is an unknown-parameter error.

---

## debug_info

Deep diagnostics for index troubleshooting.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `mode` | string | `overview` | `overview`, `symbols`, `references`, `types`, `files`. |
| `file_id` | integer | 0 | For `files` mode. |
| `file_path` | string | (empty) | For `files` mode. |
| `max_results` | integer | 20 | Clamped [1, 100]. |
| `verbose` | boolean | false | Per-symbol detail in `files` mode. |

- **overview** → `total_files/symbols/references`, `unique_languages`,
  `avg_symbols_per_file`, `avg_refs_per_symbol`, `language_breakdown{}`,
  `type_breakdown{}`.
- **symbols** / **types** → `symbols_by_type{}`.
- **references** → `top_referenced_symbols[]` (name, type, file, incoming_refs),
  sorted desc, capped at `max_results`.
- **files** → `files_by_language{}`; with `file_id`/`file_path` adds `file_info`
  (+ `symbols[]` when `verbose`).

All responses carry `mode` + `timestamp_ms`.

**Errors**: unknown mode.

**Not applicable**: index unavailable.

---

## semantic_annotations

Query symbols by `@lci:` labels / categories, including labels propagated
through the call graph.

Annotations can live inline as `@lci:` comments near symbols, or in external
JSON manifests when source files should not be edited. MCP loads these project
root manifests at startup:

- `.lci/annotations/*.json`
- `.lci/annotations.json`
- `.lci-annotations.json`
- `lci-annotations.json`

Each manifest can be a JSON array or an object with an `annotations` array:

```json
{
  "annotations": [
    {
      "file": "okhttp/src/commonJvmAndroid/kotlin/okhttp3/OkHttpClient.kt",
      "symbol": "address",
      "labels": ["api-usage", "value-flow"],
      "category": "connection-routing",
      "tags": {
        "flow": "OkHttpClient.connectionSpecs -> Address.connectionSpecs"
      }
    }
  ]
}
```

Entries resolve against indexed symbols by `file` plus `symbol` and/or `line`.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `label` | string | (empty) | Label to search (one of label/category required). |
| `category` | string | (empty) | Category to search. |
| `min_strength` | number | 0.0 | Min propagated-label strength. |
| `include_direct` | boolean | true* | Include direct `@lci:` annotations. |
| `include_propagated` | boolean | true* | Include call-graph-propagated labels. |
| `max_results` | integer | 100 | Clamped [1, 10000]. |

*If neither include flag is set, both default on.

**Output**: `{annotations[], total_count}`. Each annotation: `symbol_name`,
`file_id`, `id` (base-63 object ID accepted by `get_context`/`inspect_symbol`;
omitted when no indexed symbol sits on the annotated line), `file_path`,
`line`, optional `direct_labels[]`, `category`, `tags{}`,
`propagated_labels[]` (`label`, `strength`, `hops`, `source_name`,
`source_file`). Category results de-duped against label results by source
position (`file_id` + `line`).

**Errors**: neither `label` nor `category`.

---

## side_effects

Function purity + side-effect analysis (param/global/closure/field writes,
I/O, throws), with transitive call-graph analysis.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `mode` | string | `summary` | `symbol`, `file`, `pure`, `impure`, `category`, `summary`. |
| `symbol_name` | string | (empty) | For `symbol` mode. |
| `symbol_id` | string | (empty) | For `symbol` mode, instead of `symbol_name`. |
| `file_path` | string | (empty) | For `file` mode (or symbol lookup). |
| `file_id` | integer | (empty) | For `file` mode, instead of `file_path`. |
| `category` | string | (empty) | For `category` mode. |
| `include_reasons` | boolean | false | Impurity reason strings. Every impure result carries at least one: callee classification (names the callee + category), throw sites (line), writes, or dynamic calls. |
| `include_transitive` | boolean | false | Transitive effects from callees. |
| `include_confidence` | boolean | false | Confidence levels. |
| `max_results` | integer | 100 | Clamped [1, 10000]. |

`is_pure: true` says that no effect was found. `unknown_calls[]` beside it names
the calls whose effects lci does not know (a library, or a function that has
unknown calls itself); `purity_score` is then 0.8 instead of 1.0.

- **symbol** → one function's purity record (categories, access patterns,
  violations, error handling).
- **file** → all functions in `file_path`.
- **pure** / **impure** → filtered list + `total_count`.
- **category** → functions exhibiting a category. Valid: `param_write`,
  `receiver_write`, `global_write`, `closure_write`, `field_write`, `io`,
  `database`/`db`, `network`/`net`, `throw`/`throws`/`panic`, `channel`/`chan`,
  `async`, `external_call`/`external`, `dynamic_call`/`dynamic`,
  `reflection`/`reflect`, `uncertain`/`unknown`.
- **summary** → `{summary{total_functions, pure_functions,
  pure_with_unknown_calls, impure_functions, purity_ratio, with_param_writes, with_global_writes, with_io_effects,
  with_throws, with_external_calls}, total_count}`. Conditional pure-counting
  (won't report all-pure on an unannotated corpus).

**Errors**: `symbol` without name/path; `file` without path;
`category` missing/unknown; unknown mode.

**Not applicable**: symbol not found; symbol resolved but no side-effect
record; analyzer unavailable.

---

## code_insight

Codebase intelligence in **LCF** text. Default mode `overview`. The
session-startup workhorse.

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `mode` | string | `overview` | `overview`, `detailed`, `statistics`, `unified`, `structure`, `git_analyze`, `git_hotspots`. |
| `attributes` | string | `shipping` | Which files to analyze, by file attribute: `shipping` (every attribute that activates analysis), `all`, one attribute name, or a list, e.g. `["test","benchmark"]`. |
| `analysis` | string | `modules` | For `detailed`: `modules`, `layers`, `features`, `terms`, `errors`, `resources`, `clones`, `deadcode`, `security`, `impact`, `annotate`. Rejects any other value, including `languages`. |
| `min_lines` | integer | 6 | `analysis=clones`: minimum normalized body lines for a function to count. |
| `threshold` | number | 0.9 | `analysis=clones`: structural similarity threshold, 0-1. |
| `target` | string | (empty) | `analysis=annotate`: which annotation dimension — `all`, `entry`, `domain`, `hotpath`, `deadcode`. |
| `flow` | boolean | false | `analysis=deadcode`: emit the `@lci:` annotation worklist (elements needing a used/dead decision) instead of the candidate lists. |
| `scope` | string | `staged` (`impact`: `wip`) | For `git_analyze` and `analysis=impact`: `staged`, `wip`, `commit`, `range`. |
| `base_ref` / `target_ref` | string | (empty) | For `scope=commit` (`base_ref` only) and `scope=range` (`base_ref` required, `target_ref` defaults to `HEAD`). Refused with `staged` and `wip`. |
| `time_window` | string | `30d` | For `git_hotspots`: `7d`/`30d`/`90d`/`1y` (also `week`, `month`, `quarter`, `year`, `365d`). Anything else is an error. |
| `file_pattern` | string | (empty) | For `git_hotspots`: glob filter. |
| `max_results` | integer | per list | Integer 1-10000; anything else is an error, not a clamp. At most this many rows in every result list of every mode. Omitted, each list keeps its own default length. A list the analysis itself bounds (smells, vocabulary, the findings and hotspots of the git modes) can only get shorter. |

`code_insight` takes no language filter: a `languages` argument is refused as an unknown parameter.

**Modes / sections**

- **overview** → `== SUMMARY ==` (files/symbols/dirs/depth + langs),
  `== REPOSITORY MAP ==` (module=… files=…, ≤15), `== ENTRY POINTS ==` (≤12;
  carries `confidence=annotated|framework|heuristic` — author pins from
  `insight { entry_points "..." }` in `.lci.kdl` or `@lci:entry` comments
  seat first, then framework-registry signatures
  (`share/lci/framework-entry-signatures.json`, matched via
  go.mod/composer.json/package.json identity); with neither, the heuristic
  ranked-exports list labels itself and asks for annotations;
  distinctively-named exports seat before boilerplate names like `Add`),
  `== HEALTH ==` (`score=<x>/10`, complexity, smells, problematic_symbols,
  purity + query hint), `== VOCABULARY ==` (naming outliers + aliases; real
  English per the embedded SCOWL dictionary is never an outlier),
  `== OBJECT IDs ==` hint, `== NEXT STEPS ==`. Graph sections when present:
  `== LOAD BEARING ==` / `== CLUSTERS ==`; `== CYCLES ==` shows only
  multi-symbol loops, with direct self-recursion on a separate `recursion=`
  line; `== LAYER VIOLATIONS ==` opens with a `layers=heuristic` disclaimer
  (layers are name/path inference, not declared architecture).
- **statistics** → `== STATISTICS ==` (complexity avg/median + distribution,
  coupling, cohesion, quality with `maintainability=<x>/100`, top-3
  high_complexity, top-3 low_cohesion).
- **unified** → SUMMARY + REPOSITORY MAP + ENTRY POINTS + HEALTH + `== MODULES ==`
  + `== DEPENDENCIES ==` + STATISTICS + VOCABULARY + NEXT STEPS.
- **structure** → `== STRUCTURE ==` (dirs/files/symbols/depth, types by ext,
  code/test/config/doc categories, top dirs).
- **detailed** (`analysis=`) → one of 11 sub-reports: `modules`, `layers`,
  `features`, `terms`, `errors`, `resources`, `clones` (corpus-wide
  duplicate code), `deadcode` (unused code; `flow=true` emits the `@lci:`
  annotation worklist instead), `security` (dangerous-sink candidates by
  entry reach), `impact` (blast radius of a git change set), `annotate`
  (the `@lci:` annotation path driver). An unrecognized `analysis` value,
  including `languages`, is an error.
- **git_analyze** → `== GIT CHANGES ==` (scope, files_changed, added/modified/
  deleted, risk; findings duplicates/naming/metrics; top recommendation; top-5
  metrics issues by file:line). Real `git::Analyzer` data.
- **git_hotspots** → `== GIT HOTSPOTS ==` (window, files_analyzed, commits,
  hotspots; top-8 churned files; top-5 collision zones). Real
  `git::FrequencyAnalyzer` data over a rolling time window (time-volatile).

> The git modes surface real data that the original Go formatter computed but
> discarded. If the project root is not a git repository, both return a
> **successful** `== GIT ==` block with `available=false`, `reason=...`, and a
> hint — an explicit not-applicable answer, never an error and never fake
> zeros (an error result would read as a code failure to agent callers).

**Notable**: all list output deterministically sorted; LCF token estimate in
the header; trailing newline stripped so payloads end on `---`.

**Errors**: invalid `mode`; invalid `detailed` analysis; git analysis failure.

---

## git_analysis

Git change analysis against the working set: duplicates, naming
inconsistencies, function complexity. Builds a `git::Provider` from the index
project root and runs `git::Analyzer`. Emits the canonical report shape
(shared with the HTTP `/git-analyze` endpoint).

| Param | Type | Default | Description |
|-------|------|---------|-------------|
| `scope` | string | `staged` | `staged`, `wip` (all uncommitted), `commit`, `range`. |
| `base_ref` | string | (empty) | Base ref for `commit`/`range` (e.g. `HEAD~1`, `main`). Required for `range`; refused with `staged` and `wip`. |
| `target_ref` | string | (empty) | Target ref for `range` (defaults to HEAD). |
| `focus` | array | `duplicates`, `naming`, `metrics` | These three, or `words`: the changed names against the project's dictionary, with the findings of [`dict`](#dict). |
| `similarity_threshold` | number | 0.8 | Duplicate-detection threshold (0–1). |
| `max_findings` | integer | 20 | Max findings per category. |

**Output** (JSON):

```json
{
  "summary": {
    "files_changed": 1,
    "symbols_added": 0,
    "symbols_modified": 14,
    "symbols_deleted": 0,
    "duplicates_found": 0,
    "naming_issues_found": 0,
    "metrics_issues_found": 6,
    "risk_score": 0.36,
    "top_recommendation": "Extract parts of this function into smaller helper functions"
  },
  "metrics_issues": [
    {
      "severity": "warning",
      "description": "Function 'foo' is too long (103 lines)",
      "symbol": { "name": "foo", "type": "function", "file_path": "src/x.cpp",
                  "line": 83, "end_line": 185, "complexity": 10,
                  "lines_of_code": 103, "nesting_depth": 6 },
      "issue_type": "long_function",
      "issue": "Function has 103 lines, exceeding threshold of 100",
      "suggestion": "Extract parts of this function into smaller helper functions",
      "new_metrics": { "complexity": 10, "lines_of_code": 103, "nesting_depth": 6 }
    }
  ],
  "naming_issues": [
    {
      "severity": "info",
      "description": "...",
      "new_symbol": { "name": "...", "type": "...", "file_path": "...", "line": 0 },
      "issue_type": "case_mismatch",
      "issue": "...",
      "suggestion": "...",
      "similar_names": null
    }
  ],
  "duplicates": [
    {
      "severity": "warning",
      "description": "...",
      "new_code": { "file_path": "...", "start_line": 0, "end_line": 0, "symbol_name": "..." },
      "existing_code": { "file_path": "...", "start_line": 0, "end_line": 0, "symbol_name": "..." },
      "similarity": 0.95,
      "type": "...",
      "suggestion": "..."
    }
  ],
  "metadata": {
    "base_ref": "HEAD",
    "target_ref": "WORKING",
    "scope": "wip",
    "analysis_time_ms": 74,
    "analyzed_at": "2026-06-06T12:00:00Z"
  }
}
```

`metrics_issues`, `naming_issues`, and `duplicates` are omitted when empty.
File paths are normalized relative to the project root.

**Not applicable**: a non-git project root returns a **successful** payload
`{"available": false, "reason": "not a git repository: <root>", "hint": ...}`
instead of an error (the HTTP `/git-analyze` endpoint answers the same shape
with status 200).

**Errors**: a value the request cannot honour (unknown `scope` or `focus`, `similarity_threshold` outside 0–1, `max_findings` below 1, a ref on a scope that takes none, `range` without `base_ref`), with the accepted set in the message; `git analyze failed`. `code_insight`, `/git-analyze` and `lci git-analyze` refuse the same values.
