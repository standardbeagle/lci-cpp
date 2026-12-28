# How many of lci's answers are right

An agent that reads lci's answer in place of the file acts on it, so a wrong or silently
shortened answer is worse than none. This page says how often lci is right, and where it
is not. The scripts are in [tests/answers](../tests/answers/README.md).

## How it was checked

Each command was asked about a random sample of 14 files and up to 30 symbols a language, in six
public repositories at fixed commits: serilog (C#), ky (TypeScript), bits-ui (Svelte),
pocketbase (Go), flask (Python) and ninja (C++). The right answer comes from outside lci:
from the language server (csharp-ls, typescript-language-server, svelte-language-server,
gopls, pyright, clangd), or from the files and `git`.

| Command | What had to be right |
|---|---|
| `list` | every tracked file of the language is listed, or said to be left out |
| `browse`, `symbols` | the symbols of a file with their lines |
| `def`, `refs`, `callers`, `tree` | the places, and the calls one level down for `tree` |
| `inspect` | the place and the number of uses |
| `search`, `grep` | the lines that hold the name; `search` may show the first ones and say so |
| `get_context` | the place and the callers |
| `context` | the text of the symbol, after saving and loading a manifest |
| `find_files` | the paths that match a name or pattern |
| `side_effects` | a file at a time: no function missing, and none called pure whose own text throws, prints or opens a file |
| `git_analysis` | only the number of files that a commit changed |
| `code_insight` | only the number of files, by type too, and the changes of each hotspot |

`29 + 1 / 30` reads: of 30 answers 29 were complete, 1 was short and said so in its own
text, none was wrong. An answer is wrong when something in it is false, or something is left
out without a word.

## Commands and tools

| | C# | TypeScript | Svelte | Go | Python | C++ | Wrong before | Wrong now |
|---|---|---|---|---|---|---|---|---|
| `list` | 0 + 1 / 1 | 1 / 1 | 0 + 1 / 1 | 1 / 1 | 1 / 1 | 1 / 1 | 2 | 0 |
| `browse` | 13 / 14 | 8 / 14 | 10 / 14 | 14 / 14 | 9 / 14 | 7 + 6 / 14 | 35 | 17 |
| `symbols` | 13 / 14 | 8 / 14 | 10 / 14 | 14 / 14 | 9 / 14 | 7 + 6 / 14 | 35 | 17 |
| `def` | 29 + 1 / 30 | 27 / 30 | 21 + 1 / 22 | 28 / 28 | 28 / 28 | 30 / 30 | 33 | 3 |
| `refs` | 26 + 4 / 30 | 30 / 30 | 22 / 22 | 28 / 28 | 28 / 28 | 30 / 30 | 52 | 0 |
| `inspect` | 8 + 20 / 30 | 9 + 17 / 30 | 6 + 15 / 22 | 22 + 6 / 28 | 19 + 6 / 28 | 8 + 17 / 30 | 128 | 15 |
| `callers` | 19 + 3 / 22 | 17 + 1 / 22 | 18 + 4 / 22 | 17 + 5 / 22 | 14 + 8 / 22 | 5 + 17 / 22 | 21 | 4 |
| `grep` | 30 / 30 | 30 / 30 | 22 / 22 | 28 / 28 | 28 / 28 | 30 / 30 | 0 | 0 |
| `search` | 30 / 30 | 30 / 30 | 22 / 22 | 28 / 28 | 28 / 28 | 30 / 30 | 0 | 0 |
| `get_context` | 30 / 30 | 27 / 30 | 22 / 22 | 23 + 5 / 28 | 22 + 6 / 28 | 22 + 8 / 30 | 39 | 3 |
| `context` | 20 + 10 / 30 | 25 + 3 / 30 | 22 / 22 | 27 + 1 / 28 | 27 + 1 / 28 | 19 + 10 / 30 | 2 | 3 |
| `tree` | 1 + 3 / 6 | 11 + 2 / 14 | 10 / 13 | 9 + 10 / 19 | 12 + 8 / 20 | 3 + 3 / 10 | 44 | 10 |
| `find_files` | 14 + 2 / 16 | 16 / 16 | 14 + 2 / 16 | 14 + 2 / 16 | 13 + 3 / 16 | 16 / 16 | 6 | 0 |
| `side_effects` | 12 / 12 | 3 / 3 | - | 13 / 14 | 13 / 13 | 11 / 11 | 10 | 1 |
| `git_analysis` | 12 / 12 | 12 / 12 | 12 / 12 | 12 / 12 | 12 / 12 | 12 / 12 | 0 | 0 |
| `code_insight` | 9 / 10 | 10 / 10 | 10 / 10 | 10 / 10 | 10 / 10 | 10 / 10 | 3 | 1 |

The MCP tools `list_symbols`, `browse_file`, `inspect_symbol`, `search` and `callers` read
the same index as the commands and share part of their code; they were not asked again here.

At the start of this work (commit 73803e7a) 410 of 1849 answers were wrong; now 74 of 1845
are. `tree` is only asked about names with one function, which is why the totals differ.
More than half of the 74 are members of object literals and Python's `self.x`.

## Every file

The functions and types of every file, not only of the sample, against `lci browse`:

| | Functions listed | Types listed | Missing without a word |
|---|---|---|---|
| C# | 4347 of 4359 | 922 of 928 | 1 |
| TypeScript | 62 of 67 | 16 of 16 | 5 |
| Svelte | 136 of 140 | - | 4 |
| Go | 3118 of 3123 | 388 of 388 | 0 |
| Python | 813 of 813 | 70 of 70 | 0 |
| C++ | 1241 of 1246 | 316 of 316 | 0 |

"Without a word" counts the missing ones in files where `browse` gives no `unread_parts`,
`symbols_unknown` or `declarations_without_body`.

## What is still wrong

| What | Commands | Filed as |
|---|---|---|
| Functions and values held as members of an object literal (`{onDownloadProgress: () => ...}`), and Python's `self.x`, have no symbol, and nothing says so | `browse`, `symbols`, `def`, `inspect`, `get_context` | 01max3zw9pwkdz1q8rpk505fbv |
| The use counts of `inspect` go by name: overloads and members of the same name are counted together (`Write` 24 for 6). A parameter that is called goes to a project function of its name | `inspect`, `callers`, `tree` | 01max3zwnzkm3qjc2nfr8nycm9 |
| C and C++ prototypes and TypeScript overload signatures have no symbol. `browse` says how many it leaves out; `context` can give the text of another overload | `browse`, `context` | 01max3zvwqcps2a4dr6r41cc30 |
| A declaration that `#if` cuts in two, and sometimes the class around it, has no symbol. `browse` says so; `def`, `refs` and `callers` do not | all by name | 01max926j9v04tm8weyqyyx32d |
| A function without a name that runs a function literal which throws is called pure, with a note only on the calls that lci cannot follow | `side_effects` | 01maxhyg253kkegnnzqvq8caw5 |

The other differences are not faults of lci, or are not decided:

- ky's type tests call `isHTTPError` and its like in files that the language server leaves
  out of the project; lci names those calls.
- ninja's Windows-only code (`ToolWinCodePage`, `GetLastErrorString`) is read by lci and
  not by clangd on Linux.
- `tree` names the type for a construction in C# and C++ (`new LogEventProperty(...)`), not
  its constructor. It names the calls in an argument (`Lexer::TokenName`) and those of a
  Svelte component, which the language servers leave out.
- ninja calls the `getopt` of the system on Linux and its own on Windows and AIX. lci names
  the one in the repository.
- Svelte templates (`props`, `open`) are listed by the language server as symbols.
- A hotspot can count one commit less than `git log --full-history`.

## What this does not show

- Six repositories and a sample: a shape that none of them has is not covered.
- `semantic_annotations` needs annotations in the code, and none of the six has any.
- Duplicates and naming advice in `git_analysis`, the other modes and scores of
  `code_insight`, and effects that a function has only through what it calls were not held
  against an outside source.
- The parser cannot always tell `const std::string dir(root);` outside a function from a
  prototype; `browse` then counts one declaration too many.
