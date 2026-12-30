# I want to ...

Start here: what to ask lci, by question. Each entry has the command, the call of the MCP tool, a real answer, what it
can't do, and since which version it works. "After 0.10.6" means on `main` and in the next release, not in 0.10.6.

- [find code by its meaning](#find-code-by-its-meaning)
- [find a name for something new](#find-a-name-for-something-new)
- [read one function](#read-one-function)
- [see who uses it](#see-who-uses-it)
- [see what a change touches](#see-what-a-change-touches)
- [tag code](#tag-code)

Every option is in [REFERENCE.md](REFERENCE.md), every answer of the MCP tools in [TOOLS.md](TOOLS.md). How the command
line and MCP differ is [there](TOOLS.md#where-the-command-line-and-mcp-differ) too. In the examples `$` is a command and
`>` an MCP tool with its arguments; they are run in a [small project](../tests/docs_sample/repo) by the tests, and `...`
stands for lines left out here.

## Find code by its meaning

Ask with two or more plain words. The functions and types whose names, tags, comments or parents have those words come
first, then the lines with the text.

```console
$ lci search "parcels wait"
Found 1 elements for these words, best first

src/depot.ts:11: method shelfFor(route: string): Parcel[]
... more with --levels, in characters: body 214, meta 145, parent 230, related 53, summary 82

Found 1 results in 0.9ms (standard mode)

CONTEXT.md:6
     6 | **Depot**: where parcels wait for the van.

> search {"pattern": "parcels wait"}
{
...
 "elements": [
  {
   "file": "src/depot.ts",
   "line": 11,
   "matched": [
    "parcels",
    "wait"
   ],
   "name": "shelfFor",
   "object_id": "E",
   "signature": "shelfFor(route: string): Parcel[]",
...
 "showing": 6,
 "total_matches": 6
}
```

- One word, a regex, `--patterns`/`patterns` and the exact flags look only for text. For one word, MCP `search` also tries
  synonyms (`login` finds `signin`), `lci search` does not. `lci dict WORD` / `dict` asks by meaning for one word too.
- The words have to be somewhere in the project: in names, comments, tags or its glossary. In a
  [measurement](../benchmarks/findability/README.md) of 48 questions the right one was among the first three 31 times,
  but only 4 of 12 times when the code used other words. A glossary entry with `_Avoid_: your word` mends that.

**State**: built. Functions and types for plain words: after 0.10.6. Up to 0.10.6 `lci search` finds only the
literal text.

## Find a name for something new

Ask what the project calls it, then check the name.

```console
$ lci dict package
package: the term here is "Parcel" (CONTEXT.md): one thing that a customer sends.; not to be used: package
package: in the name of 0 elements
src/depot.ts:1: interface Parcel
src/depot.ts:11: method shelfFor(route: string): Parcel[]
src/depot.ts:7: class Depot
... more with --levels, in characters: body 725, meta 347, parent 311, related 103, summary 197

$ lci name-check packageShelf
synonym_split: CONTEXT.md calls this 'Parcel': one thing that a customer sends.
  -> Say 'Parcel', as in 'Parcel' (src/depot.ts:1)
What a search for its words finds:
src/depot.ts:11: method shelfFor(route: string): Parcel[]
... more with --levels, in characters: body 214, meta 145, parent 230, related 53, summary 82

> dict {"name": "packageShelf"}
{
...
 "findings": [
  {
   "description": "'package' is 'Parcel' here",
...
   "suggestion": "Say 'Parcel', as in 'Parcel' (src/depot.ts:1)"
  }
 ],
 "name": "packageShelf"
}
```

- `lci name-check` exits with 1 when it finds something. To check the names in a change, use
  `lci git-analyze --scope wip --focus words`.
- It knows the project's words from its glossary (`CONTEXT.md`, `glossary.md`), names, comments and tags. Without a
  glossary it can only compare with what is there, and its guesses from lci's own synonyms are marked as guesses.

**State**: built, after 0.10.6.

## Read one function

Name it, with its type (`Depot.store`) or file (`src/depot.ts:store`) when there are several.

```console
$ lci show Depot.shelfFor
src/depot.ts:10-15 method Depot.shelfFor
  /** The place where the parcels of a route wait. */
  shelfFor(route: string): Parcel[] {
    const shelf = this.shelves.get(route) ?? [];
    this.shelves.set(route, shelf);
    return shelf;
  }

$ lci show Depot.shelfFor --levels signature,summary
E shelfFor(route: string): Parcel[]
  types: Parcel src/depot.ts:1
  summary: The place where the parcels of a route wait.
... more with --levels, in characters: body 214, meta 145, name 65, parent 230, related 53, tags 68

> show {"targets": "src/depot.ts:shelfFor", "levels": "summary"}
{
 "costs": {
  "body": 214,
  "meta": 145,
  "name": 65,
  "parent": 230,
  "related": 53,
  "signature": 116,
  "tags": 68
 },
 "not_found": [],
 "symbols": [
  {
   "object_id": "E",
   "summary": {
    "from": "comment",
    "text": "The place where the parcels of a route wait."
   }
  }
 ]
}
```

- `--levels` / `levels` says how much: see [Levels](TOOLS.md#levels-of-an-element). `lci browse FILE` / `browse_file` lists
  what is in a file.
- More than 200 lines of one function are cut, and the answer says how to get the rest (`--max-lines`).
- A GoogleTest has the name `Suite.Case`: `lci show DepotTest.KeepsTheOrder` is `TEST_F(DepotTest, KeepsTheOrder)`.
  `lci def` and `lci changed` name it the same way.

**State**: built, after 0.10.6. In 0.10.6: `lci inspect NAME` / `inspect_symbol` for the signature, and
`get_context {"name": ...}`.

## See who uses it

```console
$ lci callers shelfFor
callee: shelfFor (method) src/depot.ts:11
2 callers, 2 call sites
  store src/depot.ts:17  calls at 18
  loadVan src/van.ts:4  calls at 5
lines with this name: 3, uses that are no call included (lci refs shelfFor)

> callers {"name": "shelfFor"}
{
 "callers": [
  {
   "call_count": 1,
   "call_lines": [
    18
   ],
   "caller": "store",
...
 "summary": "2 callers, 2 call sites",
...
}
```

- No confirmed caller does not mean unused. Calls through an interface or a value are listed apart as dynamic, and those
  that can't be tied to one definition as unresolved.
- `lci refs NAME` also has uses that are no calls: types, imports. `lci tree NAME` goes the other way, to what it calls.

**State**: built, in 0.10.0 or before. How often it is right: [ANSWERS.md](ANSWERS.md).

## See what a change touches

`impact` names the code that depends on the changed functions; `git-analyze` looks for faults in the change itself.

```console
> code_insight {"mode": "detailed", "analysis": "impact"}
LCF/1.0
mode=detailed
attributes=shipping
sub=impact
tier=2
tokens=111
---
== IMPACT ==
scope=wip changed_symbols=1 affected_symbols=1 affected_files=1 entry_points_affected=0 (transitive callers of the changed symbols; static call graph — dynamic dispatch is a lower bound; changed symbols are limited to attributes=shipping, so test-only edits show changed_symbols=0 unless that scope includes tests)
changed:
  loadVan (src/van.ts:4)
affected (depth = call hops from a change):
  deliverAll (src/van.ts:11) depth=1

$ lci git-analyze --scope wip
Git Change Analysis
==================

Summary
-------
Files changed: 1 | Symbols: +0 ~1
Issues: 0 duplicates, 0 naming | Risk: 0%

Analysis: HEAD -> WORKING (5ms)
```

- `lci git-analyze` and `git_analysis` look **only at staged changes** unless you give a scope: `wip` is everything
  uncommitted, `range` with a base is a branch. `impact` starts from `wip`.
- There is no command for `impact`, only the MCP tool. It follows confirmed calls, so callers through an interface are
  missing.
- `lci changed main...HEAD` lists the functions that a branch added, changed and removed.

**State**: built in 0.9.0 (`impact`), 0.6.0 or before (`git-analyze`), after 0.10.6 (`changed`).

## Tag code

Write it above the function, or in `.lci-annotations.json` at the root when the source must not change:

```ts
// @lci:name[Morning round]
// @lci:desc[Brings out every route once]
// @lci:labels[critical]
```

```json
{ "annotations": [ { "file": "src/depot.ts", "symbol": "store", "labels": ["audited"] } ] }
```

```console
> semantic_annotations {"label": "critical"}
{
 "annotations": [
  {
   "direct_labels": [
    "critical"
   ],
   "file_id": 2,
   "file_path": "src/van.ts",
   "id": "J",
   "line": 11,
   "symbol_name": "deliverAll"
  }
 ],
 "total_count": 1
}

$ lci search "morning round"
Found 1 elements for these words, best first

src/van.ts:11: function function deliverAll(depot: Depot, routes: string[]): number
  called by its author: Morning round
  tags: author: critical
... more with --levels, in characters: body 266, meta 121, parent 43, related 34, summary 25

Found 0 results in 0.4ms (standard mode)
```

- `@lci:name` and `@lci:desc` give an element words to be found by. They change neither its name in the code nor what
  `def`, `refs` and `callers` accept.
- Only the MCP tool lists by label; there is no command for it. `critical` and `security` also spread to the callers, up
  to three calls away; other labels stay where they are.

**State**: labels, categories and tags are built, in 0.9.0 or before; `@lci:name` and `@lci:desc` work after 0.10.6. Only
designed: names that lci computes and descriptions that a model writes ([design](plans/2026-08-27-enhanced-names-design.md)).
