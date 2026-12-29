# Integrating with lci over HTTP

This is the contract for third-party clients of lci's index server, such as an
editor, a terminal or a dashboard. Clients consume JSON only. LCF, the MCP
tools' text format, is not part of this contract.

The shapes come first, because clients code against these names. Every field
listed here is present in every `available: true` reply unless it is marked
optional (`?`). Fields may be added in later versions, and clients must ignore
fields they do not know. A rename or removal bumps `api_version`.

## Shapes (api_version 1)

### `POST /summary`

Request (every field optional; an empty body is the same as `{}`):

```jsonc
{
  "path": "src/server",      // subtree, root-relative or absolute inside the root; default: root
  "depth": 1,                // directory depth of modules[] below `path`, 1..16; default 1
  "maxModules": 20,          // cap on modules[], 1..500; default 20 (moduleCount is the uncapped total)
  "attributes": "shipping"   // which files count: "shipping" (default), "all", a name, or a list of names
}
```

Reply:

```jsonc
{
  "available": true,
  "reason": "…",                     // only when available is false
  "root": "/abs/project/root",       // the project root, '/' separators
  "path": "src/server",              // the normalized subtree; "." for the root
  "attributes": "shipping",          // the attribute scope used (echo)
  "files": 42,                       // analyzed files under path (symbol-bearing, in scope)
  "indexedFiles": 57,                // every indexed file under path, symbol-less and out-of-scope included
  "symbols": 913,                    // symbols in the analyzed files
  "loc": 12034,                      // physical lines in the analyzed files
  "languages": [                     // by files desc, then name asc
    { "name": "cpp", "files": 40, "loc": 11800 }
  ],
  "entryPointConfidence": "heuristic", // "annotated" | "framework" | "heuristic"
  "entryPoints": [                   // exported APIs first (at most 12), then binaries (at most 5)
    { "name": "IndexServer", "path": "src/server/server.cpp", "line": 120, "kind": "api" },
    { "name": "main", "path": "src/cli/main.cpp", "line": 30, "kind": "main" }
  ],
  "modules": [                       // by files desc, then path asc; at most maxModules
    {
      "path": "src/server",          // module = directory truncated to `depth` levels below `path`; "." = root
      "name": "server",              // last path segment; "(root)" for "."
      "language": "cpp",             // dominant language by file count; "" when none is known
      "files": 9, "symbols": 210, "loc": 4100,
      "summary": "9 cpp files, 210 symbols; key: IndexServer, handle_search, Client"
      // mixed-language module: "4 files (cpp, go, python, rust), 6 symbols; key: …"
      // key = up to 3 functions/types ranked by code_insight's importance score
    }
  ],
  "moduleCount": 14,                 // modules before the maxModules cap
  "excluded": [                      // symbol-bearing files the attribute scope left out, by files desc
    { "attribute": "test", "files": 15 }
  ],
  "text": "lci-cpp: 42 files, 913 symbols, 12034 lines. Languages: cpp (40 files) …"
}
```

`text` is a short prose paragraph built only from the fields above. It names
the size, the language mix, the largest modules, the first entry points and
the exclusions. It is meant for display or for a model's context. Do not
parse it.

### `POST /modules`

Request (every field optional; an empty body is the same as `{}`):

```jsonc
{
  "depth": 2,                  // directory grouping depth below `path`, 1..16; default 2
  "path": "src",               // subtree; default: root
  "kinds": ["import", "call"], // edge kinds to include, non-empty; default both
  "attributes": "shipping"     // same as /summary
}
```

Reply:

```jsonc
{
  "available": true,
  "reason": "…",              // only when available is false
  "root": "/abs/project/root",
  "path": ".",
  "attributes": "shipping",
  "depth": 2,
  "kinds": ["import", "call"], // echo, in this order
  "nodes": [                   // sorted by path
    { "id": "src/server", "path": "src/server", "name": "server",
      "language": "cpp", "files": 9, "symbols": 210, "loc": 4100 }
  ],
  "edges": [                   // sorted by (from, to, kind)
    { "from": "src/cli", "to": "src/server", "kind": "call", "weight": 37 },
    { "from": "src/cli", "to": "src/server", "kind": "import", "weight": 12 }
  ]
}
```

- A node is a module: a directory truncated to `depth` levels below `path`,
  holding at least one analyzed file. `id` equals `path`, and an edge names
  nodes by `id`. The root module's id is `"."` and its name is `"(root)"`.
- An `import` edge comes from the resolved import graph that code_insight's
  DEPENDENCIES section uses. Resolution uses suffix matching, Go module
  identity from `go.mod`, PHP PSR-4 from `composer.json`, and PHP/JS segment
  peeling. `weight` is the number of import bindings in `from`'s files that
  resolve into `to`. An import of a package lci did not index (a third-party
  library, the standard library) is not an edge.
- A `call` edge comes from the resolved call graph. `weight` is the number of
  distinct (caller symbol, callee symbol) pairs from `from` into `to`.
- Self-loops are never edges. An edge leaving `path` or the attribute scope is
  dropped. Edges are directed.

### `available: false`

A question with no answer is not an error. When the subtree holds no analyzed
file, both routes answer `200` with:

```json
{ "available": false, "reason": "no indexed files under 'nope'",
  "root": "/abs/project/root", "path": "nope", "attributes": "shipping", "excluded": [] }
```

There are three reasons: nothing was indexed under the path, everything there
was excluded by `attributes`, or the files there carry no symbols. Clients
should show `reason` and must not retry. This is the convention every lci
route follows; `/git-analyze` answers `{"available": false, "reason": "not a
git repository"}` the same way.

### Errors

| Status | When | Body |
|--------|------|------|
| `400` | malformed JSON, a non-object body, a wrong field type, an out-of-range number, an unknown `kinds` entry, an unknown attribute name, a `path` that escapes the root (`..`, or an absolute path outside it) | `{"error": "…"}` |
| `503` | the index is still building (first start, or a `/reindex`) | `{"error": "index not ready - still indexing"}` |
| `413` | request body over 16 MiB | |

While `/status` says `"ready": false`, poll it and retry. A `503` is
transient.

### Feature detection: `api_version` and `routes`

`/ping` and `/status` both carry `"api_version": 1`. `/status` also lists
every POST route the server registers:

```jsonc
// POST /status (or GET /status)
{
  "ready": true, "file_count": 57, "symbol_count": 913, "indexing_active": false,
  "progress": 1.0,
  "indexing_progress": { "phase": "idle", "files_scanned": 0, "files_total": 0,
                         "percent_complete": 0, "elapsed_ms": 0 },
  "api_version": 1,
  "routes": ["/browse-file", "/callers", …, "/modules", …, "/summary", …]
}
```

`progress` is 1.0 when the server is ready. While the first index is built it
is the share of files parsed, below 1.

A server without `api_version` predates this document and has neither
`/summary` nor `/modules`. Treat it as version 0.

| api_version | Introduced |
|-------------|------------|
| 1 | `/summary`, `/modules`; `api_version` on `/ping` and `/status`; `routes` on `/status` |

## Discovery

Each project root has at most one server. Its address is derived from the
root: a Unix socket path on Linux and macOS, `127.0.0.1:<port>` on Windows.
Ask the `lci` CLI for it instead of computing it. Two roots can hash to one
address, and the CLI resolves that case through the instance registry.

### Is one running, and where? `lci status --json -r <root>`

This query never starts a server and always exits 0.

```jsonc
// not running
{ "status": "not running", "running": false, "ready": false,
  "root": "/abs/root", "address": "/run/user/1000/lci/lci-1000-1a2b3c.sock", "transport": "unix" }

// running
{ "status": "ready", "running": true, "ready": true,
  "address": "/run/user/1000/lci/lci-1000-1a2b3c.sock", "transport": "unix",
  "root": "/abs/root", "pid": 4242, "version": "0.10.6", "build_id": "…",
  "stale": false, "api_version": 1,
  "file_count": 57, "symbol_count": 913, "…": "index and runtime numbers" }
```

While the index is still building, `status` is `"indexing"` (or `"not ready"`
if no build runs) and `ready` is false. The endpoint fields are there, and
`phase`, `files_scanned` and `percent_complete` replace the index numbers.

When the server is not running, `address` is where a server for that root
would listen. If the address answers for a different root and none of ours is
registered, the reply has `running: false` and an `error` field.

### Start one if needed: `lci server -d --json -r <root>`

This is idempotent. If a server already serves the root, it prints that
server's record with `"started": false` and exits 0. Otherwise it spawns a
detached server, or has the running server process of another worktree of the
same repository serve this root too (then there is no `log`), and waits up to 30 s for the address to answer. It then
prints the same record with `"started": true` and `"log": "<daemon log
path>"`, and exits 0. The index may still be building at that point
(`"ready": false`): poll `/status` until `ready` is true. On failure it exits
1 with `{"running": false, "error": "…"}`.

```jsonc
{ "running": true, "started": true, "address": "…", "transport": "unix",
  "root": "/abs/root", "pid": 4242, "version": "0.10.6", "build_id": "…",
  "stale": false, "api_version": 1, "ready": false, "log": "…" }
```

`stale: true` means the server was built from a different lci binary than
the one you ran. It still works. `lci shutdown -r <root>` followed by
`lci server -d --json -r <root>` replaces it. Any ordinary CLI query (`lci
search …`) replaces a stale server on its own.

Without `--json`, `lci server -d` prints one human line and returns without
waiting. It is not idempotent: it exits 1 if a server already serves the root.

### Every server: `lci servers --json`

```json
[ { "pid": 4242, "address": "…", "transport": "unix", "root": "/abs/root",
    "root_exists": true, "idle_seconds": 12 } ]
```

### Lifetime

A server started by the CLI exits after `server.idle_timeout_sec` (default
1800 s) with no requests. `/ping` does not count as activity, so a client that
only pings will see the server go away. Any other route keeps it alive, and
`GET /status` is the cheap choice. If the address stops answering, run `lci
server -d --json` again. Servers also exit when their root is deleted, when
pushed out by `server.max_instances` (default 8), or when over
`server.max_rss_mb`.

## Transport

- **Linux / macOS**: HTTP/1.1 over an AF_UNIX socket. The socket is mode
  `0600` inside a `0700` per-user directory, so only the owning user can
  connect. With curl:

  ```sh
  addr=$(lci status --json -r . | jq -r .address)
  curl -s --unix-socket "$addr" -X POST http://localhost/summary -d '{}'
  ```

- **Windows**: HTTP/1.1 over TCP on `127.0.0.1:<port>`. Use the address as
  `http://<address>/summary`. Use `127.0.0.1`, not `localhost`: `localhost`
  may resolve to `::1`, where nothing listens.

> **Windows caveat: no authentication.** The loopback port is reachable by
> every local account on the machine. Any local process can query the index,
> read code through `/browse-file` or `/search`, and call `/shutdown`. It is
> not reachable from other machines. This is a known gap, not an accepted
> design. Any change to the exposure, including adding auth, is the project
> owner's decision and has not been made. A client on Windows must not assume
> the endpoint is private. Do not send it anything you would not show every
> local user.

Every listener is local. None may be widened. A client that needs remote
access must tunnel the socket itself, for example over SSH, and own that
exposure.

## Conventions

- **Determinism**: every list in these replies has a documented order, and
  the same index always produces byte-identical JSON. Clients may diff
  replies.
- **Paths** in replies are root-relative with `/` separators, except `root`
  and the discovery `address`.
- **Field naming**: `/summary` and `/modules` use camelCase. The older routes
  (`/status`, `/ping`, `/search`, …) keep their historical snake_case, so
  `api_version` stays snake_case on those.
- **Scope**: `attributes` uses the vocabulary of `.lci.kdl`'s path
  attributes, the same parameter code_insight takes. The default `shipping`
  scope is every attribute that activates analysis. That excludes tests,
  generated code and vendored code unless the project configures otherwise.
- **Entry points over HTTP** use configured pins (`insight { entry_points …
  }` in `.lci.kdl`) and framework signatures. Author `@lci:entry` comment
  annotations are not applied on this route yet, because the semantic
  annotator lives in the MCP runtime. code_insight applies them.
- **Concurrency**: read routes are lock-free over an RCU snapshot of the
  index. They are safe to call in parallel and during an incremental update.

## The other routes

The full route list and the older routes' shapes are in
`docs/src/content/docs/http-socket-api.mdx`. Those routes are stable, but
their reply shapes are not covered by this document's compatibility promise.
`/summary` and `/modules` are the routes for clients.
