#include "chunker.h"

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <string_view>

namespace cc {

namespace {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime  = 1099511628211ULL;

std::string fnv1a64Hex(std::string_view s) {
    std::uint64_t h = kFnvOffset;
    for (unsigned char c : s) {
        h ^= c;
        h *= kFnvPrime;
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016lx", static_cast<unsigned long>(h));
    return std::string(buf);
}

std::vector<std::size_t> findLineStarts(const std::string& s) {
    std::vector<std::size_t> starts;
    starts.push_back(0);
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\n' && i + 1 < s.size()) {
            starts.push_back(i + 1);
        }
    }
    return starts;
}

}

Chunker::Chunker(const IndexingConfig& config) : cfg_(config) {}

std::vector<CodeChunk> Chunker::chunk(const RepositoryFile& file,
                                      const std::string& content) const {
    std::vector<CodeChunk> out;
    if (content.empty()) return out;

    auto lineStarts = findLineStarts(content);
    const int totalLines = static_cast<int>(lineStarts.size());

    const int window = std::max(1, cfg_.lines_per_chunk);
    const int overlap = std::clamp(cfg_.overlap_lines, 0, window - 1);
    const int step = window - overlap;

    for (int startLine = 0; startLine < totalLines; startLine += step) {
        int endLine = std::min(startLine + window, totalLines);

        std::size_t startOffset = lineStarts[startLine];
        std::size_t endOffset =
            (endLine < totalLines) ? lineStarts[endLine] : content.size();

        std::size_t len = endOffset - startOffset;
        if (len > cfg_.max_chunk_chars) len = cfg_.max_chunk_chars;

        CodeChunk c;
        c.file_path = file.relative_path;
        c.start_line = startLine + 1;
        c.end_line = endLine;
        c.content.assign(content.data() + startOffset, len);
        c.is_test = file.is_test;
        c.chunk_key = fnv1a64Hex(file.relative_path) + "_" +
                      std::to_string(c.start_line) + "_" +
                      std::to_string(c.end_line);
        out.push_back(std::move(c));

        if (endLine >= totalLines) break;
    }

    return out;
}

}
