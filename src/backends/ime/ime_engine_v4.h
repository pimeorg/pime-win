/*
 * ime_engine_v4.h - Zero-dependency C11 Multi-Threaded SIMD Inference & Streaming
 * Mixed-Pinyin / Mixed-English Lattice Runtime for IME V4/V5 (.imebin v2/v3).
 *
 * Supports:
 *   - Dense V4 models & DeepSeek-style Aux-Loss-Free Sparse MoE + PQ16 Engram (`V5-Apex-MoE-50M`)
 *   - Multi-threaded AVX-512VL+VNNI / AVX2+FMA / ARM64 NEON / WASM SIMD128 Q4_G32 & W8 GEMV
 *   - V4/V5 Pure Single-Char CJK + EN-BPE Embedded Tokenizer
 *   - Embedded PYAX Pinyin table + Prefix-Tree KV-Cache Streaming Mixed-Pinyin & English Beam
 *   - Unbounded Dynamic Heap Rolling Window + Stride Checkpoints + Chunked Block KV Eviction
 *   - Exact Chain-Rule (lp=0.0) Candidate Rescoring, 3-Head MTP & Bidirectional FIM Closure
 */

#ifndef IME_ENGINE_V4_H
#define IME_ENGINE_V4_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(IME_V4_BUILD_DLL)
#define IME_V4_API __declspec(dllexport)
#elif defined(_WIN32) && defined(IME_V4_USE_DLL)
#define IME_V4_API __declspec(dllimport)
#else
#define IME_V4_API
#endif

/* V4/V5 Reserved Special Token IDs (identical to ime/config_v4.py) */
#define IME_V4_TOK_PAD        0
#define IME_V4_TOK_BOS        1
#define IME_V4_TOK_EOS        2
#define IME_V4_TOK_PRE        3
#define IME_V4_TOK_SUF        4
#define IME_V4_TOK_MID        5
#define IME_V4_TOK_APP_IM     6
#define IME_V4_TOK_APP_DOC    7
#define IME_V4_TOK_APP_CODE   8
#define IME_V4_TOK_APP_SEARCH 9
#define IME_V4_TOK_PY         10
#define IME_V4_TOK_OUT        11
#define IME_V4_TOK_APP_MAIL   10
#define IME_V4_TOK_APP_TERM   11

/* Typo correction & fuzzy pinyin option bitmask */
#define IME_V4_OPT_TYPO_CORRECTION  (1u << 0)  /* QWERTY neighbor, transposition, omission, double-tap, cross-syllable swap */
#define IME_V4_OPT_FUZZY_ZH_Z       (1u << 1)  /* zh<->z, ch<->c, sh<->s */
#define IME_V4_OPT_FUZZY_N_L        (1u << 2)  /* n<->l */
#define IME_V4_OPT_FUZZY_F_H        (1u << 3)  /* f<->h */
#define IME_V4_OPT_FUZZY_NG_N       (1u << 4)  /* an<->ang, en<->eng, in<->ing, ian<->iang, uan<->uang */
#define IME_V4_OPT_EN_TYPO          (1u << 5)  /* English 1-edit typo (pyhton->Python, deubg->debug, reveiw->review) */
#define IME_V4_OPT_FUZZY_ALL        (IME_V4_OPT_FUZZY_ZH_Z | IME_V4_OPT_FUZZY_N_L | IME_V4_OPT_FUZZY_F_H | IME_V4_OPT_FUZZY_NG_N)
#define IME_V4_OPT_DEFAULT          (IME_V4_OPT_TYPO_CORRECTION | IME_V4_OPT_EN_TYPO)

typedef struct ime_v4_model ime_v4_model_t;
typedef struct ime_v4_ctx ime_v4_ctx_t;
typedef struct ime_v4_user_dict ime_v4_user_dict_t;

typedef struct {
    uint32_t version;
    uint32_t quant_mode;     /* 1=W8, 2=Q4_G32 */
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
    uint32_t n_experts;      /* 0 = Dense, >0 = DeepSeek-style Sparse MoE */
    uint32_t top_k;
    uint32_t ffn_shared;
    uint32_t ffn_expert;
    uint32_t pyax_entries;   /* Number of CJK chars indexed in PYAX */
} ime_v4_model_info_t;

typedef struct {
    char text[768];          /* Fast inline buffer for <768B; prefix preview when dyn_text != NULL */
    float logp;
    float prob;              /* Calibrated softmax probability over Top-K */
    int is_english;
    int n_tokens;
    int is_typo;             /* 1 if typo-correction arc was used on this path */
    int consumed_bytes;      /* Byte offset in raw_keys consumed (< strlen(raw_keys) for prefix partial selection) */
    int is_lexicon;          /* 1 if backed by PDI1 / user lexicon phrase */
    char *dyn_text;          /* Dynamically allocated full text when >=768B (free via ime_v4_cands_free) */
} ime_v4_cand_t;

typedef struct {
    uint16_t token_id;
    float prob;
    float logit;
    char text[64];
} ime_v4_pred_t;

/* Access full untruncated candidate UTF-8 text and release any dynamic overflow allocations */
IME_V4_API const char *ime_v4_cand_get_text(const ime_v4_cand_t *cand);
IME_V4_API void ime_v4_cands_free(ime_v4_cand_t *cands, int n_cands);

/* Model lifecycle (thread-safe read-only mmap model) */
IME_V4_API ime_v4_model_t *ime_v4_model_load_file(const char *path);
IME_V4_API ime_v4_model_t *ime_v4_model_load_memory(const uint8_t *data, size_t size);
IME_V4_API void ime_v4_model_free(ime_v4_model_t *model);
IME_V4_API void ime_v4_model_get_info(const ime_v4_model_t *model, ime_v4_model_info_t *out_info);

/* Optional external English frequency lexicon (TSV or 1-word-per-line) for mixed CN-EN prefix completion */
IME_V4_API int ime_v4_model_load_en_dict(ime_v4_model_t *model, const char *dict_path, int max_words);

/* Optional pure-neural-scored Jianpin phrase proposal table (<initials>\t<utf8_word>, ZERO static score bias) */
IME_V4_API int ime_v4_model_load_jp_phrases(ime_v4_model_t *model, const char *tsv_path, int max_entries);

/* Zero-copy mmap PDI1 (.pdict) lexicon expansion (base 1.6M-entry dictionary + hot-reloaded user external .pdict dir) */
IME_V4_API int ime_v4_model_load_pdict(ime_v4_model_t *model, const char *pdict_path, int is_external);
IME_V4_API void ime_v4_model_clear_external_pdicts(ime_v4_model_t *model);
IME_V4_API int ime_v4_model_sync_pdict_dir(ime_v4_model_t *model, const char *dir_utf8);
IME_V4_API int ime_v4_model_pdict_count(const ime_v4_model_t *model);

/* V4 Embedded Pure Single-Char CJK + EN-BPE Tokenizer */
IME_V4_API int ime_v4_tokenize(const ime_v4_model_t *model, const char *utf8_text, uint16_t *out_ids, int max_ids);
IME_V4_API int ime_v4_detokenize(const ime_v4_model_t *model, const uint16_t *ids, int n_ids, char *out_utf8, int out_cap);

/* Context lifecycle (`n_threads <= 0` defaults to 3 on 6-8T desktop, 4 on 12T+, 1 on WASM) */
IME_V4_API ime_v4_ctx_t *ime_v4_ctx_create(const ime_v4_model_t *model, int n_threads);
IME_V4_API void ime_v4_ctx_free(ime_v4_ctx_t *ctx);
IME_V4_API void ime_v4_ctx_reset(ime_v4_ctx_t *ctx);
IME_V4_API int ime_v4_ctx_len(const ime_v4_ctx_t *ctx);
IME_V4_API void ime_v4_ctx_set_options(ime_v4_ctx_t *ctx, uint32_t opt_flags);
IME_V4_API uint32_t ime_v4_ctx_get_options(const ime_v4_ctx_t *ctx);

/* Incremental prefix & Cursor FIM sync with exact LCP KV-cache reuse + 0ms Backspace rollback */
IME_V4_API int ime_v4_ctx_feed_tokens(ime_v4_ctx_t *ctx, const uint16_t *ids, int n_ids);
IME_V4_API int ime_v4_ctx_sync_prefix(ime_v4_ctx_t *ctx, const char *utf8_text, int domain_tok_id);
IME_V4_API int ime_v4_ctx_set_fim(ime_v4_ctx_t *ctx, const char *left_utf8, const char *right_utf8, int domain_tok_id);
IME_V4_API int ime_v4_ctx_rollback(ime_v4_ctx_t *ctx, int n_tokens);
IME_V4_API const float *ime_v4_ctx_last_logits(const ime_v4_ctx_t *ctx);
IME_V4_API const char *ime_v4_ctx_last_preedit(const ime_v4_ctx_t *ctx);

/* Arbitrary-position Cursor Next-Token Association (end-of-sentence OR mid-sentence FIM) */
IME_V4_API int ime_v4_predict_next(ime_v4_ctx_t *ctx, int top_k, float temperature, ime_v4_pred_t *out_preds);

/* Prefix-Tree Exact Chain-Rule (lp = 0.0) Candidate Rescoring (does NOT mutate base KV-cache!) */
IME_V4_API int ime_v4_score_candidates(
    ime_v4_ctx_t *ctx,
    const char **cand_utf8s,
    int n_cands,
    float temperature,
    float *out_logps,
    float *out_probs /* optional, may be NULL */
);

/*
 * Per-User Dynamic Dictionary & Real-Time Habit Learning (Multi-User Isolated, Dynamic Allocation!):
 */
IME_V4_API ime_v4_user_dict_t *ime_v4_user_dict_create(void);
IME_V4_API void ime_v4_user_dict_free(ime_v4_user_dict_t *ud);
IME_V4_API void ime_v4_user_dict_clear(ime_v4_user_dict_t *ud);
IME_V4_API int ime_v4_user_dict_size(const ime_v4_user_dict_t *ud);
IME_V4_API void ime_v4_user_dict_set_params(
    ime_v4_user_dict_t *ud,
    float max_boost,   /* default 5.6f */
    float freq_scale,  /* default 1.15f */
    float ctx_boost    /* default 1.80f */
);
IME_V4_API int ime_v4_user_dict_upsert(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *text_utf8,
    float base_boost,
    uint32_t freq
);
IME_V4_API int ime_v4_user_dict_remove(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *text_utf8 /* NULL/empty removes all entries under `keys` */
);
IME_V4_API int ime_v4_user_dict_record_commit(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *text_utf8,
    const char *prev_context_utf8 /* optional trailing context before cursor, may be NULL */
);
IME_V4_API int ime_v4_user_dict_apply_skip_decay(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *skipped_text_utf8
);
IME_V4_API int ime_v4_user_dict_record_action(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *text_utf8,
    const char *action /* "pin", "demote", "delete" */
);
IME_V4_API int ime_v4_user_dict_undo_last(ime_v4_user_dict_t *ud);
IME_V4_API void ime_v4_user_dict_decay(ime_v4_user_dict_t *ud, float factor);
IME_V4_API int ime_v4_user_dict_save(const ime_v4_user_dict_t *ud, const char *path);
IME_V4_API int ime_v4_user_dict_load(ime_v4_user_dict_t *ud, const char *path);
IME_V4_API size_t ime_v4_user_dict_export_mem(const ime_v4_user_dict_t *ud, uint8_t *out_buf, size_t out_cap);
IME_V4_API int ime_v4_user_dict_import_mem(ime_v4_user_dict_t *ud, const uint8_t *buf, size_t len);

/* Attach/detach a user dictionary to a decoding context (NULL detaches; O(1) user switch) */
IME_V4_API void ime_v4_ctx_set_user_dict(ime_v4_ctx_t *ctx, ime_v4_user_dict_t *ud);
IME_V4_API ime_v4_user_dict_t *ime_v4_ctx_get_user_dict(const ime_v4_ctx_t *ctx);

/*
 * Per-Keystroke Streaming Mixed-Pinyin + Mixed-English Neural Beam Decoder:
 */
IME_V4_API int ime_v4_decode_stream(
    ime_v4_ctx_t *ctx,
    const char *raw_keys,
    int beam_width,
    int top_k,
    float temperature,
    ime_v4_cand_t *out_cands
);

/*
 * Expand a candidate's corresponding slice [start_off .. consumed_bytes) in `full_keys`
 * into canonical Quanpin (resolving polyphones via PDI1 1.61M primary lexicon + PYAX +
 * user-typed key alignment and inserting disambiguating apostrophes `'`).
 * Returns 1 if `out_raw` differs from `full_keys`, or 0 if already complete / unchanged.
 */
IME_V4_API int ime_v4_complete_cand_pinyin(
    ime_v4_ctx_t *ctx,
    const char *full_keys,
    int start_off,
    int consumed_bytes,
    const char *cand_utf8,
    char *out_raw,
    int out_cap,
    int *out_cursor
);
#ifdef __cplusplus
}
#endif

#endif /* IME_ENGINE_V4_H */
