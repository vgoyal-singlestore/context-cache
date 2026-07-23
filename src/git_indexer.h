#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "config.h"
#include "singlestore_client.h"

namespace cc {

struct GitCommit {
    std::string hash;
    std::string subject;
    std::string body;
    long long timestamp = 0;
    std::vector<std::string> jira_keys;
    std::vector<std::string> changed_files;  // repo-relative paths
};

class GitIndexer {
public:
    GitIndexer(const std::filesystem::path& repoRoot, SingleStoreClient& db);

    // Returns number of commits indexed.
    std::size_t index(int maxCommits = 5000);

private:
    std::filesystem::path root_;
    SingleStoreClient& db_;
};

}
