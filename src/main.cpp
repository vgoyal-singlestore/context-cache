#include <iostream>
#include <string>

#include <mysql_driver.h>
#include <cppconn/driver.h>
#include <nlohmann/json.hpp>

#include "config.h"
#include "scanner.h"
#include "chunker.h"
#include "jira_parser.h"
#include "singlestore_client.h"
#include "index_service.h"
#include "embedder.h"
#include "retriever.h"
#include "prompt_compiler.h"

#include <chrono>
#include <fstream>
#include <sstream>

int main(int argc, char** argv) {
    std::string cmd = argc > 1 ? argv[1] : "help";

    if (cmd == "help" || cmd == "--help" || cmd == "-h") {
        std::cout << "ctxcache - repository intelligence for coding LLMs\n"
                     "usage:\n"
                     "  ctxcache index               (re)build repository cache\n"
                     "  ctxcache prepare <jira.txt>  compile prompt for a Jira\n"
                     "  ctxcache inspect <jira.txt>  show retrieval signals without writing output\n"
                     "  ctxcache scan                walk repo and report file counts\n"
                     "  ctxcache save                dump DB tables to .contextcache/snapshot\n"
                     "  ctxcache restore             replay snapshot back into the DB\n"
                     "  ctxcache chunk-preview <f>   print chunk boundaries for one file\n"
                     "  ctxcache jira-preview <f>    print signals extracted from a Jira\n"
                     "  ctxcache config              show resolved config\n"
                     "  ctxcache version             show linked lib versions\n";
        return 0;
    }

    if (cmd == "prepare") {
        if (argc < 3) {
            std::cerr << "usage: ctxcache prepare <jira.txt> [--config PATH]\n";
            return 1;
        }
        try {
            std::filesystem::path jiraPath = argv[2];
            std::filesystem::path cfgPath;
            for (int i = 3; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--config" && i + 1 < argc) cfgPath = argv[++i];
                else { std::cerr << "unknown arg: " << a << "\n"; return 1; }
            }
            if (cfgPath.empty()) cfgPath = cc::findConfigFile();
            auto cfg = cc::loadConfig(cfgPath);

            cc::JiraParser jp;
            auto jira = jp.parseFile(jiraPath);

            cc::SingleStoreClient db(cfg.database);
            db.ensureSchema();
            auto snapDir = cfgPath.parent_path() / ".contextcache" / "snapshot";
            auto pre = db.counts();
            if (pre.files == 0 && pre.code_chunks == 0 &&
                std::filesystem::exists(snapDir / "manifest.json")) {
                std::cerr << "  DB empty; restoring snapshot ...\n";
                db.snapshotRestore(snapDir);
            }
            cc::Retriever retr(cfg.retrieval, db);
            if (cfg.indexing.embed_enabled) {
                try {
                    std::filesystem::path mdir = cfg.indexing.embed_model_dir;
                    if (mdir.is_relative()) mdir = cfgPath.parent_path() / mdir;
                    retr.setEmbedder(std::make_shared<cc::Embedder>(
                        mdir / "model.onnx", mdir / "vocab.txt"));
                } catch (const std::exception& e) {
                    std::cerr << "  embedder unavailable: " << e.what()
                              << " (falling back to lexical-only)\n";
                }
            }
            auto ranked = retr.retrieve(jira);

            cc::PromptCompiler pc(cfg.compiler);
            auto prompt = pc.compile(jira, ranked);

            // Write outputs relative to the config file.
            std::filesystem::path outDir = cfgPath.parent_path() / cfg.output.dir;
            std::filesystem::create_directories(outDir);
            std::filesystem::path promptPath = outDir / "compiled_prompt.md";
            std::filesystem::path metaPath   = outDir / "retrieval_metadata.json";

            {
                std::ofstream f(promptPath, std::ios::binary);
                f << prompt.text;
            }

            nlohmann::json meta;
            meta["jira"] = {
                {"title", jira.title},
                {"identifiers", jira.identifiers},
                {"phrases", jira.phrases},
                {"errors", jira.error_messages},
                {"keywords", jira.keywords},
                {"jira_keys", jira.jira_keys}
            };
            meta["prompt"] = {
                {"estimated_tokens", prompt.estimated_tokens},
                {"max_prompt_tokens", cfg.compiler.max_prompt_tokens},
                {"selected_files", prompt.selected_files},
                {"selected_chunk_keys", prompt.selected_chunk_keys},
                {"excluded_candidate_count", prompt.excluded_candidate_count}
            };
            nlohmann::json cands = nlohmann::json::array();
            for (const auto& c : ranked) {
                nlohmann::json signals = nlohmann::json::object();
                for (const auto& kv : c.signals) signals[kv.first] = kv.second;
                cands.push_back({
                    {"chunk_key", c.chunk_key},
                    {"file_path", c.file_path},
                    {"start_line", c.start_line},
                    {"end_line", c.end_line},
                    {"is_test", c.is_test},
                    {"score", c.score},
                    {"signals", signals},
                    {"reasons", c.reasons}
                });
            }
            meta["candidates"] = cands;
            {
                std::ofstream f(metaPath);
                f << meta.dump(2);
            }

            std::cout << "Prompt generated\n"
                      << "  candidates:                " << ranked.size() << "\n"
                      << "  selected implementations:  "
                      << (prompt.selected_chunk_keys.size()) << " chunks\n"
                      << "  selected files:            "
                      << prompt.selected_files.size() << "\n"
                      << "  estimated tokens:          " << prompt.estimated_tokens
                      << " / " << cfg.compiler.max_prompt_tokens << "\n"
                      << "  output:                    " << promptPath.string() << "\n"
                      << "  metadata:                  " << metaPath.string() << "\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "inspect") {
        if (argc < 3) {
            std::cerr << "usage: ctxcache inspect <jira.txt> [--config PATH]\n";
            return 1;
        }
        try {
            std::filesystem::path jiraPath = argv[2];
            std::filesystem::path cfgPath;
            for (int i = 3; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--config" && i + 1 < argc) cfgPath = argv[++i];
            }
            if (cfgPath.empty()) cfgPath = cc::findConfigFile();
            auto cfg = cc::loadConfig(cfgPath);
            cc::JiraParser jp;
            auto jira = jp.parseFile(jiraPath);
            cc::SingleStoreClient db(cfg.database);
            db.ensureSchema();
            auto snapDir = cfgPath.parent_path() / ".contextcache" / "snapshot";
            auto pre = db.counts();
            if (pre.files == 0 && pre.code_chunks == 0 &&
                std::filesystem::exists(snapDir / "manifest.json")) {
                std::cerr << "  DB empty; restoring snapshot ...\n";
                db.snapshotRestore(snapDir);
            }
            cc::Retriever retr(cfg.retrieval, db);
            if (cfg.indexing.embed_enabled) {
                try {
                    std::filesystem::path mdir = cfg.indexing.embed_model_dir;
                    if (mdir.is_relative()) mdir = cfgPath.parent_path() / mdir;
                    retr.setEmbedder(std::make_shared<cc::Embedder>(
                        mdir / "model.onnx", mdir / "vocab.txt"));
                } catch (const std::exception& e) {
                    std::cerr << "  embedder unavailable: " << e.what()
                              << " (falling back to lexical-only)\n";
                }
            }
            auto ranked = retr.retrieve(jira);
            std::cout << "Title: " << jira.title << "\n";
            std::cout << "Identifiers (" << jira.identifiers.size() << "): ";
            for (std::size_t i = 0; i < jira.identifiers.size() && i < 10; ++i)
                std::cout << jira.identifiers[i] << " ";
            std::cout << "\n\nTop candidates:\n";
            for (std::size_t i = 0; i < ranked.size() && i < 15; ++i) {
                const auto& c = ranked[i];
                std::cout << "  " << i+1 << ". "
                          << c.file_path << ":" << c.start_line << "-" << c.end_line
                          << (c.is_test ? " (TEST)" : "")
                          << "  score=" << c.score
                          << "  reasons=" << c.reasons.size() << "\n";
                for (std::size_t r = 0; r < c.reasons.size() && r < 3; ++r)
                    std::cout << "     * " << c.reasons[r] << "\n";
            }
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "embed-test") {
        try {
            std::filesystem::path modelDir = "models/bge-small-en-v1.5";
            if (argc > 2) modelDir = argv[2];
            cc::Embedder emb(modelDir / "model.onnx", modelDir / "vocab.txt");
            std::vector<std::string> texts = {
                "stored procedure calling into another stored procedure",
                "SP invocation inside process list",
                "unrelated: json serializer nullable array",
            };
            auto t0 = std::chrono::steady_clock::now();
            auto vecs = emb.embedBatch(texts);
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            auto dot = [](const std::vector<float>& a, const std::vector<float>& b) {
                double s = 0.0;
                for (std::size_t i = 0; i < a.size(); ++i) s += a[i] * b[i];
                return s;
            };
            std::cout << "embedded " << texts.size() << " texts in " << ms << "ms\n";
            std::cout << "cos(0,1) = " << dot(vecs[0], vecs[1])
                      << "  (should be high, both about SP+processlist)\n";
            std::cout << "cos(0,2) = " << dot(vecs[0], vecs[2])
                      << "  (should be low, unrelated topics)\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "save") {
        try {
            std::filesystem::path cfgPath;
            std::filesystem::path snapOverride;
            for (int i = 2; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--config" && i + 1 < argc) cfgPath = argv[++i];
                else if (a == "--dir" && i + 1 < argc) snapOverride = argv[++i];
            }
            if (cfgPath.empty()) cfgPath = cc::findConfigFile();
            auto cfg = cc::loadConfig(cfgPath);
            cc::SingleStoreClient db(cfg.database);
            auto snapDir = !snapOverride.empty() ? snapOverride
                : cfgPath.parent_path() / ".contextcache" / "snapshot";
            auto t0 = std::chrono::steady_clock::now();
            auto n = db.snapshotSave(snapDir);
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            std::cout << "Snapshot saved to " << snapDir.string() << "\n"
                      << "  files:        " << n.files << "\n"
                      << "  chunks:       " << n.chunks << "\n"
                      << "  comments:     " << n.comments << "\n"
                      << "  commits:      " << n.commits << "\n"
                      << "  commit_files: " << n.commit_files << "\n"
                      << "  duration:     " << (ms / 1000.0) << "s\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "restore") {
        try {
            std::filesystem::path cfgPath;
            std::filesystem::path snapOverride;
            for (int i = 2; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--config" && i + 1 < argc) cfgPath = argv[++i];
                else if (a == "--dir" && i + 1 < argc) snapOverride = argv[++i];
            }
            if (cfgPath.empty()) cfgPath = cc::findConfigFile();
            auto cfg = cc::loadConfig(cfgPath);
            cc::SingleStoreClient db(cfg.database);
            db.ensureSchema();
            auto snapDir = !snapOverride.empty() ? snapOverride
                : cfgPath.parent_path() / ".contextcache" / "snapshot";
            auto t0 = std::chrono::steady_clock::now();
            auto n = db.snapshotRestore(snapDir);
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            std::cout << "Snapshot restored from " << snapDir.string() << "\n"
                      << "  files:        " << n.files << "\n"
                      << "  chunks:       " << n.chunks << "\n"
                      << "  comments:     " << n.comments << "\n"
                      << "  commits:      " << n.commits << "\n"
                      << "  commit_files: " << n.commit_files << "\n"
                      << "  duration:     " << (ms / 1000.0) << "s\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "index") {
        try {
            bool rebuild = false;
            std::filesystem::path cfgPath;
            for (int i = 2; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--rebuild") rebuild = true;
                else if (a == "--config" && i + 1 < argc) cfgPath = argv[++i];
                else { std::cerr << "unknown arg: " << a << "\n"; return 1; }
            }
            if (cfgPath.empty()) cfgPath = cc::findConfigFile();
            auto cfg = cc::loadConfig(cfgPath);
            cc::SingleStoreClient db(cfg.database);
            db.ensureSchema();

            // Auto-restore if DB is empty but a snapshot exists on disk —
            // memstart wipes memsql by default, so this is the common case
            // after a cluster restart.
            auto snapDir = cfgPath.parent_path() / ".contextcache" / "snapshot";
            auto pre = db.counts();
            if (pre.files == 0 && pre.code_chunks == 0 &&
                std::filesystem::exists(snapDir / "manifest.json")) {
                std::cout << "Restoring snapshot from " << snapDir.string() << " ...\n";
                auto rn = db.snapshotRestore(snapDir);
                std::cout << "  restored " << rn.files << " files, "
                          << rn.chunks << " chunks, "
                          << rn.comments << " comments, "
                          << rn.commits << " commits\n";
            }

            cc::IndexService svc(cfg, db);
            auto s = svc.run(rebuild);
            // Save snapshot after any change so subsequent restarts survive.
            if (rebuild || s.indexed > 0 || s.commits_indexed > 0) {
                try {
                    auto sn = db.snapshotSave(snapDir);
                    std::cout << "  snapshot saved: " << sn.files << " files, "
                              << sn.chunks << " chunks, "
                              << sn.comments << " comments, "
                              << sn.commits << " commits\n";
                } catch (const std::exception& e) {
                    std::cerr << "  snapshot save failed: " << e.what() << "\n";
                }
            }
            std::cout << "Indexing complete\n"
                      << "  files discovered:     " << s.discovered << "\n"
                      << "  files indexed:        " << s.indexed << "\n"
                      << "  files skipped:        " << s.skipped_unchanged << "\n"
                      << "  skipped (empty):      " << s.skipped_empty << "\n"
                      << "  code chunks written:  " << s.chunks_written << "\n"
                      << "  comments written:     " << s.comments_written << "\n"
                      << "  commits indexed:      " << s.commits_indexed << "\n"
                      << "  chunks embedded:      " << s.chunks_embedded << "\n"
                      << "  comments embedded:    " << s.comments_embedded << "\n"
                      << "  errors:               " << s.errors << "\n"
                      << "  duration:             " << (s.elapsed_ms / 1000.0) << "s\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "db-test") {
        try {
            std::filesystem::path cfgPath;
            for (int i = 2; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--config" && i + 1 < argc) cfgPath = argv[++i];
            }
            if (cfgPath.empty()) cfgPath = cc::findConfigFile();
            auto cfg = cc::loadConfig(cfgPath);
            cc::SingleStoreClient db(cfg.database);
            db.ensureSchema();
            auto c = db.counts();
            std::cout << "connected: " << cfg.database.host << ":" << cfg.database.port
                      << "/" << cfg.database.database << "\n"
                      << "files rows: " << c.files << "\n"
                      << "code_chunks rows: " << c.code_chunks << "\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "chunk-preview") {
        if (argc < 3) {
            std::cerr << "usage: ctxcache chunk-preview <path-to-source-file>\n";
            return 1;
        }
        try {
            auto cfg = cc::loadConfig(cc::findConfigFile());
            std::filesystem::path p(argv[2]);
            std::ifstream f(p, std::ios::binary);
            if (!f) { std::cerr << "cannot open " << p << "\n"; return 1; }
            std::ostringstream ss; ss << f.rdbuf();
            cc::RepositoryFile rf;
            rf.relative_path = p.filename().string();
            rf.is_test = false;
            cc::Chunker chunker(cfg.indexing);
            auto chunks = chunker.chunk(rf, ss.str());
            std::cout << "chunks: " << chunks.size() << "\n";
            for (std::size_t i = 0; i < chunks.size() && i < 5; ++i) {
                const auto& c = chunks[i];
                std::cout << "  [" << i << "] " << c.chunk_key
                          << " lines " << c.start_line << "-" << c.end_line
                          << " (" << c.content.size() << " bytes)\n";
            }
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "jira-preview") {
        if (argc < 3) {
            std::cerr << "usage: ctxcache jira-preview <path-to-jira.txt>\n";
            return 1;
        }
        try {
            cc::JiraParser parser;
            auto t = parser.parseFile(argv[2]);
            std::cout << "title: " << t.title << "\n";
            auto dump = [](const char* label, const std::vector<std::string>& v) {
                std::cout << label << " (" << v.size() << "):";
                for (std::size_t i = 0; i < v.size() && i < 20; ++i)
                    std::cout << " " << v[i];
                if (v.size() > 20) std::cout << " ...";
                std::cout << "\n";
            };
            dump("jira_keys", t.jira_keys);
            dump("identifiers", t.identifiers);
            dump("phrases", t.phrases);
            dump("errors", t.error_messages);
            dump("keywords", t.keywords);
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "scan") {
        try {
            auto path = cc::findConfigFile();
            auto cfg = cc::loadConfig(path);
            cc::RepositoryScanner scanner(cfg.repository);
            cc::ScanStats stats;
            auto t0 = std::chrono::steady_clock::now();
            auto files = scanner.scan(&stats);
            auto t1 = std::chrono::steady_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
            std::cout << "Repository scan complete\n"
                      << "  root: " << cfg.repository.root << "\n"
                      << "  files discovered: " << files.size() << "\n"
                      << "  excluded (dir): " << stats.excluded_dir << " directories pruned\n"
                      << "  excluded (ext): " << stats.excluded_ext << " non-C/C++ files\n"
                      << "  excluded (size): " << stats.excluded_size << " oversized\n"
                      << "  excluded (binary): " << stats.excluded_binary << "\n"
                      << "  test files: " << [&]{
                          std::size_t n = 0;
                          for (auto& f : files) if (f.is_test) ++n;
                          return n;
                      }() << "\n"
                      << "  duration: " << (ms/1000.0) << "s\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        }
        return 0;
    }

    if (cmd == "config") {
        try {
            auto path = cc::findConfigFile();
            auto cfg = cc::loadConfig(path);
            std::cout << "config: " << path.string() << "\n"
                      << "repository.root: " << cfg.repository.root << "\n"
                      << "repository.exclude: " << cfg.repository.exclude.size() << " entries\n"
                      << "repository.extensions: " << cfg.repository.extensions.size() << " entries\n"
                      << "indexing.lines_per_chunk: " << cfg.indexing.lines_per_chunk << "\n"
                      << "database: " << cfg.database.user << "@" << cfg.database.host
                      << ":" << cfg.database.port << "/" << cfg.database.database << "\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        }
        return 0;
    }

    if (cmd == "version") {
        sql::mysql::MySQL_Driver* drv = sql::mysql::get_mysql_driver_instance();
        std::cout << "mysql-connector-cpp: "
                  << drv->getMajorVersion() << "." << drv->getMinorVersion()
                  << "." << drv->getPatchVersion() << "\n";
        std::cout << "nlohmann/json: "
                  << NLOHMANN_JSON_VERSION_MAJOR << "."
                  << NLOHMANN_JSON_VERSION_MINOR << "."
                  << NLOHMANN_JSON_VERSION_PATCH << "\n";
        return 0;
    }

    std::cerr << "unknown command: " << cmd << "\n";
    return 1;
}
