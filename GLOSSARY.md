# Glossary

The words lci uses for its own things, one meaning each. Code, commands, answers, documentation and tests use them.
`lci dict` reads this file, so every entry has one form: the term in bold at the start of a line, a colon and the
meaning, then, where there are any, a line with the words to avoid. No other line starts in bold.

## The index

**Root**: the directory that one index covers. Every path in an answer is relative to it.
_Avoid_: project root

**Corpus**: all the files below a root that the index holds, after the ignore rules and the size limits.
_Avoid_: codebase

**Index**: what lci keeps in memory about a corpus: the text, the symbols, the references and the call graph. It is never written to disk.

**Generation**: one complete state of the index. A rebuild makes the next one, and readers see the old one or the new one, never a mix.

**Snapshot**: the unchanging view of one part of the index that a reader holds while it answers, without a lock.

**Trigram index**: which files hold each sequence of three characters. It picks the files worth reading for a text search.

**Postings**: which files hold each whole word, and where. They pick the files for a search by word.
_Avoid_: inverted index

**Certified absence**: the index's proof that a file can't hold a text, so that search may skip it. A file whose words were not all stored is never skipped.

**File attribute**: the one class a file gets from its path, or from how its content looks, such as `production`, `test` or `vendored`. It decides whether the file is indexed, searched, resolved to and analyzed, and `.lci.kdl` can add more.
_Avoid_: path attribute

**File category**: what sort of content a file has for the ranking of search results: code, documentation, config or test. It is apart from the file attribute, which alone decides what a test is: the category `test` is code whose attribute is `test`.

**Shipping code**: the files whose file attribute takes part in the analysis. `code_insight` reports on these unless asked otherwise.

**Watch mode**: the index follows changes on the disk by itself, a moment after each one.

**Worktree**: one working folder of a git repository. The worktrees of a repository share a server process, and each has an index of its own.
_Avoid_: checkout, working copy

## Symbols and what is said of them

**Symbol**: a named thing that the source declares and the index holds: a function, a type, a field, a variable, a module.

**Element**: a symbol that can be found by its words. Those are all symbols but locals, modules and namespaces.

**Kind**: what sort of symbol it is, such as `function`, `class` or `field`. Answers give it in the field `type`.
_Avoid_: symbol type

**Object ID**: the short code, such as `VE`, that an answer gives for a symbol and that the next question can use in place of its name.
_Avoid_: composite ID

**Definition**: the place where a symbol is declared with its content. `lci def` finds it.

**Declaration without a body**: a prototype or forward declaration in C and C++, or a function or method signature in TypeScript. A function has a symbol for each, marked `declaration`, and a call goes to it only when the index has no definition. A class that is only named (`class Edge;`) has none, so an outline counts it. In Go, C#, Java, PHP and Kotlin, a method that an interface declares is a symbol like any other.

**Exported**: visible outside its file or module by the rules of its language.

**Level**: how much an answer says of an element: tags, name, signature, summary, body, parent, related or meta. They can be asked for in any combination.
_Avoid_: detail level

**Summary**: one sentence on what an element is for: the first one of its comment, else what the author wrote in `@lci:desc`.

**Outline**: the symbols of one file in order, without their code.
_Avoid_: skeleton

**Target**: what `lci show` is asked for: a name, a name in a file, or a range of lines.

**Match**: one place in the corpus that a search pattern fits.
_Avoid_: hit, occurrence

## Calls and references

**Reference**: one place in the code that uses a symbol, with how it does so: a call, an import, a type, an inheritance.

**Call site**: a line that calls a function.
_Avoid_: invocation

**Caller**: a function that has at least one confirmed call site of another. One caller can have several call sites.
_Avoid_: calling function

**Callee**: a function that another one calls.

**Dynamic call site**: a call that goes through an interface or a value, so that which function runs is known only at run time. It is listed apart and never counted as confirmed.
_Avoid_: virtual call, indirect call

**Unresolved call site**: a call by a name that the index can't tie to one definition.

**Shared name**: a name that several declarations of one language have, such as overloads, or a method and a property. Uses are matched by name, so one counted for a declaration may belong to another.

**Call graph**: which functions call which, over the whole corpus, from the confirmed call sites.
_Avoid_: reference graph

**Call tree**: one function with what it calls, what those call, and so on to a depth. `lci tree` prints it.
_Avoid_: call hierarchy

**Reach**: how many functions depend on one through the call graph, directly or through others.

**Load-bearing symbol**: one with a very large reach. A change there can be felt in most of the corpus.
_Avoid_: critical function

**Cluster**: functions that call each other more than they call the rest, found in the call graph and not by folder.
_Avoid_: community

**Module**: a folder of source files, taken as one part of the project. Of a symbol, the kind `module` means one that the source itself calls so.
_Avoid_: package

**Layer**: the place of a module in the architecture, such as presentation or data. lci guesses it from the names of the symbols.

**Entry point**: a function through which the outside reaches the project: a `main`, a route handler, a public API.

## Side effects

**Side effect**: anything a function does besides returning a value: a write to its parameters or to shared state, input or output, the network, a throw.

**Purity**: whether a function has side effects, its callees included. Calls that lci can't judge are named beside the answer.

## The project's words

**Project dictionary**: the words of a project and what they stand for there, from its glossary, its names, its annotations and its comments. `lci dict` answers from it.

**Glossary**: the file in which a project defines its own terms: `glossary.md`, `domain-dictionary.md` or `ubiquitous-language.md`, in any case, at the root or under `docs/`, or `CONTEXT.md` at the root.
_Avoid_: domain dictionary

**Term**: one concept of a project under the name that its glossary gives it.

**Synonym**: a word that search takes for another one, from lci's own list or from `.lci.kdl`. It is a guess, where a term is what the project says.

**Synonym split**: one concept under two words in the names of a project, so that a search for the one misses the other.

**Annotation**: what an author says of a symbol for lci, in an `@lci:` comment or an annotation manifest.

**Label**: a word that an annotation gives a symbol. `critical` and `security` also spread to the functions that call it, up to three calls away.

**Tag**: a word an element is filed under. The author's tags come from an annotation, the computed ones from its name, module, side effects and cluster, and the two are never mixed.

**Annotation manifest**: a JSON file with annotations, for source files that should not be edited.

## Findings about code

**Finding**: one thing an analysis reports, with its place and mostly with what to do about it.
_Avoid_: issue

**Duplicate**: code whose body is the same as another one's, or nearly so.
_Avoid_: clone

**Hotspot**: a file that changed often in the time asked about.

**Collision zone**: a file that several people changed in the same time.

## Ways to reach lci

**Surface**: a way to ask lci: the command line, the HTTP API or the MCP tools.

**Index server**: the server that holds the index of one root and answers questions about it. A command that needs one starts it.
_Avoid_: daemon

**Instance registry**: the per-user list of the running index servers, which `lci servers` shows.

**Tool**: one question that `lci mcp` offers to an AI assistant, such as `search` or `callers`.

**LCF**: LCI Compact Format, the text form of the `code_insight` report, made to cost an AI assistant few tokens.

**Context manifest**: a small file of context refs that one agent saves and another one loads to get the same code back.

**Context ref**: one entry of a context manifest: a file, a symbol or a range of lines, and its role in the task.
