#include "embedder.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <array>

#include <onnxruntime_cxx_api.h>

namespace cc {

namespace {

// Minimal BERT WordPiece tokenizer for bge-small-en-v1.5. Handles:
// - lowercasing (do_lower_case=true per the model's config.json)
// - whitespace + punctuation splitting
// - greedy longest-match subword lookup in vocab.txt with ##-continuation
// - [CLS] / [SEP] wrapping, [UNK] for OOV
// Does NOT handle: non-ASCII normalization, chinese chars, HTML unescape.
// Enough for English source-code text.
class WordPieceTokenizer {
public:
    explicit WordPieceTokenizer(const std::filesystem::path& vocabPath) {
        std::ifstream f(vocabPath);
        if (!f) throw std::runtime_error("cannot open vocab: " + vocabPath.string());
        std::string line;
        int idx = 0;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            vocab_[line] = idx++;
        }
        auto lookup = [&](const std::string& s) {
            auto it = vocab_.find(s);
            return it == vocab_.end() ? -1 : it->second;
        };
        cls_ = lookup("[CLS]");
        sep_ = lookup("[SEP]");
        unk_ = lookup("[UNK]");
        pad_ = lookup("[PAD]");
        if (cls_ < 0 || sep_ < 0 || unk_ < 0 || pad_ < 0) {
            throw std::runtime_error("vocab missing special tokens");
        }
    }

    // Returns token ids for `text`, wrapped with [CLS] ... [SEP] and truncated
    // so total length <= maxLen.
    std::vector<int64_t> tokenize(std::string_view text, int maxLen) const {
        std::vector<int64_t> out;
        out.reserve(maxLen);
        out.push_back(cls_);

        std::string cur;
        auto flushWord = [&]() {
            if (cur.empty()) return;
            if (static_cast<int>(out.size()) >= maxLen - 1) { cur.clear(); return; }
            wordPiece(cur, out, maxLen);
            cur.clear();
        };

        for (char raw : text) {
            unsigned char c = static_cast<unsigned char>(raw);
            if (std::isspace(c)) { flushWord(); continue; }
            if (std::ispunct(c)) {
                flushWord();
                std::string p(1, static_cast<char>(std::tolower(c)));
                if (static_cast<int>(out.size()) < maxLen - 1) {
                    wordPiece(p, out, maxLen);
                }
                continue;
            }
            cur.push_back(static_cast<char>(std::tolower(c)));
        }
        flushWord();

        if (static_cast<int>(out.size()) >= maxLen) out.resize(maxLen - 1);
        out.push_back(sep_);
        return out;
    }

    int padId() const { return pad_; }

private:
    // Greedy longest-match subword split. Prepends ## on continuation pieces.
    void wordPiece(const std::string& word, std::vector<int64_t>& out,
                   int maxLen) const {
        std::size_t start = 0;
        bool first = true;
        while (start < word.size()) {
            if (static_cast<int>(out.size()) >= maxLen - 1) return;
            std::size_t end = word.size();
            int found = -1;
            while (end > start) {
                std::string piece = word.substr(start, end - start);
                if (!first) piece = "##" + piece;
                auto it = vocab_.find(piece);
                if (it != vocab_.end()) { found = it->second; break; }
                --end;
            }
            if (found < 0) {
                out.push_back(unk_);
                return;
            }
            out.push_back(found);
            start = end;
            first = false;
        }
    }

    std::unordered_map<std::string, int> vocab_;
    int cls_ = 0, sep_ = 0, unk_ = 0, pad_ = 0;
};

}

struct Embedder::Impl {
    Ort::Env env;
    Ort::SessionOptions options;
    std::unique_ptr<Ort::Session> session;
    Ort::MemoryInfo memInfo{
        Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault)};
    WordPieceTokenizer tokenizer;

    std::vector<std::string> inputNames;
    std::vector<std::string> outputNames;
    std::vector<const char*> inputNamesC;
    std::vector<const char*> outputNamesC;

    Impl(const std::filesystem::path& modelPath,
         const std::filesystem::path& vocabPath)
        : env(ORT_LOGGING_LEVEL_WARNING, "contextcache"),
          tokenizer(vocabPath) {
        options.SetIntraOpNumThreads(
            std::max(1u, std::thread::hardware_concurrency() / 2));
        options.SetGraphOptimizationLevel(
            GraphOptimizationLevel::ORT_ENABLE_EXTENDED);
        session = std::make_unique<Ort::Session>(
            env, modelPath.c_str(), options);

        Ort::AllocatorWithDefaultOptions alloc;
        for (std::size_t i = 0; i < session->GetInputCount(); ++i) {
            auto name = session->GetInputNameAllocated(i, alloc);
            inputNames.emplace_back(name.get());
        }
        for (std::size_t i = 0; i < session->GetOutputCount(); ++i) {
            auto name = session->GetOutputNameAllocated(i, alloc);
            outputNames.emplace_back(name.get());
        }
        for (const auto& n : inputNames)  inputNamesC.push_back(n.c_str());
        for (const auto& n : outputNames) outputNamesC.push_back(n.c_str());
    }

    // Run the model on a padded batch. Returns [batch, seq, hidden] as the
    // last-hidden-state tensor. Caller does mean pooling + L2 normalize.
    std::vector<std::vector<float>> runBatch(
        const std::vector<std::vector<int64_t>>& idsPerRow,
        int seqLen) {

        const int64_t batchN = static_cast<int64_t>(idsPerRow.size());
        std::vector<int64_t> flatIds(batchN * seqLen, tokenizer.padId());
        std::vector<int64_t> attentionMask(batchN * seqLen, 0);
        std::vector<int64_t> tokenType(batchN * seqLen, 0);

        for (int64_t i = 0; i < batchN; ++i) {
            const auto& row = idsPerRow[i];
            for (int64_t j = 0; j < static_cast<int64_t>(row.size()); ++j) {
                flatIds[i * seqLen + j] = row[j];
                attentionMask[i * seqLen + j] = 1;
            }
        }

        std::array<int64_t, 2> shape{batchN, seqLen};
        std::vector<Ort::Value> inputs;
        inputs.emplace_back(Ort::Value::CreateTensor<int64_t>(
            memInfo, flatIds.data(), flatIds.size(), shape.data(), 2));
        inputs.emplace_back(Ort::Value::CreateTensor<int64_t>(
            memInfo, attentionMask.data(), attentionMask.size(),
            shape.data(), 2));
        if (inputNames.size() >= 3) {
            inputs.emplace_back(Ort::Value::CreateTensor<int64_t>(
                memInfo, tokenType.data(), tokenType.size(),
                shape.data(), 2));
        }

        auto out = session->Run(
            Ort::RunOptions{nullptr},
            inputNamesC.data(), inputs.data(), inputs.size(),
            outputNamesC.data(), 1);
        auto info = out[0].GetTensorTypeAndShapeInfo();
        auto dims = info.GetShape();
        if (dims.size() != 3) throw std::runtime_error("unexpected output rank");
        int64_t hidden = dims[2];
        const float* raw = out[0].GetTensorData<float>();

        // Mean-pool over tokens using attention mask, then L2 normalize.
        std::vector<std::vector<float>> result(batchN);
        for (int64_t i = 0; i < batchN; ++i) {
            std::vector<float> pooled(hidden, 0.0f);
            int64_t n = 0;
            for (int64_t j = 0; j < seqLen; ++j) {
                if (attentionMask[i * seqLen + j] == 0) continue;
                const float* v = raw + (i * seqLen + j) * hidden;
                for (int64_t k = 0; k < hidden; ++k) pooled[k] += v[k];
                n++;
            }
            if (n == 0) n = 1;
            float norm = 0.0f;
            for (int64_t k = 0; k < hidden; ++k) {
                pooled[k] /= static_cast<float>(n);
                norm += pooled[k] * pooled[k];
            }
            norm = std::sqrt(norm);
            if (norm > 1e-12f) for (auto& x : pooled) x /= norm;
            result[i] = std::move(pooled);
        }
        return result;
    }
};

Embedder::Embedder(const std::filesystem::path& modelPath,
                   const std::filesystem::path& vocabPath)
    : impl_(std::make_unique<Impl>(modelPath, vocabPath)) {}

Embedder::~Embedder() = default;

std::vector<float> Embedder::embed(std::string_view text) {
    auto ids = impl_->tokenizer.tokenize(text, kMaxTokens);
    std::vector<std::vector<int64_t>> batch = {std::move(ids)};
    auto out = impl_->runBatch(batch, static_cast<int>(batch[0].size()));
    return std::move(out[0]);
}

std::vector<std::vector<float>> Embedder::embedBatch(
    const std::vector<std::string>& texts) {
    std::vector<std::vector<float>> result;
    result.reserve(texts.size());
    if (texts.empty()) return result;

    constexpr int kMicroBatch = 16;
    for (std::size_t off = 0; off < texts.size(); off += kMicroBatch) {
        std::size_t n = std::min<std::size_t>(kMicroBatch, texts.size() - off);
        std::vector<std::vector<int64_t>> ids(n);
        int seqLen = 0;
        for (std::size_t i = 0; i < n; ++i) {
            ids[i] = impl_->tokenizer.tokenize(texts[off + i], kMaxTokens);
            seqLen = std::max<int>(seqLen, static_cast<int>(ids[i].size()));
        }
        auto out = impl_->runBatch(ids, seqLen);
        for (auto& v : out) result.push_back(std::move(v));
    }
    return result;
}

std::string vectorToJsonArray(const std::vector<float>& v) {
    std::string out;
    out.reserve(v.size() * 12);
    out.push_back('[');
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i) out.push_back(',');
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%.6f", v[i]);
        out += buf;
    }
    out.push_back(']');
    return out;
}

}
