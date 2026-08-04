#include "prompt_compiler.h"

#include <algorithm>
#include <sstream>
#include <unordered_map>

namespace cc {

// ~4 chars per token is the doc's estimator for MVP budgeting (§3.3).
std::size_t estimateTokens(const std::string& text) {
    return (text.size() + 3) / 4;
}

PromptCompiler::PromptCompiler(const CompilerConfig& config) : cfg_(config) {}

namespace {

std::string renderHeader(const JiraTask& jira) {
    std::ostringstream os;
    os << "# ROLE\n";
    os << "You are a senior C++ engineer investigating a Jira ticket in the "
          "MemSQL/SingleStore repository. Use the supplied repository evidence "
          "as your primary context. Do not invent files, symbols, behavior, "
          "or call paths.\n\n";
    os << "# JIRA\n";
    if (!jira.title.empty()) os << "Title: " << jira.title << "\n";
    if (!jira.description.empty()) {
        os << "Description:\n" << jira.description;
        if (jira.description.back() != '\n') os << "\n";
    }
    os << "\n";
    return os.str();
}

std::string renderSignals(const JiraTask& jira) {
    std::ostringstream os;
    os << "# EXTRACTED TASK SIGNALS\n";
    auto dump = [&](const char* label, const std::vector<std::string>& v,
                    std::size_t cap) {
        if (v.empty()) return;
        os << label << ":\n";
        std::size_t n = std::min(cap, v.size());
        for (std::size_t i = 0; i < n; ++i) os << "- " << v[i] << "\n";
        os << "\n";
    };
    dump("Jira keys",    jira.jira_keys,      10);
    dump("Identifiers",  jira.identifiers,    20);
    dump("Phrases",      jira.phrases,        10);
    dump("Errors",       jira.error_messages, 10);
    dump("Keywords",     jira.keywords,       15);
    return os.str();
}

std::string renderCandidate(const RetrievalCandidate& c) {
    std::ostringstream os;
    os << "## " << c.file_path << ":" << c.start_line << "-" << c.end_line
       << (c.is_test ? "  (TEST)" : "") << "\n";
    os << "Score: " << c.score << "\n";
    if (!c.reasons.empty()) {
        os << "Why selected:\n";
        std::size_t n = std::min<std::size_t>(4, c.reasons.size());
        for (std::size_t i = 0; i < n; ++i) os << "- " << c.reasons[i] << "\n";
    }
    os << "```cpp\n";
    os << c.content;
    if (c.content.empty() || c.content.back() != '\n') os << "\n";
    // Guard: if the chunk content itself contains a stray ``` we would
    // close the fence early. Not worth stripping — the reader still sees
    // sensible text. Just make sure the outer fence is on its own line.
    os << "```\n\n";
    return os.str();
}

std::string renderFooter() {
    return
        "# REQUIRED ANALYSIS\n"
        "1. Interpret the Jira in the context of the MemSQL codebase.\n"
        "2. Identify the likely subsystem.\n"
        "3. Rank root-cause hypotheses.\n"
        "4. Cite evidence using file paths and line ranges from the "
              "chunks above (never invent them).\n"
        "5. Identify likely files and symbols to modify.\n"
        "6. Produce a minimal implementation plan.\n"
        "7. Produce a regression-test plan.\n"
        "8. State uncertainties and missing evidence explicitly.\n"
        "\n"
        "# GROUNDING RULES — read carefully\n"
        "You are graded on evidence discipline, not eloquence. A shorter\n"
        "answer that cites less but never hallucinates outscores a longer\n"
        "answer with speculative details.\n"
        "\n"
        "1. **Cite only from the RELEVANT CODE and RELATED TESTS sections\n"
        "   above.** Any file path, function name, class name, field name,\n"
        "   or line range you mention MUST appear verbatim in one of the\n"
        "   chunks in this prompt. If it doesn't, do not name it.\n"
        "\n"
        "2. **Explicitly label every inference.** When you extrapolate\n"
        "   from the evidence (e.g. \"this suggests\", \"likely\",\n"
        "   \"probably\", \"the fix would be\"), prefix the claim with\n"
        "   `[inference]`. When you're citing evidence directly, prefix\n"
        "   with `[evidence: file:lines]`. Mixing the two without\n"
        "   labelling is a grading failure.\n"
        "\n"
        "3. **Do not reconstruct code that isn't shown.** If you need to\n"
        "   describe a function's body but the chunk only shows the\n"
        "   signature, say \"body not shown in evidence\" — don't invent\n"
        "   what it might contain.\n"
        "\n"
        "4. **Missing evidence is a valid answer.** If the chunks do not\n"
        "   contain the specific code needed to be confident, say so.\n"
        "   List what would need to be inspected. Do not fill the gap\n"
        "   with plausible guesses.\n"
        "\n"
        "5. **Prefer changes consistent with existing code and tests.**\n";
}

}

CompiledPrompt PromptCompiler::compile(
    const JiraTask& jira,
    const std::vector<RetrievalCandidate>& ranked) {

    CompiledPrompt out;

    std::string header  = renderHeader(jira);
    std::string signals = renderSignals(jira);
    std::string footer  = renderFooter();

    // Reserve budget for header/signals/footer; the rest is for evidence.
    std::size_t reserved = estimateTokens(header) + estimateTokens(signals) +
                           estimateTokens(footer);
    std::size_t total_budget = cfg_.max_prompt_tokens > reserved
        ? cfg_.max_prompt_tokens - reserved : 0;

    // Split candidates into implementation vs test buckets.
    std::vector<const RetrievalCandidate*> impls, tests;
    for (const auto& c : ranked) {
        (c.is_test ? tests : impls).push_back(&c);
    }

    // Reserve ~15% of the evidence budget for tests. Doc §12.3 says
    // tests should get 10–15%. Keeps at least one strong test from being
    // squeezed out by impl chunks.
    std::size_t test_budget = total_budget / 7;
    std::size_t impl_budget = total_budget - test_budget;

    std::unordered_map<std::string, int> perFile;
    std::size_t used_impl = 0;
    std::size_t used_test = 0;
    std::ostringstream code_section;
    code_section << "# RELEVANT CODE\n";
    int impl_added = 0;

    // Track already-selected line ranges per file so we can drop
    // overlapping lower-ranked chunks (e.g. 1786-1905 and 1891-2010 in
    // the same file). A lower-ranked chunk that overlaps a survivor by
    // more than 25 lines is redundant — its content is already covered.
    std::unordered_map<std::string, std::vector<std::pair<int,int>>> selectedRanges;
    auto overlapsSelected = [&](const std::string& file, int a, int b) {
        auto it = selectedRanges.find(file);
        if (it == selectedRanges.end()) return false;
        for (const auto& [x, y] : it->second) {
            int lo = std::max(a, x), hi = std::min(b, y);
            // Any overlap at all — chunker's 15-line overlap between
            // adjacent windows means any pair from the same file that
            // share even one line is redundant.
            if (hi >= lo) return true;
        }
        return false;
    };

    for (const auto* c : impls) {
        if (impl_added >= cfg_.max_code_chunks) break;
        if (perFile[c->file_path] >= cfg_.max_chunks_per_file) continue;
        if (overlapsSelected(c->file_path, c->start_line, c->end_line)) continue;
        std::string block = renderCandidate(*c);
        std::size_t cost = estimateTokens(block);
        if (used_impl + cost > impl_budget) break;
        code_section << block;
        used_impl += cost;
        impl_added++;
        perFile[c->file_path]++;
        selectedRanges[c->file_path].emplace_back(c->start_line, c->end_line);
        out.selected_chunk_keys.push_back(c->chunk_key);
        out.selected_files.push_back(c->file_path);
    }

    std::ostringstream test_section;
    test_section << "# RELATED TESTS\n";
    int test_added = 0;
    bool wrote_any_test = false;
    for (const auto* c : tests) {
        if (test_added >= cfg_.max_test_chunks) break;
        if (perFile[c->file_path] >= cfg_.max_chunks_per_file) continue;
        if (overlapsSelected(c->file_path, c->start_line, c->end_line)) continue;
        std::string block = renderCandidate(*c);
        std::size_t cost = estimateTokens(block);
        // Test bucket first tries its own reserved slice; then rolls into
        // the unused impl budget if there's headroom.
        std::size_t combined_used = used_impl + used_test;
        if (used_test + cost > test_budget &&
            combined_used + cost > total_budget) break;
        test_section << block;
        used_test += cost;
        test_added++;
        perFile[c->file_path]++;
        selectedRanges[c->file_path].emplace_back(c->start_line, c->end_line);
        out.selected_chunk_keys.push_back(c->chunk_key);
        out.selected_files.push_back(c->file_path);
        wrote_any_test = true;
    }
    if (!wrote_any_test) {
        test_section << "_No related tests found in retrieval._\n\n";
    }

    // De-dup the file list.
    std::sort(out.selected_files.begin(), out.selected_files.end());
    out.selected_files.erase(
        std::unique(out.selected_files.begin(), out.selected_files.end()),
        out.selected_files.end());

    out.excluded_candidate_count = (impls.size() + tests.size()) -
                                   (impl_added + test_added);

    std::ostringstream all;
    all << header << signals << code_section.str() << test_section.str() << footer;
    out.text = all.str();
    out.estimated_tokens = estimateTokens(out.text);
    return out;
}

}
