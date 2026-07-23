#include "scanner.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_set>

namespace cc {

namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime  = 1099511628211ULL;

std::string fnv1a64Hex(const char* data, std::size_t n) {
    std::uint64_t h = kFnvOffset;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= static_cast<std::uint8_t>(data[i]);
        h *= kFnvPrime;
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016lx", static_cast<unsigned long>(h));
    return std::string(buf);
}

bool looksBinaryPrefix(const char* buf, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        if (buf[i] == '\0') return true;
    }
    return false;
}

}

std::string sha256Hex(const std::string& data) {
    return fnv1a64Hex(data.data(), data.size());
}

RepositoryScanner::RepositoryScanner(const RepositoryConfig& config)
    : cfg_(config) {}

bool RepositoryScanner::isExcludedDir(const std::string& name) const {
    for (const auto& e : cfg_.exclude) {
        if (name == e) return true;
    }
    return false;
}

bool RepositoryScanner::isSupportedExtension(const fs::path& p) const {
    auto ext = p.extension().string();
    for (const auto& e : cfg_.extensions) {
        if (ext == e) return true;
    }
    return false;
}

bool RepositoryScanner::detectTestFile(const fs::path& /*absolute*/,
                                       const std::string& relative) const {
    std::string lower = relative;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    // Path segment tests: any directory named test/tests, or containing
    // "test" as an entire word (qptest, lockfreetest, ddl_test, *_test).
    // Split on '/' and inspect each segment.
    std::string seg;
    auto segIsTestDir = [](std::string_view s) {
        if (s == "test" || s == "tests") return true;
        // qptest, lockfreetest, ddl_test, sec_user_test, upgrade_test,
        // unittests etc.
        if (s.size() >= 4 && s.substr(s.size() - 4) == "test") return true;
        if (s.size() >= 5 && s.substr(s.size() - 5) == "tests") return true;
        return false;
    };
    for (char c : lower) {
        if (c == '/') {
            if (segIsTestDir(seg)) return true;
            seg.clear();
        } else {
            seg.push_back(c);
        }
    }
    // last segment is the filename
    // test_*.cpp / *_test.cpp / *_tests.cpp / test_*.h
    if (seg.rfind("test_", 0) == 0) return true;                    // starts with "test_"
    auto ends = [&](std::string_view suffix) {
        return seg.size() >= suffix.size() &&
               seg.compare(seg.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (ends("_test.cpp") || ends("_tests.cpp") ||
        ends("_test.cc")  || ends("_tests.cc")  ||
        ends("_test.h")   || ends("_tests.h")   ||
        ends("_test.hpp") || ends("_tests.hpp")) return true;

    return false;
}

std::vector<RepositoryFile> RepositoryScanner::scan(ScanStats* stats) const {
    std::vector<RepositoryFile> out;
    ScanStats local;

    fs::path root = cfg_.root;
    if (!fs::exists(root)) {
        throw std::runtime_error("repository root does not exist: " + root.string());
    }

    std::error_code ec;
    fs::recursive_directory_iterator it(
        root,
        fs::directory_options::skip_permission_denied,
        ec);
    fs::recursive_directory_iterator end;

    for (; it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }

        const fs::directory_entry& entry = *it;
        const fs::path& p = entry.path();

        if (entry.is_directory(ec)) {
            std::string name = p.filename().string();
            if (isExcludedDir(name)) {
                local.excluded_dir++;
                it.disable_recursion_pending();
                continue;
            }
            continue;
        }

        if (!entry.is_regular_file(ec)) continue;

        if (!isSupportedExtension(p)) {
            local.excluded_ext++;
            continue;
        }

        std::error_code sz_ec;
        auto sz = entry.file_size(sz_ec);
        if (sz_ec) continue;
        if (sz > cfg_.max_file_bytes) {
            local.excluded_size++;
            continue;
        }

        std::ifstream f(p, std::ios::binary);
        if (!f) continue;

        std::string content;
        content.resize(sz);
        f.read(content.data(), static_cast<std::streamsize>(sz));
        if (!f && !f.eof()) continue;

        std::size_t probeLen = std::min<std::size_t>(sz, 512);
        if (looksBinaryPrefix(content.data(), probeLen)) {
            local.excluded_binary++;
            continue;
        }

        RepositoryFile rf;
        rf.absolute_path = p;
        rf.relative_path = fs::relative(p, root).string();
        rf.size_bytes = sz;
        rf.content_hash = fnv1a64Hex(content.data(), content.size());
        rf.language = p.extension().string();
        rf.is_test = detectTestFile(p, rf.relative_path);
        out.push_back(std::move(rf));
        local.discovered++;
        local.hashed++;
    }

    if (stats) *stats = local;
    return out;
}

}
