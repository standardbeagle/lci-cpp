# Reference

Every command and every MCP tool with its options, as the program itself states them. Written by
`scripts/docs_check.py --lci <lci> --update`; don't edit it. What to use when is in
[I want to ...](I-WANT-TO.md), what the MCP tools answer in [TOOLS.md](TOOLS.md).

## Commands

### lci

```text
Lightning fast code indexing for AI assistants
Usage: [OPTIONS] [SUBCOMMAND]

Options:
  -h,--help                   Print this help message and exit
  -V,--version                Display program version information and exit
  -c,--config TEXT [.lci.kdl]
                              Config file path
  -d,--daemon                 Run as daemon
  --include TEXT ...          Include files matching glob patterns
  --exclude TEXT ...          Exclude files matching glob patterns
  -r,--root TEXT              Project root directory to index (overrides config)


Subcommands:
  search, s                   Search for pattern in codebase (literal substring match; whitespace is part of the pattern, not a word separator)
  grep, g                     Ultra-fast text search
  status, st                  Show index server status
  server, srv                 Start persistent index server
  servers                     List every running index server for this user
  shutdown, stop              Shutdown the persistent index server
  mcp                         Start MCP (Model Context Protocol) server with stdio transport
  update                      Update lci to the latest release (self-update)
  def, d                      Find symbol definition
  refs, r                     Find symbol references
  callers                     List functions that call a symbol (resolved call graph, grouped by caller; dynamic/unresolved sites listed separately)
  tree, t                     Display function call hierarchy tree
  list, ls                    List files that would be indexed
  config                      Configuration management commands
  debug, dbg                  Debug and diagnostic tools for symbol linking system
  git-analyze, ga             Analyze git changes for duplicates and naming
  symbols, sym                List and filter symbols in the index
  inspect, insp               Deep inspect a symbol by name or ID
  show                        Print the whole code of functions and types, by name
  dict                        Say what this project calls something: its term, the words its names use, and the elements meant
  name-check                  Check a name against the project's own words before you use it; exit code 1 means a finding
  changed                     List the functions that changed between two commits
  hook                        Answer a hook event of Claude Code, read from stdin
  browse, br                  Browse all symbols in a file (outline view)
  context                     Save and load context manifests via the index server

What to run for which question: https://github.com/standardbeagle/lci-cpp/blob/main/docs/I-WANT-TO.md
```

### lci search

```text
Search for pattern in codebase (literal substring match; whitespace is part of the pattern, not a word separator)
Usage: search [OPTIONS] pattern [paths...]

Positionals:
  pattern TEXT REQUIRED       Search pattern (literal substring — 'foo bar' matches the exact 6-char string)
  paths TEXT ...              Optional files or directory prefixes to scope results to (e.g. src/ or src/foo.cpp)

Options:
  -h,--help                   Print this help message and exit
  --at TEXT                   Read the code of this commit, branch or tag instead of the files on the disk
  --levels TEXT               What to say of each element that plain words mean, comma-separated: tags, name, signature, summary, body, parent, related, meta, or all (every one but body). Default: tags,name,signature
  -m,--max-lines INT          Max context lines (0=use blocks)
  -i,--case-insensitive       Case-insensitive search
  -j,--json                   Output as JSON
  --light                     Use light search without relational data
  -e,--exclude TEXT           Exclude files matching regex pattern
  --inc,--include TEXT        Include only files matching regex pattern
  --comments-only             Search only in comments
  --code-only                 Search only in code
  --strings-only              Search only in string literals
  --invert-match              Show lines that don't match
  --patterns TEXT ...         Additional patterns OR'd with the positional pattern (grep -e). Repeat for each extra pattern.
  --count                     Return match count per file
  -l,--files-with-matches     Return only filenames with matches
  -w,--word-regexp            Match whole words only
  -E,--regex                  Interpret pattern as RE2 regex. Patterns with a >=3-char literal substring use the trigram-seeded fast path (sub-millisecond candidate-set lookup, RE2 verification on rows). Pure-meta patterns like '\d+' or '^[a-z]+$' fall back to a full-corpus RE2 scan (slower but correct).
  --max-count INT             Max matches per file (0=unlimited)
  --ids                       Include object IDs in results
  --no-ids                    Exclude object IDs from results
  --compact-search,--cs       Show compact output
  --group                     Group results per file: path once, total count, per-term counts (for OR queries like 'A|B' or --patterns), and line numbers
  --rank-by TEXT              Rank results by: relevance | recency | file-type. Go-parity aliases accepted: proximity | similarity (both map to relevance — see src/cli/rank_options.h _rationale).
  --template-strings          When combined with --strings-only, also match template strings (sql``, gql``, etc.)
  --verbose                   Show debug information on stderr
  --compare-search            A/B-compare legacy vs consolidated search path (Go-parity flag; C++ port has only one path — emits a stderr notice)
  --cpu-profile TEXT          Write search-local CPU profile to file (requires gperftools)
  --mem-profile TEXT          Write search-local memory profile to file (requires gperftools)
  --context-filter TEXT       Filter results by enclosing context: function | class | top-level
```

### lci grep

```text
Ultra-fast text search
Usage: grep [OPTIONS] pattern [paths...]

Positionals:
  pattern TEXT REQUIRED       Search pattern
  paths TEXT ...              Optional files or directory prefixes to scope results to (e.g. sklearn/utils or foo.py)

Options:
  -h,--help                   Print this help message and exit
  -n,--max-results INT        Max number of matches shown, or of files with -c and -l (0=all)
  -C,--context INT            Lines of context around matches (grep -C N)
  -i,--case-insensitive       Case-insensitive search
  -j,--json                   Output as JSON
  -e,--exclude TEXT           Exclude files matching regex pattern
  --inc,--include TEXT        Include only files matching regex pattern
  --exclude-tests             Exclude test files
  --exclude-comments          Exclude matches in comments
  -E,--regex                  Interpret pattern as extended (RE2) regex. Honored: when set, the positional pattern and all --patterns entries are compiled with RE2 and matched line-by-line against the result rows returned by the literal-match engine.
  --verbose                   Show debug information on stderr
  -v,--invert-match           Show lines that don't match (grep -v)
  --patterns TEXT ...         Additional patterns OR'd with the positional pattern (grep -e). Repeat the flag for each extra pattern.
  -c,--count                  Print match count per file instead of match lines (grep -c)
  -l,--files-with-matches     Print only filenames containing matches (grep -l)
  -M,--max-count INT          Stop after N matches per file (grep -m, 0=unlimited)
```

### lci status

```text
Show index server status
Usage: status [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -j,--json                   Output as JSON
  -v,--verbose                Show detailed status information
```

### lci server

```text
Start persistent index server
Usage: server [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -d,--daemon                 Run as daemon (background, detaches from terminal)
  --foreground                Force foreground operation (overrides --daemon; for debugging)
  -j,--json                   With --daemon: wait until the server listens and print its endpoint as JSON
```

### lci servers

```text
List every running index server for this user
Usage: servers [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -j,--json                   Output as JSON
```

### lci shutdown

```text
Shutdown the persistent index server
Usage: shutdown [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -f,--force                  Force shutdown even if operations are in progress
  -a,--all                    Shut down every running server for this user, not just the one for the current root
```

### lci mcp

```text
Start MCP (Model Context Protocol) server with stdio transport
Usage: mcp [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  --tools TEXT                Comma-separated tools to serve (e.g. search,callers,info); the session lists and calls only these. Omit to serve every tool
```

### lci update

```text
Update lci to the latest release (self-update)
Usage: update [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  --check                     Report current vs latest version without installing
  -f,--force                  Reinstall even when already up to date
  --version TEXT              Install a specific release version (e.g. 0.6.0) instead of the latest
```

### lci def

```text
Find symbol definition
Usage: def [OPTIONS] symbol

Positionals:
  symbol TEXT REQUIRED        Symbol name

Options:
  -h,--help                   Print this help message and exit
  -m,--max INT:POSITIVE       Maximum definitions to list (default 100; the output says how many more there are)
```

### lci refs

```text
Find symbol references
Usage: refs [OPTIONS] symbol

Positionals:
  symbol TEXT REQUIRED        Symbol name

Options:
  -h,--help                   Print this help message and exit
  --all                       Include lexical-only matches (strings/comments/docstrings) in a separate section
  --count                     Print a single total of code references (unlike search/grep --count, which is per-file; with --all: code + lexical)
  --terse                     One line per reference: path:line
  -m,--max INT:POSITIVE       Maximum references to return (default 100; output marks when the cap is hit)
```

### lci callers

```text
List functions that call a symbol (resolved call graph, grouped by caller; dynamic/unresolved sites listed separately)
Usage: callers [OPTIONS] symbol

Positionals:
  symbol TEXT REQUIRED        Symbol name

Options:
  -h,--help                   Print this help message and exit
  --json                      Output as JSON
  -m,--max INT:POSITIVE       Maximum callers to show (default 50; output marks when the cap is hit)
```

### lci tree

```text
Display function call hierarchy tree
Usage: tree [OPTIONS] function

Positionals:
  function TEXT REQUIRED      Function name

Options:
  -h,--help                   Print this help message and exit
  -d,--max-depth INT          Maximum recursion depth for call tree
  -j,--json                   Output as JSON
  --show-lines                Show line numbers for each call
  --compact                   Use compact output format
  -e,--exclude TEXT           Exclude files matching regex pattern
  --agent                     Output dense dependency data optimized for agents
  --metrics                   Show complexity metrics for each function
```

### lci list

```text
List files that would be indexed
Usage: list [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -v,--verbose                Show file details (size, priority)
  --left-out                  List what a rule keeps out of the index, and which rule
```

### lci config

```text
Configuration management commands
Usage: config [OPTIONS] [SUBCOMMAND]

Options:
  -h,--help                   Print this help message and exit

Subcommands:
  init, i                     Initialize configuration file (.lci.kdl)
  show, s                     Show current configuration values
  validate, v                 Validate configuration file
```

### lci config init

```text
Initialize configuration file (.lci.kdl)
Usage: config init [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -f,--format TEXT            Output format: kdl
  -o,--output TEXT            Output file path
  --force                     Overwrite existing configuration file
  --minimal                   Generate minimal config
```

### lci config show

```text
Show current configuration values
Usage: config show [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -f,--format TEXT            Output format: table, json
```

### lci config validate

```text
Validate configuration file
Usage: config validate [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
```

### lci debug

```text
Debug and diagnostic tools for symbol linking system
Usage: debug [OPTIONS] [SUBCOMMAND]

Options:
  -h,--help                   Print this help message and exit

Subcommands:
  info, i                     Show comprehensive debug information
  validate, v                 Check that the running server's index is consistent
  export, e                   Export debug information to JSON
  memprofile, mem             Index one file at a time, flag files whose RSS delta balloons past size-relative and absolute thresholds
```

### lci debug info

```text
Show comprehensive debug information
Usage: debug info [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -v,--verbose                Enable verbose debug output
  --incremental,--inc         Show incremental-index introspection (falls back to full scan with notice when no snapshot is available)
```

### lci debug validate

```text
Check that the running server's index is consistent
Usage: debug validate [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  --incremental,--inc         Not supported: the whole index is checked
```

### lci debug export

```text
Export debug information to JSON
Usage: debug export [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -o,--output TEXT            Output file for exported debug information
  -v,--verbose                Show export preview
  --incremental,--inc         Export the incremental-index delta instead of the full snapshot
```

### lci debug memprofile

```text
Index one file at a time, flag files whose RSS delta balloons past size-relative and absolute thresholds
Usage: debug memprofile [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  --ratio FLOAT               Flag when rss delta exceeds this multiple of file size
  --floor-mb INT              Flag only when rss delta also exceeds this absolute floor (MB)
  --top INT                   How many top offenders to print in the summary
```

### lci git-analyze

```text
Analyze git changes for duplicates and naming
Usage: git-analyze [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -s,--scope TEXT             What to analyze: staged, wip, commit, range
  -b,--base TEXT              Base reference for comparison
  -t,--target TEXT            Target reference for range scope
  -f,--focus TEXT ...         Focus analysis: duplicates, naming, metrics, words (names against the project's dictionary)
  --threshold FLOAT           Similarity threshold (0.0-1.0)
  -m,--max-findings INT       Maximum findings per category
  -j,--json                   Output as JSON
```

### lci symbols

```text
List and filter symbols in the index
Usage: symbols [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  -k,--kind TEXT              Symbol kinds, comma-separated: func, method, type (every kind of type), class, struct, interface, enum, variable, constant, field, property, constructor, namespace, ... or all
  --exported                  Show only exported symbols
  -f,--file TEXT              Glob pattern for file path filter
  -n,--name TEXT              Substring filter on symbol name
  --receiver TEXT             Filter methods by receiver type
  --min-complexity INT        Minimum cyclomatic complexity
  --max-complexity INT        Maximum cyclomatic complexity
  -s,--sort TEXT              Sort by: name, complexity, refs, line, params
  -m,--max INT                Maximum results
  --levels TEXT               What to say of each symbol, comma-separated: tags, name, signature, summary, body, parent, related, meta, or all (every one but body). Default: tags,name,signature
  -j,--json                   Output as JSON
```

### lci inspect

```text
Deep inspect a symbol by name or ID
Usage: inspect [OPTIONS] name

Positionals:
  name TEXT REQUIRED          Symbol name

Options:
  -h,--help                   Print this help message and exit
  --type TEXT                 Symbol type to disambiguate
  -f,--file TEXT              File path pattern to disambiguate
  --levels,--include TEXT     What to say of each symbol, comma-separated: tags, name, signature, summary, body, parent, related, meta, or all (every one but body). Default: tags,name,signature
  -j,--json                   Output as JSON
```

### lci show

```text
Print the whole code of functions and types, by name
Usage: show [OPTIONS] target...

Positionals:
  target TEXT ... REQUIRED    Name, Type.Name, File.cs:Name or File.cs:120-180; several with commas or spaces

Options:
  -h,--help                   Print this help message and exit
  --max-lines INT:POSITIVE [200]
                              Most lines for one target; a longer one answers with its head and an outline of the rest
  --at TEXT                   Read the code of this commit, branch or tag instead of the files on the disk
  --levels TEXT               Print these of each target instead of its code: tags, name, signature, summary, body, parent, related, meta, or all (every one but body)
  -j,--json                   Output as JSON
```

### lci dict

```text
Say what this project calls something: its term, the words its names use, and the elements meant
Usage: dict [OPTIONS] word...

Positionals:
  word TEXT ... REQUIRED      One word or several

Options:
  -h,--help                   Print this help message and exit
  -n,--max INT:INT in [0 - 100] [10]
                              Most elements to name
  --at TEXT                   Read the code of this commit, branch or tag instead of the files on the disk
  --levels TEXT               What to say of each symbol, comma-separated: tags, name, signature, summary, body, parent, related, meta, or all (every one but body). Default: tags,name,signature
  -j,--json                   Output as JSON
```

### lci name-check

```text
Check a name against the project's own words before you use it; exit code 1 means a finding
Usage: name-check [OPTIONS] name

Positionals:
  name TEXT REQUIRED          The name

Options:
  -h,--help                   Print this help message and exit
  --kind TEXT                 What it is for: function, method, class, ...
  --file TEXT                 The file it is for
  -n,--max INT:INT in [0 - 100] [5]
                              Most elements to name
  --levels TEXT               What to say of each symbol, comma-separated: tags, name, signature, summary, body, parent, related, meta, or all (every one but body). Default: tags,name,signature
  -j,--json                   Output as JSON
```

### lci changed

```text
List the functions that changed between two commits
Usage: changed [OPTIONS] range

Positionals:
  range TEXT REQUIRED         BASE..HEAD, BASE...HEAD (since HEAD left BASE), or BASE alone for what changed since then

Options:
  -h,--help                   Print this help message and exit
  -j,--json                   Output as JSON
```

### lci hook

```text
Answer a hook event of Claude Code, read from stdin
Usage: hook [OPTIONS] SUBCOMMAND

Options:
  -h,--help                   Print this help message and exit

Subcommands:
  posttooluse                 Replace the print of a large code file by its outline; prints nothing when in doubt
```

### lci hook posttooluse

```text
Replace the print of a large code file by its outline; prints nothing when in doubt
Usage: hook posttooluse [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
```

### lci browse

```text
Browse all symbols in a file (outline view)
Usage: browse [OPTIONS] file

Positionals:
  file TEXT REQUIRED          File path

Options:
  -h,--help                   Print this help message and exit
  --at TEXT                   Read the code of this commit, branch or tag instead of the files on the disk
  -k,--kind TEXT              Filter by symbol kinds
  --exported                  Show only exported symbols
  -s,--sort TEXT              Sort by: line, name, type, complexity, refs
  -m,--max INT:POSITIVE [100]
                              Maximum symbols listed; the answer says how many are left out
  --locals                    Include variables and parameters inside functions
  --imports                   Show import list
  --stats                     Show file-level statistics
  --levels TEXT               What to say of each symbol, comma-separated: tags, name, signature, summary, body, parent, related, meta, or all (every one but body). Default: tags,name,signature
  -j,--json                   Output as JSON
```

### lci context

```text
Save and load context manifests via the index server
Usage: context [OPTIONS] [SUBCOMMAND]

Options:
  -h,--help                   Print this help message and exit

Subcommands:
  save                        Save a context manifest
  load                        Hydrate a context manifest
```

### lci context save

```text
Save a context manifest
Usage: context save [OPTIONS]

Options:
  -h,--help                   Print this help message and exit
  --task TEXT REQUIRED        Task description/directive for the manifest
  --ref-json TEXT ...         Compact reference object as JSON (repeatable; authoritative for qualified symbols and colon-containing paths)
  --ref TEXT ...              path:symbol:role shorthand (three non-empty fields only; use --ref-json for namespace::name or colon-containing paths)
  -o,--output TEXT REQUIRED   Manifest output path (must resolve inside the project root)
```

### lci context load

```text
Hydrate a context manifest
Usage: context load [OPTIONS] path

Positionals:
  path TEXT REQUIRED          Manifest path (resolved inside the project root)

Options:
  -h,--help                   Print this help message and exit
  --max-tokens INT:POSITIVE   Approximate token budget for hydrated context (default 8000)
```

## MCP tools

### browse_file

📂 Browse all symbols in a file - the outline view. Shows the complete symbol table for a specific file with filtering, sorting, and optional stats. The outline is source-derived; do not open the file merely to verify symbol names, signatures, or line numbers already shown. See 'info browse_file'.

| Parameter | Type | Meaning |
|---|---|---|
| `exported` | boolean | Visibility filter |
| `file` | string | File path (exact, suffix, or glob match) |
| `file_id` | integer | File ID (alternative to path) |
| `include` | string | Older name of levels |
| `kind` | string | Filter by symbol kinds (same as list_symbols) |
| `levels` | string | Same as list_symbols. Default: tags,name,signature |
| `locals` | boolean | Include variables and parameters inside functions (default: false; locals_left_out counts them) |
| `max` | integer | Max symbols (default: 100); has_more and more_hint say when some are left out |
| `path` | string | Alias for 'file' |
| `show_stats` | boolean | Include file-level statistics (symbol counts, avg complexity) |
| `sort` | string | Sort by: line (default), name, type, complexity, refs |

### callers

📞 Who calls this symbol? Resolved call-graph query (not a text scan): confirmed callers grouped by enclosing function with call-site lines and counts. Dynamic-dispatch and unresolved call sites are listed separately, never mixed into confirmed callers.

| Parameter | Type | Meaning |
|---|---|---|
| `max` | integer | Max caller groups (default: 50, max: 1000); response sets truncated=true when the cap is hit |
| `name` (required) | string | REQUIRED: Symbol name (exact match) |

### code_insight

🎯 Comprehensive codebase intelligence system for AI agents. Provides a high-level overview, detailed analysis, code statistics, and git analysis, more compact than reading source directly. Modes: overview, detailed, statistics, unified, structure, git_analyze, git_hotspots. See 'info code_insight'.

| Parameter | Type | Meaning |
|---|---|---|
| `analysis` | string | Detailed analysis: modules, layers, features, terms, errors, resources, clones (corpus-wide duplicate code), deadcode (unused code; add flow=true for the @lci: annotation worklist), security (dangerous-sink candidates by entry reach), impact (blast radius of a git change set), annotate (the @lci: annotation path driver: what to mark and with which marker) |
| `attributes` | string | Which files to analyze, by file attribute: "shipping" (default — every attribute that activates analysis), "all", one attribute name, or a list (e.g. ["test","benchmark"]) |
| `base_ref` | string | git_analyze: base ref for commit/range (e.g. HEAD~1, main) |
| `file_pattern` | string | git_hotspots: glob filter |
| `flow` | boolean | analysis=deadcode: emit the @lci: annotation worklist (elements needing a used/dead decision) instead of the candidate lists |
| `max_results` | integer | At most this many rows in every result list (1-10000). Omitted, each list keeps its own default length (e.g. 12 entry points, 30 for deadcode, security and impact) |
| `min_lines` | integer | analysis=clones: minimum normalized body lines for a function to count (default 6) |
| `mode` | string | Analysis mode |
| `scope` | string | git_analyze: staged (default), wip, commit, range |
| `target` | string | analysis=annotate: which annotation dimension (all, entry, domain, hotpath, deadcode) |
| `target_ref` | string | git_analyze: target ref for range (defaults to HEAD) |
| `threshold` | number | analysis=clones: structural similarity threshold 0-1 (default 0.9) |
| `time_window` | string | git_hotspots: 7d, 30d (default), 90d, or 1y |

### context

🎯 Capture and hydrate code context manifests for efficient agent handoff. Save compact symbol references (2-5KB manifest), load to get instant full context with source code + call graphs. Eliminates redundant exploration across agent sessions. Operations: 'save' to create manifest, 'load' to hydrate. See 'info context'.

| Parameter | Type | Meaning |
|---|---|---|
| `append` | boolean | Append to existing manifest (default: false) |
| `exclude` | array | Exclude these roles |
| `filter` | array | Only include these roles (e.g., ['modify', 'contract']) |
| `format` | string | Output format: 'full' (default), 'signatures', 'outline' |
| `from_file` | string | Load manifest from file path (for 'load' operation) |
| `from_string` | string | Load manifest from inline JSON string |
| `max_tokens` | integer | Approximate token limit for hydrated context (0 = no limit) |
| `operation` (required) | string | Operation: 'save' to create manifest, 'load' to hydrate context |
| `refs` | array | Code references to save (for 'save' operation) |
| `task` | string | Task description/directive (free-form text) |
| `to_file` | string | Write manifest to file path (relative to project root) |
| `to_string` | boolean | Return manifest as JSON string instead of writing to file |

### debug_info

🔬 Deep debug information for troubleshooting index issues. Shows symbol distribution, type breakdown, reference statistics, and file-level details. Use when index_stats shows problems or when relationships return empty. Modes: overview, symbols, references, types, files. See 'info debug_info'.

| Parameter | Type | Meaning |
|---|---|---|
| `file_id` | integer | File ID to debug (for 'files' mode) |
| `file_path` | string | File path to debug (for 'files' mode) |
| `max_results` | integer | Maximum results for lists (default: 20) |
| `mode` | string | Debug mode: 'overview' (default), 'symbols', 'references', 'types', 'files' |
| `verbose` | boolean | Include detailed symbol info (for 'files' mode) |

### dict

What this project calls something, before you name or look for it. Give a word or a few: answers with the term of the project's glossary, how many names have the word, the words its names use where its comments say yours, and the functions and types meant, best first. Give a name you think of using instead: answers with what is wrong with it here and the elements that may do this already.

| Parameter | Type | Meaning |
|---|---|---|
| `file` | string | The file it is for |
| `kind` | string | What the name is for: function, class, ... |
| `levels` | string | What to say of each element: tags, name, signature, summary, body, parent, related, meta, all (default: tags,name,signature) |
| `max` | integer | Most elements (default: 10, max: 100) |
| `name` | string | A name to check before you use it |
| `path` | string | Only elements under this folder |
| `word` | string | One word or several; this or name |

### find_files

📁 Like 'find' or 'fd' - searches file paths, not content, on an in-memory index. Supports fuzzy matching, glob patterns, and filters. Use search/browse_file/get_context for source evidence before reading matched files. See 'info find_files'.

| Parameter | Type | Meaning |
|---|---|---|
| `directory` | string | Directory to search within (relative to project root) |
| `filter` | string | Filter by file type or glob pattern (e.g., 'go', '*.ts', 'src/**/*.js') |
| `flags` | string | Search flags: 'ci' (case-insensitive), 'exact' (exact match only) |
| `include_hidden` | boolean | Include hidden files/directories (default: false) |
| `max` | integer | Maximum results (default: 50, max: 200) |
| `path` | string | Alias for 'directory' (matches search's path param) |
| `pattern` (required) | string | File/path pattern to search for (supports fuzzy matching) |

### get_context

📋 Get detailed context for specific code objects. Use the 'id' parameter with object IDs from search results. The returned signature, file path, line numbers, callers/callees, references, source_excerpt, and snippets are intended to replace opening the source file; read files only when this context is missing the exact lines you must quote. See 'info get_context' for examples.

| Parameter | Type | Meaning |
|---|---|---|
| `confidence_threshold` | number | Confidence threshold |
| `exclude_sections` | array | Exclude sections |
| `id` | string | Concise object ID(s) from search results (e.g., "VE" or "VE,tG" for multiple) |
| `include_ai_text` | boolean | Include AI text |
| `include_call_hierarchy` | boolean | Include call hierarchy |
| `include_sections` | array | Include sections |
| `max_depth` | integer | Max depth |
| `mode` | string | Lookup mode |
| `name` | string | Symbol name for direct lookup (alternative to id) |

### git_analysis

🔍 Analyze git changes for code quality issues. Compares new/modified code against the existing codebase to find duplicates, naming inconsistencies, and function complexity issues. Scopes: 'staged' (default), 'wip', 'commit', 'range'. Focus areas: duplicates, naming, metrics. Use before committing to catch issues early. See 'info git_analysis'.

| Parameter | Type | Meaning |
|---|---|---|
| `base_ref` | string | Base git reference for commit/range scope (e.g., 'HEAD~1', 'main') |
| `focus` | array | Analysis areas to focus on: 'duplicates', 'naming', 'metrics' (the default is these three), 'words' (changed names against the project's dictionary) |
| `max_findings` | integer | Maximum findings to return per category (default: 20) |
| `scope` | string | Analysis scope: 'staged' (default), 'wip' (all uncommitted), 'commit' (specific commit), 'range' (commit range) |
| `similarity_threshold` | number | Similarity threshold for duplicate detection (0.0-1.0, default: 0.8) |
| `target_ref` | string | Target git reference for range scope (defaults to HEAD) |

### index_stats

📊 Comprehensive index status and health monitoring. Shows indexing progress, component health, memory usage, and file watcher status. Use this to diagnose 'index not ready' issues or understand why searches return empty. Modes: summary, detailed, progress, health. See 'info index_stats'.

| Parameter | Type | Meaning |
|---|---|---|
| `include_components` | boolean | Include per-component health (default: false for summary) |
| `include_memory` | boolean | Include memory usage statistics (default: false for summary) |
| `mode` | string | Query mode: 'summary' (default), 'detailed', 'progress', 'health' |

### info

🔍 Start here: 'info' says which tool answers which question, 'info <tool>' its parameters, 'info version' the server version.

| Parameter | Type | Meaning |
|---|---|---|
| `tool` | string | Tool name to get information about (e.g., 'search', 'get_context', 'version') |

### inspect_symbol

🔎 Deep inspect a single symbol. Given a name or object IDs, says as much of it as `levels` asks for, from its tags to its whole code; costs says how many characters the other levels would add. Treat this output as the source-backed answer. See 'info inspect_symbol'.

| Parameter | Type | Meaning |
|---|---|---|
| `file` | string | File path pattern to disambiguate |
| `id` | string | Object IDs from search/list_symbols results, comma-separated |
| `include` | string | Older name of levels |
| `levels` | string | What to say of it, comma-separated: tags, name, signature (with its types and where they are defined), summary, body (the code), parent, related (callers, callees, types, tests), meta (size, complexity, last change), or all (every one but body). Default: tags,name,signature |
| `name` | string | Symbol name (exact match; may return multiple if ambiguous) |
| `type` | string | Symbol type to disambiguate (e.g., 'function', 'struct') |

### list_symbols

📋 Enumerate and filter symbols in the index. Like 'ls' for code: list all functions, types, methods with filtering by kind, file, complexity, params, exported status, and more. Use to discover what's in the codebase without searching. Returned signatures, files, line numbers, ids, and refs are source evidence; do not read files just to confirm them. See 'info list_symbols'.

| Parameter | Type | Meaning |
|---|---|---|
| `exported` | boolean | true=exported only, false=unexported only, omit=all |
| `file` | string | Glob pattern for file path filter (e.g., 'internal/mcp/*.go') |
| `flags` | string | Comma-separated flags: async, variadic, generator, method |
| `include` | string | Older name of levels |
| `kind` (required) | string | REQUIRED: Symbol kinds (comma-separated): func, type, struct, interface, method, class, enum, variable, constant, all. Aliases: fn, var, const, cls, iface |
| `levels` | string | What to say of each symbol, comma-separated: tags, name, signature, summary, body, parent, related, meta, or all (every one but body). Default: tags,name,signature. costs in the answer says how many characters the others would add |
| `max` | integer | Max results (default: 50, max: 500) |
| `max_complexity` | integer | Maximum cyclomatic complexity |
| `max_params` | integer | Maximum parameter count |
| `min_complexity` | integer | Minimum cyclomatic complexity |
| `min_params` | integer | Minimum parameter count |
| `name` | string | Substring filter on symbol name (case-insensitive) |
| `offset` | integer | Pagination offset |
| `receiver` | string | Filter methods by receiver type (e.g., 'Server') |
| `sort` | string | Sort by: name (default), complexity, refs, line, params |

### search

Sub-millisecond in-memory semantic code search. Use instead of grep, rg, find. Results are grouped per file (root-relative paths) with per-hit line numbers; symbol hits carry sym/type/id (id feeds get_context) and callers (incoming-reference count). The returned lines are source evidence: answer from them without reading the file unless you need lines outside the result. total_matches is the TRUE match count; truncated:true + dirs histogram appear when the cap bit — narrow with path=. A question in plain words ('worktree folder') also answers with elements, the functions and types meant, best first. Note: JSON parameters, not CLI flags. See 'info search' for details.

| Parameter | Type | Meaning |
|---|---|---|
| `filter` | string | Include ONLY matching files: comma-separated languages, extensions or globs, e.g. 'go', 'md,*.yml', 'src/**/*.py' |
| `flags` | string | Comma-separated: cs (case-sensitive), rx (regex), wb (word-boundary), nt (skip tests), nc (skip comments), iv (invert) |
| `include` | string | Result add-ons, comma-separated. ONLY: object_ids, breadcrumbs, refs, safety, deps. NOT a file filter (use 'filter'). |
| `languages` | array | Filter by programming languages (e.g., ["go"], ["typescript", "javascript"], ["csharp"]). Case-insensitive with aliases (e.g., 'ts' for TypeScript, 'cs' for C#). |
| `levels` | string | What to say of each of `elements`: tags, name, signature, summary, body, parent, related, meta, all (default: tags,name,signature) |
| `max` | integer | Maximum results (default: 15, max: 100) |
| `max_per_file` | integer | Max per file |
| `output` | string | Output format: 'line' (default), 'ctx:N' (N context lines), 'full', 'files', 'count', 'graph' (Graphify-style nodes) |
| `path` | string | Root-relative scope: directory prefix ('src/http') or glob ('**/*.kt') applied to file paths |
| `pattern` | string | Search pattern. For several, use `patterns` |
| `patterns` | string | Several patterns in one call, comma-separated, e.g. 'parseConfig,loadConfig,ConfigError'. Use instead of one call per pattern. Replaces `pattern`; each hit says which one it matched and they share `max` evenly. A pattern that contains a comma goes in `pattern` |
| `semantic` | boolean | Enable semantic |
| `symbol_types` | string | Symbol types to filter results (comma-separated). Valid types: function, class, method, variable, constant, interface, type, struct, module, namespace, property, event, delegate, enum, record, operator, indexer, object, companion, extension, annotation, field, enum_member. Aliases: func->function, var->variable, const->constant, cls->class, meth->method, iface->interface, def->function (Python), fn->function (Rust), trait->interface (Rust). Prefix and fuzzy matching supported with warnings. |

### semantic_annotations

🏷️  Query symbols by semantic labels or categories. Supports direct @lci: annotations, external annotation manifests, and propagated labels through call graphs. See 'info semantic_annotations'.

| Parameter | Type | Meaning |
|---|---|---|
| `category` | string | Semantic category |
| `include_direct` | boolean | Include direct annotations |
| `include_propagated` | boolean | Include propagated labels |
| `label` | string | Semantic label to search for |
| `max_results` | integer | Maximum results (keep small to avoid token overload) |
| `min_strength` | number | Minimum label strength |

### show

Read functions by name instead of reading files: the whole code of each target as plain text under its file and lines, doc comment included. Use it in place of sed, cat or a file read when you know a name or a line. A target over max_lines answers with its head, an outline of the rest and the target that shows it.

| Parameter | Type | Meaning |
|---|---|---|
| `levels` | string | Say these of each target as JSON instead of its code: tags, name, signature, summary, body, parent, related, meta, all |
| `max_lines` | integer | Most lines for one target (default: 200) |
| `targets` (required) | string | REQUIRED: one or more, comma-separated: Name, Type.Name, path/File.cs:Name, or path/File.cs:120-180 (the functions those lines touch) |

### side_effects

🔬 Query function purity and side effects. Detects writes to parameters, globals, closures, I/O operations, and exception handling. Supports transitive analysis through call graphs. See 'info side_effects'.

| Parameter | Type | Meaning |
|---|---|---|
| `category` | string | Side effect category: param_write, global_write, io, network, throw, channel, external_call |
| `file_id` | integer | File ID for file mode |
| `file_path` | string | File path for file mode |
| `include_confidence` | boolean | Include confidence levels |
| `include_reasons` | boolean | Include reasons for impurity |
| `include_transitive` | boolean | Include transitive side effects from callees |
| `max_results` | integer | Maximum results (keep small to avoid token overload) |
| `mode` | string | Query mode: symbol, file, pure, impure, category, summary |
| `symbol_id` | string | Symbol ID for symbol mode |
| `symbol_name` | string | Symbol name for symbol mode |
