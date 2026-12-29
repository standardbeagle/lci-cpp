# Lightning Code Index (lci)

lci aims to make semantic code search fast enough for interactive use and
to cut the context an AI assistant has to read compared with grep. Tree-sitter
parsing across 13 languages. An MCP server for AI assistants, plus CLI, HTTP,
and Unix-socket interfaces.

Versions come from `v*` git tags, and [Releases](https://github.com/standardbeagle/lci-cpp/releases) lists what has shipped; check `lci --version` for what you have installed.

## Quick start

> **Platform availability:** prebuilt releases ship for **Linux x86_64**
> (`.tar.gz`, `.deb`, `.rpm`), **Windows x86_64** (`.tar.gz`, and from the next
> release a `-setup.exe`), and **macOS arm64 / Apple Silicon** (`.tar.gz`). Intel
> (x86_64) macs are not yet served by a prebuilt binary — build from source on
> those. The installers fail fast with a clear message on any unsupported
> platform/arch.

### One-line install (recommended)

```sh
# Linux / macOS
curl -fsSL https://raw.githubusercontent.com/standardbeagle/lci-cpp/main/install.sh | sh
```

```powershell
# Windows (PowerShell)
irm https://raw.githubusercontent.com/standardbeagle/lci-cpp/main/install.ps1 | iex
```

Both detect your OS/arch, download the matching release binary, and install
it (`/usr/local/bin` or `~/.local/bin` on Unix; `%LOCALAPPDATA%\Programs\lci`
on Windows). Override with `LCI_PREFIX`; pin a version with `LCI_VERSION=<version>`.

### Updating

```sh
lci update            # self-update to the latest release
lci update --check    # report current vs latest without installing
lci update --version <version>   # install a specific release
```

`lci update` works regardless of how lci was installed.

### Windows setup program and uninstall

`lci-<version>-win64-setup.exe` on the releases page installs for your user
only, to `%LOCALAPPDATA%\Programs\lci` (where `install.ps1` installs too), so it
asks for no administrator rights. It adds that directory to your user `PATH`,
makes Start Menu entries and lists lci in Settings > Apps, where you also remove
it. `/S` installs or uninstalls without a window.

To remove an install made by `install.ps1`:

```powershell
irm https://raw.githubusercontent.com/standardbeagle/lci-cpp/main/uninstall.ps1 | iex
```

It stops the lci processes of that install and removes `lci.exe`, the directory
and its `PATH` entry (both only if nothing else is in the directory), and the
weekly update task and slop-mcp registration if they run that `lci.exe`. Your
settings and `.lci.kdl` files stay. If you installed with `LCI_PREFIX`, set it
again.

### From a release artifact

```sh
# Linux: tarball or Debian package
curl -fLO https://github.com/standardbeagle/lci-cpp/releases/download/v<version>/lci-<version>-Linux.tar.gz
tar -xzf lci-<version>-Linux.tar.gz
sudo install lci-<version>-Linux/bin/lci /usr/local/bin/

# or
sudo dpkg -i lci-<version>-Linux.deb

lci --version
lci search "myFunction"
```

### From source

On Windows (Visual Studio 2022, CMake 3.27+, vcpkg), use the `windows` preset.
It links the dependencies into `lci.exe`; vcpkg's default triplet makes DLLs
that have to travel with it.

```powershell
cmake --preset windows
cmake --build --preset windows
```

The binary is `build\windows\src\Release\lci.exe`. On Linux and macOS:

```sh
# Toolchain: GCC 13+ or Clang 17+, CMake 3.27+, vcpkg, Ninja
cmake --preset release \
  -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
cmake --build build/release --parallel $(nproc)
./build/release/src/lci --version

# Install + package
cd build/release
sudo cmake --install .
cpack -G TGZ    # produces lci-<version>-Linux.tar.gz
cpack -G DEB    # produces lci-<version>-Linux.deb
```

The CPack output contains only `bin/lci`. Tree-sitter grammars are statically
linked. A vcpkg build, which is how releases are made, links its other libraries
statically too. Release builds also set `LCI_STATIC_GCC_RUNTIME=ON`, which links
libstdc++ and libgcc into the binary. Linux release binaries need glibc 2.38 or
newer (Ubuntu 24.04 or equivalent). The `.deb` and
`.rpm` declare their dependencies from what the built binary links.

## What it does

| Surface | Use |
|---------|-----|
| `lci search PATTERN` | substring + symbol-aware ranked search across the corpus |
| `lci grep PATTERN` | literal text search over the corpus, grep-style output |
| `lci show NAME[,NAME...]` | whole functions and types, by name, `File.cs:Name` or `File.cs:120-180` |
| `lci dict WORD...` | what this project calls something, and the functions and types meant |
| `lci name-check NAME` | is there a word or a function for this here already? |
| `lci changed BASE..HEAD` | functions added, changed and removed, with their line counts; `--at REF` makes `show`, `browse` and `search` read a commit |
| `lci hook posttooluse` | hook for Claude Code: a printed large code file reaches the agent as its outline |
| `lci tree SYMBOL` | function call hierarchy with annotations |
| `lci def SYMBOL` / `lci refs SYMBOL` | definition + reference lookup |
| `lci git-analyze` | analyze working-set changes for duplicates, naming, complexity |
| `lci mcp` | MCP (Model Context Protocol) server over stdio for AI assistants |
| `lci server` | long-running HTTP server over a Unix socket; per-corpus daemon |
| `lci servers` | list every index server you are running, and the root each serves |
| `lci shutdown [--all]` | stop the server for this root, or every one of them |
| `lci status` | index health + runtime metrics |

Full CLI reference: `lci --help` or `lci <command> --help`.

### MCP tools

`lci mcp` exposes 17 tools to AI assistants: `search`, `find_files`,
`get_context`, `context`, `list_symbols`, `inspect_symbol`, `browse_file`,
`show`, `dict`, `callers`, `semantic_annotations`, `side_effects`, `code_insight`,
`git_analysis`, `index_stats`, `debug_info`, and `info`. `code_insight`
emits its report in LCF (LCI Compact Format), a token-dense, agent-oriented
layout; `show` returns source text, and the other tools return structured JSON.

`lci mcp --tools search,callers,info` serves only the named tools: `tools/list`
carries only their schemas, and a call to any other tool is refused with the
unknown-tool error; `info` lists and describes only the served tools. Names
are comma-separated, whitespace around each is trimmed, and an unknown name,
an empty value or an empty name fails at startup with the list of available
tools. Without `--tools`, every tool is served.

`code_insight` is the session-startup workhorse: repository map, health
dashboard, entry points, complexity/coupling/cohesion statistics, module
and feature breakdowns, naming vocabulary, and git change/hotspot
analysis.

Full per-tool reference — parameters, modes, output shapes, errors — is in
[`docs/TOOLS.md`](docs/TOOLS.md).

How many of the answers are right, checked against language servers on six
repositories, is in [`docs/ANSWERS.md`](docs/ANSWERS.md).

### Server lifecycle

Any command that needs an index auto-starts a background server for that root
and leaves it running, because re-indexing per command would dominate every
query. Left unbounded that leaks: a caller that indexes a temp directory and
deletes it strands a multi-GB server per root (175 were once found on one
host). Three policies bound it, all under a `server` block in `.lci.kdl`:

| Setting | Default | Effect |
|---|---|---|
| `idle_timeout_sec` | `1800` | exit after this long with no real request (`/ping` doesn't count); the next command respawns |
| `max_instances` | `8` | a starting server asks the least-recently-active server processes beyond this cap to stop |
| `max_rss_mb` | `4096` | self-cap; the server sheds cache and, if still over, exits rather than grow past this RSS (`0` disables). A process that serves several worktrees stops serving the one used longest ago |
| — | always on | exit within ~500 ms of the indexed root being deleted |

The worktrees of one repository share a process (not on Windows). The first
command in another worktree asks the running server to serve that one too. Its
index starts as a copy of the first one's that shares memory with it, and only
the files whose bytes differ are parsed; when more than a tenth of them do, or
the two configs index differently, it is built from scratch. Each worktree
keeps a socket, an idle timeout and a line in `lci servers` of its own, and it
never answers with another one's version of a file.

`lci servers` shows what is running and which root each one serves — the socket
name hashes the root, so the filesystem alone cannot tell you. `lci shutdown`
stops the server for the current root; `lci shutdown --all` stops every one of
them.

Both read the instance registry, which only standalone servers publish into.
The index server embedded in `lci mcp` stays out of it deliberately: it belongs
to the MCP session, and evicting it would break that session while leaving the
process alive. Stop those by ending the MCP client. Servers from before 0.8.0
predate the registry entirely — they answer neither command, and must be killed
by signal.

## Architecture

- **Indexer pipeline**: scanner → parser pool (tree-sitter) → per-file
  extraction and per-file trigram bloom → integrator → search engine.
- **Storage**: in-memory trigram index, symbol store, reference tracker,
  postings list. No disk persistence today — re-indexes on server start.
- **Hot path**: lock-free RCU-style atomic snapshot for reads; mutex only
  on the write/indexing path. See
  [`.claude/rules/karpathy-principles.md`](.claude/rules/karpathy-principles.md)
  for the performance discipline.
- **Parser concurrency**: per-language parser pools, one tree-sitter
  parser per worker. No global lock.

## Languages

13 languages via vendored tree-sitter grammars: Go, Python, JavaScript,
TypeScript (incl. TSX), Rust, C, C++, Java, C#, PHP, Kotlin, Zig, and
Ruby. Cross-file import resolution is supported for Go, JavaScript,
Python, Rust, C#, PHP, Zig, and C/C++.

## Testing

```sh
cmake --build build/release --parallel $(nproc)
ctest --preset release --parallel $(nproc)
```

The preset excludes the separately gated benchmark target. Run
`./build/release/tests/lci_benchmarks` explicitly for performance checks.
CI builds and runs the synthetic suite of three commits in the same job:
the new one, the previous one on main and the last release.
`scripts/bench_compare.py` runs them in alternating rounds and fails when a
benchmark takes more than 1.5 times as long as in either of the other two,
by the median of the rounds, and again in a second measurement of the
benchmarks beyond the limit. A slowdown beyond that stays red until it is
fixed or released. A benchmark that the last release doesn't have is
compared with the previous commit only, with a warning, until the next
release.

The times in `tests/benchmarks/baseline/linux-x64.json` come from another
day and are only reported. Its list of names is enforced: a new, renamed or
deleted benchmark changes that file in the same commit
(`scripts/bench_gate.py --update` on the benchmark runner).

The gate doesn't judge a busy machine: when the runner's 1-minute load
average before the first round exceeds `--max-load` (default 6.0), it prints
the numbers, reports SKIPPED with a workflow warning, and exits 0 without
enforcing anything. A green benchmark job is therefore not evidence of no
regression unless its log says `bench_compare: OK`.

The suite covers unit tests, integration tests (bundled per-binary for
in-process cache amortization), real-project tests (chi, fastapi, trpc,
pocketbase), regression snapshot tests, and google-benchmark performance
gates.

Real-project tests fetch corpora via `tests/parity/corpora/prep_real.sh`
and skip cleanly when corpora are absent.

## Layout

    src/                  binary + library
    include/lci/          public-ish headers
    tests/
      integration/        bundled per-process integration suite
      benchmarks/         google-benchmark perf gates
    cmake/                custom CMake modules
    .github/workflows/    CI + release

## Status

| Surface | State |
|---------|-------|
| C++ binary install | TGZ / DEB / RPM via CPack |
| MCP server | 17 tools, all engine-backed |
| Performance | synthetic benchmark suite gated in CI (fails when >1.5x slower than the previous commit or the last release); real-project benches run locally |

## License

MIT. See [`LICENSE`](LICENSE).
