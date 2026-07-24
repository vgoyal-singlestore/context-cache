#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include <memory>

#include "config.h"
#include "jira_parser.h"
#include "singlestore_client.h"

namespace cc { class Embedder; }

namespace cc {

struct RetrievalCandidate {
    std::string chunk_key;
    std::string file_path;
    int start_line = 0;
    int end_line = 0;
    std::string content;
    bool is_test = false;

    // Named signals per §10.4 of the design doc. Each key is a signal name
    // (e.g. "exact_identifier_match"); value is the accumulated raw signal
    // magnitude. Weighted scoring happens after all paths have contributed.
    std::unordered_map<std::string, double> signals;

    // Human-readable reasons rendered into the prompt "Why selected" list.
    std::vector<std::string> reasons;

    // Final weighted score after applyRanking().
    double score = 0.0;
};

class Retriever {
public:
    Retriever(const RetrievalConfig& config, SingleStoreClient& db);
    ~Retriever();

    // Optional: attach an embedder to enable the vector-similarity path.
    void setEmbedder(std::shared_ptr<Embedder> embedder);

    std::vector<RetrievalCandidate> retrieve(const JiraTask& jira);

private:
    const RetrievalConfig& cfg_;
    SingleStoreClient& db_;
    std::shared_ptr<Embedder> embedder_;
};

}
