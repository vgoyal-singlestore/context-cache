#include "git_indexer.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>

namespace cc {

namespace fs = std::filesystem;

namespace {

// Run `git ...` in the given cwd and stream stdout back as a string.
// Uses popen — good enough for reading commit metadata; escapes cwd safely.
std::string runGit(const fs::path& cwd, const std::string& args) {
    // Ensure repo path has no problematic quotes; wrap in single quotes and
    // escape existing single quotes as '\''.
    std::string cwdEsc = cwd.string();
    std::string escaped;
    escaped.reserve(cwdEsc.size() + 4);
    for (char c : cwdEsc) {
        if (c == '\'') escaped += "'\\''";
        else escaped.push_back(c);
    }
    std::string cmd = "cd '" + escaped + "' && git " + args + " 2>/dev/null";

    std::unique_ptr<FILE, int(*)(FILE*)> pipe(popen(cmd.c_str(), "r"), pclose);
    if (!pipe) throw std::runtime_error("failed to spawn git");
    std::string out;
    std::array<char, 8192> buf;
    while (auto n = fread(buf.data(), 1, buf.size(), pipe.get())) {
        out.append(buf.data(), n);
    }
    return out;
}

std::vector<std::string> extractJiraKeys(const std::string& text) {
    std::vector<std::string> out;
    static const std::regex re("\\b([A-Z][A-Z0-9]{1,9}-\\d+)\\b");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), re);
         it != std::sregex_iterator(); ++it) {
        out.push_back((*it)[1].str());
    }
    return out;
}

}

GitIndexer::GitIndexer(const fs::path& repoRoot, SingleStoreClient& db)
    : root_(repoRoot), db_(db) {}

std::size_t GitIndexer::index(int maxCommits) {
    // Skip if this isn't a git repo.
    if (!fs::exists(root_ / ".git")) return 0;

    // git log with -z and --name-only emits records separated by NUL:
    //   REC0 = "HASH\nTIMESTAMP\nSUBJECT\nBODY"
    //   REC1 = "file1"
    //   REC2 = "file2"
    //   ...
    //   REC_N = "" (empty record marks end of this commit)
    //   REC_N+1 = next commit's header, ...
    //
    // Commits with no changed files have their header record followed
    // immediately by another header record (no empty separator).
    std::ostringstream cmd;
    cmd << "log -n " << maxCommits
        << " --no-merges "
        << "--pretty=format:'%H%n%at%n%s%n%b' "
        << "--name-only -z";
    std::string out = runGit(root_, cmd.str());
    if (out.empty()) return 0;

    std::vector<GitCommit> commits;
    GitCommit cur;
    bool in_commit = false;

    auto looksLikeHeader = [](const std::string& s) {
        // First line should be a 40-char hex hash.
        if (s.size() < 41) return false;
        for (int i = 0; i < 40; ++i) {
            char c = s[i];
            if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        }
        return s[40] == '\n';
    };

    auto flushCurrent = [&]{
        if (in_commit) commits.push_back(std::move(cur));
        cur = GitCommit{};
        in_commit = false;
    };

    std::size_t i = 0;
    while (i < out.size()) {
        std::size_t rec_end = out.find('\0', i);
        if (rec_end == std::string::npos) rec_end = out.size();
        std::string rec(out, i, rec_end - i);
        i = rec_end + 1;

        // strip leading newline that git prints between records
        std::size_t start = rec.find_first_not_of("\n");
        if (start != std::string::npos && start > 0) rec = rec.substr(start);
        else if (start == std::string::npos) rec.clear();

        if (rec.empty()) {
            flushCurrent();
            continue;
        }
        if (looksLikeHeader(rec)) {
            flushCurrent();
            std::size_t nl1 = rec.find('\n');
            std::size_t nl2 = rec.find('\n', nl1 + 1);
            std::size_t nl3 = rec.find('\n', nl2 + 1);
            cur.hash = rec.substr(0, nl1);
            cur.timestamp = std::strtoll(
                rec.substr(nl1 + 1, nl2 - nl1 - 1).c_str(), nullptr, 10);
            if (nl3 == std::string::npos) {
                cur.subject = rec.substr(nl2 + 1);
                cur.body.clear();
            } else {
                cur.subject = rec.substr(nl2 + 1, nl3 - nl2 - 1);
                cur.body = rec.substr(nl3 + 1);
            }
            cur.jira_keys = extractJiraKeys(cur.subject + " " + cur.body);
            in_commit = true;
        } else if (in_commit) {
            // treat as a single file path (may span multiple lines if
            // the path contains newlines — rare enough to ignore)
            cur.changed_files.push_back(rec);
        }
    }
    flushCurrent();

    if (commits.empty()) return 0;

    db_.replaceGitHistory(commits);
    return commits.size();
}

}
