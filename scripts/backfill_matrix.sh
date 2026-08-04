#!/usr/bin/env bash
# Re-run ctxcache compare across all 5 chosen models for every Jira in
# testdata/. Judge is Opus 4.7 for every pair.
#
# Costs roughly $30 for 6 tickets x 5 models on Sonnet 4.5 + Sonnet 4.6
# + Opus 4.5/4.7/4.8 at July 2026 Bedrock rates.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

MODELS=(
  "global.anthropic.claude-sonnet-4-5-20250929-v1:0"
  "global.anthropic.claude-sonnet-4-6"
  "global.anthropic.claude-opus-4-5-20251101-v1:0"
  "global.anthropic.claude-opus-4-7"
  "global.anthropic.claude-opus-4-8"
)
JUDGE="global.anthropic.claude-opus-4-7"

# Build comma-separated model list.
MODEL_LIST=""
for m in "${MODELS[@]}"; do
  MODEL_LIST="${MODEL_LIST}${MODEL_LIST:+,}${m}"
done

for jira in testdata/jira-*.txt testdata/sample-jira.txt; do
  [ -f "$jira" ] || continue
  echo
  echo "################################################################"
  echo "## $(basename "$jira")"
  echo "################################################################"
  ./build/ctxcache compare "$jira" \
    --models "$MODEL_LIST" \
    --judge-model "$JUDGE"
done

echo
echo "All done. Summary:"
tail -n 100 .contextcache/compare/summary.jsonl
