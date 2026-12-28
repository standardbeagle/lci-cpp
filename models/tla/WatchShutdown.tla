--------------------------- MODULE WatchShutdown ---------------------------
(* One IndexServer whose engine is published by another thread than the     *)
(* one that shuts it down, as in `lci mcp`: the warmup thread calls         *)
(* set_search_engine -> start_watch_pipeline while the transport thread     *)
(* calls shutdown -> stop_watch_pipeline (src/server/server.cpp).           *)
(*                                                                          *)
(* pipe is the watch_pipeline_ pointer (TRUE: a pipeline exists). Guarded   *)
(* is the design as built: watch_mu_ around every access, and               *)
(* watch_closed_, set by shutdown, refuses a later start. Without it, the   *)
(* design before the fix.                                                   *)
(*                                                                          *)
(* Left out: the start-up indexing thread (joined before the stop), a       *)
(* later start() that opens the path again, and a pipeline that fails to    *)
(* start.                                                                   *)
CONSTANT Guarded

VARIABLES warm, main, pipe, closed, lock
vars == <<warm, main, pipe, closed, lock>>

Free == lock = "none"

Init == /\ warm = "idle"
        /\ main = "idle"
        /\ pipe = FALSE
        /\ closed = FALSE
        /\ lock = "none"

(* start_watch_pipeline: check the pointer, then store the new pipeline. *)
WarmEnter == /\ warm = "idle"
             /\ Guarded => Free
             /\ warm' = "check"
             /\ lock' = IF Guarded THEN "warm" ELSE lock
             /\ UNCHANGED <<main, pipe, closed>>
WarmCheck == /\ warm = "check"
             /\ warm' = IF pipe \/ (Guarded /\ closed) THEN "leave" ELSE "store"
             /\ UNCHANGED <<main, pipe, closed, lock>>
WarmStore == /\ warm = "store"
             /\ pipe' = TRUE
             /\ warm' = "leave"
             /\ UNCHANGED <<main, closed, lock>>
WarmLeave == /\ warm = "leave"
             /\ warm' = "done"
             /\ lock' = IF Guarded THEN "none" ELSE lock
             /\ UNCHANGED <<main, pipe, closed>>

(* shutdown: close the path, then take the pipeline out and destroy it. *)
MainClose == /\ main = "idle"
             /\ Guarded => Free
             /\ closed' = TRUE
             /\ main' = "closed"
             /\ UNCHANGED <<warm, pipe, lock>>
MainEnter == /\ main = "closed"
             /\ Guarded => Free
             /\ main' = "reset"
             /\ lock' = IF Guarded THEN "main" ELSE lock
             /\ UNCHANGED <<warm, pipe, closed>>
MainReset == /\ main = "reset"
             /\ pipe' = FALSE
             /\ main' = "done"
             /\ lock' = IF Guarded THEN "none" ELSE lock
             /\ UNCHANGED <<warm, closed>>

Finished == /\ warm = "done"
            /\ main = "done"
            /\ UNCHANGED vars

Next == \/ WarmEnter \/ WarmCheck \/ WarmStore \/ WarmLeave
        \/ MainClose \/ MainEnter \/ MainReset
        \/ Finished

Spec == Init /\ [][Next]_vars

(* The two threads never touch the pointer at the same time. *)
NoDataRace == ~(warm \in {"check", "store"} /\ main = "reset")
(* Once shutdown has returned, no watcher runs and none can appear. *)
NoWatcherAfterShutdown == main = "done" => ~pipe
=============================================================================
