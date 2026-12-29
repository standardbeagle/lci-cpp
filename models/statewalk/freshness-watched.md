# States: freshness-watched

Generated from [`freshness-watched.kdl`](freshness-watched.kdl) by `models/state_pages.py`. Change the model, not this page.

```mermaid
stateDiagram-v2
    %% lci-freshness-watched: machine Watched
    Absent : Absent
    note right of Absent : not on disk, not in the index
    Current : Current
    note right of Current : the index holds what is on disk
    Stale : Stale
    note right of Stale : never reached with watch on  the index holds an older version
    Ghost : Ghost
    note right of Ghost : never reached with watch on  deleted, still indexed
    Unseen : Unseen
    note right of Unseen : never reached with watch on  on disk, not indexed
    [*] --> Absent
    Absent --> Current : create by user
    Current --> Current : edit by user
    Current --> Absent : delete by user
    Absent --> Absent : reindex by user
    Current --> Current : reindex by user
    Absent --> Absent : restart by user
    Current --> Current : restart by user
```
