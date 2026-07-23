#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "config.h"

namespace cc {

struct RepositoryFile {
    std::filesystem::path absolute_path;
    std::string relative_path;
    std::size_t size_bytes = 0;
    std::string content_hash;
    std::string language;
    bool is_test = false;
};

struct ScanStats {
    std::size_t discovered = 0;
    std::size_t excluded_dir = 0;
    std::size_t excluded_ext = 0;
    std::size_t excluded_size = 0;
    std::size_t excluded_binary = 0;
    std::size_t hashed = 0;
};

class RepositoryScanner {
public:
    explicit RepositoryScanner(const RepositoryConfig& config);

    std::vector<RepositoryFile> scan(ScanStats* stats = nullptr) const;

private:
    const RepositoryConfig& cfg_;

    bool isExcludedDir(const std::string& name) const;
    bool isSupportedExtension(const std::filesystem::path& p) const;
    bool detectTestFile(const std::filesystem::path& absolute,
                        const std::string& relative) const;
};

std::string sha256Hex(const std::string& data);

}
