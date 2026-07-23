#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "config.h"
#include "jira_parser.h"
#include "retriever.h"

namespace cc {

struct CompiledPrompt {
    std::string text;
    std::size_t estimated_tokens = 0;
    std::vector<std::string> selected_chunk_keys;
    std::vector<std::string> selected_files;
    std::size_t excluded_candidate_count = 0;
};

class PromptCompiler {
public:
    explicit PromptCompiler(const CompilerConfig& config);

    CompiledPrompt compile(const JiraTask& jira,
                           const std::vector<RetrievalCandidate>& ranked);

private:
    const CompilerConfig& cfg_;
};

std::size_t estimateTokens(const std::string& text);

}
