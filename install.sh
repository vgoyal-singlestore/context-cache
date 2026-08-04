#!/usr/bin/env bash
# ContextCache one-shot installer.
# Idempotent. Never invokes sudo; if apt packages are missing, prints
# the exact command for the user to run and exits.

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$REPO_DIR"

ORT_VERSION="1.19.2"
ORT_URL="https://github.com/microsoft/onnxruntime/releases/download/v${ORT_VERSION}/onnxruntime-linux-x64-${ORT_VERSION}.tgz"
ORT_DIR="$REPO_DIR/third_party/onnxruntime"

MODEL_NAME="bge-small-en-v1.5"
MODEL_DIR="$REPO_DIR/models/$MODEL_NAME"
HF_BASE="https://huggingface.co/BAAI/${MODEL_NAME}/resolve/main"

step() { echo; echo "==> $*"; }

# 1. apt packages
step "Checking apt packages"

if ! command -v apt-get >/dev/null 2>&1; then
    echo "This installer supports Debian/Ubuntu (apt) only." >&2
    echo "See README.md for the deps to install manually on other distros." >&2
    exit 1
fi

required_pkgs=(build-essential cmake git curl
                libmariadb-dev libmysqlcppconn-dev
                libcurl4-openssl-dev libssl-dev)

missing=()
for pkg in "${required_pkgs[@]}"; do
    dpkg -s "$pkg" >/dev/null 2>&1 || missing+=("$pkg")
done

if [ ${#missing[@]} -gt 0 ]; then
    echo "Missing: ${missing[*]}"
    echo
    echo "Run this and rerun install.sh:"
    echo "  sudo apt install -y ${missing[*]}"
    exit 1
fi

# 2. ONNX Runtime
step "ONNX Runtime ${ORT_VERSION}"

if [ -f "$ORT_DIR/lib/libonnxruntime.so" ]; then
    echo "already installed"
else
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    curl -fSL "$ORT_URL" -o "$tmp/ort.tgz"
    tar xzf "$tmp/ort.tgz" -C "$tmp"
    src="$tmp/onnxruntime-linux-x64-${ORT_VERSION}"
    mkdir -p "$ORT_DIR"
    rm -rf "$ORT_DIR/include" "$ORT_DIR/lib"
    mv "$src/include" "$ORT_DIR/include"
    mv "$src/lib" "$ORT_DIR/lib"
    echo "installed"
fi

# 3. Embedding model (~133 MB)
step "Embedding model $MODEL_NAME"

mkdir -p "$MODEL_DIR"
for pair in \
        "model.onnx:$HF_BASE/onnx/model.onnx" \
        "vocab.txt:$HF_BASE/vocab.txt" \
        "config.json:$HF_BASE/config.json"; do
    name="${pair%%:*}"
    url="${pair#*:}"
    dest="$MODEL_DIR/$name"
    if [ -s "$dest" ]; then
        echo "  present: $name"
    else
        echo "  fetching $name"
        curl -fSL "$url" -o "$dest"
    fi
done

# 4. Build
step "Building"

BUILD_DIR="$REPO_DIR/build"
mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"
[ -f Makefile ] || cmake -DCMAKE_BUILD_TYPE=Release "$REPO_DIR" >/dev/null
cmake --build . -- -j"$(nproc)" >/dev/null
cd "$REPO_DIR"
[ -x "$BUILD_DIR/ctxcache" ] || { echo "build produced no binary" >&2; exit 1; }
echo "built $BUILD_DIR/ctxcache"

# 5. Config
step "Config"

if [ ! -f "$REPO_DIR/.contextcache.json" ]; then
    cp "$REPO_DIR/.contextcache.example.json" "$REPO_DIR/.contextcache.json"
    echo "created .contextcache.json — edit it and set repository.root"
else
    echo ".contextcache.json already present"
fi

# 6. Done
cat <<EOF

==> Done.

Next:
  1. Start a local SingleStore cluster on 127.0.0.1:3306, then:
       CREATE DATABASE IF NOT EXISTS contextcache;
  2. Edit .contextcache.json — set repository.root.
  3. ./build/ctxcache index      # first run: a few minutes
     ./build/ctxcache prepare path/to/jira.txt

See README.md for the full command list and optional features
(vector search, Bedrock LLM comparisons).
EOF
