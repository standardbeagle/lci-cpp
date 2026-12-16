---------------------------------- MODULE MC ----------------------------------
(* Finite instance of IndexConsistency for TLC. Two files and two clients:  *)
(* file a holds the token, file b does not exist yet. Two edits are enough  *)
(* to move the token from a to b, one crash and one /reindex are allowed.  *)
EXTENDS IndexConsistency

MCFiles    == {"a", "b"}
MCReaders  == {"r1", "r2"}
MCInitDisk == [f \in MCFiles |-> IF f = "a" THEN Tok ELSE Absent]
================================================================================
