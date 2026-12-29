# States: worktree-lifecycle

Generated from [`worktree-lifecycle.kdl`](worktree-lifecycle.kdl) by `models/state_pages.py`. Change the model, not this page.

```mermaid
stateDiagram-v2
    %% lci-worktree-lifecycle: machine Main
    [*] --> Idle
    Idle --> Served : query-main by user
    Served --> Served : query-main by user
    Idle --> Idle : edit-main by user
    Served --> Served : edit-main by user
    Served --> Idle : shutdown-main by user
    Served --> Idle : crash-alone by host [linked in (Absent, Idle)]
    Served --> Idle : crash-both by host [linked is Served] / linked Served→Idle
```

```mermaid
stateDiagram-v2
    %% lci-worktree-lifecycle: machine Linked
    [*] --> Absent
    Absent --> Idle : add by user
    Idle --> Served : query-linked by user
    Served --> Served : query-linked by user
    Idle --> Idle : edit-linked by user
    Served --> Served : edit-linked by user
    Idle --> Idle : checkout by user
    Served --> Served : checkout by user
    Served --> Idle : shutdown-linked by user
    Idle --> Absent : remove by user
    Served --> Absent : remove by user
    Served --> Idle : crash-linked by host [main is Idle]
```
