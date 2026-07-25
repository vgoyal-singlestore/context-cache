#include "config.h"

#include <fstream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace cc {

using json = nlohmann::json;

namespace {

template <typename T>
void assignIfPresent(const json& j, const char* key, T& out) {
    if (j.contains(key) && !j[key].is_null()) {
        out = j[key].get<T>();
    }
}

std::vector<std::string> readStringVec(const json& j, const char* key,
                                       std::vector<std::string> fallback) {
    if (!j.contains(key)) return fallback;
    std::vector<std::string> out;
    for (const auto& v : j[key]) out.push_back(v.get<std::string>());
    return out;
}

}

Config loadConfig(const std::filesystem::path& configPath) {
    std::ifstream f(configPath);
    if (!f) {
        throw std::runtime_error("cannot open config file: " + configPath.string());
    }
    json j;
    f >> j;

    Config c;

    if (j.contains("repository")) {
        const auto& r = j["repository"];
        if (r.contains("root")) c.repository.root = r["root"].get<std::string>();
        c.repository.exclude = readStringVec(r, "exclude", {});
        c.repository.extensions = readStringVec(r, "extensions",
            {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp"});
        assignIfPresent(r, "max_file_bytes", c.repository.max_file_bytes);
    }
    if (j.contains("indexing")) {
        const auto& r = j["indexing"];
        assignIfPresent(r, "lines_per_chunk", c.indexing.lines_per_chunk);
        assignIfPresent(r, "overlap_lines", c.indexing.overlap_lines);
        assignIfPresent(r, "max_chunk_chars", c.indexing.max_chunk_chars);
        assignIfPresent(r, "index_git", c.indexing.index_git);
        assignIfPresent(r, "git_max_commits", c.indexing.git_max_commits);
        assignIfPresent(r, "embed_enabled", c.indexing.embed_enabled);
        assignIfPresent(r, "embed_model_dir", c.indexing.embed_model_dir);
        assignIfPresent(r, "embed_batch_size", c.indexing.embed_batch_size);
    }
    if (j.contains("retrieval")) {
        const auto& r = j["retrieval"];
        assignIfPresent(r, "max_exact_identifiers", c.retrieval.max_exact_identifiers);
        assignIfPresent(r, "max_code_candidates", c.retrieval.max_code_candidates);
        assignIfPresent(r, "max_comment_candidates", c.retrieval.max_comment_candidates);
        assignIfPresent(r, "max_history_candidates", c.retrieval.max_history_candidates);
    }
    if (j.contains("compiler")) {
        const auto& r = j["compiler"];
        assignIfPresent(r, "max_prompt_tokens", c.compiler.max_prompt_tokens);
        assignIfPresent(r, "max_code_chunks", c.compiler.max_code_chunks);
        assignIfPresent(r, "max_test_chunks", c.compiler.max_test_chunks);
        assignIfPresent(r, "max_history_items", c.compiler.max_history_items);
        assignIfPresent(r, "max_chunks_per_file", c.compiler.max_chunks_per_file);
    }
    if (j.contains("database")) {
        const auto& r = j["database"];
        assignIfPresent(r, "host", c.database.host);
        assignIfPresent(r, "port", c.database.port);
        assignIfPresent(r, "database", c.database.database);
        assignIfPresent(r, "user", c.database.user);
        assignIfPresent(r, "password", c.database.password);
    }
    if (j.contains("output")) {
        const auto& r = j["output"];
        if (r.contains("dir")) c.output.dir = r["dir"].get<std::string>();
    }
    if (j.contains("llm")) {
        const auto& r = j["llm"];
        assignIfPresent(r, "enabled", c.llm.enabled);
        assignIfPresent(r, "provider", c.llm.provider);
        assignIfPresent(r, "model_id", c.llm.model_id);
        assignIfPresent(r, "region", c.llm.region);
        assignIfPresent(r, "max_tokens", c.llm.max_tokens);
        assignIfPresent(r, "temperature", c.llm.temperature);
        assignIfPresent(r, "timeout_seconds", c.llm.timeout_seconds);
    }

    if (c.repository.root.empty()) {
        throw std::runtime_error("config missing repository.root");
    }

    return c;
}

std::filesystem::path findConfigFile() {
    namespace fs = std::filesystem;
    fs::path cwd = fs::current_path();
    for (fs::path p = cwd; !p.empty(); p = p.parent_path()) {
        fs::path candidate = p / ".contextcache.json";
        if (fs::exists(candidate)) return candidate;
        if (p == p.root_path()) break;
    }
    throw std::runtime_error(".contextcache.json not found in " + cwd.string() +
                             " or any parent directory");
}

}
