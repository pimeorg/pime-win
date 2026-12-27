/*
 * ime_engine.c - Zero-dependency pure C11 SIMD runtime + 3-Layer Dynamic Per-User
 * Personalization Engine for .imebin v1 (IME-5.5M-Nano / IME-32.5M-Pro).
 *
 * Compiles everywhere with standard C11 + libm:
 *   Windows MinGW / MSVC : gcc -O3 -mavx2 -mfma -std=c11 ime_engine.c ... -lm
 *   macOS / iOS / Android: clang -O3 -std=c11 ime_engine.c ... -lm (ARM64 NEON)
 *   WebAssembly          : emcc -O3 -msimd128 ime_engine.c ...
 */

#include "ime_engine.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif !defined(__wasm__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

#define IME_QUANT_W8        1
#define IME_QUANT_Q4_G32    2
#define IME_Q4_GROUP        32
#define IME_HEADER_SIZE     256
#define IME_MAX_TREE_NODES  1024

/* Per-user dynamic profile capacities (~240 KB max footprint per user) */
#define USER_UNI_CAP        4096
#define USER_BI_CAP         8192
#define USER_LEX_CAP        4096
#define USER_WBI_CAP        2048
#define USER_KNN_CAP        1024
#define USER_PHRASE_MAX     48
#define USER_PROFILE_MAGIC  "IMEP0001"

/* ---- Binary Header ---- */
typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t quant_mode;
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
    float rope_theta;
    float rms_norm_eps;
    uint32_t qk_norm;
    uint32_t use_bias;
    uint32_t tok_off;
    uint32_t tok_len;
    uint32_t w_off;
    uint32_t w_len;
} ime_header_t;

/* ---- Quantized Tensor Views (zero-copy pointers into mmap buffer) ---- */
typedef struct {
    const float *scales;
    const int8_t *q;
    uint32_t rows;
    uint32_t cols;
} w8_mat_t;

typedef struct {
    const float *scales;
    const uint8_t *packed;
    uint32_t rows;
    uint32_t cols;
} q4_mat_t;

typedef struct {
    int is_q4;
    w8_mat_t w8;
    q4_mat_t q4;
} lin_mat_t;

typedef struct {
    const float *attn_norm;
    const float *ffn_norm;
    const float *q_norm;
    const float *k_norm;
    lin_mat_t q_proj;
    lin_mat_t k_proj;
    lin_mat_t v_proj;
    lin_mat_t o_proj;
    lin_mat_t gate_proj;
    lin_mat_t up_proj;
    lin_mat_t down_proj;
} layer_view_t;

/* ---- Embedded BPE Tokenizer Hash Tables ---- */
typedef struct {
    const char *ptr;
    uint16_t len;
} tok_piece_t;

typedef struct {
    uint64_t hash;
    int32_t token_id;
} piece_ht_entry_t;

typedef struct {
    uint32_t key;
    uint16_t merged;
    uint16_t rank;
} merge_ht_entry_t;

typedef struct {
    uint32_t vocab_size;
    uint32_t num_merges;
    tok_piece_t *pieces;
    piece_ht_entry_t *piece_ht;
    uint32_t piece_ht_mask;
    merge_ht_entry_t *merge_ht;
    uint32_t merge_ht_mask;
    uint16_t byte_ids[256];
} ime_tok_t;

/* ---- Model Struct ---- */
struct ime_model {
    ime_header_t hdr;
    const uint8_t *base;
    size_t file_size;
    int owns_mmap;
#if defined(_WIN32)
    HANDLE hFile;
    HANDLE hMap;
#endif
    ime_tok_t tok;

    w8_mat_t token_emb;
    int factorized;
    w8_mat_t emb_in_proj;
    w8_mat_t emb_out_proj;
    const float *out_bias;
    layer_view_t *layers;
    const float *final_norm;
    const float **mtp_norms;
    w8_mat_t *mtp_projs;

    float *rope_cos;
    float *rope_sin;
};

/* ---- 3-Layer Dynamic Per-User Personalization State ---- */
typedef struct {
    uint16_t tok;
    float count;
} user_uni_t;

typedef struct {
    uint32_t key;
    float count;
} user_bi_t;

typedef struct {
    uint64_t hash;
    float weight;
    uint16_t domain_mask;
    uint8_t state; /* 0=empty, 1=occupied, 2=deleted */
    char word[USER_PHRASE_MAX];
} user_lex_entry_t;

typedef struct {
    uint64_t prev_hash;
    uint64_t next_hash;
    float weight;
    uint8_t state; /* 0=empty, 1=occupied, 2=deleted */
    char next_word[USER_PHRASE_MAX];
} user_wbi_entry_t;

typedef struct {
    int8_t key[64]; /* L2-normalized 64-dim context embedding quantized to [-127, 127] */
    float weight;
    uint32_t seq;
    uint16_t domain_mask;
    uint8_t used;
    char phrase[USER_PHRASE_MAX];
} user_knn_entry_t;

typedef struct {
    int valid;
    char word[USER_PHRASE_MAX];
    char prev_word[USER_PHRASE_MAX];
    int knn_slot;
    int knn_was_new;
    uint16_t toks[32];
    int n_toks;
} user_undo_t;

typedef struct {
    /* L1 Token-level cache */
    user_uni_t uni[USER_UNI_CAP];
    user_bi_t bi[USER_BI_CAP];
    float total_uni;

    /* L1A Dynamic User Lexicon */
    user_lex_entry_t lex[USER_LEX_CAP];
    uint32_t lex_count;

    /* L1B Dynamic User Word-Level Bigrams */
    user_wbi_entry_t wbi[USER_WBI_CAP];
    uint32_t wbi_count;

    /* Auto-learned CN-EN spacing preference */
    float spaced_cnt;
    float unspaced_cnt;
    float space_pref_override; /* <0 means auto */

    /* L2 On-device 64-dim INT8 Episodic kNN-LM Semantic Memory */
    user_knn_entry_t knn[USER_KNN_CAP];
    uint32_t knn_count;
    uint32_t knn_seq;

    /* Last committed word & Undo record */
    char last_word[USER_PHRASE_MAX];
    user_undo_t undo;
} user_profile_t;

/* ---- Stateful Per-User Inference Context ---- */
struct ime_ctx {
    const ime_model_t *m;
    int cur_len;
    int cur_domain; /* 0 or IME_TOK_APP_* */
    uint16_t *history;
    float *k_cache;
    float *v_cache;
    float *x;
    float *xb;
    float *q;
    float *k;
    float *v;
    float *att_out;
    float *att_scores;
    float *hb1;
    float *hb2;
    float *z_emb;
    float *last_hidden;
    float *last_logits;
    int has_logits;
    char fim_suffix_head[32]; /* First bytes of FIM right context for clean ghost-overlap trimming */
    user_profile_t *user; /* Heap-allocated per-user isolated dynamic profile */
};

/* =========================================================================
 * Hashing, UTF-8 & Tokenizer Helpers
 * ========================================================================= */
static uint64_t fnv1a_bytes(const char *s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static const char *ltrim_space(const char *s, size_t *out_len) {
    while (*s == ' ') s++;
    *out_len = strlen(s);
    return s;
}

static int is_ascii_word_cand(const char *s) {
    if (!s || !s[0]) return 0;
    const char *p = s;
    if (*p == ' ') p++;
    if (!*p) return 0;
    int has_alpha = 0;
    for (; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 0x80) return 0;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) has_alpha = 1;
    }
    return has_alpha;
}

static uint16_t domain_id_to_mask(int dom_id) {
    switch (dom_id) {
        case IME_TOK_APP_IM:     return IME_DOM_IM;
        case IME_TOK_APP_DOC:    return IME_DOM_DOC;
        case IME_TOK_APP_CODE:   return IME_DOM_CODE;
        case IME_TOK_APP_SEARCH: return IME_DOM_SEARCH;
        default:                 return IME_DOM_ALL;
    }
}

static int32_t tok_find_piece(const ime_tok_t *t, const char *s, size_t len) {
    uint64_t h = fnv1a_bytes(s, len);
    uint32_t idx = (uint32_t)h & t->piece_ht_mask;
    while (t->piece_ht[idx].token_id >= 0) {
        if (t->piece_ht[idx].hash == h) {
            int32_t id = t->piece_ht[idx].token_id;
            if (t->pieces[id].len == len && memcmp(t->pieces[id].ptr, s, len) == 0) return id;
        }
        idx = (idx + 1) & t->piece_ht_mask;
    }
    return -1;
}

static int tok_find_merge(const ime_tok_t *t, uint16_t a, uint16_t b, uint16_t *out_merged, uint16_t *out_rank) {
    uint32_t key = ((uint32_t)a << 16) | b;
    uint32_t idx = (key * 2654435761U) & t->merge_ht_mask;
    while (t->merge_ht[idx].rank != 0xFFFF) {
        if (t->merge_ht[idx].key == key) {
            *out_merged = t->merge_ht[idx].merged;
            *out_rank = t->merge_ht[idx].rank;
            return 1;
        }
        idx = (idx + 1) & t->merge_ht_mask;
    }
    return 0;
}

static int parse_tokenizer(const uint8_t *blob, size_t blob_len, ime_tok_t *tok) {
    if (blob_len < 8) return -1;
    const uint8_t *p = blob;
    const uint8_t *end = blob + blob_len;
    memcpy(&tok->vocab_size, p, 4); p += 4;
    memcpy(&tok->num_merges, p, 4); p += 4;

    tok->pieces = (tok_piece_t *)calloc(tok->vocab_size, sizeof(tok_piece_t));
    uint32_t pht_size = 1;
    while (pht_size < tok->vocab_size * 2) pht_size <<= 1;
    tok->piece_ht_mask = pht_size - 1;
    tok->piece_ht = (piece_ht_entry_t *)malloc(pht_size * sizeof(piece_ht_entry_t));
    for (uint32_t i = 0; i < pht_size; i++) tok->piece_ht[i].token_id = -1;
    for (uint32_t i = 0; i < 256; i++) tok->byte_ids[i] = 0;

    for (uint32_t id = 0; id < tok->vocab_size; id++) {
        if (p + 2 > end) return -1;
        uint16_t plen;
        memcpy(&plen, p, 2); p += 2;
        if (p + plen > end) return -1;
        tok->pieces[id].ptr = (const char *)p;
        tok->pieces[id].len = plen;

        uint64_t h = fnv1a_bytes((const char *)p, plen);
        uint32_t slot = (uint32_t)h & tok->piece_ht_mask;
        while (tok->piece_ht[slot].token_id >= 0) slot = (slot + 1) & tok->piece_ht_mask;
        tok->piece_ht[slot].hash = h;
        tok->piece_ht[slot].token_id = (int32_t)id;

        if (plen == 6 && p[0] == '<' && p[1] == '0' && p[2] == 'x' && p[5] == '>') {
            char hex[3] = {(char)p[3], (char)p[4], '\0'};
            unsigned int bval = (unsigned int)strtoul(hex, NULL, 16);
            if (bval < 256) tok->byte_ids[bval] = (uint16_t)id;
        }
        p += plen;
    }

    uint32_t mht_size = 1;
    while (mht_size < (tok->num_merges + 16) * 2) mht_size <<= 1;
    tok->merge_ht_mask = mht_size - 1;
    tok->merge_ht = (merge_ht_entry_t *)malloc(mht_size * sizeof(merge_ht_entry_t));
    for (uint32_t i = 0; i < mht_size; i++) tok->merge_ht[i].rank = 0xFFFF;

    for (uint32_t r = 0; r < tok->num_merges; r++) {
        if (p + 6 > end) return -1;
        uint16_t a, b, ab;
        memcpy(&a, p, 2); p += 2;
        memcpy(&b, p, 2); p += 2;
        memcpy(&ab, p, 2); p += 2;
        uint32_t key = ((uint32_t)a << 16) | b;
        uint32_t slot = (key * 2654435761U) & tok->merge_ht_mask;
        while (tok->merge_ht[slot].rank != 0xFFFF) slot = (slot + 1) & tok->merge_ht_mask;
        tok->merge_ht[slot].key = key;
        tok->merge_ht[slot].merged = ab;
        tok->merge_ht[slot].rank = (uint16_t)r;
    }
    return 0;
}

static uint32_t utf8_decode_cp(const uint8_t *s, size_t len, size_t *out_bytes) {
    if (len == 0) { *out_bytes = 0; return 0; }
    uint8_t c0 = s[0];
    if (c0 < 0x80) { *out_bytes = 1; return c0; }
    if ((c0 & 0xE0) == 0xC0 && len >= 2) { *out_bytes = 2; return ((uint32_t)(c0 & 0x1F) << 6) | (s[1] & 0x3F); }
    if ((c0 & 0xF0) == 0xE0 && len >= 3) {
        *out_bytes = 3;
        return ((uint32_t)(c0 & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((c0 & 0xF8) == 0xF0 && len >= 4) {
        *out_bytes = 4;
        return ((uint32_t)(c0 & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
               ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *out_bytes = 1;
    return c0;
}

static inline int is_ascii_alpha(uint32_t cp) { return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z'); }
static inline int is_ascii_digit(uint32_t cp) { return cp >= '0' && cp <= '9'; }
static inline int is_cjk(uint32_t cp) { return cp >= 0x4E00 && cp <= 0x9FFF; }
static inline int is_meta_ws(uint32_t cp) { return cp == 0x2581 || cp == '\t' || cp == '\r' || cp == '\n'; }

static int bpe_encode_span(const ime_tok_t *t, const char *span, size_t span_len, uint16_t *out, int max_out) {
    uint16_t syms[512];
    int n = 0;
    size_t i = 0;
    while (i < span_len && n < 508) {
        size_t clen = 0;
        utf8_decode_cp((const uint8_t *)(span + i), span_len - i, &clen);
        int32_t id = tok_find_piece(t, span + i, clen);
        if (id >= 0) syms[n++] = (uint16_t)id;
        else {
            for (size_t b = 0; b < clen && n < 512; b++) syms[n++] = t->byte_ids[(uint8_t)span[i + b]];
        }
        i += clen;
    }
    while (n >= 2) {
        uint16_t best_rank = 0xFFFF, best_merged = 0;
        int best_pos = -1;
        for (int j = 0; j < n - 1; j++) {
            uint16_t merged, rank;
            if (tok_find_merge(t, syms[j], syms[j + 1], &merged, &rank) && rank < best_rank) {
                best_rank = rank; best_merged = merged; best_pos = j;
            }
        }
        if (best_pos < 0) break;
        syms[best_pos] = best_merged;
        for (int j = best_pos + 1; j < n - 1; j++) syms[j] = syms[j + 1];
        n--;
    }
    int emit = n < max_out ? n : max_out;
    for (int j = 0; j < emit; j++) out[j] = syms[j];
    return emit;
}

IME_API int ime_tokenize(const ime_model_t *m, const char *utf8_text, uint16_t *out_ids, int max_ids) {
    if (!m || !utf8_text || !out_ids || max_ids <= 0) return 0;
    size_t in_len = strlen(utf8_text);
    char *norm = (char *)malloc(in_len * 3 + 4);
    if (!norm) return 0;
    size_t nlen = 0;
    for (size_t i = 0; i < in_len; i++) {
        if (utf8_text[i] == ' ') {
            norm[nlen++] = (char)0xE2; norm[nlen++] = (char)0x96; norm[nlen++] = (char)0x81;
        } else norm[nlen++] = utf8_text[i];
    }
    norm[nlen] = '\0';

    int out_n = 0;
    size_t pos = 0;
    while (pos < nlen && out_n < max_ids) {
        if (norm[pos] == '<') {
            int matched_special = 0;
            for (int sid = 0; sid < 16; sid++) {
                uint16_t slen = m->tok.pieces[sid].len;
                if (slen > 0 && pos + slen <= nlen && memcmp(norm + pos, m->tok.pieces[sid].ptr, slen) == 0) {
                    out_ids[out_n++] = (uint16_t)sid;
                    pos += slen;
                    matched_special = 1;
                    break;
                }
            }
            if (matched_special) continue;
        }
        size_t clen = 0;
        uint32_t cp = utf8_decode_cp((const uint8_t *)(norm + pos), nlen - pos, &clen);
        size_t start = pos;

        if (cp == 0x2581 && pos + clen < nlen) {
            size_t nclen = 0;
            uint32_t ncp = utf8_decode_cp((const uint8_t *)(norm + pos + clen), nlen - (pos + clen), &nclen);
            if (is_ascii_alpha(ncp)) {
                pos += clen;
                while (pos < nlen) {
                    size_t l2 = 0;
                    uint32_t c2 = utf8_decode_cp((const uint8_t *)(norm + pos), nlen - pos, &l2);
                    if (!is_ascii_alpha(c2)) break;
                    pos += l2;
                }
                out_n += bpe_encode_span(&m->tok, norm + start, pos - start, out_ids + out_n, max_ids - out_n);
                continue;
            }
        }
        if (is_ascii_alpha(cp)) {
            while (pos < nlen) {
                size_t l2 = 0;
                uint32_t c2 = utf8_decode_cp((const uint8_t *)(norm + pos), nlen - pos, &l2);
                if (!is_ascii_alpha(c2)) break;
                pos += l2;
            }
        } else if (is_ascii_digit(cp)) {
            pos += clen;
        } else if (is_cjk(cp)) {
            while (pos < nlen) {
                size_t l2 = 0;
                uint32_t c2 = utf8_decode_cp((const uint8_t *)(norm + pos), nlen - pos, &l2);
                if (!is_cjk(c2)) break;
                pos += l2;
            }
        } else if (is_meta_ws(cp)) {
            while (pos < nlen) {
                size_t l2 = 0;
                uint32_t c2 = utf8_decode_cp((const uint8_t *)(norm + pos), nlen - pos, &l2);
                if (!is_meta_ws(c2)) break;
                if (pos > start && c2 == 0x2581 && pos + l2 < nlen) {
                    size_t l3 = 0;
                    uint32_t c3 = utf8_decode_cp((const uint8_t *)(norm + pos + l2), nlen - (pos + l2), &l3);
                    if (is_ascii_alpha(c3)) break;
                }
                pos += l2;
            }
        } else {
            pos += clen;
        }
        out_n += bpe_encode_span(&m->tok, norm + start, pos - start, out_ids + out_n, max_ids - out_n);
    }
    free(norm);
    return out_n;
}

IME_API int ime_detokenize(const ime_model_t *m, const uint16_t *ids, int n_ids, char *out_utf8, int out_cap) {
    if (!m || !out_utf8 || out_cap <= 0) return 0;
    int pos = 0;
    for (int i = 0; i < n_ids; i++) {
        uint16_t id = ids[i];
        if (id >= m->tok.vocab_size || id < 16) continue;
        const char *p = m->tok.pieces[id].ptr;
        uint16_t plen = m->tok.pieces[id].len;
        if (plen == 6 && p[0] == '<' && p[1] == '0' && p[2] == 'x' && p[5] == '>') {
            char hex[3] = {p[3], p[4], '\0'};
            if (pos + 1 < out_cap) out_utf8[pos++] = (char)strtoul(hex, NULL, 16);
            continue;
        }
        for (uint16_t j = 0; j < plen;) {
            if (j + 2 < plen && (uint8_t)p[j] == 0xE2 && (uint8_t)p[j + 1] == 0x96 && (uint8_t)p[j + 2] == 0x81) {
                if (pos + 1 < out_cap) out_utf8[pos++] = ' ';
                j += 3;
            } else {
                if (pos + 1 < out_cap) out_utf8[pos++] = p[j];
                j++;
            }
        }
    }
    out_utf8[pos] = '\0';
    return pos;
}

/* =========================================================================
 * SIMD Math Kernels (AVX2+FMA / ARM NEON / WASM SIMD128 / Scalar)
 * ========================================================================= */
static void rms_norm(float *out, const float *x, const float *w, uint32_t dim, float eps) {
    float ss = 0.0f;
    for (uint32_t i = 0; i < dim; i++) ss += x[i] * x[i];
    float inv = 1.0f / sqrtf(ss / (float)dim + eps);
    for (uint32_t i = 0; i < dim; i++) out[i] = x[i] * inv * w[i];
}

static void matvec_w8(float *y, const w8_mat_t *M, const float *x) {
    uint32_t rows = M->rows, cols = M->cols;
    for (uint32_t r = 0; r < rows; r++) {
        const int8_t *row = M->q + (size_t)r * cols;
        float acc = 0.0f;
        uint32_t c = 0;
#if defined(__AVX2__)
        __m256 vacc = _mm256_setzero_ps();
        for (; c + 8 <= cols; c += 8) {
            __m128i v8 = _mm_loadl_epi64((const __m128i *)(row + c));
            __m256 vf = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(v8));
            vacc = _mm256_fmadd_ps(vf, _mm256_loadu_ps(x + c), vacc);
        }
        __m128 sum4 = _mm_add_ps(_mm256_castps256_ps128(vacc), _mm256_extractf128_ps(vacc, 1));
        sum4 = _mm_hadd_ps(sum4, sum4);
        sum4 = _mm_hadd_ps(sum4, sum4);
        acc = _mm_cvtss_f32(sum4);
#elif defined(__ARM_NEON) || defined(__aarch64__)
        float32x4_t vacc = vdupq_n_f32(0.0f);
        for (; c + 8 <= cols; c += 8) {
            int16x8_t v16 = vmovl_s8(vld1_s8(row + c));
            vacc = vmlaq_f32(vacc, vcvtq_f32_s32(vmovl_s16(vget_low_s16(v16))), vld1q_f32(x + c));
            vacc = vmlaq_f32(vacc, vcvtq_f32_s32(vmovl_s16(vget_high_s16(v16))), vld1q_f32(x + c + 4));
        }
        acc = vaddvq_f32(vacc);
#elif defined(__wasm_simd128__)
        v128_t vacc = wasm_f32x4_splat(0.0f);
        for (; c + 4 <= cols; c += 4) {
            v128_t vf = wasm_f32x4_make((float)row[c], (float)row[c+1], (float)row[c+2], (float)row[c+3]);
            vacc = wasm_f32x4_add(vacc, wasm_f32x4_mul(vf, wasm_v128_load(x + c)));
        }
        acc = wasm_f32x4_extract_lane(vacc, 0) + wasm_f32x4_extract_lane(vacc, 1) +
              wasm_f32x4_extract_lane(vacc, 2) + wasm_f32x4_extract_lane(vacc, 3);
#endif
        for (; c < cols; c++) acc += (float)row[c] * x[c];
        y[r] = acc * M->scales[r];
    }
}

static void matvec_q4(float *y, const q4_mat_t *M, const float *x) {
    uint32_t rows = M->rows, cols = M->cols;
    uint32_t ng = cols / IME_Q4_GROUP;
    uint32_t half_cols = cols / 2;
#if defined(__AVX2__)
    const __m128i mask_lo = _mm_set1_epi8(0x0F);
    const __m256i bias8 = _mm256_set1_epi32(8);
#endif
    for (uint32_t r = 0; r < rows; r++) {
        const uint8_t *prow = M->packed + (size_t)r * half_cols;
        const float *srow = M->scales + (size_t)r * ng;
        float total = 0.0f;
        for (uint32_t g = 0; g < ng; g++) {
            const uint8_t *pg = prow + g * 16;
            const float *xg = x + g * 32;
            float gsum = 0.0f;
#if defined(__AVX2__)
            __m128i b16 = _mm_loadu_si128((const __m128i *)pg);
            __m128i lo = _mm_and_si128(b16, mask_lo);
            __m128i hi = _mm_and_si128(_mm_srli_epi16(b16, 4), mask_lo);
            __m128i q0_15 = _mm_unpacklo_epi8(lo, hi);
            __m128i q16_31 = _mm_unpackhi_epi8(lo, hi);
            __m256 vacc = _mm256_setzero_ps();
            vacc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(q0_15), bias8)), _mm256_loadu_ps(xg), vacc);
            vacc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(q0_15, 8)), bias8)), _mm256_loadu_ps(xg + 8), vacc);
            vacc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(q16_31), bias8)), _mm256_loadu_ps(xg + 16), vacc);
            vacc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(q16_31, 8)), bias8)), _mm256_loadu_ps(xg + 24), vacc);
            __m128 s4 = _mm_add_ps(_mm256_castps256_ps128(vacc), _mm256_extractf128_ps(vacc, 1));
            s4 = _mm_hadd_ps(s4, s4);
            s4 = _mm_hadd_ps(s4, s4);
            gsum = _mm_cvtss_f32(s4);
#else
            for (int j = 0; j < 16; j++) {
                uint8_t byte = pg[j];
                gsum += (float)((int)(byte & 0x0F) - 8) * xg[2 * j] + (float)((int)(byte >> 4) - 8) * xg[2 * j + 1];
            }
#endif
            total += gsum * srow[g];
        }
        y[r] = total;
    }
}

static inline void matvec_lin(float *y, const lin_mat_t *M, const float *x) {
    if (M->is_q4) matvec_q4(y, &M->q4, x);
    else matvec_w8(y, &M->w8, x);
}

static float dot_w8_row(const w8_mat_t *M, uint32_t row_idx, const float *x) {
    uint32_t cols = M->cols;
    const int8_t *row = M->q + (size_t)row_idx * cols;
    float acc = 0.0f;
    uint32_t c = 0;
#if defined(__AVX2__)
    __m256 vacc = _mm256_setzero_ps();
    for (; c + 8 <= cols; c += 8) {
        __m256 vf = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_loadl_epi64((const __m128i *)(row + c))));
        vacc = _mm256_fmadd_ps(vf, _mm256_loadu_ps(x + c), vacc);
    }
    __m128 s4 = _mm_add_ps(_mm256_castps256_ps128(vacc), _mm256_extractf128_ps(vacc, 1));
    s4 = _mm_hadd_ps(s4, s4);
    s4 = _mm_hadd_ps(s4, s4);
    acc = _mm_cvtss_f32(s4);
#endif
    for (; c < cols; c++) acc += (float)row[c] * x[c];
    return acc * M->scales[row_idx];
}

/* Fast 64-dim INT8 dot product for L2 Episodic kNN-LM Semantic Memory (<0.05 ms for 1024 entries!) */
static inline int32_t dot_i8_64(const int8_t *a, const int8_t *b) {
    int32_t sum = 0;
#if defined(__AVX2__)
    __m256i acc = _mm256_setzero_si256();
    for (int i = 0; i < 64; i += 16) {
        __m256i va = _mm256_cvtepi8_epi16(_mm_loadu_si128((const __m128i *)(a + i)));
        __m256i vb = _mm256_cvtepi8_epi16(_mm_loadu_si128((const __m128i *)(b + i)));
        acc = _mm256_add_epi32(acc, _mm256_madd_epi16(va, vb));
    }
    int32_t tmp[8];
    _mm256_storeu_si256((__m256i *)tmp, acc);
    for (int i = 0; i < 8; i++) sum += tmp[i];
#else
    for (int i = 0; i < 64; i++) sum += (int32_t)a[i] * (int32_t)b[i];
#endif
    return sum;
}

static void apply_rope_vec(float *vec, const float *cos_row, const float *sin_row, uint32_t head_dim) {
    uint32_t d2 = head_dim / 2;
    for (uint32_t i = 0; i < d2; i++) {
        float x1 = vec[i], x2 = vec[i + d2];
        float c = cos_row[i], s = sin_row[i];
        vec[i] = x1 * c - x2 * s;
        vec[i + d2] = x1 * s + x2 * c;
    }
}

/* =========================================================================
 * Model Loading (mmap zero-copy + memory buffer)
 * ========================================================================= */
static const uint8_t *bind_f32(const uint8_t *p, uint32_t n, const float **out) { *out = (const float *)p; return p + (size_t)n * 4; }
static const uint8_t *bind_w8(const uint8_t *p, uint32_t rows, uint32_t cols, w8_mat_t *out) {
    out->rows = rows; out->cols = cols;
    out->scales = (const float *)p; p += (size_t)rows * 4;
    out->q = (const int8_t *)p; p += (size_t)rows * cols;
    return p;
}
static const uint8_t *bind_q4(const uint8_t *p, uint32_t rows, uint32_t cols, q4_mat_t *out) {
    out->rows = rows; out->cols = cols;
    uint32_t ng = cols / IME_Q4_GROUP;
    out->scales = (const float *)p; p += (size_t)rows * ng * 4;
    out->packed = p; p += (size_t)rows * (cols / 2);
    return p;
}
static const uint8_t *bind_lin(const uint8_t *p, uint32_t rows, uint32_t cols, int is_q4, lin_mat_t *out) {
    out->is_q4 = is_q4;
    return is_q4 ? bind_q4(p, rows, cols, &out->q4) : bind_w8(p, rows, cols, &out->w8);
}

static ime_model_t *init_model_from_buf(const uint8_t *data, size_t size, int owns_mmap) {
    if (!data || size < IME_HEADER_SIZE) return NULL;
    ime_header_t hdr;
    memcpy(&hdr, data, sizeof(ime_header_t));
    if (memcmp(hdr.magic, "IMEB0001", 8) != 0) return NULL;
    if ((size_t)hdr.w_off + hdr.w_len > size || (size_t)hdr.tok_off + hdr.tok_len > size) return NULL;

    ime_model_t *m = (ime_model_t *)calloc(1, sizeof(ime_model_t));
    if (!m) return NULL;
    m->hdr = hdr; m->base = data; m->file_size = size; m->owns_mmap = owns_mmap;
    if (parse_tokenizer(data + hdr.tok_off, hdr.tok_len, &m->tok) != 0) { ime_model_free(m); return NULL; }

    const uint8_t *p = data + hdr.w_off;
    int is_q4 = (hdr.quant_mode == IME_QUANT_Q4_G32);
    p = bind_w8(p, hdr.vocab_size, hdr.emb_dim, &m->token_emb);
    m->factorized = (hdr.emb_dim != hdr.hidden_dim);
    if (m->factorized) {
        p = bind_w8(p, hdr.hidden_dim, hdr.emb_dim, &m->emb_in_proj);
        p = bind_w8(p, hdr.emb_dim, hdr.hidden_dim, &m->emb_out_proj);
    }
    if (hdr.use_bias) p = bind_f32(p, hdr.vocab_size, &m->out_bias);

    m->layers = (layer_view_t *)calloc(hdr.n_layers, sizeof(layer_view_t));
    uint32_t q_dim = hdr.n_heads * hdr.head_dim;
    uint32_t kv_dim = hdr.n_kv_heads * hdr.head_dim;
    for (uint32_t l = 0; l < hdr.n_layers; l++) {
        layer_view_t *lv = &m->layers[l];
        p = bind_f32(p, hdr.hidden_dim, &lv->attn_norm);
        p = bind_f32(p, hdr.hidden_dim, &lv->ffn_norm);
        if (hdr.qk_norm) {
            p = bind_f32(p, hdr.head_dim, &lv->q_norm);
            p = bind_f32(p, hdr.head_dim, &lv->k_norm);
        }
        p = bind_lin(p, q_dim, hdr.hidden_dim, is_q4, &lv->q_proj);
        p = bind_lin(p, kv_dim, hdr.hidden_dim, is_q4, &lv->k_proj);
        p = bind_lin(p, kv_dim, hdr.hidden_dim, is_q4, &lv->v_proj);
        p = bind_lin(p, hdr.hidden_dim, q_dim, is_q4, &lv->o_proj);
        p = bind_lin(p, hdr.ffn_dim, hdr.hidden_dim, is_q4, &lv->gate_proj);
        p = bind_lin(p, hdr.ffn_dim, hdr.hidden_dim, is_q4, &lv->up_proj);
        p = bind_lin(p, hdr.hidden_dim, hdr.ffn_dim, is_q4, &lv->down_proj);
    }
    p = bind_f32(p, hdr.hidden_dim, &m->final_norm);
    if (hdr.mtp_heads > 0) {
        m->mtp_norms = (const float **)calloc(hdr.mtp_heads, sizeof(float *));
        m->mtp_projs = (w8_mat_t *)calloc(hdr.mtp_heads, sizeof(w8_mat_t));
        for (uint32_t k = 0; k < hdr.mtp_heads; k++) {
            p = bind_f32(p, hdr.hidden_dim, &m->mtp_norms[k]);
            p = bind_w8(p, hdr.emb_dim, hdr.hidden_dim, &m->mtp_projs[k]);
        }
    }

    uint32_t d2 = hdr.head_dim / 2;
    m->rope_cos = (float *)malloc((size_t)hdr.max_seq_len * d2 * sizeof(float));
    m->rope_sin = (float *)malloc((size_t)hdr.max_seq_len * d2 * sizeof(float));
    for (uint32_t pos = 0; pos < hdr.max_seq_len; pos++) {
        for (uint32_t i = 0; i < d2; i++) {
            double ang = (double)pos / pow((double)hdr.rope_theta, (double)(2 * i) / (double)hdr.head_dim);
            m->rope_cos[pos * d2 + i] = (float)cos(ang);
            m->rope_sin[pos * d2 + i] = (float)sin(ang);
        }
    }
    return m;
}

IME_API ime_model_t *ime_model_load_memory(const uint8_t *data, size_t size) { return init_model_from_buf(data, size, 0); }

IME_API ime_model_t *ime_model_load_file(const char *path) {
#if defined(_WIN32)
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER fsize;
    if (!GetFileSizeEx(hFile, &fsize) || fsize.QuadPart <= 0) { CloseHandle(hFile); return NULL; }
    HANDLE hMap = CreateFileMappingA(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hMap) { CloseHandle(hFile); return NULL; }
    const uint8_t *view = (const uint8_t *)MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (!view) { CloseHandle(hMap); CloseHandle(hFile); return NULL; }
    ime_model_t *m = init_model_from_buf(view, (size_t)fsize.QuadPart, 1);
    if (!m) { UnmapViewOfFile(view); CloseHandle(hMap); CloseHandle(hFile); return NULL; }
    m->hFile = hFile; m->hMap = hMap;
    return m;
#elif !defined(__wasm__)
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) { close(fd); return NULL; }
    const uint8_t *view = (const uint8_t *)mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (view == MAP_FAILED) return NULL;
    ime_model_t *m = init_model_from_buf(view, (size_t)st.st_size, 1);
    if (!m) { munmap((void *)view, (size_t)st.st_size); return NULL; }
    return m;
#else
    (void)path; return NULL;
#endif
}

IME_API void ime_model_free(ime_model_t *m) {
    if (!m) return;
    free(m->tok.pieces); free(m->tok.piece_ht); free(m->tok.merge_ht);
    free(m->layers); free(m->mtp_norms); free(m->mtp_projs);
    free(m->rope_cos); free(m->rope_sin);
    if (m->owns_mmap && m->base) {
#if defined(_WIN32)
        UnmapViewOfFile(m->base); CloseHandle(m->hMap); CloseHandle(m->hFile);
#elif !defined(__wasm__)
        munmap((void *)m->base, m->file_size);
#endif
    }
    free(m);
}

IME_API void ime_model_get_info(const ime_model_t *m, ime_model_info_t *out) {
    if (!m || !out) return;
    out->vocab_size = m->hdr.vocab_size; out->emb_dim = m->hdr.emb_dim; out->hidden_dim = m->hdr.hidden_dim;
    out->n_layers = m->hdr.n_layers; out->n_heads = m->hdr.n_heads; out->n_kv_heads = m->hdr.n_kv_heads;
    out->head_dim = m->hdr.head_dim; out->ffn_dim = m->hdr.ffn_dim; out->max_seq_len = m->hdr.max_seq_len;
    out->mtp_heads = m->hdr.mtp_heads; out->quant_mode = m->hdr.quant_mode;
}

/* =========================================================================
 * Context Lifecycle & Core Forward Step
 * ========================================================================= */
IME_API ime_ctx_t *ime_ctx_create(const ime_model_t *m) {
    if (!m) return NULL;
    ime_ctx_t *c = (ime_ctx_t *)calloc(1, sizeof(ime_ctx_t));
    if (!c) return NULL;
    c->m = m;
    const ime_header_t *h = &m->hdr;
    size_t kv_dim = (size_t)h->n_kv_heads * h->head_dim;
    size_t kv_tot = (size_t)h->n_layers * h->max_seq_len * kv_dim;

    c->history = (uint16_t *)calloc(h->max_seq_len, sizeof(uint16_t));
    c->k_cache = (float *)calloc(kv_tot, sizeof(float));
    c->v_cache = (float *)calloc(kv_tot, sizeof(float));
    c->x = (float *)malloc(h->hidden_dim * sizeof(float));
    c->xb = (float *)malloc(h->hidden_dim * sizeof(float));
    c->q = (float *)malloc(h->n_heads * h->head_dim * sizeof(float));
    c->k = (float *)malloc(kv_dim * sizeof(float));
    c->v = (float *)malloc(kv_dim * sizeof(float));
    c->att_out = (float *)malloc(h->n_heads * h->head_dim * sizeof(float));
    c->att_scores = (float *)malloc((h->max_seq_len + IME_MAX_TREE_NODES) * sizeof(float));
    c->hb1 = (float *)malloc(h->ffn_dim * sizeof(float));
    c->hb2 = (float *)malloc(h->ffn_dim * sizeof(float));
    c->z_emb = (float *)malloc(h->emb_dim * sizeof(float));
    c->last_hidden = (float *)malloc(h->hidden_dim * sizeof(float));
    c->last_logits = (float *)malloc(h->vocab_size * sizeof(float));
    c->user = (user_profile_t *)calloc(1, sizeof(user_profile_t));
    c->user->space_pref_override = -1.0f; /* auto-learn per user */
    return c;
}

IME_API void ime_ctx_free(ime_ctx_t *c) {
    if (!c) return;
    free(c->history); free(c->k_cache); free(c->v_cache);
    free(c->x); free(c->xb); free(c->q); free(c->k); free(c->v);
    free(c->att_out); free(c->att_scores); free(c->hb1); free(c->hb2);
    free(c->z_emb); free(c->last_hidden); free(c->last_logits);
    free(c->user);
    free(c);
}

IME_API void ime_ctx_reset(ime_ctx_t *c) {
    if (!c) return;
    c->cur_len = 0;
    c->has_logits = 0;
    c->fim_suffix_head[0] = '\0';
}

IME_API int ime_ctx_len(const ime_ctx_t *c) { return c ? c->cur_len : 0; }

static void forward_step_into_cache(ime_ctx_t *c, uint16_t tok_id, int pos, int compute_logits) {
    const ime_model_t *m = c->m;
    const ime_header_t *h = &m->hdr;
    uint32_t d = h->hidden_dim, hd = h->head_dim, d2 = hd / 2;
    uint32_t kv_dim = h->n_kv_heads * hd;
    uint32_t n_rep = h->n_heads / h->n_kv_heads;
    float inv_sqrt_hd = 1.0f / sqrtf((float)hd);

    const int8_t *erow = m->token_emb.q + (size_t)tok_id * h->emb_dim;
    float escale = m->token_emb.scales[tok_id];
    for (uint32_t i = 0; i < h->emb_dim; i++) c->z_emb[i] = (float)erow[i] * escale;
    if (m->factorized) matvec_w8(c->x, &m->emb_in_proj, c->z_emb);
    else memcpy(c->x, c->z_emb, d * sizeof(float));

    const float *cos_row = m->rope_cos + (size_t)pos * d2;
    const float *sin_row = m->rope_sin + (size_t)pos * d2;

    for (uint32_t l = 0; l < h->n_layers; l++) {
        const layer_view_t *lv = &m->layers[l];
        rms_norm(c->xb, c->x, lv->attn_norm, d, h->rms_norm_eps);
        matvec_lin(c->q, &lv->q_proj, c->xb);
        matvec_lin(c->k, &lv->k_proj, c->xb);
        matvec_lin(c->v, &lv->v_proj, c->xb);

        if (h->qk_norm) {
            for (uint32_t qh = 0; qh < h->n_heads; qh++)
                rms_norm(c->q + qh * hd, c->q + qh * hd, lv->q_norm, hd, h->rms_norm_eps);
            for (uint32_t kvh = 0; kvh < h->n_kv_heads; kvh++)
                rms_norm(c->k + kvh * hd, c->k + kvh * hd, lv->k_norm, hd, h->rms_norm_eps);
        }
        for (uint32_t qh = 0; qh < h->n_heads; qh++) apply_rope_vec(c->q + qh * hd, cos_row, sin_row, hd);
        for (uint32_t kvh = 0; kvh < h->n_kv_heads; kvh++) apply_rope_vec(c->k + kvh * hd, cos_row, sin_row, hd);

        size_t layer_base = (size_t)l * h->max_seq_len * kv_dim;
        memcpy(c->k_cache + layer_base + (size_t)pos * kv_dim, c->k, kv_dim * sizeof(float));
        memcpy(c->v_cache + layer_base + (size_t)pos * kv_dim, c->v, kv_dim * sizeof(float));

        int n_keys = pos + 1;
        for (uint32_t qh = 0; qh < h->n_heads; qh++) {
            uint32_t kvh = qh / n_rep;
            const float *q_vec = c->q + qh * hd;
            float max_sc = -1e30f;
            for (int t = 0; t < n_keys; t++) {
                const float *k_vec = c->k_cache + layer_base + (size_t)t * kv_dim + kvh * hd;
                float dot = 0.0f;
                for (uint32_t i = 0; i < hd; i++) dot += q_vec[i] * k_vec[i];
                dot *= inv_sqrt_hd;
                c->att_scores[t] = dot;
                if (dot > max_sc) max_sc = dot;
            }
            float sum_exp = 0.0f;
            for (int t = 0; t < n_keys; t++) { float e = expf(c->att_scores[t] - max_sc); c->att_scores[t] = e; sum_exp += e; }
            float inv_sum = 1.0f / sum_exp;
            float *out_h = c->att_out + qh * hd;
            memset(out_h, 0, hd * sizeof(float));
            for (int t = 0; t < n_keys; t++) {
                float w = c->att_scores[t] * inv_sum;
                const float *v_vec = c->v_cache + layer_base + (size_t)t * kv_dim + kvh * hd;
                for (uint32_t i = 0; i < hd; i++) out_h[i] += w * v_vec[i];
            }
        }
        matvec_lin(c->xb, &lv->o_proj, c->att_out);
        for (uint32_t i = 0; i < d; i++) c->x[i] += c->xb[i];

        rms_norm(c->xb, c->x, lv->ffn_norm, d, h->rms_norm_eps);
        matvec_lin(c->hb1, &lv->gate_proj, c->xb);
        matvec_lin(c->hb2, &lv->up_proj, c->xb);
        for (uint32_t i = 0; i < h->ffn_dim; i++) {
            float g = c->hb1[i];
            c->hb1[i] = (g / (1.0f + expf(-g))) * c->hb2[i];
        }
        matvec_lin(c->xb, &lv->down_proj, c->hb1);
        for (uint32_t i = 0; i < d; i++) c->x[i] += c->xb[i];
    }

    rms_norm(c->last_hidden, c->x, m->final_norm, d, h->rms_norm_eps);
    c->has_logits = 0;
    if (compute_logits) {
        if (m->factorized) matvec_w8(c->z_emb, &m->emb_out_proj, c->last_hidden);
        else memcpy(c->z_emb, c->last_hidden, d * sizeof(float));
        matvec_w8(c->last_logits, &m->token_emb, c->z_emb);
        if (m->out_bias) for (uint32_t v = 0; v < h->vocab_size; v++) c->last_logits[v] += m->out_bias[v];
        c->has_logits = 1;
    }
}

static void ensure_last_logits(ime_ctx_t *c) {
    if (c->has_logits || c->cur_len <= 0) return;
    const ime_model_t *m = c->m;
    const ime_header_t *h = &m->hdr;
    if (m->factorized) matvec_w8(c->z_emb, &m->emb_out_proj, c->last_hidden);
    else memcpy(c->z_emb, c->last_hidden, h->hidden_dim * sizeof(float));
    matvec_w8(c->last_logits, &m->token_emb, c->z_emb);
    if (m->out_bias) for (uint32_t v = 0; v < h->vocab_size; v++) c->last_logits[v] += m->out_bias[v];
    c->has_logits = 1;
}

IME_API int ime_ctx_feed_tokens(ime_ctx_t *c, const uint16_t *ids, int n_ids) {
    if (!c || !ids || n_ids <= 0) return 0;
    int keep_limit = (int)c->m->hdr.max_seq_len - 32;
    for (int i = 0; i < n_ids; i++) {
        if (c->cur_len >= keep_limit) {
            int keep = keep_limit / 2;
            if (keep > 256) keep = 256;
            uint16_t tmp[256];
            memcpy(tmp, c->history + (c->cur_len - keep), (size_t)keep * sizeof(uint16_t));
            c->cur_len = 0;
            for (int k = 0; k < keep; k++) {
                c->history[c->cur_len] = tmp[k];
                forward_step_into_cache(c, tmp[k], c->cur_len, 0);
                c->cur_len++;
            }
        }
        c->history[c->cur_len] = ids[i];
        forward_step_into_cache(c, ids[i], c->cur_len, i == n_ids - 1);
        c->cur_len++;
    }
    return c->cur_len;
}

IME_API int ime_ctx_feed_text(ime_ctx_t *c, const char *utf8_text, int domain_tok_id) {
    if (!c || !utf8_text) return 0;
    uint16_t ids[512];
    int n = 0;
    if (c->cur_len == 0) {
        c->cur_domain = domain_tok_id;
        ids[n++] = IME_TOK_BOS;
        if (domain_tok_id >= IME_TOK_APP_IM && domain_tok_id <= IME_TOK_APP_SEARCH)
            ids[n++] = (uint16_t)domain_tok_id;
    }
    n += ime_tokenize(c->m, utf8_text, ids + n, 512 - n);
    return ime_ctx_feed_tokens(c, ids, n);
}

IME_API int ime_ctx_rollback(ime_ctx_t *c, int n_tokens) {
    if (!c || n_tokens <= 0) return c ? c->cur_len : 0;
    if (n_tokens >= c->cur_len) { c->cur_len = 0; c->has_logits = 0; return 0; }
    c->cur_len -= n_tokens;
    if (c->cur_len > 0) forward_step_into_cache(c, c->history[c->cur_len - 1], c->cur_len - 1, 1);
    return c->cur_len;
}

IME_API int ime_ctx_set_fim(ime_ctx_t *c, const char *left_utf8, const char *right_utf8, int domain_tok_id) {
    if (!c) return 0;
    ime_ctx_reset(c);
    c->cur_domain = domain_tok_id;
    uint16_t ids[512];
    int n = 0;
    ids[n++] = IME_TOK_BOS;
    if (domain_tok_id >= IME_TOK_APP_IM && domain_tok_id <= IME_TOK_APP_SEARCH)
        ids[n++] = (uint16_t)domain_tok_id;
    ids[n++] = IME_TOK_PRE;
    if (left_utf8 && left_utf8[0]) n += ime_tokenize(c->m, left_utf8, ids + n, 180 - n);
    ids[n++] = IME_TOK_SUF;
    if (right_utf8 && right_utf8[0]) {
        size_t rlen = strlen(right_utf8);
        if (rlen >= sizeof(c->fim_suffix_head)) rlen = sizeof(c->fim_suffix_head) - 1;
        memcpy(c->fim_suffix_head, right_utf8, rlen);
        c->fim_suffix_head[rlen] = '\0';
        n += ime_tokenize(c->m, right_utf8, ids + n, 220 - n);
    }
    ids[n++] = IME_TOK_MID;
    return ime_ctx_feed_tokens(c, ids, n);
}

IME_API const float *ime_ctx_last_logits(const ime_ctx_t *c) {
    if (!c || c->cur_len <= 0) return NULL;
    ensure_last_logits((ime_ctx_t *)c);
    return c->last_logits;
}

/* =========================================================================
 * 3-Layer Dynamic Per-User Personalization (Isolated Per User!)
 * ========================================================================= */
static void compute_context_key_64(const ime_ctx_t *c, int8_t out_key[64]) {
    float v[64];
    uint32_t d = c->m->hdr.hidden_dim;
    if (c->m->factorized && c->m->hdr.emb_dim == 64 && c->has_logits) {
        /* Nano model: 64-dim bottleneck z_emb is already semantically compressed */
        memcpy(v, c->z_emb, 64 * sizeof(float));
    } else {
        uint32_t stride = d / 64;
        if (stride < 1) stride = 1;
        for (uint32_t i = 0; i < 64; i++) {
            float acc = 0.0f;
            for (uint32_t j = 0; j < stride && i * stride + j < d; j++)
                acc += c->last_hidden[i * stride + j];
            v[i] = acc / (float)stride;
        }
    }
    float norm2 = 1e-8f;
    for (int i = 0; i < 64; i++) norm2 += v[i] * v[i];
    float scale = 127.0f / sqrtf(norm2);
    for (int i = 0; i < 64; i++) {
        int q = (int)lrintf(v[i] * scale);
        if (q > 127) q = 127;
        if (q < -127) q = -127;
        out_key[i] = (int8_t)q;
    }
}

static float get_space_pref(const user_profile_t *u) {
    if (u->space_pref_override >= 0.0f) return u->space_pref_override;
    float tot = u->spaced_cnt + u->unspaced_cnt;
    if (tot < 1.0f) return 0.5f; /* neutral default until user types CN-EN */
    return (u->spaced_cnt + 0.5f) / (tot + 1.0f);
}

static void user_add_uni(user_profile_t *u, uint16_t tok, float delta) {
    uint32_t slot = ((uint32_t)tok * 2654435761U) & (USER_UNI_CAP - 1);
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t s = (slot + i) & (USER_UNI_CAP - 1);
        if (u->uni[s].count == 0.0f || u->uni[s].tok == tok) {
            u->uni[s].tok = tok;
            u->uni[s].count += delta;
            if (u->uni[s].count < 0.0f) u->uni[s].count = 0.0f;
            u->total_uni += delta;
            if (u->total_uni < 0.0f) u->total_uni = 0.0f;
            return;
        }
    }
}

static void user_add_bi(user_profile_t *u, uint16_t prev, uint16_t tok, float delta) {
    uint32_t key = ((uint32_t)prev << 16) | tok;
    uint32_t slot = (key * 2654435761U) & (USER_BI_CAP - 1);
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t s = (slot + i) & (USER_BI_CAP - 1);
        if (u->bi[s].count == 0.0f || u->bi[s].key == key) {
            u->bi[s].key = key;
            u->bi[s].count += delta;
            if (u->bi[s].count < 0.0f) u->bi[s].count = 0.0f;
            return;
        }
    }
}

/* L1A Dynamic User Lexicon */
static float lex_lookup(const user_profile_t *u, const char *word, uint16_t cur_dom_mask) {
    if (!u || !word || u->lex_count == 0) return 0.0f;
    size_t len = 0;
    const char *w = ltrim_space(word, &len);
    if (len == 0 || len >= USER_PHRASE_MAX) return 0.0f;
    uint64_t h = fnv1a_bytes(w, len);
    uint32_t idx = (uint32_t)h & (USER_LEX_CAP - 1);
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t s = (idx + i) & (USER_LEX_CAP - 1);
        if (u->lex[s].state == 0) return 0.0f;
        if (u->lex[s].state == 1 && u->lex[s].hash == h && strcmp(u->lex[s].word, w) == 0) {
            float dom_mult = (u->lex[s].domain_mask & cur_dom_mask) ? 1.0f : 0.6f;
            return u->lex[s].weight * dom_mult;
        }
    }
    return 0.0f;
}

IME_API int ime_user_lexicon_upsert(ime_ctx_t *c, const char *word_utf8, float weight, uint16_t domain_mask) {
    if (!c || !c->user || !word_utf8 || weight <= 0.0f) return -1;
    size_t len = 0;
    const char *w = ltrim_space(word_utf8, &len);
    if (len == 0 || len >= USER_PHRASE_MAX) return -1;
    user_profile_t *u = c->user;
    uint64_t h = fnv1a_bytes(w, len);
    uint32_t idx = (uint32_t)h & (USER_LEX_CAP - 1);
    int first_free = -1;
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t s = (idx + i) & (USER_LEX_CAP - 1);
        if (u->lex[s].state == 1 && u->lex[s].hash == h && strcmp(u->lex[s].word, w) == 0) {
            u->lex[s].weight += weight;
            u->lex[s].domain_mask |= (domain_mask ? domain_mask : IME_DOM_ALL);
            return 0;
        }
        if (u->lex[s].state != 1 && first_free < 0) first_free = (int)s;
        if (u->lex[s].state == 0) break;
    }
    if (first_free < 0) return -1;
    user_lex_entry_t *e = &u->lex[first_free];
    e->hash = h; e->weight = weight;
    e->domain_mask = domain_mask ? domain_mask : IME_DOM_ALL;
    e->state = 1;
    memcpy(e->word, w, len + 1);
    u->lex_count++;
    return 0;
}

IME_API int ime_user_lexicon_remove(ime_ctx_t *c, const char *word_utf8) {
    if (!c || !c->user || !word_utf8) return -1;
    size_t len = 0;
    const char *w = ltrim_space(word_utf8, &len);
    if (len == 0 || len >= USER_PHRASE_MAX) return -1;
    user_profile_t *u = c->user;
    uint64_t h = fnv1a_bytes(w, len);
    uint32_t idx = (uint32_t)h & (USER_LEX_CAP - 1);
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t s = (idx + i) & (USER_LEX_CAP - 1);
        if (u->lex[s].state == 0) return -1;
        if (u->lex[s].state == 1 && u->lex[s].hash == h && strcmp(u->lex[s].word, w) == 0) {
            u->lex[s].state = 2;
            u->lex[s].weight = 0.0f;
            if (u->lex_count > 0) u->lex_count--;
            return 0;
        }
    }
    return -1;
}

IME_API int ime_user_lexicon_import_tsv(ime_ctx_t *c, const char *tsv_utf8, size_t tsv_len) {
    if (!c || !tsv_utf8 || tsv_len == 0) return 0;
    int added = 0;
    size_t i = 0;
    while (i < tsv_len) {
        size_t start = i;
        while (i < tsv_len && tsv_utf8[i] != '\n' && tsv_utf8[i] != '\r') i++;
        size_t l = i - start;
        while (i < tsv_len && (tsv_utf8[i] == '\n' || tsv_utf8[i] == '\r')) i++;
        if (l == 0 || tsv_utf8[start] == '#') continue;
        /* Format: word[\tweight[\tdomain]] */
        char line[128];
        if (l >= sizeof(line)) l = sizeof(line) - 1;
        memcpy(line, tsv_utf8 + start, l);
        line[l] = '\0';
        char *tab = strchr(line, '\t');
        float weight = 5.0f;
        uint16_t dmask = IME_DOM_ALL;
        if (tab) {
            *tab = '\0';
            weight = strtof(tab + 1, NULL);
            if (weight <= 0.0f) weight = 1.0f;
            char *tab2 = strchr(tab + 1, '\t');
            if (tab2) {
                if (strstr(tab2 + 1, "code")) dmask = IME_DOM_CODE;
                else if (strstr(tab2 + 1, "im")) dmask = IME_DOM_IM;
                else if (strstr(tab2 + 1, "doc")) dmask = IME_DOM_DOC;
            }
        }
        if (ime_user_lexicon_upsert(c, line, weight, dmask) == 0) added++;
    }
    return added;
}

/* L1B Dynamic User Word-Level Bigram */
static float wbi_lookup(const user_profile_t *u, const char *prev_word, const char *next_word) {
    if (!u || !prev_word || !prev_word[0] || !next_word || u->wbi_count == 0) return 0.0f;
    size_t plen = 0, nlen = 0;
    const char *pw = ltrim_space(prev_word, &plen);
    const char *nw = ltrim_space(next_word, &nlen);
    if (plen == 0 || nlen == 0 || nlen >= USER_PHRASE_MAX) return 0.0f;
    uint64_t ph = fnv1a_bytes(pw, plen);
    uint64_t nh = fnv1a_bytes(nw, nlen);
    uint32_t idx = (uint32_t)(ph ^ (nh * 1099511628211ULL)) & (USER_WBI_CAP - 1);
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t s = (idx + i) & (USER_WBI_CAP - 1);
        if (u->wbi[s].state == 0) return 0.0f;
        if (u->wbi[s].state == 1 && u->wbi[s].prev_hash == ph && u->wbi[s].next_hash == nh)
            return u->wbi[s].weight;
    }
    return 0.0f;
}

/* Single-character Chinese grammatical particles / stopwords are far too generic
 * to act as L1B word-bigram triggers (otherwise committing "数学题的公式" would
 * record bigram ("的" -> "公式") and sabotage unrelated "物业费收支的公示"). */
static int is_generic_stopword(const char *w, size_t len) {
    if (len != 3) return 0; /* single 3-byte CJK character */
    static const char *const kStop[] = {
        "\xE7\x9A\x84", /* 的 */ "\xE5\x9C\xB0", /* 地 */ "\xE5\xBE\x97", /* 得 */
        "\xE4\xBA\x86", /* 了 */ "\xE7\x9D\x80", /* 着 */ "\xE8\xBF\x87", /* 过 */
        "\xE6\x98\xAF", /* 是 */ "\xE5\x9C\xA8", /* 在 */ "\xE6\x9C\x89", /* 有 */
        "\xE5\x92\x8C", /* 和 */ "\xE4\xB8\x8E", /* 与 */ "\xE6\x88\x96", /* 或 */
        "\xE4\xB9\x9F", /* 也 */ "\xE5\xB0\xB1", /* 就 */ "\xE9\x83\xBD", /* 都 */
        "\xE8\x80\x8C", /* 而 */ "\xE4\xBD\x86", /* 但 */ "\xE6\x8A\x8A", /* 把 */
        "\xE8\xA2\xAB", /* 被 */ "\xE7\xBB\x99", /* 给 */ "\xE5\xAF\xB9", /* 对 */
        "\xE5\x90\x91", /* 向 */ "\xE4\xBB\x8E", /* 从 */ "\xE5\x88\xB0", /* 到 */
        "\xE4\xB8\xBA", /* 为 */ "\xE4\xBB\xA5", /* 以 */ "\xE4\xB9\x8B", /* 之 */
        "\xE4\xB8\x80", /* 一 */ "\xE4\xB8\xAA", /* 个 */ "\xE8\xBF\x99", /* 这 */
        "\xE9\x82\xA3", /* 那 */ "\xE4\xB8\x8D", /* 不 */ "\xE5\xBE\x88", /* 很 */
        "\xE5\xA4\xAA", /* 太 */
    };
    for (size_t i = 0; i < sizeof(kStop) / sizeof(kStop[0]); i++) {
        if (memcmp(w, kStop[i], 3) == 0) return 1;
    }
    return 0;
}

IME_API int ime_user_bigram_upsert(ime_ctx_t *c, const char *prev_word_utf8, const char *next_word_utf8, float weight) {
    if (!c || !c->user || !prev_word_utf8 || !next_word_utf8 || weight <= 0.0f) return -1;
    size_t plen = 0, nlen = 0;
    const char *pw = ltrim_space(prev_word_utf8, &plen);
    const char *nw = ltrim_space(next_word_utf8, &nlen);
    if (plen == 0 || nlen == 0 || nlen >= USER_PHRASE_MAX) return -1;
    if (is_generic_stopword(pw, plen)) return 0;
    user_profile_t *u = c->user;
    uint64_t ph = fnv1a_bytes(pw, plen);
    uint64_t nh = fnv1a_bytes(nw, nlen);
    uint32_t idx = (uint32_t)(ph ^ (nh * 1099511628211ULL)) & (USER_WBI_CAP - 1);
    int first_free = -1;
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t s = (idx + i) & (USER_WBI_CAP - 1);
        if (u->wbi[s].state == 1 && u->wbi[s].prev_hash == ph && u->wbi[s].next_hash == nh) {
            u->wbi[s].weight += weight;
            return 0;
        }
        if (u->wbi[s].state != 1 && first_free < 0) first_free = (int)s;
        if (u->wbi[s].state == 0) break;
    }
    if (first_free < 0) return -1;
    user_wbi_entry_t *e = &u->wbi[first_free];
    e->prev_hash = ph; e->next_hash = nh; e->weight = weight; e->state = 1;
    memcpy(e->next_word, nw, nlen + 1);
    u->wbi_count++;
    return 0;
}

/* L2 64-dim INT8 Episodic kNN-LM Semantic Memory */
static int knn_record(ime_ctx_t *c, const char *phrase, uint16_t dom_mask, int *was_new) {
    user_profile_t *u = c->user;
    size_t len = 0;
    const char *w = ltrim_space(phrase, &len);
    if (len == 0 || len >= USER_PHRASE_MAX || c->cur_len <= 0) return -1;

    int8_t key[64];
    compute_context_key_64(c, key);

    /* Deduplicate if same phrase at very similar context (>0.88 cosine) */
    int empty_slot = -1;
    int oldest_slot = 0;
    uint32_t oldest_seq = 0xFFFFFFFFu;
    for (int i = 0; i < USER_KNN_CAP; i++) {
        if (u->knn[i].used) {
            if (strcmp(u->knn[i].phrase, w) == 0) {
                float sim = (float)dot_i8_64(key, u->knn[i].key) / 16129.0f;
                if (sim > 0.88f) {
                    u->knn[i].weight += 1.0f;
                    u->knn[i].seq = ++u->knn_seq;
                    u->knn[i].domain_mask |= dom_mask;
                    *was_new = 0;
                    return i;
                }
            }
            if (u->knn[i].seq < oldest_seq) { oldest_seq = u->knn[i].seq; oldest_slot = i; }
        } else if (empty_slot < 0) {
            empty_slot = i;
        }
    }
    int slot = empty_slot >= 0 ? empty_slot : oldest_slot;
    if (empty_slot >= 0) u->knn_count++;
    user_knn_entry_t *e = &u->knn[slot];
    memcpy(e->key, key, 64);
    memcpy(e->phrase, w, len + 1);
    e->weight = 1.0f;
    e->seq = ++u->knn_seq;
    e->domain_mask = dom_mask;
    e->used = 1;
    *was_new = 1;
    return slot;
}

typedef struct {
    char phrase[USER_PHRASE_MAX];
    float score;
} knn_hit_t;

static int knn_query_hits(const ime_ctx_t *c, knn_hit_t *out, int max_out) {
    const user_profile_t *u = c->user;
    if (!u || u->knn_count == 0 || c->cur_len <= 0) return 0;
    int8_t qkey[64];
    compute_context_key_64(c, qkey);
    uint16_t dmask = domain_id_to_mask(c->cur_domain);

    int n = 0;
    for (int i = 0; i < USER_KNN_CAP; i++) {
        if (!u->knn[i].used || u->knn[i].weight <= 0.0f) continue;
        float sim = (float)dot_i8_64(qkey, u->knn[i].key) / 16129.0f;
        if (sim < 0.60f) continue;
        float dom_mult = (u->knn[i].domain_mask & dmask) ? 1.0f : 0.70f;
        float sc = expf((sim - 1.0f) / 0.11f) * (1.0f + 0.50f * log1pf(u->knn[i].weight)) * dom_mult;

        int found = -1;
        for (int j = 0; j < n; j++) {
            if (strcmp(out[j].phrase, u->knn[i].phrase) == 0) { found = j; break; }
        }
        if (found >= 0) {
            out[found].score += sc;
        } else if (n < max_out) {
            memcpy(out[n].phrase, u->knn[i].phrase, USER_PHRASE_MAX);
            out[n].score = sc;
            n++;
        } else {
            int min_j = 0;
            for (int j = 1; j < n; j++) if (out[j].score < out[min_j].score) min_j = j;
            if (sc > out[min_j].score) {
                memcpy(out[min_j].phrase, u->knn[i].phrase, USER_PHRASE_MAX);
                out[min_j].score = sc;
            }
        }
    }
    /* Sort descending */
    for (int i = 1; i < n; i++) {
        knn_hit_t cur = out[i];
        int j = i;
        while (j > 0 && out[j - 1].score < cur.score) { out[j] = out[j - 1]; j--; }
        out[j] = cur;
    }
    return n;
}

IME_API void ime_user_observe_commit(ime_ctx_t *c, const char *prev_word_utf8, const char *committed_utf8, int domain_tok_id) {
    if (!c || !c->user || !committed_utf8 || !committed_utf8[0]) return;
    user_profile_t *u = c->user;
    uint16_t dmask = domain_id_to_mask(domain_tok_id ? domain_tok_id : c->cur_domain);

    /* Track CN-EN spacing style automatically */
    if (is_ascii_word_cand(committed_utf8)) {
        if (committed_utf8[0] == ' ') u->spaced_cnt += 1.0f;
        else u->unspaced_cnt += 1.0f;
    }

    size_t wlen = 0;
    const char *w = ltrim_space(committed_utf8, &wlen);
    if (wlen == 0 || wlen >= USER_PHRASE_MAX) return;

    /* Record Undo snapshot */
    memset(&u->undo, 0, sizeof(u->undo));
    u->undo.valid = 1;
    memcpy(u->undo.word, w, wlen + 1);
    u->undo.knn_slot = -1;

    /* 1. L1A Lexicon */
    ime_user_lexicon_upsert(c, w, 1.0f, dmask);

    /* 2. L1B Word Bigram */
    const char *pw = (prev_word_utf8 && prev_word_utf8[0]) ? prev_word_utf8 : u->last_word;
    if (pw && pw[0]) {
        size_t plen = 0;
        const char *pwt = ltrim_space(pw, &plen);
        if (plen > 0 && plen < USER_PHRASE_MAX) {
            memcpy(u->undo.prev_word, pwt, plen + 1);
            ime_user_bigram_upsert(c, pwt, w, 1.0f);
        }
    }

    /* 3. L1 Token cache */
    uint16_t ids[32];
    int n = ime_tokenize(c->m, committed_utf8, ids, 32);
    u->undo.n_toks = n;
    for (int i = 0; i < n; i++) {
        u->undo.toks[i] = ids[i];
        user_add_uni(u, ids[i], 1.0f);
        if (i > 0) user_add_bi(u, ids[i - 1], ids[i], 1.0f);
    }

    /* 4. L2 Episodic kNN-LM Semantic Memory (captures context BEFORE appending committed text) */
    if (c->cur_len > 0) {
        u->undo.knn_slot = knn_record(c, w, dmask, &u->undo.knn_was_new);
    }

    memcpy(u->last_word, w, wlen + 1);
}

IME_API void ime_user_observe_text(ime_ctx_t *c, const char *committed_utf8) {
    ime_user_observe_commit(c, NULL, committed_utf8, 0);
}

IME_API int ime_user_undo_last_commit(ime_ctx_t *c) {
    if (!c || !c->user || !c->user->undo.valid) return -1;
    user_profile_t *u = c->user;
    /* Revert lexicon weight */
    size_t len = strlen(u->undo.word);
    uint64_t h = fnv1a_bytes(u->undo.word, len);
    uint32_t idx = (uint32_t)h & (USER_LEX_CAP - 1);
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t s = (idx + i) & (USER_LEX_CAP - 1);
        if (u->lex[s].state == 1 && u->lex[s].hash == h && strcmp(u->lex[s].word, u->undo.word) == 0) {
            u->lex[s].weight -= 1.0f;
            if (u->lex[s].weight <= 0.0f) { u->lex[s].state = 2; if (u->lex_count > 0) u->lex_count--; }
            break;
        }
    }
    /* Revert word bigram */
    if (u->undo.prev_word[0]) {
        uint64_t ph = fnv1a_bytes(u->undo.prev_word, strlen(u->undo.prev_word));
        uint64_t nh = h;
        uint32_t bidx = (uint32_t)(ph ^ (nh * 1099511628211ULL)) & (USER_WBI_CAP - 1);
        for (uint32_t i = 0; i < 32; i++) {
            uint32_t s = (bidx + i) & (USER_WBI_CAP - 1);
            if (u->wbi[s].state == 1 && u->wbi[s].prev_hash == ph && u->wbi[s].next_hash == nh) {
                u->wbi[s].weight -= 1.0f;
                if (u->wbi[s].weight <= 0.0f) { u->wbi[s].state = 2; if (u->wbi_count > 0) u->wbi_count--; }
                break;
            }
        }
    }
    /* Revert token cache */
    for (int i = 0; i < u->undo.n_toks; i++) {
        user_add_uni(u, u->undo.toks[i], -1.0f);
        if (i > 0) user_add_bi(u, u->undo.toks[i - 1], u->undo.toks[i], -1.0f);
    }
    /* Revert kNN memory */
    if (u->undo.knn_slot >= 0 && u->undo.knn_slot < USER_KNN_CAP) {
        user_knn_entry_t *ke = &u->knn[u->undo.knn_slot];
        if (u->undo.knn_was_new) {
            ke->used = 0; ke->weight = 0.0f;
            if (u->knn_count > 0) u->knn_count--;
        } else {
            ke->weight -= 1.0f;
            if (ke->weight <= 0.0f) { ke->used = 0; if (u->knn_count > 0) u->knn_count--; }
        }
    }
    u->undo.valid = 0;
    return 0;
}

IME_API void ime_user_set_space_pref(ime_ctx_t *c, float pref) {
    if (c && c->user) c->user->space_pref_override = pref;
}

IME_API void ime_user_cache_clear(ime_ctx_t *c) {
    if (!c || !c->user) return;
    memset(c->user, 0, sizeof(user_profile_t));
    c->user->space_pref_override = -1.0f;
}

IME_API void ime_user_get_stats(const ime_ctx_t *c, ime_user_stats_t *out) {
    if (!c || !c->user || !out) return;
    out->lexicon_count = c->user->lex_count;
    out->word_bigram_count = c->user->wbi_count;
    out->knn_count = c->user->knn_count;
    out->cn_en_space_pref = get_space_pref(c->user);
}

/* Compact binary serialization for PIME store.kv or per-user .imeprof file */
IME_API size_t ime_user_profile_export(const ime_ctx_t *c, uint8_t *out_buf, size_t out_cap) {
    if (!c || !c->user) return 0;
    const user_profile_t *u = c->user;
    uint32_t n_lex = 0, n_wbi = 0, n_knn = 0;
    for (int i = 0; i < USER_LEX_CAP; i++) if (u->lex[i].state == 1) n_lex++;
    for (int i = 0; i < USER_WBI_CAP; i++) if (u->wbi[i].state == 1) n_wbi++;
    for (int i = 0; i < USER_KNN_CAP; i++) if (u->knn[i].used) n_knn++;

    size_t hdr_sz = 8 + 4 * 6; /* magic + 3 counts + 3 floats */
    size_t lex_sz = (size_t)n_lex * (4 + 2 + USER_PHRASE_MAX);
    size_t wbi_sz = (size_t)n_wbi * (8 + 8 + 4 + USER_PHRASE_MAX);
    size_t knn_sz = (size_t)n_knn * (64 + 4 + 4 + 2 + USER_PHRASE_MAX);
    size_t needed = hdr_sz + lex_sz + wbi_sz + knn_sz;
    if (!out_buf || out_cap < needed) return needed;

    uint8_t *p = out_buf;
    memcpy(p, USER_PROFILE_MAGIC, 8); p += 8;
    memcpy(p, &n_lex, 4); p += 4;
    memcpy(p, &n_wbi, 4); p += 4;
    memcpy(p, &n_knn, 4); p += 4;
    memcpy(p, &u->spaced_cnt, 4); p += 4;
    memcpy(p, &u->unspaced_cnt, 4); p += 4;
    memcpy(p, &u->space_pref_override, 4); p += 4;

    for (int i = 0; i < USER_LEX_CAP; i++) {
        if (u->lex[i].state != 1) continue;
        memcpy(p, &u->lex[i].weight, 4); p += 4;
        memcpy(p, &u->lex[i].domain_mask, 2); p += 2;
        memcpy(p, u->lex[i].word, USER_PHRASE_MAX); p += USER_PHRASE_MAX;
    }
    for (int i = 0; i < USER_WBI_CAP; i++) {
        if (u->wbi[i].state != 1) continue;
        memcpy(p, &u->wbi[i].prev_hash, 8); p += 8;
        memcpy(p, &u->wbi[i].next_hash, 8); p += 8;
        memcpy(p, &u->wbi[i].weight, 4); p += 4;
        memcpy(p, u->wbi[i].next_word, USER_PHRASE_MAX); p += USER_PHRASE_MAX;
    }
    for (int i = 0; i < USER_KNN_CAP; i++) {
        if (!u->knn[i].used) continue;
        memcpy(p, u->knn[i].key, 64); p += 64;
        memcpy(p, &u->knn[i].weight, 4); p += 4;
        memcpy(p, &u->knn[i].seq, 4); p += 4;
        memcpy(p, &u->knn[i].domain_mask, 2); p += 2;
        memcpy(p, u->knn[i].phrase, USER_PHRASE_MAX); p += USER_PHRASE_MAX;
    }
    return (size_t)(p - out_buf);
}

IME_API int ime_user_profile_import(ime_ctx_t *c, const uint8_t *data, size_t size) {
    if (!c || !c->user || !data || size < 32) return -1;
    if (memcmp(data, USER_PROFILE_MAGIC, 8) != 0) return -1;
    ime_user_cache_clear(c);
    user_profile_t *u = c->user;
    const uint8_t *p = data + 8, *end = data + size;
    uint32_t n_lex, n_wbi, n_knn;
    memcpy(&n_lex, p, 4); p += 4;
    memcpy(&n_wbi, p, 4); p += 4;
    memcpy(&n_knn, p, 4); p += 4;
    memcpy(&u->spaced_cnt, p, 4); p += 4;
    memcpy(&u->unspaced_cnt, p, 4); p += 4;
    memcpy(&u->space_pref_override, p, 4); p += 4;

    for (uint32_t i = 0; i < n_lex; i++) {
        if (p + 6 + USER_PHRASE_MAX > end) return -1;
        float w; uint16_t dm; char word[USER_PHRASE_MAX];
        memcpy(&w, p, 4); p += 4;
        memcpy(&dm, p, 2); p += 2;
        memcpy(word, p, USER_PHRASE_MAX); p += USER_PHRASE_MAX;
        word[USER_PHRASE_MAX - 1] = '\0';
        if (ime_user_lexicon_upsert(c, word, w, dm) == 0) {
            /* Rehydrate L1 token-level cache from persisted user lexicon (zero extra profile bytes!) */
            uint16_t tids[32];
            int nt = ime_tokenize(c->m, word, tids, 32);
            float tw = w > 5.0f ? 5.0f : w;
            for (int ti = 0; ti < nt; ti++) {
                user_add_uni(u, tids[ti], tw);
                if (ti > 0) user_add_bi(u, tids[ti - 1], tids[ti], tw);
            }
        }
    }
    for (uint32_t i = 0; i < n_wbi; i++) {
        if (p + 20 + USER_PHRASE_MAX > end) return -1;
        uint64_t ph, nh; float w; char nw[USER_PHRASE_MAX];
        memcpy(&ph, p, 8); p += 8;
        memcpy(&nh, p, 8); p += 8;
        memcpy(&w, p, 4); p += 4;
        memcpy(nw, p, USER_PHRASE_MAX); p += USER_PHRASE_MAX;
        nw[USER_PHRASE_MAX - 1] = '\0';
        uint32_t idx = (uint32_t)(ph ^ (nh * 1099511628211ULL)) & (USER_WBI_CAP - 1);
        for (uint32_t t = 0; t < 32; t++) {
            uint32_t s = (idx + t) & (USER_WBI_CAP - 1);
            if (u->wbi[s].state != 1) {
                u->wbi[s].prev_hash = ph; u->wbi[s].next_hash = nh; u->wbi[s].weight = w; u->wbi[s].state = 1;
                memcpy(u->wbi[s].next_word, nw, USER_PHRASE_MAX);
                u->wbi_count++;
                break;
            }
        }
    }
    for (uint32_t i = 0; i < n_knn && i < USER_KNN_CAP; i++) {
        if (p + 74 + USER_PHRASE_MAX > end) return -1;
        user_knn_entry_t *ke = &u->knn[i];
        memcpy(ke->key, p, 64); p += 64;
        memcpy(&ke->weight, p, 4); p += 4;
        memcpy(&ke->seq, p, 4); p += 4;
        memcpy(&ke->domain_mask, p, 2); p += 2;
        memcpy(ke->phrase, p, USER_PHRASE_MAX); p += USER_PHRASE_MAX;
        ke->phrase[USER_PHRASE_MAX - 1] = '\0';
        ke->used = 1;
        if (ke->seq > u->knn_seq) u->knn_seq = ke->seq;
        u->knn_count++;
    }
    return 0;
}

IME_API int ime_user_profile_save_file(const ime_ctx_t *c, const char *path) {
    if (!c || !path) return -1;
    size_t sz = ime_user_profile_export(c, NULL, 0);
    if (sz == 0) return -1;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) return -1;
    ime_user_profile_export(c, buf, sz);
    FILE *f = fopen(path, "wb");
    if (!f) { free(buf); return -1; }
    size_t wr = fwrite(buf, 1, sz, f);
    fclose(f);
    free(buf);
    return wr == sz ? 0 : -1;
}

IME_API int ime_user_profile_load_file(ime_ctx_t *c, const char *path) {
    if (!c || !path) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 4 * 1024 * 1024) { fclose(f); return -1; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return -1; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    int rc = (rd == (size_t)sz) ? ime_user_profile_import(c, buf, (size_t)sz) : -1;
    free(buf);
    return rc;
}

/* =========================================================================
 * Probability Interpolation, Prediction, Ghost-Text & Tree Rescoring
 * ========================================================================= */
static void compute_probs_with_user_cache_prev(
    const ime_ctx_t *c, const float *logits, float *probs_out, int use_user_cache, uint16_t prev
) {
    uint32_t V = c->m->hdr.vocab_size;
    float max_l = -1e30f;
    for (uint32_t v = 0; v < V; v++) if (logits[v] > max_l) max_l = logits[v];
    float sum = 0.0f;
    for (uint32_t v = 0; v < V; v++) { float e = expf(logits[v] - max_l); probs_out[v] = e; sum += e; }
    float inv = 1.0f / sum;
    for (uint32_t v = 0; v < V; v++) probs_out[v] *= inv;

    const user_profile_t *u = c->user;
    if (!use_user_cache || !u || u->total_uni <= 0.0f) return;

    float lu = u->total_uni >= 5.0f ? 0.10f : 0.10f * (u->total_uni / 5.0f);
    float prev_tot = 0.0f;
    for (uint32_t i = 0; i < USER_BI_CAP; i++)
        if (u->bi[i].count > 0.0f && (u->bi[i].key >> 16) == prev) prev_tot += u->bi[i].count;
    float lb = prev_tot > 0.0f ? 0.22f : 0.0f;
    float scale_n = 1.0f - lu - lb;
    if (scale_n < 0.1f) scale_n = 0.1f;
    for (uint32_t v = 0; v < V; v++) probs_out[v] *= scale_n;

    float inv_u = lu / u->total_uni;
    for (uint32_t i = 0; i < USER_UNI_CAP; i++)
        if (u->uni[i].count > 0.0f && u->uni[i].tok < V) probs_out[u->uni[i].tok] += u->uni[i].count * inv_u;
    if (lb > 0.0f) {
        float inv_b = lb / prev_tot;
        for (uint32_t i = 0; i < USER_BI_CAP; i++)
            if (u->bi[i].count > 0.0f && (u->bi[i].key >> 16) == prev) {
                uint16_t tok = (uint16_t)(u->bi[i].key & 0xFFFF);
                if (tok < V) probs_out[tok] += u->bi[i].count * inv_b;
            }
    }
}

static void compute_probs_with_user_cache(const ime_ctx_t *c, const float *logits, float *probs_out, int use_user_cache) {
    uint16_t prev = c->cur_len > 0 ? c->history[c->cur_len - 1] : 0;
    compute_probs_with_user_cache_prev(c, logits, probs_out, use_user_cache, prev);
}

IME_API int ime_predict_next(ime_ctx_t *c, int top_k, ime_pred_t *out_preds, int use_user_cache) {
    if (!c || c->cur_len <= 0 || top_k <= 0 || !out_preds) return 0;
    ensure_last_logits(c);
    uint32_t V = c->m->hdr.vocab_size;
    float *probs = (float *)malloc(V * sizeof(float));
    if (!probs) return 0;
    compute_probs_with_user_cache(c, c->last_logits, probs, use_user_cache);

    int k = top_k < (int)V ? top_k : (int)V;
    for (int i = 0; i < k; i++) {
        out_preds[i].token_id = 0; out_preds[i].prob = -1.0f; out_preds[i].logit = -1e30f;
        out_preds[i].text[0] = '\0'; strcpy(out_preds[i].source, "neural");
    }
    for (uint32_t v = 16; v < V; v++) {
        float p = probs[v];
        if (p > out_preds[k - 1].prob) {
            int pos = k - 1;
            while (pos > 0 && p > out_preds[pos - 1].prob) { out_preds[pos] = out_preds[pos - 1]; pos--; }
            out_preds[pos].token_id = (uint16_t)v;
            out_preds[pos].prob = p;
            out_preds[pos].logit = c->last_logits[v];
            strcpy(out_preds[pos].source, "neural");
        }
    }
    for (int i = 0; i < k; i++) {
        uint16_t tid = out_preds[i].token_id;
        ime_detokenize(c->m, &tid, 1, out_preds[i].text, sizeof(out_preds[i].text));
    }
    free(probs);
    return k;
}

IME_API int ime_predict_personalized(ime_ctx_t *c, const char *prev_word_utf8, int top_k, ime_pred_t *out_preds) {
    if (!c || c->cur_len <= 0 || top_k <= 0 || !out_preds) return 0;
    if (top_k > 32) top_k = 32;
    ime_pred_t pool[64];
    int pn = 0;

    /* 1. Base Neural Top-K */
    int nk = ime_predict_next(c, top_k + 4, pool, 1);
    pn = nk;

    /* Helper to insert/merge phrase into pool */
    user_profile_t *u = c->user;
    /* 2. L2 Episodic kNN-LM Semantic Hits (surfaces multi-token private words!) */
    knn_hit_t hits[16];
    int nh = knn_query_hits(c, hits, 16);
    float knn_sum = 0.0f;
    for (int i = 0; i < nh; i++) knn_sum += hits[i].score;
    for (int i = 0; i < nh && knn_sum > 0.0f; i++) {
        float kprob = 0.45f * (hits[i].score / (knn_sum + 0.35f));
        int found = -1;
        for (int j = 0; j < pn; j++) {
            size_t l1 = 0, l2 = 0;
            const char *t1 = ltrim_space(pool[j].text, &l1);
            const char *t2 = ltrim_space(hits[i].phrase, &l2);
            if (l1 == l2 && memcmp(t1, t2, l1) == 0) { found = j; break; }
        }
        if (found >= 0) {
            pool[found].prob += kprob;
            strcpy(pool[found].source, "user_knn");
        } else if (pn < 64) {
            memset(&pool[pn], 0, sizeof(ime_pred_t));
            size_t hl = strlen(hits[i].phrase);
            if (hl >= sizeof(pool[pn].text)) hl = sizeof(pool[pn].text) - 1;
            memcpy(pool[pn].text, hits[i].phrase, hl);
            pool[pn].text[hl] = '\0';
            pool[pn].prob = kprob;
            strcpy(pool[pn].source, "user_knn");
            pn++;
        }
    }

    /* 3. L1B Exact Word-Level Bigrams (matches PIME next/<w1>\x1f<w2>) */
    const char *pw = (prev_word_utf8 && prev_word_utf8[0]) ? prev_word_utf8 : (u ? u->last_word : NULL);
    if (u && pw && pw[0] && u->wbi_count > 0) {
        size_t plen = 0;
        const char *pwt = ltrim_space(pw, &plen);
        uint64_t ph = fnv1a_bytes(pwt, plen);
        float wbi_tot = 0.0f;
        for (int i = 0; i < USER_WBI_CAP; i++)
            if (u->wbi[i].state == 1 && u->wbi[i].prev_hash == ph) wbi_tot += u->wbi[i].weight;
        if (wbi_tot > 0.0f) {
            for (int i = 0; i < USER_WBI_CAP; i++) {
                if (u->wbi[i].state != 1 || u->wbi[i].prev_hash != ph) continue;
                float bprob = 0.40f * (u->wbi[i].weight / (wbi_tot + 0.5f));
                int found = -1;
                for (int j = 0; j < pn; j++) {
                    size_t l1 = 0;
                    const char *t1 = ltrim_space(pool[j].text, &l1);
                    if (strcmp(t1, u->wbi[i].next_word) == 0) { found = j; break; }
                }
                if (found >= 0) {
                    pool[found].prob += bprob;
                    strcpy(pool[found].source, "user_bigram");
                } else if (pn < 64) {
                    memset(&pool[pn], 0, sizeof(ime_pred_t));
                    snprintf(pool[pn].text, sizeof(pool[pn].text), "%s", u->wbi[i].next_word);
                    pool[pn].prob = bprob;
                    strcpy(pool[pn].source, "user_bigram");
                    pn++;
                }
            }
        }
    }

    /* Sort pool descending by fused score */
    for (int i = 1; i < pn; i++) {
        ime_pred_t cur = pool[i];
        int j = i;
        while (j > 0 && pool[j - 1].prob < cur.prob) { pool[j] = pool[j - 1]; j--; }
        pool[j] = cur;
    }
    int emit = pn < top_k ? pn : top_k;
    for (int i = 0; i < emit; i++) out_preds[i] = pool[i];
    return emit;
}

IME_API int ime_predict_ghost(ime_ctx_t *c, int max_tokens, char *out_utf8, int out_cap) {
    if (!c || c->cur_len <= 0 || max_tokens <= 0 || !out_utf8 || out_cap <= 0) return 0;
    if (max_tokens > 16) max_tokens = 16;

    int saved_len = c->cur_len;
    float *saved_h = (float *)malloc(c->m->hdr.hidden_dim * sizeof(float));
    float *saved_l = (float *)malloc(c->m->hdr.vocab_size * sizeof(float));
    ensure_last_logits(c);
    memcpy(saved_h, c->last_hidden, c->m->hdr.hidden_dim * sizeof(float));
    memcpy(saved_l, c->last_logits, c->m->hdr.vocab_size * sizeof(float));

    uint16_t gen[16];
    int n_gen = 0;
    for (int step = 0; step < max_tokens; step++) {
        if (c->cur_len >= (int)c->m->hdr.max_seq_len) break;
        uint32_t V = c->m->hdr.vocab_size;
        uint16_t best_id = IME_TOK_EOS;
        float best_val = c->last_logits[IME_TOK_EOS];
        for (uint32_t v = 16; v < V; v++) {
            if (c->last_logits[v] > best_val) { best_val = c->last_logits[v]; best_id = (uint16_t)v; }
        }
        if (best_id == IME_TOK_EOS) break;
        gen[n_gen++] = best_id;
        if (step + 1 < max_tokens) {
            forward_step_into_cache(c, best_id, c->cur_len, 1);
            c->cur_len++;
        }
    }

    c->cur_len = saved_len;
    memcpy(c->last_hidden, saved_h, c->m->hdr.hidden_dim * sizeof(float));
    memcpy(c->last_logits, saved_l, c->m->hdr.vocab_size * sizeof(float));
    c->has_logits = 1;
    free(saved_h); free(saved_l);
    int out_bytes = ime_detokenize(c->m, gen, n_gen, out_utf8, out_cap);
    /* In FIM mode, trim any trailing overlap that repeats the start of right context (e.g. "会议室开" before "开会") */
    if (out_bytes > 0 && c->fim_suffix_head[0]) {
        int slen = (int)strlen(c->fim_suffix_head);
        int max_ov = out_bytes < slen ? out_bytes : slen;
        for (int ov = max_ov; ov >= 1; ov--) {
            /* Only cut on valid UTF-8 codepoint boundaries */
            if (ov < out_bytes && (((unsigned char)out_utf8[out_bytes - ov]) & 0xC0) == 0x80) continue;
            if (ov < slen && (((unsigned char)c->fim_suffix_head[ov]) & 0xC0) == 0x80) continue;
            if (memcmp(out_utf8 + (out_bytes - ov), c->fim_suffix_head, (size_t)ov) == 0) {
                out_bytes -= ov;
                out_utf8[out_bytes] = '\0';
                break;
            }
        }
    }
    return out_bytes;
}

typedef struct {
    uint16_t token;
    int16_t parent;
    uint16_t depth;
} tree_node_t;

static int score_raw_sequences(
    ime_ctx_t *c,
    const uint16_t *seqs,
    const int *lens,
    int n_seqs,
    float length_penalty,
    int use_user_cache,
    float *out_scores
) {
    const ime_model_t *m = c->m;
    const ime_header_t *h = &m->hdr;
    uint32_t V = h->vocab_size, d = h->hidden_dim, hd = h->head_dim, d2 = hd / 2;
    uint32_t kv_dim = h->n_kv_heads * hd;
    uint32_t n_rep = h->n_heads / h->n_kv_heads;
    float inv_sqrt_hd = 1.0f / sqrtf((float)hd);

    ensure_last_logits(c);
    float *root_probs = (float *)malloc(V * sizeof(float));
    compute_probs_with_user_cache(c, c->last_logits, root_probs, use_user_cache);

    int *node_path = (int *)calloc((size_t)n_seqs * 32, sizeof(int));
    tree_node_t *nodes = (tree_node_t *)malloc(IME_MAX_TREE_NODES * sizeof(tree_node_t));
    int n_nodes = 0;

    for (int i = 0; i < n_seqs; i++) {
        int n = lens[i];
        int16_t parent = -1;
        for (int j = 0; j < n - 1; j++) {
            uint16_t tok = seqs[i * 32 + j];
            int found = -1;
            for (int k = 0; k < n_nodes; k++) {
                if (nodes[k].parent == parent && nodes[k].token == tok) { found = k; break; }
            }
            if (found < 0) {
                if (n_nodes >= IME_MAX_TREE_NODES) break;
                found = n_nodes++;
                nodes[found].token = tok; nodes[found].parent = parent; nodes[found].depth = (uint16_t)j;
            }
            node_path[i * 32 + j] = found;
            parent = (int16_t)found;
        }
    }

    float *tree_k = NULL, *tree_v = NULL, *node_z = NULL, *node_lse = NULL, *node_uprobs = NULL;
    int apply_nu = (use_user_cache && c->user && c->user->total_uni > 0.0f);
    if (n_nodes > 0) {
        tree_k = (float *)malloc((size_t)h->n_layers * n_nodes * kv_dim * sizeof(float));
        tree_v = (float *)malloc((size_t)h->n_layers * n_nodes * kv_dim * sizeof(float));
        node_z = (float *)malloc((size_t)n_nodes * h->emb_dim * sizeof(float));
        node_lse = (float *)malloc((size_t)n_nodes * sizeof(float));
        if (apply_nu) node_uprobs = (float *)malloc((size_t)n_nodes * V * sizeof(float));
        float *tmp_logits = (float *)malloc(V * sizeof(float));
        float *saved_z = (float *)malloc(h->emb_dim * sizeof(float));
        memcpy(saved_z, c->z_emb, h->emb_dim * sizeof(float));

        int past_len = c->cur_len;
        for (int ni = 0; ni < n_nodes; ni++) {
            int pos = past_len + nodes[ni].depth;
            if (pos >= (int)h->max_seq_len) pos = (int)h->max_seq_len - 1;
            int anc[32], n_anc = 0;
            for (int cur = ni; cur != -1 && n_anc < 32; cur = nodes[cur].parent) anc[n_anc++] = cur;

            uint16_t tok_id = nodes[ni].token;
            const int8_t *erow = m->token_emb.q + (size_t)tok_id * h->emb_dim;
            float escale = m->token_emb.scales[tok_id];
            for (uint32_t j = 0; j < h->emb_dim; j++) c->z_emb[j] = (float)erow[j] * escale;
            if (m->factorized) matvec_w8(c->x, &m->emb_in_proj, c->z_emb);
            else memcpy(c->x, c->z_emb, d * sizeof(float));

            const float *cos_row = m->rope_cos + (size_t)pos * d2;
            const float *sin_row = m->rope_sin + (size_t)pos * d2;

            for (uint32_t l = 0; l < h->n_layers; l++) {
                const layer_view_t *lv = &m->layers[l];
                rms_norm(c->xb, c->x, lv->attn_norm, d, h->rms_norm_eps);
                matvec_lin(c->q, &lv->q_proj, c->xb);
                matvec_lin(c->k, &lv->k_proj, c->xb);
                matvec_lin(c->v, &lv->v_proj, c->xb);
                if (h->qk_norm) {
                    for (uint32_t qh = 0; qh < h->n_heads; qh++)
                        rms_norm(c->q + qh * hd, c->q + qh * hd, lv->q_norm, hd, h->rms_norm_eps);
                    for (uint32_t kvh = 0; kvh < h->n_kv_heads; kvh++)
                        rms_norm(c->k + kvh * hd, c->k + kvh * hd, lv->k_norm, hd, h->rms_norm_eps);
                }
                for (uint32_t qh = 0; qh < h->n_heads; qh++) apply_rope_vec(c->q + qh * hd, cos_row, sin_row, hd);
                for (uint32_t kvh = 0; kvh < h->n_kv_heads; kvh++) apply_rope_vec(c->k + kvh * hd, cos_row, sin_row, hd);

                size_t tk_l = (size_t)l * n_nodes * kv_dim;
                memcpy(tree_k + tk_l + (size_t)ni * kv_dim, c->k, kv_dim * sizeof(float));
                memcpy(tree_v + tk_l + (size_t)ni * kv_dim, c->v, kv_dim * sizeof(float));

                size_t ctx_l = (size_t)l * h->max_seq_len * kv_dim;
                int total_k = past_len + n_anc;
                for (uint32_t qh = 0; qh < h->n_heads; qh++) {
                    uint32_t kvh = qh / n_rep;
                    const float *qv = c->q + qh * hd;
                    float max_sc = -1e30f;
                    for (int t = 0; t < past_len; t++) {
                        const float *kv = c->k_cache + ctx_l + (size_t)t * kv_dim + kvh * hd;
                        float dot = 0.0f;
                        for (uint32_t u = 0; u < hd; u++) dot += qv[u] * kv[u];
                        dot *= inv_sqrt_hd; c->att_scores[t] = dot;
                        if (dot > max_sc) max_sc = dot;
                    }
                    for (int a = 0; a < n_anc; a++) {
                        const float *kv = tree_k + tk_l + (size_t)anc[a] * kv_dim + kvh * hd;
                        float dot = 0.0f;
                        for (uint32_t u = 0; u < hd; u++) dot += qv[u] * kv[u];
                        dot *= inv_sqrt_hd; c->att_scores[past_len + a] = dot;
                        if (dot > max_sc) max_sc = dot;
                    }
                    float sum_e = 0.0f;
                    for (int t = 0; t < total_k; t++) { float e = expf(c->att_scores[t] - max_sc); c->att_scores[t] = e; sum_e += e; }
                    float inv_s = 1.0f / sum_e;
                    float *oh = c->att_out + qh * hd;
                    memset(oh, 0, hd * sizeof(float));
                    for (int t = 0; t < past_len; t++) {
                        float w = c->att_scores[t] * inv_s;
                        const float *vv = c->v_cache + ctx_l + (size_t)t * kv_dim + kvh * hd;
                        for (uint32_t u = 0; u < hd; u++) oh[u] += w * vv[u];
                    }
                    for (int a = 0; a < n_anc; a++) {
                        float w = c->att_scores[past_len + a] * inv_s;
                        const float *vv = tree_v + tk_l + (size_t)anc[a] * kv_dim + kvh * hd;
                        for (uint32_t u = 0; u < hd; u++) oh[u] += w * vv[u];
                    }
                }
                matvec_lin(c->xb, &lv->o_proj, c->att_out);
                for (uint32_t u = 0; u < d; u++) c->x[u] += c->xb[u];

                rms_norm(c->xb, c->x, lv->ffn_norm, d, h->rms_norm_eps);
                matvec_lin(c->hb1, &lv->gate_proj, c->xb);
                matvec_lin(c->hb2, &lv->up_proj, c->xb);
                for (uint32_t u = 0; u < h->ffn_dim; u++) { float g = c->hb1[u]; c->hb1[u] = (g / (1.0f + expf(-g))) * c->hb2[u]; }
                matvec_lin(c->xb, &lv->down_proj, c->hb1);
                for (uint32_t u = 0; u < d; u++) c->x[u] += c->xb[u];
            }
            rms_norm(c->xb, c->x, m->final_norm, d, h->rms_norm_eps);
            float *zn = node_z + (size_t)ni * h->emb_dim;
            if (m->factorized) matvec_w8(zn, &m->emb_out_proj, c->xb);
            else memcpy(zn, c->xb, d * sizeof(float));

            matvec_w8(tmp_logits, &m->token_emb, zn);
            float max_l = -1e30f;
            for (uint32_t v = 0; v < V; v++) {
                float val = tmp_logits[v] + (m->out_bias ? m->out_bias[v] : 0.0f);
                tmp_logits[v] = val;
                if (val > max_l) max_l = val;
            }
            if (apply_nu) {
                compute_probs_with_user_cache_prev(c, tmp_logits, node_uprobs + (size_t)ni * V, 1, nodes[ni].token);
            } else {
                float sum_e = 0.0f;
                for (uint32_t v = 0; v < V; v++) sum_e += expf(tmp_logits[v] - max_l);
                node_lse[ni] = max_l + logf(sum_e);
            }
        }
        memcpy(c->z_emb, saved_z, h->emb_dim * sizeof(float));
        free(saved_z);
        free(tmp_logits);
    }

    for (int i = 0; i < n_seqs; i++) {
        int n = lens[i];
        if (n <= 0) { out_scores[i] = -1e9f; continue; }
        float p0 = root_probs[seqs[i * 32 + 0]];
        float total_lp = logf(p0 > 1e-12f ? p0 : 1e-12f);
        for (int j = 1; j < n; j++) {
            int pn = node_path[i * 32 + (j - 1)];
            uint16_t tok = seqs[i * 32 + j];
            if (apply_nu) {
                float pj = node_uprobs[(size_t)pn * V + tok];
                total_lp += logf(pj > 1e-12f ? pj : 1e-12f);
            } else {
                float logit = dot_w8_row(&m->token_emb, tok, node_z + (size_t)pn * h->emb_dim);
                if (m->out_bias) logit += m->out_bias[tok];
                total_lp += (logit - node_lse[pn]);
            }
        }
        if (length_penalty > 0.0f) total_lp /= powf((float)n, length_penalty);
        out_scores[i] = total_lp;
    }

    free(root_probs); free(node_path); free(nodes);
    free(tree_k); free(tree_v); free(node_z); free(node_lse); free(node_uprobs);
    return n_nodes;
}

IME_API int ime_score_candidates(
    ime_ctx_t *c,
    const char **cand_utf8s,
    int n_cands,
    float length_penalty,
    int use_user_cache,
    float *out_scores
) {
    if (!c || c->cur_len <= 0 || !cand_utf8s || n_cands <= 0 || !out_scores) return -1;

    /* Expand ASCII/English candidates to evaluate BOTH spaced (" API") and unspaced ("API") forms
     * so users never lose English matches due to spacing style differences! */
    int max_seqs = n_cands * 2;
    uint16_t *seqs = (uint16_t *)calloc((size_t)max_seqs * 32, sizeof(uint16_t));
    int *lens = (int *)calloc((size_t)max_seqs, sizeof(int));
    int *primary_idx = (int *)malloc((size_t)n_cands * sizeof(int));
    int *alt_idx = (int *)malloc((size_t)n_cands * sizeof(int));
    int *primary_is_spaced = (int *)calloc((size_t)n_cands, sizeof(int));
    int n_seqs = 0;

    for (int i = 0; i < n_cands; i++) {
        primary_idx[i] = n_seqs;
        lens[n_seqs] = ime_tokenize(c->m, cand_utf8s[i], seqs + n_seqs * 32, 32);
        n_seqs++;
        alt_idx[i] = -1;

        if (is_ascii_word_cand(cand_utf8s[i])) {
            char alt_buf[96];
            if (cand_utf8s[i][0] == ' ') {
                primary_is_spaced[i] = 1;
                strncpy(alt_buf, cand_utf8s[i] + 1, sizeof(alt_buf) - 1);
                alt_buf[sizeof(alt_buf) - 1] = '\0';
            } else {
                primary_is_spaced[i] = 0;
                alt_buf[0] = ' ';
                strncpy(alt_buf + 1, cand_utf8s[i], sizeof(alt_buf) - 2);
                alt_buf[sizeof(alt_buf) - 1] = '\0';
            }
            alt_idx[i] = n_seqs;
            lens[n_seqs] = ime_tokenize(c->m, alt_buf, seqs + n_seqs * 32, 32);
            n_seqs++;
        }
    }

    /* Score candidate sequences with pure neural LM probabilities (do NOT mix
     * raw token-level unigram/bigram cache here: a single recent commit would
     * blindly boost unrelated homophones sharing a character by +3..6 log-prob).
     * Word-level L1A/L1B + cosine-gated L2 kNN-LM are fused cleanly below. */
    float *raw_scores = (float *)malloc((size_t)n_seqs * sizeof(float));
    int n_nodes = score_raw_sequences(c, seqs, lens, n_seqs, length_penalty, 0, raw_scores);

    float sp_pref = (use_user_cache && c->user) ? get_space_pref(c->user) : 0.5f;
    float sp_bias = (sp_pref - 0.5f) * 0.40f; /* gentle user-specific spacing tilt */

    /* Pre-query L2 Episodic kNN-LM hits ONCE for the whole candidate batch (<0.05 ms!) */
    knn_hit_t knn_hits[16];
    int n_knn = (use_user_cache && c->user && c->user->knn_count > 0) ? knn_query_hits(c, knn_hits, 16) : 0;
    uint16_t dmask = domain_id_to_mask(c->cur_domain);

    for (int i = 0; i < n_cands; i++) {
        float sc = raw_scores[primary_idx[i]];
        if (alt_idx[i] >= 0) {
            float s_prim = primary_is_spaced[i] ? (sc + sp_bias) : (sc - sp_bias);
            float s_alt  = primary_is_spaced[i] ? (raw_scores[alt_idx[i]] - sp_bias) : (raw_scores[alt_idx[i]] + sp_bias);
            sc = s_prim > s_alt ? s_prim : s_alt;
        }

        /* Fuse 3-Layer Dynamic Per-User Signals when enabled (bounded so a single
         * recent commit never overrides a strong semantic disambiguation signal) */
        if (use_user_cache && c->user) {
            size_t clen = 0;
            const char *cw = ltrim_space(cand_utf8s[i], &clen);
            /* L1A Dynamic User Lexicon: subtle tie-break on casual commits (lw <= 3: +0.10..+0.30),
             * stronger on repeatedly used / imported private user-dict terms (lw >= 4..12) */
            float lw = lex_lookup(c->user, cw, dmask);
            if (lw > 0.0f) {
                float l1a = (lw > 3.0f) ? (1.15f * log1pf(lw - 3.0f) + 0.30f) : (0.10f * lw);
                if (l1a > 3.20f) l1a = 3.20f;
                sc += l1a;
            }

            /* L1B Dynamic User Word Bigram (skip generic 1-char particles like "的") */
            if (c->user->last_word[0] && !is_generic_stopword(c->user->last_word, strlen(c->user->last_word))) {
                float bw = wbi_lookup(c->user, c->user->last_word, cw);
                if (bw > 0.0f) {
                    float l1b = 0.90f * log1pf(bw);
                    if (l1b > 2.00f) l1b = 2.00f;
                    sc += l1b;
                }
            }

            /* L2 Episodic 64-dim kNN-LM Semantic Memory (cosine-gated >= 0.60) */
            for (int k = 0; k < n_knn; k++) {
                if (strcmp(knn_hits[k].phrase, cw) == 0) {
                    float l2 = 2.60f * log1pf(knn_hits[k].score * 4.0f);
                    if (l2 > 4.20f) l2 = 4.20f;
                    sc += l2;
                    break;
                }
            }
        }
        out_scores[i] = sc;
    }

    free(seqs); free(lens); free(primary_idx); free(alt_idx); free(primary_is_spaced); free(raw_scores);
    return n_nodes;
}
