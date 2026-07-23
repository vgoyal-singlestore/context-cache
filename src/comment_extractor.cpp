#include "comment_extractor.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace cc {

namespace {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime  = 1099511628211ULL;

std::string fnv1a64Hex(std::string_view s) {
    std::uint64_t h = kFnvOffset;
    for (unsigned char c : s) { h ^= c; h *= kFnvPrime; }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016lx", static_cast<unsigned long>(h));
    return std::string(buf);
}

bool containsCI(const std::string& hay, const char* needle) {
    std::string a = hay;
    std::transform(a.begin(), a.end(), a.begin(),
                   [](unsigned char c){ return std::tolower(c); });
    std::string b = needle;
    std::transform(b.begin(), b.end(), b.begin(),
                   [](unsigned char c){ return std::tolower(c); });
    return a.find(b) != std::string::npos;
}

// Very simple C++ comment extractor. Aware of string literals so we don't
// mistake a "//foo" inside a string for a comment. Ignores raw strings and
// escape corner cases — good enough for MVP.
struct Extractor {
    const std::string& src;
    std::size_t pos = 0;
    int line = 1;

    // Returns the 1-based line for the current position.
    int currentLine() const { return line; }
    char peek(std::size_t off = 0) const {
        return pos + off < src.size() ? src[pos + off] : '\0';
    }
    void advance() {
        if (pos >= src.size()) return;
        if (src[pos] == '\n') line++;
        pos++;
    }

    void skipStringLiteral(char quote) {
        advance();  // opening quote
        while (pos < src.size()) {
            char c = src[pos];
            if (c == '\\') { advance(); if (pos < src.size()) advance(); continue; }
            if (c == quote) { advance(); return; }
            if (c == '\n') return;  // recover from unterminated strings
            advance();
        }
    }

    struct RawComment {
        int start_line;
        int end_line;
        std::string text;
        CommentKind kind;
    };

    std::vector<RawComment> run() {
        std::vector<RawComment> out;
        while (pos < src.size()) {
            char c = peek();
            if (c == '"' || c == '\'') { skipStringLiteral(c); continue; }
            if (c == '/' && peek(1) == '/') {
                int startLine = line;
                std::size_t startPos = pos;
                // include entire line up to newline
                while (pos < src.size() && src[pos] != '\n') advance();
                int endLine = line;
                RawComment rc;
                rc.start_line = startLine;
                rc.end_line = endLine;
                rc.text = src.substr(startPos, pos - startPos);
                rc.kind = CommentKind::Line;
                out.push_back(std::move(rc));
                continue;
            }
            if (c == '/' && peek(1) == '*') {
                int startLine = line;
                std::size_t startPos = pos;
                bool doc = peek(2) == '*' || peek(2) == '!';
                advance(); advance();  // consume "/*"
                while (pos < src.size()) {
                    if (peek() == '*' && peek(1) == '/') {
                        advance(); advance();
                        break;
                    }
                    advance();
                }
                int endLine = line;
                RawComment rc;
                rc.start_line = startLine;
                rc.end_line = endLine;
                rc.text = src.substr(startPos, pos - startPos);
                rc.kind = doc ? CommentKind::Doc : CommentKind::Block;
                out.push_back(std::move(rc));
                continue;
            }
            advance();
        }
        return out;
    }
};

bool isHighValue(const std::string& text, bool isTodo) {
    if (isTodo) return true;
    // Heuristic: mentions of invariants, must, warning, xxx, hack, fixme,
    // do not, callers, thread-safe, deadlock, danger, race, careful.
    static const char* signals[] = {
        "invariant","must","warning","hack","danger","race",
        "deadlock","thread-safe","thread safe","caller","not thread",
        "careful","note:","NB:","assumes","precondition","postcondition"
    };
    for (const char* s : signals) if (containsCI(text, s)) return true;
    return false;
}

bool isTodoish(const std::string& text) {
    static const char* markers[] = {"TODO","FIXME","XXX","HACK","BUG"};
    for (const char* s : markers) {
        std::string a = text, b = s;
        std::transform(a.begin(), a.end(), a.begin(),
                       [](unsigned char c){ return std::toupper(c); });
        if (a.find(b) != std::string::npos) return true;
    }
    return false;
}

// Trim leading/trailing whitespace and strip the comment delimiters (// or /* */)
// so we index the actual content, not the /*.
std::string cleanCommentText(std::string_view text) {
    std::string s(text);
    if (s.rfind("//", 0) == 0) s = s.substr(2);
    else if (s.size() >= 4 && s.substr(0, 2) == "/*" &&
             s.substr(s.size() - 2, 2) == "*/") {
        s = s.substr(2, s.size() - 4);
    }
    // Trim
    std::size_t a = s.find_first_not_of(" \t\r\n*");
    std::size_t b = s.find_last_not_of(" \t\r\n*");
    if (a == std::string::npos) return "";
    return s.substr(a, b - a + 1);
}

}

std::vector<CodeComment> CommentExtractor::extract(
    const RepositoryFile& file,
    const std::string& content,
    const std::vector<CodeChunk>& chunks) const {

    std::vector<CodeComment> out;
    Extractor ex{content, 0, 1};
    auto raw = ex.run();

    for (const auto& r : raw) {
        std::string cleaned = cleanCommentText(r.text);
        // Drop tiny noise like // clang-format off or single-word comments.
        if (cleaned.size() < 8) continue;
        bool todo = isTodoish(r.text);

        CodeComment cc;
        cc.file_path = file.relative_path;
        cc.start_line = r.start_line;
        cc.end_line = r.end_line;
        cc.content = cleaned;
        cc.kind_str = (r.kind == CommentKind::Doc)   ? "doc"
                    : (r.kind == CommentKind::Block) ? "block"
                                                     : "line";
        cc.is_todo = todo;
        cc.is_high_value = isHighValue(r.text, todo) ||
                           r.kind == CommentKind::Doc ||
                           cleaned.size() > 60;
        cc.comment_id = fnv1a64Hex(file.relative_path) + "_" +
                        std::to_string(r.start_line);

        // Attach to any chunk whose line range contains the start line.
        for (const auto& ch : chunks) {
            if (r.start_line >= ch.start_line && r.start_line <= ch.end_line) {
                cc.attached_chunk_key = ch.chunk_key;
                break;
            }
        }
        out.push_back(std::move(cc));
    }
    return out;
}

}
