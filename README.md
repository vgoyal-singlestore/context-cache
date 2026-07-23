# ContextCache

Repository-intelligence engine for MemSQL/SingleStore. Given a Jira ticket
in a text file, it turns your repo, its comments, and its Git history into
a compact evidence-backed Markdown prompt for a downstream coding LLM.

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

- Linux (developed on Ubuntu 22.04)
- g++ 11 or newer (C++20)
- CMake 3.16+
- A running SingleStore/MemSQL instance you can connect to
- Git in `PATH` (used to read commit history from the target repo)

Install the system packages once:

```bash
sudo apt install -y cmake libmariadb-dev libmysqlcppconn-dev
```

The `nlohmann/json` single-header dependency is vendored under
`third_party/`.

## Build

```bash
git clone <this-repo> contextcache && cd contextcache
mkdir build && cd build
cmake ..
make -j
```

Produces a single binary `build/cc`.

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

Point `repository.root` at the codebase you want indexed. Widen or narrow
the `exclude` list to fit its layout. The shipped defaults are tuned for
the MemSQL tree.

Create the target database once:

```bash
memclient 3306 -e "CREATE DATABASE IF NOT EXISTS contextcache;"
```

The tables (`files`, `code_chunks`, `code_comments`, `commits`,
`commit_files`) are created automatically on first run.

## Use

Build the index (first run: minutes on a large repo; incremental: subseconds):

```bash
./build/cc index
```

Feed a Jira/ticket as a plain text file:

```bash
./build/cc prepare path/to/jira.txt
```

Outputs land in `.contextcache/output/`:

- `compiled_prompt.md` — paste this into your coding LLM
- `retrieval_metadata.json` — every candidate, its signals, and its score

Inspect retrieval without writing outputs:

```bash
./build/cc inspect path/to/jira.txt
```

### All commands

| Command | What it does |
| --- | --- |
| `cc index` | Scan repo, chunk, extract comments, read commits, write to DB. Skips unchanged files by content hash. |
| `cc index --rebuild` | Force re-index every file. |
| `cc prepare <jira.txt>` | Run retrieval + rank + compile prompt. |
| `cc inspect <jira.txt>` | Print top candidates with score breakdowns. No files written. |
| `cc scan` | Walk the repo, report file counts. Useful for tuning excludes. |
| `cc save` | Dump every table to JSONL under `.contextcache/snapshot/`. |
| `cc restore` | Replay a snapshot back into an empty DB. |
| `cc chunk-preview <file>` | Show chunk boundaries for one source file. |
| `cc jira-preview <file>` | Show identifiers/phrases/errors/keywords extracted from a Jira. |
| `cc config` | Print resolved config. |
| `cc version` | Show linked library versions. |

`cc prepare`, `cc inspect`, and `cc index` all auto-restore from
`.contextcache/snapshot/` when the DB is empty but a snapshot exists —
this is what makes `memstart` (which wipes the SingleStore data dir by
default) painless. After any indexing change, a fresh snapshot is
written automatically.

## How it works

Two paths.

**Indexing path** (`cc index`):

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

**Preparation path** (`cc prepare`):

1. `JiraParser` regex-extracts identifiers, quoted phrases, error strings,
   and keywords from the ticket. SQL keywords are dropped from
   identifiers so a MemSQL Jira does not surface every `CREATE TABLE`.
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

## MemSQL-specific defaults

The shipped `.contextcache.json` excludes `debug`, `vcpkg`, `third_party`,
`java`, `go`, `debezium`, `memsqltest` (SQL patch files, not tests), and
similar noise. Test detection recognizes `qptest/`, `lockfreetest/`,
`ddl_test/`, `*_test.cpp`, `test_*.cpp`.

## SingleStore version notes

Tested against SingleStore 11.0. Requires columnstore tables (rowstore
does not support `FULLTEXT KEY`). `INSERT IGNORE` is required around
delete-then-insert on columnstore because segment cleanup is not
immediately visible within a single transaction.

## Files layout

```
contextcache/
  CMakeLists.txt
  .contextcache.json         # config
  src/                       # all sources; flat, no include/ split
  third_party/nlohmann/      # vendored json.hpp
  .contextcache/output/      # generated: compiled_prompt.md, metadata
  .contextcache/snapshot/    # generated: JSONL dump of every table
```
