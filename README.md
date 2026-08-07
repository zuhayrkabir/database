# database — Relational Database Engine from Scratch

A fully-featured relational database engine written in C with no external dependencies. Built to understand how real databases work internally: from B+ tree storage and write-ahead logging to LRU page caching and concurrent TCP clients.

---

## Features

| Layer | What's implemented |
|---|---|
| **Storage** | B+ tree with leaf ↔ internal node splits; O(log n) insert, lookup, delete |
| **Durability** | Write-ahead log (WAL) with checksummed records; crash recovery on open |
| **Transactions** | `BEGIN` / `COMMIT` / `ROLLBACK`; snapshot isolation via page copy-on-write |
| **Page Cache** | LRU cache (32 pages); pin-count eviction safety during B-tree traversal |
| **Observability** | Timestamped query log (`<db>.log`); `.log` meta command to tail it |
| **Monitoring** | `stats` SQL command with live query counts, row deltas, cache hit rate, uptime |
| **Networking** | TCP server with one-thread-per-client and a global serializing lock |
| **SQL** | `INSERT`, `SELECT`, `DELETE`, `UPDATE` with `WHERE id OP value` filters |

---

## Architecture

```
src/
├── platform.h   OS abstraction — file handles, sockets, mutexes, threads
├── types.h      Shared types — Row, Statement, DbStats, InputBuffer, constants
├── pager.h/.c   Storage engine — Pager, LRU cache, WAL, transactions
├── btree.h/.c   B+ tree — node layout, splits, cursor traversal, serialization
├── sql.h/.c     SQL layer — parser, executor, meta commands, output capture
├── server.h/.c  TCP networking — server (threaded), client, wire protocol
└── main.c       Entry point — dispatches REPL / server / client mode
```

**Dependency order** (each layer only sees layers above it):

```
platform.h → types.h → pager.h → btree.h → sql.h → server.h → main.c
```

### Storage Engine

Pages are 4 KB. The pager memory-maps up to `TABLE_MAX_PAGES = 100` logical slots but only keeps `CACHE_SIZE = 32` in memory at once. When the cache is full, the LRU eviction walks from the least-recently-used end of the doubly-linked list and skips any page whose `pin_count > 0`. Every `get_page` call pins the page; `unpin_all()` clears all pins after each command completes, so eviction can never pull a page out from under an active B-tree traversal.

### B+ Tree

- **Leaf nodes** store up to `LEAF_NODE_MAX_CELLS = 13` `(key, row)` pairs and are linked in a singly-linked list for efficient range scans.
- **Internal nodes** store up to `INTERNAL_NODE_MAX_CELLS = 3` keys (small to exercise splits in tests; set higher for production).
- Splits propagate upward; a new root is created when the root splits.

### Write-Ahead Log

On every page write, a WAL record is appended to `<db>.wal`:

```
[magic "WALDB001"][page_num uint32][page_data 4096 bytes][checksum uint32]
```

On open, the engine replays any valid WAL records into the page file (recovery), then removes the WAL. A `COMMIT` flushes all dirty pages and checkpoints the WAL to disk. `ROLLBACK` restores from the transaction snapshot without touching the WAL.

### Output Capture

In server mode, `db_output()` writes into a global buffer (`g_out_buf`) instead of stdout. After each command, the server copies the buffer to a local stack allocation before releasing the global lock, then sends it to the client over the wire.

---

## Build

### Requirements

- GCC (MinGW on Windows, GCC or Clang on Linux/macOS)
- Python 3 (for the test suite)

### Windows

```sh
gcc src/pager.c src/btree.c src/sql.c src/server.c src/main.c \
    -o database.exe -lws2_32 -Isrc
```

Or with Make (Git Bash / MSYS2):

```sh
make
```

### Linux / macOS

```sh
gcc src/pager.c src/btree.c src/sql.c src/server.c src/main.c \
    -o database -lpthread -Isrc
```

Or:

```sh
make
```

---

## Usage

### Embedded REPL

```sh
./database mydb.db
```

### TCP Server

```sh
./database --server 5432 mydb.db
```

### TCP Client

```sh
./database --client localhost 5432
```

Multiple clients can connect simultaneously; commands are serialized by an internal lock so the database state is always consistent.

---

## SQL Reference

### INSERT

```sql
insert <id> <username> <email>
```

```
db > insert 1 alice alice@example.com
Executed.
```

### SELECT

```sql
select [where id {=|>|<|>=|<=} <value>]
```

```
db > select
(1, alice, alice@example.com)
```

```
db > select where id > 1
(2, bob, bob@example.com)
```

### DELETE

```sql
delete where id {=|>|<|>=|<=} <value>
```

```
db > delete where id = 1
Deleted 1 row(s).
```

### UPDATE

```sql
update set {username=<val>} [email=<val>] where id {=|>|<|>=|<=} <value>
```

```
db > update set username=carol where id = 1
Updated 1 row(s).
```

### Transactions

```sql
begin
-- ... inserts, deletes, updates ...
commit     -- or: rollback
```

Uncommitted changes are automatically rolled back on `.exit`.

### STATS (monitoring)

```sql
stats
```

```
=== Database Statistics ===
  Total queries:   12
  Rows inserted:   3
  Rows deleted:    1
  Rows updated:    0
  Cache hits:      8   (88.9%)
  Cache misses:    1
  Uptime:          4s
```

---

## Meta Commands

| Command | Description |
|---|---|
| `.exit` | Flush, checkpoint WAL, close database |
| `.btree` | Print B+ tree structure (debug) |
| `.constants` | Print node layout constants |
| `.cache` | Print LRU cache statistics |
| `.log` | Print the last 20 lines of the query log |

---

## Testing

```sh
python tests.py
```

60 tests covering:

- INSERT / SELECT / DELETE / UPDATE
- SELECT with WHERE filters
- Data persistence across sessions
- B+ tree leaf and internal node splits (up to 200 rows)
- Transaction commit, rollback, and auto-rollback on crash
- WAL crash recovery and corrupt-WAL rejection
- LRU cache hit/miss/eviction tracking
- Query log file creation and content
- Live stats counters

Expected output:

```
Results: 60/60 passed  — all green!
```

---

## Wire Protocol

Client and server communicate over TCP using length-prefixed messages:

```
[uint32_t length, big-endian][payload bytes]
```

Each client sends one command, receives one response. The server holds a global mutex for the duration of each command so the shared database state is never concurrently modified.

---

## File Layout

```
database.c          Original monolithic implementation (reference)
src/                Modular implementation (build this)
tests.py            Integration test suite
Makefile            Cross-platform build
<db>.wal            Write-ahead log (auto-removed after clean exit)
<db>.log            Timestamped query log (append-only)
```
