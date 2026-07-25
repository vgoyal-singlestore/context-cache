#!/usr/bin/env bash
# ContextCache one-shot installer.
# Idempotent: safe to re-run. Never invokes sudo itself; if apt packages
# are missing, it prints the exact command for the user to run.

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$REPO_DIR"

ORT_VERSION="1.19.2"
ORT_URL="https://github.com/microsoft/onnxruntime/releases/download/v${ORT_VERSION}/onnxruntime-linux-x64-${ORT_VERSION}.tgz"
ORT_DIR="$REPO_DIR/third_party/onnxruntime"

MODEL_NAME="bge-small-en-v1.5"
MODEL_DIR="$REPO_DIR/models/$MODEL_NAME"
HF_BASE="https://huggingface.co/BAAI/${MODEL_NAME}/resolve/main"

green() { printf '\033[32m%s\033[0m\n' "$*"; }
yellow() { printf '\033[33m%s\033[0m\n' "$*"; }
red() { printf '\033[31m%s\033[0m\n' "$*" >&2; }
bold() { printf '\033[1m%s\033[0m\n' "$*"; }

step() { echo; bold "==> $*"; }

# 1. OS / apt package check
step "Checking system dependencies"

if ! command -v apt-get >/dev/null 2>&1; then
    red "This installer supports Debian/Ubuntu (apt) only."
    red "On other distros, install the following manually:"
    red "  - cmake >= 3.16, g++ >= 11 with C++20"
    red "  - MariaDB/MySQL client dev headers"
    red "  - MySQL Connector/C++ dev package"
    red "  - libcurl-dev with OpenSSL flavour"
    red "  - libssl-dev"
    red "  - git, curl"
    exit 1
fi

required_pkgs=(
    build-essential
    cmake
    git
    curl
    libmariadb-dev
    libmysqlcppconn-dev
    libcurl4-openssl-dev
    libssl-dev
)

missing=()
for pkg in "${required_pkgs[@]}"; do
    if ! dpkg -s "$pkg" >/dev/null 2>&1; then
        missing+=("$pkg")
    fi
done

if [ ${#missing[@]} -gt 0 ]; then
    yellow "Missing apt packages: ${missing[*]}"
    echo
    bold "Run this and rerun install.sh:"
    echo
    echo "  sudo apt install -y ${missing[*]}"
    echo
    exit 1
fi

green "All apt packages present."

# 2. ONNX Runtime
step "ONNX Runtime ${ORT_VERSION}"

if [ -f "$ORT_DIR/lib/libonnxruntime.so" ] && [ -f "$ORT_DIR/include/onnxruntime_cxx_api.h" ]; then
    green "Already installed at $ORT_DIR"
else
    mkdir -p "$ORT_DIR"
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    echo "Downloading ${ORT_URL} ..."
    curl -fSL "$ORT_URL" -o "$tmp/ort.tgz"
    tar xzf "$tmp/ort.tgz" -C "$tmp"
    src="$tmp/onnxruntime-linux-x64-${ORT_VERSION}"
    rm -rf "$ORT_DIR/include" "$ORT_DIR/lib"
    mv "$src/include" "$ORT_DIR/include"
    mv "$src/lib" "$ORT_DIR/lib"
    green "Installed ONNX Runtime."
fi

# 3. Embedding model
step "Embedding model ($MODEL_NAME, ~133 MB)"

mkdir -p "$MODEL_DIR"
fetch_if_missing() {
    local dest="$1" url="$2"
    if [ -s "$dest" ]; then
        echo "  present: $(basename "$dest")"
    else
        echo "  fetching $(basename "$dest") ..."
        curl -fSL "$url" -o "$dest"
    fi
}
fetch_if_missing "$MODEL_DIR/model.onnx"  "$HF_BASE/onnx/model.onnx"
fetch_if_missing "$MODEL_DIR/vocab.txt"   "$HF_BASE/vocab.txt"
fetch_if_missing "$MODEL_DIR/config.json" "$HF_BASE/config.json"
green "Model files ready under $MODEL_DIR"

# 4. Build
step "Building ctxcache"

BUILD_DIR="$REPO_DIR/build"
mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"
if [ ! -f Makefile ]; then
    cmake -DCMAKE_BUILD_TYPE=Release "$REPO_DIR" >/dev/null
fi
cmake --build . -- -j"$(nproc)" >/dev/null
cd "$REPO_DIR"

if [ ! -x "$BUILD_DIR/ctxcache" ]; then
    red "Build did not produce build/ctxcache."
    exit 1
fi
green "Built $BUILD_DIR/ctxcache"

# 5. Config
step "Config file"

if [ -f "$REPO_DIR/.contextcache.json" ]; then
    green "Existing .contextcache.json left in place."
else
    cp "$REPO_DIR/.contextcache.example.json" "$REPO_DIR/.contextcache.json"
    green "Created .contextcache.json from example."
    yellow "Edit .contextcache.json and set repository.root to your target repo."
fi

# 6. SingleStore connectivity check
step "Checking SingleStore on 127.0.0.1:3306"

db_client=""
for c in memclient mysql mariadb; do
    if command -v "$c" >/dev/null 2>&1; then db_client="$c"; break; fi
done

if [ -z "$db_client" ]; then
    yellow "No MySQL-protocol client found (memclient/mysql/mariadb)."
    yellow "Install one, or create the 'contextcache' database yourself:"
    yellow "  CREATE DATABASE IF NOT EXISTS contextcache;"
elif "$db_client" 3306 -e "SELECT 1;" >/dev/null 2>&1 \
     || "$db_client" -h 127.0.0.1 -P 3306 -e "SELECT 1;" >/dev/null 2>&1; then
    green "SingleStore reachable on 3306."
    yellow "If you haven't yet, create the database:"
    yellow "  $db_client 3306 -e \"CREATE DATABASE IF NOT EXISTS contextcache;\""
else
    yellow "SingleStore not reachable on 127.0.0.1:3306."
    yellow "Start your local cluster, then:"
    yellow "  $db_client 3306 -e \"CREATE DATABASE IF NOT EXISTS contextcache;\""
fi

# 7. Smoke test
step "Smoke test"

if "$BUILD_DIR/ctxcache" version >/dev/null 2>&1; then
    "$BUILD_DIR/ctxcache" version
    green "ctxcache runs."
else
    red "ctxcache failed to run. Check the build output above."
    exit 1
fi

# 8. Next steps
step "Done"

cat <<EOF
Next:

  1. Edit .contextcache.json — set repository.root to the C/C++ repo you want indexed.
  2. Ensure the 'contextcache' database exists (see step 6 output above).
  3. First index (a few minutes on a large repo):
       ./build/ctxcache index
  4. Compile a prompt for a Jira (title on line 1, body below):
       ./build/ctxcache prepare path/to/jira.txt
     Output lands in .contextcache/output/compiled_prompt.md — paste that
     into your coding LLM.

Optional:
  - Vector search: flip "embed_enabled": true in .contextcache.json
    and re-run 'ctxcache index'. Only meaningful once — later runs are
    incremental.
  - LLM comparisons: flip "llm.enabled": true, configure AWS SSO,
    then 'ctxcache llm-test' and 'ctxcache compare <jira.txt>'.

See README.md for the full command list.
EOF
