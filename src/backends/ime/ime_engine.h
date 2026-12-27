/*
 * ime_engine.h - Zero-dependency cross-platform C11 inference & dynamic per-user personalization
 * runtime for IME-5.5M-Nano / IME-32.5M-Pro (.imebin v1).
 *
 * Targets: Windows (AVX2/FMA), Linux, macOS/iOS (ARM64 NEON + mmap), Android NDK, WebAssembly (SIMD128)
 *
 * Capabilities:
 *   1. Single-file mmap zero-copy loading (or memory buffer for WASM)
 *   2. Embedded 12,288-vocab CN-EN Byte-Fallback Unicode BPE tokenizer
 *   3. Incremental KV-Cache with 0ms Backspace rollback & sliding-window compaction
 *   4. Cursor Fill-in-the-Middle (FIM): <BOS> [<APP>] <PRE> left <SUF> right <MID>
 *   5. Prefix-Tree Batch Candidate Rescoring + Smart Bilingual Spaced/Unspaced English Scoring
 *   6. 3-Layer Dynamic Per-User Personalization (100% on-device, isolated per user, <256 KB):
 *        - L1A: Dynamic User Lexicon (word -> weight, domain_mask; PIME user_dict / TSV import)
 *        - L1B: Dynamic User Word-Level Bigrams + Token Cache + Auto-Learned CN-EN Spacing Habit
 *        - L2 : 64-dim INT8 Episodic kNN-LM Semantic Memory (2048 slots, <0.08ms AVX2/NEON)
 *        - Instant Backspace Undo + Per-User Binary Profile Persistence (file or memory buffer)
 */

#ifndef IME_ENGINE_H
#define IME_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(IME_BUILD_DLL)
#define IME_API __declspec(dllexport)
#elif defined(_WIN32) && defined(IME_USE_DLL)
#define IME_API __declspec(dllimport)
#else
#define IME_API
#endif

/* Reserved special token IDs (identical to ime/config.py) */
#define IME_TOK_PAD        0
#define IME_TOK_BOS        1
#define IME_TOK_EOS        2
#define IME_TOK_PRE        3
#define IME_TOK_SUF        4
#define IME_TOK_MID        5
#define IME_TOK_APP_IM     6
#define IME_TOK_APP_DOC    7
#define IME_TOK_APP_CODE   8
#define IME_TOK_APP_SEARCH 9

/* Domain bitmasks for user lexicon entries */
#define IME_DOM_ALL    0xFFFFu
#define IME_DOM_IM     (1u << 0)
#define IME_DOM_DOC    (1u << 1)
#define IME_DOM_CODE   (1u << 2)
#define IME_DOM_SEARCH (1u << 3)

typedef struct ime_model ime_model_t;
typedef struct ime_ctx ime_ctx_t;

typedef struct {
    uint32_t vocab_size;
    uint32_t emb_dim;
    uint32_t hidden_dim;
    uint32_t n_layers;
    uint32_t n_heads;
    uint32_t n_kv_heads;
    uint32_t head_dim;
    uint32_t ffn_dim;
    uint32_t max_seq_len;
    uint32_t mtp_heads;
    uint32_t quant_mode; /* 1=W8, 2=Q4_G32 */
} ime_model_info_t;

typedef struct {
    uint16_t token_id;
    float prob;
    float logit;
    char text[64];
    char source[16]; /* "neural" | "user_knn" | "user_bigram" | "user_lexicon" */
} ime_pred_t;

typedef struct {
    uint32_t lexicon_count;
    uint32_t word_bigram_count;
    uint32_t knn_count;
    float cn_en_space_pref; /* 0.0 = unspaced ("用Python"), 1.0 = spaced ("用 Python") */
} ime_user_stats_t;

/* Model lifecycle (thread-safe read-only model, shareable across multiple user contexts) */
IME_API ime_model_t *ime_model_load_file(const char *path);
IME_API ime_model_t *ime_model_load_memory(const uint8_t *data, size_t size);
IME_API void ime_model_free(ime_model_t *model);
IME_API void ime_model_get_info(const ime_model_t *model, ime_model_info_t *out_info);

/* Embedded CN-EN BPE Tokenizer */
IME_API int ime_tokenize(const ime_model_t *model, const char *utf8_text, uint16_t *out_ids, int max_ids);
IME_API int ime_detokenize(const ime_model_t *model, const uint16_t *ids, int n_ids, char *out_utf8, int out_cap);

/* Stateful Per-User IME Context (KV-Cache + isolated 3-layer dynamic user profile) */
IME_API ime_ctx_t *ime_ctx_create(const ime_model_t *model);
IME_API void ime_ctx_free(ime_ctx_t *ctx);
IME_API void ime_ctx_reset(ime_ctx_t *ctx);
IME_API int ime_ctx_len(const ime_ctx_t *ctx);

/* Incremental context ingestion & 0ms Backspace rollback */
IME_API int ime_ctx_feed_tokens(ime_ctx_t *ctx, const uint16_t *ids, int n_ids);
IME_API int ime_ctx_feed_text(ime_ctx_t *ctx, const char *utf8_text, int domain_tok_id);
IME_API int ime_ctx_rollback(ime_ctx_t *ctx, int n_tokens);

/* Cursor Fill-in-the-Middle (FIM): resets context to <BOS> [<APP>] <PRE> left <SUF> right <MID> */
IME_API int ime_ctx_set_fim(ime_ctx_t *ctx, const char *left_utf8, const char *right_utf8, int domain_tok_id);

/* Next-token prediction & personalized fusion (Neural + User Bigram + Episodic kNN-LM + Lexicon) */
IME_API int ime_predict_next(ime_ctx_t *ctx, int top_k, ime_pred_t *out_preds, int use_user_cache);
IME_API int ime_predict_personalized(
    ime_ctx_t *ctx,
    const char *prev_word_utf8, /* optional last committed word for exact word-bigram lookup (may be NULL) */
    int top_k,
    ime_pred_t *out_preds
);

/* Raw last-step logits pointer (length = vocab_size) for parity checks / custom decoding */
IME_API const float *ime_ctx_last_logits(const ime_ctx_t *ctx);

/* Fast Ghost-Text multi-token completion (stops cleanly at <EOS>; does not mutate KV-Cache) */
IME_API int ime_predict_ghost(ime_ctx_t *ctx, int max_tokens, char *out_utf8, int out_cap);

/*
 * Prefix-Tree Batch Candidate Rescoring (does not mutate context KV-Cache):
 *   - Automatically fuses Neural LM + L1 User Lexicon + Word Bigram + L2 Episodic kNN-LM
 *   - Smart Bilingual English Scoring: evaluates spaced & unspaced English forms weighted
 *     by this user's own CN-EN spacing preference!
 */
IME_API int ime_score_candidates(
    ime_ctx_t *ctx,
    const char **cand_utf8s,
    int n_cands,
    float length_penalty,
    int use_user_cache,
    float *out_scores
);

/* ---- 3-Layer Dynamic Per-User Personalization API (Isolated Per Context/User) ---- */

/* Observe a committed word/phrase at the CURRENT context state:
 * updates L1 token cache, L1A user lexicon, L1B word bigram & CN-EN space style,
 * and records a 64-dim INT8 Episodic kNN-LM memory vector for semantic 1-shot recall! */
IME_API void ime_user_observe_text(ime_ctx_t *ctx, const char *committed_utf8);
IME_API void ime_user_observe_commit(
    ime_ctx_t *ctx,
    const char *prev_word_utf8,  /* optional previous word (may be NULL) */
    const char *committed_utf8,  /* newly committed phrase */
    int domain_tok_id            /* 0 or IME_TOK_APP_* */
);

/* Instant Backspace Undo (reverts the most recent ime_user_observe_commit) */
IME_API int ime_user_undo_last_commit(ime_ctx_t *ctx);

/* Dynamic User Lexicon (integrates directly with PIME pime-user-dict / pime-learn-user-dict) */
IME_API int ime_user_lexicon_upsert(ime_ctx_t *ctx, const char *word_utf8, float weight, uint16_t domain_mask);
IME_API int ime_user_lexicon_remove(ime_ctx_t *ctx, const char *word_utf8);
IME_API int ime_user_lexicon_import_tsv(ime_ctx_t *ctx, const char *tsv_utf8, size_t tsv_len);

/* Dynamic User Word-Level Bigram (integrates directly with PIME next/<w1>\x1f<w2>) */
IME_API int ime_user_bigram_upsert(ime_ctx_t *ctx, const char *prev_word_utf8, const char *next_word_utf8, float weight);

/* Explicit CN-EN spacing preference override (-1 = auto-learn, 0.0 = unspaced, 1.0 = spaced) */
IME_API void ime_user_set_space_pref(ime_ctx_t *ctx, float pref);

/* Clear / inspect / persist per-user profile (compact <256 KB binary, ideal for PIME store.kv or file) */
IME_API void ime_user_cache_clear(ime_ctx_t *ctx);
IME_API void ime_user_get_stats(const ime_ctx_t *ctx, ime_user_stats_t *out_stats);
IME_API size_t ime_user_profile_export(const ime_ctx_t *ctx, uint8_t *out_buf, size_t out_cap);
IME_API int ime_user_profile_import(ime_ctx_t *ctx, const uint8_t *data, size_t size);
IME_API int ime_user_profile_save_file(const ime_ctx_t *ctx, const char *path);
IME_API int ime_user_profile_load_file(ime_ctx_t *ctx, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* IME_ENGINE_H */
