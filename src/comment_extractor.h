#pragma once

#include <string>
#include <vector>

#include "chunker.h"
#include "scanner.h"

namespace cc {

enum class CommentKind {
    Line,
    Block,
    Doc
};

struct CodeComment {
    std::string comment_id;
    std::string file_path;
    int start_line = 0;
    int end_line = 0;
    std::string content;
    std::string attached_chunk_key;   // empty if no chunk contains it
    std::string kind_str;             // "line" | "block" | "doc"
    bool is_todo = false;
    bool is_high_value = false;
};

class CommentExtractor {
public:
    std::vector<CodeComment> extract(
        const RepositoryFile& file,
        const std::string& content,
        const std::vector<CodeChunk>& chunks) const;
};

}
