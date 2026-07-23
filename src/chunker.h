#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "config.h"
#include "scanner.h"

namespace cc {

struct CodeChunk {
    std::string chunk_key;
    std::string file_path;
    int start_line = 0;
    int end_line = 0;
    std::string content;
    bool is_test = false;
};

class Chunker {
public:
    explicit Chunker(const IndexingConfig& config);

    std::vector<CodeChunk> chunk(const RepositoryFile& file,
                                 const std::string& content) const;

private:
    const IndexingConfig& cfg_;
};

}
