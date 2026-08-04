# ContextCache

Turns a Jira ticket + a C/C++ repo into a compact, evidence-backed
Markdown prompt for any coding LLM.

```
jira.txt  +  your repo  →  ctxcache prepare  →  compiled_prompt.md  →  Claude / GPT / ...
```

## Usage in four steps

**1. Write the Jira as a plain text file.** First line = title, rest =
description. That's the whole format — no JSON.

```text
TO_JSON returns incorrect output for nested nullable arrays

When calling `TO_JSON` on a table with a nullable ARRAY column that contains
NULL positions, the serialization order is wrong. The output should preserve
null positions but instead compacts them.

Expected: "[1,null,3]"
Actual:   "cannot serialize NullableArray"

Related test in tests/json/to_json_tests.cpp.
```

Backticks around identifiers, quoted strings for phrases, and mentions
of filenames/error messages all become explicit retrieval signals.

**2. Feed it to the tool.**

```bash
ctxcache prepare path/to/jira.txt
```

**3. Get a compiled prompt.** Written to
`.contextcache/output/compiled_prompt.md`:

````markdown
# ROLE
You are a senior C++ engineer investigating a Jira ticket ...

# JIRA
Title: TO_JSON returns incorrect output for nested nullable arrays
...

# EXTRACTED TASK SIGNALS
Identifiers: TO_JSON, NullableArray, JsonSerializer, ...

# RELEVANT CODE
## ddl/json_utils.cpp:1-120
Score: 31.61
Why selected:
- exact identifier: json_utils
- filename match: json_utils.cpp
```cpp
<real source excerpt>
```
... (more chunks)

# RELATED TESTS
## lockfreetest/test_json.cpp:841-960  (TEST)
...

# REQUIRED ANALYSIS / RULES
...
````

Alongside it, `retrieval_metadata.json` lists every candidate with its
signals and score — useful when you want to tune weights.

**4. Paste that prompt into your coding LLM.** Claude, GPT, Gemini,
whatever. The LLM starts with the right subsystem in view instead of
re-discovering the codebase.

## Setup (one time)

```bash
git clone <this-repo> contextcache && cd contextcache
./install.sh
```

The script installs ONNX Runtime + the local embedding model
(`bge-small-en-v1.5`), builds `./build/ctxcache`, and copies the example
config if you don't already have one. If any apt package is missing, it
prints the exact `sudo apt install` line and stops — it never invokes
sudo itself.

After it finishes:

1. Start a local SingleStore cluster on `127.0.0.1:3306`, then
   `CREATE DATABASE IF NOT EXISTS contextcache;`
2. Edit `.contextcache.json` and set `repository.root` to the repo you
   want indexed
3. Run `./build/ctxcache index` — first run chunks + embeds the repo
   (a few minutes on a large tree); later runs are incremental
4. `./build/ctxcache prepare path/to/jira.txt`

Requires Debian/Ubuntu (or manual dep install for other distros), g++
11+, CMake 3.16+, Git, and a SingleStore 8.x–11.x cluster with
columnstore + FULLTEXT + VECTOR. `nlohmann/json` is vendored.

Embeddings are on by default (`indexing.embed_enabled`). That is the
main accuracy lever alongside exact-identifier and FULLTEXT signals —
semantic similarity finds relevant code even when the Jira doesn't
name the same symbols. Set `"embed_enabled": false` only if you need
a faster keyword-only index.

## Commands

| Command | Purpose |
| --- | --- |
| `ctxcache index [--rebuild]` | Scan repo, chunk, embed, extract comments, read commits, write to DB |
| `ctxcache prepare <jira.txt>` | Retrieval + rank + compile prompt |
| `ctxcache inspect <jira.txt>` | Same, but print top candidates without writing outputs |
| `ctxcache scan` | Walk the repo, report file counts (tune excludes) |
| `ctxcache save` / `restore` | Dump / replay `.contextcache/snapshot/` (survives DB wipes) |
| `ctxcache chunk-preview <f>` | Show chunk boundaries for one source file |
| `ctxcache jira-preview <f>` | Show signals extracted from a Jira |
| `ctxcache config` | Print resolved config |
| `ctxcache version` | Show linked library versions |

`prepare`, `inspect`, and `index` auto-restore from the snapshot when
the DB is empty — useful if your dev cluster gets rebuilt.

## Tuning

Three places to edit for repo-specific behavior:

- `src/scanner.cpp` — test-file detection heuristics
- `src/jira_parser.cpp` — SQL keyword stoplist (extend for your domain)
- `src/retriever.cpp` — `SignalWeights` struct at the top; change a
  weight, rebuild, rerun `ctxcache inspect` to see the effect

Prompt size is controlled in `.contextcache.json` under `compiler`
(`max_prompt_tokens`, `max_code_chunks`, `max_test_chunks`, …).

## How it works

Two paths.

**Indexing** (`ctxcache index`) — walk repo → hash → skip unchanged →
chunk (120 lines, 15 overlap) → extract comments → embed each chunk
with the local ONNX model → run `git log` for recent commit history →
write everything to SingleStore. Content is stored twice: raw for
display, and CamelCase-/snake_case-split into a `tokens` column that
feeds the FULLTEXT index (the FT tokenizer treats `writeNullableArray`
as one token otherwise). Vectors live in a `VECTOR(384)` column.

**Preparation** (`ctxcache prepare`) — parse Jira → retrieval paths
against the DB (exact identifier / identifier-tokens / phrase / error /
keywords / filename / git history / attached comments / vector
similarity) → merge by chunk_key → apply the weighted score formula:

```
score = 10*exact_id + 9*exact_error + 8*comment_phrase + 7*phrase
      + 7*vector_similarity + 6*historical_commit + 5*normalized_ft
      + 4*filename + 3.5*related_test + 3*attached_comment
      + 2.5*include_or_header + 2.5*git_cochange
      - noise_penalties
```

→ compiler picks impl+test chunks under separate token budgets, drops
overlaps, renders Markdown.

## Files

```
contextcache/
  CMakeLists.txt
  install.sh                  # one-shot deps + build (incl. embedding model)
  .contextcache.example.json  # tracked template — copy to .contextcache.json
  .contextcache.smoke.json    # small-scope template for build verification
  src/
  models/                     # local embedding model (gitignored)
  third_party/nlohmann/
  third_party/onnxruntime/    # downloaded by install.sh (gitignored)
  .contextcache/output/       # generated: compiled_prompt.md, retrieval_metadata.json
  .contextcache/snapshot/     # generated: JSONL dump of every table
```
