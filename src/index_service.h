#pragma once

#include <cstddef>

#include "config.h"
#include "singlestore_client.h"

namespace cc {

struct IndexSummary {
    std::size_t discovered = 0;
    std::size_t skipped_unchanged = 0;
    std::size_t skipped_empty = 0;
    std::size_t indexed = 0;
    std::size_t deleted = 0;
    std::size_t chunks_written = 0;
    std::size_t comments_written = 0;
    std::size_t commits_indexed = 0;
    std::size_t chunks_embedded = 0;
    std::size_t comments_embedded = 0;
    std::size_t errors = 0;
    long long elapsed_ms = 0;
};

class IndexService {
public:
    IndexService(const Config& cfg, SingleStoreClient& db);
    IndexSummary run(bool rebuild = false);

private:
    const Config& cfg_;
    SingleStoreClient& db_;
};

}
