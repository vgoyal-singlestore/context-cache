#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace cc {

// Wraps ONNX Runtime + a BERT WordPiece tokenizer to produce sentence
// embeddings from BAAI/bge-small-en-v1.5 (384-dim, mean-pooled, L2-normalized).
class Embedder {
public:
    static constexpr int kDim = 384;
    static constexpr int kMaxTokens = 512;

    Embedder(const std::filesystem::path& modelPath,
             const std::filesystem::path& vocabPath);
    ~Embedder();

    Embedder(const Embedder&) = delete;
    Embedder& operator=(const Embedder&) = delete;

    // Embed one string. Truncates to kMaxTokens after tokenization.
    std::vector<float> embed(std::string_view text);

    // Batched embed. Same as calling embed() in a loop, but reuses buffers.
    // Individual results are always L2-normalized.
    std::vector<std::vector<float>> embedBatch(
        const std::vector<std::string>& texts);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Encodes a vector<float> to a MySQL VECTOR literal, e.g. "[0.1,0.2,...]".
// Used for INSERT / UPDATE statements.
std::string vectorToJsonArray(const std::vector<float>& v);

}
