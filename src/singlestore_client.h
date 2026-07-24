#pragma once

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "chunker.h"
#include "comment_extractor.h"
#include "scanner.h"

namespace cc { struct GitCommit; }

namespace sql {
    class Connection;
    class PreparedStatement;
}

namespace cc {

struct FileRow {
    long long id = 0;
    std::string path;
    std::string content_hash;
    long long size_bytes = 0;
    std::string language;
    bool is_test = false;
};

struct ChunkSearchHit {
    long long file_id = 0;
    std::string file_path;
    std::string chunk_key;
    int start_line = 0;
    int end_line = 0;
    std::string content;
    double score = 0.0;
    bool is_test = false;
};

struct CommentSearchHit {
    std::string comment_id;
    std::string file_path;
    int start_line = 0;
    int end_line = 0;
    std::string content;
    std::string attached_chunk_key;
    std::string kind_str;
    bool is_todo = false;
    bool is_high_value = false;
    double score = 0.0;
};

struct CommitSearchHit {
    std::string hash;
    std::string subject;
    std::string body;
    long long timestamp = 0;
    double score = 0.0;
    std::vector<std::string> jira_keys;
    std::vector<std::string> changed_files;
};

class SingleStoreClient {
public:
    explicit SingleStoreClient(const DatabaseConfig& config);
    ~SingleStoreClient();

    SingleStoreClient(const SingleStoreClient&) = delete;
    SingleStoreClient& operator=(const SingleStoreClient&) = delete;

    void ensureSchema();

    // Ping/reconnect. Call between distinct workload phases (e.g. code
    // indexing → git indexing) to clear any lingering connection state.
    void resetConnection();

    std::optional<FileRow> findFile(const std::string& path);

    // Bulk-load every path->content_hash for the incremental skip check.
    // One roundtrip, N rows returned.
    std::unordered_map<std::string, std::string> loadAllFileHashes();

    // Insert or update the file row and replace its chunks + comments in
    // one transaction.
    long long replaceFileIndex(const RepositoryFile& file,
                               const std::vector<CodeChunk>& chunks,
                               const std::vector<CodeComment>& comments);

    void deleteFilesNotIn(const std::vector<std::string>& keepPaths);

    void flushIndex();

    // Snapshot save/restore. Dumps the code_chunks/code_comments/files/
    // commits/commit_files tables to JSONL files under `dir`, and reloads
    // them into empty tables when memsql restarts and wipes the data.
    struct SnapshotCounts {
        long long files = 0;
        long long chunks = 0;
        long long comments = 0;
        long long commits = 0;
        long long commit_files = 0;
    };
    SnapshotCounts snapshotSave(const std::filesystem::path& dir);
    SnapshotCounts snapshotRestore(const std::filesystem::path& dir);

    struct IndexCounts {
        long long files = 0;
        long long code_chunks = 0;
        long long code_comments = 0;
        long long commits = 0;
        long long commit_files = 0;
    };
    IndexCounts counts();

    std::vector<ChunkSearchHit> searchChunks(const std::string& query, int limit);
    std::vector<CommentSearchHit> searchComments(const std::string& query, int limit);
    std::vector<CommitSearchHit> searchCommits(const std::string& query, int limit);

    // Vector search over code_chunks.embedding. `queryEmbedding` is a
    // 384-dim L2-normalized vector serialized as a JSON array string.
    // Returns candidates ranked by dot product with the query.
    std::vector<ChunkSearchHit> searchChunksByVector(
        const std::string& queryEmbedding, int limit);

    // Bulk update embeddings for chunks/comments that already exist.
    void updateChunkEmbedding(const std::string& file_path,
                              const std::string& chunk_key,
                              const std::string& embeddingJson);
    void updateCommentEmbedding(const std::string& file_path,
                                const std::string& comment_id,
                                const std::string& embeddingJson);

    // Rows still missing an embedding — for incremental catchup.
    struct UnembeddedRow {
        std::string file_path;
        std::string key;       // chunk_key or comment_id
        std::string content;
    };
    std::vector<UnembeddedRow> unembeddedChunks(int limit);
    std::vector<UnembeddedRow> unembeddedComments(int limit,
                                                  bool onlyHighValue);

    // Replace the entire commit history in one transaction. On columnstore
    // this is fine because the history table is small (thousands of rows).
    void replaceGitHistory(const std::vector<GitCommit>& commits);

private:
    DatabaseConfig cfg_;
    std::unique_ptr<sql::Connection> conn_;

    void exec(const std::string& sql);
    static std::string tokenize(const std::string& content);
};

}
