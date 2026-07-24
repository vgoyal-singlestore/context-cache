#include "retriever.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "embedder.h"

namespace cc {

namespace {

// Signal weights per doc §10.4. Kept in one place so tuning is easy.
struct SignalWeights {
    double exact_identifier_match       = 10.0;
    double exact_error_match            =  9.0;
    double exact_comment_phrase         =  8.0;
    double exact_phrase_match           =  7.0;
    double vector_similarity            =  7.0;
    double historical_commit_match      =  6.0;
    double normalized_full_text_score   =  5.0;
    double filename_match               =  4.0;
    double related_test                 =  3.5;
    double attached_comment_to_matched  =  3.0;
    double include_or_header_source     =  2.5;
    double git_cochange                 =  2.5;

    // Noise penalties (subtracted).
    double noise_generated_file         =  6.0;
    double noise_oversized_chunk        =  3.0;
    double noise_relationship_only      =  4.0;
};

std::string joinTerms(const std::vector<std::string>& terms, std::size_t max) {
    std::ostringstream os;
    std::size_t n = std::min(max, terms.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (i) os << " ";
        os << terms[i];
    }
    return os.str();
}

std::vector<std::string> splitIdentifier(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]{
        if (cur.size() >= 2) out.push_back(cur);
        cur.clear();
    };
    for (std::size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') { flush(); continue; }
        if (c == '_' || c == '.' || c == '/' || c == ':') { flush(); continue; }
        bool boundary = false;
        if (i > 0 && !cur.empty()) {
            char p = s[i-1];
            bool pLower = std::islower(static_cast<unsigned char>(p));
            bool cUpper = std::isupper(static_cast<unsigned char>(c));
            if (pLower && cUpper) boundary = true;
        }
        if (boundary) flush();
        cur.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    flush();
    return out;
}

// Normalize scores from a single retrieval path so they're comparable across
// paths. We use max-normalization (divide by the batch max) rather than z-
// scores — MATCH scores are already positive and unbounded.
void normalizeInPlace(std::vector<ChunkSearchHit>& hits) {
    if (hits.empty()) return;
    double m = 0.0;
    for (const auto& h : hits) if (h.score > m) m = h.score;
    if (m <= 0.0) return;
    for (auto& h : hits) h.score /= m;
}

bool looksGenerated(const std::string& path) {
    // §10.5: generated or vendored file penalty.
    static const char* markers[] = {
        "generated", "gen_", "_gen.", "/.gen/",
        "autogen", ".pb.h", ".pb.cc",
        "_generated.", "flatbuffers"
    };
    for (const char* m : markers) if (path.find(m) != std::string::npos) return true;
    return false;
}

}

Retriever::Retriever(const RetrievalConfig& config, SingleStoreClient& db)
    : cfg_(config), db_(db) {}

Retriever::~Retriever() = default;

void Retriever::setEmbedder(std::shared_ptr<Embedder> embedder) {
    embedder_ = std::move(embedder);
}

std::vector<RetrievalCandidate> Retriever::retrieve(const JiraTask& jira) {
    SignalWeights w;

    // Merged candidates keyed by chunk_key.
    std::unordered_map<std::string, RetrievalCandidate> merged;

    auto touch = [&](const ChunkSearchHit& h) -> RetrievalCandidate& {
        auto it = merged.find(h.chunk_key);
        if (it == merged.end()) {
            RetrievalCandidate c;
            c.chunk_key = h.chunk_key;
            c.file_path = h.file_path;
            c.start_line = h.start_line;
            c.end_line = h.end_line;
            c.content = h.content;
            c.is_test = h.is_test;
            auto ins = merged.emplace(h.chunk_key, std::move(c));
            return ins.first->second;
        }
        return it->second;
    };

    // Path 1: exact identifier search. Each identifier queried individually
    // so we can label per-identifier reasons.
    //
    // We fetch a hit budget larger than max_code_candidates so we can
    // detect over-common identifiers (e.g. "SQL", "DB") that match the
    // entire candidate cap and would flood the ranking. When that happens,
    // dampen their signal weight.
    {
        int used = 0;
        for (const auto& id : jira.identifiers) {
            if (used >= cfg_.max_exact_identifiers) break;
            if (id.empty()) continue;
            auto hits = db_.searchChunks(id, cfg_.max_code_candidates);
            normalizeInPlace(hits);
            if (!hits.empty()) {
                // Simple IDF-ish dampener: if this identifier returned as
                // many hits as the fetch cap, treat it as noisy and
                // scale the signal way down. Real IDF would query total
                // chunk count, but this proxy is cheap and works.
                double weight = 1.0;
                if (static_cast<int>(hits.size()) >= cfg_.max_code_candidates) {
                    weight = 0.1;
                }
                for (const auto& h : hits) {
                    auto& c = touch(h);
                    c.signals["exact_identifier_match"] += h.score * weight;
                    c.reasons.push_back("exact identifier: " + id +
                        (weight < 1.0 ? " (dampened: too common)" : ""));
                }
                used++;
            }
            auto subs = splitIdentifier(id);
            if (!subs.empty()) {
                std::string q = joinTerms(subs, 8);
                auto subHits = db_.searchChunks(q, cfg_.max_code_candidates);
                normalizeInPlace(subHits);
                double weight = 1.0;
                if (static_cast<int>(subHits.size()) >= cfg_.max_code_candidates) {
                    weight = 0.1;
                }
                for (const auto& h : subHits) {
                    auto& c = touch(h);
                    c.signals["normalized_full_text_score"] += h.score * weight;
                    c.reasons.push_back("identifier tokens: " + id +
                        (weight < 1.0 ? " (dampened: too common)" : ""));
                }
            }
        }
    }

    // Path 2: phrase search.
    for (const auto& p : jira.phrases) {
        if (p.empty()) continue;
        auto hits = db_.searchChunks(p, cfg_.max_code_candidates);
        normalizeInPlace(hits);
        for (const auto& h : hits) {
            auto& c = touch(h);
            c.signals["exact_phrase_match"] += h.score;
            c.reasons.push_back("phrase: \"" + p + "\"");
        }
    }

    // Path 3: error strings.
    for (const auto& e : jira.error_messages) {
        if (e.empty()) continue;
        auto hits = db_.searchChunks(e, cfg_.max_code_candidates);
        normalizeInPlace(hits);
        for (const auto& h : hits) {
            auto& c = touch(h);
            c.signals["exact_error_match"] += h.score;
            c.reasons.push_back("error string: \"" + e + "\"");
        }
    }

    // Path 4: broad full-text over keywords.
    if (!jira.keywords.empty()) {
        std::string q = joinTerms(jira.keywords, 12);
        auto hits = db_.searchChunks(q, cfg_.max_code_candidates);
        normalizeInPlace(hits);
        for (const auto& h : hits) {
            auto& c = touch(h);
            c.signals["normalized_full_text_score"] += h.score;
            c.reasons.push_back("keywords");
        }
    }

    // Path 5: filename matches. When the Jira mentions "foo.cpp" or
    // "path/to/foo.cpp", give every chunk in that file a flat boost.
    // The prior identifier path already surfaced tokens; this promotes
    // files by exact filename regardless of content match.
    {
        std::unordered_set<std::string> fileHints;
        for (const auto& id : jira.identifiers) {
            if (id.find('.') == std::string::npos) continue;
            std::string bare = id;
            auto slash = bare.rfind('/');
            if (slash != std::string::npos) bare = bare.substr(slash + 1);
            fileHints.insert(bare);
        }
        if (!fileHints.empty()) {
            for (auto& kv : merged) {
                auto& c = kv.second;
                std::string basename = c.file_path;
                auto slash = basename.rfind('/');
                if (slash != std::string::npos) basename = basename.substr(slash + 1);
                if (fileHints.count(basename)) {
                    c.signals["filename_match"] += 1.0;
                    c.reasons.push_back("filename match: " + basename);
                }
            }
        }
    }

    // Path 6: git history. Match Jira terms against commit subjects/bodies;
    // for each hit, boost any candidate chunk whose file was among that
    // commit's changed_files.
    {
        std::vector<std::string> gitQueries;
        for (const auto& id : jira.identifiers) gitQueries.push_back(id);
        for (const auto& p : jira.phrases) gitQueries.push_back(p);
        for (const auto& k : jira.jira_keys) gitQueries.push_back(k);

        std::unordered_map<std::string, double> fileBoost;
        int emitted = 0;
        for (const auto& q : gitQueries) {
            if (q.empty()) continue;
            if (emitted >= cfg_.max_history_candidates) break;
            auto hits = db_.searchCommits(q, cfg_.max_history_candidates);
            double m = 0.0;
            for (const auto& h : hits) if (h.score > m) m = h.score;
            for (const auto& h : hits) {
                double norm = m > 0.0 ? (h.score / m) : 0.0;
                for (const auto& fp : h.changed_files) {
                    fileBoost[fp] += norm;
                }
                emitted++;
                if (emitted >= cfg_.max_history_candidates) break;
            }
        }
        for (auto& kv : merged) {
            auto it = fileBoost.find(kv.second.file_path);
            if (it != fileBoost.end() && it->second > 0.0) {
                kv.second.signals["historical_commit_match"] += it->second;
                kv.second.reasons.push_back(
                    "historical commit changed this file");
            }
        }
    }

    // Path 7: comment search boosts the enclosing chunk when a comment
    // matches Jira terms.
    {
        std::vector<std::string> commentQueries;
        for (const auto& id : jira.identifiers) commentQueries.push_back(id);
        for (const auto& p : jira.phrases) commentQueries.push_back(p);
        int emitted = 0;
        for (const auto& q : commentQueries) {
            if (q.empty()) continue;
            if (emitted >= cfg_.max_comment_candidates) break;
            auto hits = db_.searchComments(q, cfg_.max_comment_candidates);
            double m = 0.0;
            for (const auto& h : hits) if (h.score > m) m = h.score;
            for (const auto& h : hits) {
                double norm = m > 0.0 ? (h.score / m) : 0.0;
                if (h.attached_chunk_key.empty()) continue;
                auto it = merged.find(h.attached_chunk_key);
                if (it == merged.end()) continue;
                if (h.is_high_value) {
                    it->second.signals["exact_comment_phrase"] += norm;
                } else {
                    it->second.signals["attached_comment_to_matched"] += norm;
                }
                it->second.reasons.push_back(
                    std::string("comment match: \"") +
                    h.content.substr(0, 60) +
                    (h.content.size() > 60 ? "..." : "") + "\"");
                emitted++;
                if (emitted >= cfg_.max_comment_candidates) break;
            }
        }
    }

    // Path 8: vector similarity. Embed the Jira (title + a short slice of
    // the description) and pull top-N chunks by cosine similarity. This is
    // the "SP ~ stored procedure" recall fix — matches semantic meaning
    // even when no lexical term overlaps.
    if (embedder_) {
        try {
            std::string queryText = jira.title;
            if (!jira.description.empty()) {
                queryText += "\n\n";
                queryText += jira.description.substr(0, 1500);
            }
            auto vec = embedder_->embed(queryText);
            std::string vjson = vectorToJsonArray(vec);
            auto hits = db_.searchChunksByVector(vjson, cfg_.max_code_candidates);
            // Cosine similarity is 0..1 for L2-normalized vectors; use it
            // directly as the signal magnitude.
            for (const auto& h : hits) {
                auto& c = touch(h);
                c.signals["vector_similarity"] += h.score;
                char buf[80];
                std::snprintf(buf, sizeof(buf),
                              "semantic match (cosine=%.3f)", h.score);
                c.reasons.push_back(buf);
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "  vector search failed: %s\n", e.what());
        }
    }

    // Apply the weighted ranking formula. This is the single place where
    // signal weights are combined; §10.4's numbers live in SignalWeights.
    for (auto& kv : merged) {
        auto& c = kv.second;
        auto get = [&](const char* k) -> double {
            auto it = c.signals.find(k);
            return it == c.signals.end() ? 0.0 : it->second;
        };
        double score = 0.0;
        score += w.exact_identifier_match       * get("exact_identifier_match");
        score += w.exact_error_match            * get("exact_error_match");
        score += w.exact_comment_phrase         * get("exact_comment_phrase");
        score += w.exact_phrase_match           * get("exact_phrase_match");
        score += w.vector_similarity            * get("vector_similarity");
        score += w.historical_commit_match      * get("historical_commit_match");
        score += w.normalized_full_text_score   * get("normalized_full_text_score");
        score += w.filename_match               * get("filename_match");
        score += w.related_test                 * get("related_test");
        score += w.attached_comment_to_matched  * get("attached_comment_to_matched");
        score += w.include_or_header_source     * get("include_or_header_source");
        score += w.git_cochange                 * get("git_cochange");

        // Noise penalties.
        if (looksGenerated(c.file_path)) {
            score -= w.noise_generated_file;
            c.reasons.push_back("noise: generated/vendored file");
        }
        if (c.content.size() > 15000) {
            score -= w.noise_oversized_chunk;
            c.reasons.push_back("noise: oversized chunk");
        }
        // "Relationship-only" match — surfaced only via git history, no
        // direct content match. Slight demotion.
        bool contentMatched =
            get("exact_identifier_match") > 0 ||
            get("exact_phrase_match")     > 0 ||
            get("exact_error_match")      > 0 ||
            get("normalized_full_text_score") > 0 ||
            get("vector_similarity")      > 0;
        if (!contentMatched && get("historical_commit_match") > 0) {
            score -= w.noise_relationship_only;
            c.reasons.push_back("noise: only matched via git history");
        }

        c.score = score;
    }

    std::vector<RetrievalCandidate> out;
    out.reserve(merged.size());
    for (auto& kv : merged) out.push_back(std::move(kv.second));
    std::sort(out.begin(), out.end(),
              [](const RetrievalCandidate& a, const RetrievalCandidate& b) {
                  return a.score > b.score;
              });

    if (static_cast<int>(out.size()) > cfg_.max_code_candidates) {
        out.resize(cfg_.max_code_candidates);
    }
    return out;
}

}
