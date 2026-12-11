# Atomic request and timer snapshots

Pinboard MCP can use the optional tables defined in mcp_tables.sql. They are
aliases of the existing request and timertag virtual tables with additional
columns. Existing tables and their columns remain unchanged.

Each request exposes the collector instance and request generation. Each timer
tag row exposes the same identity, its server and hostname, timer values,
CPU times, tag name and tag count. These fields are copied while holding the
collector lock. A consumer can verify each returned timer tag against the
request identity and recheck that the request still exists after the scan.
An expired request or a reused ring slot must be treated as unavailable.

The instance is freshly generated on collector startup. If random bytes are
unavailable, the identity columns return NULL and consumers must disable
snapshot lookup. Generation identifies a request within one collector instance.
A complete timer snapshot contains the expected number of timers and, for each
timer, the reported number of tag rows. The live pools continue to change while
a query scans them, so callers must report partial results when these counts do
not match.

To exercise the contract on a disposable server, create the standard tables
and the optional tables, then run scripts/mcp_snapshot_test.py. The script
accepts MySQL connection options and the UDP port. It emits test traffic and
checks request identities and timer ownership.
