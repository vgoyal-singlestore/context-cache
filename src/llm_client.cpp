#include "llm_client.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>
#include <stdexcept>

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include "aws_sigv4.h"

namespace cc {

namespace {

using json = nlohmann::json;

// Call curl_global_init at most once per process. libcurl thread-safety
// story is not great; single init + single client instance per run is
// fine for our use.
void ensureCurlInit() {
    static std::once_flag once;
    std::call_once(once, [] {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

std::size_t writeCb(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

std::string bedrockHost(const std::string& region) {
    return "bedrock-runtime." + region + ".amazonaws.com";
}

// URL-encode a path segment for the model id. The Bedrock URL contains
// characters like ':' in "anthropic.claude-...v1:0" which curl handles
// fine unescaped, but we do the safe thing.
std::string urlEncode(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~' || c == '/') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

}

struct LlmClient::Impl {
    LlmConfig cfg;
    aws::Credentials creds;

    explicit Impl(const LlmConfig& c) : cfg(c) {
        if (cfg.provider != "bedrock") {
            throw std::runtime_error("unsupported llm provider: " + cfg.provider);
        }
        ensureCurlInit();
        creds = aws::resolveCredentials();
    }

    // Build the JSON body for one Bedrock invocation. Handles plain-text
    // messages, tool_use assistant replies, and tool_result user replies.
    static std::string buildBody(const LlmConfig& cfg,
                                 const std::string& system,
                                 const std::vector<LlmMessage>& messages,
                                 const std::vector<LlmTool>& tools) {
        json body;
        body["anthropic_version"] = "bedrock-2023-05-31";
        body["max_tokens"] = cfg.max_tokens;
        // Newer Anthropic models (Opus 4.7+, some Sonnets) reject
        // `temperature` — Bedrock returns 400 "temperature is deprecated".
        // Omit it entirely; the model uses its default (deterministic
        // enough for our judge and Jira-parse use cases).
        if (cfg.temperature > 0.0) body["temperature"] = cfg.temperature;
        if (!system.empty()) body["system"] = system;

        json msgArr = json::array();
        for (const auto& m : messages) {
            json contentArr = json::array();
            for (const auto& b : m.content) {
                if (b.kind == "text") {
                    contentArr.push_back({{"type","text"},{"text",b.text}});
                } else if (b.kind == "tool_use") {
                    json inp;
                    try { inp = json::parse(b.tool_input); }
                    catch (...) { inp = b.tool_input; }
                    contentArr.push_back({
                        {"type","tool_use"},
                        {"id",b.tool_id},
                        {"name",b.tool_name},
                        {"input",inp},
                    });
                } else if (b.kind == "tool_result") {
                    contentArr.push_back({
                        {"type","tool_result"},
                        {"tool_use_id",b.tool_id},
                        {"content",b.text},
                        {"is_error",b.is_error},
                    });
                }
            }
            msgArr.push_back({{"role", m.role}, {"content", contentArr}});
        }
        body["messages"] = msgArr;

        if (!tools.empty()) {
            json toolArr = json::array();
            for (const auto& t : tools) {
                json schema;
                try { schema = json::parse(t.input_schema); }
                catch (...) { schema = json::object(); }
                toolArr.push_back({
                    {"name", t.name},
                    {"description", t.description},
                    {"input_schema", schema},
                });
            }
            body["tools"] = toolArr;
        }
        return body.dump();
    }

    LlmResponse doInvoke(const std::string& system,
                         const std::vector<LlmMessage>& messages,
                         const std::vector<LlmTool>& tools) {
        std::string bodyStr = buildBody(cfg, system, messages, tools);

        std::string host = bedrockHost(cfg.region);
        std::string encodedModel = urlEncode(cfg.model_id);
        std::string path = "/model/" + encodedModel + "/invoke";
        std::string url  = "https://" + host + path;

        // SigV4 canonical URI needs the path components *double-encoded*
        // for non-S3 services: any `%XX` in the encoded path becomes
        // `%25XX` again in the canonical string. AWS refuses the request
        // otherwise. (Bedrock model ids contain `:`, so this matters.)
        std::string canonicalPath = path;
        std::string canonical;
        canonical.reserve(canonicalPath.size() * 2);
        for (char c : canonicalPath) {
            if (c == '%') canonical += "%25";
            else canonical.push_back(c);
        }

        std::map<std::string, std::string> headers;
        headers["content-type"] = "application/json";
        headers["accept"] = "application/json";
        aws::signRequestV4(creds, cfg.region, "bedrock",
                           "POST", host, canonical, /*query=*/"", bodyStr, headers);

        CURL* curl = curl_easy_init();
        if (!curl) throw std::runtime_error("curl_easy_init failed");

        curl_slist* hdrs = nullptr;
        for (const auto& [k, v] : headers) {
            hdrs = curl_slist_append(hdrs, (k + ": " + v).c_str());
        }

        std::string resp;
        long httpCode = 0;
        char errbuf[CURL_ERROR_SIZE] = {0};
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyStr.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(bodyStr.size()));
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(cfg.timeout_seconds));
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

        CURLcode rc = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);

        if (rc != CURLE_OK) {
            throw std::runtime_error(
                "bedrock request failed: " +
                std::string(errbuf[0] ? errbuf : curl_easy_strerror(rc)));
        }
        if (httpCode < 200 || httpCode >= 300) {
            throw std::runtime_error(
                "bedrock returned HTTP " + std::to_string(httpCode) +
                ": " + resp.substr(0, 2000));
        }

        LlmResponse out;
        out.raw = resp;
        try {
            auto parsed = json::parse(resp);
            // Anthropic shape: {"content":[{...blocks...}], "usage":{...},
            // "stop_reason":"end_turn|tool_use|max_tokens|..."}
            if (parsed.contains("content") && parsed["content"].is_array()) {
                for (const auto& block : parsed["content"]) {
                    std::string type = block.value("type", "");
                    LlmContent c;
                    if (type == "text") {
                        c.kind = "text";
                        c.text = block.value("text", "");
                    } else if (type == "tool_use") {
                        c.kind = "tool_use";
                        c.tool_id = block.value("id", "");
                        c.tool_name = block.value("name", "");
                        c.tool_input = block.contains("input")
                            ? block["input"].dump() : std::string("{}");
                    } else {
                        continue;  // unknown block types are dropped
                    }
                    out.content.push_back(std::move(c));
                }
            }
            if (parsed.contains("usage")) {
                out.input_tokens  = parsed["usage"].value("input_tokens", 0);
                out.output_tokens = parsed["usage"].value("output_tokens", 0);
            }
            out.stop_reason = parsed.value("stop_reason", "");
        } catch (const std::exception& e) {
            throw std::runtime_error(
                "bedrock response parse failed: " + std::string(e.what()) +
                " | body: " + resp.substr(0, 1000));
        }
        return out;
    }
};

LlmClient::LlmClient(const LlmConfig& cfg)
    : impl_(std::make_unique<Impl>(cfg)) {}

LlmClient::~LlmClient() = default;

LlmResponse LlmClient::complete(const std::string& system,
                                const std::vector<LlmMessage>& messages,
                                const std::vector<LlmTool>& tools) {
    return impl_->doInvoke(system, messages, tools);
}

LlmResponse LlmClient::ask(const std::string& system,
                           const std::string& userText) {
    std::vector<LlmMessage> ms = { LlmMessage::userText(userText) };
    return impl_->doInvoke(system, ms, {});
}

}
