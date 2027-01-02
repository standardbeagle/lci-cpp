# Model-based tests

Small models of the lifecycles lci exposes, checked for soundness, model-checked with TLC, and
driven against a built `lci` through its public surface, with statewalk (a model checker and
scenario runner for KDL lifecycle models, installed as the `statewalk` .NET tool). A model names
the states a caller can tell apart, the actions between them and who may take them; statewalk
generates a scenario per transition, per pair of transitions and per refused attempt, and after
every step compares what lci shows with what the model says. A disagreement is reported with
the shortest path that reproduces it.

Concurrency is outside what a statewalk model can say (it runs one step at a time), so the
index's consistency under a file watcher and concurrent queries is a hand-written TLA+ module.

## Layout

| path | what |
|---|---|
| `statewalk/server-lifecycle.kdl` | one root's index server: start, index, serve, shutdown, crash, idle exit, replacement by another build |
| `statewalk/freshness-unwatched.kdl` | what the index says about a file, against the disk, with watch mode off: the stale states a person sees |
| `statewalk/freshness-watched.kdl` | the same with watch mode on, where the index must follow the disk |
| `statewalk/worktree-lifecycle.kdl` | two worktrees of one repository in one server process: added, edited, checked out, removed, stopped and killed |
| `statewalk/*.md` | the state page of each model above: its states and moves as a diagram, written by `state_pages.py` |
| `races/failed-build-race.kdl` | a failing build that a /reindex replaces; driven, in the driver's own process; its variant in `unprotected/` must break |
| `races/half-written-index-race.kdl` | a build that breaks off while it writes, against a query; driven, in the driver's own process; its variant in `unprotected/` must break |
| `races/late-engine-race.kdl` | an owner that publishes another engine while a /reindex ends; application model, not driven yet; its variant in `unprotected/` must break |
| `races/lost-events-race.kdl` | a rescan after lost events (or an edited .gitignore) against a change made meanwhile; application model, not driven yet; its variant in `unprotected/` must break |
| `races/flush-during-rewatch-race.kdl` | a forced flush that waits for a running rebuild, while that rebuild sets the watch up anew; driven, in the driver's own process; its variant in `unprotected/` must break |
| `races/shutdown-wait-race.kdl` | `lci shutdown` against a server that stops answering before it has torn down; application model, not driven yet; its variant in `unprotected/` must break |
| `races/shutdown-right-root.kdl` | `lci shutdown` when the server of another root sits on the address of this one; driven; its variant in `unprotected/` must break |
| `races/worktree-copy-race.kdl` | an index that starts as a copy of another worktree's, against saves and a sibling that stops halfway; application model, not driven yet; its variant in `unprotected/` must break |
| `races/unprotected/*.kdl` | concept models: each race above with its protection taken out, to show that the invariant sees the defect |
| `tla/IndexConsistency.tla` | the index under a file watcher, reindexing, crashes and several concurrent clients |
| `tla/WatchShutdown.tla` | the watch path when the index is published on one thread and the server shut down on another |
| `tla/MC.tla`, `tla/*.cfg` | the finite instance TLC checks, one configuration per question |
| `tla/tlc.sh` | runs TLC on one configuration in a container |
| `driver/lci_driver.py` | the statewalk driver: JSON lines on stdin/stdout, bindings for every model that the public surface can show |
| `../tests/model_driver/` | the statewalk driver with lci in its own process, for race models: see [In the driver's own process](#in-the-drivers-own-process) |
| `state_pages.py` | writes the state pages; `--check` fails when one is missing or behind its model |
| `repro/*.py` | reproductions of every finding (see Findings) against a real server |
| `expected.tsv` | known results, one line per open finding; anything not listed must pass |
| `run.sh`, `summarize.py` | the whole tier; `cmake --build build/release --target models` runs it too |

## Concept or application

Every model says on its `model` line what it is about:

- `kind="application"`: lci itself. A driver has to run it against the real code. One that no driver runs is on the
  `known-undriven` list in `testwalk.kdl`, which may only get shorter: its driver takes it off.
- `kind="concept"`: a design. It is checked and never counts as a test of lci. Here these are the variants in
  `races/unprotected/`, which must break. The hand-written TLA+ modules count as concepts too, since nothing can drive them.

A new application model without a driver fails the `models` tier. The four in `statewalk/` and
`races/shutdown-right-root.kdl` are driven by `driver/lci_driver.py`, and `races/half-written-index-race.kdl`,
`races/flush-during-rewatch-race.kdl` and `races/failed-build-race.kdl` by `tests/model_driver/`, all in the `scenarios`
tier; the other four in `races/` are on the list, each with its Worktrack task.

## State spaces

lci has several small state spaces rather than one large one. The sizes are of 2026-12-30, with statewalk 1.10.0: the states
`statewalk check` reaches, and the scenarios and actions that a full run needs (every move, every pair of moves that
can follow each other, and the way to each state that refuses something; the refusal itself is tried only for
`server-lifecycle`).

| space | states | scenarios | actions | evidence |
|---|---|---|---|---|
| `server-lifecycle` | 4 | 96 | 259 | driven, **in part**: CI has no second build, so the 53 scenarios with `query2` or `Ready2` are not checked there (`run.sh --lci-next` checks them) |
| `freshness-unwatched` | 5 | 88 | 317 | driven, every move and pair |
| `freshness-watched` | 2 | 34 | 80 | driven, every move and pair |
| `worktree-lifecycle` | 6 | 216 | 795 | driven, every move and pair |
| `failed-build-race` | 6 | 9 | 20 | driven, every move and pair of one machine |
| `half-written-index-race` | 8 | 8 | 13 | driven, every move and pair of one machine; no scenario asks once the index is marked, so the driver sends a search of its own whenever it reads the index |
| `late-engine-race` | 11 | 38 | 132 | the design only; no driver yet |
| `lost-events-race` | 9 | 15 | 40 | the design only; no driver yet |
| `flush-during-rewatch-race` | 12 | 19 | 59 | driven, every move and pair of one machine |
| `shutdown-wait-race` | 8 | 13 | 37 | the design only; no driver yet |
| `shutdown-right-root` | 10 | 12 | 20 | driven, every move and pair of one machine |
| `worktree-copy-race` | 22 | 51 | 190 | the design only; no driver yet |
| index under a watcher, reindexing and several clients (`tla/MC.tla`) | up to 6.7 million | | | a proof of the design for the finite instance; too large to drive |
| watch path against shutdown (`tla/WatchShutdown.tla`) | 17 | | | a proof of the design |

- A pair is of two moves of one machine. In a race model, with several machines, the scenarios do not walk every
  interleaving; `check` does, on the design.
- `check`, TLC and the unprotected variants say nothing about lci's code. What runs the code beside the index's TLA+ is
  the driven models, one step at a time, and the overlapping cases that ctest and `repro/` stage: the tests named under
  [Findings](#findings). Other interleavings of the real index are not covered.
- Not covered by any model: refusals of the freshness and worktree models, whose actions are files' and git's own.

## Running it

Under [testwalk](https://github.com/standardbeagle/testwalk) (0.8.0 or later, with statewalk 1.10.0), `testwalk.kdl` at the root runs these
with the tests: `tman test` (or `testwalk`) builds the release preset and runs ctest likely failures first,
then the `models` tier (statewalk check on each model, `--expect-violation` on the unprotected variants), the `state-pages` tier (`state_pages.py --check`),
then the `scenarios` tier (statewalk gen and run on each driven model, through its driver).
`run.sh` below does the same by hand, and is the way to give the upgrade steps their second build. The `tlc` tier is left out of a plain run;
`testwalk --tier tlc` runs it, and so does the merge: statewalk tlc on each model in `statewalk/`, and TLC on every `tla/*.cfg`
through `MC.tla` or, for the watch path's three, `WatchShutdown.tla`, the pre-fix ones `--expect-violation`.
`testwalk --tier models,state-pages,tlc` needs no build. `testwalk fast` runs only the checks a change reaches
(TLC too, for a changed model or TLA+ module), and `testwalk hook install` makes that a pre-commit check.

After a change to a model in `statewalk/`, run `models/state_pages.py` and commit the page with it.

By hand:

```sh
models/run.sh --lci build/release/src/lci --lci-next /path/to/other-version/lci
```

Needs `statewalk` 1.9 or newer, docker (TLC runs in `eclipse-temurin:21-jre` with `--rm` and no
network) and python3. Run it under `tman run --` where tman is used, so TLC's containers carry
the run's label. `--lci-next` is a build with a different version (for example the same source
configured with `-DLCI_VERSION=99.0.0`); without it the upgrade steps are reported not checked.
`--only check|tlc|tla|run|repro` runs one stage. Results land in `build/models/` and
`summary.tsv` there; the script exits 1 on any result that `expected.tsv` does not list. A failed
scenario's line says which state was expected and which was seen; `run-<model>.json` has the path to it.
CI runs the `scenarios` tier in the gcc release leg and keeps its reports and server logs as the artifact
`model-results-<attempt>` when the job fails.

Each stage on its own:

```sh
statewalk check models/statewalk/server-lifecycle.kdl       # soundness: invariants, deadlocks
statewalk tlc   models/statewalk/server-lifecycle.kdl       # the same model, through TLC
models/tla/tlc.sh models/tla/fixed.cfg                      # the hand-written module
statewalk gen models/statewalk/server-lifecycle.kdl --out /tmp/sl
LCI_BIN=build/release/src/lci statewalk run models/statewalk/server-lifecycle.kdl /tmp/sl \
    --driver "python3 models/driver/lci_driver.py" --refusals
```

## The public contract

`driver/lci_driver.py` may only use what a person or a client of lci can use; the one exception is the driver
[in its own process](#in-the-drivers-own-process). Every binding below goes
through the CLI or the documented HTTP API over the root's socket (`site/src/content/docs/http-socket-api.mdx`);
the socket address is the one `lci servers --json` reports.

**Isolation.** The driver gives every lci process it starts a private `XDG_RUNTIME_DIR`, so its
sockets and instance registry are its own. `lci servers` and `lci shutdown --all` inside the
driver see only the servers it started; it never touches another user's or another session's
servers. Roots are temporary directories.

### Server lifecycle (`server-lifecycle.kdl`)

| state | how a caller tells it apart |
|---|---|
| Stopped | `lci servers --json` does not list the root, and no socket in the runtime dir answers `/ping` for it |
| Indexing1 | listed; the root's socket answers; `GET /status` has `ready: false`; `/ping` `version` is build 1's |
| Ready1 | listed; the root's socket answers; `GET /status` has `ready: true`; `/ping` `version` is build 1's |
| Ready2 | as Ready1, with build 2's `version` |

The root's socket is found the way the HTTP API docs say: list the runtime dir and ask each
socket's `/ping` which root it serves. The listing and the socket disagreeing is no state of
the model; the driver reports it as its own (`Inconsistent(...)`), or as `Orphaned(pids=...)`
when an lci server for the root is still running with neither. Naming an orphan reads
`/proc` for the driver's own processes, because no public surface can show one; it only names
a state the model does not have, so it can fail a step and never make one pass.

The state comes from the HTTP API rather than `lci status --json`, which failed while the
server indexed until F4 was fixed; `lci status` has its own reproduction.

| action | performed by | refused with |
|---|---|---|
| `query1`, `query2` | `lci search Hello1 -r <root>` with build 1 or 2; done when it exits 0 and prints the match | never refused in the model |
| `serve` | `lci server --daemon -r <root>` (with `LCI_DEBUG_INDEX_DELAY_MS=3000`, so Indexing lasts long enough to observe); exit 0 is taken at its word | `already_serving`: a server already serves the root |
| `shutdown` | `lci shutdown -r <root>` | `no_server`: "no server is running for root" |
| `indexed` (environment) | the startup build finishing; the driver waits for `ready: true` | |
| `crash` (environment) | SIGKILL to the pid `lci servers --json` lists | |
| `idle` (environment) | time passing: the root's `.lci.kdl` sets `idle_timeout_sec 4`, the driver waits 7 s | |

Refusal codes are read from the command's message (`classify` in the driver): lci's CLI has no
machine-readable error codes.

Fixture `stopped`: no server for the root; the root holds eight small Go files and a `.lci.kdl`
with the idle timeout.

### Index freshness (`freshness-unwatched.kdl`, `freshness-watched.kdl`)

The file each model follows is `<instance>.go` in its own root. Every write gives it a new marker,
`MARK<instance>v<n>`, so a `/search` for `MARK<instance>v` says which versions the index holds.

| state | disk | what `/search` for the marker returns |
|---|---|---|
| Absent | no file | nothing |
| Current | version n | version n only |
| Stale | version n | one older version only |
| Ghost | no file | some version |
| Unseen | version n | nothing |

Two versions at once (`Torn`) is no state of the model.

| action | performed by |
|---|---|
| `create`, `edit`, `delete` | writing or removing the file: the person's own action on their tree |
| `reindex` | `POST /reindex`, then waiting until `/status` says ready and not indexing |
| `restart` | `lci shutdown -r <root>`, then `lci search Hello1 -r <root>` (which starts a new server) |

In the watched root the driver waits up to 10 s after each action for the index to reach the
disk's state. lci exposes no change event, so this re-reads the index until it agrees or the
deadline passes; the observation after it is what is compared.

Fixture `root-ready`: a server per root, ready, and no file for the instance. The unwatched root
has a `.lci.kdl` with `watch_mode false`; the watched root has none (watch mode defaults on).

The freshness models are run without `--refusals`: their actions are file operations, which lci
has no way to refuse.

### `lci shutdown` and the right root (`races/shutdown-right-root.kdl`)

Two roots, `ours` and `neighbour`, each with its own real server process, and the real `lci shutdown -r ours`.

| instance | state | how it is told apart |
|---|---|---|
| address | Free, Vacated | nothing answers `/ping` on the address derived from `ours`; Vacated when the server of `ours` was there before |
| address | Ours, Neighbours | `/ping` there names that root |
| command | StoppedThere, StoppedRegistered | exit 0, and the server that no longer answers is the one on the derived address, or the one the registry names |
| command | SaidNone | exit 1 with "no server is running" |

The driver reads both from what still answers, never from the action asked for. A neighbour that was stopped is
`NeighbourStopped`, which the model does not have, so the scenario fails.

Two situations are set up with files, because a test cannot wait for them: a symbolic link at the derived address leads
to the neighbour's socket (as if the two roots had the same hash), and the server of `ours` that sits elsewhere is started
with another runtime directory and its registry entry copied. The servers and the command are the product's own.

## In the driver's own process

The states of most race models are moments between two steps of one thread. Nothing outside the process can hold or
see them, so `lci_model_driver` (`tests/model_driver/`, built with the tests, not on Windows) links lci and runs the real
`IndexServer`, or the part of it that the race is in, itself. It is the exception to the public contract, for those models only.

- It holds a thread at a named point with `tests/helpers/parking.h`, always with a time limit. The points are lci's own
  hooks, `MasterIndex::set_build_step_hook`, `IndexServer::set_build_swap_hook` and `DebouncedRebuilder::set_flush_step_hook`;
  they sit on the build or the flush, never on a read.
- It reads a state from what lci shows (what the index holds, what a search is answered, how far a thread came), never from
  the action asked for.
- A further model is one more file there with its bindings and one line in the table of `main.cpp`.

### A build that breaks off while it writes (`races/half-written-index-race.kdl`)

The old generation has `old.go`, the new one `new.go`, each with a function of its own. *Marked* below means that the
index says it is incomplete and that `/search` is refused with 503; when those two disagree, the driver reports a state
the model does not have.

| instance | state | how it is told apart |
|---|---|---|
| index | Writing | files and symbols of the old generation, not marked |
| index | Marked | files and symbols of the old generation, marked |
| index | Visible, Broken | files and symbols of different generations; Broken when marked |
| index | New | files and symbols of the new generation, not marked |
| query | Waiting | no search was answered |
| query | OnOneGeneration, OnTheMix | `/search` answered with the functions of one generation, or with anything else |

| action | performed by |
|---|---|
| `commit` | the held `/reindex` goes on and ends well |
| `mark` | the held `/reindex` throws; it is held again once the index is marked (`BuildStep::Marked`) |
| `publish-mix` | it goes on, closes its window and reports the failure |
| `ask` | `POST /search` |

### A forced flush while the rebuild sets the watch up anew (`races/flush-during-rewatch-race.kdl`)

A real `DebouncedRebuilder` runs here without a server. Its callback, on its timer thread, stands for the rebuild and joins
the watch thread; no file watcher takes part. Every wait has a limit, so threads that wait in a circle fail the scenario
and do not hang the run: the driver leaves them behind and goes on with the next one.

| instance | state | how it is told apart |
|---|---|---|
| c | Running, Rewatching, Over | the callback was entered, has gone to join the watch thread, or is past its last step |
| w | Reporting, Ended | the watch thread has not called `schedule_rebuild`, or is back from it; in between, the driver reports `StuckAtTheQueue` |
| q | Free, Held | another thread's `pending_count()` is answered within a second, or not |
| f | Asked | nobody has called `force_rebuild` |
| f | Waiting | it was called and has not reached `FlushStep::Gathering`; with a lock while the rebuild runs, the driver reports `HoldsALockWhileItWaits` |
| f | Gathering | the flush is held at `FlushStep::Gathering` |
| f | Done | `force_rebuild` is back and its batch was the watch thread's event; with another batch, the driver reports `DoneWithoutTheEvent` |

| action | performed by |
|---|---|
| `set-the-watch-up-anew`, `finish` | the held callback goes on to the join; it is held again after it, and ends |
| `queue-the-event` | the held watch thread calls `schedule_rebuild` and ends |
| `wait-for-the-callback` | a third thread calls `force_rebuild` |
| `take-the-queue` | the flush, held at `FlushStep::BetweenLocks`, goes on to `FlushStep::Gathering` |
| `gather` | it goes on and ends |

### A failing build that a /reindex replaces (`races/failed-build-race.kdl`)

The startup build of a real `IndexServer` throws and is held before it reports. `/reindex` is posted on a thread of its
own, because it is answered only once the old build has ended and the new one has started.

| instance | state | how it is told apart |
|---|---|---|
| old | Failing | its thread is held at `BuildSwapStep::ReportingFailure` |
| old | Over | its reason is in `/status`, or the server has joined its thread (`BuildSwapStep::StartingBuild` was reached) |
| new | NotAsked | nobody has asked the startup build to stop (`MasterIndex::stop_requested`) |
| new | Announced | somebody has, and no second build scans |
| new | Running | a second build is held at `BuildStep::Scanning` |
| e | None, OfOld | `/status` has no `error`, or one with the startup build's reason; with any other, the driver reports `OfAnother` |

| action | performed by |
|---|---|
| `report` | the held startup build goes on and ends |
| `announce-clean`, `announce-wipe` | `POST /reindex`, until the startup build is asked to stop |
| `start-clean`, `start-after-failure` | the `/reindex`, held at `BuildSwapStep::StartingBuild`, goes on until the new build scans and the request is answered |

While the new build is only announced, the model allows the old failure in `/status`, and a client that asks in that
moment does read it: the promise starts with the new build.

## The TLA+ module

`tla/IndexConsistency.tla` models what the code does, citing the function each step comes from:
the content store, trigram/postings/reference/symbol stores and file snapshot, each an RCU store
published on its own; the single writer (every write path takes `MasterIndex::bulk_mu_`) running
either a bulk `index_directory` (server start, `POST /reindex`) or a watcher batch
(`WatchPipeline::on_rebuild` → `apply_file_changes`); the watcher, started after the startup
build; lock-free queries from several clients, each loading the file snapshot, then the trigram
narrowing, then the content check; and a crash at any step, after which a fresh server re-indexes
the disk (nothing is persisted).

What it abstracts away, as the module's header lists: file content is three values (absent,
without the token, with it) and one token stands for any pattern; trigram narrowing is exact;
FileIDs, directories, renames as such, gitignore, size caps and content-store eviction are left
out; the watcher queues an edit at once (no debounce delay, no lost OS event); a second reindex
waits for the first rather than cancelling it.

The invariants:

- `QueryReadsOneGeneration`: a query's answer is what one whole generation, current at some
  instant of the query, answers. `TokenNeverVanishes` is the symptom a person sees when it fails:
  a token on disk for the whole query, and in every generation the query overlapped, comes back
  from no file.
- `IndexMatchesDiskWhenQuiescent`: once the writer has nothing left to do, every store agrees
  with the disk. This is both "an update is never lost" and "a server stopped mid-update leaves a
  state the next one recovers".

Three constants switch on a design, so the same invariants check the code before its fixes, as
built, and alternatives: `OneGeneration` (every store staged and published by one pointer swap,
and a query pins that one generation), `RetryReads` (the F2 fix as shipped: new bytes get a new
FileID, so what a scan loads is invisible to the published generation; a commit's publishes are
bracketed by a sequence number, and a query that overlapped one runs again) and
`WatchBeforeScan` (the watcher queues events from before the startup scan reads its first file).

| configuration | design | invariants | result |
|---|---|---|---|
| `as-built-reads.cfg` | as built: `RetryReads`, `WatchBeforeScan` | `TokenNeverVanishes` | holds |
| `as-built-strict.cfg` | as built: `RetryReads`, `WatchBeforeScan` | `QueryReadsOneGeneration` | holds |
| `as-built-updates.cfg` | as built: `RetryReads`, `WatchBeforeScan` | `IndexMatchesDiskWhenQuiescent` | holds |
| `pre-fix-reads.cfg` | before the fixes | `TokenNeverVanishes` | violated |
| `pre-fix-strict.cfg` | before the fixes | `QueryReadsOneGeneration` | violated |
| `pre-fix-updates.cfg` | before the fixes | `IndexMatchesDiskWhenQuiescent` | violated |
| `fix-one-generation.cfg` | `OneGeneration` only | the two read invariants | holds |
| `fix-watch-before-scan.cfg` | `WatchBeforeScan` only | `IndexMatchesDiskWhenQuiescent` | holds |
| `fixed.cfg` | both fixes | all three | holds |

Each violation has a reproduction in `repro/` that runs a real server through the trace TLC
printed (see Findings). The `pre-fix-*` configurations stay in the tier, listed in
`expected.tsv`, to show the invariants still catch the defects the fixes removed.

## Findings

What the first runs found against `main` (0.10.5), each with the model result that found it and
a reproduction that drives a real server through the public surface. `expected.tsv` lists each
one, so the tier stays green while they are open and fails (as `UNEXPECTED`) once a fix lands,
until the line is removed. A fixed finding has no line: its model result and its reproduction
must pass.

| id | defect | found by | reproduction |
|---|---|---|---|
| F1 | With watch mode on, an edit made while the startup index builds is never applied: the watcher starts only after `index_directory` returns. | TLA+ `as-built-updates.cfg`, `IndexMatchesDiskWhenQuiescent` | `repro/lost_update_at_startup.py` |
| F2 | During `POST /reindex` a search can find text in no file: the scan publishes new bytes to the content store at once while the trigram/postings/symbol stores stay staged, so text that moved between files matches neither. The watch batch (`apply_file_changes`) writes the content store the same way; that path is in the model but was not reproduced separately. | TLA+ `as-built-reads.cfg` and `as-built-strict.cfg` | `repro/token_vanishes_during_reindex.py` |
| F3 | Searches concurrent with a reindex commit crash the server (SIGSEGV): `handle_search` calls the raw `SearchEngine*` from `search_engine_` while the reindex thread replaces `owned_search_engine_`, freeing it. | driving F2's trace against a real server | `repro/server_crashes_on_search_during_reindex.py` |
| F4 | `lci status` exits 1 (HTTP 503 from `/stats`) while the server indexes, instead of reporting it. | `server-lifecycle.kdl`, observing Indexing1 | `repro/status_fails_while_indexing.py` |
| F5 | A second `lci server --daemon` for a served root prints "starting" and exits 0; its failed start then unlinks the live server's socket (`shutdown_locked` removes the socket when it never bound one), leaving the live server running but unreachable and unlisted. | `server-lifecycle.kdl`, refusal probes `serve@Ready1/Ready2/Indexing1` | `repro/duplicate_serve_orphans_server.py` |
| F6 | A query that finds the root's server still indexing fails with HTTP 503 instead of waiting; only a query that starts the server waits for its index. | `server-lifecycle.kdl`, `query1` from Indexing1 | `repro/query_fails_while_indexing.py` |

Each of F1 and F2 has a configuration showing its proposed fix holds over every reachable state:
`fix-watch-before-scan.cfg` and `fix-one-generation.cfg` (`fixed.cfg` checks both together).

Fixed:

- F2: new bytes for a known path come in under a new FileID and the old id keeps its bytes until
  the commit that drops it has published (`FileContentStore::add_file`, `MasterIndex::
  prune_retired_content`); every commit is bracketed by `publish_seq_` and a search runs in
  `MasterIndex::read_one_generation`. `as-built-reads.cfg` and `as-built-strict.cfg` hold (5.2
  million distinct states). Tests: `MasterIndexTest.TokenThatMovedIsFoundWhileTheReindexRuns`,
  `MasterIndexTest.SearchesAcrossCommitsSeeOneGenerationEach`,
  `FileContentStoreTest.UpdatedContentGetsANewIdAndTheOldIdKeepsItsBytes`.
- F1: the server starts the watch pipeline before the startup build reads the tree, and a watch
  batch waits out a running bulk build before it plans (`WatchPipeline::on_rebuild`).
  `as-built-updates.cfg` holds. Test: `ServerLifecycleTest.EditDuringStartupBuildReachesTheIndex`.
- F4: `lci status` reads `/status` first and reports an indexing server (`"status": "indexing"`,
  exit 0). Test: `CliIndexingServerTest.StatusReportsAServerThatIsStillIndexing`.
- F5: `lci server` (daemon or foreground) refuses a root whose socket already answers ("already
  serving", exit 1), and a server tears down only a socket it bound. Tests:
  `CliIndexingServerTest.SecondServerForAServedRootIsRefused`,
  `ServerLifecycleTest.RefusedStartLeavesTheLiveSocketInPlace`.
- F6: a command that needs the index waits for a live server's index as it does for one it
  starts. Test: `CliIndexingServerTest.QueryWaitsForAServerThatIsStillIndexing`.
- F3: the server holds its search engine in an RCU slot (`AtomicSharedPtr`); a search keeps the
  engine it loaded alive for the whole call. Test:
  `ServerLifecycleTest.SearchesSurviveReindexReplacingTheEngine` (an overlap is a use after free
  under the `sanitizer` preset).

- F7: `lci servers` run while a server starts no longer deletes that server's registry entry. The
  entry is published before the socket accepts, so the scan took a starting server for a dead one
  and hid it (11 of 16 starts under WSL, none on bare Linux). Test:
  `ServerRegistryTest.StartingServerIsNotReportedAndKeepsItsEntry`.
- F8: publishing the engine while another thread shuts the server down (`lci mcp` when the client
  hangs up during the first index) no longer races on the watch pipeline or leaves a watcher
  behind. Found by TSan in CI. `watch-shutdown.cfg` holds; `pre-fix-watch-race.cfg` and
  `pre-fix-watch-leak.cfg` show the old design breaking. Test:
  `ServerLifecycleTest.EnginePublishedDuringShutdownLeavesNoWatcher`.
- F9: `lci shutdown` said "shut down" while the process still ran: teardown gave the address back, and
  only then did the process end the warmup of its MCP tools and leave its loop. The driver saw
  `Orphaned` in place of `Stopped`, now and then. The last server of a process keeps its address
  until the process exits (`IndexServer::keep_address_after_shutdown`). Found by
  `server-lifecycle.kdl`, `shutdown@Indexing1`, in CI; it needs a
  busy machine to show. Tests: `IndexHostTest.LastOneIsNotGoneBeforeItsProcessIs`,
  `CliIndexingServerTest.ShutdownReturnsWhenTheProcessIsGone`.

The freshness models found nothing: with watch mode off every stale state (Stale, Ghost,
Unseen) is reached and cleared by `/reindex` and by a restart exactly as modelled, and with
watch mode on the index followed every create, edit and delete.
