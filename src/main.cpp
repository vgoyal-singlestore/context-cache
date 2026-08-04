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
#include "llm_client.h"
#include "repo_tools.h"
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
                     "  ctxcache llm-test [prompt]   sanity-check Bedrock connectivity\n"
                     "  ctxcache compare <jira.txt> [--models m1,m2,...] [--judge-model M]\n"
                     "                              benchmark agentic LLM vs. ContextCache+LLM\n"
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

    if (cmd == "compare") {
        // Runs two paths against the same Jira and records everything for
        // later analysis. Path A is baseline (Claude with just the Jira
        // text). Path B is our tool (compiled evidence prompt). A third
        // Claude call judges both answers side-by-side.
        if (argc < 3) {
            std::cerr << "usage: ctxcache compare <jira.txt> "
                         "[--config PATH] [--models m1,m2,...] "
                         "[--judge-model M]\n";
            return 1;
        }
        try {
            std::filesystem::path jiraPath = argv[2];
            std::filesystem::path cfgPath;
            std::vector<std::string> answerModels;
            std::string judgeModelOverride;
            for (int i = 3; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--config" && i + 1 < argc) cfgPath = argv[++i];
                else if (a == "--models" && i + 1 < argc) {
                    std::string list = argv[++i];
                    std::size_t s = 0;
                    while (s < list.size()) {
                        std::size_t e = list.find(',', s);
                        if (e == std::string::npos) e = list.size();
                        std::string tok = list.substr(s, e - s);
                        if (!tok.empty()) answerModels.push_back(tok);
                        s = e + 1;
                    }
                }
                else if (a == "--judge-model" && i + 1 < argc)
                    judgeModelOverride = argv[++i];
            }
            if (cfgPath.empty()) cfgPath = cc::findConfigFile();
            auto cfg = cc::loadConfig(cfgPath);
            if (!cfg.llm.enabled) {
                std::cerr << "llm.enabled must be true for compare\n";
                return 1;
            }

            // Read the raw Jira text.
            std::string rawJira;
            {
                std::ifstream f(jiraPath, std::ios::binary);
                if (!f) throw std::runtime_error("cannot open " + jiraPath.string());
                std::ostringstream ss; ss << f.rdbuf();
                rawJira = ss.str();
            }

            // Compile the ContextCache prompt once — it's deterministic
            // and independent of the answer model.
            std::cout << "==> Compiling ContextCache prompt (deterministic)\n";
            cc::JiraParser jp;
            auto jira = jp.parseFile(jiraPath);
            cc::SingleStoreClient db(cfg.database);
            db.ensureSchema();
            cc::Retriever retr(cfg.retrieval, db);
            if (cfg.indexing.embed_enabled) {
                try {
                    std::filesystem::path mdir = cfg.indexing.embed_model_dir;
                    if (mdir.is_relative()) mdir = cfgPath.parent_path() / mdir;
                    retr.setEmbedder(std::make_shared<cc::Embedder>(
                        mdir / "model.onnx", mdir / "vocab.txt"));
                } catch (const std::exception&) {}
            }
            auto ranked = retr.retrieve(jira);
            cc::PromptCompiler pc(cfg.compiler);
            auto prompt = pc.compile(jira, ranked);

            // If no --models given, run once with the config's model.
            if (answerModels.empty()) answerModels.push_back(cfg.llm.model_id);
            std::string judgeModelId = judgeModelOverride.empty()
                ? cfg.llm.model_id : judgeModelOverride;

            // Base LlmConfig template — cloned per answer model.
            auto makeLcFor = [&](const std::string& modelId) {
                cc::LlmConfig lc;
                lc.provider = cfg.llm.provider;
                lc.model_id = modelId;
                lc.region   = cfg.llm.region;
                lc.max_tokens = cfg.llm.max_tokens;
                lc.temperature = cfg.llm.temperature;
                lc.timeout_seconds = cfg.llm.timeout_seconds;
                return lc;
            };

            // Judge client is shared across all model runs of this Jira.
            cc::LlmClient judgeClient(makeLcFor(judgeModelId));

            // Rolling summary lines for the final stdout table.
            std::vector<std::string> summaryLines;

          for (const auto& answerModel : answerModels) {
            std::cout << "\n########## MODEL: " << answerModel
                      << " ##########\n";
            cc::LlmConfig lc = makeLcFor(answerModel);
            cc::LlmClient client(lc);

            auto now = []() {
                return std::chrono::steady_clock::now();
            };
            auto ms_since = [](auto t0) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
            };

            // ---- Path A: agentic Claude with repo tools ----
            // Fair baseline. Claude gets grep_repo / read_file / list_dir /
            // search_files scoped to the repo. Loops until it emits an
            // end_turn (final answer), or we hit caps.
            std::cout << "==> Path A (agentic LLM with repo tools)\n";
            const std::string baselineSystem =
                "You are a senior C++ engineer investigating a Jira ticket "
                "in the MemSQL/SingleStore engine. You have four read-only "
                "tools: grep_repo, read_file, list_dir, search_files. "
                "Investigate the repository until you can produce: "
                "(1) likely subsystem, (2) real file paths and functions "
                "to modify with line ranges, (3) minimal implementation plan, "
                "(4) regression-test plan, (5) uncertainties. Cite real code "
                "you have read. Stop calling tools once you have enough "
                "evidence.";
            cc::RepoTools tools(cfg.repository.root);
            std::vector<cc::LlmTool> toolDefs = {
                {"grep_repo",    "Recursive grep over the repo.",     cc::RepoTools::schemaGrepRepo()},
                {"read_file",    "Read a specific file line range.",  cc::RepoTools::schemaReadFile()},
                {"list_dir",     "List entries of a directory.",      cc::RepoTools::schemaListDir()},
                {"search_files", "Find files by glob or substring.",  cc::RepoTools::schemaSearchFiles()},
            };

            std::vector<cc::LlmMessage> convo = { cc::LlmMessage::userText(rawJira) };
            long long msA = 0;
            int aInTokens = 0, aOutTokens = 0;
            int turnCount = 0;
            constexpr int kMaxTurns = 50;
            constexpr int kMaxTotalTokens = 200000;
            cc::LlmResponse respA;
            auto tA = now();
            auto forceFinalAnswer = [&](const char* reason) {
                std::cerr << "  path A: " << reason
                          << ", forcing final answer\n";
                convo.push_back(cc::LlmMessage::userText(
                    "You have used enough tools. Do not call any more tools. "
                    "Produce the final answer NOW using the evidence you have "
                    "gathered: (1) likely subsystem, (2) real file paths and "
                    "functions to modify with line ranges, (3) implementation "
                    "plan, (4) regression tests, (5) uncertainties."));
                respA = client.complete(baselineSystem, convo, /*tools=*/{});
                aInTokens  += respA.input_tokens;
                aOutTokens += respA.output_tokens;
            };

            while (true) {
                turnCount++;
                if (turnCount > kMaxTurns) {
                    forceFinalAnswer("hit turn cap");
                    break;
                }
                if (aInTokens + aOutTokens > kMaxTotalTokens) {
                    forceFinalAnswer("hit token cap");
                    break;
                }
                auto r = client.complete(baselineSystem, convo, toolDefs);
                aInTokens  += r.input_tokens;
                aOutTokens += r.output_tokens;
                std::cout << "  turn " << turnCount << ": "
                          << r.input_tokens << " in / "
                          << r.output_tokens << " out, "
                          << "stop=" << r.stop_reason << "\n";

                // Record the assistant turn verbatim (all content blocks).
                convo.push_back({ "assistant", r.content });

                if (r.stop_reason != "tool_use") {
                    respA = r;
                    break;
                }

                // Build the user tool_result message covering every tool_use
                // block the assistant emitted.
                cc::LlmMessage toolReply;
                toolReply.role = "user";
                for (const auto& b : r.content) {
                    if (b.kind != "tool_use") continue;
                    bool isError = false;
                    std::string out = tools.dispatch(b.tool_name, b.tool_input, &isError);
                    // Cap each tool result to avoid drowning the context.
                    constexpr std::size_t kMaxToolOut = 40'000;
                    if (out.size() > kMaxToolOut) {
                        out = out.substr(0, kMaxToolOut) + "\n[...truncated...]";
                    }
                    cc::LlmContent tr;
                    tr.kind = "tool_result";
                    tr.tool_id = b.tool_id;
                    tr.text = out;
                    tr.is_error = isError;
                    toolReply.content.push_back(std::move(tr));
                    std::cout << "    -> " << b.tool_name
                              << " (" << out.size() << " bytes"
                              << (isError ? ", ERROR" : "") << ")\n";
                }
                convo.push_back(std::move(toolReply));
            }
            msA = ms_since(tA);

            // ---- Path B ----
            auto tB = now();
            auto respB = client.ask(
                /*system=*/"",  // the compiled prompt carries its own ROLE section
                prompt.text);
            long long msB = ms_since(tB);

            // ---- Judge ----
            std::cout << "==> Judge\n";
            std::string judgePrompt =
                "You are grading two answers to a MemSQL Jira ticket.\n"
                "Score EACH of A and B on four axes, 1..5 integers (5 best):\n"
                "  - correct_subsystem: does the answer identify the right area?\n"
                "  - cites_real_files: are the files/symbols mentioned real memsql code (not invented)?\n"
                "  - actionable_plan: is the implementation plan concrete and specific?\n"
                "  - hallucination_free: does it avoid claims not supported by evidence?\n"
                "\n"
                "Respond with ONLY a compact JSON object of shape:\n"
                "  {\"a\": {\"correct_subsystem\":N,\"cites_real_files\":N,\"actionable_plan\":N,\"hallucination_free\":N,\"note\":\"...\"},\n"
                "   \"b\": {\"correct_subsystem\":N,\"cites_real_files\":N,\"actionable_plan\":N,\"hallucination_free\":N,\"note\":\"...\"},\n"
                "   \"winner\": \"a\" | \"b\" | \"tie\",\n"
                "   \"reason\": \"one sentence\"}\n"
                "\n"
                "===== JIRA =====\n" + rawJira + "\n"
                "===== ANSWER A (agentic LLM with repo tools) =====\n" +
                respA.textOnly() + "\n"
                "===== ANSWER B (ContextCache + LLM) =====\n" +
                respB.textOnly() + "\n";
            auto tJ = now();
            auto respJ = judgeClient.ask("", judgePrompt);
            long long msJ = ms_since(tJ);

            nlohmann::json judgeParsed;
            try {
                // Judge may wrap its JSON in prose; find first '{' .. last '}'.
                std::string judgeText = respJ.textOnly();
                auto a = judgeText.find('{');
                auto b = judgeText.rfind('}');
                if (a != std::string::npos && b != std::string::npos && b > a) {
                    judgeParsed = nlohmann::json::parse(
                        judgeText.substr(a, b - a + 1));
                }
            } catch (const std::exception& e) {
                judgeParsed["error"] = e.what();
            }

            // Compose result.
            nlohmann::json out;
            out["jira_path"] = jiraPath.string();
            out["answer_model_id"]  = lc.model_id;
            out["judge_model_id"]   = judgeModelId;
            out["a_agentic_llm"] = {
                {"prompt_bytes", rawJira.size()},
                {"response",     respA.textOnly()},
                {"turns",        turnCount},
                {"input_tokens", aInTokens},
                {"output_tokens",aOutTokens},
                {"wall_ms",      msA}
            };
            out["b_contextcache"] = {
                {"prompt_bytes", prompt.text.size()},
                {"prompt_estimated_tokens", prompt.estimated_tokens},
                {"selected_files", prompt.selected_files},
                {"selected_chunks", prompt.selected_chunk_keys.size()},
                {"response",     respB.textOnly()},
                {"input_tokens", respB.input_tokens},
                {"output_tokens",respB.output_tokens},
                {"wall_ms",      msB}
            };
            out["judge"] = {
                {"input_tokens", respJ.input_tokens},
                {"output_tokens",respJ.output_tokens},
                {"wall_ms",      msJ},
                {"raw",          respJ.textOnly()},
                {"parsed",       judgeParsed}
            };

            // Write per-run JSON + append summary line.
            std::filesystem::path outDir =
                cfgPath.parent_path() / ".contextcache" / "compare";
            std::filesystem::create_directories(outDir);
            std::string stem = jiraPath.stem().string();
            // Model-tagged filename so per-model runs don't clobber each
            // other. Strip provider prefix + version cruft so filenames
            // stay short and human-readable.
            std::string modelTag = lc.model_id;
            auto lastSlash = modelTag.find('/');
            if (lastSlash != std::string::npos) modelTag = modelTag.substr(lastSlash + 1);
            for (auto& c : modelTag) if (c == ':' || c == '.') c = '-';
            std::filesystem::path perRun = outDir / (stem + "__" + modelTag + ".json");
            {
                std::ofstream f(perRun);
                f << out.dump(2);
            }
            {
                std::ofstream f(outDir / "summary.jsonl", std::ios::app);
                nlohmann::json summary;
                summary["jira"] = stem;
                summary["answer_model"] = lc.model_id;
                summary["judge_model"]  = judgeModelId;
                summary["a_tokens_in"]  = aInTokens;
                summary["a_tokens_out"] = aOutTokens;
                summary["a_turns"]      = turnCount;
                summary["a_wall_ms"]    = msA;
                summary["b_tokens_in"]  = respB.input_tokens;
                summary["b_tokens_out"] = respB.output_tokens;
                summary["b_wall_ms"]    = msB;
                if (judgeParsed.contains("winner"))
                    summary["winner"] = judgeParsed["winner"];
                if (judgeParsed.contains("a") && judgeParsed.contains("b")) {
                    auto sumOf = [](const nlohmann::json& j) {
                        int s = 0;
                        for (const auto& k :
                            {"correct_subsystem","cites_real_files",
                             "actionable_plan","hallucination_free"}) {
                            s += j.value(k, 0);
                        }
                        return s;
                    };
                    summary["a_total_score"] = sumOf(judgeParsed["a"]);
                    summary["b_total_score"] = sumOf(judgeParsed["b"]);
                }
                f << summary.dump() << "\n";
            }

            std::cout << "\n=== " << lc.model_id << " ===\n";
            std::cout << "A (agentic LLM): " << aInTokens
                      << " in / " << aOutTokens << " out, "
                      << turnCount << " turns, "
                      << (msA / 1000.0) << "s\n";
            std::cout << "B (ctxcache):    " << respB.input_tokens
                      << " in / " << respB.output_tokens << " out, "
                      << (msB / 1000.0) << "s\n";
            std::cout << "Judge (" << judgeModelId << "): "
                      << respJ.input_tokens << " in / "
                      << respJ.output_tokens << " out, "
                      << (msJ / 1000.0) << "s\n";
            std::string winnerStr = judgeParsed.contains("winner")
                ? judgeParsed["winner"].dump() : std::string("?");
            std::cout << "Winner: " << winnerStr << "\n";
            std::cout << "Written: " << perRun.string() << "\n";

            {
                std::ostringstream line;
                line << lc.model_id << "  A=" << aInTokens/1000 << "k"
                     << " B=" << respB.input_tokens/1000 << "k"
                     << " ratio=" << (respB.input_tokens ? aInTokens / respB.input_tokens : 0) << "x"
                     << " winner=" << winnerStr;
                summaryLines.push_back(line.str());
            }
          }  // for answerModels

            std::cout << "\n########## ALL MODELS ##########\n";
            for (const auto& line : summaryLines) std::cout << "  " << line << "\n";
        } catch (const std::exception& e) {
            std::cerr << "error: " << e.what() << "\n"; return 1;
        }
        return 0;
    }

    if (cmd == "llm-test") {
        try {
            auto cfgPath = cc::findConfigFile();
            auto cfg = cc::loadConfig(cfgPath);
            if (!cfg.llm.enabled) {
                std::cerr << "llm.enabled is false in config; flip it on to use.\n";
                return 1;
            }
            cc::LlmConfig lc;
            lc.provider = cfg.llm.provider;
            lc.model_id = cfg.llm.model_id;
            lc.region = cfg.llm.region;
            lc.max_tokens = cfg.llm.max_tokens;
            lc.temperature = cfg.llm.temperature;
            lc.timeout_seconds = cfg.llm.timeout_seconds;
            cc::LlmClient client(lc);
            std::string userText = "Reply with the single word: OK";
            if (argc > 2) userText = argv[2];
            auto t0 = std::chrono::steady_clock::now();
            auto resp = client.ask(
                "You are a terse assistant. Answer as briefly as possible.",
                userText);
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            std::cout << "model:  " << lc.model_id << "\n"
                      << "region: " << lc.region << "\n"
                      << "in/out tokens: " << resp.input_tokens
                      << " / " << resp.output_tokens << "\n"
                      << "stop:   " << resp.stop_reason << "\n"
                      << "wall:   " << (ms / 1000.0) << "s\n"
                      << "---\n" << resp.textOnly() << "\n";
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
