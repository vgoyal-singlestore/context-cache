#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace cc {

struct RepositoryConfig {
    std::filesystem::path root;
    std::vector<std::string> exclude;
    std::vector<std::string> extensions;
    std::size_t max_file_bytes = 2'000'000;
};

struct IndexingConfig {
    int lines_per_chunk = 120;
    int overlap_lines = 15;
    std::size_t max_chunk_chars = 20'000;
    bool index_git = true;
    int git_max_commits = 5000;

    // Local vector search (on by default). Embeds chunks + high-value
    // comments at index time via ONNX Runtime. `embed_model_dir` must
    // contain model.onnx and vocab.txt (bge-small-en-v1.5 by default).
    // Set false only to skip embedding cost / when the model isn't present.
    bool embed_enabled = true;
    std::string embed_model_dir = "models/bge-small-en-v1.5";
    int embed_batch_size = 32;
    int embed_batch_flush_ms = 0;  // reserved
};

struct RetrievalConfig {
    int max_exact_identifiers = 6;
    int max_code_candidates = 60;
    int max_comment_candidates = 20;
    int max_history_candidates = 10;
};

struct CompilerConfig {
    std::size_t max_prompt_tokens = 20'000;
    int max_code_chunks = 18;
    int max_test_chunks = 5;
    int max_history_items = 3;
    int max_chunks_per_file = 4;
};

struct LlmConfigBlock {
    bool enabled = false;
    std::string provider = "bedrock";
    std::string model_id = "anthropic.claude-sonnet-4-5-20250929-v1:0";
    std::string region = "us-east-1";
    int max_tokens = 4096;
    double temperature = 0.0;
    int timeout_seconds = 120;
};

struct DatabaseConfig {
    std::string host = "127.0.0.1";
    int port = 3306;
    std::string database = "contextcache";
    std::string user = "root";
    std::string password;
};

struct OutputConfig {
    std::filesystem::path dir = ".contextcache/output";
};

struct Config {
    RepositoryConfig repository;
    IndexingConfig indexing;
    RetrievalConfig retrieval;
    CompilerConfig compiler;
    DatabaseConfig database;
    OutputConfig output;
    LlmConfigBlock llm;
};

Config loadConfig(const std::filesystem::path& configPath);

std::filesystem::path findConfigFile();

}
