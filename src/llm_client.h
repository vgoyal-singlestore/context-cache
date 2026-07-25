#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cc {

struct LlmConfig {
    // Only "bedrock" for now. Future: "anthropic-direct", "openai-compat".
    std::string provider = "bedrock";
    // Bedrock model id, e.g. "anthropic.claude-sonnet-4-5-20250929-v1:0".
    std::string model_id = "anthropic.claude-sonnet-4-5-20250929-v1:0";
    std::string region = "us-east-1";

    // Per-call caps. `max_tokens` maps directly to Anthropic's field.
    int max_tokens = 4096;
    double temperature = 0.0;   // determinism for judge / parser use cases

    // Total wall-time budget for one call, seconds. Bedrock streaming can
    // stall; we don't want a hung command.
    int timeout_seconds = 120;
};

// A message content block. Plain text has kind="text" + text. Tool use
// (assistant asking to run a tool) has kind="tool_use" + tool_id +
// tool_name + tool_input (JSON string). Tool result (user replying with
// output) has kind="tool_result" + tool_id + text.
struct LlmContent {
    std::string kind = "text";
    std::string text;
    std::string tool_id;
    std::string tool_name;
    std::string tool_input;
    bool is_error = false;
};

struct LlmMessage {
    std::string role;                    // "user" or "assistant"
    std::vector<LlmContent> content;     // one or more blocks

    // Convenience constructors.
    static LlmMessage userText(const std::string& s) {
        return {"user", {{"text", s, "", "", "", false}}};
    }
    static LlmMessage assistantText(const std::string& s) {
        return {"assistant", {{"text", s, "", "", "", false}}};
    }
};

// Tool description sent to Claude. `input_schema` is a JSON string (a
// JSON Schema object) describing the tool's arguments.
struct LlmTool {
    std::string name;
    std::string description;
    std::string input_schema;  // JSON string, e.g. {"type":"object","properties":...}
};

struct LlmResponse {
    std::vector<LlmContent> content;   // text + tool_use blocks
    int input_tokens = 0;
    int output_tokens = 0;
    std::string stop_reason;           // "end_turn", "tool_use", "max_tokens", ...
    // Provider-specific extras (JSON string) — for debugging.
    std::string raw;

    // Convenience: concatenate all text blocks.
    std::string textOnly() const {
        std::string s;
        for (const auto& b : content) if (b.kind == "text") s += b.text;
        return s;
    }
    bool wantsToolUse() const { return stop_reason == "tool_use"; }
};

class LlmClient {
public:
    explicit LlmClient(const LlmConfig& cfg);
    ~LlmClient();

    LlmClient(const LlmClient&) = delete;
    LlmClient& operator=(const LlmClient&) = delete;

    // One-shot completion. `system` is optional; messages must alternate
    // user/assistant and end on user. `tools` is optional; when present,
    // Claude may respond with tool_use content blocks that the caller is
    // expected to fulfil and re-send.
    LlmResponse complete(const std::string& system,
                         const std::vector<LlmMessage>& messages,
                         const std::vector<LlmTool>& tools = {});

    // Convenience for the common "single user turn, no tools" case.
    LlmResponse ask(const std::string& system, const std::string& userText);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
