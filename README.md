# minicrawler

A concurrent, polite web crawler in C++17, built from raw sockets up: epoll event loop,
hand-written HTTP/1.1 client, RESP (Redis protocol) client, robots.txt parser, and a
distributed task queue on Redis. It was built step by step as a learning project, and the
design notes in `docs/` explain every decision and trade-off.

![CI](https://github.com/goodafternoon1314520/minicrawler/actions/workflows/ci.yml/badge.svg)

## Features

- **Event-driven networking**: one epoll loop drives hundreds of non-blocking connections
  (state machine per connection: connecting → sending → receiving), with per-request timeouts.
- **Reliable distributed queue**: Redis lists with atomic `RPOPLPUSH`, Lua scripts for
  dedup + enqueue, worker heartbeats (TTL keys) so a crashed worker's tasks are reclaimed.
- **Polite by construction**: robots.txt (groups, longest-match, `*`/`$`, `Crawl-delay`,
  RFC 9309 failure semantics), per-host concurrency/interval limits, and a **token bucket
  shared by all processes** (Lua on Redis, using the Redis clock).
- **Retries**: failures are classified (retry 503/timeouts, don't retry 404/NXDOMAIN),
  exponential backoff with jitter, `Retry-After` honored, delayed queue in a Redis ZSET.
- **Persistence**: pages stored in MySQL through prepared statements, idempotent upserts,
  crash recovery (`in_progress` → `pending`).
- **Observability**: per-attempt status histogram, latency percentiles, periodic progress line.
- **Tested**: unit tests, integration tests against in-process fake servers and a real
  Redis/MySQL, run under ASan, UBSan and TSan in CI.
- **HTTPS**: non-blocking TLS inside the epoll loop (OpenSSL), certificate chain and host name 
  verification on by default, SNI, redirects between http and https.
- **Content extraction**: charset detection (BOM / header / meta / UTF-8 / GBK guess) with iconv, 
  boilerplate-free text extraction, SHA-256 and simhash fingerprints, stored in a documents table (--documents).
- **Search**: tokenizer (words + CJK bigrams), positional inverted index (delta+varint, checksummed, v1 files still
  load), BM25 ranking with a top-k heap, **phrase queries** (`"inverted index"`), **proximity bonus**, `mc-index` / `mc-search` tools.
- **Incremental indexing**: immutable segments + per-segment delete marks + atomic `MANIFEST` generations
  (`mc-seg add-dir | add-file | add-mysql | remove | merge | info`), background-style merge policy,
  search over many segments with **global** BM25 statistics (results are bit-identical to a from-scratch rebuild),
  SIGHUP reload that only reads the segments that changed (`mc-server --index-dir`).
- **Search server**: epoll front end + worker pool, defensive HTTP request parser (bare LF / folding / body
  smuggling rejected), bounded queue with 503 back-pressure, per-phase timeouts (slowloris), lingering close,
  hot index reload on SIGHUP (atomic `shared_ptr` swap, old index kept on failure), JSON API with escaped output,
  highlighted snippets, graceful shutdown.
- **Continuous indexing**: `mc-indexd` follows the `documents` table with a (fetched_at, id) watermark committed
  atomically with the documents, optional delete reconciliation with a mass-delete guard, and `mc-server --watch-ms`
  picks up new index generations on its own.
- **Near-duplicate folding**: 64-bit simhash stored per document (index format v3, v1/v2 still load);
  `/search` folds near-duplicates under the top-ranked copy (`fold=0` to disable); `mc-dups` clusters the whole
  index using a 4x16-bit banded lookup that is exact for Hamming distance <= 3.

### Search

  ./build/mc-seg idx add-dir corpus --batch 1000       # create / extend an index directory
  ./build/mc-seg idx remove file:///path/a.txt         # tombstone a document
  ./build/mc-seg idx merge                             # compact everything into one segment
  ./build/mc-server --index-dir idx --text-dir corpus --port 8080
  kill -HUP $(pgrep mc-server)                         # pick up new commits, reading only new segments
  ./build/mc-index --out index.bin --from-mysql          # or --from-dir DIR
  ./build/mc-server --index index.bin --mysql-text --port 8080
  curl 'http://127.0.0.1:8080/search?q=hello&k=5&mode=or'
  kill -HUP $(pgrep mc-server)                            # reload index.bin without dropping requests
  curl --get 'http://127.0.0.1:8080/search' --data-urlencode 'q="inverted index" bm25'

Endpoints: `/search?q=&k=&mode=and|or&snippets=0|1`, `/health`, `/stats`, `/` (demo page).
No authentication and no TLS: bind to localhost or put a reverse proxy in front.

## Architecture

```
                    ┌───────────────── one crawler process ─────────────────┐
                    │  event loop thread                 storage thread     │
 seed URL ─────────►│  epoll ─ async HTTP client  ◄─┐   (owns MySQL + queue │
                    │  robots check ─ rate limiter  │    connections)       │
                    │  HTML link extraction         └── command queue ─────►│──► MySQL (pages)
                    └───────────────────────┬───────────────────────────────┘
                                            │ (pop / push / complete / retry)
                              ┌─────────────▼──────────────┐
   other crawler processes ──►│ Redis: seen, pending, proc │
                              │ delayed, token buckets,    │
                              │ robots cache, heartbeats   │
                              └────────────────────────────┘
```

More detail (threading model, Redis keys, task lifecycle): [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Build

Requirements: CMake ≥ 3.16, a C++17 compiler, `pkg-config`, OpenSSL, and the MySQL client library
(`libmysqlclient-dev` on Debian/Ubuntu, `mysql-devel` or `mariadb-connector-c-devel` on RHEL-likes).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Debug builds enable AddressSanitizer and UBSan. `-DMC_TSAN=ON` builds with ThreadSanitizer
instead. `-DMC_BUILD_TESTS=OFF` skips the tests (and the GoogleTest download).

## Run

```bash
# Local site to practice on (600 pages, 0.2 s per response)
python3 scripts/slow_site.py 600 0.2 &

# Single process, in-memory queue
./build/minicrawler http://127.0.0.1:8000/ --delay-ms 0 --concurrency 20 --per-host 20 --max-pages 1000

# Several processes sharing one queue and one global rate limit
export MC_REDIS_HOST=127.0.0.1
for i in 1 2 3; do
  ./build/minicrawler http://127.0.0.1:8000/ --redis --worker-id w$i --rate 20 \
      --delay-ms 0 --concurrency 10 --per-host 10 --max-pages 100000 &
done; wait
```

### With Docker Compose (Redis + MySQL + demo site + 3 crawlers)

```bash
cp .env.example .env            # then fill in the two passwords
docker compose build
docker compose up -d --wait redis mysql site
docker compose --profile crawl up --no-deps crawler1 crawler2 crawler3
docker compose exec redis redis-cli get mc:n_done
docker compose down -v          # also wipes the dedup set, so the next run crawls again
```

### Options

| Option | Default | Meaning |
|---|---|---|
| `--depth N` | 2 | Max link depth (seed = 0) |
| `--max-pages N` | 50 | Max tasks taken from the queue in this run (retries count) |
| `--concurrency N` | 16 | Requests in flight, in total |
| `--per-host N` | 8 | Requests in flight per host (**raise it together with `--concurrency`**) |
| `--delay-ms N` | 500 | Min interval between request starts per host, per process |
| `--rate R` / `--burst B` | off / 1 | Token bucket per host, shared across processes with `--redis` |
| `--timeout S` | 10 | Per-request timeout |
| `--retries N` / `--retry-base-ms` / `--retry-max-ms` | 3 / 1000 / 60000 | Retry policy |
| `--no-robots` | off | Ignore robots.txt (only for sites you own) |
| `--max-crawl-delay S` | 30 | Cap on a site's `Crawl-delay` |
| `--any-host` | off | Follow links to other hosts |
| `--mysql` | off | Store pages in MySQL (also the queue unless `--redis`) |
| `--redis`, `--worker-id`, `--ns`, `--hb-ttl` | off, `w1`, `mc`, 15 | Shared queue; each process needs a unique worker id |
| `--local-limit` | off | Keep the rate limiter in-process even with `--redis` (for experiments) |
| `--progress S` | 0 | Print a stats line to stderr every S seconds |
| `--stats` | | Print queue counters and exit |
| `--ca-file Path`| | |
| `--insecure`| | |
| `--no-https`| | |
| `--documents`| | |

Environment: `MC_DB_HOST MC_DB_PORT MC_DB_USER MC_DB_PASS MC_DB_NAME`,
`MC_REDIS_HOST MC_REDIS_PORT MC_REDIS_PASS`. Credentials are never taken from the command line.

## Testing

```bash
ctest --test-dir build --output-on-failure                      # no external services needed
MC_TEST_REDIS=1 ctest --test-dir build --output-on-failure      # + Redis integration tests
MC_TEST_DB=minicrawler_test ctest --test-dir build -R Mysql     # + MySQL tests (db name must end in _test)
```

The MySQL tests truncate tables, so they refuse to run on any database whose name doesn't end in `_test`.

## Benchmarks

`scripts/bench.sh` runs four experiments against a local Python site and measures request rates
**at the server**. Results from my machine: [docs/bench-results.md](docs/bench-results.md).

<!-- Paste 3-4 headline numbers here from YOUR run, e.g. the concurrency curve and the
     shared-vs-local limiter result. Do not copy numbers from anywhere else. -->

These are loopback numbers against a Python server: they show scaling behavior, not real-world capacity.

## Politeness and ethics

Only crawl sites you own or have permission to crawl. The crawler obeys robots.txt by default,
identifies itself as `minicrawler/0.1`, and defaults to a 500 ms interval per host.
`--no-robots` exists for testing against your own servers.

## Known limitations

- `getaddrinfo` is blocking (results are cached per host); Redis calls for the rate limiter and
  robots cache run on the event loop thread (dedicated connection, usually sub-millisecond).
- The command queue to the storage thread is unbounded: a slow database means growing memory
  instead of back-pressure.
- Retries are supported by the in-memory and Redis queues, not by the MySQL queue.
  A robots.txt 5xx marks the affected tasks failed instead of retrying them.
- URL normalization is basic: `/a` vs `/a/`, query-parameter order and percent-encoding
  differences are not merged. The dedup set stores SHA-1 hashes and never expires.
- HTML link extraction is a hand-written tolerant scanner, not a spec-compliant parser; no `<base>` support.
- robots.txt: no percent-encoding normalization, `Request-rate` and `Sitemap` are ignored.
- Latency samples are kept in a vector (fine for tests and benchmarks, not for multi-day runs).
- Do a full handshake for each request.
- TLS cryptographic calculations are in the event loop thread.
- The synchronous http_get and the old Crawler still only support http://, only AsyncCrawler supports HTTPS.
- http://a.com/x and https://a.com/x are two different URLs.
- Only use the first address resolved from the domain name.
- TLS failures for robots.txt are treated as "completely disallowed"
- No OCSP or CRL revocation checks, no certificate pinning, no ALPN/HTTP2
- --ca-file is a replacement, not an addition
- 'Content-Length' not detected; connection with no length information closed, response was truncated

## License

MIT, see [LICENSE](LICENSE).