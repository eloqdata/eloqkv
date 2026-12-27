# 05 — Namespace Isolation and Lifecycle

EloqKV namespaces provide token-authenticated key-space isolation without
creating a table per tenant. Namespace metadata is transactional engine data;
tenant values share one table and are isolated by a physical key prefix.

## Data model

The implicit `default` namespace keeps the ordinary per-database
`data_table_<n>` layout. Every non-default namespace uses the shared
`ns_data_0` table and has one logical database; `SELECT` is rejected after a
client enters such a namespace.

Namespace metadata lives in the prebuilt `__ns_0` table. It records the
relationships among namespace name, bearer token, numeric id, and current
epoch, plus durable garbage-collection markers. Metadata changes use normal
Data Substrate transactions, so creation, token rotation, deletion, and epoch
changes have the engine's atomicity and durability.

A tenant data prefix is derived from the encoded namespace id and epoch:

```text
encoded_namespace_id ":" encoded_epoch ":" user_key
```

The base-255 encoding excludes the delimiter, making the two components
unambiguous. Prefixes have a computable exclusive upper bound, which lets scan
and garbage-collection operations stay inside one namespace range.

## Request scoping

`AUTH` first attempts to resolve the supplied password as a namespace token.
On success, the connection stores the namespace metadata object and its current
prefix. The administrative password continues to authenticate the default
namespace.

All connections of a namespace share its metadata object, which carries the
current epoch and whether the token has been revoked. Before each command,
`DispatchCommand` rebuilds the prefix if the epoch has moved. If the token was
replaced or the namespace deleted, it ends the connection's login: queued
commands are dropped, an open transaction is aborted, and the client gets
`NOAUTH` until it logs in again. A connection never falls back to the default
namespace, which belongs to the administrator.

The connection is the only place that knows the prefix (`ns_id`, empty in the
default namespace), and it is passed on explicitly:

- The parser of a command with one key returns the key as a view of the client's
  argument. `ExecuteCommand` builds the physical key from the connection's
  prefix and that view.
- The parser of a command with several keys takes the prefix, because the
  command owns its keys.
- `MULTI` builds the keys when it queues a command.
- A script runs on a connection of its own, which takes over the namespace of
  the calling connection for each call.

`EloqKey(ns_prefix, user_key)` is the only way to make a key from a user's key,
so code that does not say which namespace it means does not compile. Without a
prefix the key is a view, so the client's argument must outlive it; with one the
key owns its bytes. The prefix is part of the physical key from then on, so
queued commands, blocking requests, remote forwarding, and transaction retries
keep their scope. Internal paths that already hold physical or metadata keys use
`EloqKey::Raw`.

`RedisTableName(ctx)` selects `ns_data_0` whenever the connection has a prefix.
SCAN, KEYS, and DBSIZE additionally use prefix-bounded ranges, in which a prefix
may contain bytes that are special in a pattern (`ComposeNamespacePattern`).
Replies that name a key (SCAN, KEYS, LMPOP, BLMPOP, BLPOP, BRPOP, ZMPOP) are
given without the prefix.

## Namespace lifecycle

Namespace management is available only to an authenticated default-namespace
administrator when a server password is configured, and it is disabled in
cluster mode.

- **Create:** allocate an id, generate a token, initialize the epoch, and write
  all lookup directions in one transaction.
- **Authenticate/use:** resolve the token through the manager's RCU cache,
  falling back to transactional metadata reads, then bind the connection.
- **Refresh:** replace the bearer token while retaining namespace id and epoch;
  mark the cached binding of the replaced token as revoked, which ends the login
  of the connections that use it, and of no others.
- **Delete:** atomically remove the live metadata and write a GC marker for the
  current physical prefix. Data becomes unreachable at commit without waiting
  for physical deletion, and open connections lose their login.
- **Flush:** increment the stored epoch and write a GC marker for the prior
  prefix in one transaction, then raise the cached epoch. Both `FLUSHDB` and
  `FLUSHALL` take this path inside a non-default namespace, making the logical
  flush independent of namespace size.

The id keeps data keys independent of a renameable/display name, while the
epoch makes logical invalidation an atomic metadata operation. Space
reclamation is intentionally asynchronous.

## Garbage collection

One `NamespaceGc` bthread is started with the Redis service and stopped before
the engine shuts down. It scans `__ns_0` for durable GC markers, derives the
dead prefix, and repeatedly scans and deletes matching keys from `ns_data_0`
through normal engine transactions. It removes the marker only after a scan
finds the prefix empty.

The marker is committed in the same transaction that deletes metadata or
advances the epoch. A crash therefore leaves either the old namespace visible
or a durable cleanup obligation. Range deletion is idempotent, and restart
rediscovers unfinished work. Using engine transactions for cleanup ensures the
deletions reach WAL/checkpoint/store paths like ordinary writes.

## Security and consistency boundaries

- Namespace tokens are bearer credentials; possession is sufficient to enter
  the namespace. Administrative operations require the configured server
  password in the default namespace.
- Isolation depends on passing the connection's own prefix wherever a key is
  built from a user's key, and on using raw-key construction only for
  already-scoped internal data.
- A flush or delete changes reachability at metadata commit. Old physical keys
  may remain until GC completes but cannot be addressed through the new epoch
  or a removed token.
- Per-command metadata refresh makes an epoch change visible to existing
  connections without rebinding them manually.
- On the server that runs a flush, the cached epoch is up to date when the flush
  replies. A login caches the epoch before its read transaction releases the
  lock on it, so a flush commits either before that read or after the entry
  exists. A cached epoch only rises.
- Every server has a cache of its own. A flush, token refresh, or deletion on
  one server does not update the caches of others. A flush therefore reads the
  token again in its own transaction. If it was replaced or deleted, the flush
  fails and the connections with that token have to log in again.
- When a server finds that the token of a connection is no longer valid, the
  connection has to log in again. A refresh or deletion ends the logins on the
  server that runs it, including those with a token that was already replaced
  through another server.
- The GC service must stop before Data Substrate because it may have outstanding
  engine requests.

## Source map

| Claim | Repository source |
|---|---|
| Namespace tables and per-command binding refresh | `src/redis_service.cpp`, `include/redis_service.h` |
| Prefix format, delimiter-safe encoding, and patterns | `include/namespace/prefix.h`, `include/namespace/context.h`, `src/b255.cpp` |
| Physical keys from a prefix and a user's key, and raw keys | `include/eloqkv_key.h` |
| A script's connection | `src/lua_interpreter.cpp` |
| Token authentication and namespace command policy | `src/redis_command.cpp`, `include/redis_command.h`, `src/namespace/token.cpp` |
| Metadata cache ownership and invalidation | `include/namespace/manager.h`, `src/namespace/manager.cpp`, `include/rcu.h` |
| Transactional metadata create/refresh/delete operations and GC markers | `include/namespace/storage.h`, `src/namespace/storage.cpp` |
| Epoch-based namespace flush | `src/redis_service.cpp` |
| Prefix-bounded SCAN/KEYS/DBSIZE behavior | `src/redis_service.cpp`, `src/redis_command.cpp`, `include/namespace/prefix.h` |
| GC lifecycle, repeated range cleanup, and marker deletion | `include/namespace/gc.h`, `src/namespace/gc.cpp` |
