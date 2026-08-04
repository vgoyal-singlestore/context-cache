#!/usr/bin/env bash
# Run the full 5-model matrix on just the three latest Jiras.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

MODELS="global.anthropic.claude-sonnet-4-5-20250929-v1:0,\
global.anthropic.claude-sonnet-4-6,\
global.anthropic.claude-opus-4-5-20251101-v1:0,\
global.anthropic.claude-opus-4-7,\
global.anthropic.claude-opus-4-8"
JUDGE="global.anthropic.claude-opus-4-7"

for jira in \
    testdata/jira-reduce-record-type.txt \
    testdata/jira-implicit-type-conv-sp-udf.txt \
    testdata/jira-wasm-nullable-array-record.txt; do
    echo
    echo "################################################################"
    echo "## $(basename "$jira")"
    echo "################################################################"
    ./build/ctxcache compare "$jira" --models "$MODELS" --judge-model "$JUDGE"
done
