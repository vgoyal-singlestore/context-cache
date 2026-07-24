#include "index_service.h"

#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_map>

#include "chunker.h"
#include "comment_extractor.h"
#include "embedder.h"
#include "git_indexer.h"
#include "scanner.h"

namespace cc {

namespace {

std::string readFile(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

}

IndexService::IndexService(const Config& cfg, SingleStoreClient& db)
    : cfg_(cfg), db_(db) {}

IndexSummary IndexService::run(bool rebuild) {
    IndexSummary sum;
    auto t0 = std::chrono::steady_clock::now();

    RepositoryScanner scanner(cfg_.repository);
    ScanStats stats;
    auto files = scanner.scan(&stats);
    sum.discovered = files.size();

    Chunker chunker(cfg_.indexing);
    CommentExtractor commenter;

    // One roundtrip loads every path->hash — the per-file DB round-trip
    // dominated wall time in the 40-file smoke test (~115ms/file).
    std::unordered_map<std::string, std::string> existingHashes;
    if (!rebuild) {
        existingHashes = db_.loadAllFileHashes();
    }

    std::size_t progressEvery = std::max<std::size_t>(50, files.size() / 40);
    std::size_t counter = 0;

    for (const auto& rf : files) {
        counter++;
        try {
            if (!rebuild) {
                auto it = existingHashes.find(rf.relative_path);
                if (it != existingHashes.end() && it->second == rf.content_hash) {
                    sum.skipped_unchanged++;
                    continue;
                }
            }

            std::string content = readFile(rf.absolute_path);
            if (content.empty()) {
                sum.skipped_empty++;
                continue;
            }

            auto chunks = chunker.chunk(rf, content);
            auto comments = commenter.extract(rf, content, chunks);
            db_.replaceFileIndex(rf, chunks, comments);
            sum.indexed++;
            sum.chunks_written += chunks.size();
            sum.comments_written += comments.size();
        } catch (const std::exception& e) {
            std::cerr << "  error indexing " << rf.relative_path
                      << " (size=" << rf.size_bytes << "): "
                      << e.what() << "\n";
            sum.errors++;
        }
        if (counter % progressEvery == 0) {
            std::cout << "  " << counter << "/" << files.size()
                      << " (indexed=" << sum.indexed
                      << " skipped=" << sum.skipped_unchanged
                      << " chunks=" << sum.chunks_written << ")\n"
                      << std::flush;
        }
    }

    // Remove records for files that no longer exist. Only run when the file
    // set could have shrunk (i.e. we actually indexed something or someone
    // asked for a rebuild). On a pure-skip run this is a no-op and skipping
    // it saves ~100s on the memsql tree.
    if (rebuild || sum.indexed > 0) {
        std::vector<std::string> keep;
        keep.reserve(files.size());
        for (const auto& f : files) keep.push_back(f.relative_path);
        try {
            db_.deleteFilesNotIn(keep);
        } catch (const std::exception& e) {
            std::cerr << "  cleanup error: " << e.what() << "\n";
        }
        db_.flushIndex();
    }

    // Git indexing. Failures here are non-fatal — history is optional
    // evidence per §4.3.
    if (cfg_.indexing.index_git) {
        try {
            GitIndexer gi(cfg_.repository.root, db_);
            sum.commits_indexed = gi.index(cfg_.indexing.git_max_commits);
        } catch (const std::exception& e) {
            std::cerr << "  git indexing failed: " << e.what() << "\n";
        }
    }

    // Embedding pass: pick up any chunks/comments still missing a vector.
    // Runs after code + comment writes so it catches everything from this
    // pass (and from any earlier pass that didn't have embeddings on).
    // Failures don't block the rest of the index.
    if (cfg_.indexing.embed_enabled) {
        try {
            std::filesystem::path dir = cfg_.indexing.embed_model_dir;
            Embedder emb(dir / "model.onnx", dir / "vocab.txt");
            const int kFetch = 512;

            // Chunks first (highest-value evidence).
            while (true) {
                auto rows = db_.unembeddedChunks(kFetch);
                if (rows.empty()) break;
                std::vector<std::string> texts;
                texts.reserve(rows.size());
                for (const auto& r : rows) texts.push_back(r.content);
                auto vecs = emb.embedBatch(texts);
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    db_.updateChunkEmbedding(rows[i].file_path, rows[i].key,
                                             vectorToJsonArray(vecs[i]));
                    sum.chunks_embedded++;
                }
                std::cout << "  embedded " << sum.chunks_embedded
                          << " chunks so far\n" << std::flush;
                if (static_cast<int>(rows.size()) < kFetch) break;
            }

            // High-value comments.
            while (true) {
                auto rows = db_.unembeddedComments(kFetch, /*onlyHighValue=*/true);
                if (rows.empty()) break;
                std::vector<std::string> texts;
                texts.reserve(rows.size());
                for (const auto& r : rows) texts.push_back(r.content);
                auto vecs = emb.embedBatch(texts);
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    db_.updateCommentEmbedding(rows[i].file_path, rows[i].key,
                                               vectorToJsonArray(vecs[i]));
                    sum.comments_embedded++;
                }
                std::cout << "  embedded " << sum.comments_embedded
                          << " comments so far\n" << std::flush;
                if (static_cast<int>(rows.size()) < kFetch) break;
            }
            db_.flushIndex();
        } catch (const std::exception& e) {
            std::cerr << "  embedding failed: " << e.what() << "\n";
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    sum.elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    return sum;
}

}
