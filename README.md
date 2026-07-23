# ContextCache

Repository-intelligence engine. Given a Jira ticket in a text file, it
turns a C/C++ repo, its comments, and its Git history into a compact
evidence-backed Markdown prompt for a downstream coding LLM.

Backed by a local SingleStore instance for full-text search over code,
comments, and commits.

```
Repository + code comments + Git history + Jira ticket
                         |
                         v
                    ContextCache
                         |
                         v
              compact, evidence-backed prompt
                         |
                         v
                    any coding LLM
```

## Requirements

- Linux (developed on Ubuntu 22.04; other distros should work)
- g++ 11 or newer (C++20)
- CMake 3.16+
- `git` on `PATH` — used to read the target repo's commit history
- A local SingleStore cluster reachable on `127.0.0.1:3306`

Install the C++ dependencies once. On Debian/Ubuntu:

```bash
sudo apt install -y cmake libmariadb-dev libmysqlcppconn-dev
```

On Fedora/RHEL the equivalent is roughly `cmake mariadb-connector-c-devel
mysql-connector-cpp-devel`; on Arch, `cmake mariadb-libs mysql-connector-c++`.
Package names vary by distro — the two things you need are (a) the
MariaDB/MySQL C client dev headers, and (b) MySQL Connector/C++ (linked
as `-lmysqlcppconn`).

The `nlohmann/json` single-header dependency is vendored under
`third_party/` — no extra install for that.

### SingleStore setup

Bring up a local SingleStore cluster listening on port 3306 using
whatever mechanism you normally use (dev image, standalone install,
etc.). Any 8.x/9.x/10.x/11.x cluster with columnstore + FULLTEXT
support should work; tested on 11.0.

Connect with any MySQL-protocol client and create the database once:

```sql
CREATE DATABASE IF NOT EXISTS contextcache;
```

The five tables (`files`, `code_chunks`, `code_comments`, `commits`,
`commit_files`) are created automatically on first `ctxcache index`.

## Build

```bash
git clone <this-repo> contextcache && cd contextcache
mkdir build && cd build
cmake ..
make -j
```

Produces a single binary `build/ctxcache`.

## Configure

Copy the shipped example and edit it — the real `.contextcache.json` is
gitignored so your local paths never leak upstream:

```bash
cp .contextcache.example.json .contextcache.json
$EDITOR .contextcache.json
```

Key fields:

```json
{
  "repository": {
    "root": "/absolute/path/to/target/repo",
    "exclude": [".git", "build", "third_party", ...],
    "extensions": [".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp"],
    "max_file_bytes": 2000000
  },
  "indexing": {
    "lines_per_chunk": 120,
    "overlap_lines": 15,
    "index_git": true,
    "git_max_commits": 5000
  },
  "database": {
    "host": "127.0.0.1",
    "port": 3306,
    "database": "contextcache",
    "user": "root",
    "password": ""
  }
}
```

Point `repository.root` at the C/C++ codebase you want indexed.

The shipped `exclude` list covers commonly noisy directories: `.git`,
build outputs (`build`, `out`, `dist`, `target`, `cmake-build-*`),
vendored deps (`third_party`, `vendor`, `vcpkg`, `vcpkg_installed`,
`node_modules`), and tool caches (`.cache`, `.mypy_cache`,
`.pytest_cache`, `docs`). Add anything else specific to your repo —
generated code trees, non-C++ subprojects, etc. Run `ctxcache scan` to see
what's currently making it in.

## Use

Build the index (first run: minutes on a large repo; incremental: subseconds):

```bash
./build/ctxcache index
```

Feed a Jira/ticket as a plain text file:

```bash
./build/ctxcache prepare path/to/jira.txt
```

Outputs land in `.contextcache/output/`:

- `compiled_prompt.md` — paste this into your coding LLM
- `retrieval_metadata.json` — every candidate, its signals, and its score

Inspect retrieval without writing outputs:

```bash
./build/ctxcache inspect path/to/jira.txt
```

### All commands

| Command | What it does |
| --- | --- |
| `ctxcache index` | Scan repo, chunk, extract comments, read commits, write to DB. Skips unchanged files by content hash. |
| `ctxcache index --rebuild` | Force re-index every file. |
| `ctxcache prepare <jira.txt>` | Run retrieval + rank + compile prompt. |
| `ctxcache inspect <jira.txt>` | Print top candidates with score breakdowns. No files written. |
| `ctxcache scan` | Walk the repo, report file counts. Useful for tuning excludes. |
| `ctxcache save` | Dump every table to JSONL under `.contextcache/snapshot/`. |
| `ctxcache restore` | Replay a snapshot back into an empty DB. |
| `ctxcache chunk-preview <file>` | Show chunk boundaries for one source file. |
| `ctxcache jira-preview <file>` | Show identifiers/phrases/errors/keywords extracted from a Jira. |
| `ctxcache config` | Print resolved config. |
| `ctxcache version` | Show linked library versions. |

`ctxcache prepare`, `ctxcache inspect`, and `ctxcache index` all auto-restore from
`.contextcache/snapshot/` when the DB is empty but a snapshot exists —
useful when your SingleStore cluster gets rebuilt (some dev workflows
wipe the data dir on each restart) so you don't pay the full indexing
cost again. After any indexing change, a fresh snapshot is written
automatically.

## How it works

Two paths.

**Indexing path** (`ctxcache index`):

1. `RepositoryScanner` walks the tree honoring the exclude list, hashes
   each file with FNV-1a-64.
2. `Chunker` splits files into 120-line windows with 15-line overlap.
3. `CommentExtractor` pulls line/block/doc comments and attaches each to
   its enclosing chunk.
4. `GitIndexer` shells out to `git log` and captures hash, subject, body,
   timestamp, changed files, and any `ABC-1234`-style Jira keys.
5. `SingleStoreClient` writes everything in per-file transactions with
   `INSERT IGNORE` (columnstore delete + insert has visibility quirks).
   `content` is stored raw for display; `tokens` is a CamelCase- and
   `snake_case`-split copy fed to the FULLTEXT index.

**Preparation path** (`ctxcache prepare`):

1. `JiraParser` regex-extracts identifiers, quoted phrases, error strings,
   and keywords from the ticket. SQL keywords are dropped from
   identifiers so a database-project ticket does not surface every
   `CREATE TABLE` in the codebase.
2. `Retriever` runs seven paths against the DB and merges them by
   `chunk_key`:
   - exact identifier match
   - identifier tokens (CamelCase-split)
   - phrase match
   - error string match
   - keyword broad match
   - filename match
   - git-history file boost (commit tokens match Jira -> boost chunks in
     that commit's changed files)
   - attached-comment boost
3. Each path contributes to *named signals* on the candidate. The ranker
   applies the doc §10.4 weighted formula:

   ```
   score = 10*exact_identifier + 9*exact_error + 8*exact_comment_phrase
         + 7*phrase + 6*historical_commit + 5*normalized_full_text
         + 4*filename + 3.5*related_test + 3*attached_comment
         + 2.5*include_or_header + 2.5*git_cochange
         - noise_penalties
   ```

4. `PromptCompiler` picks impl and test chunks under separate token
   budgets, skips chunks that overlap already-selected ranges from the
   same file, and renders Markdown.

## Tuning for your repo

Test detection recognizes any directory whose name ends in `test` /
`tests`, plus `test_*.cpp`, `*_test.cpp`, `*_tests.cpp`, and the `.h`
variants. Other layouts (e.g. `gtest_*` prefix, `spec/`) can be added
by editing `RepositoryScanner::detectTestFile` in `src/scanner.cpp`.

The identifier extractor drops SQL keywords (`CREATE`, `TABLE`, `NULL`,
`SELECT`, `INT`, `ARRAY`, ...) so a database-project ticket doesn't
surface every DDL statement in the codebase. This list lives in
`src/jira_parser.cpp` — edit it if you're indexing a different domain.

Weights for the ranker are centralized in `SignalWeights` at the top of
`src/retriever.cpp`. Change one number, rebuild, and re-run
`ctxcache inspect` to see the effect.

## SingleStore version notes

Tested against SingleStore 11.0. Requires columnstore tables (rowstore
does not support `FULLTEXT KEY`). `INSERT IGNORE` is required around
delete-then-insert on columnstore because segment cleanup is not
immediately visible within a single transaction.

## Files layout

```
contextcache/
  CMakeLists.txt
  .contextcache.example.json   # tracked template — copy to .contextcache.json
  .contextcache.smoke.json     # smaller-scope template for build verification
  src/                         # all sources; flat, no include/ split
  third_party/nlohmann/        # vendored json.hpp
  .contextcache/output/        # generated: compiled_prompt.md, metadata
  .contextcache/snapshot/      # generated: JSONL dump of every table
```
