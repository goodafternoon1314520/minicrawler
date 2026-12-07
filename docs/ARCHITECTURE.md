# Architecture

## Threads (per process)

| Thread | Owns | Never does |
|---|---|---|
| event loop (main) | epoll, all sockets, HTML parsing, the robots/rate-limiter Redis connection | MySQL calls, queue operations |
| storage worker | MySQL connection, queue connection (Redis or MySQL) | touching sockets |

The two talk through a mutex-protected command queue (event loop → worker) and a prefetch
queue plus an `eventfd` wake-up (worker → event loop). Because each connection has exactly one
owner thread, the database objects need no locks. Commands are FIFO, which keeps the order
"save page → enqueue links → mark complete" that makes crashes safe.

## Task lifecycle (at-least-once)

    push ─(Lua: SADD seen, then LPUSH)─► pending ─RPOPLPUSH─► proc:<worker> ─(Lua: LREM + INCR)─► done / failed
                                            ▲                       │ failure worth retrying
                                            └─(Lua: ZREM+LPUSH)─ delayed ◄─(Lua: LREM + ZADD)─┘

A task is always in exactly one list. A crash can make a task run twice, never zero times;
page upserts and the `seen` set make the repeat harmless. A worker whose heartbeat key expired
has its `proc:<id>` list moved back to `pending` by any other worker.

## Per-request pipeline (event loop)

1. robots.txt for the host known? If not, fetch it (shared cache in Redis) and keep the task waiting.
2. Path disallowed → skip without a request.
3. Per-host in-flight limit and local interval.
4. Global token bucket (Lua on Redis; Redis `TIME` is the only clock). Not granted → remember "not before".
5. Send request. Redirect targets re-enter the queue as new tasks (so steps 1–4 apply to them too).
6. Classify the outcome: success / retryable failure / permanent failure.

Order matters: tasks that can't be sent must not hold a concurrency slot, and a token must not
be spent when the request can't start.

## Redis keys (`<ns>` defaults to `mc`)

| Key | Type | Content |
|---|---|---|
| `<ns>:seen` | SET | `sha1(url)` of every URL ever enqueued or marked seen |
| `<ns>:pending` | LIST | `"depth/attempt url"` (old `"depth url"` still parses) |
| `<ns>:proc:<worker>` | LIST | tasks currently held by a worker |
| `<ns>:delayed` | ZSET | retry tasks, score = due time in Redis ms |
| `<ns>:workers` / `<ns>:hb:<worker>` | SET / STRING+TTL | registered workers / liveness |
| `<ns>:n_done`, `<ns>:n_failed`, `<ns>:errors` | STRING, STRING, HASH | counters; url → last error |
| `<ns>:robots:<host:port>` | STRING+TTL | `A` allow-all / `D` disallow-all / `T`+file body |
| `<ns>:rl:<host:port>` | HASH+TTL | token bucket state (`tokens`, `ts`) |

## MySQL tables

- `crawl_tasks(url_hash BINARY(16) UNIQUE, url, depth, status, last_error, ...)`, index `(status, id)`.
- `pages(url_hash BINARY(16) UNIQUE, url, depth, status_code, content_type, body_size, body MEDIUMBLOB, fetched_at)`.

URLs are `ascii`, bodies are raw bytes; the unique key is a hash because a 2 KB URL doesn't fit
an InnoDB index. All statements are prepared (no string concatenation of untrusted data).

## Failure policy

| Outcome | Action |
|---|---|
| timeout, connection refused/reset, truncated response | retry with backoff |
| 408 425 429 500 502 503 504 | retry; honor `Retry-After`; 429/503 also back off the whole host |
| other 4xx, 3xx without target | final, counted as a successful exchange |
| NXDOMAIN, `response too large`, non-http scheme | final failure |
| robots.txt 4xx | allow all (24 h) |
| robots.txt 5xx / unreachable | disallow all (5 min) |
| limiter or Redis errors | fail closed (wait), never fail open |

## TLS

Connection state machine: connecting → (https only) handshaking → sending → receiving.
OpenSSL tells us which direction it is waiting for (`WANT_READ` / `WANT_WRITE`), and the epoll
interest set follows that, not what we would like to do next. After every `SSL_read` we keep reading
while `SSL_pending() > 0`, because decrypted bytes can sit inside OpenSSL while the socket is empty
and epoll will never wake us for them. A server that closes without `close_notify` is treated as end
of response (`SSL_OP_IGNORE_UNEXPECTED_EOF`); truncation is detected by the HTTP layer
(`Content-Length` / chunked framing). Certificate problems are permanent failures and are never retried.

## Content pipeline

`MysqlDocumentSink` is a `PageSink`, so it runs on the storage thread: charset detection →
iconv to UTF-8 (invalid bytes → U+FFFD, output is always valid UTF-8) → tag-based text extraction
(script/style/nav/footer/aside removed, entities decoded, whitespace collapsed) → SHA-256 of the
text (exact duplicates) and a 64-bit simhash over 4-character shingles (near duplicates).
`documents(url_hash UNIQUE, title, body_text, charset, content_hash BINARY(32), simhash BINARY(8))`.
Raw bytes stay in `pages` if `--mysql` is also given; `TeeSink` feeds both.

## Search

`Index` is built in one thread (`add`) and is read-only afterwards, so `search()` is safe to call from many
threads. Terms: ASCII words lower-cased, CJK as overlapping character bigrams, long tokens dropped.
Ranking: BM25 (k1=1.2, b=0.75), title terms weighted x3, IDF = ln(1 + (N-df+0.5)/(df+0.5)). AND intersects
posting lists starting from the shortest one (binary search with monotonic cursors); OR accumulates scores in a
hash map. Top-k uses a min-heap. File format: magic, version, doc table, term table with delta+varint postings,
FNV-1a checksum; the loader validates every count, range, ordering and the doc-length/postings invariant, and
allocates nothing based on unchecked numbers. `save()` writes a temp file and renames it.

## Search server

Event loop thread owns all connections (reading → working → writing → lingering). `/health`, `/stats` and the
demo page are answered inline; `/search` goes to a bounded job queue (full → 503 + Retry-After) served by N worker
threads, each with its own `TextSource` (own MySQL connection). Workers hand finished responses back through a
queue + eventfd; completions are keyed by connection id, never by fd (an fd number can be reused by another
connection while a job is running). Every request takes a `shared_ptr<const Index>` snapshot at the start, so a
reload (separate thread; SIGHUP → `request_reload()`) swaps the pointer without disturbing running queries.
Signals are blocked in every thread and received by one dedicated sigtimedwait thread. After a response is
written the server `shutdown(SHUT_WR)`s and drains what the client still sends (up to 64 KB / 1 s) before closing,
so early error replies (414/431) are not destroyed by a TCP RST. On fd exhaustion a spare fd is released to accept
and drop one connection instead of spinning on a readable listen socket.

### Positions, phrases, proximity

Every posting stores token positions (delta+varint, index format v2). A position is the tokenizer's layout, not
a byte offset: consecutive words are adjacent, overlapping CJK bigrams inside one run are adjacent, and a CJK run
is followed by a one-slot gap. So `"东京都"` (one run) matches the bigrams 东京+京都 but `东京 京都` (two runs) does
not. Title tokens come first; the body starts `kFieldGap` (128) positions after the title, so phrases and
proximity never straddle the fields.

A phrase = intersect the posting lists of its tokens, then verify the offsets with binary search in the position
lists. The result is a virtual posting list (tf = weighted occurrences, title x3) that goes through the same
BM25 / AND / OR code as a plain term. Proximity: for a document containing >= 2 bare query terms, bonus =
0.3 * sum(idf) / (1 + extra), where extra = (smallest window covering one occurrence of each term) - (number of
terms); it is computed for every candidate, so top-k stays an exact prefix of the full ranking.

The loader validates positions too (counts, ranges, strict ordering, and tf == positions + 2 * title positions).
Version-1 files load without positions: phrase queries degrade to AND of their words and the response carries a
warning; saving such an index writes version 1 again.

### Positions, phrases, proximity

Every posting stores token positions (delta+varint, index format v2). A position is the tokenizer's layout, not
a byte offset: consecutive words are adjacent, overlapping CJK bigrams inside one run are adjacent, and a CJK run
is followed by a one-slot gap. So `"东京都"` (one run) matches the bigrams 东京+京都 but `东京 京都` (two runs) does
not. Title tokens come first; the body starts `kFieldGap` (128) positions after the title, so phrases and
proximity never straddle the fields.

A phrase = intersect the posting lists of its tokens, then verify the offsets with binary search in the position
lists. The result is a virtual posting list (tf = weighted occurrences, title x3) that goes through the same
BM25 / AND / OR code as a plain term. Proximity: for a document containing >= 2 bare query terms, bonus =
0.3 * sum(idf) / (1 + extra), where extra = (smallest window covering one occurrence of each term) - (number of
terms); it is computed for every candidate, so top-k stays an exact prefix of the full ranking.

The loader validates positions too (counts, ranges, strict ordering, and tf == positions + 2 * title positions).
Version-1 files load without positions: phrase queries degrade to AND of their words and the response carries a
warning; saving such an index writes version 1 again.

## Continuous sync and duplicate folding

`IndexSyncer` reads rows strictly after a `(fetched_at, id)` watermark (rows younger than `lag` seconds are hidden,
so same-second late writers can't be skipped), adds them batch by batch, and stores the watermark in the same
`MANIFEST` commit as the documents. It never runs ahead of the data, a quiet system produces no generations, and a
crash resumes from the last committed batch. Deletions are found by diffing URL sets (`reconcile`), refused when
they would remove a large fraction of the index.

Every document with >= 128 bytes of text carries a 64-bit simhash in the segment file (0 = unknown). At query time
the top 5k hits are folded greedily: a hit joins the first group whose representative is within the Hamming
threshold, otherwise it starts a group. `SimhashIndex` splits the hash into four 16-bit bands; two values within
distance 3 must agree on at least one band (pigeonhole), so band lookup plus verification is exact for d <= 3.