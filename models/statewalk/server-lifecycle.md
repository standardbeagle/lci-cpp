# States: server-lifecycle

Generated from [`server-lifecycle.kdl`](server-lifecycle.kdl) by `models/state_pages.py`. Change the model, not this page.

```mermaid
stateDiagram-v2
    %% lci-server-lifecycle: machine Server
    Stopped : Stopped
    note right of Stopped : no server serves the root
    Indexing1 : Indexing1
    note right of Indexing1 : build 1 listens, its index is not built yet
    Ready1 : Ready1
    note right of Ready1 : build 1 serves a built index
    Ready2 : Ready2
    note right of Ready2 : build 2 serves a built index
    [*] --> Stopped
    Stopped --> Ready1 : query1 by user
    Indexing1 --> Ready1 : query1 by user
    Ready1 --> Ready1 : query1 by user
    Ready2 --> Ready1 : query1 by user
    Stopped --> Ready2 : query2 by user
    Indexing1 --> Ready2 : query2 by user
    Ready1 --> Ready2 : query2 by user
    Ready2 --> Ready2 : query2 by user
    Stopped --> Indexing1 : serve by user
    Indexing1 --> Stopped : shutdown by user
    Ready1 --> Stopped : shutdown by user
    Ready2 --> Stopped : shutdown by user
    Indexing1 --> Ready1 : indexed by host
    Indexing1 --> Stopped : crash by host
    Ready1 --> Stopped : crash by host
    Ready2 --> Stopped : crash by host
    Ready1 --> Stopped : idle by host
    Ready2 --> Stopped : idle by host
```
