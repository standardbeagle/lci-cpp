# States: freshness-unwatched

Generated from [`freshness-unwatched.kdl`](freshness-unwatched.kdl) by `models/state_pages.py`. Change the model, not this page.

```mermaid
stateDiagram-v2
    %% lci-freshness-unwatched: machine Unwatched
    Absent : Absent
    note right of Absent : not on disk, not in the index
    Current : Current
    note right of Current : the index holds what is on disk
    Stale : Stale
    note right of Stale : the index holds an older version
    Ghost : Ghost
    note right of Ghost : deleted on disk, still in the index
    Unseen : Unseen
    note right of Unseen : on disk, not in the index yet
    [*] --> Absent
    Absent --> Unseen : create by user
    Ghost --> Stale : create by user
    Current --> Stale : edit by user
    Stale --> Stale : edit by user
    Unseen --> Unseen : edit by user
    Current --> Ghost : delete by user
    Stale --> Ghost : delete by user
    Unseen --> Absent : delete by user
    Absent --> Absent : reindex by user
    Current --> Current : reindex by user
    Stale --> Current : reindex by user
    Ghost --> Absent : reindex by user
    Unseen --> Current : reindex by user
    Absent --> Absent : restart by user
    Current --> Current : restart by user
    Stale --> Current : restart by user
    Ghost --> Absent : restart by user
    Unseen --> Current : restart by user
```
