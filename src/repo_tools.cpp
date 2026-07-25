#include "repo_tools.h"

#include <array>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <memory>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace cc {

namespace {

using json = nlohmann::json;

std::string runShell(const std::string& cmd, std::size_t maxBytes) {
    // We use popen with a fully-constructed command that never interpolates
    // user strings (callers pass validated paths + a single flag string
    // built from a whitelist). Output is truncated at maxBytes.
    std::unique_ptr<FILE, int(*)(FILE*)> p(popen(cmd.c_str(), "r"), pclose);
    if (!p) throw std::runtime_error("popen failed for tool command");
    std::string out;
    out.reserve(std::min<std::size_t>(maxBytes, 65536));
    std::array<char, 8192> buf;
    while (auto n = std::fread(buf.data(), 1, buf.size(), p.get())) {
        if (out.size() + n > maxBytes) {
            out.append(buf.data(), maxBytes - out.size());
            out += "\n[...output truncated...]";
            // Drain remaining so pclose doesn't SIGPIPE the child.
            while (std::fread(buf.data(), 1, buf.size(), p.get())) {}
            break;
        }
        out.append(buf.data(), n);
    }
    return out;
}

// Quote a validated path as a single shell arg. We validate paths first,
// so the only characters that can appear are alnum, /, ., -, _.
std::string shSingleQuote(const std::string& s) {
    std::string q = "'";
    for (char c : s) {
        if (c == '\'') q += "'\\''";
        else q.push_back(c);
    }
    q.push_back('\'');
    return q;
}

// Reject anything that isn't a safe filesystem char. This is more
// restrictive than needed — memsql paths contain only these — but a
// deliberate belt-and-braces guard against argument injection.
bool isSafePathChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '/' || c == '.' ||
           c == '-' || c == '_' || c == '+';
}

// Regex/glob-ish patterns can contain more characters. Allow-list what
// grep and find will accept safely.
bool isSafePatternChar(char c) {
    return isSafePathChar(c) || c == ' ' || c == '\\' || c == ':' ||
           c == '(' || c == ')' || c == '|' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '?' || c == '*' || c == '^' ||
           c == '$' || c == '<' || c == '>' || c == '=' || c == '"' ||
           c == '&' || c == '#' || c == '%' || c == '@' || c == ',' ||
           c == '!' || c == ';';
}

std::string validatePattern(const std::string& p) {
    if (p.empty() || p.size() > 200) {
        throw std::runtime_error("pattern must be 1..200 chars");
    }
    for (char c : p) {
        if (!isSafePatternChar(c)) {
            throw std::runtime_error(
                "pattern contains disallowed character: '" +
                std::string(1, c) + "'");
        }
    }
    return p;
}

}

RepoTools::RepoTools(const std::filesystem::path& root)
    : root_(std::filesystem::weakly_canonical(root)) {
    if (!std::filesystem::exists(root_)) {
        throw std::runtime_error("repo root does not exist: " + root_.string());
    }
}

std::filesystem::path RepoTools::resolveWithinRoot(const std::string& p) const {
    for (char c : p) {
        if (!isSafePathChar(c)) {
            throw std::runtime_error(
                "path contains disallowed character: '" + std::string(1,c) + "'");
        }
    }
    if (p.find("..") != std::string::npos) {
        throw std::runtime_error("path may not contain '..'");
    }
    std::filesystem::path target;
    if (!p.empty() && p[0] == '/') {
        target = std::filesystem::weakly_canonical(p);
    } else {
        target = std::filesystem::weakly_canonical(root_ / p);
    }
    std::string t = target.string();
    std::string r = root_.string();
    if (t.rfind(r, 0) != 0) {
        throw std::runtime_error("path resolves outside repository root: " + p);
    }
    return target;
}

std::string RepoTools::schemaGrepRepo() {
    return R"({
      "type":"object",
      "properties":{
        "pattern":{"type":"string","description":"Regex pattern to grep for (extended regex)."},
        "path":{"type":"string","description":"Optional sub-path under the repo root. Defaults to the whole repo."},
        "case_insensitive":{"type":"boolean","description":"If true, grep -i."},
        "max_lines":{"type":"integer","description":"Cap on returned matching lines (default 200)."}
      },
      "required":["pattern"]
    })";
}
std::string RepoTools::schemaReadFile() {
    return R"({
      "type":"object",
      "properties":{
        "path":{"type":"string","description":"Repo-relative or absolute path to the file."},
        "start_line":{"type":"integer","description":"1-based inclusive start line (default 1)."},
        "end_line":{"type":"integer","description":"1-based inclusive end line (default start_line+200)."}
      },
      "required":["path"]
    })";
}
std::string RepoTools::schemaListDir() {
    return R"({
      "type":"object",
      "properties":{
        "path":{"type":"string","description":"Repo-relative or absolute dir path (default: repo root)."},
        "max_entries":{"type":"integer","description":"Cap on returned entries (default 200)."}
      }
    })";
}
std::string RepoTools::schemaSearchFiles() {
    return R"({
      "type":"object",
      "properties":{
        "pattern":{"type":"string","description":"Filename glob (e.g. '*_test.cpp') or substring."},
        "max_hits":{"type":"integer","description":"Cap on returned paths (default 100)."}
      },
      "required":["pattern"]
    })";
}

std::string RepoTools::dispatch(const std::string& toolName,
                                const std::string& jsonInput,
                                bool* isError) {
    *isError = false;
    try {
        json in = json::parse(jsonInput);
        if (toolName == "grep_repo") {
            return grepRepo(
                in.value("pattern", std::string()),
                in.value("path", std::string()),
                in.value("max_lines", 200),
                in.value("case_insensitive", false));
        }
        if (toolName == "read_file") {
            return readFile(
                in.value("path", std::string()),
                in.value("start_line", 1),
                in.value("end_line", 0));
        }
        if (toolName == "list_dir") {
            return listDir(
                in.value("path", std::string()),
                in.value("max_entries", 200));
        }
        if (toolName == "search_files") {
            return searchFiles(
                in.value("pattern", std::string()),
                in.value("max_hits", 100));
        }
        *isError = true;
        return "unknown tool: " + toolName;
    } catch (const std::exception& e) {
        *isError = true;
        return std::string("tool error: ") + e.what();
    }
}

std::string RepoTools::grepRepo(const std::string& pattern,
                                const std::string& path,
                                int maxLines,
                                bool ci) {
    std::string pat = validatePattern(pattern);
    std::filesystem::path target = path.empty() ? root_
                                                : resolveWithinRoot(path);
    std::string cmd = "grep -RIn --binary-files=without-match ";
    // Exclude the same directories we exclude in the scanner. Keeps grep
    // fast and prevents hits from vendored / build output.
    cmd += "--exclude-dir=.git --exclude-dir=build --exclude-dir=out ";
    cmd += "--exclude-dir=third_party --exclude-dir=vendor ";
    cmd += "--exclude-dir=vcpkg --exclude-dir=vcpkg_installed ";
    cmd += "--exclude-dir=debug --exclude-dir=objdir-x86_64 ";
    if (ci) cmd += "-i ";
    cmd += "-E ";
    cmd += shSingleQuote(pat) + " ";
    cmd += shSingleQuote(target.string());
    cmd += " 2>/dev/null | head -n " + std::to_string(std::max(1, maxLines));
    return runShell(cmd, 200 * 1024);
}

std::string RepoTools::readFile(const std::string& path, int startLine, int endLine) {
    auto abs = resolveWithinRoot(path);
    if (!std::filesystem::is_regular_file(abs)) {
        throw std::runtime_error("not a regular file: " + path);
    }
    std::ifstream f(abs);
    if (!f) throw std::runtime_error("cannot open: " + path);
    if (startLine < 1) startLine = 1;
    if (endLine <= 0) endLine = startLine + 200;
    if (endLine - startLine > 800) endLine = startLine + 800;

    std::ostringstream out;
    std::string line;
    int cur = 0;
    while (std::getline(f, line)) {
        ++cur;
        if (cur < startLine) continue;
        if (cur > endLine) break;
        out << cur << "\t" << line << "\n";
        if (out.tellp() > 200 * 1024) {
            out << "[...truncated at 200 KB...]\n";
            break;
        }
    }
    if (cur < startLine) {
        return "(file has only " + std::to_string(cur) + " lines)";
    }
    return out.str();
}

std::string RepoTools::listDir(const std::string& path, int maxEntries) {
    auto abs = path.empty() ? root_ : resolveWithinRoot(path);
    if (!std::filesystem::is_directory(abs)) {
        throw std::runtime_error("not a directory: " + path);
    }
    std::vector<std::string> entries;
    for (const auto& e : std::filesystem::directory_iterator(abs)) {
        std::string name = e.path().filename().string();
        if (e.is_directory()) name += "/";
        entries.push_back(std::move(name));
        if (static_cast<int>(entries.size()) >= maxEntries) break;
    }
    std::sort(entries.begin(), entries.end());
    std::ostringstream out;
    for (const auto& n : entries) out << n << "\n";
    return out.str();
}

std::string RepoTools::searchFiles(const std::string& pattern, int maxHits) {
    std::string pat = validatePattern(pattern);
    // `find` with -name uses glob syntax; no shell metachar exposure.
    std::string cmd = "find ";
    cmd += shSingleQuote(root_.string());
    cmd += " -type f "
           "-not -path '*/.git/*' -not -path '*/build/*' -not -path '*/out/*' "
           "-not -path '*/third_party/*' -not -path '*/vendor/*' "
           "-not -path '*/vcpkg*/*' -not -path '*/debug/*' "
           "-not -path '*/objdir-x86_64/*' ";
    // If pattern contains no glob char, wrap with wildcards for substring
    // match. Otherwise pass as-is.
    bool hasGlob = pattern.find_first_of("*?[") != std::string::npos;
    std::string namePat = hasGlob ? pattern : ("*" + pattern + "*");
    cmd += "-name " + shSingleQuote(namePat);
    cmd += " 2>/dev/null | head -n " + std::to_string(std::max(1, maxHits));
    return runShell(cmd, 100 * 1024);
}

}
