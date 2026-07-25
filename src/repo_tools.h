#pragma once

#include <filesystem>
#include <string>

namespace cc {

// Safe, allow-listed filesystem tools that Claude can call in an agentic
// loop. Every path argument is validated to stay under `root_`; no shell
// interpolation is performed on Claude-supplied strings.
class RepoTools {
public:
    explicit RepoTools(const std::filesystem::path& root);

    // Anthropic-compatible tool schemas (JSON string) so callers can hand
    // them to LlmClient::complete.
    static std::string schemaGrepRepo();
    static std::string schemaReadFile();
    static std::string schemaListDir();
    static std::string schemaSearchFiles();

    // Dispatch by tool name; input is the JSON object Claude produced.
    // Returns the string to feed back as tool_result content. On tool
    // error, sets *isError=true.
    std::string dispatch(const std::string& toolName,
                         const std::string& jsonInput,
                         bool* isError);

private:
    std::filesystem::path root_;

    // Validate that `p` (relative or absolute) resolves to a location
    // under root_. Returns absolute path or throws.
    std::filesystem::path resolveWithinRoot(const std::string& p) const;

    // Individual tool impls.
    std::string grepRepo(const std::string& pattern,
                         const std::string& path,
                         int maxLines,
                         bool caseInsensitive);
    std::string readFile(const std::string& path, int startLine, int endLine);
    std::string listDir(const std::string& path, int maxEntries);
    std::string searchFiles(const std::string& pattern, int maxHits);
};

}
