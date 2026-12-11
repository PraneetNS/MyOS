#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "llama.h"
#include "json.hpp"
#include "json-schema-to-grammar.h"

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

#ifndef LLAMA_VARIANT_NAME
#if defined(__AVX2__)
#define LLAMA_VARIANT_NAME "avx2"
#else
#define LLAMA_VARIANT_NAME "sse2"
#endif
#endif

static void quiet_log_cb(enum ggml_log_level level, const char* text, void* user_data) {
    (void)level; (void)text; (void)user_data;
}

static uint64_t read_meminfo_kb(const char* key) {
    std::ifstream f("/proc/meminfo");
    if (!f) return 0;
    std::string line;
    size_t klen = std::strlen(key);
    while (std::getline(f, line)) {
        if (line.compare(0, klen, key) == 0) {
            const char* p = line.c_str() + klen;
            while (*p == ' ' || *p == '\t') p++;
            return std::strtoull(p, nullptr, 10);
        }
    }
    return 0;
}

static uint64_t get_file_size_bytes(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
    return (uint64_t)st.st_size;
}

static uint64_t estimate_rss_mb(uint64_t mem_free_before_kb) {
    uint64_t mem_free_now_kb = read_meminfo_kb("MemFree:");
    if (mem_free_before_kb > mem_free_now_kb) {
        return (mem_free_before_kb - mem_free_now_kb) / 1024ULL;
    }
    return 0;
}

struct LlamaEngine {
    llama_model* model = nullptr;
    llama_context* ctx = nullptr;
    const llama_vocab* vocab = nullptr;
    std::vector<llama_token> cached_tokens;
    int n_ctx = 1024;
    int n_threads = 1;
    uint64_t mem_free_before_kb = 0;

    ~LlamaEngine() {
        if (ctx) llama_free(ctx);
        if (model) llama_model_free(model);
    }

    bool load(const std::string& model_path, int ctx_len, int threads, uint64_t max_rss_mb, std::string& err_code, std::string& err_msg) {
        n_ctx = ctx_len;
        n_threads = std::max(1, threads);
        mem_free_before_kb = read_meminfo_kb("MemFree:");

        uint64_t fsz = get_file_size_bytes(model_path);
        if (fsz == 0) {
            err_code = "not_found";
            err_msg = "GGUF model file missing or empty: " + model_path;
            return false;
        }

        uint64_t model_mb = (fsz + (1024ULL * 1024ULL - 1ULL)) / (1024ULL * 1024ULL);
        uint64_t kv_est_mb = std::max<uint64_t>(16ULL, (uint64_t)n_ctx / 32ULL);
        uint64_t est_total_mb = model_mb + kv_est_mb;

        if (max_rss_mb > 0 && est_total_mb > max_rss_mb) {
            err_code = "oom";
            err_msg = "Model estimated memory (" + std::to_string(est_total_mb) +
                      " MB) exceeds modeld max_rss_mb (" + std::to_string(max_rss_mb) + " MB)";
            return false;
        }
        uint64_t free_mb = mem_free_before_kb / 1024ULL;
        if (free_mb > 0 && est_total_mb + 24ULL > free_mb) {
            err_code = "oom";
            err_msg = "Insufficient free RAM (" + std::to_string(free_mb) +
                      " MB free, need ~" + std::to_string(est_total_mb + 24ULL) + " MB)";
            return false;
        }

        llama_model_params mparams = llama_model_default_params();
        mparams.use_mmap = true;
        mparams.use_mlock = false;
        mparams.n_gpu_layers = 0;

        model = llama_model_load_from_file(model_path.c_str(), mparams);
        if (!model) {
            err_code = "load_failed";
            err_msg = "llama_model_load_from_file failed for " + model_path;
            return false;
        }

        llama_context_params cparams = llama_context_default_params();
        cparams.n_ctx = (uint32_t)n_ctx;
        cparams.n_batch = (uint32_t)std::min(n_ctx, 512);
        cparams.n_threads = n_threads;
        cparams.n_threads_batch = n_threads;

        ctx = llama_init_from_model(model, cparams);
        if (!ctx) {
            llama_model_free(model);
            model = nullptr;
            err_code = "oom";
            err_msg = "llama_init_from_model failed (OOM allocating KV cache)";
            return false;
        }

        vocab = llama_model_get_vocab(model);
        cached_tokens.clear();
        return true;
    }

    struct GenResult {
        bool ok = false;
        bool grammar_applied = false;
        std::string error;
        std::string text;
        int in_tokens = 0;
        int out_tokens = 0;
        int kv_reused = 0;
        double prompt_ms = 0.0;
        double gen_ms = 0.0;
        double tok_per_sec = 0.0;
        uint64_t rss_mb = 0;
    };

    GenResult generate(const std::string& prompt, int max_tokens, float temp, uint32_t seed,
                       const std::string& grammar_str, bool stream_tokens) {
        GenResult res;
        if (!model || !ctx || !vocab) {
            res.error = "model_not_loaded";
            return res;
        }

        int n_prompt = -llama_tokenize(vocab, prompt.c_str(), (int)prompt.size(), nullptr, 0, true, true);
        if (n_prompt <= 0) {
            res.error = "tokenize_failed";
            return res;
        }
        std::vector<llama_token> prompt_tokens((size_t)n_prompt);
        if (llama_tokenize(vocab, prompt.c_str(), (int)prompt.size(), prompt_tokens.data(), n_prompt, true, true) < 0) {
            res.error = "tokenize_failed";
            return res;
        }

        if (n_prompt + max_tokens >= n_ctx) {
            int max_p = std::max(1, n_ctx - std::min(max_tokens, n_ctx / 2) - 4);
            if (n_prompt > max_p) {
                prompt_tokens.resize((size_t)max_p);
                n_prompt = max_p;
            }
        }

        /* Compute longest common prefix with KV cache */
        int lcp = 0;
        int max_lcp = (int)std::min(cached_tokens.size(), prompt_tokens.size());
        while (lcp < max_lcp && cached_tokens[(size_t)lcp] == prompt_tokens[(size_t)lcp]) {
            lcp++;
        }
        /* Always evaluate at least 1 token so logits are freshly produced */
        if (lcp >= n_prompt && n_prompt > 0) {
            lcp = n_prompt - 1;
        }

        llama_kv_cache_seq_rm(ctx, 0, lcp, -1);
        cached_tokens.resize((size_t)lcp);
        res.kv_reused = lcp;
        res.in_tokens = n_prompt;

        auto t_p0 = std::chrono::steady_clock::now();
        int n_eval = n_prompt - lcp;
        int pos = lcp;
        const int batch_cap = std::min(n_ctx, 512);
        while (pos < n_prompt) {
            int chunk = std::min(batch_cap, n_prompt - pos);
            llama_batch batch = llama_batch_init(chunk, 0, 1);
            for (int i = 0; i < chunk; i++) {
                batch.token[i] = prompt_tokens[(size_t)(pos + i)];
                batch.pos[i] = pos + i;
                batch.n_seq_id[i] = 1;
                batch.seq_id[i][0] = 0;
                batch.logits[i] = (pos + i == n_prompt - 1) ? 1 : 0;
            }
            batch.n_tokens = chunk;
            int rc = llama_decode(ctx, batch);
            llama_batch_free(batch);
            if (rc != 0) {
                cached_tokens.clear();
                llama_kv_cache_clear(ctx);
                res.error = "decode_prompt_failed";
                return res;
            }
            pos += chunk;
        }
        auto t_p1 = std::chrono::steady_clock::now();
        res.prompt_ms = std::chrono::duration<double, std::milli>(t_p1 - t_p0).count();
        (void)n_eval;

        cached_tokens = prompt_tokens;

        /* Build sampler chain (with optional GBNF grammar!) */
        llama_sampler_chain_params sparams = llama_sampler_chain_default_params();
        llama_sampler* smpl = llama_sampler_chain_init(sparams);
        if (!grammar_str.empty()) {
            llama_sampler* grm = llama_sampler_init_grammar(vocab, grammar_str.c_str(), "root");
            if (!grm) {
                llama_sampler_free(smpl);
                res.error = "invalid_grammar";
                return res;
            }
            llama_sampler_chain_add(smpl, grm);
            res.grammar_applied = true;
        }
        if (temp <= 0.0f) {
            llama_sampler_chain_add(smpl, llama_sampler_init_greedy());
        } else {
            llama_sampler_chain_add(smpl, llama_sampler_init_top_k(40));
            llama_sampler_chain_add(smpl, llama_sampler_init_top_p(0.95f, 1));
            llama_sampler_chain_add(smpl, llama_sampler_init_temp(temp));
            llama_sampler_chain_add(smpl, llama_sampler_init_dist(seed));
        }

        auto t_g0 = std::chrono::steady_clock::now();
        int cur_pos = n_prompt;
        int json_depth = 0;
        bool json_started = false;
        bool in_str = false;
        bool esc = false;
        for (int step = 0; step < max_tokens; step++) {
            llama_token tok = llama_sampler_sample(smpl, ctx, -1);

            if (llama_vocab_is_eog(vocab, tok)) {
                break;
            }

            char piece[256];
            int plen = llama_token_to_piece(vocab, tok, piece, sizeof(piece) - 1, 0, true);
            if (plen > 0) {
                piece[plen] = '\0';
                res.text.append(piece, (size_t)plen);
                if (stream_tokens) {
                    json ev = {{"type", "token"}, {"text", std::string(piece, (size_t)plen)}};
                    std::cout << ev.dump() << "\n" << std::flush;
                }
                if (!grammar_str.empty()) {
                    for (int k = 0; k < plen; k++) {
                        char ch = piece[k];
                        if (in_str) {
                            if (esc) esc = false;
                            else if (ch == '\\') esc = true;
                            else if (ch == '"') in_str = false;
                        } else {
                            if (ch == '"') in_str = true;
                            else if (ch == '{') { json_depth++; json_started = true; }
                            else if (ch == '}') { json_depth--; }
                        }
                    }
                }
            }

            res.out_tokens++;
            if (json_started && json_depth == 0) break;
            if (cur_pos >= n_ctx - 1) break;

            llama_batch batch = llama_batch_init(1, 0, 1);
            batch.token[0] = tok;
            batch.pos[0] = cur_pos;
            batch.n_seq_id[0] = 1;
            batch.seq_id[0][0] = 0;
            batch.logits[0] = 1;
            batch.n_tokens = 1;
            int rc = llama_decode(ctx, batch);
            llama_batch_free(batch);
            if (rc != 0) break;
            cached_tokens.push_back(tok);
            cur_pos++;
        }
        auto t_g1 = std::chrono::steady_clock::now();
        llama_sampler_free(smpl);

        res.gen_ms = std::chrono::duration<double, std::milli>(t_g1 - t_g0).count();
        if (res.gen_ms > 0.0 && res.out_tokens > 0) {
            res.tok_per_sec = ((double)res.out_tokens * 1000.0) / res.gen_ms;
        }
        res.rss_mb = estimate_rss_mb(mem_free_before_kb);
        res.ok = true;
        return res;
    }
};

int main(int argc, char** argv) {
    llama_log_set(quiet_log_cb, nullptr);
    llama_backend_init();

    std::string mode = "serve";
    std::string model_path;
    std::string batch_file;
    int n_ctx = 1024;
    int n_threads = 1;
    int n_predict = 32;
    uint64_t max_rss_mb = 0;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--serve") mode = "serve";
        else if (a == "--bench") mode = "bench";
        else if (a == "--verify-grammar-batch" && i + 1 < argc) { mode = "grammar-batch"; batch_file = argv[++i]; }
        else if ((a == "--model" || a == "-m") && i + 1 < argc) model_path = argv[++i];
        else if (a == "--ctx" && i + 1 < argc) n_ctx = std::atoi(argv[++i]);
        else if ((a == "--threads" || a == "-t") && i + 1 < argc) n_threads = std::atoi(argv[++i]);
        else if ((a == "--n-predict" || a == "-n") && i + 1 < argc) n_predict = std::atoi(argv[++i]);
        else if (a == "--max-rss-mb" && i + 1 < argc) max_rss_mb = std::strtoull(argv[++i], nullptr, 10);
    }

    if (model_path.empty()) {
        std::cerr << "Usage: llama-myos [--serve|--bench|--verify-grammar-batch FILE] --model PATH [--ctx N] [--threads N] [--max-rss-mb N]\n";
        llama_backend_free();
        return 1;
    }

    LlamaEngine eng;
    std::string err_code, err_msg;
    if (!eng.load(model_path, n_ctx, n_threads, max_rss_mb, err_code, err_msg)) {
        json ev = {{"type", "error"}, {"error", err_code}, {"message", err_msg}, {"variant", LLAMA_VARIANT_NAME}};
        std::cout << ev.dump() << "\n" << std::flush;
        llama_backend_free();
        return (err_code == "oom") ? 2 : 1;
    }

    if (mode == "bench") {
        const std::string prompt = "Explain in two sentences why operating system kernels isolate processes:";
        auto r = eng.generate(prompt, n_predict, 0.0f, 42, "", false);
        if (!r.ok) {
            std::cerr << "LLAMA_BENCH_FAIL error=" << r.error << "\n";
            llama_backend_free();
            return 1;
        }
        double p_tps = (r.prompt_ms > 0.0) ? ((double)r.in_tokens * 1000.0 / r.prompt_ms) : 0.0;
        std::printf("LLAMA_BENCH_OK variant=%s in_tokens=%d out_tokens=%d prompt_ms=%.1f prompt_tok_s=%.2f gen_ms=%.1f gen_tok_s=%.2f rss_mb=%llu\n",
                    LLAMA_VARIANT_NAME, r.in_tokens, r.out_tokens, r.prompt_ms, p_tps, r.gen_ms, r.tok_per_sec,
                    (unsigned long long)r.rss_mb);
        llama_backend_free();
        return 0;
    }

    if (mode == "grammar-batch") {
        std::ifstream bf(batch_file);
        if (!bf) {
            std::cerr << "FAIL: cannot open batch file " << batch_file << "\n";
            llama_backend_free();
            return 1;
        }
        int total = 0, valid_json = 0;
        std::string line;
        while (std::getline(bf, line)) {
            if (line.empty()) continue;
            total++;
            try {
                ordered_json req = ordered_json::parse(line);
                std::string prompt = req.value("prompt", "Generate JSON:");
                int max_tok = req.value("max_tokens", 96);
                std::string gbnf;
                if (req.contains("json_schema")) {
                    gbnf = json_schema_to_grammar(req["json_schema"]);
                } else if (req.contains("grammar")) {
                    gbnf = req["grammar"].get<std::string>();
                }
                auto r = eng.generate(prompt, max_tok, 0.0f, 42, gbnf, false);
                bool parsed = false;
                if (r.ok && !r.text.empty()) {
                    try {
                        auto out_j = json::parse(r.text);
                        (void)out_j;
                        parsed = true;
                        valid_json++;
                    } catch (...) {
                        parsed = false;
                    }
                }
                json ev = {
                    {"case", total}, {"ok", parsed}, {"prompt", prompt}, {"text", r.text},
                    {"generation_ok", r.ok}, {"generation_error", r.error},
                    {"grammar_applied", r.grammar_applied}, {"out_tokens", r.out_tokens},
                    {"gen_ms", r.gen_ms}, {"tok_per_sec", r.tok_per_sec},
                    {"estimated_rss_mb", r.rss_mb}, {"variant", LLAMA_VARIANT_NAME}
                };
                std::cout << ev.dump() << "\n" << std::flush;
            } catch (const std::exception& e) {
                json ev = {{"case", total}, {"ok", false}, {"error", e.what()}};
                std::cout << ev.dump() << "\n" << std::flush;
            }
        }
        std::printf("GRAMMAR_BATCH_DONE valid=%d total=%d variant=%s\n", valid_json, total, LLAMA_VARIANT_NAME);
        llama_backend_free();
        return (valid_json == total && total > 0) ? 0 : 1;
    }

    /* Persistent serve mode */
    {
        json ready = {{"type", "ready"}, {"variant", LLAMA_VARIANT_NAME}, {"rss_mb", estimate_rss_mb(eng.mem_free_before_kb)}};
        std::cout << ready.dump() << "\n" << std::flush;
    }

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        try {
            ordered_json req = ordered_json::parse(line);
            if (req.value("cmd", "") == "quit") break;

            std::string prompt = req.value("prompt", "");
            int max_tokens = req.value("max_tokens", 64);
            float temp = req.value("temp", 0.2f);
            uint32_t seed = req.value("seed", 42U);
            bool stream = req.value("stream", false);

            std::string gbnf;
            if (req.contains("grammar") && req["grammar"].is_string()) {
                gbnf = req["grammar"].get<std::string>();
            } else if (req.contains("json_schema") && req["json_schema"].is_object()) {
                gbnf = json_schema_to_grammar(req["json_schema"]);
            }

            auto r = eng.generate(prompt, max_tokens, temp, seed, gbnf, stream);
            if (!r.ok) {
                json ev = {{"type", "error"}, {"error", r.error}, {"variant", LLAMA_VARIANT_NAME}};
                std::cout << ev.dump() << "\n" << std::flush;
            } else {
                json ev = {
                    {"type", "done"},
                    {"text", r.text},
                    {"usage", {{"in", r.in_tokens}, {"out", r.out_tokens}, {"total", r.in_tokens + r.out_tokens}}},
                    {"kv_reused", r.kv_reused},
                    {"prompt_ms", r.prompt_ms},
                    {"gen_ms", r.gen_ms},
                    {"tok_per_sec", r.tok_per_sec},
                    {"rss_mb", r.rss_mb},
                    {"variant", LLAMA_VARIANT_NAME}
                };
                std::cout << ev.dump() << "\n" << std::flush;
            }
        } catch (const std::exception& e) {
            json ev = {{"type", "error"}, {"error", "bad_request"}, {"message", e.what()}};
            std::cout << ev.dump() << "\n" << std::flush;
        }
    }

    llama_backend_free();
    return 0;
}
