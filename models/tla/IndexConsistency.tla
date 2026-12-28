-------------------------- MODULE IndexConsistency --------------------------
(***************************************************************************)
(* Index consistency of one lci index server while files change and       *)
(* queries run. Hand-written from the code, not exported by statewalk.    *)
(*                                                                         *)
(* What is modelled, and where it lives in the code:                       *)
(*                                                                         *)
(*  - The index is several RCU stores, each published on its own:          *)
(*      cstore  FileContentStore            (file_content_store.cpp)       *)
(*      tri     trigram, postings, references and symbol locations, which  *)
(*              share one staging window (MasterIndex::set_bulk_indexing / *)
(*              set_write_staging) and publish one after another           *)
(*      fmap    the FileSnapshot path map (MasterIndex::publish_snapshot)  *)
(*  - ONE writer, because every write path takes MasterIndex::bulk_mu_:    *)
(*      Bulk    MasterIndex::index_directory, run at server start and by  *)
(*              POST /reindex. Scan + parse load every file's bytes into   *)
(*              the content store as they are read (FileService ->         *)
(*              FileContentStore::add_file, published at once), while the  *)
(*              other stores stay staged. The commit publishes the file    *)
(*              snapshot, then prunes the content store (retain_only),     *)
(*              then closes the staging window.                            *)
(*      Batch   WatchPipeline::on_rebuild -> MasterIndex::apply_file_changes*)
(*              for the debounced paths: per path, reads the disk, updates  *)
(*              the content store at once, stages the rest; then closes    *)
(*              the staging window, then publishes the file snapshot.      *)
(*  - The file watcher (FileWatcher + DebouncedRebuilder). It starts only  *)
(*    after the startup Bulk run has published (IndexServer::start's index *)
(*    thread calls start_watch_pipeline after index_directory returns).    *)
(*  - Queries, from any number of clients sharing the server: a search     *)
(*    pins the file snapshot, then narrows with the trigram/postings       *)
(*    stores, then verifies each candidate against the content store       *)
(*    (MasterIndex::search_with_options, find_candidate_files). Each load  *)
(*    is one atomic step here.                                             *)
(*  - A crash or shutdown at any step. Nothing is persisted, so the next   *)
(*    server starts empty and runs the startup Bulk run again.             *)
(*                                                                         *)
(* What is abstracted away:                                                *)
(*  - A file's content is one of three values: absent, present without    *)
(*    the token the queries look for, present with it. One token stands    *)
(*    for any search pattern; trigram narrowing is exact (a real trigram    *)
(*    filter admits a superset, which only adds candidates the content     *)
(*    check then rejects, so it cannot hide a defect found here).          *)
(*  - FileIDs (path-stable, so a file is its own id), directories, renames *)
(*    as such (a rename is a delete plus a create), gitignore, size caps,  *)
(*    content-store eviction and its reload from disk.                     *)
(*  - The debounce delay and efsw delivery latency: an edit made while the *)
(*    watcher runs is queued at once; no event is lost by the OS.          *)
(*  - A second /reindex cancelling a running one: a reindex request waits  *)
(*    for the running writer here. Both end in one complete Bulk run.      *)
(*  - Server lifecycle (sockets, registry, idle exit): see the statewalk   *)
(*    model server-lifecycle.kdl. Here the server is up or crashed.        *)
(*                                                                         *)
(* Three constants switch on designs, so the same invariants can be        *)
(* checked against the code before its fixes and against each fix:         *)
(*   OneGeneration       every store is staged and published by one        *)
(*                       pointer swap; a query pins that one generation.   *)
(*   RetryReads          the fix as shipped for F2: new bytes get a new    *)
(*                       FileID (FileContentStore::add_file), so content   *)
(*                       the scan loads is invisible to the published      *)
(*                       generation, as if staged; a commit's publishes    *)
(*                       stay separate steps but are bracketed by a        *)
(*                       sequence number (MasterIndex::publish_seq_, odd   *)
(*                       while publishing); a query waits out an odd one   *)
(*                       and runs again when it moved during the query     *)
(*                       (MasterIndex::read_one_generation). With fresh    *)
(*                       ids a reader reaches bytes through the file map   *)
(*                       it pinned, so the content switch is modelled at   *)
(*                       the file-map publish; the prune of the old ids    *)
(*                       after the commit is a further change no query     *)
(*                       that completes can overlap.                       *)
(*   WatchBeforeScan     the watcher starts (queueing events) before the   *)
(*                       startup scan reads the first file.                *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Files, Readers, InitDisk, MaxEdits, MaxCrashes, MaxReindex,
          OneGeneration, RetryReads, WatchBeforeScan

\* The scan's and a batch's content writes are invisible to readers.
StagedContent == OneGeneration \/ RetryReads

Absent == 0
Plain  == 1      \* present, without the token
Tok    == 2      \* present, with the token
Vals   == {Absent, Plain, Tok}

ASSUME InitDisk \in [Files -> Vals]

Empty == [f \in Files |-> Absent]

\* What a query for the token answers, against one whole generation.
Ans(g) == {f \in Files : g[f] = Tok}

VARIABLES
    disk,        \* what is on disk
    cstore,      \* published content store
    cstoreS,     \* staged content store (used only when OneGeneration)
    tri,         \* published trigram/postings/refs/symbols
    triS,        \* staged trigram/postings/refs/symbols
    fmap,        \* published file snapshot: the files the index holds
    fmapS,       \* staged file snapshot
    ready,       \* the startup Bulk run has published (queries are served)
    watching,    \* the watch pipeline is running
    pending,     \* paths queued by the watcher, not yet rebuilt
    reindexReq,  \* a POST /reindex is waiting for the writer
    wpc,         \* writer step
    boot,        \* the running Bulk run is the startup one
    todo,        \* files the running writer step has still to visit
    parsed,      \* a Bulk run's buffered parse results
    applied,     \* a Batch's resulting generation
    committed,   \* the last whole generation published (history)
    prev,        \* the generation before it (history)
    seq,         \* the commit sequence number (RetryReads): odd while publishing
    rpc, rsnap, rcand, rres, rseen, rtok, rseq,   \* readers
    edits, crashes, reindexes

vars == <<disk, cstore, cstoreS, tri, triS, fmap, fmapS, ready, watching,
          pending, reindexReq, wpc, boot, todo, parsed, applied, committed,
          prev, seq, rpc, rsnap, rcand, rres, rseen, rtok, rseq, edits,
          crashes, reindexes>>

readerVars == <<rpc, rsnap, rcand, rres, rseen, rtok, rseq>>

\* A writer step that publishes nothing leaves the sequence number alone.
NoSeq == UNCHANGED <<seq, rseq>>

Publishing == {"bulkPubFmap", "bulkRetain", "bulkPubTri", "batchPubFmap"}

TokenOnDisk == \E f \in Files : disk[f] = Tok

Init ==
    /\ disk = InitDisk
    /\ cstore = Empty /\ cstoreS = Empty
    /\ tri = Empty /\ triS = Empty
    /\ fmap = {} /\ fmapS = {}
    /\ ready = FALSE /\ watching = FALSE /\ pending = {} /\ reindexReq = FALSE
    /\ wpc = "start" /\ boot = TRUE /\ todo = {}
    /\ parsed = Empty /\ applied = Empty
    /\ committed = Empty /\ prev = Empty
    /\ seq = 0
    /\ rseq = [r \in Readers |-> 0]
    /\ rpc = [r \in Readers |-> "idle"]
    /\ rsnap = [r \in Readers |-> {}]
    /\ rcand = [r \in Readers |-> {}]
    /\ rres = [r \in Readers |-> {}]
    /\ rseen = [r \in Readers |-> {}]
    /\ rtok = [r \in Readers |-> FALSE]
    /\ edits = 0 /\ crashes = 0 /\ reindexes = 0

\* A whole generation g becomes the committed one; every query in flight
\* has now overlapped it.
Commit(g) ==
    /\ prev' = committed
    /\ committed' = g
    /\ rseen' = [r \in Readers |->
                   IF rpc[r] \in {"cand", "verify"} THEN rseen[r] \cup {g}
                   ELSE rseen[r]]

NoCommit == UNCHANGED <<committed, prev, rseen>>

-----------------------------------------------------------------------------
(* The environment: a person or tool edits files; an agent asks for a      *)
(* reindex; the server crashes or is shut down.                             *)

Edit(f, v) ==
    /\ edits < MaxEdits
    /\ v # disk[f]
    /\ disk' = [disk EXCEPT ![f] = v]
    /\ pending' = IF watching THEN pending \cup {f} ELSE pending
    /\ edits' = edits + 1
    /\ UNCHANGED <<cstore, cstoreS, tri, triS, fmap, fmapS, ready, watching,
                   reindexReq, wpc, boot, todo, parsed, applied, committed,
                   prev, seq, crashes, reindexes>>
    /\ UNCHANGED readerVars

RequestReindex ==
    /\ ready /\ ~reindexReq /\ reindexes < MaxReindex
    /\ reindexReq' = TRUE
    /\ reindexes' = reindexes + 1
    /\ UNCHANGED <<disk, cstore, cstoreS, tri, triS, fmap, fmapS, ready,
                   watching, pending, wpc, boot, todo, parsed, applied,
                   committed, prev, seq, edits, crashes>>
    /\ UNCHANGED readerVars

\* The process dies at any step. Memory is gone; the next server starts
\* from nothing and indexes the disk.
Crash ==
    /\ crashes < MaxCrashes
    /\ crashes' = crashes + 1
    /\ cstore' = Empty /\ cstoreS' = Empty /\ tri' = Empty /\ triS' = Empty
    /\ fmap' = {} /\ fmapS' = {}
    /\ ready' = FALSE /\ watching' = FALSE /\ pending' = {}
    /\ reindexReq' = FALSE
    /\ wpc' = "start" /\ boot' = TRUE /\ todo' = {}
    /\ parsed' = Empty /\ applied' = Empty
    /\ committed' = Empty /\ prev' = Empty
    /\ seq' = 0 /\ rseq' = [r \in Readers |-> 0]
    /\ rpc' = [r \in Readers |-> "idle"]
    /\ rsnap' = [r \in Readers |-> {}]
    /\ rcand' = [r \in Readers |-> {}]
    /\ rres' = [r \in Readers |-> {}]
    /\ rseen' = [r \in Readers |-> {}]
    /\ rtok' = [r \in Readers |-> FALSE]
    /\ UNCHANGED <<disk, edits, reindexes>>

-----------------------------------------------------------------------------
(* The writer: Bulk (index_directory)                                      *)

BulkBegin ==
    /\ \/ wpc = "start"
       \/ wpc = "idle" /\ reindexReq
    /\ boot' = (wpc = "start")
    /\ reindexReq' = IF wpc = "idle" THEN FALSE ELSE reindexReq
    \* As built, the watcher starts after this run publishes.
    /\ watching' = IF wpc = "start" /\ WatchBeforeScan THEN TRUE ELSE watching
    /\ triS' = tri /\ fmapS' = fmap /\ cstoreS' = cstore
    /\ todo' = Files
    /\ parsed' = Empty
    /\ wpc' = "bulkScan"
    /\ UNCHANGED <<disk, cstore, tri, fmap, ready, pending, applied, edits,
                   crashes, reindexes>>
    /\ NoCommit /\ NoSeq /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok>>

\* The scanner reads one file. Its bytes enter the content store now: as
\* built that store is published at once; with OneGeneration it is staged.
BulkScan ==
    /\ wpc = "bulkScan" /\ todo # {}
    /\ \E f \in todo :
         LET v == disk[f] IN
         /\ parsed' = [parsed EXCEPT ![f] = v]
         /\ todo' = todo \ {f}
         /\ IF v = Absent
              THEN UNCHANGED <<cstore, cstoreS>>
              ELSE IF StagedContent
                     THEN /\ cstoreS' = [cstoreS EXCEPT ![f] = v]
                          /\ UNCHANGED cstore
                     ELSE /\ cstore' = [cstore EXCEPT ![f] = v]
                          /\ UNCHANGED cstoreS
    /\ UNCHANGED <<disk, tri, triS, fmap, fmapS, ready, watching, pending,
                   reindexReq, wpc, boot, applied, edits, crashes, reindexes>>
    /\ NoCommit /\ NoSeq /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok>>

\* Integrate: the staged stores take the parse results.
BulkIntegrate ==
    /\ wpc = "bulkScan" /\ todo = {}
    /\ triS' = parsed
    /\ fmapS' = {f \in Files : parsed[f] # Absent}
    /\ wpc' = IF OneGeneration THEN "bulkPubAll" ELSE "bulkPubFmap"
    /\ UNCHANGED <<disk, cstore, cstoreS, tri, fmap, ready, watching, pending,
                   reindexReq, boot, todo, parsed, applied, edits, crashes,
                   reindexes>>
    /\ NoCommit /\ NoSeq /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok>>

\* After a startup run publishes: the server is ready and, as built, the
\* watcher starts now.
AfterBulk ==
    /\ ready' = TRUE
    /\ watching' = IF boot THEN TRUE ELSE watching
    /\ wpc' = "idle"

\* As built, step 1 of 3: publish_snapshot(new file map). The generation
\* becomes visible here.
\* With RetryReads it opens the commit (seq odd), the content the run
\* loaded becomes what the new file map reaches, and the prune of what left
\* the map follows the commit (no separate retain step here).
BulkPubFmap ==
    /\ wpc = "bulkPubFmap"
    /\ fmap' = fmapS
    /\ IF RetryReads
         THEN /\ cstore' = [f \in Files |-> IF f \in fmapS THEN cstoreS[f] ELSE Absent]
              /\ wpc' = "bulkPubTri"
              /\ seq' = seq + 1
         ELSE /\ wpc' = "bulkRetain"
              /\ UNCHANGED <<cstore, seq>>
    /\ Commit(parsed)
    /\ UNCHANGED <<disk, cstoreS, tri, triS, fmapS, ready, watching,
                   pending, reindexReq, boot, todo, parsed, applied, edits,
                   crashes, reindexes>>
    /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok, rseq>>

\* Step 2 of 3: FileContentStore::retain_only drops what left the map.
BulkRetain ==
    /\ wpc = "bulkRetain"
    /\ cstore' = [f \in Files |-> IF f \in fmapS THEN cstore[f] ELSE Absent]
    /\ wpc' = "bulkPubTri"
    /\ UNCHANGED <<disk, cstoreS, tri, triS, fmap, fmapS, ready, watching,
                   pending, reindexReq, boot, todo, parsed, applied, edits,
                   crashes, reindexes>>
    /\ NoCommit /\ NoSeq /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok>>

\* Step 3 of 3: set_bulk_indexing(false) publishes the staged stores.
BulkPubTri ==
    /\ wpc = "bulkPubTri"
    /\ tri' = triS
    /\ AfterBulk
    /\ seq' = IF RetryReads THEN seq + 1 ELSE seq
    /\ UNCHANGED <<disk, cstore, cstoreS, triS, fmap, fmapS, pending,
                   reindexReq, boot, todo, parsed, applied, edits, crashes,
                   reindexes>>
    /\ NoCommit /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok, rseq>>

\* With OneGeneration: one pointer swap publishes every store.
BulkPubAll ==
    /\ wpc = "bulkPubAll"
    /\ fmap' = fmapS
    /\ tri' = triS
    /\ cstore' = [f \in Files |-> IF f \in fmapS THEN cstoreS[f] ELSE Absent]
    /\ AfterBulk
    /\ Commit(parsed)
    /\ UNCHANGED <<disk, cstoreS, triS, fmapS, pending, reindexReq, boot, todo,
                   parsed, applied, edits, crashes, reindexes>>
    /\ NoSeq /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok>>

-----------------------------------------------------------------------------
(* The writer: Batch (WatchPipeline::on_rebuild -> apply_file_changes)     *)

\* The debouncer fires: the queued paths are taken as one batch.
BatchBegin ==
    /\ wpc = "idle" /\ ~reindexReq /\ watching /\ pending # {}
    /\ todo' = pending
    /\ pending' = {}
    /\ triS' = tri /\ fmapS' = fmap /\ cstoreS' = cstore
    /\ applied' = committed
    /\ wpc' = "batchApply"
    /\ UNCHANGED <<disk, cstore, tri, fmap, ready, watching, reindexReq, boot,
                   parsed, edits, crashes, reindexes>>
    /\ NoCommit /\ NoSeq /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok>>

\* One path of the batch. A gone path is removed; a new one is indexed; an
\* indexed one whose bytes equal the content store's is left alone, else it
\* is re-read. The content store write is live as built, staged with
\* OneGeneration.
BatchApply ==
    /\ wpc = "batchApply" /\ todo # {}
    /\ \E f \in todo :
         LET v    == disk[f]
             base == IF StagedContent THEN cstoreS ELSE cstore
             skip == f \in fmapS /\ v # Absent /\ v = base[f]
             nc   == IF skip THEN base ELSE [base EXCEPT ![f] = v]
         IN
         /\ todo' = todo \ {f}
         /\ applied' = [applied EXCEPT ![f] = v]
         /\ IF skip
              THEN UNCHANGED <<triS, fmapS>>
              ELSE /\ triS' = [triS EXCEPT ![f] = v]
                   /\ fmapS' = IF v = Absent THEN fmapS \ {f}
                               ELSE fmapS \cup {f}
         /\ IF StagedContent
              THEN /\ cstoreS' = nc /\ UNCHANGED cstore
              ELSE /\ cstore' = nc /\ UNCHANGED cstoreS
    /\ UNCHANGED <<disk, tri, fmap, ready, watching, pending, reindexReq, wpc,
                   boot, parsed, edits, crashes, reindexes>>
    /\ NoCommit /\ NoSeq /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok>>

\* As built, step 1 of 2: close the staging window (sub-indexes publish).
BatchPubTri ==
    /\ wpc = "batchApply" /\ todo = {} /\ ~OneGeneration
    /\ tri' = triS
    /\ wpc' = "batchPubFmap"
    /\ seq' = IF RetryReads THEN seq + 1 ELSE seq
    /\ Commit(applied)
    /\ UNCHANGED <<disk, cstore, cstoreS, triS, fmap, fmapS, ready, watching,
                   pending, reindexReq, boot, todo, parsed, applied, edits,
                   crashes, reindexes>>
    /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok, rseq>>

\* Step 2 of 2: publish_snapshot(file map).
\* With RetryReads the batch's content becomes what the new file map
\* reaches, and the commit closes.
BatchPubFmap ==
    /\ wpc = "batchPubFmap"
    /\ fmap' = fmapS
    /\ wpc' = "idle"
    /\ IF RetryReads
         THEN /\ cstore' = cstoreS /\ seq' = seq + 1
         ELSE UNCHANGED <<cstore, seq>>
    /\ UNCHANGED <<disk, cstoreS, tri, triS, fmapS, ready, watching,
                   pending, reindexReq, boot, todo, parsed, applied, edits,
                   crashes, reindexes>>
    /\ NoCommit /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok, rseq>>

\* With OneGeneration: one swap.
BatchPubAll ==
    /\ wpc = "batchApply" /\ todo = {} /\ OneGeneration
    /\ tri' = triS /\ fmap' = fmapS /\ cstore' = cstoreS
    /\ wpc' = "idle"
    /\ Commit(applied)
    /\ UNCHANGED <<disk, cstoreS, triS, fmapS, ready, watching, pending,
                   reindexReq, boot, todo, parsed, applied, edits, crashes,
                   reindexes>>
    /\ NoSeq /\ UNCHANGED <<rpc, rsnap, rcand, rres, rtok>>

-----------------------------------------------------------------------------
(* Queries: several clients of one server, lock-free readers.              *)

\* The query pins the file snapshot. Every generation that could be the
\* "current" one at this instant counts as seen: the committed one, and the
\* one before it while a publish sequence is still in progress.
\* With RetryReads a query does not start while a commit publishes
\* (read_one_generation yields until publish_seq_ is even) and remembers
\* the sequence number it started at.
QueryBegin(r) ==
    /\ ready /\ rpc[r] = "idle"
    /\ RetryReads => seq % 2 = 0
    /\ rseq' = [rseq EXCEPT ![r] = seq]
    /\ rseen' = [rseen EXCEPT ![r] =
                   IF wpc \in Publishing THEN {prev, committed} ELSE {committed}]
    /\ rtok' = [rtok EXCEPT ![r] = TokenOnDisk]
    /\ IF OneGeneration
         \* One pinned generation: every store is read from it.
         THEN /\ rres' = [rres EXCEPT ![r] =
                            {f \in fmap : tri[f] = Tok /\ cstore[f] = Tok}]
              /\ rpc' = [rpc EXCEPT ![r] = "done"]
              /\ UNCHANGED <<rsnap, rcand>>
         ELSE /\ rsnap' = [rsnap EXCEPT ![r] = fmap]
              /\ rpc' = [rpc EXCEPT ![r] = "cand"]
              /\ UNCHANGED <<rcand, rres>>
    /\ UNCHANGED <<disk, cstore, cstoreS, tri, triS, fmap, fmapS, ready,
                   watching, pending, reindexReq, wpc, boot, todo, parsed,
                   applied, committed, prev, seq, edits, crashes, reindexes>>

\* find_candidate_files: the trigram/postings narrowing.
QueryCandidates(r) ==
    /\ rpc[r] = "cand"
    /\ rcand' = [rcand EXCEPT ![r] = {f \in rsnap[r] : tri[f] = Tok}]
    /\ rpc' = [rpc EXCEPT ![r] = "verify"]
    /\ UNCHANGED <<disk, cstore, cstoreS, tri, triS, fmap, fmapS, ready,
                   watching, pending, reindexReq, wpc, boot, todo, parsed,
                   applied, committed, prev, seq, edits, crashes, reindexes>>
    /\ UNCHANGED <<rsnap, rres, rseen, rtok, rseq>>

\* The content check on every candidate. With RetryReads a query whose
\* sequence number moved since it began discards its answer and starts
\* again (back to idle; QueryBegin is the retry).
QueryVerify(r) ==
    /\ rpc[r] = "verify"
    /\ rres' = [rres EXCEPT ![r] = {f \in rcand[r] : cstore[f] = Tok}]
    /\ rpc' = [rpc EXCEPT ![r] =
                  IF RetryReads /\ seq # rseq[r] THEN "idle" ELSE "done"]
    /\ UNCHANGED <<disk, cstore, cstoreS, tri, triS, fmap, fmapS, ready,
                   watching, pending, reindexReq, wpc, boot, todo, parsed,
                   applied, committed, prev, seq, edits, crashes, reindexes>>
    /\ UNCHANGED <<rsnap, rcand, rseen, rtok, rseq>>

QueryEnd(r) ==
    /\ rpc[r] = "done"
    /\ rpc' = [rpc EXCEPT ![r] = "idle"]
    /\ UNCHANGED <<disk, cstore, cstoreS, tri, triS, fmap, fmapS, ready,
                   watching, pending, reindexReq, wpc, boot, todo, parsed,
                   applied, committed, prev, seq, edits, crashes, reindexes>>
    /\ UNCHANGED <<rsnap, rcand, rres, rseen, rtok, rseq>>

-----------------------------------------------------------------------------

Next ==
    \/ \E f \in Files, v \in Vals : Edit(f, v)
    \/ RequestReindex
    \/ Crash
    \/ BulkBegin \/ BulkScan \/ BulkIntegrate
    \/ BulkPubFmap \/ BulkRetain \/ BulkPubTri \/ BulkPubAll
    \/ BatchBegin \/ BatchApply \/ BatchPubTri \/ BatchPubFmap \/ BatchPubAll
    \/ \E r \in Readers :
         QueryBegin(r) \/ QueryCandidates(r) \/ QueryVerify(r) \/ QueryEnd(r)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
(* Invariants                                                              *)

TypeOK ==
    /\ disk \in [Files -> Vals] /\ cstore \in [Files -> Vals]
    /\ tri \in [Files -> Vals] /\ fmap \subseteq Files
    /\ pending \subseteq Files /\ todo \subseteq Files

\* 1. A query never sees a half-applied update: what it returns is what
\*    one whole generation, current at some instant of the query, answers.
QueryReadsOneGeneration ==
    \A r \in Readers :
        rpc[r] = "done" => \E g \in rseen[r] : rres[r] = Ans(g)

\* 1'. The symptom a person sees when (1) fails: a token that is on disk
\*     for the whole query, and in every generation the query overlapped,
\*     is reported absent from every file.
TokenNeverVanishes ==
    \A r \in Readers :
        ( /\ rpc[r] = "done" /\ rtok[r] /\ TokenOnDisk
          /\ \A g \in rseen[r] : Ans(g) # {} )
        => rres[r] # {}

\* The writer has nothing left to do: no batch, no reindex, no run.
Quiescent ==
    /\ ready /\ wpc = "idle" /\ pending = {} /\ ~reindexReq

\* 2. An update is never lost, and 3. a server stopped mid-update leaves a
\*    state the next one recovers: once the writer is quiescent, every store
\*    agrees with the disk.
IndexMatchesDiskWhenQuiescent ==
    Quiescent =>
        \A f \in Files :
            /\ (f \in fmap) = (disk[f] # Absent)
            /\ disk[f] # Absent => tri[f] = disk[f] /\ cstore[f] = disk[f]

=============================================================================
