#include "singlestore_client.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include <cppconn/connection.h>
#include <cppconn/prepared_statement.h>
#include <cppconn/resultset.h>
#include <cppconn/statement.h>
#include <mysql_driver.h>

#include "git_indexer.h"

namespace cc {

namespace {

// files: shard/unique on path. `id` is a plain hash-space marker for foreign
// references from code_chunks. No AUTO_INCREMENT — we look up id by path
// after the upsert, which matches the columnstore constraint that only one
// unique index is allowed on the table.
// Sanitize to valid UTF-8. Replaces invalid bytes with '?'. Needed because
// the code_chunks columns are utf8mb4_bin and reject non-UTF-8 input
// (real cause: memsql/lockfree/FastPFor/*.h ships as Latin-1).
std::string toValidUtf8(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        std::size_t len = 0;
        if (c < 0x80)                   len = 1;
        else if ((c & 0xE0) == 0xC0)    len = 2;
        else if ((c & 0xF0) == 0xE0)    len = 3;
        else if ((c & 0xF8) == 0xF0)    len = 4;
        else                            { out.push_back('?'); ++i; continue; }
        if (i + len > in.size()) { out.push_back('?'); ++i; continue; }
        bool ok = true;
        for (std::size_t k = 1; k < len; ++k) {
            unsigned char cc = static_cast<unsigned char>(in[i + k]);
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
        }
        if (!ok) { out.push_back('?'); ++i; continue; }
        for (std::size_t k = 0; k < len; ++k) out.push_back(in[i + k]);
        i += len;
    }
    return out;
}

std::int64_t fileIdFromPath(const std::string& path) {
    constexpr std::uint64_t kOffset = 1469598103934665603ULL;
    constexpr std::uint64_t kPrime  = 1099511628211ULL;
    std::uint64_t h = kOffset;
    for (unsigned char c : path) { h ^= c; h *= kPrime; }
    return static_cast<std::int64_t>(h & 0x7FFFFFFFFFFFFFFFULL);
}

const char* kCreateFiles = R"SQL(
CREATE TABLE IF NOT EXISTS files (
    id BIGINT NOT NULL,
    path VARCHAR(2048) NOT NULL,
    content_hash VARCHAR(64) NOT NULL,
    size_bytes BIGINT NOT NULL,
    language VARCHAR(32) NOT NULL,
    is_test BOOL NOT NULL DEFAULT 0,
    indexed_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
    PRIMARY KEY (path),
    SHARD KEY (path)
)
)SQL";

const char* kCreateChunks = R"SQL(
CREATE TABLE IF NOT EXISTS code_chunks (
    chunk_key VARCHAR(128) NOT NULL,
    file_id BIGINT NOT NULL,
    file_path VARCHAR(2048) NOT NULL,
    start_line INT NOT NULL,
    end_line INT NOT NULL,
    content LONGTEXT NOT NULL,
    tokens LONGTEXT NOT NULL,
    is_test BOOL NOT NULL DEFAULT 0,
    PRIMARY KEY (file_path, chunk_key),
    FULLTEXT KEY (tokens),
    SORT KEY (file_path, start_line),
    SHARD KEY (file_path)
)
)SQL";

const char* kCreateCommits = R"SQL(
CREATE TABLE IF NOT EXISTS commits (
    hash VARCHAR(64) NOT NULL,
    subject VARCHAR(2048) NOT NULL,
    body LONGTEXT NOT NULL,
    tokens LONGTEXT NOT NULL,
    ts BIGINT NOT NULL,
    jira_keys VARCHAR(2048) NOT NULL DEFAULT '',
    PRIMARY KEY (hash),
    FULLTEXT KEY (tokens),
    SORT KEY (ts DESC),
    SHARD KEY (hash)
)
)SQL";

const char* kCreateCommitFiles = R"SQL(
CREATE TABLE IF NOT EXISTS commit_files (
    hash VARCHAR(64) NOT NULL,
    file_path VARCHAR(2048) NOT NULL,
    PRIMARY KEY (file_path, hash),
    SORT KEY (file_path),
    SHARD KEY (file_path)
)
)SQL";

const char* kCreateComments = R"SQL(
CREATE TABLE IF NOT EXISTS code_comments (
    comment_id VARCHAR(128) NOT NULL,
    file_path VARCHAR(2048) NOT NULL,
    start_line INT NOT NULL,
    end_line INT NOT NULL,
    content LONGTEXT NOT NULL,
    tokens LONGTEXT NOT NULL,
    attached_chunk_key VARCHAR(128) NOT NULL DEFAULT '',
    kind VARCHAR(16) NOT NULL DEFAULT 'line',
    is_todo BOOL NOT NULL DEFAULT 0,
    is_high_value BOOL NOT NULL DEFAULT 0,
    PRIMARY KEY (file_path, comment_id),
    FULLTEXT KEY (tokens),
    SORT KEY (file_path, start_line),
    SHARD KEY (file_path)
)
)SQL";

}

SingleStoreClient::SingleStoreClient(const DatabaseConfig& config)
    : cfg_(config) {
    resetConnection();
}

void SingleStoreClient::resetConnection() {
    sql::mysql::MySQL_Driver* drv = sql::mysql::get_mysql_driver_instance();
    std::string url = "tcp://" + cfg_.host + ":" + std::to_string(cfg_.port);
    conn_.reset(drv->connect(url, cfg_.user, cfg_.password));
    conn_->setSchema(cfg_.database);
    conn_->setAutoCommit(true);
}

SingleStoreClient::~SingleStoreClient() = default;

void SingleStoreClient::exec(const std::string& sql) {
    std::unique_ptr<sql::Statement> s(conn_->createStatement());
    // MySQL Connector/C++ sometimes leaves a pending result set behind
    // for statements like OPTIMIZE (which return status rows). Drain any
    // result to keep the connection in a clean state for the next call.
    s->execute(sql);
    do {
        std::unique_ptr<sql::ResultSet> rs(s->getResultSet());
        if (rs) while (rs->next()) {}
    } while (s->getMoreResults());
}

void SingleStoreClient::ensureSchema() {
    exec(kCreateFiles);
    exec(kCreateChunks);
    exec(kCreateComments);
    exec(kCreateCommits);
    exec(kCreateCommitFiles);

    // Optional VECTOR columns for semantic search. Added idempotently so
    // older DBs upgrade in place. SingleStore rejects ADD COLUMN when the
    // column already exists — swallow that specific error.
    auto tryAddVector = [&](const std::string& sql) {
        try { exec(sql); }
        catch (const std::exception& e) {
            std::string msg = e.what();
            if (msg.find("Duplicate column") == std::string::npos &&
                msg.find("already exists") == std::string::npos) {
                throw;
            }
        }
    };
    tryAddVector(
        "ALTER TABLE code_chunks ADD COLUMN embedding VECTOR(384) NULL");
    tryAddVector(
        "ALTER TABLE code_comments ADD COLUMN embedding VECTOR(384) NULL");
}

std::unordered_map<std::string, std::string>
SingleStoreClient::loadAllFileHashes() {
    std::unordered_map<std::string, std::string> out;
    std::unique_ptr<sql::Statement> s(conn_->createStatement());
    std::unique_ptr<sql::ResultSet> rs(
        s->executeQuery("SELECT path, content_hash FROM files"));
    while (rs->next()) {
        out.emplace(rs->getString(1), rs->getString(2));
    }
    return out;
}

std::optional<FileRow> SingleStoreClient::findFile(const std::string& path) {
    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
        "SELECT path, content_hash, size_bytes, language, is_test "
        "FROM files WHERE path = ?"));
    ps->setString(1, path);
    std::unique_ptr<sql::ResultSet> rs(ps->executeQuery());
    if (!rs->next()) return std::nullopt;
    FileRow f;
    f.path = rs->getString(1);
    f.id = fileIdFromPath(f.path);
    f.content_hash = rs->getString(2);
    f.size_bytes = rs->getInt64(3);
    f.language = rs->getString(4);
    f.is_test = rs->getBoolean(5);
    return f;
}

// Split CamelCase, snake_case, and dot/slash paths into whitespace-separated
// tokens for the FT index. Keep the original alnum tokens too — that lets
// exact matches score. Chars other than [A-Za-z0-9_] become whitespace.
std::string SingleStoreClient::tokenize(const std::string& content) {
    std::string out;
    out.reserve(content.size() * 2);

    std::string cur;
    auto flushToken = [&](const std::string& t) {
        if (t.empty()) return;
        if (!out.empty()) out.push_back(' ');
        out.append(t);
        // Split CamelCase within the token
        std::string sub;
        for (std::size_t i = 0; i < t.size(); ++i) {
            char c = t[i];
            bool boundary = false;
            if (i > 0) {
                char p = t[i-1];
                bool pLower = std::islower(static_cast<unsigned char>(p));
                bool pDigit = std::isdigit(static_cast<unsigned char>(p));
                bool cUpper = std::isupper(static_cast<unsigned char>(c));
                bool cDigit = std::isdigit(static_cast<unsigned char>(c));
                bool pUpper = std::isupper(static_cast<unsigned char>(p));
                bool cLower = std::islower(static_cast<unsigned char>(c));
                if ((pLower || pDigit) && cUpper) boundary = true;
                if (pUpper && cLower && sub.size() > 1) boundary = true;
                if (pDigit != cDigit && (pDigit || cDigit)) boundary = true;
            }
            if (boundary) {
                if (sub.size() >= 2) { out.push_back(' '); out.append(sub); }
                sub.clear();
            }
            sub.push_back(c);
        }
        if (sub.size() >= 2 && sub != t) {
            out.push_back(' ');
            out.append(sub);
        }
    };

    for (char c : content) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
            cur.push_back(c);
        } else {
            // snake_case: split on underscore inside the token
            if (!cur.empty()) {
                std::string sub;
                for (char cc2 : cur) {
                    if (cc2 == '_') {
                        flushToken(sub);
                        sub.clear();
                    } else {
                        sub.push_back(cc2);
                    }
                }
                flushToken(sub);
                // Also emit the raw token with underscores in case user searches it whole
                if (cur.find('_') != std::string::npos) {
                    if (!out.empty()) out.push_back(' ');
                    out.append(cur);
                }
            }
            cur.clear();
        }
    }
    if (!cur.empty()) flushToken(cur);
    return out;
}

long long SingleStoreClient::replaceFileIndex(
    const RepositoryFile& file,
    const std::vector<CodeChunk>& chunks,
    const std::vector<CodeComment>& comments) {

    conn_->setAutoCommit(false);
    long long file_id = fileIdFromPath(file.relative_path);
    try {
        // Upsert files row with deterministic id.
        {
            std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
                "INSERT INTO files (id, path, content_hash, size_bytes, language, is_test) "
                "VALUES (?, ?, ?, ?, ?, ?) "
                "ON DUPLICATE KEY UPDATE "
                "content_hash = VALUES(content_hash), "
                "size_bytes = VALUES(size_bytes), "
                "language = VALUES(language), "
                "is_test = VALUES(is_test), "
                "indexed_at = CURRENT_TIMESTAMP"));
            ps->setInt64(1, file_id);
            ps->setString(2, file.relative_path);
            ps->setString(3, file.content_hash);
            ps->setInt64(4, static_cast<int64_t>(file.size_bytes));
            ps->setString(5, file.language);
            ps->setBoolean(6, file.is_test);
            ps->execute();
        }

        // Delete old chunks and comments for this file (by file_path —
        // matches shard key).
        {
            std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
                "DELETE FROM code_chunks WHERE file_path = ?"));
            ps->setString(1, file.relative_path);
            ps->execute();
        }
        {
            std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
                "DELETE FROM code_comments WHERE file_path = ?"));
            ps->setString(1, file.relative_path);
            ps->execute();
        }

        // Insert new chunks — multi-row VALUES so we pay one roundtrip
        // per file, not one per chunk. INSERT IGNORE guards against the
        // rare case where the preceding DELETE hasn't fully cleared old
        // segments within the same columnstore transaction (observed on
        // very large files like collations/utf8mb4_*.cpp).
        if (!chunks.empty()) {
            std::string sql =
                "INSERT IGNORE INTO code_chunks "
                "(chunk_key, file_id, file_path, start_line, end_line, "
                " content, tokens, is_test) VALUES ";
            for (std::size_t i = 0; i < chunks.size(); ++i) {
                if (i) sql += ",";
                sql += "(?,?,?,?,?,?,?,?)";
            }
            std::unique_ptr<sql::PreparedStatement> ps(
                conn_->prepareStatement(sql));
            int p = 1;
            for (const auto& c : chunks) {
                std::string safe = toValidUtf8(c.content);
                ps->setString(p++, c.chunk_key);
                ps->setInt64(p++, file_id);
                ps->setString(p++, c.file_path);
                ps->setInt(p++, c.start_line);
                ps->setInt(p++, c.end_line);
                ps->setString(p++, safe);
                ps->setString(p++, tokenize(safe));
                ps->setBoolean(p++, c.is_test);
            }
            ps->execute();
        }

        // Insert comments in batches. A single "one row per comment"
        // approach on files with hundreds of comments overflowed the server
        // connection (max_allowed_packet or similar).
        if (!comments.empty()) {
            constexpr std::size_t kBatch = 100;
            for (std::size_t off = 0; off < comments.size(); off += kBatch) {
                std::size_t n = std::min(kBatch, comments.size() - off);
                std::string sql =
                    "INSERT IGNORE INTO code_comments "
                    "(comment_id, file_path, start_line, end_line, content, tokens, "
                    " attached_chunk_key, kind, is_todo, is_high_value) VALUES ";
                for (std::size_t i = 0; i < n; ++i) {
                    if (i) sql += ",";
                    sql += "(?,?,?,?,?,?,?,?,?,?)";
                }
                std::unique_ptr<sql::PreparedStatement> ps(
                    conn_->prepareStatement(sql));
                int p = 1;
                for (std::size_t i = 0; i < n; ++i) {
                    const auto& cc = comments[off + i];
                    std::string safe = toValidUtf8(cc.content);
                    ps->setString(p++, cc.comment_id);
                    ps->setString(p++, cc.file_path);
                    ps->setInt(p++, cc.start_line);
                    ps->setInt(p++, cc.end_line);
                    ps->setString(p++, safe);
                    ps->setString(p++, tokenize(safe));
                    ps->setString(p++, cc.attached_chunk_key);
                    ps->setString(p++, cc.kind_str);
                    ps->setBoolean(p++, cc.is_todo);
                    ps->setBoolean(p++, cc.is_high_value);
                }
                ps->execute();
            }
        }

        conn_->commit();
    } catch (...) {
        try { conn_->rollback(); } catch (...) {}
        conn_->setAutoCommit(true);
        throw;
    }
    conn_->setAutoCommit(true);
    return file_id;
}

void SingleStoreClient::deleteFilesNotIn(const std::vector<std::string>& keepPaths) {
    if (keepPaths.empty()) return;

    // Rowstore reference table for the anti-join. Empty at start of each call.
    exec("CREATE REFERENCE TABLE IF NOT EXISTS _cc_keep "
         "(path VARCHAR(2048) NOT NULL, PRIMARY KEY(path))");
    exec("DELETE FROM _cc_keep");
    try {
        constexpr std::size_t kBatch = 200;
        for (std::size_t off = 0; off < keepPaths.size(); off += kBatch) {
            std::size_t n = std::min(kBatch, keepPaths.size() - off);
            std::string q =
                "INSERT IGNORE INTO _cc_keep (path) VALUES ";
            for (std::size_t i = 0; i < n; ++i) q += (i ? ",(?)" : "(?)");
            std::unique_ptr<sql::PreparedStatement> ins(
                conn_->prepareStatement(q));
            for (std::size_t i = 0; i < n; ++i) {
                ins->setString(static_cast<unsigned int>(i + 1),
                               keepPaths[off + i]);
            }
            ins->execute();
        }
        exec("DELETE code_chunks FROM code_chunks "
             "LEFT JOIN _cc_keep ON code_chunks.file_path = _cc_keep.path "
             "WHERE _cc_keep.path IS NULL");
        exec("DELETE files FROM files "
             "LEFT JOIN _cc_keep ON files.path = _cc_keep.path "
             "WHERE _cc_keep.path IS NULL");
    } catch (...) {
        try { exec("DELETE FROM _cc_keep"); } catch (...) {}
        throw;
    }
    exec("DELETE FROM _cc_keep");
}

void SingleStoreClient::flushIndex() {
    exec("OPTIMIZE TABLE code_chunks FLUSH");
    exec("OPTIMIZE TABLE code_comments FLUSH");
    exec("OPTIMIZE TABLE commits FLUSH");
}

SingleStoreClient::IndexCounts SingleStoreClient::counts() {
    IndexCounts out;
    std::unique_ptr<sql::Statement> s(conn_->createStatement());
    {
        std::unique_ptr<sql::ResultSet> rs(s->executeQuery("SELECT COUNT(*) FROM files"));
        if (rs->next()) out.files = rs->getInt64(1);
    }
    {
        std::unique_ptr<sql::ResultSet> rs(s->executeQuery("SELECT COUNT(*) FROM code_chunks"));
        if (rs->next()) out.code_chunks = rs->getInt64(1);
    }
    {
        std::unique_ptr<sql::ResultSet> rs(s->executeQuery("SELECT COUNT(*) FROM code_comments"));
        if (rs->next()) out.code_comments = rs->getInt64(1);
    }
    {
        std::unique_ptr<sql::ResultSet> rs(s->executeQuery("SELECT COUNT(*) FROM commits"));
        if (rs->next()) out.commits = rs->getInt64(1);
    }
    {
        std::unique_ptr<sql::ResultSet> rs(s->executeQuery("SELECT COUNT(*) FROM commit_files"));
        if (rs->next()) out.commit_files = rs->getInt64(1);
    }
    return out;
}

std::vector<CommentSearchHit> SingleStoreClient::searchComments(
    const std::string& query, int limit) {
    std::vector<CommentSearchHit> out;

    std::string q;
    q.reserve(query.size());
    for (unsigned char c : query) {
        if (std::isalnum(c) || c == '_' || c == ' ') q.push_back(static_cast<char>(c));
        else q.push_back(' ');
    }
    bool anyAlnum = false;
    for (char c : q) if (std::isalnum(static_cast<unsigned char>(c))) { anyAlnum = true; break; }
    if (!anyAlnum) return out;

    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
        "SELECT comment_id, file_path, start_line, end_line, content, "
        "       attached_chunk_key, kind, is_todo, is_high_value, "
        "       MATCH(tokens) AGAINST(?) AS score "
        "FROM code_comments "
        "HAVING score > 0 "
        "ORDER BY score DESC "
        "LIMIT ?"));
    ps->setString(1, q);
    ps->setInt(2, limit);
    std::unique_ptr<sql::ResultSet> rs(ps->executeQuery());
    while (rs->next()) {
        CommentSearchHit h;
        h.comment_id         = rs->getString(1);
        h.file_path          = rs->getString(2);
        h.start_line         = rs->getInt(3);
        h.end_line           = rs->getInt(4);
        h.content            = rs->getString(5);
        h.attached_chunk_key = rs->getString(6);
        h.kind_str           = rs->getString(7);
        h.is_todo            = rs->getBoolean(8);
        h.is_high_value      = rs->getBoolean(9);
        h.score              = rs->getDouble(10);
        out.push_back(std::move(h));
    }
    return out;
}

void SingleStoreClient::replaceGitHistory(
    const std::vector<GitCommit>& commits) {
    if (commits.empty()) return;

    // No explicit transaction — bulk INSERT IGNORE handles duplicates
    // safely, and running under autocommit avoids the "Commands out of
    // sync" error we hit when a prior OPTIMIZE-flush left a stale result
    // set on the connection.
    try {
        exec("DELETE FROM commits");
        exec("DELETE FROM commit_files");

        // Insert commits in batches.
        constexpr std::size_t kBatch = 200;
        for (std::size_t off = 0; off < commits.size(); off += kBatch) {
            std::size_t n = std::min(kBatch, commits.size() - off);
            std::string sql =
                "INSERT IGNORE INTO commits "
                "(hash, subject, body, tokens, ts, jira_keys) VALUES ";
            for (std::size_t i = 0; i < n; ++i) {
                if (i) sql += ",";
                sql += "(?,?,?,?,?,?)";
            }
            std::unique_ptr<sql::PreparedStatement> ps(
                conn_->prepareStatement(sql));
            int p = 1;
            for (std::size_t i = 0; i < n; ++i) {
                const auto& c = commits[off + i];
                std::string full = c.subject + "\n" + c.body;
                std::string safe = toValidUtf8(full);
                std::string subjectSafe = toValidUtf8(c.subject);
                std::string bodySafe = toValidUtf8(c.body);
                std::string keys;
                for (std::size_t k = 0; k < c.jira_keys.size(); ++k) {
                    if (k) keys += ",";
                    keys += c.jira_keys[k];
                }
                ps->setString(p++, c.hash);
                ps->setString(p++, subjectSafe.substr(0, 2000));
                ps->setString(p++, bodySafe);
                ps->setString(p++, tokenize(safe));
                ps->setInt64(p++, c.timestamp);
                ps->setString(p++, keys.substr(0, 2000));
            }
            ps->execute();
        }

        // Insert commit_files in batches.
        std::vector<std::pair<std::string, std::string>> flat;
        for (const auto& c : commits) {
            for (const auto& fp : c.changed_files) {
                flat.emplace_back(c.hash, fp);
            }
        }
        for (std::size_t off = 0; off < flat.size(); off += kBatch) {
            std::size_t n = std::min(kBatch, flat.size() - off);
            std::string sql = "INSERT IGNORE INTO commit_files (hash, file_path) VALUES ";
            for (std::size_t i = 0; i < n; ++i) {
                if (i) sql += ",";
                sql += "(?,?)";
            }
            std::unique_ptr<sql::PreparedStatement> ps(
                conn_->prepareStatement(sql));
            int p = 1;
            for (std::size_t i = 0; i < n; ++i) {
                ps->setString(p++, flat[off + i].first);
                ps->setString(p++, flat[off + i].second);
            }
            ps->execute();
        }

    } catch (...) {
        throw;
    }
    // Make freshly-indexed commits visible to FT search immediately.
    exec("OPTIMIZE TABLE commits FLUSH");
    exec("OPTIMIZE TABLE commit_files FLUSH");
}

std::vector<CommitSearchHit> SingleStoreClient::searchCommits(
    const std::string& query, int limit) {
    std::vector<CommitSearchHit> out;

    std::string q;
    q.reserve(query.size());
    for (unsigned char c : query) {
        if (std::isalnum(c) || c == '_' || c == ' ') q.push_back(static_cast<char>(c));
        else q.push_back(' ');
    }
    bool anyAlnum = false;
    for (char c : q) if (std::isalnum(static_cast<unsigned char>(c))) { anyAlnum = true; break; }
    if (!anyAlnum) return out;

    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
        "SELECT hash, subject, body, ts, jira_keys, "
        "       MATCH(tokens) AGAINST(?) AS score "
        "FROM commits "
        "HAVING score > 0 "
        "ORDER BY score DESC "
        "LIMIT ?"));
    ps->setString(1, q);
    ps->setInt(2, limit);
    std::unique_ptr<sql::ResultSet> rs(ps->executeQuery());
    while (rs->next()) {
        CommitSearchHit h;
        h.hash      = rs->getString(1);
        h.subject   = rs->getString(2);
        h.body      = rs->getString(3);
        h.timestamp = rs->getInt64(4);
        h.score     = rs->getDouble(6);
        std::string keys = rs->getString(5);
        std::string cur;
        for (char c : keys) {
            if (c == ',') { if (!cur.empty()) { h.jira_keys.push_back(cur); cur.clear(); } }
            else cur.push_back(c);
        }
        if (!cur.empty()) h.jira_keys.push_back(cur);
        out.push_back(std::move(h));
    }

    // Load changed files for the returned commits in one query.
    if (!out.empty()) {
        std::string sql = "SELECT hash, file_path FROM commit_files WHERE hash IN (";
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (i) sql += ",";
            sql += "?";
        }
        sql += ")";
        std::unique_ptr<sql::PreparedStatement> ps2(conn_->prepareStatement(sql));
        for (std::size_t i = 0; i < out.size(); ++i) {
            ps2->setString(static_cast<unsigned int>(i + 1), out[i].hash);
        }
        std::unique_ptr<sql::ResultSet> rs2(ps2->executeQuery());
        std::unordered_map<std::string, CommitSearchHit*> byHash;
        for (auto& h : out) byHash[h.hash] = &h;
        while (rs2->next()) {
            auto it = byHash.find(rs2->getString(1));
            if (it != byHash.end()) it->second->changed_files.push_back(rs2->getString(2));
        }
    }

    return out;
}

std::vector<ChunkSearchHit> SingleStoreClient::searchChunksByVector(
    const std::string& queryEmbedding, int limit) {
    std::vector<ChunkSearchHit> out;
    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
        "SELECT file_id, file_path, chunk_key, start_line, end_line, content, "
        "       (embedding <*> ?) AS score, is_test "
        "FROM code_chunks "
        "WHERE embedding IS NOT NULL "
        "ORDER BY score DESC "
        "LIMIT ?"));
    ps->setString(1, queryEmbedding);
    ps->setInt(2, limit);
    std::unique_ptr<sql::ResultSet> rs(ps->executeQuery());
    while (rs->next()) {
        ChunkSearchHit h;
        h.file_id    = rs->getInt64(1);
        h.file_path  = rs->getString(2);
        h.chunk_key  = rs->getString(3);
        h.start_line = rs->getInt(4);
        h.end_line   = rs->getInt(5);
        h.content    = rs->getString(6);
        h.score      = rs->getDouble(7);
        h.is_test    = rs->getBoolean(8);
        out.push_back(std::move(h));
    }
    return out;
}

void SingleStoreClient::updateChunkEmbedding(
    const std::string& file_path, const std::string& chunk_key,
    const std::string& embeddingJson) {
    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
        "UPDATE code_chunks SET embedding = ? "
        "WHERE file_path = ? AND chunk_key = ?"));
    ps->setString(1, embeddingJson);
    ps->setString(2, file_path);
    ps->setString(3, chunk_key);
    ps->execute();
}

void SingleStoreClient::updateCommentEmbedding(
    const std::string& file_path, const std::string& comment_id,
    const std::string& embeddingJson) {
    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
        "UPDATE code_comments SET embedding = ? "
        "WHERE file_path = ? AND comment_id = ?"));
    ps->setString(1, embeddingJson);
    ps->setString(2, file_path);
    ps->setString(3, comment_id);
    ps->execute();
}

std::vector<SingleStoreClient::UnembeddedRow>
SingleStoreClient::unembeddedChunks(int limit) {
    std::vector<UnembeddedRow> out;
    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
        "SELECT file_path, chunk_key, content "
        "FROM code_chunks WHERE embedding IS NULL LIMIT ?"));
    ps->setInt(1, limit);
    std::unique_ptr<sql::ResultSet> rs(ps->executeQuery());
    while (rs->next()) {
        UnembeddedRow r;
        r.file_path = rs->getString(1);
        r.key       = rs->getString(2);
        r.content   = rs->getString(3);
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<SingleStoreClient::UnembeddedRow>
SingleStoreClient::unembeddedComments(int limit, bool onlyHighValue) {
    std::vector<UnembeddedRow> out;
    std::string sql =
        "SELECT file_path, comment_id, content "
        "FROM code_comments WHERE embedding IS NULL";
    if (onlyHighValue) sql += " AND is_high_value = 1";
    sql += " LIMIT ?";
    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(sql));
    ps->setInt(1, limit);
    std::unique_ptr<sql::ResultSet> rs(ps->executeQuery());
    while (rs->next()) {
        UnembeddedRow r;
        r.file_path = rs->getString(1);
        r.key       = rs->getString(2);
        r.content   = rs->getString(3);
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<ChunkSearchHit> SingleStoreClient::searchChunks(
    const std::string& query, int limit) {
    std::vector<ChunkSearchHit> out;

    // Sanitize the query for SingleStore's FT parser: strip anything that
    // isn't [A-Za-z0-9_ ] to whitespace. Wildcards etc. aren't used here
    // and brackets/quotes/colons/etc. cause "Failed to parse FullText Query".
    std::string q;
    q.reserve(query.size());
    for (unsigned char c : query) {
        if (std::isalnum(c) || c == '_' || c == ' ') q.push_back(static_cast<char>(c));
        else q.push_back(' ');
    }
    // collapse whitespace and check for at least one alnum
    bool anyAlnum = false;
    for (char c : q) if (std::isalnum(static_cast<unsigned char>(c))) { anyAlnum = true; break; }
    if (!anyAlnum) return out;

    std::unique_ptr<sql::PreparedStatement> ps(conn_->prepareStatement(
        "SELECT file_id, file_path, chunk_key, start_line, end_line, content, "
        "       MATCH(tokens) AGAINST(?) AS score, is_test "
        "FROM code_chunks "
        "HAVING score > 0 "
        "ORDER BY score DESC "
        "LIMIT ?"));
    ps->setString(1, q);
    ps->setInt(2, limit);
    std::unique_ptr<sql::ResultSet> rs(ps->executeQuery());
    while (rs->next()) {
        ChunkSearchHit h;
        h.file_id   = rs->getInt64(1);
        h.file_path = rs->getString(2);
        h.chunk_key = rs->getString(3);
        h.start_line = rs->getInt(4);
        h.end_line   = rs->getInt(5);
        h.content    = rs->getString(6);
        h.score      = rs->getDouble(7);
        h.is_test    = rs->getBoolean(8);
        out.push_back(std::move(h));
    }
    return out;
}

namespace {

using json = nlohmann::json;

// nlohmann::json rejects invalid UTF-8 in string values. Some rows in
// SingleStore contain bytes that make it past our INSERT-time sanitizer
// (e.g. from an older index run) or come through the driver in a form the
// JSON serializer refuses. Re-sanitize on the way out.
static std::string sanitizeUtf8(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        std::size_t len = 0;
        if      (c < 0x80)             len = 1;
        else if ((c & 0xE0) == 0xC0)   len = 2;
        else if ((c & 0xF0) == 0xE0)   len = 3;
        else if ((c & 0xF8) == 0xF0)   len = 4;
        else                           { out.push_back('?'); ++i; continue; }
        if (i + len > in.size()) { out.push_back('?'); ++i; continue; }
        bool ok = true;
        for (std::size_t k = 1; k < len; ++k) {
            unsigned char cc = static_cast<unsigned char>(in[i + k]);
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
        }
        if (!ok) { out.push_back('?'); ++i; continue; }
        for (std::size_t k = 0; k < len; ++k) out.push_back(in[i + k]);
        i += len;
    }
    return out;
}

void writeStreaming(const std::filesystem::path& path,
                    std::unique_ptr<sql::ResultSet> rs,
                    const std::vector<std::string>& colTypes,
                    long long& counter) {
    std::ofstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open snapshot file: " + path.string());
    while (rs->next()) {
        json row = json::object();
        for (std::size_t i = 0; i < colTypes.size(); ++i) {
            const auto& col = colTypes[i];
            std::string name = col.substr(col.find(':') + 1);
            char kind = col[0];
            unsigned int idx = static_cast<unsigned int>(i + 1);
            // Kinds:
            //   s  = string (empty when NULL)
            //   i  = int64
            //   b  = bool
            //   n  = nullable string (null in JSON when SQL NULL) — used
            //        for VECTOR columns and any other optional text.
            switch (kind) {
                case 's': row[name] = sanitizeUtf8(rs->getString(idx)); break;
                case 'i': row[name] = rs->getInt64(idx);  break;
                case 'b': row[name] = rs->getBoolean(idx);break;
                case 'n': {
                    std::string v = rs->getString(idx);
                    if (rs->wasNull()) row[name] = nullptr;
                    else               row[name] = sanitizeUtf8(v);
                    break;
                }
            }
        }
        // dump() defaults to strict UTF-8 validation. Some rows survive
        // our sanitize pass but nlohmann still complains — use its
        // "replace" error handler so a bad byte becomes U+FFFD instead of
        // throwing.
        f << row.dump(-1, ' ', false, json::error_handler_t::replace)
          << "\n";
        counter++;
    }
}

}

SingleStoreClient::SnapshotCounts
SingleStoreClient::snapshotSave(const std::filesystem::path& dir) {
    SnapshotCounts n;
    std::filesystem::create_directories(dir);

    auto q = [&](const std::string& sql) {
        std::unique_ptr<sql::Statement> s(conn_->createStatement());
        return std::unique_ptr<sql::ResultSet>(s->executeQuery(sql));
    };

    writeStreaming(dir / "files.jsonl",
        q("SELECT id, path, content_hash, size_bytes, language, is_test FROM files"),
        {"i:id","s:path","s:content_hash","i:size_bytes","s:language","b:is_test"},
        n.files);

    // `embedding :> JSON` casts a VECTOR to a JSON array text so we can
    // round-trip it through JSONL. `embedding :> TEXT` would return raw
    // packed float32 bytes, which can't be reparsed on restore.
    writeStreaming(dir / "code_chunks.jsonl",
        q("SELECT chunk_key, file_id, file_path, start_line, end_line, "
          "content, tokens, is_test, "
          "CASE WHEN embedding IS NULL THEN NULL "
          "     ELSE embedding :> JSON END AS embedding "
          "FROM code_chunks"),
        {"s:chunk_key","i:file_id","s:file_path","i:start_line","i:end_line",
         "s:content","s:tokens","b:is_test","n:embedding"},
        n.chunks);

    writeStreaming(dir / "code_comments.jsonl",
        q("SELECT comment_id, file_path, start_line, end_line, content, tokens, "
          "attached_chunk_key, kind, is_todo, is_high_value, "
          "CASE WHEN embedding IS NULL THEN NULL "
          "     ELSE embedding :> JSON END AS embedding "
          "FROM code_comments"),
        {"s:comment_id","s:file_path","i:start_line","i:end_line","s:content",
         "s:tokens","s:attached_chunk_key","s:kind","b:is_todo","b:is_high_value",
         "n:embedding"},
        n.comments);

    writeStreaming(dir / "commits.jsonl",
        q("SELECT hash, subject, body, tokens, ts, jira_keys FROM commits"),
        {"s:hash","s:subject","s:body","s:tokens","i:ts","s:jira_keys"},
        n.commits);

    writeStreaming(dir / "commit_files.jsonl",
        q("SELECT hash, file_path FROM commit_files"),
        {"s:hash","s:file_path"},
        n.commit_files);

    // Manifest — used by snapshotRestore to sanity-check.
    json manifest;
    manifest["files"] = n.files;
    manifest["chunks"] = n.chunks;
    manifest["comments"] = n.comments;
    manifest["commits"] = n.commits;
    manifest["commit_files"] = n.commit_files;
    // v2: added embedding columns on code_chunks + code_comments.
    manifest["schema_version"] = 2;
    std::ofstream mf(dir / "manifest.json");
    mf << manifest.dump(2);
    return n;
}

namespace {

// Bulk-load one JSONL file into a table via multi-row INSERT.
long long loadJsonl(sql::Connection* conn,
                    const std::filesystem::path& path,
                    const std::string& tableName,
                    const std::vector<std::string>& colTypes,
                    std::size_t batchSize) {
    if (!std::filesystem::exists(path)) return 0;

    std::ifstream f(path);
    std::string line;
    std::vector<nlohmann::json> pending;
    long long total = 0;

    std::string colList;
    for (std::size_t i = 0; i < colTypes.size(); ++i) {
        if (i) colList += ",";
        colList += colTypes[i].substr(colTypes[i].find(':') + 1);
    }
    // Per-column placeholder. Nullable string columns (n:) get NULLIF so
    // an empty-string sentinel becomes SQL NULL; the driver's setNull is
    // fussy, and SingleStore casts an array-literal string to VECTOR
    // implicitly.
    std::string placeholder = "(";
    for (std::size_t i = 0; i < colTypes.size(); ++i) {
        if (i) placeholder += ",";
        char kind = colTypes[i][0];
        placeholder += (kind == 'n') ? "NULLIF(?, '')" : "?";
    }
    placeholder += ")";

    auto flush = [&]() {
        if (pending.empty()) return;
        std::string sql = "INSERT IGNORE INTO " + tableName + " (" + colList + ") VALUES ";
        for (std::size_t i = 0; i < pending.size(); ++i) {
            if (i) sql += ",";
            sql += placeholder;
        }
        std::unique_ptr<sql::PreparedStatement> ps(conn->prepareStatement(sql));
        int p = 1;
        for (const auto& row : pending) {
            for (const auto& col : colTypes) {
                char kind = col[0];
                std::string name = col.substr(col.find(':') + 1);
                switch (kind) {
                    case 's': ps->setString(p++, row.value(name, std::string())); break;
                    case 'i': ps->setInt64(p++, row.value(name, (long long)0));   break;
                    case 'b': ps->setBoolean(p++, row.value(name, false));        break;
                    case 'n': {
                        auto it = row.find(name);
                        if (it == row.end() || it->is_null()) {
                            ps->setString(p++, std::string());
                        } else {
                            ps->setString(p++, it->get<std::string>());
                        }
                        break;
                    }
                }
            }
        }
        ps->execute();
        total += pending.size();
        pending.clear();
    };

    while (std::getline(f, line)) {
        if (line.empty()) continue;
        try {
            pending.push_back(nlohmann::json::parse(line));
        } catch (const std::exception&) {
            continue;  // skip malformed lines
        }
        if (pending.size() >= batchSize) flush();
    }
    flush();
    return total;
}

}

SingleStoreClient::SnapshotCounts
SingleStoreClient::snapshotRestore(const std::filesystem::path& dir) {
    SnapshotCounts n;
    if (!std::filesystem::exists(dir / "manifest.json")) return n;

    ensureSchema();

    n.files = loadJsonl(conn_.get(), dir / "files.jsonl", "files",
        {"i:id","s:path","s:content_hash","i:size_bytes","s:language","b:is_test"},
        200);

    n.chunks = loadJsonl(conn_.get(), dir / "code_chunks.jsonl", "code_chunks",
        {"s:chunk_key","i:file_id","s:file_path","i:start_line","i:end_line",
         "s:content","s:tokens","b:is_test","n:embedding"},
        50);

    n.comments = loadJsonl(conn_.get(), dir / "code_comments.jsonl", "code_comments",
        {"s:comment_id","s:file_path","i:start_line","i:end_line","s:content",
         "s:tokens","s:attached_chunk_key","s:kind","b:is_todo","b:is_high_value",
         "n:embedding"},
        100);

    n.commits = loadJsonl(conn_.get(), dir / "commits.jsonl", "commits",
        {"s:hash","s:subject","s:body","s:tokens","i:ts","s:jira_keys"},
        100);

    n.commit_files = loadJsonl(conn_.get(), dir / "commit_files.jsonl", "commit_files",
        {"s:hash","s:file_path"},
        200);

    flushIndex();
    return n;
}

}
