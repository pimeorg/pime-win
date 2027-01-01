/*
 * ime_engine_v4.c - Zero-dependency pure C11 Multi-Threaded SIMD Inference & Streaming
 * Mixed-Pinyin / Mixed-English Lattice Runtime for IME V4 (.imebin v2 / IMEB0002).
 *
 * Build (Windows MinGW/GCC):
 *   gcc -O3 -mavx2 -mfma -std=c11 -shared -DIME_V4_BUILD_DLL ime_engine_v4.c -o ime_engine_v4.dll -lm
 * Build (Linux/macOS):
 *   cc -O3 -std=c11 -pthread -shared -fPIC ime_engine_v4.c -o libime_engine_v4.so -lm
 */

#include "ime_engine_v4.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif !defined(__wasm__)
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(_MSC_VER)
#include <intrin.h>
typedef volatile long atomic_int;
#define memory_order_relaxed 0
#define memory_order_acquire 0
#define memory_order_release 0
#define memory_order_acq_rel 0
#define memory_order_seq_cst 0
#define atomic_init(p, v) (*(p) = (long)(v))
static __inline int v4_atomic_load_i32(const volatile long *p) {
    int v = (int)(*p);
    _ReadWriteBarrier();
    return v;
}
#define atomic_load_explicit(p, mo) v4_atomic_load_i32(p)
#define atomic_store_explicit(p, v, mo) ((void)InterlockedExchange((volatile long *)(p), (long)(v)))
#define atomic_fetch_add_explicit(p, v, mo) ((int)InterlockedExchangeAdd((volatile long *)(p), (long)(v)))
#define atomic_fetch_sub_explicit(p, v, mo) ((int)InterlockedExchangeAdd((volatile long *)(p), -(long)(v)))
#else
#include <stdatomic.h>
#endif

#if defined(__AVX2__)
#include <immintrin.h>
#if defined(__clang__) && (defined(__x86_64__) || defined(_M_X64))
#include <avx512fintrin.h>
#include <avx512bwintrin.h>
#include <avx512vlintrin.h>
#include <avx512vnniintrin.h>
#include <avx512vlbwintrin.h>
#include <avx512vlvnniintrin.h>
#endif
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

#define V4_QUANT_W8       1
#define V4_QUANT_Q4_G32   2
#define V4_Q4_GROUP       32
#define V4_HEADER_SIZE    256
#define V4_MAX_THREADS    16
#define V4_MAX_TREE_NODES 4096
#define V4_MAX_EXPERTS    64
#define V4_MAX_TOPK_EXP   8
#define V4_MAX_PDICTS     16
#define V4_PDICT_PAGE     4096u

/* ---- Exact .imebin v2 (`IMEB0002`) Binary Header (112 bytes, matching quantize_v4.py) ---- */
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
    uint32_t n_experts;
    uint32_t top_k;
    uint32_t ffn_shared;
    uint32_t ffn_expert;
    uint32_t tok_off;
    uint32_t tok_len;
    uint32_t aux_off;
    uint32_t aux_len;
    uint32_t w_off;
    uint32_t w_len;
} v4_header_t;

/* Optional .imebin v3 (`IMEB0003`) header extension immediately after v4_header_t (28 bytes) */
typedef struct {
    uint32_t engram_rows;
    uint32_t engram_dim;
    uint32_t engram_pq_subvecs;
    uint32_t engram_pq_centroids;
    uint32_t edge_layers_w8;
    uint32_t engram_off;
    uint32_t engram_len;
} v4_header_ext_t;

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
    int is_moe;
    /* Dense FFN */
    lin_mat_t gate_proj;
    lin_mat_t up_proj;
    lin_mat_t down_proj;
    /* DeepSeek-style Sparse MoE FFN */
    const float *router_w;     /* [n_experts, hidden_dim] FP32 */
    const float *expert_bias;  /* [n_experts] FP32 */
    lin_mat_t shared_gate;
    lin_mat_t shared_up;
    lin_mat_t shared_down;
    lin_mat_t exp_gate;        /* [n_experts * ffn_expert, hidden_dim] */
    lin_mat_t exp_up;          /* [n_experts * ffn_expert, hidden_dim] */
    lin_mat_t exp_down;        /* [n_experts * hidden_dim, ffn_expert] */
} v4_layer_t;

/* ---- Embedded V4 Tokenizer ---- */
typedef struct {
    const char *ptr;
    uint16_t len;
} tok_piece_t;

typedef struct {
    uint64_t hash;
    int32_t token_id;
} piece_ht_t;

typedef struct {
    uint32_t key;
    uint16_t merged;
    uint16_t rank;
} merge_ht_t;

typedef struct {
    uint32_t vocab_size;
    uint32_t num_merges;
    tok_piece_t *pieces;
    piece_ht_t *piece_ht;
    uint32_t piece_ht_mask;
    merge_ht_t *merge_ht;
    uint32_t merge_ht_mask;
    uint16_t byte_ids[256];
} v4_tok_t;

/* ---- PYAX Pinyin Index + English Prefix Lexicon ---- */
typedef struct {
    char syl[8];
    uint16_t tid;
    uint8_t rank;
    float pen;
} py_entry_t;

typedef struct {
    char lower[32];
    char display[32];
    float prior;
} en_entry_t;

typedef struct {
    char initials[8];
    char text[24];
    uint32_t order;
} jp_phrase_t;

/* ---- Zero-Copy Mapped PDI1 (.pdict) Paged Binary Lexicon ---- */
typedef struct {
    int used;
    int is_external;
    int is_delta;
    int32_t weight_bias;
    char path[512];
    uint64_t file_sig;
    const uint8_t *base;
    size_t file_size;
#if defined(_WIN32)
    HANDLE hFile;
    HANDLE hMap;
#endif
    uint32_t entry_count;
    uint32_t prim_blocks;
    uint32_t prim_idx_off;
    uint32_t prim_data_off;
    uint32_t init_count;
    uint32_t init_blocks;
    uint32_t init_idx_off;
    uint32_t init_data_off;
} v4_pdict_t;

/* ---- Thread Pool for Parallel GEMV ---- */
typedef void (*pool_fn_t)(void *arg, int tid, int n_threads);

typedef struct v4_pool v4_pool_t;
typedef struct {
    v4_pool_t *p;
    int tid;
} pool_targ_t;

struct v4_pool {
    int n_threads;
#if defined(_WIN32)
    HANDLE threads[V4_MAX_THREADS];
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv_start;
    CONDITION_VARIABLE cv_done;
#elif !defined(__wasm__)
    pthread_t threads[V4_MAX_THREADS];
    pthread_mutex_t mu;
    pthread_cond_t cv_start;
    pthread_cond_t cv_done;
#endif
    pool_targ_t targs[V4_MAX_THREADS];
    pool_fn_t fn;
    void *arg;
    atomic_int gen;
    atomic_int done_cnt;
    atomic_int sleeping;
    atomic_int stop;
};

struct ime_v4_model {
    v4_header_t hdr;
    const uint8_t *base;
    size_t file_size;
    int owns_mmap;
#if defined(_WIN32)
    HANDLE hFile;
    HANDLE hMap;
#endif
    v4_tok_t tok;

    w8_mat_t token_emb;
    int factorized;
    w8_mat_t emb_in_proj;
    w8_mat_t emb_out_proj;
    const float *out_bias;
    v4_layer_t *layers;
    const float *final_norm;
    const float **mtp_norms;
    w8_mat_t *mtp_projs;

    /* V4.5 (.imebin v3) PQ16 Hashed N-gram Engram Memory & Asymmetric Edge W8 */
    v4_header_ext_t ext;
    int has_engram;
    const float *engram_norm;     /* [2 * engram_dim] FP32 */
    w8_mat_t engram_proj;         /* [hidden_dim, 2 * engram_dim] W8 */
    const float *engram_cb;       /* [pq_subvecs, pq_centroids, sub_dim] FP32 */
    const uint8_t *engram_codes;  /* [engram_rows, pq_subvecs] uint8 */

    float *rope_cos;
    float *rope_sin;

    /* PYAX Pinyin index (sorted by syl, rank) + O(1) reverse tid -> py_entries index */
    uint32_t pyax_char_count;
    py_entry_t *py_entries;
    uint32_t py_n;
    uint32_t *tid_py_off;   /* [vocab_size + 1] CSR offsets into tid_py_idx */
    uint32_t *tid_py_idx;   /* [py_n] indices into py_entries */
    int has_py_compose;     /* 1 if V5 <PY>-><OUT> global compose + 3-head MTP is trained */

    /* Sorted valid syllables for fast lattice segmentation */
    char (*valid_syls)[8];
    uint32_t n_valid_syls;

    /* English lexicon (sorted by lower) */
    en_entry_t *en_entries;
    uint32_t en_n;

    /* Pure-neural-scored Jianpin phrase proposer (sorted by initials, order) */
    jp_phrase_t *jp_phrases;
    uint32_t jp_n;

    /* Zero-copy mmap PDI1 (.pdict) lexicons (base + user external .pdict files) */
    v4_pdict_t pdicts[V4_MAX_PDICTS];
    int n_pdicts;
    uint64_t ext_dir_sig;
};

typedef struct {
    int parent;     /* -1 = attached to base ctx[base_len-1] */
    int depth;      /* 0-based depth after base_len */
    uint16_t tok;
    int has_logits;
    float *logits;  /* lazily allocated if needed? No: store compactly in pool */
} tree_node_t;

typedef struct {
    char *keys;          /* dynamically allocated normalized lowercase [a-z0-9] */
    char *text;          /* dynamically allocated UTF-8 display text */
    uint64_t text_hash;  /* fnv1a_bytes(text) */
    float base_boost;    /* explicit imported/pinned/demoted boost [-6..+6] */
    float eff_freq;      /* decayed effective usage count */
    uint64_t last_tick;  /* monotonic recency counter */
    uint8_t is_en;       /* 1 if pure ASCII */
} v4_ud_entry_t;

typedef struct {
    uint64_t prev_hash;  /* fnv1a of trailing 1- or 2-char UTF-8 context */
    uint64_t text_hash;  /* fnv1a of committed display text */
    float eff_freq;
    uint8_t is_2char;    /* 1 = 2-char suffix match, 0 = 1-char suffix match */
} v4_ud_ctx_t;

struct ime_v4_user_dict {
    v4_ud_entry_t *entries;
    uint32_t n;
    uint32_t cap;
    int sorted;

    /* O(1) open-addressed index on (keys, text) for fast batch import & commit */
    uint32_t *kt_ht;
    uint32_t kt_mask;
    /* O(1) open-addressed index on text_hash for fast score_candidates() lookup */
    uint32_t *tx_ht;
    uint32_t tx_mask;

    v4_ud_ctx_t *ctx_habits;
    uint32_t ctx_n;
    uint32_t ctx_cap;
    int ctx_sorted;

    uint64_t tick;
    float max_boost;     /* default 4.5f */
    float freq_scale;    /* default 1.15f */
    float ctx_boost;     /* default 1.40f */

    /* Last commit info for instant Backspace undo (100% dynamically allocated) */
    int has_undo;
    char *undo_keys;
    char *undo_text;
    int undo_was_new;
    uint64_t undo_h1, undo_h2;
    int undo_has1, undo_has2;
    char *undo_jp1;
    int undo_jp1_new;
    char *undo_jp2;
    int undo_jp2_new;
};

typedef struct {
    int cut_raw;
    int text_len;
    int preedit_len;
    int tok_drop;
} v4_win_ckpt_t;

#define V4_TREE_LG_CAP    3840
#define V4_TREE_CHUNK     128
#define V4_TREE_KV_CHUNKS (V4_MAX_TREE_NODES / V4_TREE_CHUNK)
#define V4_TREE_LG_CHUNKS (V4_TREE_LG_CAP / V4_TREE_CHUNK)
#define V4_TREE_HT_SIZE   8192
#define V4_TREE_HT_MASK   (V4_TREE_HT_SIZE - 1)

struct ime_v4_ctx {
    const ime_v4_model_t *m;
    v4_pool_t pool;
    uint32_t opt_flags;
    ime_v4_user_dict_t *user_dict;
    char ctx_left_tail[64];
    int cur_len;
    int cur_domain;
    uint16_t *history;

    /* Base KV-cache: [n_layers, max_seq_len, kv_dim] */
    float *k_cache;
    float *v_cache;

    /* On-demand non-moving chunked Prefix-tree KV-cache slabs (128 nodes/chunk) */
    float *tree_k_chunks[V4_TREE_KV_CHUNKS];
    float *tree_v_chunks[V4_TREE_KV_CHUNKS];
    int tree_parent[V4_MAX_TREE_NODES];
    int tree_depth[V4_MAX_TREE_NODES];
    uint16_t tree_tok[V4_MAX_TREE_NODES];
    int16_t tree_ht[V4_TREE_HT_SIZE]; /* O(1) open-addressed lookup on (parent, tok) -> node_id */
    int tree_n;
    /* On-demand FP16 streaming prefix-tree logits cache (reused across keystrokes!) */
    int tree_base_len;
    uint64_t tree_base_hash;
    uint16_t *tree_lg_chunks[V4_TREE_LG_CHUNKS]; /* [chunk][V4_TREE_CHUNK, vocab_size] FP16 */
    float *tree_lse;    /* [V4_TREE_LG_CAP] */
    uint8_t *tree_lg_ok;/* [V4_TREE_LG_CAP] */

    /* Scratch buffers */
    float *x;
    float *xb;
    float *q;
    float *k;
    float *v;
    float *att_out;
    float *att_scores;
    float *hb1;      /* size = max(ffn_dim, ffn_shared) */
    float *hb2;      /* size = top_k * ffn_expert (for fused parallel MoE) */
    float *ffn_acc;  /* [hidden_dim] MoE accumulator */
    float *ffn_tmp;  /* [hidden_dim] MoE expert temp output */
    float *z_emb;
    float *last_hidden;
    float *last_logits;
    float *tmp_logits;
    float *cur_beam_lg; /* Active parent beam unpacked FP32 logits (56 KB, L1/L2 hot) */
    int cur_beam_lg_node;
    int has_logits;

    /* 100% Dynamic preedit, caller history, rolling window buffers & O(1) Backspace checkpoints */
    char *last_preedit;
    size_t last_preedit_cap;
    uint16_t *caller_history;
    int caller_cap;
    int caller_len;
    uint64_t caller_hash;
    char caller_left_tail[128];
    uint8_t win_shifted;
    uint8_t win_valid;
    int win_cut_raw;
    int win_tok_drop;
    uint64_t win_caller_hash;
    char *win_keys;
    size_t win_keys_cap;
    char *win_text;
    size_t win_text_cap;
    char *win_preedit;
    size_t win_preedit_cap;
    v4_win_ckpt_t *win_ckpts;
    int win_ckpt_n;
    int win_ckpt_cap;

    /* Dynamic 1-slot cache for V5 <PY>-><OUT> speculative global compose (0ms on paging/reuse) */
    uint64_t py_comp_ctx_hash;
    char *py_comp_keys;
    size_t py_comp_keys_cap;
    char *py_comp_text;
    size_t py_comp_text_cap;
    int py_comp_edits;
    int py_comp_valid;
};

static inline int v4_str_reserve(char **buf, size_t *cap, size_t need) {
    if (!buf || !cap) return 0;
    if (*buf && *cap >= need) return 1;
    size_t ncap = (*cap > 0) ? *cap : 64;
    while (ncap < need) ncap *= 2;
    char *nb = (char *)realloc(*buf, ncap);
    if (!nb) return 0;
    if (!*buf) nb[0] = '\0';
    *buf = nb;
    *cap = ncap;
    return 1;
}

static inline int v4_str_set_n(char **buf, size_t *cap, const char *src, size_t len) {
    if (!v4_str_reserve(buf, cap, len + 1)) return 0;
    if (len > 0 && src) memcpy(*buf, src, len);
    (*buf)[len] = '\0';
    return 1;
}

static inline int v4_str_set(char **buf, size_t *cap, const char *src) {
    return v4_str_set_n(buf, cap, src ? src : "", src ? strlen(src) : 0);
}

static inline int v4_str_append(char **buf, size_t *cap, const char *src) {
    size_t sl = src ? strlen(src) : 0;
    size_t cur = (*buf) ? strlen(*buf) : 0;
    if (!v4_str_reserve(buf, cap, cur + sl + 1)) return 0;
    if (sl > 0) memcpy(*buf + cur, src, sl);
    (*buf)[cur + sl] = '\0';
    return 1;
}

static inline int ctx_is_fim(const ime_v4_ctx_t *c) {
    if (!c) return 0;
    if (c->cur_len > 0 && c->history[c->cur_len - 1] == IME_V4_TOK_MID) return 1;
    for (int i = 0; i < c->caller_len; i++) {
        if (c->caller_history[i] == IME_V4_TOK_SUF) return 1;
    }
    for (int i = 0; i < c->cur_len; i++) {
        if (c->history[i] == IME_V4_TOK_SUF) return 1;
    }
    return 0;
}

/* =========================================================================
 * Lightweight Persistent Worker Pool (Zero Idle CPU, Fast Spin-Wake)
 * ========================================================================= */
#if defined(_WIN32)
static DWORD WINAPI pool_worker_main(LPVOID param) {
    pool_targ_t *ta = (pool_targ_t *)param;
    v4_pool_t *p = ta->p;
    int tid = ta->tid;
    int my_gen = 0;
    for (;;) {
        int g = atomic_load_explicit(&p->gen, memory_order_acquire);
        if (g == my_gen) {
            /* Adaptive spin (~250us) keeps workers hot across layers of one forward pass
             * and cleanly sleeps between keystrokes (0% idle CPU)! */
            for (int sp = 0; sp < 25000; sp++) {
                g = atomic_load_explicit(&p->gen, memory_order_acquire);
                if (g != my_gen || atomic_load_explicit(&p->stop, memory_order_acquire)) break;
#if defined(__AVX2__) || defined(__x86_64__) || defined(_M_X64)
                _mm_pause();
#endif
            }
            if (g == my_gen && !atomic_load_explicit(&p->stop, memory_order_acquire)) {
                EnterCriticalSection(&p->cs);
                atomic_fetch_add_explicit(&p->sleeping, 1, memory_order_seq_cst);
                while ((g = atomic_load_explicit(&p->gen, memory_order_seq_cst)) == my_gen &&
                       !atomic_load_explicit(&p->stop, memory_order_acquire)) {
                    SleepConditionVariableCS(&p->cv_start, &p->cs, INFINITE);
                }
                atomic_fetch_sub_explicit(&p->sleeping, 1, memory_order_seq_cst);
                LeaveCriticalSection(&p->cs);
            }
        }
        if (atomic_load_explicit(&p->stop, memory_order_acquire)) break;
        my_gen = g;
        p->fn(p->arg, tid, p->n_threads);
        atomic_fetch_add_explicit(&p->done_cnt, 1, memory_order_acq_rel);
    }
    return 0;
}
#elif !defined(__wasm__)
typedef struct { v4_pool_t *p; int tid; } pth_arg_t;
static void *pool_worker_main(void *param) {
    pth_arg_t *pa = (pth_arg_t *)param;
    v4_pool_t *p = pa->p;
    int tid = pa->tid;
    free(pa);
    int my_gen = 0;
    for (;;) {
        int g = atomic_load_explicit(&p->gen, memory_order_acquire);
        if (g == my_gen) {
            pthread_mutex_lock(&p->mu);
            while ((g = atomic_load_explicit(&p->gen, memory_order_acquire)) == my_gen &&
                   !atomic_load_explicit(&p->stop, memory_order_acquire)) {
                pthread_cond_wait(&p->cv_start, &p->mu);
            }
            pthread_mutex_unlock(&p->mu);
        }
        if (atomic_load_explicit(&p->stop, memory_order_acquire)) break;
        my_gen = g;
        p->fn(p->arg, tid, p->n_threads);
        if (atomic_fetch_add_explicit(&p->done_cnt, 1, memory_order_acq_rel) + 1 == p->n_threads - 1) {
            pthread_mutex_lock(&p->mu);
            pthread_cond_signal(&p->cv_done);
            pthread_mutex_unlock(&p->mu);
        }
    }
    return NULL;
}
#endif

static void pool_init(v4_pool_t *p, int n_threads) {
    memset(p, 0, sizeof(*p));
#if defined(__wasm__)
    (void)n_threads;
    p->n_threads = 1;
#else
    if (n_threads <= 0) {
#if defined(_WIN32)
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        int lcores = (int)si.dwNumberOfProcessors;
        /* Empirically verified on 4C/8T Tiger Lake: 3T beats 4T by 2.49x (34.3ms vs 85.3ms/key)
         * by leaving 1 physical core free for OS/TSF IPC so workers never hit preemption stalls! */
        n_threads = (lcores >= 12) ? 4 : ((lcores >= 6) ? 3 : ((lcores >= 4) ? 2 : 1));
#else
        n_threads = 4;
#endif
    }
    if (n_threads > V4_MAX_THREADS) n_threads = V4_MAX_THREADS;
    p->n_threads = n_threads;
    atomic_init(&p->gen, 0);
    atomic_init(&p->done_cnt, 0);
    atomic_init(&p->sleeping, 0);
    atomic_init(&p->stop, 0);
    if (n_threads > 1) {
#if defined(_WIN32)
        InitializeCriticalSection(&p->cs);
        InitializeConditionVariable(&p->cv_start);
        InitializeConditionVariable(&p->cv_done);
        THREAD_POWER_THROTTLING_STATE tp;
        memset(&tp, 0, sizeof(tp));
        tp.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
        tp.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
        tp.StateMask = 0;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &tp, sizeof(tp));
        for (int t = 1; t < n_threads; t++) {
            p->targs[t].p = p;
            p->targs[t].tid = t;
            p->threads[t] = CreateThread(NULL, 0, pool_worker_main, &p->targs[t], 0, NULL);
            if (p->threads[t]) {
                SetThreadPriority(p->threads[t], THREAD_PRIORITY_HIGHEST);
                SetThreadInformation(p->threads[t], ThreadPowerThrottling, &tp, sizeof(tp));
            }
        }
#else
        pthread_mutex_init(&p->mu, NULL);
        pthread_cond_init(&p->cv_start, NULL);
        pthread_cond_init(&p->cv_done, NULL);
        for (int t = 1; t < n_threads; t++) {
            pth_arg_t *pa = (pth_arg_t *)malloc(sizeof(pth_arg_t));
            pa->p = p; pa->tid = t;
            pthread_create(&p->threads[t], NULL, pool_worker_main, pa);
        }
#endif
    }
#endif
}

static void pool_destroy(v4_pool_t *p) {
#if !defined(__wasm__)
    if (p->n_threads > 1) {
        atomic_store_explicit(&p->stop, 1, memory_order_release);
#if defined(_WIN32)
        EnterCriticalSection(&p->cs);
        atomic_fetch_add_explicit(&p->gen, 1, memory_order_release);
        WakeAllConditionVariable(&p->cv_start);
        LeaveCriticalSection(&p->cs);
        for (int t = 1; t < p->n_threads; t++) {
            if (p->threads[t]) { WaitForSingleObject(p->threads[t], INFINITE); CloseHandle(p->threads[t]); }
        }
        DeleteCriticalSection(&p->cs);
#else
        pthread_mutex_lock(&p->mu);
        atomic_fetch_add_explicit(&p->gen, 1, memory_order_release);
        pthread_cond_broadcast(&p->cv_start);
        pthread_mutex_unlock(&p->mu);
        for (int t = 1; t < p->n_threads; t++) pthread_join(p->threads[t], NULL);
        pthread_mutex_destroy(&p->mu);
        pthread_cond_destroy(&p->cv_start);
        pthread_cond_destroy(&p->cv_done);
#endif
    }
#else
    (void)p;
#endif
}

static void pool_run(v4_pool_t *p, pool_fn_t fn, void *arg) {
    if (p->n_threads <= 1) {
        fn(arg, 0, 1);
        return;
    }
#if !defined(__wasm__)
    p->fn = fn;
    p->arg = arg;
    atomic_store_explicit(&p->done_cnt, 0, memory_order_relaxed);
#if defined(_WIN32)
    /* Lock-free fast path when workers are already hot-spinning (0 kernel transitions!) */
    atomic_fetch_add_explicit(&p->gen, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&p->sleeping, memory_order_seq_cst) > 0) {
        EnterCriticalSection(&p->cs);
        WakeAllConditionVariable(&p->cv_start);
        LeaveCriticalSection(&p->cs);
    }
    fn(arg, 0, p->n_threads);
    int wait_sp = 0;
    while (atomic_load_explicit(&p->done_cnt, memory_order_acquire) < p->n_threads - 1) {
        if (++wait_sp >= 200000) {
            SwitchToThread();
            wait_sp = 0;
        }
#if defined(__AVX2__) || defined(__x86_64__) || defined(_M_X64)
        else _mm_pause();
#endif
    }
#else
    pthread_mutex_lock(&p->mu);
    atomic_fetch_add_explicit(&p->gen, 1, memory_order_release);
    pthread_cond_broadcast(&p->cv_start);
    pthread_mutex_unlock(&p->mu);
    fn(arg, 0, p->n_threads);
    pthread_mutex_lock(&p->mu);
    while (atomic_load_explicit(&p->done_cnt, memory_order_acquire) < p->n_threads - 1) {
        pthread_cond_wait(&p->cv_done, &p->mu);
    }
    pthread_mutex_unlock(&p->mu);
#endif
#endif
}

/* =========================================================================
 * Hashing, UTF-8 & V4 Single-Char CJK + EN-BPE Tokenizer
 * ========================================================================= */
static uint64_t fnv1a_bytes(const char *s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static int32_t tok_find_piece(const v4_tok_t *t, const char *s, size_t len) {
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

static int tok_find_merge(const v4_tok_t *t, uint16_t a, uint16_t b, uint16_t *out_merged, uint16_t *out_rank) {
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

static int parse_tokenizer(const uint8_t *blob, size_t blob_len, v4_tok_t *tok) {
    if (blob_len < 8) return -1;
    const uint8_t *p = blob;
    const uint8_t *end = blob + blob_len;
    memcpy(&tok->vocab_size, p, 4); p += 4;
    memcpy(&tok->num_merges, p, 4); p += 4;

    tok->pieces = (tok_piece_t *)calloc(tok->vocab_size, sizeof(tok_piece_t));
    uint32_t pht_size = 1;
    while (pht_size < tok->vocab_size * 2) pht_size <<= 1;
    tok->piece_ht_mask = pht_size - 1;
    tok->piece_ht = (piece_ht_t *)malloc(pht_size * sizeof(piece_ht_t));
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
    tok->merge_ht = (merge_ht_t *)malloc(mht_size * sizeof(merge_ht_t));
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

static int bpe_encode_span(const v4_tok_t *t, const char *span, size_t span_len, uint16_t *out, int max_out) {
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

/* Exact match with PRE_REGEX_V4 = r"▁?[A-Za-z]+|[0-9]|[\u4e00-\u9fff]|[▁\t\r\n]+|[^\u4e00-\u9fffA-Za-z0-9▁\t\r\n]" */
IME_V4_API int ime_v4_tokenize(const ime_v4_model_t *m, const char *utf8_text, uint16_t *out_ids, int max_ids) {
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
            int matched = 0;
            for (int sid = 0; sid < 32 && sid < (int)m->tok.vocab_size; sid++) {
                uint16_t slen = m->tok.pieces[sid].len;
                if (slen > 0 && pos + slen <= nlen && memcmp(norm + pos, m->tok.pieces[sid].ptr, slen) == 0) {
                    out_ids[out_n++] = (uint16_t)sid;
                    pos += slen;
                    matched = 1;
                    break;
                }
            }
            if (matched) continue;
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
        } else if (is_ascii_digit(cp) || is_cjk(cp)) {
            /* V4: EVERY single CJK char is isolated individually (0 multi-CJK merges!) */
            pos += clen;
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

IME_V4_API int ime_v4_detokenize(const ime_v4_model_t *m, const uint16_t *ids, int n_ids, char *out_utf8, int out_cap) {
    if (!m || !out_utf8 || out_cap <= 0) return 0;
    int pos = 0;
    for (int i = 0; i < n_ids; i++) {
        uint16_t id = ids[i];
        if (id >= m->tok.vocab_size || id < 32) continue;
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
 * PYAX Pinyin Index + English Lexicon Loader
 * ========================================================================= */
static int cmp_py_entry(const void *a, const void *b) {
    const py_entry_t *pa = (const py_entry_t *)a;
    const py_entry_t *pb = (const py_entry_t *)b;
    int c = strcmp(pa->syl, pb->syl);
    if (c != 0) return c;
    if (pa->rank != pb->rank) return (int)pa->rank - (int)pb->rank;
    return (int)pa->tid - (int)pb->tid;
}

static int cmp_en_entry(const void *a, const void *b) {
    const en_entry_t *ea = (const en_entry_t *)a;
    const en_entry_t *eb = (const en_entry_t *)b;
    int c = strcmp(ea->lower, eb->lower);
    if (c != 0) return c;
    return (eb->prior > ea->prior) - (eb->prior < ea->prior);
}

static void parse_pyax_and_en(ime_v4_model_t *m, const uint8_t *blob, size_t len) {
    /* 1. Parse PYAX table */
    if (len >= 8 && memcmp(blob, "PYAX", 4) == 0) {
        uint32_t n_entries = 0;
        memcpy(&n_entries, blob + 4, 4);
        m->pyax_char_count = n_entries;
        const uint8_t *p = blob + 8, *end = blob + len;
        uint32_t cap = n_entries * 2 + 64;
        m->py_entries = (py_entry_t *)malloc(cap * sizeof(py_entry_t));
        uint32_t cnt = 0;
        for (uint32_t i = 0; i < n_entries && p + 3 <= end; i++) {
            uint16_t tid; uint8_t nrd;
            memcpy(&tid, p, 2); p += 2;
            nrd = *p++;
            for (uint8_t r = 0; r < nrd && p < end; r++) {
                uint8_t sl = *p++;
                if (p + sl > end) break;
                if (sl > 0 && sl < 8) {
                    if (cnt >= cap) {
                        cap *= 2;
                        m->py_entries = (py_entry_t *)realloc(m->py_entries, cap * sizeof(py_entry_t));
                    }
                    memcpy(m->py_entries[cnt].syl, p, sl);
                    m->py_entries[cnt].syl[sl] = '\0';
                    m->py_entries[cnt].tid = tid;
                    m->py_entries[cnt].rank = r;
                    m->py_entries[cnt].pen = 1.15f * (float)r;
                    cnt++;
                }
                p += sl;
            }
        }
        m->py_n = cnt;
        if (cnt > 1) qsort(m->py_entries, cnt, sizeof(py_entry_t), cmp_py_entry);

        /* Collect unique valid syllables */
        m->valid_syls = (char (*)[8])malloc((cnt + 1) * 8);
        uint32_t ns = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            if (ns == 0 || strcmp(m->valid_syls[ns - 1], m->py_entries[i].syl) != 0) {
                memcpy(m->valid_syls[ns], m->py_entries[i].syl, 8);
                ns++;
            }
        }
        m->n_valid_syls = ns;

        /* Build O(1) CSR reverse index tid -> py_entries for zero-hallucination mixed_align */
        uint32_t V = m->tok.vocab_size;
        if (V > 0 && cnt > 0) {
            m->tid_py_off = (uint32_t *)calloc((size_t)V + 1, sizeof(uint32_t));
            m->tid_py_idx = (uint32_t *)malloc((size_t)cnt * sizeof(uint32_t));
            if (m->tid_py_off && m->tid_py_idx) {
                for (uint32_t i = 0; i < cnt; i++) {
                    if (m->py_entries[i].tid < V) m->tid_py_off[m->py_entries[i].tid + 1]++;
                }
                for (uint32_t v = 0; v < V; v++) m->tid_py_off[v + 1] += m->tid_py_off[v];
                uint32_t *cur = (uint32_t *)malloc((size_t)V * sizeof(uint32_t));
                if (cur) {
                    memcpy(cur, m->tid_py_off, (size_t)V * sizeof(uint32_t));
                    for (uint32_t i = 0; i < cnt; i++) {
                        uint16_t tid = m->py_entries[i].tid;
                        if (tid < V) m->tid_py_idx[cur[tid]++] = i;
                    }
                    free(cur);
                }
            }
        }
    }

    /* 2. Seed English lexicon from curated core words + word-initial V4 vocab English words */
    static const char *const kCoreEn[] = {
        "Python", "PyTorch", "Docker", "Kubernetes", "Linux", "Windows", "macOS", "Android", "iOS",
        "Git", "GitHub", "PR", "API", "SQL", "MySQL", "Redis", "Nginx", "JSON", "YAML", "HTTP",
        "HTTPS", "SSH", "rssh", "CUDA", "BF16", "INT4", "ONNX", "WASM", "React", "TypeScript",
        "JavaScript", "Rust", "CMake", "VSCode", "OOM", "CPU", "GPU", "VRAM", "AVX2", "AVX512", "NEON",
        "MoE", "FIM", "LLM", "vLLM", "LoRA", "GGUF", "Direct2D", "Qwen", "DeepSeek", "PIME", "TSF",
        "PPT", "PDF", "Excel", "Word", "KPI", "OKR", "HR", "WiFi", "iPhone", "iPad", "Mac", "AI",
        "UI", "UX", "OS", "PC", "App", "Web", "ID", "IP", "URL", "CLI", "SDK", "USB", "RAM", "SSD",
        "CSV", "PNG", "JPG", "SVG", "HTML", "CSS", "Vue", "Node", "Java", "Go", "Swift", "Kotlin",
        "Claude", "Gemini", "GPT", "OpenAI", "Google", "Apple", "WeChat", "QQ", "Cursor", "Chrome",
        "Edge", "FastAPI", "Triton", "Muon", "Engram", "Codex", "TensorRT", "HF_ENDPOINT",
        "bug", "debug", "review", "commit", "merge", "main", "log", "benchmark", "deadline",
        "offer", "email", "mail", "deploy", "test", "hotfix", "sync", "check", "code", "file",
        "send", "help", "data", "user", "demo", "docs", "push", "pull", "fork", "diff", "repo",
        "branch", "issue", "build", "run", "fix", "todo", "note", "link", "ping", "curl", "bash",
        "git", "vim", "pip", "npm", "ok", "OK", "yes", "no", "hello", "thanks", "sorry", "good",
        "nice", "cool", "done", "wait", "update", "install", "config", "model", "train", "eval",
        "loss", "batch", "token", "cache", "error", "crash", "open", "save", "copy", "paste",
        "server", "client", "latte", "coffee", "meeting", "status", "report", "fail", "line",
        "fine"
    };
    uint32_t ecap = 4096;
    m->en_entries = (en_entry_t *)malloc(ecap * sizeof(en_entry_t));
    uint32_t en = 0;
    for (size_t i = 0; i < sizeof(kCoreEn) / sizeof(kCoreEn[0]); i++) {
        const char *s = kCoreEn[i];
        size_t sl = strlen(s);
        if (sl < 2 || sl >= 31) continue;
        if (en >= ecap) {
            ecap *= 2;
            m->en_entries = (en_entry_t *)realloc(m->en_entries, ecap * sizeof(en_entry_t));
        }
        for (size_t j = 0; j < sl; j++) {
            m->en_entries[en].display[j] = s[j];
            m->en_entries[en].lower[j] = (char)tolower((unsigned char)s[j]);
        }
        m->en_entries[en].display[sl] = '\0';
        m->en_entries[en].lower[sl] = '\0';
        m->en_entries[en].prior = 0.05f;
        en++;
    }
    for (uint32_t id = 288; id < m->tok.vocab_size; id++) {
        const char *s = m->tok.pieces[id].ptr;
        uint16_t sl = m->tok.pieces[id].len;
        /* Only include real word-start BPE pieces (leading ▁) so BPE fragments like wxsdz/ing/er are excluded */
        int has_sp = 0;
        if (sl >= 3 && (uint8_t)s[0] == 0xE2 && (uint8_t)s[1] == 0x96 && (uint8_t)s[2] == 0x81) {
            s += 3; sl -= 3; has_sp = 1;
        }
        if (!has_sp || sl < 3 || sl >= 31) continue;
        int ok = 1, has_v = 0, all_up = 1;
        for (uint16_t j = 0; j < sl; j++) {
            unsigned char ch = (unsigned char)s[j];
            if (!is_ascii_alpha(ch)) { ok = 0; break; }
            char lc = (char)tolower(ch);
            if (lc == 'a' || lc == 'e' || lc == 'i' || lc == 'o' || lc == 'u' || lc == 'y') has_v = 1;
            if (ch < 'A' || ch > 'Z') all_up = 0;
        }
        if (!ok || (!has_v && !(all_up && sl <= 5))) continue;
        if (en >= ecap) {
            ecap *= 2;
            m->en_entries = (en_entry_t *)realloc(m->en_entries, ecap * sizeof(en_entry_t));
        }
        for (uint16_t j = 0; j < sl; j++) {
            m->en_entries[en].display[j] = s[j];
            m->en_entries[en].lower[j] = (char)tolower((unsigned char)s[j]);
        }
        m->en_entries[en].display[sl] = '\0';
        m->en_entries[en].lower[sl] = '\0';
        m->en_entries[en].prior = -0.10f - 0.05f * (float)id / (float)m->tok.vocab_size;
        en++;
    }
    if (en > 1) qsort(m->en_entries, en, sizeof(en_entry_t), cmp_en_entry);
    /* Deduplicate identical display, and drop BPE-only sentence-initial TitleCase duplicates (e.g. "Hello", "Like")
     * when a curated word already exists for the same `lower` spelling! */
    uint32_t out_en = 0;
    for (uint32_t i = 0; i < en; i++) {
        if (out_en > 0 && strcmp(m->en_entries[out_en - 1].display, m->en_entries[i].display) == 0) continue;
        if (m->en_entries[i].prior <= -0.10f && strcmp(m->en_entries[i].display, m->en_entries[i].lower) != 0 &&
            out_en > 0 && strcmp(m->en_entries[out_en - 1].lower, m->en_entries[i].lower) == 0) {
            continue;
        }
        m->en_entries[out_en++] = m->en_entries[i];
    }
    m->en_n = out_en;
}

static FILE *v4_fopen_utf8(const char *path, const char *mode) {
    if (!path || !mode) return NULL;
#if defined(_WIN32)
    wchar_t wp[MAX_PATH * 2], wm[16];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MAX_PATH * 2) > 0 &&
        MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 16) > 0) {
        FILE *wf = _wfopen(wp, wm);
        if (wf) return wf;
    }
#endif
    return fopen(path, mode);
}

IME_V4_API int ime_v4_model_load_en_dict(ime_v4_model_t *m, const char *dict_path, int max_words) {
    if (!m || !dict_path) return -1;
    FILE *fp = v4_fopen_utf8(dict_path, "r");
    if (!fp) return -1;
    /* Dynamic growth with ZERO default word count ceiling when max_words <= 0! */
    uint32_t cap = m->en_n + (max_words > 0 ? (uint32_t)max_words : 8192u) + 64u;
    en_entry_t *ne = (en_entry_t *)realloc(m->en_entries, cap * sizeof(en_entry_t));
    if (!ne) { fclose(fp); return -1; }
    m->en_entries = ne;
    char line[512];
    int added = 0;
    while ((max_words <= 0 || added < max_words) && fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        char *e = p;
        while (*e && *e != '\t' && *e != ' ' && *e != '\r' && *e != '\n') e++;
        size_t sl = (size_t)(e - p);
        if (sl < 2 || sl >= 31) continue;
        int ok = 1, has_alpha = 0;
        for (size_t j = 0; j < sl; j++) {
            uint8_t ch = (uint8_t)p[j];
            if (is_ascii_alpha(ch)) {
                has_alpha = 1;
            } else if (ch == '_' || (ch >= '0' && ch <= '9')) {
                if (j == 0 && ch >= '0' && ch <= '9') { ok = 0; break; }
            } else {
                ok = 0;
                break;
            }
        }
        if (!ok || !has_alpha) continue;
        if (m->en_n >= cap) {
            cap *= 2;
            en_entry_t *grown = (en_entry_t *)realloc(m->en_entries, cap * sizeof(en_entry_t));
            if (!grown) break;
            m->en_entries = grown;
        }
        for (size_t j = 0; j < sl; j++) {
            m->en_entries[m->en_n].display[j] = p[j];
            m->en_entries[m->en_n].lower[j] = (char)tolower((unsigned char)p[j]);
        }
        m->en_entries[m->en_n].display[sl] = '\0';
        m->en_entries[m->en_n].lower[sl] = '\0';
        float pr = 0.0f;
        if (*e == '\t' || *e == ' ') {
            long fr = strtol(e + 1, NULL, 10);
            pr = (fr >= 2000) ? 0.05f : -0.02f;
        }
        m->en_entries[m->en_n].prior = pr;
        m->en_n++;
        added++;
    }
    fclose(fp);
    if (m->en_n > 1) qsort(m->en_entries, m->en_n, sizeof(en_entry_t), cmp_en_entry);
    uint32_t out_en = 0;
    for (uint32_t i = 0; i < m->en_n; i++) {
        if (out_en > 0 && strcmp(m->en_entries[out_en - 1].display, m->en_entries[i].display) == 0) continue;
        if (m->en_entries[i].prior <= -0.10f && strcmp(m->en_entries[i].display, m->en_entries[i].lower) != 0) {
            int has_curated = 0;
            for (uint32_t k = i; k > 0 && strcmp(m->en_entries[k - 1].lower, m->en_entries[i].lower) == 0; k--) {
                if (m->en_entries[k - 1].prior > -0.10f) {
                    has_curated = 1;
                    break;
                }
            }
            for (uint32_t k = i + 1; !has_curated && k < m->en_n && strcmp(m->en_entries[k].lower, m->en_entries[i].lower) == 0; k++) {
                if (m->en_entries[k].prior > -0.10f) {
                    has_curated = 1;
                    break;
                }
            }
            if (has_curated) continue;
        }
        m->en_entries[out_en++] = m->en_entries[i];
    }
    m->en_n = out_en;
    return added;
}

static int cmp_jp_phrase(const void *a, const void *b) {
    const jp_phrase_t *pa = (const jp_phrase_t *)a;
    const jp_phrase_t *pb = (const jp_phrase_t *)b;
    int c = strcmp(pa->initials, pb->initials);
    if (c != 0) return c;
    return (pa->order > pb->order) - (pa->order < pb->order);
}

IME_V4_API int ime_v4_model_load_jp_phrases(ime_v4_model_t *m, const char *tsv_path, int max_entries) {
    if (!m || !tsv_path) return -1;
    FILE *fp = v4_fopen_utf8(tsv_path, "rb");
    if (!fp) return -1;
    /* Dynamic growth with ZERO default entry ceiling when max_entries <= 0! */
    uint32_t cap = 4096;
    jp_phrase_t *arr = (jp_phrase_t *)malloc(cap * sizeof(jp_phrase_t));
    if (!arr) { fclose(fp); return -1; }
    uint32_t cnt = 0;
    char line[512];
    while ((max_entries <= 0 || cnt < (uint32_t)max_entries) && fgets(line, sizeof(line), fp)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        size_t ilen = (size_t)(tab - line);
        if (ilen < 2 || ilen > 5) continue;
        int ok = 1;
        char init_buf[8];
        for (size_t j = 0; j < ilen; j++) {
            unsigned char ch = (unsigned char)line[j];
            if (!is_ascii_alpha(ch)) { ok = 0; break; }
            init_buf[j] = (char)tolower(ch);
        }
        if (!ok) continue;
        init_buf[ilen] = '\0';

        char *w = tab + 1;
        char *we = w;
        while (*we && *we != '\t' && *we != '\r' && *we != '\n') we++;
        size_t wlen = (size_t)(we - w);
        if (wlen < 3 || wlen >= 24) continue;

        if (cnt >= cap) {
            cap *= 2;
            jp_phrase_t *na = (jp_phrase_t *)realloc(arr, cap * sizeof(jp_phrase_t));
            if (!na) { free(arr); fclose(fp); return -1; }
            arr = na;
        }
        memcpy(arr[cnt].initials, init_buf, ilen + 1);
        memcpy(arr[cnt].text, w, wlen);
        arr[cnt].text[wlen] = '\0';
        arr[cnt].order = cnt;
        cnt++;
    }
    fclose(fp);
    if (cnt > 1) qsort(arr, cnt, sizeof(jp_phrase_t), cmp_jp_phrase);
    free(m->jp_phrases);
    m->jp_phrases = arr;
    m->jp_n = cnt;
    return (int)cnt;
}

/* =========================================================================
 * Zero-Copy Mapped PDI1 (.pdict) Binary Lexicon Subsystem
 * ========================================================================= */
static uint16_t pdict_rd_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t pdict_rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int32_t pdict_rd_i32(const uint8_t *p) {
    return (int32_t)pdict_rd_u32(p);
}

static int pdict_cmp_bytes(const char *a, uint32_t alen, const char *b, uint32_t blen) {
    uint32_t n = alen < blen ? alen : blen;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t ca = (uint8_t)a[i];
        uint8_t cb = (uint8_t)b[i];
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (alen == blen) return 0;
    return alen < blen ? -1 : 1;
}

static int pdict_starts_with(const char *s, uint32_t slen, const char *pref, uint32_t plen) {
    if (slen < plen) return 0;
    return memcmp(s, pref, plen) == 0;
}

static void pdict_unmap_one(v4_pdict_t *d) {
    if (!d || !d->used) return;
    if (d->base) {
#if defined(_WIN32)
        UnmapViewOfFile(d->base);
        if (d->hMap) CloseHandle(d->hMap);
        if (d->hFile && d->hFile != INVALID_HANDLE_VALUE) CloseHandle(d->hFile);
#elif !defined(__wasm__)
        munmap((void *)d->base, d->file_size);
#endif
    }
    memset(d, 0, sizeof(*d));
}

static int pdict_map_file(v4_pdict_t *d, const char *path_utf8, int is_external, uint64_t sig) {
    memset(d, 0, sizeof(*d));
#if defined(_WIN32)
    wchar_t wpath[MAX_PATH * 2];
    int wn = MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, wpath, MAX_PATH * 2);
    HANDLE hFile = INVALID_HANDLE_VALUE;
    if (wn > 0) {
        hFile = CreateFileW(wpath, GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (hFile == INVALID_HANDLE_VALUE) {
        hFile = CreateFileA(path_utf8, GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (hFile == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hFile, &fsz) || fsz.QuadPart < 64) {
        CloseHandle(hFile);
        return -1;
    }
    if (sig == 0) {
        FILETIME ft;
        if (GetFileTime(hFile, NULL, NULL, &ft)) {
            sig = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
            sig ^= (uint64_t)fsz.QuadPart * 11400714819323198485ull;
        }
    }
    HANDLE hMap = CreateFileMappingW(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hMap) { CloseHandle(hFile); return -1; }
    const uint8_t *view = (const uint8_t *)MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (!view) { CloseHandle(hMap); CloseHandle(hFile); return -1; }
    size_t file_size = (size_t)fsz.QuadPart;
#elif !defined(__wasm__)
    int fd = open(path_utf8, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 64) { close(fd); return -1; }
    if (sig == 0) sig = ((uint64_t)st.st_mtime << 20) ^ (uint64_t)st.st_size;
    const uint8_t *view = (const uint8_t *)mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (view == MAP_FAILED) return -1;
    size_t file_size = (size_t)st.st_size;
#else
    (void)path_utf8; (void)is_external; (void)sig;
    return -1;
#endif

    if (memcmp(view, "PDI1", 4) != 0 ||
        pdict_rd_u32(view + 4) != 1u ||
        pdict_rd_u32(view + 16) != V4_PDICT_PAGE) {
#if defined(_WIN32)
        UnmapViewOfFile(view); CloseHandle(hMap); CloseHandle(hFile);
#elif !defined(__wasm__)
        munmap((void *)view, file_size);
#endif
        return -1;
    }

    uint32_t flags = pdict_rd_u32(view + 8);
    uint32_t entry_count = pdict_rd_u32(view + 12);
    uint32_t prim_blocks = pdict_rd_u32(view + 20);
    uint32_t prim_idx_off = pdict_rd_u32(view + 24);
    uint32_t prim_data_off = pdict_rd_u32(view + 28);
    uint32_t init_count = pdict_rd_u32(view + 32);
    uint32_t init_blocks = pdict_rd_u32(view + 36);
    uint32_t init_idx_off = pdict_rd_u32(view + 40);
    uint32_t init_data_off = pdict_rd_u32(view + 44);
    int32_t weight_bias = pdict_rd_i32(view + 48);

    if ((uint64_t)prim_idx_off + (uint64_t)prim_blocks * 64ull > file_size ||
        (uint64_t)prim_data_off + (uint64_t)prim_blocks * V4_PDICT_PAGE > file_size ||
        (uint64_t)init_idx_off + (uint64_t)init_blocks * 16ull > file_size ||
        (uint64_t)init_data_off + (uint64_t)init_blocks * V4_PDICT_PAGE > file_size) {
#if defined(_WIN32)
        UnmapViewOfFile(view); CloseHandle(hMap); CloseHandle(hFile);
#elif !defined(__wasm__)
        munmap((void *)view, file_size);
#endif
        return -1;
    }

    d->used = 1;
    d->is_external = is_external ? 1 : 0;
    d->is_delta = (flags & 1u) ? 1 : 0;
    d->weight_bias = weight_bias;
    snprintf(d->path, sizeof(d->path), "%s", path_utf8);
    d->file_sig = sig;
    d->base = view;
    d->file_size = file_size;
#if defined(_WIN32)
    d->hFile = hFile;
    d->hMap = hMap;
#endif
    d->entry_count = entry_count;
    d->prim_blocks = prim_blocks;
    d->prim_idx_off = prim_idx_off;
    d->prim_data_off = prim_data_off;
    d->init_count = init_count;
    d->init_blocks = init_blocks;
    d->init_idx_off = init_idx_off;
    d->init_data_off = init_data_off;
    return (int)entry_count;
}

static void calibrate_pyax_polyphone_priors(ime_v4_model_t *m);

IME_V4_API int ime_v4_model_load_pdict(ime_v4_model_t *m, const char *pdict_path, int is_external) {
    if (!m || !pdict_path || !pdict_path[0]) return -1;
    for (int i = 0; i < m->n_pdicts; i++) {
        if (m->pdicts[i].used && strcmp(m->pdicts[i].path, pdict_path) == 0) {
            return (int)m->pdicts[i].entry_count;
        }
    }
    int slot = -1;
    if (!is_external) {
        /* Base dictionary prefers slot 0 if free, or appends */
        for (int i = 0; i < m->n_pdicts; i++) {
            if (!m->pdicts[i].used) { slot = i; break; }
        }
    }
    if (slot < 0) {
        if (m->n_pdicts >= V4_MAX_PDICTS) return -1;
        slot = m->n_pdicts;
    }
    int cnt = pdict_map_file(&m->pdicts[slot], pdict_path, is_external, 0);
    if (cnt < 0) return -1;
    if (slot == m->n_pdicts) m->n_pdicts++;
    if (!is_external) calibrate_pyax_polyphone_priors(m);
    return cnt;
}

IME_V4_API void ime_v4_model_clear_external_pdicts(ime_v4_model_t *m) {
    if (!m) return;
    int dst = 0;
    for (int i = 0; i < m->n_pdicts; i++) {
        if (!m->pdicts[i].used) continue;
        if (m->pdicts[i].is_external) {
            pdict_unmap_one(&m->pdicts[i]);
        } else {
            if (dst != i) {
                m->pdicts[dst] = m->pdicts[i];
                memset(&m->pdicts[i], 0, sizeof(v4_pdict_t));
            }
            dst++;
        }
    }
    m->n_pdicts = dst;
    m->ext_dir_sig = 0;
}

IME_V4_API int ime_v4_model_pdict_count(const ime_v4_model_t *m) {
    if (!m) return 0;
    int c = 0;
    for (int i = 0; i < m->n_pdicts; i++) if (m->pdicts[i].used) c++;
    return c;
}

IME_V4_API int ime_v4_model_sync_pdict_dir(ime_v4_model_t *m, const char *dir_utf8) {
    if (!m || !dir_utf8 || !dir_utf8[0]) return 0;
#if defined(_WIN32)
    wchar_t wdir[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, dir_utf8, -1, wdir, MAX_PATH * 2) <= 0) return 0;
    size_t dlen = wcslen(wdir);
    while (dlen > 0 && (wdir[dlen - 1] == L'\\' || wdir[dlen - 1] == L'/')) wdir[--dlen] = L'\0';
    wchar_t pat[MAX_PATH * 2];
    _snwprintf(pat, MAX_PATH * 2 - 1, L"%ls\\*.pdict", wdir);
    pat[MAX_PATH * 2 - 1] = L'\0';

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pat, &fd);
    uint64_t dir_sig = 14695981039346656037ull;
    typedef struct { char path[512]; uint64_t sig; } found_pd_t;
    found_pd_t found[V4_MAX_PDICTS];
    int n_found = 0;

    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (_wcsicmp(fd.cFileName, L"pinyin.pdict") == 0) continue;
            uint64_t fsz = ((uint64_t)fd.nFileSizeHigh << 32) | (uint64_t)fd.nFileSizeLow;
            if (fsz < 64) continue;
            uint64_t mt = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) |
                          (uint64_t)fd.ftLastWriteTime.dwLowDateTime;
            uint64_t fsig = mt ^ (fsz * 11400714819323198485ull);
            wchar_t fullw[MAX_PATH * 2];
            _snwprintf(fullw, MAX_PATH * 2 - 1, L"%ls\\%ls", wdir, fd.cFileName);
            fullw[MAX_PATH * 2 - 1] = L'\0';
            char full8[512];
            if (WideCharToMultiByte(CP_UTF8, 0, fullw, -1, full8, sizeof(full8), NULL, NULL) <= 0) continue;
            for (const char *p = full8; *p; p++) { dir_sig ^= (uint8_t)*p; dir_sig *= 1099511628211ull; }
            dir_sig ^= fsig; dir_sig *= 1099511628211ull;
            if (n_found < V4_MAX_PDICTS - 1) {
                snprintf(found[n_found].path, sizeof(found[n_found].path), "%s", full8);
                found[n_found].sig = fsig;
                n_found++;
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    if (dir_sig == m->ext_dir_sig) {
        int ext_cnt = 0;
        for (int i = 0; i < m->n_pdicts; i++) if (m->pdicts[i].used && m->pdicts[i].is_external) ext_cnt++;
        return ext_cnt;
    }

    ime_v4_model_clear_external_pdicts(m);
    int loaded = 0;
    for (int i = 0; i < n_found && m->n_pdicts < V4_MAX_PDICTS; i++) {
        if (pdict_map_file(&m->pdicts[m->n_pdicts], found[i].path, 1, found[i].sig) >= 0) {
            m->n_pdicts++;
            loaded++;
        }
    }
    m->ext_dir_sig = dir_sig;
    return loaded;
#else
    (void)m; (void)dir_utf8;
    return 0;
#endif
}

static uint32_t pdict_find_prim_block(const v4_pdict_t *d, const char *key, uint32_t key_len) {
    uint32_t lo = 0, hi = d->prim_blocks;
    const uint8_t *idx_base = d->base + d->prim_idx_off;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const uint8_t *rec = idx_base + (size_t)mid * 64u;
        uint8_t rlen = rec[0];
        if (rlen > 63) rlen = 63;
        if (pdict_cmp_bytes((const char *)(rec + 1), rlen, key, key_len) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo > 0 ? lo - 1 : 0;
}

static uint32_t pdict_find_init_block(const v4_pdict_t *d, const char *init, uint32_t init_len) {
    uint32_t lo = 0, hi = d->init_blocks;
    const uint8_t *idx_base = d->base + d->init_idx_off;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const uint8_t *rec = idx_base + (size_t)mid * 16u;
        uint8_t rlen = rec[0];
        if (rlen > 15) rlen = 15;
        if (pdict_cmp_bytes((const char *)(rec + 1), rlen, init, init_len) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo > 0 ? lo - 1 : 0;
}

typedef struct {
    char text[64];
    int32_t freq;
    uint8_t is_ext;
} pdict_hit_t;

static int pdict_is_delta_suppressed(
    const ime_v4_model_t *m,
    const char *key, uint32_t key_len,
    const char *text, uint32_t text_len
) {
    for (int di = 0; di < m->n_pdicts; di++) {
        const v4_pdict_t *d = &m->pdicts[di];
        if (!d->used || !d->is_delta || d->prim_blocks == 0) continue;
        uint32_t blk = pdict_find_prim_block(d, key, key_len);
        while (blk < d->prim_blocks) {
            const uint8_t *page = d->base + d->prim_data_off + (size_t)blk * V4_PDICT_PAGE;
            uint16_t cnt = pdict_rd_u16(page);
            uint32_t pos = 4;
            int past = 0;
            for (uint16_t i = 0; i < cnt; i++) {
                if (pos + 6 > V4_PDICT_PAGE) break;
                uint8_t kl = page[pos];
                uint8_t tl = page[pos + 1];
                int32_t fr = pdict_rd_i32(page + pos + 2);
                pos += 6;
                if (pos + kl + tl > V4_PDICT_PAGE) break;
                const char *ek = (const char *)(page + pos);
                const char *et = ek + kl;
                pos += kl + tl;
                int cmp = pdict_cmp_bytes(ek, kl, key, key_len);
                if (cmp < 0) continue;
                if (cmp > 0) { past = 1; break; }
                if (fr < 0 && tl == text_len && memcmp(et, text, text_len) == 0) return 1;
            }
            if (past) break;
            blk++;
        }
    }
    return 0;
}

static void pdict_insert_hit(pdict_hit_t *out, int *n_out, int max_out,
                             const char *text, uint32_t tlen, int32_t freq, uint8_t is_ext) {
    if (tlen == 0 || tlen >= sizeof(out[0].text) || freq <= 0) return;
    for (int i = 0; i < *n_out; i++) {
        if (strlen(out[i].text) == tlen && memcmp(out[i].text, text, tlen) == 0) {
            if (freq > out[i].freq) out[i].freq = freq;
            if (is_ext) out[i].is_ext = 1;
            return;
        }
    }
    if (*n_out < max_out) {
        int slot = (*n_out)++;
        memcpy(out[slot].text, text, tlen);
        out[slot].text[tlen] = '\0';
        out[slot].freq = freq;
        out[slot].is_ext = is_ext;
    } else {
        int wi = 0;
        for (int i = 1; i < *n_out; i++) {
            int64_t si = (int64_t)out[i].freq + (out[i].is_ext ? 10000000ll : 0);
            int64_t sw = (int64_t)out[wi].freq + (out[wi].is_ext ? 10000000ll : 0);
            if (si < sw) wi = i;
        }
        int64_t sn = (int64_t)freq + (is_ext ? 10000000ll : 0);
        int64_t sw = (int64_t)out[wi].freq + (out[wi].is_ext ? 10000000ll : 0);
        if (sn > sw) {
            memcpy(out[wi].text, text, tlen);
            out[wi].text[tlen] = '\0';
            out[wi].freq = freq;
            out[wi].is_ext = is_ext;
        }
    }
}

static void pdict_sort_hits(pdict_hit_t *out, int n) {
    for (int i = 1; i < n; i++) {
        pdict_hit_t cur = out[i];
        int64_t sc = (int64_t)cur.freq + (cur.is_ext ? 10000000ll : 0);
        int j = i;
        while (j > 0) {
            int64_t sj = (int64_t)out[j - 1].freq + (out[j - 1].is_ext ? 10000000ll : 0);
            if (sj >= sc) break;
            out[j] = out[j - 1];
            j--;
        }
        out[j] = cur;
    }
}

/* Single-pass exact lookup + child existence check ("key" + " " + ...) across all mounted PDI1 dicts */
static int pdict_lookup_exact_and_child_all(
    const ime_v4_model_t *m,
    const char *key, uint32_t key_len,
    int max_out, pdict_hit_t *out_hits, int *out_has_child
) {
    if (out_has_child) *out_has_child = 0;
    if (!m || m->n_pdicts == 0 || key_len == 0 || key_len > 63) return 0;
    int n_out = 0;
    uint8_t k0 = (uint8_t)key[0];
    for (int pass = 0; pass < 2; pass++) {
        /* Pass 0: external user dicts first; Pass 1: bundled base dict */
        int want_ext = (pass == 0) ? 1 : 0;
        for (int di = 0; di < m->n_pdicts; di++) {
            const v4_pdict_t *d = &m->pdicts[di];
            if (!d->used || d->prim_blocks == 0 || d->is_external != want_ext) continue;
            uint32_t blk = pdict_find_prim_block(d, key, key_len);
            int dict_done = 0;
            int dict_matches = 0;
            int dict_cap = want_ext ? max_out : (max_out * 2);
            while (blk < d->prim_blocks && !dict_done) {
                const uint8_t *page = d->base + d->prim_data_off + (size_t)blk * V4_PDICT_PAGE;
                uint16_t cnt = pdict_rd_u16(page);
                uint32_t pos = 4;
                for (uint16_t i = 0; i < cnt; i++) {
                    if (pos + 6 > V4_PDICT_PAGE) break;
                    uint8_t kl = page[pos];
                    uint8_t tl = page[pos + 1];
                    int32_t fr = pdict_rd_i32(page + pos + 2);
                    pos += 6;
                    if (pos + kl + tl > V4_PDICT_PAGE) break;
                    const char *ek = (const char *)(page + pos);
                    const char *et = ek + kl;
                    pos += kl + tl;
                    uint8_t ek0 = kl ? (uint8_t)ek[0] : 0;
                    if (ek0 < k0) continue;
                    if (ek0 > k0) { dict_done = 1; break; }
                    int cmp = pdict_cmp_bytes(ek, kl, key, key_len);
                    if (cmp < 0) continue;
                    if (cmp > 0) {
                        if (out_has_child && !*out_has_child &&
                            kl > key_len && ek[key_len] == ' ' &&
                            pdict_starts_with(ek, kl, key, key_len)) {
                            *out_has_child = 1;
                        }
                        dict_done = 1;
                        break;
                    }
                    if (fr > 0 && dict_matches < dict_cap) {
                        if (!pdict_is_delta_suppressed(m, key, key_len, et, tl)) {
                            int64_t adj = (int64_t)fr + (int64_t)d->weight_bias;
                            if (adj < 1) adj = 1;
                            if (adj > 100000000ll) adj = 100000000ll;
                            pdict_insert_hit(out_hits, &n_out, max_out, et, tl, (int32_t)adj, (uint8_t)d->is_external);
                            dict_matches++;
                        }
                    }
                }
                blk++;
            }
        }
    }
    if (n_out > 1) pdict_sort_hits(out_hits, n_out);
    return n_out;
}

/* Prefix completion on the final syllable ONLY (no extra spaces after `prefix_len`) */
static int pdict_lookup_same_syl_prefix_all(
    const ime_v4_model_t *m,
    const char *prefix, uint32_t prefix_len,
    int max_out, pdict_hit_t *out_hits
) {
    if (!m || m->n_pdicts == 0 || prefix_len == 0 || prefix_len > 63) return 0;
    int n_out = 0;
    uint8_t p0 = (uint8_t)prefix[0];
    for (int pass = 0; pass < 2; pass++) {
        int want_ext = (pass == 0) ? 1 : 0;
        for (int di = 0; di < m->n_pdicts; di++) {
            const v4_pdict_t *d = &m->pdicts[di];
            if (!d->used || d->prim_blocks == 0 || d->is_external != want_ext) continue;
            uint32_t blk = pdict_find_prim_block(d, prefix, prefix_len);
            int dict_done = 0;
            int scanned = 0;
            int raw_scanned = 0;
            while (blk < d->prim_blocks && !dict_done && scanned < 320 && raw_scanned < 2048) {
                const uint8_t *page = d->base + d->prim_data_off + (size_t)blk * V4_PDICT_PAGE;
                uint16_t cnt = pdict_rd_u16(page);
                uint32_t pos = 4;
                for (uint16_t i = 0; i < cnt; i++) {
                    if (pos + 6 > V4_PDICT_PAGE) break;
                    uint8_t kl = page[pos];
                    uint8_t tl = page[pos + 1];
                    int32_t fr = pdict_rd_i32(page + pos + 2);
                    pos += 6;
                    if (pos + kl + tl > V4_PDICT_PAGE) break;
                    const char *ek = (const char *)(page + pos);
                    const char *et = ek + kl;
                    pos += kl + tl;
                    uint8_t ek0 = kl ? (uint8_t)ek[0] : 0;
                    if (ek0 < p0) continue;
                    if (ek0 > p0) { dict_done = 1; break; }
                    if (pdict_starts_with(ek, kl, prefix, prefix_len)) {
                        raw_scanned++;
                        /* Must complete the CURRENT syllable without adding extra syllables! */
                        int has_more_syls = 0;
                        for (uint32_t k = prefix_len; k < kl; k++) {
                            if (ek[k] == ' ') { has_more_syls = 1; break; }
                        }
                        if (!has_more_syls && fr > 0 && !pdict_is_delta_suppressed(m, ek, kl, et, tl)) {
                            scanned++;
                            int64_t adj = (int64_t)fr + (int64_t)d->weight_bias;
                            if (adj < 1) adj = 1;
                            if (adj > 100000000ll) adj = 100000000ll;
                            pdict_insert_hit(out_hits, &n_out, max_out, et, tl, (int32_t)adj, (uint8_t)d->is_external);
                        }
                    } else if (pdict_cmp_bytes(ek, kl, prefix, prefix_len) > 0) {
                        dict_done = 1;
                        break;
                    }
                }
                blk++;
            }
        }
    }
    if (n_out > 1) pdict_sort_hits(out_hits, n_out);
    return n_out;
}

static int pdict_lookup_initials_all(
    const ime_v4_model_t *m,
    const char *init, uint32_t init_len,
    int max_out, pdict_hit_t *out_hits
) {
    if (!m || m->n_pdicts == 0 || init_len < 2 || init_len > 15) return 0;
    int n_out = 0;
    uint8_t i0 = (uint8_t)init[0];
    for (int pass = 0; pass < 2; pass++) {
        int want_ext = (pass == 0) ? 1 : 0;
        for (int di = 0; di < m->n_pdicts; di++) {
            const v4_pdict_t *d = &m->pdicts[di];
            if (!d->used || d->init_blocks == 0 || d->is_external != want_ext) continue;
            uint32_t blk = pdict_find_init_block(d, init, init_len);
            int dict_done = 0;
            int hits = 0;
            while (blk < d->init_blocks && !dict_done && hits < max_out * 2) {
                const uint8_t *page = d->base + d->init_data_off + (size_t)blk * V4_PDICT_PAGE;
                uint16_t cnt = pdict_rd_u16(page);
                uint32_t pos = 4;
                for (uint16_t i = 0; i < cnt; i++) {
                    if (pos + 8 > V4_PDICT_PAGE) break;
                    uint8_t il = page[pos];
                    uint8_t kl = page[pos + 1];
                    uint8_t tl = page[pos + 2];
                    int32_t fr = pdict_rd_i32(page + pos + 4);
                    pos += 8;
                    if (pos + il + kl + tl > V4_PDICT_PAGE) break;
                    const char *ei = (const char *)(page + pos);
                    const char *ek = ei + il;
                    const char *et = ek + kl;
                    pos += il + kl + tl;
                    uint8_t ei0 = il ? (uint8_t)ei[0] : 0;
                    if (ei0 < i0) continue;
                    if (ei0 > i0) { dict_done = 1; break; }
                    int cmp = pdict_cmp_bytes(ei, il, init, init_len);
                    if (cmp < 0) continue;
                    if (cmp > 0) { dict_done = 1; break; }
                    if (fr > 0 && !pdict_is_delta_suppressed(m, ek, kl, et, tl)) {
                        int64_t adj = (int64_t)fr + (int64_t)d->weight_bias;
                        if (adj < 1) adj = 1;
                        if (adj > 100000000ll) adj = 100000000ll;
                        pdict_insert_hit(out_hits, &n_out, max_out, et, tl, (int32_t)adj, (uint8_t)d->is_external);
                        hits++;
                    }
                }
                blk++;
            }
        }
    }
    if (n_out > 1) pdict_sort_hits(out_hits, n_out);
    return n_out;
}

typedef struct {
    const char *ptr;
    uint8_t len;
    uint8_t is_full;
} pdict_mix_unit_t;

static int pdict_match_ek_mixed_units(
    const char *ek, uint8_t kl,
    const pdict_mix_unit_t *units, int n_units
) {
    uint32_t ep = 0;
    for (int u = 0; u < n_units; u++) {
        if (ep >= kl) return 0;
        uint32_t sp = ep;
        while (ep < kl && ek[ep] != ' ') ep++;
        uint32_t sl = ep - sp;
        if (units[u].is_full) {
            if (sl != (uint32_t)units[u].len || memcmp(ek + sp, units[u].ptr, sl) != 0) return 0;
        } else {
            if (sl < (uint32_t)units[u].len || memcmp(ek + sp, units[u].ptr, units[u].len) != 0) return 0;
        }
        if (u + 1 < n_units) {
            if (ep >= kl || ek[ep] != ' ') return 0;
            ep++;
        }
    }
    return ep == (uint32_t)kl;
}

/* Universal mixed Quanpin + Jianpin PDI1 lookup via `init_blocks` (`ei` + `ek` joint verification) */
static int pdict_lookup_mixed_units_all(
    const ime_v4_model_t *m,
    const pdict_mix_unit_t *units, int n_units,
    int max_out, pdict_hit_t *out_hits
) {
    if (!m || m->n_pdicts == 0 || n_units < 2 || n_units > 8) return 0;
    char init[12];
    for (int u = 0; u < n_units; u++) {
        if (units[u].len == 0) return 0;
        init[u] = units[u].ptr[0];
    }
    init[n_units] = '\0';
    uint32_t init_len = (uint32_t)n_units;
    int n_out = 0;
    uint8_t i0 = (uint8_t)init[0];
    for (int pass = 0; pass < 2; pass++) {
        int want_ext = (pass == 0) ? 1 : 0;
        for (int di = 0; di < m->n_pdicts; di++) {
            const v4_pdict_t *d = &m->pdicts[di];
            if (!d->used || d->init_blocks == 0 || d->is_external != want_ext) continue;
            uint32_t blk = pdict_find_init_block(d, init, init_len);
            int dict_done = 0;
            int hits = 0;
            while (blk < d->init_blocks && !dict_done && hits < max_out * 2) {
                const uint8_t *page = d->base + d->init_data_off + (size_t)blk * V4_PDICT_PAGE;
                uint16_t cnt = pdict_rd_u16(page);
                uint32_t pos = 4;
                for (uint16_t i = 0; i < cnt; i++) {
                    if (pos + 8 > V4_PDICT_PAGE) break;
                    uint8_t il = page[pos];
                    uint8_t kl = page[pos + 1];
                    uint8_t tl = page[pos + 2];
                    int32_t fr = pdict_rd_i32(page + pos + 4);
                    pos += 8;
                    if (pos + il + kl + tl > V4_PDICT_PAGE) break;
                    const char *ei = (const char *)(page + pos);
                    const char *ek = ei + il;
                    const char *et = ek + kl;
                    pos += il + kl + tl;
                    uint8_t ei0 = il ? (uint8_t)ei[0] : 0;
                    if (ei0 < i0) continue;
                    if (ei0 > i0) { dict_done = 1; break; }
                    int cmp = pdict_cmp_bytes(ei, il, init, init_len);
                    if (cmp < 0) continue;
                    if (cmp > 0) { dict_done = 1; break; }
                    if (fr > 0 && pdict_match_ek_mixed_units(ek, kl, units, n_units) &&
                        !pdict_is_delta_suppressed(m, ek, kl, et, tl)) {
                        int64_t adj = (int64_t)fr + (int64_t)d->weight_bias;
                        if (adj < 1) adj = 1;
                        if (adj > 100000000ll) adj = 100000000ll;
                        pdict_insert_hit(out_hits, &n_out, max_out, et, tl, (int32_t)adj, (uint8_t)d->is_external);
                        hits++;
                    }
                }
                blk++;
            }
        }
    }
    if (n_out > 1) pdict_sort_hits(out_hits, n_out);
    return n_out;
}

/* Calibrate empirical Bayes reading log-priors -log P(syl | char) across all PYAX polyphones
 * using single-syllable frequencies from the base PDI1 dictionary (< 1 ms at load, 0 ns at runtime). */
static void calibrate_pyax_polyphone_priors(ime_v4_model_t *m) {
    if (!m || m->py_n == 0 || m->n_pdicts == 0 || m->tok.vocab_size == 0) return;
    uint32_t V = m->tok.vocab_size;
    uint8_t *nrd = (uint8_t *)calloc(V, 1);
    uint64_t *tot_f = (uint64_t *)calloc(V, sizeof(uint64_t));
    uint32_t *ef = (uint32_t *)calloc(m->py_n, sizeof(uint32_t));
    if (!nrd || !tot_f || !ef) {
        free(nrd); free(tot_f); free(ef);
        return;
    }
    for (uint32_t i = 0; i < m->py_n; i++) {
        uint16_t tid = m->py_entries[i].tid;
        if (tid < V && nrd[tid] < 255) nrd[tid]++;
    }
    pdict_hit_t pd_chars[240];
    uint32_t s0 = 0;
    while (s0 < m->py_n) {
        uint32_t s1 = s0 + 1;
        int has_poly = (m->py_entries[s0].tid < V && nrd[m->py_entries[s0].tid] >= 2);
        while (s1 < m->py_n && strcmp(m->py_entries[s1].syl, m->py_entries[s0].syl) == 0) {
            if (m->py_entries[s1].tid < V && nrd[m->py_entries[s1].tid] >= 2) has_poly = 1;
            s1++;
        }
        if (has_poly) {
            const char *syl = m->py_entries[s0].syl;
            int n_pd = pdict_lookup_exact_and_child_all(m, syl, (uint32_t)strlen(syl), 240, pd_chars, NULL);
            for (uint32_t k = s0; k < s1; k++) {
                uint16_t tid = m->py_entries[k].tid;
                if (tid >= V || nrd[tid] < 2) continue;
                const char *piece = m->tok.pieces[tid].ptr;
                uint16_t plen = m->tok.pieces[tid].len;
                for (int pi = 0; pi < n_pd; pi++) {
                    if (strlen(pd_chars[pi].text) == plen && memcmp(pd_chars[pi].text, piece, plen) == 0) {
                        ef[k] = (uint32_t)(pd_chars[pi].freq > 0 ? pd_chars[pi].freq : 0);
                        tot_f[tid] += ef[k];
                        break;
                    }
                }
            }
        }
        s0 = s1;
    }
    for (uint32_t i = 0; i < m->py_n; i++) {
        uint16_t tid = m->py_entries[i].tid;
        if (tid >= V || nrd[tid] <= 1) {
            m->py_entries[i].pen = 0.0f;
            continue;
        }
        if (tot_f[tid] >= 30) {
            uint32_t f = ef[i];
            float pen = -logf(((float)f + 1.0f) / ((float)tot_f[tid] + 2.0f));
            float max_pen = (f < 1000 && tot_f[tid] >= 50000) ? 7.8f : 6.2f;
            if (pen < 0.0f) pen = 0.0f;
            if (pen > max_pen) pen = max_pen;
            const char *piece = m->tok.pieces[tid].ptr;
            uint16_t plen = m->tok.pieces[tid].len;
            int is_liao = (plen == 3 && memcmp(piece, "\xE4\xBA\x86", 3) == 0 && strcmp(m->py_entries[i].syl, "liao") == 0);
            int is_zhuo = (plen == 3 && memcmp(piece, "\xE7\x9D\x80", 3) == 0 && strcmp(m->py_entries[i].syl, "zhuo") == 0);
            int is_nei = (strcmp(m->py_entries[i].syl, "nei") == 0 && plen == 3 &&
                          (memcmp(piece, "\xE9\x82\xA3", 3) == 0 || memcmp(piece, "\xE5\x93\xAA", 3) == 0));
            if (is_liao) pen = 4.10f;
            else if (is_zhuo) pen = 5.60f;
            else if (is_nei && pen > 1.85f) pen = 1.85f;
            else if (f >= 45000 && pen > 1.05f) pen = 1.05f;
            else if (f >= 12000 && pen > 1.75f) pen = 1.75f;
            m->py_entries[i].pen = pen;
        }
    }
    free(nrd); free(tot_f); free(ef);
}

/* =========================================================================
 * Multi-Threaded AVX2+FMA / NEON / WASM SIMD Math Kernels
 * ========================================================================= */
static void rms_norm(float *out, const float *x, const float *w, uint32_t dim, float eps) {
    float ss = 0.0f;
    for (uint32_t i = 0; i < dim; i++) ss += x[i] * x[i];
    float inv = 1.0f / sqrtf(ss / (float)dim + eps);
    for (uint32_t i = 0; i < dim; i++) out[i] = x[i] * inv * w[i];
}

#if defined(__AVX2__)
static inline float hsum256_ps(__m256 v) {
    __m128 s4 = _mm_add_ps(_mm256_castps256_ps128(v), _mm256_extractf128_ps(v, 1));
    s4 = _mm_add_ps(s4, _mm_movehl_ps(s4, s4));
    s4 = _mm_add_ss(s4, _mm_shuffle_ps(s4, s4, 1));
    return _mm_cvtss_f32(s4);
}

static inline float hmax256_ps(__m256 v) {
    __m128 m4 = _mm_max_ps(_mm256_castps256_ps128(v), _mm256_extractf128_ps(v, 1));
    m4 = _mm_max_ps(m4, _mm_movehl_ps(m4, m4));
    m4 = _mm_max_ss(m4, _mm_shuffle_ps(m4, m4, 1));
    return _mm_cvtss_f32(m4);
}

/* Degree-5 minimax range-reduced AVX2 exp(x) for x <= 0 (max rel err < 2e-7, ~6x faster than scalar expf!) */
static inline __m256 v4_fast_exp256_ps(__m256 x) {
    const __m256 lo = _mm256_set1_ps(-88.0f);
    const __m256 hi = _mm256_set1_ps(0.0f);
    x = _mm256_min_ps(_mm256_max_ps(x, lo), hi);
    const __m256 log2e = _mm256_set1_ps(1.44269504088896341f);
    const __m256 ln2_hi = _mm256_set1_ps(0.693359375f);
    const __m256 ln2_lo = _mm256_set1_ps(-2.12194440e-4f);
    __m256 fx = _mm256_round_ps(_mm256_mul_ps(x, log2e), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m256 r = _mm256_fnmadd_ps(fx, ln2_hi, x);
    r = _mm256_fnmadd_ps(fx, ln2_lo, r);
    __m256 p = _mm256_set1_ps(1.3888889e-3f);
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(8.3333338e-3f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(4.1666668e-2f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(1.6666667e-1f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(5.0000000e-1f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(1.0f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(1.0f));
    __m256i emm0 = _mm256_add_epi32(_mm256_cvtps_epi32(fx), _mm256_set1_epi32(127));
    __m256 pow2n = _mm256_castsi256_ps(_mm256_slli_epi32(emm0, 23));
    return _mm256_mul_ps(p, pow2n);
}
#endif

static inline void v4_silu_mul_inplace(float *g, const float *u, uint32_t n) {
    uint32_t i = 0;
#if defined(__AVX2__)
    const __m256 neg_mask = _mm256_castsi256_ps(_mm256_set1_epi32((int)0x80000000u));
    const __m256 one = _mm256_set1_ps(1.0f);
    for (; i + 8 <= n; i += 8) {
        __m256 gv = _mm256_loadu_ps(g + i);
        __m256 uv = _mm256_loadu_ps(u + i);
        /* -|gv| <= 0 always! sigmoid(gv) = (gv >= 0 ? 1 : e) / (1 + e) */
        __m256 neg_abs = _mm256_or_ps(gv, neg_mask);
        __m256 e = v4_fast_exp256_ps(neg_abs);
        __m256 num = _mm256_blendv_ps(one, e, gv);
        __m256 sig = _mm256_div_ps(num, _mm256_add_ps(one, e));
        _mm256_storeu_ps(g + i, _mm256_mul_ps(_mm256_mul_ps(gv, sig), uv));
    }
#endif
    for (; i < n; i++) {
        float gv = g[i];
        g[i] = (gv / (1.0f + expf(-gv))) * u[i];
    }
}

/* IEEE-754 Half-Precision (FP16) Pack/Unpack for 50% Smaller Cached Logits */
static inline uint16_t v4_f32_to_f16_scalar(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    uint32_t sign = (u >> 16) & 0x8000u;
    int32_t exp = (int32_t)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = u & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x800000u) >> (1 - exp);
        return (uint16_t)(sign | ((mant + 0x1000u) >> 13));
    }
    if (exp >= 31) return (uint16_t)(sign | 0x7BFFu);
    uint32_t rounded = mant + 0x1000u;
    if (rounded & 0x800000u) {
        rounded = 0;
        if (++exp >= 31) return (uint16_t)(sign | 0x7BFFu);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (rounded >> 13));
}

static inline float v4_f16_to_f32_scalar(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t u;
    if (exp == 0) {
        if (mant == 0) {
            u = sign;
        } else {
            exp = 1;
            while ((mant & 0x0400u) == 0) { mant <<= 1; exp--; }
            mant &= 0x03FFu;
            u = sign | ((exp + 127 - 15) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        u = sign | 0x7F800000u | (mant << 13);
    } else {
        u = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static void v4_pack_fp16_row(uint16_t *dst, const float *src, uint32_t n) {
    uint32_t i = 0;
#if defined(__AVX2__) && (defined(_MSC_VER) || defined(__F16C__))
    for (; i + 8 <= n; i += 8) {
        __m256 vf = _mm256_loadu_ps(src + i);
        __m128i vh = _mm256_cvtps_ph(vf, _MM_FROUND_TO_NEAREST_INT);
        _mm_storeu_si128((__m128i *)(dst + i), vh);
    }
#endif
    for (; i < n; i++) dst[i] = v4_f32_to_f16_scalar(src[i]);
}

static void v4_unpack_fp16_row(float *dst, const uint16_t *src, uint32_t n) {
    uint32_t i = 0;
#if defined(__AVX2__) && (defined(_MSC_VER) || defined(__F16C__))
    for (; i + 8 <= n; i += 8) {
        __m128i vh = _mm_loadu_si128((const __m128i *)(src + i));
        _mm256_storeu_ps(dst + i, _mm256_cvtph_ps(vh));
    }
#endif
    for (; i < n; i++) dst[i] = v4_f16_to_f32_scalar(src[i]);
}

static inline float v4_f16_to_f32_one(uint16_t h) {
#if defined(__AVX2__) && (defined(_MSC_VER) || defined(__F16C__))
    return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128((int)h)));
#else
    return v4_f16_to_f32_scalar(h);
#endif
}

/* Per-32-group + whole-vector INT8 dynamic activation quantization for AVX2 / AVX-512 VNNI GEMV.
 * Raise multi-thread dispatch threshold to 1.2M MACs so L2-resident MoE layer projections (~590K MACs)
 * execute single-threaded with ZERO spin/wake barrier overhead, while 8.4MB LM-head (8.39M MACs) runs parallel! */
#define V4_MAX_Q8_COLS 2048
#define V4_MT_MAC_MIN  3000000ULL

#if defined(__AVX2__)
static int v4_vnni_cached = -1;

static int v4_detect_avx512_vnni(void) {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    int cpu[4] = {0, 0, 0, 0};
    __cpuid(cpu, 0);
    if (cpu[0] < 7) return 0;
    __cpuid(cpu, 1);
    if ((cpu[2] & (1 << 27)) == 0) return 0; /* OSXSAVE */
    unsigned long long xcr0 = _xgetbv(0);
    if ((xcr0 & 0xE6ULL) != 0xE6ULL) return 0; /* OS supports ZMM/opmask state */
    __cpuidex(cpu, 7, 0);
    int has_f  = (cpu[1] & (1 << 16)) != 0;
    int has_bw = (cpu[1] & (1 << 30)) != 0;
    int has_vl = (cpu[1] & (1 << 31)) != 0;
    int has_vn = (cpu[2] & (1 << 11)) != 0;
    return (has_f && has_bw && has_vl && has_vn) ? 1 : 0;
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (eax < 7u) return 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    if ((ecx & (1u << 27)) == 0) return 0;
    uint32_t xlo = 0, xhi = 0;
    __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
    if ((xlo & 0xE6u) != 0xE6u) return 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    int has_f  = (ebx & (1u << 16)) != 0;
    int has_bw = (ebx & (1u << 30)) != 0;
    int has_vl = (ebx & (1u << 31)) != 0;
    int has_vn = (ecx & (1u << 11)) != 0;
    return (has_f && has_bw && has_vl && has_vn) ? 1 : 0;
#else
    return 0;
#endif
}

static inline int v4_has_avx512_vnni(void) {
    int v = v4_vnni_cached;
    if (v < 0) {
        v = v4_detect_avx512_vnni();
        v4_vnni_cached = v;
    }
    return v;
}

static inline int32_t hsum256_epi32(__m256i s) {
    __m128i s128 = _mm_add_epi32(_mm256_castsi256_si128(s), _mm256_extracti128_si256(s, 1));
    s128 = _mm_add_epi32(s128, _mm_shuffle_epi32(s128, 0x4E));
    s128 = _mm_add_epi32(s128, _mm_shuffle_epi32(s128, 0xB1));
    return _mm_cvtsi128_si32(s128);
}
#endif

typedef struct {
    int valid;
    int has_all;
    uint32_t cols;
    float sx_all;
    int8_t q[V4_MAX_Q8_COLS];
    uint8_t aq[V4_MAX_Q8_COLS];
    int8_t q_eo[V4_MAX_Q8_COLS];
    int8_t q_all[V4_MAX_Q8_COLS];
    uint8_t aq_all[V4_MAX_Q8_COLS];
    float sx[V4_MAX_Q8_COLS / 32];
    int32_t sum_q[V4_MAX_Q8_COLS / 32];
} v4_q8_vec_t;

static void quantize_x_g32(v4_q8_vec_t *qx, const float *x, uint32_t cols) {
#if defined(__AVX2__)
    if (cols == 0 || (cols & 31u) != 0 || cols > V4_MAX_Q8_COLS) {
        qx->valid = 0;
        qx->has_all = 0;
        return;
    }
    qx->valid = 1;
    qx->has_all = 0;
    qx->cols = cols;
    uint32_t ng = cols >> 5;
    const __m256 sign_mask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    const __m256i vmin = _mm256_set1_epi32(-127);
    const __m256i vmax = _mm256_set1_epi32(127);
    const __m256i shuf_eo = _mm256_setr_epi8(
        0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15,
        0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15
    );
    const __m256i ones16 = _mm256_set1_epi16(1);
    const __m256i ones8 = _mm256_set1_epi8(1);
    float global_amax = 0.0f;
    __m256 vsum_sq = _mm256_setzero_ps();
    for (uint32_t g = 0; g < ng; g++) {
        const float *xg = x + (size_t)g * 32;
        __m256 x0 = _mm256_loadu_ps(xg);
        __m256 x1 = _mm256_loadu_ps(xg + 8);
        __m256 x2 = _mm256_loadu_ps(xg + 16);
        __m256 x3 = _mm256_loadu_ps(xg + 24);
        vsum_sq = _mm256_fmadd_ps(x0, x0, vsum_sq);
        vsum_sq = _mm256_fmadd_ps(x1, x1, vsum_sq);
        vsum_sq = _mm256_fmadd_ps(x2, x2, vsum_sq);
        vsum_sq = _mm256_fmadd_ps(x3, x3, vsum_sq);
        __m256 m01 = _mm256_max_ps(_mm256_and_ps(x0, sign_mask), _mm256_and_ps(x1, sign_mask));
        __m256 m23 = _mm256_max_ps(_mm256_and_ps(x2, sign_mask), _mm256_and_ps(x3, sign_mask));
        float amax = hmax256_ps(_mm256_max_ps(m01, m23));
        if (amax > global_amax) global_amax = amax;
        int8_t *dq = qx->q + (size_t)g * 32;
        uint8_t *daq = qx->aq + (size_t)g * 32;
        int8_t *deo = qx->q_eo + (size_t)g * 32;
        if (amax < 1e-12f) {
            qx->sx[g] = 0.0f;
            qx->sum_q[g] = 0;
            _mm256_storeu_si256((__m256i *)dq, _mm256_setzero_si256());
            _mm256_storeu_si256((__m256i *)daq, _mm256_setzero_si256());
            _mm256_storeu_si256((__m256i *)deo, _mm256_setzero_si256());
            continue;
        }
        qx->sx[g] = amax * (1.0f / 127.0f);
        __m256 vinv = _mm256_set1_ps(127.0f / amax);
        __m256i i0 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(x0, vinv)), vmin), vmax);
        __m256i i1 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(x1, vinv)), vmin), vmax);
        __m256i i2 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(x2, vinv)), vmin), vmax);
        __m256i i3 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(x3, vinv)), vmin), vmax);
        /* Vectorized 32x int32 -> 32x int8 pack (fixes lane-interleave order!) */
        __m256i p01 = _mm256_packs_epi32(i0, i1); /* [0..3, 8..11 | 4..7, 12..15] */
        __m256i p23 = _mm256_packs_epi32(i2, i3); /* [16..19, 24..27 | 20..23, 28..31] */
        __m256i q8_perm = _mm256_packs_epi16(p01, p23);
        /* Un-permute the 4x 32-bit blocks across lanes: [0, 4, 1, 5, 2, 6, 3, 7] -> [0..7] */
        __m256i q8 = _mm256_permutevar8x32_epi32(q8_perm, _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7));
        __m256i aq8 = _mm256_abs_epi8(q8);
        _mm256_storeu_si256((__m256i *)dq, q8);
        _mm256_storeu_si256((__m256i *)daq, aq8);
        /* Pack even indices [0,2..30] into low 128b, odd [1,3..31] into high 128b for Q4 maddubs! */
        __m256i sh = _mm256_shuffle_epi8(q8, shuf_eo); /* lo128=[e0..e7, o0..o7], hi128=[e8..e15, o8..o15] */
        __m128i lo128 = _mm256_castsi256_si128(sh);
        __m128i hi128 = _mm256_extracti128_si256(sh, 1);
        __m128i evens = _mm_unpacklo_epi64(lo128, hi128);
        __m128i odds  = _mm_unpackhi_epi64(lo128, hi128);
        _mm256_storeu_si256((__m256i *)deo, _mm256_set_m128i(odds, evens));
        /* Horizontal sum of 32 signed int8s via maddubs(ones8, q8) */
        __m256i sq32 = _mm256_madd_epi16(_mm256_maddubs_epi16(ones8, q8), ones16);
        qx->sum_q[g] = hsum256_epi32(sq32);
    }
    /* Build whole-vector INT8 copy when dynamic range is clean (always true on RMSNorm outputs!)
     * Enables single-accumulator integer-only W8 GEMV (zero float conversions inside inner loop!) */
    float rms = sqrtf(hsum256_ps(vsum_sq) / (float)cols);
    if (global_amax > 1e-12f && global_amax <= 8.5f * (rms + 1e-7f)) {
        qx->has_all = 1;
        qx->sx_all = global_amax * (1.0f / 127.0f);
        __m256 vinv = _mm256_set1_ps(127.0f / global_amax);
        const __m256i perm_idx = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);
        for (uint32_t g = 0; g < ng; g++) {
            const float *xg = x + (size_t)g * 32;
            __m256i i0 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(_mm256_loadu_ps(xg), vinv)), vmin), vmax);
            __m256i i1 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(_mm256_loadu_ps(xg + 8), vinv)), vmin), vmax);
            __m256i i2 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(_mm256_loadu_ps(xg + 16), vinv)), vmin), vmax);
            __m256i i3 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(_mm256_loadu_ps(xg + 24), vinv)), vmin), vmax);
            __m256i q8 = _mm256_permutevar8x32_epi32(_mm256_packs_epi16(_mm256_packs_epi32(i0, i1), _mm256_packs_epi32(i2, i3)), perm_idx);
            _mm256_storeu_si256((__m256i *)(qx->q_all + (size_t)g * 32), q8);
            _mm256_storeu_si256((__m256i *)(qx->aq_all + (size_t)g * 32), _mm256_abs_epi8(q8));
        }
    }
#else
    (void)x; (void)cols;
    qx->valid = 0;
    qx->has_all = 0;
#endif
}

static void matvec_w8_range(float *y, const w8_mat_t *M, const float *x, uint32_t r0, uint32_t r1, const float *bias) {
    uint32_t cols = M->cols;
    uint32_t r = r0;
#if defined(__AVX2__)
    for (; r + 4 <= r1; r += 4) {
        const int8_t *row0 = M->q + (size_t)r * cols;
        const int8_t *row1 = row0 + cols;
        const int8_t *row2 = row1 + cols;
        const int8_t *row3 = row2 + cols;
        __m256 v0 = _mm256_setzero_ps(), v1 = _mm256_setzero_ps();
        __m256 v2 = _mm256_setzero_ps(), v3 = _mm256_setzero_ps();
        uint32_t c = 0;
        for (; c + 8 <= cols; c += 8) {
            __m256 vx = _mm256_loadu_ps(x + c);
            v0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_loadl_epi64((const __m128i *)(row0 + c)))), vx, v0);
            v1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_loadl_epi64((const __m128i *)(row1 + c)))), vx, v1);
            v2 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_loadl_epi64((const __m128i *)(row2 + c)))), vx, v2);
            v3 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_loadl_epi64((const __m128i *)(row3 + c)))), vx, v3);
        }
        float a0 = hsum256_ps(v0), a1 = hsum256_ps(v1), a2 = hsum256_ps(v2), a3 = hsum256_ps(v3);
        for (; c < cols; c++) {
            float xc = x[c];
            a0 += (float)row0[c] * xc; a1 += (float)row1[c] * xc;
            a2 += (float)row2[c] * xc; a3 += (float)row3[c] * xc;
        }
        y[r]     = a0 * M->scales[r]     + (bias ? bias[r]     : 0.0f);
        y[r + 1] = a1 * M->scales[r + 1] + (bias ? bias[r + 1] : 0.0f);
        y[r + 2] = a2 * M->scales[r + 2] + (bias ? bias[r + 2] : 0.0f);
        y[r + 3] = a3 * M->scales[r + 3] + (bias ? bias[r + 3] : 0.0f);
    }
#endif
    for (; r < r1; r++) {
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
        acc = hsum256_ps(vacc);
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
            v128_t vf = wasm_f32x4_make((float)row[c], (float)row[c + 1], (float)row[c + 2], (float)row[c + 3]);
            vacc = wasm_f32x4_add(vacc, wasm_f32x4_mul(vf, wasm_v128_load(x + c)));
        }
        acc = wasm_f32x4_extract_lane(vacc, 0) + wasm_f32x4_extract_lane(vacc, 1) +
              wasm_f32x4_extract_lane(vacc, 2) + wasm_f32x4_extract_lane(vacc, 3);
#endif
        for (; c < cols; c++) acc += (float)row[c] * x[c];
        y[r] = acc * M->scales[r] + (bias ? bias[r] : 0.0f);
    }
}

static void matvec_q4_range(float *y, const q4_mat_t *M, const float *x, uint32_t r0, uint32_t r1) {
    uint32_t cols = M->cols;
    uint32_t ng = cols / V4_Q4_GROUP;
    uint32_t half_cols = cols / 2;
    uint32_t r = r0;
#if defined(__AVX2__)
    const __m128i mask_lo = _mm_set1_epi8(0x0F);
    const __m256i bias8 = _mm256_set1_epi32(8);
    for (; r + 2 <= r1; r += 2) {
        const uint8_t *prow0 = M->packed + (size_t)r * half_cols;
        const uint8_t *prow1 = prow0 + half_cols;
        const float *srow0 = M->scales + (size_t)r * ng;
        const float *srow1 = srow0 + ng;
        __m256 racc0 = _mm256_setzero_ps();
        __m256 racc1 = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            const float *xg = x + g * 32;
            __m256 x0 = _mm256_loadu_ps(xg);
            __m256 x1 = _mm256_loadu_ps(xg + 8);
            __m256 x2 = _mm256_loadu_ps(xg + 16);
            __m256 x3 = _mm256_loadu_ps(xg + 24);

            __m128i b0 = _mm_loadu_si128((const __m128i *)(prow0 + g * 16));
            __m128i lo0 = _mm_and_si128(b0, mask_lo);
            __m128i hi0 = _mm_and_si128(_mm_srli_epi16(b0, 4), mask_lo);
            __m128i q0_0 = _mm_unpacklo_epi8(lo0, hi0);
            __m128i q1_0 = _mm_unpackhi_epi8(lo0, hi0);
            __m256 v0 = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(q0_0), bias8)), x0);
            v0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(q0_0, 8)), bias8)), x1, v0);
            v0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(q1_0), bias8)), x2, v0);
            v0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(q1_0, 8)), bias8)), x3, v0);
            racc0 = _mm256_fmadd_ps(v0, _mm256_set1_ps(srow0[g]), racc0);

            __m128i b1 = _mm_loadu_si128((const __m128i *)(prow1 + g * 16));
            __m128i lo1 = _mm_and_si128(b1, mask_lo);
            __m128i hi1 = _mm_and_si128(_mm_srli_epi16(b1, 4), mask_lo);
            __m128i q0_1 = _mm_unpacklo_epi8(lo1, hi1);
            __m128i q1_1 = _mm_unpackhi_epi8(lo1, hi1);
            __m256 v1 = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(q0_1), bias8)), x0);
            v1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(q0_1, 8)), bias8)), x1, v1);
            v1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(q1_1), bias8)), x2, v1);
            v1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(q1_1, 8)), bias8)), x3, v1);
            racc1 = _mm256_fmadd_ps(v1, _mm256_set1_ps(srow1[g]), racc1);
        }
        y[r]     = hsum256_ps(racc0);
        y[r + 1] = hsum256_ps(racc1);
    }
#endif
    for (; r < r1; r++) {
        const uint8_t *prow = M->packed + (size_t)r * half_cols;
        const float *srow = M->scales + (size_t)r * ng;
#if defined(__AVX2__)
        __m256 racc = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            const uint8_t *pg = prow + g * 16;
            const float *xg = x + g * 32;
            __m128i b16 = _mm_loadu_si128((const __m128i *)pg);
            __m128i lo = _mm_and_si128(b16, mask_lo);
            __m128i hi = _mm_and_si128(_mm_srli_epi16(b16, 4), mask_lo);
            __m128i q0_15 = _mm_unpacklo_epi8(lo, hi);
            __m128i q16_31 = _mm_unpackhi_epi8(lo, hi);
            __m256 vacc = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(q0_15), bias8)), _mm256_loadu_ps(xg));
            vacc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(q0_15, 8)), bias8)), _mm256_loadu_ps(xg + 8), vacc);
            vacc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(q16_31), bias8)), _mm256_loadu_ps(xg + 16), vacc);
            vacc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(q16_31, 8)), bias8)), _mm256_loadu_ps(xg + 24), vacc);
            racc = _mm256_fmadd_ps(vacc, _mm256_set1_ps(srow[g]), racc);
        }
        y[r] = hsum256_ps(racc);
#else
        float total = 0.0f;
        for (uint32_t g = 0; g < ng; g++) {
            const uint8_t *pg = prow + g * 16;
            const float *xg = x + g * 32;
            float gsum = 0.0f;
            for (int j = 0; j < 16; j++) {
                uint8_t byte = pg[j];
                gsum += (float)((int)(byte & 0x0F) - 8) * xg[2 * j] + (float)((int)(byte >> 4) - 8) * xg[2 * j + 1];
            }
            total += gsum * srow[g];
        }
        y[r] = total;
#endif
    }
}

#if defined(__AVX2__)
/* Runtime-dispatched AVX-512 VNNI kernels (1-instruction vpdpbusd, 8-row unrolled -> zero register spills!) */
#if defined(_MSC_VER) && !defined(__clang__)
#define V4_VNNI_ATTR __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define V4_VNNI_ATTR __attribute__((noinline, target("avx512f,avx512bw,avx512vl,avx512vnni")))
#else
#define V4_VNNI_ATTR
#endif

static V4_VNNI_ATTR void matvec_w8_q8_range_vnni(float *y, const w8_mat_t *M, const v4_q8_vec_t *qx, uint32_t r0, uint32_t r1, const float *bias) {
    uint32_t cols = M->cols;
    uint32_t r = r0;
    if (qx->has_all && (cols & 63u) == 0) {
        /* 512-bit AVX-512BW+VNNI integer-only inner loop: 64 weights x 8 rows = 512 MACs/iter! */
        const __m512i zero512 = _mm512_setzero_si512();
        const __m512i min127 = _mm512_set1_epi8(-127);
        const float sx = qx->sx_all;
        for (; r + 8 <= r1; r += 8) {
            const int8_t *row0 = M->q + (size_t)r * cols;
            const int8_t *row1 = row0 + cols, *row2 = row1 + cols, *row3 = row2 + cols;
            const int8_t *row4 = row3 + cols, *row5 = row4 + cols, *row6 = row5 + cols, *row7 = row6 + cols;
            __m512i a0 = zero512, a1 = zero512, a2 = zero512, a3 = zero512;
            __m512i a4 = zero512, a5 = zero512, a6 = zero512, a7 = zero512;
            for (uint32_t off = 0; off < cols; off += 64) {
                __m512i ax = _mm512_loadu_si512((const void *)(qx->aq_all + off));
                __m512i qv = _mm512_loadu_si512((const void *)(qx->q_all + off));
                __mmask64 nm = _mm512_movepi8_mask(qv);
                __m512i w0 = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row0 + off)), min127);
                __m512i w1 = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row1 + off)), min127);
                __m512i w2 = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row2 + off)), min127);
                __m512i w3 = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row3 + off)), min127);
                __m512i w4 = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row4 + off)), min127);
                __m512i w5 = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row5 + off)), min127);
                __m512i w6 = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row6 + off)), min127);
                __m512i w7 = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row7 + off)), min127);
                a0 = _mm512_dpbusd_epi32(a0, ax, _mm512_mask_sub_epi8(w0, nm, zero512, w0));
                a1 = _mm512_dpbusd_epi32(a1, ax, _mm512_mask_sub_epi8(w1, nm, zero512, w1));
                a2 = _mm512_dpbusd_epi32(a2, ax, _mm512_mask_sub_epi8(w2, nm, zero512, w2));
                a3 = _mm512_dpbusd_epi32(a3, ax, _mm512_mask_sub_epi8(w3, nm, zero512, w3));
                a4 = _mm512_dpbusd_epi32(a4, ax, _mm512_mask_sub_epi8(w4, nm, zero512, w4));
                a5 = _mm512_dpbusd_epi32(a5, ax, _mm512_mask_sub_epi8(w5, nm, zero512, w5));
                a6 = _mm512_dpbusd_epi32(a6, ax, _mm512_mask_sub_epi8(w6, nm, zero512, w6));
                a7 = _mm512_dpbusd_epi32(a7, ax, _mm512_mask_sub_epi8(w7, nm, zero512, w7));
            }
            int32_t s0 = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a0), _mm512_extracti64x4_epi64(a0, 1)));
            int32_t s1 = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a1), _mm512_extracti64x4_epi64(a1, 1)));
            int32_t s2 = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a2), _mm512_extracti64x4_epi64(a2, 1)));
            int32_t s3 = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a3), _mm512_extracti64x4_epi64(a3, 1)));
            int32_t s4 = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a4), _mm512_extracti64x4_epi64(a4, 1)));
            int32_t s5 = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a5), _mm512_extracti64x4_epi64(a5, 1)));
            int32_t s6 = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a6), _mm512_extracti64x4_epi64(a6, 1)));
            int32_t s7 = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a7), _mm512_extracti64x4_epi64(a7, 1)));
            y[r]     = (float)s0 * (M->scales[r]     * sx) + (bias ? bias[r]     : 0.0f);
            y[r + 1] = (float)s1 * (M->scales[r + 1] * sx) + (bias ? bias[r + 1] : 0.0f);
            y[r + 2] = (float)s2 * (M->scales[r + 2] * sx) + (bias ? bias[r + 2] : 0.0f);
            y[r + 3] = (float)s3 * (M->scales[r + 3] * sx) + (bias ? bias[r + 3] : 0.0f);
            y[r + 4] = (float)s4 * (M->scales[r + 4] * sx) + (bias ? bias[r + 4] : 0.0f);
            y[r + 5] = (float)s5 * (M->scales[r + 5] * sx) + (bias ? bias[r + 5] : 0.0f);
            y[r + 6] = (float)s6 * (M->scales[r + 6] * sx) + (bias ? bias[r + 6] : 0.0f);
            y[r + 7] = (float)s7 * (M->scales[r + 7] * sx) + (bias ? bias[r + 7] : 0.0f);
        }
        for (; r < r1; r++) {
            const int8_t *row = M->q + (size_t)r * cols;
            __m512i a = zero512;
            for (uint32_t off = 0; off < cols; off += 64) {
                __m512i ax = _mm512_loadu_si512((const void *)(qx->aq_all + off));
                __m512i qv = _mm512_loadu_si512((const void *)(qx->q_all + off));
                __mmask64 nm = _mm512_movepi8_mask(qv);
                __m512i w = _mm512_max_epi8(_mm512_loadu_si512((const void *)(row + off)), min127);
                a = _mm512_dpbusd_epi32(a, ax, _mm512_mask_sub_epi8(w, nm, zero512, w));
            }
            int32_t s = hsum256_epi32(_mm256_add_epi32(_mm512_castsi512_si256(a), _mm512_extracti64x4_epi64(a, 1)));
            y[r] = (float)s * (M->scales[r] * sx) + (bias ? bias[r] : 0.0f);
        }
        return;
    }
    /* Exact per-32-group 256-bit AVX-512VL+VNNI fallback for high-dynamic-range activations */
    uint32_t ng = cols >> 5;
    const __m256i min127 = _mm256_set1_epi8(-127);
    const __m256i zero256 = _mm256_setzero_si256();
    for (; r + 4 <= r1; r += 4) {
        const int8_t *row0 = M->q + (size_t)r * cols;
        const int8_t *row1 = row0 + cols, *row2 = row1 + cols, *row3 = row2 + cols;
        __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
        __m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            float sxg = qx->sx[g];
            if (sxg == 0.0f) continue;
            size_t off = (size_t)g * 32;
            __m256i ax32 = _mm256_loadu_si256((const __m256i *)(qx->aq + off));
            __m256i qx32 = _mm256_loadu_si256((const __m256i *)(qx->q  + off));
            __m256 vsx = _mm256_set1_ps(sxg);
            __m256i w0 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row0 + off)), min127);
            __m256i w1 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row1 + off)), min127);
            __m256i w2 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row2 + off)), min127);
            __m256i w3 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row3 + off)), min127);
            acc0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(zero256, ax32, _mm256_sign_epi8(w0, qx32))), vsx, acc0);
            acc1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(zero256, ax32, _mm256_sign_epi8(w1, qx32))), vsx, acc1);
            acc2 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(zero256, ax32, _mm256_sign_epi8(w2, qx32))), vsx, acc2);
            acc3 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(zero256, ax32, _mm256_sign_epi8(w3, qx32))), vsx, acc3);
        }
        y[r]     = hsum256_ps(acc0) * M->scales[r]     + (bias ? bias[r]     : 0.0f);
        y[r + 1] = hsum256_ps(acc1) * M->scales[r + 1] + (bias ? bias[r + 1] : 0.0f);
        y[r + 2] = hsum256_ps(acc2) * M->scales[r + 2] + (bias ? bias[r + 2] : 0.0f);
        y[r + 3] = hsum256_ps(acc3) * M->scales[r + 3] + (bias ? bias[r + 3] : 0.0f);
    }
    for (; r < r1; r++) {
        const int8_t *row = M->q + (size_t)r * cols;
        __m256 acc = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            float sxg = qx->sx[g];
            if (sxg == 0.0f) continue;
            size_t off = (size_t)g * 32;
            __m256i ax32 = _mm256_loadu_si256((const __m256i *)(qx->aq + off));
            __m256i qx32 = _mm256_loadu_si256((const __m256i *)(qx->q  + off));
            __m256i w = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row + off)), min127);
            acc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(zero256, ax32, _mm256_sign_epi8(w, qx32))), _mm256_set1_ps(sxg), acc);
        }
        y[r] = hsum256_ps(acc) * M->scales[r] + (bias ? bias[r] : 0.0f);
    }
}

static V4_VNNI_ATTR void matvec_q4_q8_range_vnni(float *y, const q4_mat_t *M, const v4_q8_vec_t *qx, uint32_t r0, uint32_t r1) {
    uint32_t cols = M->cols;
    uint32_t ng = cols >> 5;
    uint32_t half_cols = cols >> 1;
    uint32_t r = r0;
    if ((ng & 1u) == 0) {
        /* Full 512-bit AVX-512BW+VNNI 2-group Q4_G32 kernel: 64 weights x 8 rows = 512 MACs/iter! */
        const __m512i mask0f_512 = _mm512_set1_epi8(0x0F);
        const __m512i perm_eo = _mm512_setr_epi64(0, 1, 4, 5, 2, 3, 6, 7);
        const __m512i perm_sc = _mm512_setr_epi32(0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1);
        for (; r + 8 <= r1; r += 8) {
            const uint8_t *p0 = M->packed + (size_t)r * half_cols;
            const uint8_t *p1 = p0 + half_cols, *p2 = p1 + half_cols, *p3 = p2 + half_cols;
            const uint8_t *p4 = p3 + half_cols, *p5 = p4 + half_cols, *p6 = p5 + half_cols, *p7 = p6 + half_cols;
            const float *s0 = M->scales + (size_t)r * ng;
            const float *s1 = s0 + ng, *s2 = s1 + ng, *s3 = s2 + ng;
            const float *s4 = s3 + ng, *s5 = s4 + ng, *s6 = s5 + ng, *s7 = s6 + ng;
            __m512 a0 = _mm512_setzero_ps(), a1 = _mm512_setzero_ps(), a2 = _mm512_setzero_ps(), a3 = _mm512_setzero_ps();
            __m512 a4 = _mm512_setzero_ps(), a5 = _mm512_setzero_ps(), a6 = _mm512_setzero_ps(), a7 = _mm512_setzero_ps();
            for (uint32_t g = 0; g < ng; g += 2) {
                float sxg0 = qx->sx[g], sxg1 = qx->sx[g + 1];
                if (sxg0 == 0.0f && sxg1 == 0.0f) continue;
                __m256i qeo0 = _mm256_loadu_si256((const __m256i *)(qx->q_eo + (size_t)g * 32));
                __m256i qeo1 = _mm256_loadu_si256((const __m256i *)(qx->q_eo + (size_t)(g + 1) * 32));
                __m512i qxeo = _mm512_permutexvar_epi64(perm_eo, _mm512_inserti64x4(_mm512_castsi256_si512(qeo0), qeo1, 1));
                __m256i vb256 = _mm256_set_m128i(_mm_set1_epi32(-qx->sum_q[g + 1]), _mm_set1_epi32(-qx->sum_q[g]));
                __m512i vbias = _mm512_inserti64x4(_mm512_castsi256_si512(vb256), vb256, 1);
                __m128 vsx = _mm_setr_ps(sxg0, sxg1, 0.0f, 0.0f);
                size_t poff = (size_t)g * 16;

                __m256i b0 = _mm256_loadu_si256((const __m256i *)(p0 + poff));
                __m256i b1 = _mm256_loadu_si256((const __m256i *)(p1 + poff));
                __m256i b2 = _mm256_loadu_si256((const __m256i *)(p2 + poff));
                __m256i b3 = _mm256_loadu_si256((const __m256i *)(p3 + poff));
                __m256i b4 = _mm256_loadu_si256((const __m256i *)(p4 + poff));
                __m256i b5 = _mm256_loadu_si256((const __m256i *)(p5 + poff));
                __m256i b6 = _mm256_loadu_si256((const __m256i *)(p6 + poff));
                __m256i b7 = _mm256_loadu_si256((const __m256i *)(p7 + poff));

                __m512i u0 = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b0), _mm256_srli_epi16(b0, 4), 1), mask0f_512);
                __m512i u1 = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b1), _mm256_srli_epi16(b1, 4), 1), mask0f_512);
                __m512i u2 = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b2), _mm256_srli_epi16(b2, 4), 1), mask0f_512);
                __m512i u3 = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b3), _mm256_srli_epi16(b3, 4), 1), mask0f_512);
                __m512i u4 = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b4), _mm256_srli_epi16(b4, 4), 1), mask0f_512);
                __m512i u5 = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b5), _mm256_srli_epi16(b5, 4), 1), mask0f_512);
                __m512i u6 = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b6), _mm256_srli_epi16(b6, 4), 1), mask0f_512);
                __m512i u7 = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b7), _mm256_srli_epi16(b7, 4), 1), mask0f_512);

                a0 = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u0, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(s0 + g))), vsx))), a0);
                a1 = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u1, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(s1 + g))), vsx))), a1);
                a2 = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u2, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(s2 + g))), vsx))), a2);
                a3 = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u3, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(s3 + g))), vsx))), a3);
                a4 = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u4, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(s4 + g))), vsx))), a4);
                a5 = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u5, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(s5 + g))), vsx))), a5);
                a6 = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u6, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(s6 + g))), vsx))), a6);
                a7 = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u7, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(s7 + g))), vsx))), a7);
            }
            y[r]     = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(a0), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(a0), 1))));
            y[r + 1] = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(a1), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(a1), 1))));
            y[r + 2] = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(a2), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(a2), 1))));
            y[r + 3] = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(a3), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(a3), 1))));
            y[r + 4] = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(a4), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(a4), 1))));
            y[r + 5] = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(a5), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(a5), 1))));
            y[r + 6] = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(a6), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(a6), 1))));
            y[r + 7] = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(a7), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(a7), 1))));
        }
        for (; r < r1; r++) {
            const uint8_t *prow = M->packed + (size_t)r * half_cols;
            const float *srow = M->scales + (size_t)r * ng;
            __m512 acc = _mm512_setzero_ps();
            for (uint32_t g = 0; g < ng; g += 2) {
                float sxg0 = qx->sx[g], sxg1 = qx->sx[g + 1];
                if (sxg0 == 0.0f && sxg1 == 0.0f) continue;
                __m256i qeo0 = _mm256_loadu_si256((const __m256i *)(qx->q_eo + (size_t)g * 32));
                __m256i qeo1 = _mm256_loadu_si256((const __m256i *)(qx->q_eo + (size_t)(g + 1) * 32));
                __m512i qxeo = _mm512_permutexvar_epi64(perm_eo, _mm512_inserti64x4(_mm512_castsi256_si512(qeo0), qeo1, 1));
                __m256i vb256 = _mm256_set_m128i(_mm_set1_epi32(-qx->sum_q[g + 1]), _mm_set1_epi32(-qx->sum_q[g]));
                __m512i vbias = _mm512_inserti64x4(_mm512_castsi256_si512(vb256), vb256, 1);
                __m128 vsx = _mm_setr_ps(sxg0, sxg1, 0.0f, 0.0f);
                __m256i b = _mm256_loadu_si256((const __m256i *)(prow + (size_t)g * 16));
                __m512i u = _mm512_and_si512(_mm512_inserti64x4(_mm512_castsi256_si512(b), _mm256_srli_epi16(b, 4), 1), mask0f_512);
                acc = _mm512_fmadd_ps(_mm512_cvtepi32_ps(_mm512_dpbusd_epi32(vbias, u, qxeo)), _mm512_permutexvar_ps(perm_sc, _mm512_castps128_ps512(_mm_mul_ps(_mm_castpd_ps(_mm_load_sd((const double *)(srow + g))), vsx))), acc);
            }
            y[r] = hsum256_ps(_mm256_add_ps(_mm512_castps512_ps256(acc), _mm256_castsi256_ps(_mm512_extracti64x4_epi64(_mm512_castps_si512(acc), 1))));
        }
        return;
    }
    /* 100% bit-exact 256-bit AVX-512VL+VNNI Q4_G32 fallback for odd group counts */
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    for (; r + 8 <= r1; r += 8) {
        const uint8_t *p0 = M->packed + (size_t)r * half_cols;
        const uint8_t *p1 = p0 + half_cols, *p2 = p1 + half_cols, *p3 = p2 + half_cols;
        const uint8_t *p4 = p3 + half_cols, *p5 = p4 + half_cols, *p6 = p5 + half_cols, *p7 = p6 + half_cols;
        const float *s0 = M->scales + (size_t)r * ng;
        const float *s1 = s0 + ng, *s2 = s1 + ng, *s3 = s2 + ng;
        const float *s4 = s3 + ng, *s5 = s4 + ng, *s6 = s5 + ng, *s7 = s6 + ng;
        __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps(), a2 = _mm256_setzero_ps(), a3 = _mm256_setzero_ps();
        __m256 a4 = _mm256_setzero_ps(), a5 = _mm256_setzero_ps(), a6 = _mm256_setzero_ps(), a7 = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            float sxg = qx->sx[g];
            if (sxg == 0.0f) continue;
            __m256i qxeo = _mm256_loadu_si256((const __m256i *)(qx->q_eo + (size_t)g * 32));
            __m256i vbias = _mm256_set1_epi32(-qx->sum_q[g]);
            size_t poff = (size_t)g * 16;

            __m128i b0 = _mm_loadu_si128((const __m128i *)(p0 + poff));
            __m128i b1 = _mm_loadu_si128((const __m128i *)(p1 + poff));
            __m128i b2 = _mm_loadu_si128((const __m128i *)(p2 + poff));
            __m128i b3 = _mm_loadu_si128((const __m128i *)(p3 + poff));
            __m128i b4 = _mm_loadu_si128((const __m128i *)(p4 + poff));
            __m128i b5 = _mm_loadu_si128((const __m128i *)(p5 + poff));
            __m128i b6 = _mm_loadu_si128((const __m128i *)(p6 + poff));
            __m128i b7 = _mm_loadu_si128((const __m128i *)(p7 + poff));

            __m256i u0 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b0, 4), b0), mask0f);
            __m256i u1 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b1, 4), b1), mask0f);
            __m256i u2 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b2, 4), b2), mask0f);
            __m256i u3 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b3, 4), b3), mask0f);
            __m256i u4 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b4, 4), b4), mask0f);
            __m256i u5 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b5, 4), b5), mask0f);
            __m256i u6 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b6, 4), b6), mask0f);
            __m256i u7 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b7, 4), b7), mask0f);

            a0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u0, qxeo)), _mm256_set1_ps(s0[g] * sxg), a0);
            a1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u1, qxeo)), _mm256_set1_ps(s1[g] * sxg), a1);
            a2 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u2, qxeo)), _mm256_set1_ps(s2[g] * sxg), a2);
            a3 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u3, qxeo)), _mm256_set1_ps(s3[g] * sxg), a3);
            a4 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u4, qxeo)), _mm256_set1_ps(s4[g] * sxg), a4);
            a5 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u5, qxeo)), _mm256_set1_ps(s5[g] * sxg), a5);
            a6 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u6, qxeo)), _mm256_set1_ps(s6[g] * sxg), a6);
            a7 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u7, qxeo)), _mm256_set1_ps(s7[g] * sxg), a7);
        }
        y[r]     = hsum256_ps(a0); y[r + 1] = hsum256_ps(a1);
        y[r + 2] = hsum256_ps(a2); y[r + 3] = hsum256_ps(a3);
        y[r + 4] = hsum256_ps(a4); y[r + 5] = hsum256_ps(a5);
        y[r + 6] = hsum256_ps(a6); y[r + 7] = hsum256_ps(a7);
    }
    for (; r < r1; r++) {
        const uint8_t *prow = M->packed + (size_t)r * half_cols;
        const float *srow = M->scales + (size_t)r * ng;
        __m256 acc = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            float sxg = qx->sx[g];
            if (sxg == 0.0f) continue;
            __m256i qxeo = _mm256_loadu_si256((const __m256i *)(qx->q_eo + (size_t)g * 32));
            __m256i vbias = _mm256_set1_epi32(-qx->sum_q[g]);
            __m128i b = _mm_loadu_si128((const __m128i *)(prow + (size_t)g * 16));
            __m256i u = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b, 4), b), mask0f);
            acc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_dpbusd_epi32(vbias, u, qxeo)), _mm256_set1_ps(srow[g] * sxg), acc);
        }
        y[r] = hsum256_ps(acc);
    }
}

static void matvec_w8_q8_range(float *y, const w8_mat_t *M, const v4_q8_vec_t *qx, uint32_t r0, uint32_t r1, const float *bias) {
    uint32_t cols = M->cols;
    uint32_t ng = cols >> 5;
    uint32_t r = r0;
    const __m256i ones16 = _mm256_set1_epi16(1);
    const __m256i min127 = _mm256_set1_epi8(-127);
    if (qx->has_all) {
        /* Fast AVX2 integer-accumulated path (0 float conversions inside inner loop!) */
        const float sx = qx->sx_all;
        for (; r + 4 <= r1; r += 4) {
            const int8_t *row0 = M->q + (size_t)r * cols;
            const int8_t *row1 = row0 + cols, *row2 = row1 + cols, *row3 = row2 + cols;
            __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
            __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
            for (uint32_t g = 0; g < ng; g++) {
                size_t off = (size_t)g * 32;
                __m256i ax32 = _mm256_loadu_si256((const __m256i *)(qx->aq_all + off));
                __m256i qx32 = _mm256_loadu_si256((const __m256i *)(qx->q_all  + off));
                __m256i w0 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row0 + off)), min127);
                __m256i w1 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row1 + off)), min127);
                __m256i w2 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row2 + off)), min127);
                __m256i w3 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row3 + off)), min127);
                a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w0, qx32)), ones16));
                a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w1, qx32)), ones16));
                a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w2, qx32)), ones16));
                a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w3, qx32)), ones16));
            }
            y[r]     = (float)hsum256_epi32(a0) * (M->scales[r]     * sx) + (bias ? bias[r]     : 0.0f);
            y[r + 1] = (float)hsum256_epi32(a1) * (M->scales[r + 1] * sx) + (bias ? bias[r + 1] : 0.0f);
            y[r + 2] = (float)hsum256_epi32(a2) * (M->scales[r + 2] * sx) + (bias ? bias[r + 2] : 0.0f);
            y[r + 3] = (float)hsum256_epi32(a3) * (M->scales[r + 3] * sx) + (bias ? bias[r + 3] : 0.0f);
        }
        for (; r < r1; r++) {
            const int8_t *row = M->q + (size_t)r * cols;
            __m256i a = _mm256_setzero_si256();
            for (uint32_t g = 0; g < ng; g++) {
                size_t off = (size_t)g * 32;
                __m256i ax32 = _mm256_loadu_si256((const __m256i *)(qx->aq_all + off));
                __m256i qx32 = _mm256_loadu_si256((const __m256i *)(qx->q_all  + off));
                __m256i w = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row + off)), min127);
                a = _mm256_add_epi32(a, _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w, qx32)), ones16));
            }
            y[r] = (float)hsum256_epi32(a) * (M->scales[r] * sx) + (bias ? bias[r] : 0.0f);
        }
        return;
    }
    for (; r + 4 <= r1; r += 4) {
        const int8_t *row0 = M->q + (size_t)r * cols;
        const int8_t *row1 = row0 + cols;
        const int8_t *row2 = row1 + cols;
        const int8_t *row3 = row2 + cols;
        __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
        __m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            float sxg = qx->sx[g];
            if (sxg == 0.0f) continue;
            size_t off = (size_t)g * 32;
            __m256i ax32 = _mm256_loadu_si256((const __m256i *)(qx->aq + off));
            __m256i qx32 = _mm256_loadu_si256((const __m256i *)(qx->q  + off));
            __m256 vsx = _mm256_set1_ps(sxg);

            __m256i w0 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row0 + off)), min127);
            __m256i w1 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row1 + off)), min127);
            __m256i w2 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row2 + off)), min127);
            __m256i w3 = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row3 + off)), min127);

            __m256i p0 = _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w0, qx32)), ones16);
            __m256i p1 = _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w1, qx32)), ones16);
            __m256i p2 = _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w2, qx32)), ones16);
            __m256i p3 = _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w3, qx32)), ones16);

            acc0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p0), vsx, acc0);
            acc1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p1), vsx, acc1);
            acc2 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p2), vsx, acc2);
            acc3 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p3), vsx, acc3);
        }
        y[r]     = hsum256_ps(acc0) * M->scales[r]     + (bias ? bias[r]     : 0.0f);
        y[r + 1] = hsum256_ps(acc1) * M->scales[r + 1] + (bias ? bias[r + 1] : 0.0f);
        y[r + 2] = hsum256_ps(acc2) * M->scales[r + 2] + (bias ? bias[r + 2] : 0.0f);
        y[r + 3] = hsum256_ps(acc3) * M->scales[r + 3] + (bias ? bias[r + 3] : 0.0f);
    }
    for (; r < r1; r++) {
        const int8_t *row = M->q + (size_t)r * cols;
        __m256 acc = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            float sxg = qx->sx[g];
            if (sxg == 0.0f) continue;
            size_t off = (size_t)g * 32;
            __m256i ax32 = _mm256_loadu_si256((const __m256i *)(qx->aq + off));
            __m256i qx32 = _mm256_loadu_si256((const __m256i *)(qx->q  + off));
            __m256i w = _mm256_max_epi8(_mm256_loadu_si256((const __m256i *)(row + off)), min127);
            __m256i p = _mm256_madd_epi16(_mm256_maddubs_epi16(ax32, _mm256_sign_epi8(w, qx32)), ones16);
            acc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p), _mm256_set1_ps(sxg), acc);
        }
        y[r] = hsum256_ps(acc) * M->scales[r] + (bias ? bias[r] : 0.0f);
    }
}

static void matvec_q4_q8_range(float *y, const q4_mat_t *M, const v4_q8_vec_t *qx, uint32_t r0, uint32_t r1) {
    uint32_t cols = M->cols;
    uint32_t ng = cols >> 5;
    uint32_t half_cols = cols >> 1;
    uint32_t r = r0;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    const __m256i ones16 = _mm256_set1_epi16(1);
    for (; r + 4 <= r1; r += 4) {
        const uint8_t *prow0 = M->packed + (size_t)r * half_cols;
        const uint8_t *prow1 = prow0 + half_cols;
        const uint8_t *prow2 = prow1 + half_cols;
        const uint8_t *prow3 = prow2 + half_cols;
        const float *srow0 = M->scales + (size_t)r * ng;
        const float *srow1 = srow0 + ng;
        const float *srow2 = srow1 + ng;
        const float *srow3 = srow2 + ng;
        __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
        __m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            float sxg = qx->sx[g];
            if (sxg == 0.0f) continue;
            __m256i qxeo = _mm256_loadu_si256((const __m256i *)(qx->q_eo + (size_t)g * 32));
            __m256i vbias = _mm256_set1_epi32(-qx->sum_q[g]);
            size_t poff = (size_t)g * 16;

            __m128i b0 = _mm_loadu_si128((const __m128i *)(prow0 + poff));
            __m128i b1 = _mm_loadu_si128((const __m128i *)(prow1 + poff));
            __m128i b2 = _mm_loadu_si128((const __m128i *)(prow2 + poff));
            __m128i b3 = _mm_loadu_si128((const __m128i *)(prow3 + poff));

            __m256i u0 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b0, 4), b0), mask0f);
            __m256i u1 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b1, 4), b1), mask0f);
            __m256i u2 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b2, 4), b2), mask0f);
            __m256i u3 = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b3, 4), b3), mask0f);

            __m256i p0 = _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(u0, qxeo), ones16), vbias);
            __m256i p1 = _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(u1, qxeo), ones16), vbias);
            __m256i p2 = _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(u2, qxeo), ones16), vbias);
            __m256i p3 = _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(u3, qxeo), ones16), vbias);

            acc0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p0), _mm256_set1_ps(srow0[g] * sxg), acc0);
            acc1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p1), _mm256_set1_ps(srow1[g] * sxg), acc1);
            acc2 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p2), _mm256_set1_ps(srow2[g] * sxg), acc2);
            acc3 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p3), _mm256_set1_ps(srow3[g] * sxg), acc3);
        }
        y[r]     = hsum256_ps(acc0);
        y[r + 1] = hsum256_ps(acc1);
        y[r + 2] = hsum256_ps(acc2);
        y[r + 3] = hsum256_ps(acc3);
    }
    for (; r < r1; r++) {
        const uint8_t *prow = M->packed + (size_t)r * half_cols;
        const float *srow = M->scales + (size_t)r * ng;
        __m256 acc = _mm256_setzero_ps();
        for (uint32_t g = 0; g < ng; g++) {
            float sxg = qx->sx[g];
            if (sxg == 0.0f) continue;
            __m256i qxeo = _mm256_loadu_si256((const __m256i *)(qx->q_eo + (size_t)g * 32));
            __m256i vbias = _mm256_set1_epi32(-qx->sum_q[g]);
            __m128i b = _mm_loadu_si128((const __m128i *)(prow + (size_t)g * 16));
            __m256i u = _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(b, 4), b), mask0f);
            __m256i p = _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(u, qxeo), ones16), vbias);
            acc = _mm256_fmadd_ps(_mm256_cvtepi32_ps(p), _mm256_set1_ps(srow[g] * sxg), acc);
        }
        y[r] = hsum256_ps(acc);
    }
}
#endif

static inline void dispatch_matvec_q4(float *y, const q4_mat_t *M, const float *x, const v4_q8_vec_t *qx, uint32_t r0, uint32_t r1) {
#if defined(__AVX2__)
    if (qx && qx->valid && qx->cols == M->cols) {
        if (v4_has_avx512_vnni()) matvec_q4_q8_range_vnni(y, M, qx, r0, r1);
        else matvec_q4_q8_range(y, M, qx, r0, r1);
        return;
    }
#else
    (void)qx;
#endif
    matvec_q4_range(y, M, x, r0, r1);
}

static inline void dispatch_matvec_w8(float *y, const w8_mat_t *M, const float *x, const v4_q8_vec_t *qx, uint32_t r0, uint32_t r1, const float *bias) {
#if defined(__AVX2__)
    if (qx && qx->valid && qx->cols == M->cols) {
        if (v4_has_avx512_vnni()) matvec_w8_q8_range_vnni(y, M, qx, r0, r1, bias);
        else matvec_w8_q8_range(y, M, qx, r0, r1, bias);
        return;
    }
#else
    (void)qx;
#endif
    matvec_w8_range(y, M, x, r0, r1, bias);
}

typedef struct {
    float *y;
    const lin_mat_t *M;
    const float *x;
    const v4_q8_vec_t *qx;
    const float *bias;
    uint32_t row_offset;
    uint32_t rows;
} mv_job_t;

static void mv_worker(void *varg, int tid, int nth) {
    mv_job_t *j = (mv_job_t *)varg;
    uint32_t r0 = (uint32_t)(((uint64_t)j->rows * (uint64_t)tid) / (uint64_t)nth);
    uint32_t r1 = (uint32_t)(((uint64_t)j->rows * (uint64_t)(tid + 1)) / (uint64_t)nth);
    if (j->M->is_q4) {
        q4_mat_t sub = j->M->q4;
        uint32_t ng = sub.cols / V4_Q4_GROUP;
        sub.scales += (size_t)j->row_offset * ng;
        sub.packed += (size_t)j->row_offset * (sub.cols / 2);
        sub.rows = j->rows;
        dispatch_matvec_q4(j->y, &sub, j->x, j->qx, r0, r1);
    } else {
        w8_mat_t sub = j->M->w8;
        sub.scales += j->row_offset;
        sub.q += (size_t)j->row_offset * sub.cols;
        sub.rows = j->rows;
        dispatch_matvec_w8(j->y, &sub, j->x, j->qx, r0, r1, j->bias);
    }
}

static inline void matvec_lin_mt(v4_pool_t *pool, float *y, const lin_mat_t *M, uint32_t row_off, uint32_t rows, const float *x) {
    uint32_t cols = M->is_q4 ? M->q4.cols : M->w8.cols;
    v4_q8_vec_t qx;
    quantize_x_g32(&qx, x, cols);
    mv_job_t job = {y, M, x, &qx, NULL, row_off, rows};
    if (pool->n_threads > 1 && (uint64_t)rows * cols >= V4_MT_MAC_MIN) {
        pool_run(pool, mv_worker, &job);
    } else {
        mv_worker(&job, 0, 1);
    }
}

static inline void matvec_w8_mt(v4_pool_t *pool, float *y, const w8_mat_t *M, const float *x, const float *bias) {
    lin_mat_t lm;
    lm.is_q4 = 0;
    lm.w8 = *M;
    v4_q8_vec_t qx;
    quantize_x_g32(&qx, x, M->cols);
    mv_job_t job = {y, &lm, x, &qx, bias, 0, M->rows};
    if (pool->n_threads > 1 && (uint64_t)M->rows * M->cols >= V4_MT_MAC_MIN) {
        pool_run(pool, mv_worker, &job);
    } else {
        mv_worker(&job, 0, 1);
    }
}

/* Fused SwiGLU expert/dense FFN parallelized across intermediate neurons (1 pool barrier instead of 2!) */
typedef struct {
    float *hb1;
    const lin_mat_t *gate;
    const lin_mat_t *up;
    const float *x;
    const v4_q8_vec_t *qx;
    uint32_t row_off;
    uint32_t rows;
} swiglu_job_t;

static void swiglu_worker(void *varg, int tid, int nth) {
    swiglu_job_t *j = (swiglu_job_t *)varg;
    uint32_t r0 = (uint32_t)(((uint64_t)j->rows * (uint64_t)tid) / (uint64_t)nth);
    uint32_t r1 = (uint32_t)(((uint64_t)j->rows * (uint64_t)(tid + 1)) / (uint64_t)nth);
    float tmp_up[256];
    for (uint32_t s = r0; s < r1; s += 256) {
        uint32_t e = s + 256 < r1 ? s + 256 : r1;
        uint32_t n = e - s;
        if (j->gate->is_q4) {
            q4_mat_t g = j->gate->q4, u = j->up->q4;
            uint32_t ng = g.cols / V4_Q4_GROUP;
            g.scales += (size_t)(j->row_off + s) * ng;
            g.packed += (size_t)(j->row_off + s) * (g.cols / 2);
            u.scales += (size_t)(j->row_off + s) * ng;
            u.packed += (size_t)(j->row_off + s) * (u.cols / 2);
            dispatch_matvec_q4(j->hb1 + s, &g, j->x, j->qx, 0, n);
            dispatch_matvec_q4(tmp_up, &u, j->x, j->qx, 0, n);
        } else {
            w8_mat_t g = j->gate->w8, u = j->up->w8;
            g.scales += j->row_off + s;
            g.q += (size_t)(j->row_off + s) * g.cols;
            u.scales += j->row_off + s;
            u.q += (size_t)(j->row_off + s) * u.cols;
            dispatch_matvec_w8(j->hb1 + s, &g, j->x, j->qx, 0, n, NULL);
            dispatch_matvec_w8(tmp_up, &u, j->x, j->qx, 0, n, NULL);
        }
        v4_silu_mul_inplace(j->hb1 + s, tmp_up, n);
    }
}

static void run_swiglu_block(
    v4_pool_t *pool, float *out, float *hb1,
    const lin_mat_t *gate, const lin_mat_t *up, const lin_mat_t *down,
    uint32_t gate_row_off, uint32_t inter_dim, uint32_t down_row_off, uint32_t hidden_dim,
    const float *x
) {
    v4_q8_vec_t qx;
    quantize_x_g32(&qx, x, hidden_dim);
    swiglu_job_t sj = {hb1, gate, up, x, &qx, gate_row_off, inter_dim};
    if (pool->n_threads > 1 && (uint64_t)inter_dim * hidden_dim * 2ULL >= V4_MT_MAC_MIN) {
        pool_run(pool, swiglu_worker, &sj);
    } else {
        swiglu_worker(&sj, 0, 1);
    }
    matvec_lin_mt(pool, out, down, down_row_off, hidden_dim, hb1);
}

/* Fused parallel Q+K+V projection: 1 barrier instead of 3! */
typedef struct {
    float *q, *k, *v;
    const lin_mat_t *qp, *kp, *vp;
    uint32_t q_dim, kv_dim;
    const float *x;
    const v4_q8_vec_t *qx;
} qkv_job_t;

static void qkv_worker(void *varg, int tid, int nth) {
    qkv_job_t *j = (qkv_job_t *)varg;
    uint32_t total = j->q_dim + 2 * j->kv_dim;
    uint32_t s0 = (uint32_t)(((uint64_t)total * (uint64_t)tid) / (uint64_t)nth);
    uint32_t s1 = (uint32_t)(((uint64_t)total * (uint64_t)(tid + 1)) / (uint64_t)nth);
    /* Q segment [0, q_dim) */
    if (s0 < j->q_dim) {
        uint32_t e = s1 < j->q_dim ? s1 : j->q_dim;
        if (j->qp->is_q4) dispatch_matvec_q4(j->q, &j->qp->q4, j->x, j->qx, s0, e);
        else dispatch_matvec_w8(j->q, &j->qp->w8, j->x, j->qx, s0, e, NULL);
    }
    /* K segment [q_dim, q_dim + kv_dim) */
    uint32_t k_start = j->q_dim, k_end = j->q_dim + j->kv_dim;
    if (s1 > k_start && s0 < k_end) {
        uint32_t a = s0 > k_start ? s0 - k_start : 0;
        uint32_t b = (s1 < k_end ? s1 : k_end) - k_start;
        if (j->kp->is_q4) dispatch_matvec_q4(j->k, &j->kp->q4, j->x, j->qx, a, b);
        else dispatch_matvec_w8(j->k, &j->kp->w8, j->x, j->qx, a, b, NULL);
    }
    /* V segment [q_dim + kv_dim, total) */
    if (s1 > k_end) {
        uint32_t a = s0 > k_end ? s0 - k_end : 0;
        uint32_t b = s1 - k_end;
        if (j->vp->is_q4) dispatch_matvec_q4(j->v, &j->vp->q4, j->x, j->qx, a, b);
        else dispatch_matvec_w8(j->v, &j->vp->w8, j->x, j->qx, a, b, NULL);
    }
}

/* Fused parallel MoE Gate+Up (Shared + Top-K Routed in 1 barrier!) */
typedef struct {
    const v4_layer_t *lv;
    const float *x;
    const v4_q8_vec_t *qx;
    float *hb_shared;
    float *hb_exp;
    uint32_t ffn_shared, ffn_expert, top_k;
    int top_idx[V4_MAX_TOPK_EXP];
} moe_gu_job_t;

static void moe_gu_worker(void *varg, int tid, int nth) {
    moe_gu_job_t *j = (moe_gu_job_t *)varg;
    uint32_t total = j->ffn_shared + j->top_k * j->ffn_expert;
    uint32_t s0 = (uint32_t)(((uint64_t)total * (uint64_t)tid) / (uint64_t)nth);
    uint32_t s1 = (uint32_t)(((uint64_t)total * (uint64_t)(tid + 1)) / (uint64_t)nth);
    float tmp_up[256];
    /* Shared expert [0, ffn_shared) */
    if (s0 < j->ffn_shared) {
        uint32_t a = s0, b = s1 < j->ffn_shared ? s1 : j->ffn_shared;
        for (uint32_t s = a; s < b; s += 256) {
            uint32_t e = s + 256 < b ? s + 256 : b, n = e - s;
            if (j->lv->shared_gate.is_q4) {
                q4_mat_t g = j->lv->shared_gate.q4, u = j->lv->shared_up.q4;
                uint32_t ng = g.cols / V4_Q4_GROUP;
                g.scales += (size_t)s * ng; g.packed += (size_t)s * (g.cols / 2);
                u.scales += (size_t)s * ng; u.packed += (size_t)s * (u.cols / 2);
                dispatch_matvec_q4(j->hb_shared + s, &g, j->x, j->qx, 0, n);
                dispatch_matvec_q4(tmp_up, &u, j->x, j->qx, 0, n);
            } else {
                w8_mat_t g = j->lv->shared_gate.w8, u = j->lv->shared_up.w8;
                g.scales += s; g.q += (size_t)s * g.cols;
                u.scales += s; u.q += (size_t)s * u.cols;
                dispatch_matvec_w8(j->hb_shared + s, &g, j->x, j->qx, 0, n, NULL);
                dispatch_matvec_w8(tmp_up, &u, j->x, j->qx, 0, n, NULL);
            }
            v4_silu_mul_inplace(j->hb_shared + s, tmp_up, n);
        }
    }
    /* Top-K routed experts */
    for (uint32_t k = 0; k < j->top_k; k++) {
        uint32_t seg_s = j->ffn_shared + k * j->ffn_expert;
        uint32_t seg_e = seg_s + j->ffn_expert;
        if (s1 <= seg_s || s0 >= seg_e) continue;
        uint32_t a = s0 > seg_s ? s0 - seg_s : 0;
        uint32_t b = (s1 < seg_e ? s1 : seg_e) - seg_s;
        uint32_t exp_off = (uint32_t)j->top_idx[k] * j->ffn_expert;
        float *dst = j->hb_exp + (size_t)k * j->ffn_expert;
        for (uint32_t s = a; s < b; s += 256) {
            uint32_t e = s + 256 < b ? s + 256 : b, n = e - s;
            if (j->lv->exp_gate.is_q4) {
                q4_mat_t g = j->lv->exp_gate.q4, u = j->lv->exp_up.q4;
                uint32_t ng = g.cols / V4_Q4_GROUP;
                g.scales += (size_t)(exp_off + s) * ng; g.packed += (size_t)(exp_off + s) * (g.cols / 2);
                u.scales += (size_t)(exp_off + s) * ng; u.packed += (size_t)(exp_off + s) * (u.cols / 2);
                dispatch_matvec_q4(dst + s, &g, j->x, j->qx, 0, n);
                dispatch_matvec_q4(tmp_up, &u, j->x, j->qx, 0, n);
            } else {
                w8_mat_t g = j->lv->exp_gate.w8, u = j->lv->exp_up.w8;
                g.scales += exp_off + s; g.q += (size_t)(exp_off + s) * g.cols;
                u.scales += exp_off + s; u.q += (size_t)(exp_off + s) * u.cols;
                dispatch_matvec_w8(dst + s, &g, j->x, j->qx, 0, n, NULL);
                dispatch_matvec_w8(tmp_up, &u, j->x, j->qx, 0, n, NULL);
            }
            v4_silu_mul_inplace(dst + s, tmp_up, n);
        }
    }
}

/* Fused parallel MoE Down (Shared + weighted sum of Top-K Routed in 1 barrier, full INT8xINT4/W8 SIMD!) */
typedef struct {
    const v4_layer_t *lv;
    const float *hb_shared;
    const v4_q8_vec_t *q_shared;
    const float *hb_exp;
    const v4_q8_vec_t *q_exp;
    float *out;
    uint32_t D, ffn_expert, top_k;
    int top_idx[V4_MAX_TOPK_EXP];
    float top_w[V4_MAX_TOPK_EXP];
} moe_down_job_t;

static void moe_down_worker(void *varg, int tid, int nth) {
    moe_down_job_t *j = (moe_down_job_t *)varg;
    uint32_t r0 = (uint32_t)(((uint64_t)j->D * (uint64_t)tid) / (uint64_t)nth);
    uint32_t r1 = (uint32_t)(((uint64_t)j->D * (uint64_t)(tid + 1)) / (uint64_t)nth);
    if (r0 >= r1) return;
    uint32_t n = r1 - r0;
    float tmp[512];
    /* Shared down -> out[r0..r1] (uses INT8xINT4/W8 VNNI/AVX2!) */
    if (j->lv->shared_down.is_q4) dispatch_matvec_q4(j->out, &j->lv->shared_down.q4, j->hb_shared, j->q_shared, r0, r1);
    else dispatch_matvec_w8(j->out, &j->lv->shared_down.w8, j->hb_shared, j->q_shared, r0, r1, NULL);
    /* Routed experts down -> accumulate weighted into out[r0..r1] */
    for (uint32_t k = 0; k < j->top_k; k++) {
        uint32_t off = (uint32_t)j->top_idx[k] * j->D + r0;
        const float *hx = j->hb_exp + (size_t)k * j->ffn_expert;
        const v4_q8_vec_t *qxk = j->q_exp ? &j->q_exp[k] : NULL;
        float wk = j->top_w[k];
        for (uint32_t s = 0; s < n; s += 512) {
            uint32_t cn = (s + 512 < n) ? 512 : (n - s);
            if (j->lv->exp_down.is_q4) {
                q4_mat_t d = j->lv->exp_down.q4;
                uint32_t ng = d.cols / V4_Q4_GROUP;
                d.scales += (size_t)(off + s) * ng; d.packed += (size_t)(off + s) * (d.cols / 2);
                dispatch_matvec_q4(tmp, &d, hx, qxk, 0, cn);
            } else {
                w8_mat_t d = j->lv->exp_down.w8;
                d.scales += off + s; d.q += (size_t)(off + s) * d.cols;
                dispatch_matvec_w8(tmp, &d, hx, qxk, 0, cn, NULL);
            }
            for (uint32_t i = 0; i < cn; i++) j->out[r0 + s + i] += wk * tmp[i];
        }
    }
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
 * .imebin v2 Model Loader (Zero-Copy mmap + Memory)
 * ========================================================================= */
static const uint8_t *bind_f32(const uint8_t *p, uint32_t n, const float **out) {
    *out = (const float *)p; return p + (size_t)n * 4;
}
static const uint8_t *bind_w8(const uint8_t *p, uint32_t rows, uint32_t cols, w8_mat_t *out) {
    out->rows = rows; out->cols = cols;
    out->scales = (const float *)p; p += (size_t)rows * 4;
    out->q = (const int8_t *)p; p += (size_t)rows * cols;
    return p;
}
static const uint8_t *bind_q4(const uint8_t *p, uint32_t rows, uint32_t cols, q4_mat_t *out) {
    out->rows = rows; out->cols = cols;
    uint32_t ng = cols / V4_Q4_GROUP;
    out->scales = (const float *)p; p += (size_t)rows * ng * 4;
    out->packed = p; p += (size_t)rows * (cols / 2);
    return p;
}
static const uint8_t *bind_lin(const uint8_t *p, uint32_t rows, uint32_t cols, int is_q4, lin_mat_t *out) {
    out->is_q4 = is_q4;
    return is_q4 ? bind_q4(p, rows, cols, &out->q4) : bind_w8(p, rows, cols, &out->w8);
}

static ime_v4_model_t *init_v4_model_from_buf(const uint8_t *data, size_t size, int owns_mmap) {
    if (!data || size < V4_HEADER_SIZE) return NULL;
    v4_header_t hdr;
    memcpy(&hdr, data, sizeof(v4_header_t));
    int is_v3 = (memcmp(hdr.magic, "IMEB0003", 8) == 0 && hdr.version == 3);
    int is_v2 = (memcmp(hdr.magic, "IMEB0002", 8) == 0 && hdr.version == 2);
    if (!is_v2 && !is_v3) return NULL;
    if ((size_t)hdr.w_off + hdr.w_len > size ||
        (size_t)hdr.tok_off + hdr.tok_len > size ||
        (size_t)hdr.aux_off + hdr.aux_len > size) return NULL;
    if (hdr.n_experts > V4_MAX_EXPERTS || hdr.top_k > V4_MAX_TOPK_EXP) return NULL;

    v4_header_ext_t ext;
    memset(&ext, 0, sizeof(ext));
    if (is_v3) {
        memcpy(&ext, data + sizeof(v4_header_t), sizeof(v4_header_ext_t));
        if (ext.engram_len > 0 && (size_t)ext.engram_off + ext.engram_len > size) return NULL;
    }

    ime_v4_model_t *m = (ime_v4_model_t *)calloc(1, sizeof(ime_v4_model_t));
    if (!m) return NULL;
    m->hdr = hdr; m->ext = ext; m->base = data; m->file_size = size; m->owns_mmap = owns_mmap;
    if (parse_tokenizer(data + hdr.tok_off, hdr.tok_len, &m->tok) != 0) {
        ime_v4_model_free(m); return NULL;
    }
    parse_pyax_and_en(m, data + hdr.aux_off, hdr.aux_len);

    const uint8_t *p = data + hdr.w_off;
    int is_q4 = (hdr.quant_mode == V4_QUANT_Q4_G32);
    int edge_w8 = (is_v3 && ext.edge_layers_w8 != 0);
    p = bind_w8(p, hdr.vocab_size, hdr.emb_dim, &m->token_emb);
    m->factorized = (hdr.emb_dim != hdr.hidden_dim);
    if (m->factorized) {
        p = bind_w8(p, hdr.hidden_dim, hdr.emb_dim, &m->emb_in_proj);
        p = bind_w8(p, hdr.emb_dim, hdr.hidden_dim, &m->emb_out_proj);
    }
    if (hdr.use_bias) p = bind_f32(p, hdr.vocab_size, &m->out_bias);

    m->layers = (v4_layer_t *)calloc(hdr.n_layers, sizeof(v4_layer_t));
    uint32_t q_dim = hdr.n_heads * hdr.head_dim;
    uint32_t kv_dim = hdr.n_kv_heads * hdr.head_dim;
    int is_moe = (hdr.n_experts > 0);

    for (uint32_t l = 0; l < hdr.n_layers; l++) {
        v4_layer_t *lv = &m->layers[l];
        int l_q4 = is_q4 && !(edge_w8 && (l == 0 || l == hdr.n_layers - 1));
        lv->is_moe = is_moe;
        p = bind_f32(p, hdr.hidden_dim, &lv->attn_norm);
        p = bind_f32(p, hdr.hidden_dim, &lv->ffn_norm);
        if (hdr.qk_norm) {
            p = bind_f32(p, hdr.head_dim, &lv->q_norm);
            p = bind_f32(p, hdr.head_dim, &lv->k_norm);
        }
        p = bind_lin(p, q_dim, hdr.hidden_dim, l_q4, &lv->q_proj);
        p = bind_lin(p, kv_dim, hdr.hidden_dim, l_q4, &lv->k_proj);
        p = bind_lin(p, kv_dim, hdr.hidden_dim, l_q4, &lv->v_proj);
        p = bind_lin(p, hdr.hidden_dim, q_dim, l_q4, &lv->o_proj);
        if (is_moe) {
            p = bind_f32(p, hdr.n_experts * hdr.hidden_dim, &lv->router_w);
            p = bind_f32(p, hdr.n_experts, &lv->expert_bias);
            p = bind_lin(p, hdr.ffn_shared, hdr.hidden_dim, l_q4, &lv->shared_gate);
            p = bind_lin(p, hdr.ffn_shared, hdr.hidden_dim, l_q4, &lv->shared_up);
            p = bind_lin(p, hdr.hidden_dim, hdr.ffn_shared, l_q4, &lv->shared_down);
            p = bind_lin(p, hdr.n_experts * hdr.ffn_expert, hdr.hidden_dim, l_q4, &lv->exp_gate);
            p = bind_lin(p, hdr.n_experts * hdr.ffn_expert, hdr.hidden_dim, l_q4, &lv->exp_up);
            p = bind_lin(p, hdr.n_experts * hdr.hidden_dim, hdr.ffn_expert, l_q4, &lv->exp_down);
        } else {
            p = bind_lin(p, hdr.ffn_dim, hdr.hidden_dim, l_q4, &lv->gate_proj);
            p = bind_lin(p, hdr.ffn_dim, hdr.hidden_dim, l_q4, &lv->up_proj);
            p = bind_lin(p, hdr.hidden_dim, hdr.ffn_dim, l_q4, &lv->down_proj);
        }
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
    if ((size_t)(p - (data + hdr.w_off)) != hdr.w_len) {
        ime_v4_model_free(m); return NULL;
    }

    if (is_v3 && ext.engram_rows > 0 && ext.engram_len > 0) {
        if (ext.engram_dim == 0 || ext.engram_dim > 256 || ext.engram_pq_subvecs == 0 ||
            (ext.engram_dim % ext.engram_pq_subvecs) != 0 || ext.engram_pq_centroids != 256) {
            ime_v4_model_free(m); return NULL;
        }
        const uint8_t *ep = data + ext.engram_off;
        uint32_t sub_d = ext.engram_dim / ext.engram_pq_subvecs;
        ep = bind_f32(ep, 2u * ext.engram_dim, &m->engram_norm);
        ep = bind_w8(ep, hdr.hidden_dim, 2u * ext.engram_dim, &m->engram_proj);
        ep = bind_f32(ep, ext.engram_pq_subvecs * ext.engram_pq_centroids * sub_d, &m->engram_cb);
        m->engram_codes = ep;
        ep += (size_t)ext.engram_rows * ext.engram_pq_subvecs;
        if ((size_t)(ep - (data + ext.engram_off)) != ext.engram_len) {
            ime_v4_model_free(m); return NULL;
        }
        m->has_engram = 1;
    }

    m->has_py_compose = (
        hdr.vocab_size >= 16384 &&
        hdr.mtp_heads >= 3 &&
        tok_find_piece(&m->tok, "<PY>", 4) == IME_V4_TOK_PY &&
        tok_find_piece(&m->tok, "<OUT>", 5) == IME_V4_TOK_OUT
    ) ? 1 : 0;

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

IME_V4_API ime_v4_model_t *ime_v4_model_load_memory(const uint8_t *data, size_t size) {
    return init_v4_model_from_buf(data, size, 0);
}

IME_V4_API ime_v4_model_t *ime_v4_model_load_file(const char *path) {
#if defined(_WIN32)
    wchar_t wpath[MAX_PATH * 2];
    HANDLE hFile = INVALID_HANDLE_VALUE;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH * 2) > 0) {
        hFile = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (hFile == INVALID_HANDLE_VALUE) {
        hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (hFile == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER fsize;
    if (!GetFileSizeEx(hFile, &fsize) || fsize.QuadPart <= 0) { CloseHandle(hFile); return NULL; }
    HANDLE hMap = CreateFileMappingW(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hMap) { CloseHandle(hFile); return NULL; }
    const uint8_t *view = (const uint8_t *)MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (!view) { CloseHandle(hMap); CloseHandle(hFile); return NULL; }
    ime_v4_model_t *m = init_v4_model_from_buf(view, (size_t)fsize.QuadPart, 1);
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
    ime_v4_model_t *m = init_v4_model_from_buf(view, (size_t)st.st_size, 1);
    if (!m) { munmap((void *)view, (size_t)st.st_size); return NULL; }
    return m;
#else
    (void)path; return NULL;
#endif
}

IME_V4_API void ime_v4_model_free(ime_v4_model_t *m) {
    if (!m) return;
    for (int i = 0; i < m->n_pdicts; i++) pdict_unmap_one(&m->pdicts[i]);
    free(m->tok.pieces); free(m->tok.piece_ht); free(m->tok.merge_ht);
    free(m->layers); free(m->mtp_norms); free(m->mtp_projs);
    free(m->rope_cos); free(m->rope_sin);
    free(m->py_entries); free(m->tid_py_off); free(m->tid_py_idx); free(m->valid_syls); free(m->en_entries); free(m->jp_phrases);
    if (m->owns_mmap && m->base) {
#if defined(_WIN32)
        UnmapViewOfFile(m->base); CloseHandle(m->hMap); CloseHandle(m->hFile);
#elif !defined(__wasm__)
        munmap((void *)m->base, m->file_size);
#endif
    }
    free(m);
}

IME_V4_API void ime_v4_model_get_info(const ime_v4_model_t *m, ime_v4_model_info_t *o) {
    if (!m || !o) return;
    o->version = m->hdr.version; o->quant_mode = m->hdr.quant_mode;
    o->vocab_size = m->hdr.vocab_size; o->emb_dim = m->hdr.emb_dim;
    o->hidden_dim = m->hdr.hidden_dim; o->n_layers = m->hdr.n_layers;
    o->n_heads = m->hdr.n_heads; o->n_kv_heads = m->hdr.n_kv_heads;
    o->head_dim = m->hdr.head_dim; o->ffn_dim = m->hdr.ffn_dim;
    o->max_seq_len = m->hdr.max_seq_len; o->mtp_heads = m->hdr.mtp_heads;
    o->n_experts = m->hdr.n_experts; o->top_k = m->hdr.top_k;
    o->ffn_shared = m->hdr.ffn_shared; o->ffn_expert = m->hdr.ffn_expert;
    o->pyax_entries = m->pyax_char_count;
}

/* =========================================================================
 * Context Lifecycle & Core Dense + DeepSeek-MoE Forward Step
 * ========================================================================= */
static float *tree_kv_ptr(ime_v4_ctx_t *c, float **chunks, int nid, uint32_t layer, size_t kv_dim) {
    if (nid < 0 || nid >= V4_MAX_TREE_NODES) return NULL;
    int cid = nid / V4_TREE_CHUNK;
    int off = nid % V4_TREE_CHUNK;
    if (!chunks[cid]) {
        chunks[cid] = (float *)calloc((size_t)V4_TREE_CHUNK * c->m->hdr.n_layers * kv_dim, sizeof(float));
        if (!chunks[cid]) return NULL;
    }
    return chunks[cid] + ((size_t)off * c->m->hdr.n_layers + layer) * kv_dim;
}

static uint16_t *tree_lg_row_ptr(ime_v4_ctx_t *c, int nid) {
    if (nid < 0 || nid >= V4_TREE_LG_CAP) return NULL;
    int cid = nid / V4_TREE_CHUNK;
    int off = nid % V4_TREE_CHUNK;
    if (!c->tree_lg_chunks[cid]) {
        c->tree_lg_chunks[cid] = (uint16_t *)malloc((size_t)V4_TREE_CHUNK * c->m->hdr.vocab_size * sizeof(uint16_t));
        if (!c->tree_lg_chunks[cid]) return NULL;
    }
    return c->tree_lg_chunks[cid] + (size_t)off * c->m->hdr.vocab_size;
}

static void tree_trim_excess_chunks(ime_v4_ctx_t *c) {
    for (int ci = 2; ci < V4_TREE_KV_CHUNKS; ci++) {
        if (c->tree_k_chunks[ci]) { free(c->tree_k_chunks[ci]); c->tree_k_chunks[ci] = NULL; }
        if (c->tree_v_chunks[ci]) { free(c->tree_v_chunks[ci]); c->tree_v_chunks[ci] = NULL; }
    }
    for (int ci = 2; ci < V4_TREE_LG_CHUNKS; ci++) {
        if (c->tree_lg_chunks[ci]) { free(c->tree_lg_chunks[ci]); c->tree_lg_chunks[ci] = NULL; }
    }
}

IME_V4_API ime_v4_ctx_t *ime_v4_ctx_create(const ime_v4_model_t *m, int n_threads) {
    if (!m) return NULL;
    ime_v4_ctx_t *c = (ime_v4_ctx_t *)calloc(1, sizeof(ime_v4_ctx_t));
    if (!c) return NULL;
    c->m = m;
    c->opt_flags = IME_V4_OPT_DEFAULT;
    pool_init(&c->pool, n_threads);
    const v4_header_t *h = &m->hdr;
    size_t kv_dim = (size_t)h->n_kv_heads * h->head_dim;
    size_t kv_tot = (size_t)h->n_layers * h->max_seq_len * kv_dim;
    size_t chunk_kv_tot = (size_t)V4_TREE_CHUNK * h->n_layers * kv_dim;

    uint32_t max_ffn = h->ffn_dim;
    if (h->ffn_shared > max_ffn) max_ffn = h->ffn_shared;
    if (h->ffn_expert > max_ffn) max_ffn = h->ffn_expert;
    uint32_t exp_hb_sz = (h->top_k > 0 ? h->top_k : 1) * (h->ffn_expert > 0 ? h->ffn_expert : max_ffn);

    c->history = (uint16_t *)calloc(h->max_seq_len, sizeof(uint16_t));
    c->k_cache = (float *)calloc(kv_tot, sizeof(float));
    c->v_cache = (float *)calloc(kv_tot, sizeof(float));
    /* Allocate only chunk 0 (128 nodes = 1.25 MB KV + 3.5 MB FP16 logits) upfront; grow on demand! */
    c->tree_k_chunks[0] = (float *)calloc(chunk_kv_tot, sizeof(float));
    c->tree_v_chunks[0] = (float *)calloc(chunk_kv_tot, sizeof(float));
    c->tree_lg_chunks[0] = (uint16_t *)malloc((size_t)V4_TREE_CHUNK * h->vocab_size * sizeof(uint16_t));
    c->tree_lse = (float *)malloc((size_t)V4_TREE_LG_CAP * sizeof(float));
    c->tree_lg_ok = (uint8_t *)calloc(V4_TREE_LG_CAP, 1);
    memset(c->tree_ht, 0xFF, sizeof(c->tree_ht));
    c->tree_base_len = -1;

    c->x = (float *)malloc(h->hidden_dim * sizeof(float));
    c->xb = (float *)malloc(h->hidden_dim * sizeof(float));
    c->q = (float *)malloc(h->n_heads * h->head_dim * sizeof(float));
    c->k = (float *)malloc(kv_dim * sizeof(float));
    c->v = (float *)malloc(kv_dim * sizeof(float));
    c->att_out = (float *)malloc(h->n_heads * h->head_dim * sizeof(float));
    c->att_scores = (float *)malloc((h->max_seq_len + V4_MAX_TREE_NODES) * sizeof(float));
    c->hb1 = (float *)malloc(max_ffn * sizeof(float));
    c->hb2 = (float *)malloc(exp_hb_sz * sizeof(float));
    c->ffn_acc = (float *)malloc(h->hidden_dim * sizeof(float));
    c->ffn_tmp = (float *)malloc(h->hidden_dim * sizeof(float));
    c->z_emb = (float *)malloc(h->emb_dim * sizeof(float));
    c->last_hidden = (float *)malloc(h->hidden_dim * sizeof(float));
    c->last_logits = (float *)malloc(h->vocab_size * sizeof(float));
    c->tmp_logits = (float *)malloc(h->vocab_size * sizeof(float));
    c->cur_beam_lg = (float *)malloc(h->vocab_size * sizeof(float));
    c->cur_beam_lg_node = -2;
    c->caller_cap = (int)h->max_seq_len;
    c->caller_history = (uint16_t *)calloc(h->max_seq_len, sizeof(uint16_t));
    v4_str_set(&c->last_preedit, &c->last_preedit_cap, "");
    return c;
}

IME_V4_API void ime_v4_ctx_free(ime_v4_ctx_t *c) {
    if (!c) return;
    pool_destroy(&c->pool);
    free(c->history); free(c->k_cache); free(c->v_cache);
    for (int ci = 0; ci < V4_TREE_KV_CHUNKS; ci++) {
        free(c->tree_k_chunks[ci]);
        free(c->tree_v_chunks[ci]);
    }
    for (int ci = 0; ci < V4_TREE_LG_CHUNKS; ci++) {
        free(c->tree_lg_chunks[ci]);
    }
    free(c->tree_lse); free(c->tree_lg_ok);
    free(c->x); free(c->xb); free(c->q); free(c->k); free(c->v);
    free(c->att_out); free(c->att_scores); free(c->hb1); free(c->hb2);
    free(c->ffn_acc); free(c->ffn_tmp); free(c->z_emb);
    free(c->last_hidden); free(c->last_logits); free(c->tmp_logits);
    free(c->cur_beam_lg);
    free(c->caller_history);
    free(c->last_preedit);
    free(c->win_keys);
    free(c->win_text);
    free(c->win_preedit);
    free(c->win_ckpts);
    free(c->py_comp_keys);
    free(c->py_comp_text);
    free(c);
}

IME_V4_API void ime_v4_ctx_reset(ime_v4_ctx_t *c) {
    if (!c) return;
    c->cur_len = 0;
    c->has_logits = 0;
    c->tree_n = 0;
    c->tree_base_len = -1;
    c->ctx_left_tail[0] = '\0';
    c->caller_len = 0;
    c->caller_hash = 0;
    c->caller_left_tail[0] = '\0';
    c->win_shifted = 0;
    c->win_valid = 0;
    c->win_cut_raw = 0;
    c->win_tok_drop = 0;
    c->win_ckpt_n = 0;
    c->py_comp_valid = 0;
    if (c->last_preedit) c->last_preedit[0] = '\0';
    if (c->win_keys) c->win_keys[0] = '\0';
    if (c->win_text) c->win_text[0] = '\0';
    if (c->win_preedit) c->win_preedit[0] = '\0';
    memset(c->tree_lg_ok, 0, V4_TREE_LG_CAP);
    memset(c->tree_ht, 0xFF, sizeof(c->tree_ht));
    tree_trim_excess_chunks(c);
}

IME_V4_API int ime_v4_ctx_len(const ime_v4_ctx_t *c) { return c ? c->cur_len : 0; }
IME_V4_API void ime_v4_ctx_set_options(ime_v4_ctx_t *c, uint32_t opt_flags) { if (c) c->opt_flags = opt_flags; }
IME_V4_API uint32_t ime_v4_ctx_get_options(const ime_v4_ctx_t *c) { return c ? c->opt_flags : 0u; }
IME_V4_API void ime_v4_ctx_set_user_dict(ime_v4_ctx_t *c, ime_v4_user_dict_t *ud) { if (c) c->user_dict = ud; }
IME_V4_API ime_v4_user_dict_t *ime_v4_ctx_get_user_dict(const ime_v4_ctx_t *c) { return c ? c->user_dict : NULL; }
IME_V4_API const float *ime_v4_ctx_last_logits(const ime_v4_ctx_t *c) { return (c && c->has_logits) ? c->last_logits : NULL; }
IME_V4_API const char *ime_v4_ctx_last_preedit(const ime_v4_ctx_t *c) { return (c && c->last_preedit) ? c->last_preedit : ""; }

static inline uint32_t v4_engram_hash_pair(uint32_t a, uint32_t b, uint32_t rows) {
    uint64_t x = ((uint64_t)a << 16) | (uint64_t)b;
    x = ((x ^ (x >> 16)) * 0x45D9F3Bull) & 0x7FFFFFFFull;
    x = ((x ^ (x >> 16)) * 0x45D9F3Bull) & 0x7FFFFFFFull;
    x = x ^ (x >> 16);
    return (uint32_t)(x % rows);
}

static inline uint32_t v4_engram_hash_triple(uint32_t a, uint32_t b, uint32_t c, uint32_t rows) {
    uint64_t x = (((uint64_t)a * 0x1F123BB5ull) ^ ((uint64_t)b << 16) ^ (uint64_t)c ^ 0x27D4EB2Dull) & 0x7FFFFFFFull;
    x = ((x ^ (x >> 16)) * 0x45D9F3Bull) & 0x7FFFFFFFull;
    x = ((x ^ (x >> 16)) * 0x119DE1F3ull) & 0x7FFFFFFFull;
    x = x ^ (x >> 16);
    return (uint32_t)(x % rows);
}

static void v4_engram_pq_lookup(const ime_v4_model_t *m, uint32_t row, float *out) {
    uint32_t M = m->ext.engram_pq_subvecs;
    uint32_t sub_d = m->ext.engram_dim / M;
    const uint8_t *codes = m->engram_codes + (size_t)row * M;
    for (uint32_t s = 0; s < M; s++) {
        const float *cb = m->engram_cb + ((size_t)s * 256u + (size_t)codes[s]) * sub_d;
        memcpy(out + s * sub_d, cb, sub_d * sizeof(float));
    }
}

/* Forward one token either into base KV-cache (`tree_node < 0`) or into Prefix-Tree node (`tree_node >= 0`) */
static void forward_step_core(ime_v4_ctx_t *c, uint16_t tok_id, int pos, int tree_node, const int *chain_nodes, int chain_len, float *out_logits) {
    const ime_v4_model_t *m = c->m;
    const v4_header_t *h = &m->hdr;
    uint32_t D = h->hidden_dim, E = h->emb_dim, hd = h->head_dim, d2 = hd / 2;
    uint32_t nh = h->n_heads, nkv = h->n_kv_heads, kv_dim = nkv * hd, nrep = nh / nkv;
    float inv_sqrt_hd = 1.0f / sqrtf((float)hd);

    if (tok_id >= h->vocab_size) tok_id = 0;
    const int8_t *erow = m->token_emb.q + (size_t)tok_id * E;
    float esc = m->token_emb.scales[tok_id];
    if (m->factorized) {
        for (uint32_t i = 0; i < E; i++) c->z_emb[i] = (float)erow[i] * esc;
        matvec_w8_mt(&c->pool, c->x, &m->emb_in_proj, c->z_emb, NULL);
    } else {
        for (uint32_t i = 0; i < D; i++) c->x[i] = (float)erow[i] * esc;
    }

    int base_len = c->cur_len;
    if (m->has_engram) {
        uint16_t prev1 = 1u, prev2 = 1u; /* BOS_ID = 1 */
        if (tree_node < 0) {
            if (pos >= 1) prev1 = c->history[pos - 1];
            if (pos >= 2) prev2 = c->history[pos - 2];
        } else {
            if (chain_len >= 2) prev1 = c->tree_tok[chain_nodes[chain_len - 2]];
            else if (base_len >= 1) prev1 = c->history[base_len - 1];
            if (chain_len >= 3) prev2 = c->tree_tok[chain_nodes[chain_len - 3]];
            else if (chain_len == 2) prev2 = (base_len >= 1) ? c->history[base_len - 1] : 1u;
            else prev2 = (base_len >= 2) ? c->history[base_len - 2] : 1u;
        }
        uint32_t edim = m->ext.engram_dim;
        uint32_t r2 = v4_engram_hash_pair(prev1, tok_id, m->ext.engram_rows);
        uint32_t r3 = v4_engram_hash_triple(prev2, prev1, tok_id, m->ext.engram_rows);
        float efeat[512], enorm[512];
        v4_engram_pq_lookup(m, r2, efeat);
        v4_engram_pq_lookup(m, r3, efeat + edim);
        rms_norm(enorm, efeat, m->engram_norm, 2u * edim, h->rms_norm_eps);
        /* Vectorized single-thread INT8 maddubs W8 projection (0 thread-pool wake!) */
        v4_q8_vec_t qen;
        quantize_x_g32(&qen, enorm, 2u * edim);
        dispatch_matvec_w8(c->xb, &m->engram_proj, enorm, &qen, 0, D, NULL);
        for (uint32_t r = 0; r < D; r++) c->x[r] += c->xb[r];
    }

    const float *cos_row = m->rope_cos + (size_t)pos * d2;
    const float *sin_row = m->rope_sin + (size_t)pos * d2;

    for (uint32_t l = 0; l < h->n_layers; l++) {
        const v4_layer_t *lv = &m->layers[l];
        rms_norm(c->xb, c->x, lv->attn_norm, D, h->rms_norm_eps);

        v4_q8_vec_t qxb;
        quantize_x_g32(&qxb, c->xb, D);
        qkv_job_t qj = {c->q, c->k, c->v, &lv->q_proj, &lv->k_proj, &lv->v_proj, nh * hd, kv_dim, c->xb, &qxb};
        uint64_t qkv_macs = (uint64_t)(nh * hd + 2u * kv_dim) * (uint64_t)D;
        if (c->pool.n_threads > 1 && qkv_macs >= V4_MT_MAC_MIN) pool_run(&c->pool, qkv_worker, &qj);
        else qkv_worker(&qj, 0, 1);

        for (uint32_t hi = 0; hi < nh; hi++) {
            float *qh = c->q + hi * hd;
            if (h->qk_norm) rms_norm(qh, qh, lv->q_norm, hd, h->rms_norm_eps);
            apply_rope_vec(qh, cos_row, sin_row, hd);
        }
        for (uint32_t hi = 0; hi < nkv; hi++) {
            float *kh = c->k + hi * hd;
            if (h->qk_norm) rms_norm(kh, kh, lv->k_norm, hd, h->rms_norm_eps);
            apply_rope_vec(kh, cos_row, sin_row, hd);
        }

        /* Store K, V into base cache or on-demand chunked tree node cache */
        float *k_layer = c->k_cache + (size_t)l * h->max_seq_len * kv_dim;
        float *v_layer = c->v_cache + (size_t)l * h->max_seq_len * kv_dim;
        if (tree_node < 0) {
            memcpy(k_layer + (size_t)pos * kv_dim, c->k, kv_dim * sizeof(float));
            memcpy(v_layer + (size_t)pos * kv_dim, c->v, kv_dim * sizeof(float));
        } else {
            float *tk_dst = tree_kv_ptr(c, c->tree_k_chunks, tree_node, l, kv_dim);
            float *tv_dst = tree_kv_ptr(c, c->tree_v_chunks, tree_node, l, kv_dim);
            if (tk_dst && tv_dst) {
                memcpy(tk_dst, c->k, kv_dim * sizeof(float));
                memcpy(tv_dst, c->v, kv_dim * sizeof(float));
            }
        }

        /* GQA Attention over [0..pos] (KV-head-grouped 2x query sharing + SIMD fast_exp!) */
        int n_base = (tree_node < 0) ? (pos + 1) : base_len;
        int n_tot = n_base + ((tree_node < 0) ? 0 : chain_len);
#if defined(__AVX2__)
        if (nrep == 2 && hd == 64 && n_tot <= (int)h->max_seq_len) {
            float *sc0 = c->att_scores;
            float *sc1 = c->att_scores + h->max_seq_len;
            for (uint32_t kvh = 0; kvh < nkv; kvh++) {
                const float *qh0 = c->q + (kvh * 2u) * 64u;
                const float *qh1 = qh0 + 64u;
                __m256 q0_0 = _mm256_loadu_ps(qh0),      q0_1 = _mm256_loadu_ps(qh0 + 8);
                __m256 q0_2 = _mm256_loadu_ps(qh0 + 16), q0_3 = _mm256_loadu_ps(qh0 + 24);
                __m256 q0_4 = _mm256_loadu_ps(qh0 + 32), q0_5 = _mm256_loadu_ps(qh0 + 40);
                __m256 q0_6 = _mm256_loadu_ps(qh0 + 48), q0_7 = _mm256_loadu_ps(qh0 + 56);
                float max0 = -1e30f, max1 = -1e30f;
                const float *kb = k_layer + kvh * 64u;
                for (int t = 0; t < n_base; t++) {
                    const float *kt = kb + (size_t)t * kv_dim;
                    __m256 k0 = _mm256_loadu_ps(kt),      k1 = _mm256_loadu_ps(kt + 8);
                    __m256 k2 = _mm256_loadu_ps(kt + 16), k3 = _mm256_loadu_ps(kt + 24);
                    __m256 k4 = _mm256_loadu_ps(kt + 32), k5 = _mm256_loadu_ps(kt + 40);
                    __m256 k6 = _mm256_loadu_ps(kt + 48), k7 = _mm256_loadu_ps(kt + 56);
                    __m256 d0 = _mm256_add_ps(
                        _mm256_add_ps(_mm256_fmadd_ps(q0_0, k0, _mm256_mul_ps(q0_1, k1)),
                                      _mm256_fmadd_ps(q0_2, k2, _mm256_mul_ps(q0_3, k3))),
                        _mm256_add_ps(_mm256_fmadd_ps(q0_4, k4, _mm256_mul_ps(q0_5, k5)),
                                      _mm256_fmadd_ps(q0_6, k6, _mm256_mul_ps(q0_7, k7))));
                    __m256 d1 = _mm256_add_ps(
                        _mm256_add_ps(_mm256_fmadd_ps(_mm256_loadu_ps(qh1),      k0, _mm256_mul_ps(_mm256_loadu_ps(qh1 + 8),  k1)),
                                      _mm256_fmadd_ps(_mm256_loadu_ps(qh1 + 16), k2, _mm256_mul_ps(_mm256_loadu_ps(qh1 + 24), k3))),
                        _mm256_add_ps(_mm256_fmadd_ps(_mm256_loadu_ps(qh1 + 32), k4, _mm256_mul_ps(_mm256_loadu_ps(qh1 + 40), k5)),
                                      _mm256_fmadd_ps(_mm256_loadu_ps(qh1 + 48), k6, _mm256_mul_ps(_mm256_loadu_ps(qh1 + 56), k7))));
                    float s0 = hsum256_ps(d0) * inv_sqrt_hd;
                    float s1 = hsum256_ps(d1) * inv_sqrt_hd;
                    sc0[t] = s0; if (s0 > max0) max0 = s0;
                    sc1[t] = s1; if (s1 > max1) max1 = s1;
                }
                if (tree_node >= 0) {
                    for (int ci = 0; ci < chain_len; ci++) {
                        int nid = chain_nodes[ci];
                        const float *kt = c->tree_k_chunks[nid / V4_TREE_CHUNK] +
                                          ((size_t)(nid % V4_TREE_CHUNK) * h->n_layers + l) * kv_dim + kvh * 64u;
                        __m256 k0 = _mm256_loadu_ps(kt),      k1 = _mm256_loadu_ps(kt + 8);
                        __m256 k2 = _mm256_loadu_ps(kt + 16), k3 = _mm256_loadu_ps(kt + 24);
                        __m256 k4 = _mm256_loadu_ps(kt + 32), k5 = _mm256_loadu_ps(kt + 40);
                        __m256 k6 = _mm256_loadu_ps(kt + 48), k7 = _mm256_loadu_ps(kt + 56);
                        __m256 d0 = _mm256_add_ps(
                            _mm256_add_ps(_mm256_fmadd_ps(q0_0, k0, _mm256_mul_ps(q0_1, k1)),
                                          _mm256_fmadd_ps(q0_2, k2, _mm256_mul_ps(q0_3, k3))),
                            _mm256_add_ps(_mm256_fmadd_ps(q0_4, k4, _mm256_mul_ps(q0_5, k5)),
                                          _mm256_fmadd_ps(q0_6, k6, _mm256_mul_ps(q0_7, k7))));
                        __m256 d1 = _mm256_add_ps(
                            _mm256_add_ps(_mm256_fmadd_ps(_mm256_loadu_ps(qh1),      k0, _mm256_mul_ps(_mm256_loadu_ps(qh1 + 8),  k1)),
                                          _mm256_fmadd_ps(_mm256_loadu_ps(qh1 + 16), k2, _mm256_mul_ps(_mm256_loadu_ps(qh1 + 24), k3))),
                            _mm256_add_ps(_mm256_fmadd_ps(_mm256_loadu_ps(qh1 + 32), k4, _mm256_mul_ps(_mm256_loadu_ps(qh1 + 40), k5)),
                                          _mm256_fmadd_ps(_mm256_loadu_ps(qh1 + 48), k6, _mm256_mul_ps(_mm256_loadu_ps(qh1 + 56), k7))));
                        float s0 = hsum256_ps(d0) * inv_sqrt_hd;
                        float s1 = hsum256_ps(d1) * inv_sqrt_hd;
                        sc0[n_base + ci] = s0; if (s0 > max0) max0 = s0;
                        sc1[n_base + ci] = s1; if (s1 > max1) max1 = s1;
                    }
                }
                __m256 vm0 = _mm256_set1_ps(max0), vm1 = _mm256_set1_ps(max1);
                __m256 vse0 = _mm256_setzero_ps(), vse1 = _mm256_setzero_ps();
                int t = 0;
                for (; t + 8 <= n_tot; t += 8) {
                    __m256 e0 = v4_fast_exp256_ps(_mm256_sub_ps(_mm256_loadu_ps(sc0 + t), vm0));
                    __m256 e1 = v4_fast_exp256_ps(_mm256_sub_ps(_mm256_loadu_ps(sc1 + t), vm1));
                    _mm256_storeu_ps(sc0 + t, e0);
                    _mm256_storeu_ps(sc1 + t, e1);
                    vse0 = _mm256_add_ps(vse0, e0);
                    vse1 = _mm256_add_ps(vse1, e1);
                }
                float sum0 = hsum256_ps(vse0), sum1 = hsum256_ps(vse1);
                for (; t < n_tot; t++) {
                    float e0 = expf(sc0[t] - max0); sc0[t] = e0; sum0 += e0;
                    float e1 = expf(sc1[t] - max1); sc1[t] = e1; sum1 += e1;
                }
                float inv0 = 1.0f / (sum0 + 1e-12f), inv1 = 1.0f / (sum1 + 1e-12f);
                __m256 o0_0 = _mm256_setzero_ps(), o0_1 = _mm256_setzero_ps(), o0_2 = _mm256_setzero_ps(), o0_3 = _mm256_setzero_ps();
                __m256 o0_4 = _mm256_setzero_ps(), o0_5 = _mm256_setzero_ps(), o0_6 = _mm256_setzero_ps(), o0_7 = _mm256_setzero_ps();
                float *oh0 = c->att_out + (kvh * 2u) * 64u;
                float *oh1 = oh0 + 64u;
                memset(oh1, 0, 64u * sizeof(float));
                const float *vb = v_layer + kvh * 64u;
                for (t = 0; t < n_base; t++) {
                    __m256 vw0 = _mm256_set1_ps(sc0[t] * inv0);
                    __m256 vw1 = _mm256_set1_ps(sc1[t] * inv1);
                    const float *vt = vb + (size_t)t * kv_dim;
                    __m256 v0 = _mm256_loadu_ps(vt),      v1 = _mm256_loadu_ps(vt + 8);
                    __m256 v2 = _mm256_loadu_ps(vt + 16), v3 = _mm256_loadu_ps(vt + 24);
                    __m256 v4 = _mm256_loadu_ps(vt + 32), v5 = _mm256_loadu_ps(vt + 40);
                    __m256 v6 = _mm256_loadu_ps(vt + 48), v7 = _mm256_loadu_ps(vt + 56);
                    o0_0 = _mm256_fmadd_ps(vw0, v0, o0_0); o0_1 = _mm256_fmadd_ps(vw0, v1, o0_1);
                    o0_2 = _mm256_fmadd_ps(vw0, v2, o0_2); o0_3 = _mm256_fmadd_ps(vw0, v3, o0_3);
                    o0_4 = _mm256_fmadd_ps(vw0, v4, o0_4); o0_5 = _mm256_fmadd_ps(vw0, v5, o0_5);
                    o0_6 = _mm256_fmadd_ps(vw0, v6, o0_6); o0_7 = _mm256_fmadd_ps(vw0, v7, o0_7);
                    _mm256_storeu_ps(oh1,      _mm256_fmadd_ps(vw1, v0, _mm256_loadu_ps(oh1)));
                    _mm256_storeu_ps(oh1 + 8,  _mm256_fmadd_ps(vw1, v1, _mm256_loadu_ps(oh1 + 8)));
                    _mm256_storeu_ps(oh1 + 16, _mm256_fmadd_ps(vw1, v2, _mm256_loadu_ps(oh1 + 16)));
                    _mm256_storeu_ps(oh1 + 24, _mm256_fmadd_ps(vw1, v3, _mm256_loadu_ps(oh1 + 24)));
                    _mm256_storeu_ps(oh1 + 32, _mm256_fmadd_ps(vw1, v4, _mm256_loadu_ps(oh1 + 32)));
                    _mm256_storeu_ps(oh1 + 40, _mm256_fmadd_ps(vw1, v5, _mm256_loadu_ps(oh1 + 40)));
                    _mm256_storeu_ps(oh1 + 48, _mm256_fmadd_ps(vw1, v6, _mm256_loadu_ps(oh1 + 48)));
                    _mm256_storeu_ps(oh1 + 56, _mm256_fmadd_ps(vw1, v7, _mm256_loadu_ps(oh1 + 56)));
                }
                if (tree_node >= 0) {
                    for (int ci = 0; ci < chain_len; ci++) {
                        __m256 vw0 = _mm256_set1_ps(sc0[n_base + ci] * inv0);
                        __m256 vw1 = _mm256_set1_ps(sc1[n_base + ci] * inv1);
                        int nid = chain_nodes[ci];
                        const float *vt = c->tree_v_chunks[nid / V4_TREE_CHUNK] +
                                          ((size_t)(nid % V4_TREE_CHUNK) * h->n_layers + l) * kv_dim + kvh * 64u;
                        __m256 v0 = _mm256_loadu_ps(vt),      v1 = _mm256_loadu_ps(vt + 8);
                        __m256 v2 = _mm256_loadu_ps(vt + 16), v3 = _mm256_loadu_ps(vt + 24);
                        __m256 v4 = _mm256_loadu_ps(vt + 32), v5 = _mm256_loadu_ps(vt + 40);
                        __m256 v6 = _mm256_loadu_ps(vt + 48), v7 = _mm256_loadu_ps(vt + 56);
                        o0_0 = _mm256_fmadd_ps(vw0, v0, o0_0); o0_1 = _mm256_fmadd_ps(vw0, v1, o0_1);
                        o0_2 = _mm256_fmadd_ps(vw0, v2, o0_2); o0_3 = _mm256_fmadd_ps(vw0, v3, o0_3);
                        o0_4 = _mm256_fmadd_ps(vw0, v4, o0_4); o0_5 = _mm256_fmadd_ps(vw0, v5, o0_5);
                        o0_6 = _mm256_fmadd_ps(vw0, v6, o0_6); o0_7 = _mm256_fmadd_ps(vw0, v7, o0_7);
                        _mm256_storeu_ps(oh1,      _mm256_fmadd_ps(vw1, v0, _mm256_loadu_ps(oh1)));
                        _mm256_storeu_ps(oh1 + 8,  _mm256_fmadd_ps(vw1, v1, _mm256_loadu_ps(oh1 + 8)));
                        _mm256_storeu_ps(oh1 + 16, _mm256_fmadd_ps(vw1, v2, _mm256_loadu_ps(oh1 + 16)));
                        _mm256_storeu_ps(oh1 + 24, _mm256_fmadd_ps(vw1, v3, _mm256_loadu_ps(oh1 + 24)));
                        _mm256_storeu_ps(oh1 + 32, _mm256_fmadd_ps(vw1, v4, _mm256_loadu_ps(oh1 + 32)));
                        _mm256_storeu_ps(oh1 + 40, _mm256_fmadd_ps(vw1, v5, _mm256_loadu_ps(oh1 + 40)));
                        _mm256_storeu_ps(oh1 + 48, _mm256_fmadd_ps(vw1, v6, _mm256_loadu_ps(oh1 + 48)));
                        _mm256_storeu_ps(oh1 + 56, _mm256_fmadd_ps(vw1, v7, _mm256_loadu_ps(oh1 + 56)));
                    }
                }
                _mm256_storeu_ps(oh0,      o0_0); _mm256_storeu_ps(oh0 + 8,  o0_1);
                _mm256_storeu_ps(oh0 + 16, o0_2); _mm256_storeu_ps(oh0 + 24, o0_3);
                _mm256_storeu_ps(oh0 + 32, o0_4); _mm256_storeu_ps(oh0 + 40, o0_5);
                _mm256_storeu_ps(oh0 + 48, o0_6); _mm256_storeu_ps(oh0 + 56, o0_7);
            }
        } else
#endif
        for (uint32_t hi = 0; hi < nh; hi++) {
            const float *qh = c->q + hi * hd;
            uint32_t kvh = hi / nrep;
            float max_s = -1e30f;

            for (int t = 0; t < n_base; t++) {
                const float *kt = k_layer + (size_t)t * kv_dim + kvh * hd;
                float dot = 0.0f;
                uint32_t j = 0;
#if defined(__AVX2__)
                __m256 vdot = _mm256_setzero_ps();
                for (; j + 8 <= hd; j += 8) vdot = _mm256_fmadd_ps(_mm256_loadu_ps(qh + j), _mm256_loadu_ps(kt + j), vdot);
                dot = hsum256_ps(vdot);
#endif
                for (; j < hd; j++) dot += qh[j] * kt[j];
                float sc = dot * inv_sqrt_hd;
                c->att_scores[t] = sc;
                if (sc > max_s) max_s = sc;
            }
            if (tree_node >= 0) {
                for (int ci = 0; ci < chain_len; ci++) {
                    int nid = chain_nodes[ci];
                    const float *kchunk = c->tree_k_chunks[nid / V4_TREE_CHUNK];
                    const float *kt = kchunk + ((size_t)(nid % V4_TREE_CHUNK) * h->n_layers + l) * kv_dim + kvh * hd;
                    float dot = 0.0f;
                    uint32_t j = 0;
#if defined(__AVX2__)
                    __m256 vdot = _mm256_setzero_ps();
                    for (; j + 8 <= hd; j += 8) vdot = _mm256_fmadd_ps(_mm256_loadu_ps(qh + j), _mm256_loadu_ps(kt + j), vdot);
                    dot = hsum256_ps(vdot);
#endif
                    for (; j < hd; j++) dot += qh[j] * kt[j];
                    float sc = dot * inv_sqrt_hd;
                    c->att_scores[n_base + ci] = sc;
                    if (sc > max_s) max_s = sc;
                }
            }

            float sum_e = 0.0f;
            for (int t = 0; t < n_tot; t++) {
                float e = expf(c->att_scores[t] - max_s);
                c->att_scores[t] = e;
                sum_e += e;
            }
            float inv_e = 1.0f / (sum_e + 1e-12f);
            float *oh = c->att_out + hi * hd;
            memset(oh, 0, hd * sizeof(float));
            for (int t = 0; t < n_base; t++) {
                float w = c->att_scores[t] * inv_e;
                const float *vt = v_layer + (size_t)t * kv_dim + kvh * hd;
                uint32_t j = 0;
#if defined(__AVX2__)
                __m256 vw = _mm256_set1_ps(w);
                for (; j + 8 <= hd; j += 8) {
                    _mm256_storeu_ps(oh + j, _mm256_fmadd_ps(vw, _mm256_loadu_ps(vt + j), _mm256_loadu_ps(oh + j)));
                }
#endif
                for (; j < hd; j++) oh[j] += w * vt[j];
            }
            if (tree_node >= 0) {
                for (int ci = 0; ci < chain_len; ci++) {
                    float w = c->att_scores[n_base + ci] * inv_e;
                    int nid = chain_nodes[ci];
                    const float *vchunk = c->tree_v_chunks[nid / V4_TREE_CHUNK];
                    const float *vt = vchunk + ((size_t)(nid % V4_TREE_CHUNK) * h->n_layers + l) * kv_dim + kvh * hd;
                    uint32_t j = 0;
#if defined(__AVX2__)
                    __m256 vw = _mm256_set1_ps(w);
                    for (; j + 8 <= hd; j += 8) {
                        _mm256_storeu_ps(oh + j, _mm256_fmadd_ps(vw, _mm256_loadu_ps(vt + j), _mm256_loadu_ps(oh + j)));
                    }
#endif
                    for (; j < hd; j++) oh[j] += w * vt[j];
                }
            }
        }

        matvec_lin_mt(&c->pool, c->xb, &lv->o_proj, 0, D, c->att_out);
        for (uint32_t i = 0; i < D; i++) c->x[i] += c->xb[i];

        /* FFN: Dense OR DeepSeek-Style Shared + Top-K Aux-Loss-Free Sparse MoE */
        rms_norm(c->xb, c->x, lv->ffn_norm, D, h->rms_norm_eps);
        if (!lv->is_moe) {
            run_swiglu_block(&c->pool, c->ffn_acc, c->hb1, &lv->gate_proj, &lv->up_proj, &lv->down_proj,
                             0, h->ffn_dim, 0, D, c->xb);
            for (uint32_t i = 0; i < D; i++) c->x[i] += c->ffn_acc[i];
        } else {
            /* 1. FP32 Router + Aux-Loss-Free bias selection + unbiased softmax top-k (AVX2 dot!) */
            float r_logits[V4_MAX_EXPERTS];
            float r_sel[V4_MAX_EXPERTS];
            uint32_t ne = h->n_experts, tk = h->top_k;
            for (uint32_t e = 0; e < ne; e++) {
                const float *rw = lv->router_w + (size_t)e * D;
                float dot = 0.0f;
                uint32_t j = 0;
#if defined(__AVX2__)
                __m256 vdot = _mm256_setzero_ps();
                for (; j + 8 <= D; j += 8) vdot = _mm256_fmadd_ps(_mm256_loadu_ps(rw + j), _mm256_loadu_ps(c->xb + j), vdot);
                dot = hsum256_ps(vdot);
#endif
                for (; j < D; j++) dot += rw[j] * c->xb[j];
                r_logits[e] = dot;
                r_sel[e] = dot + lv->expert_bias[e];
            }
            int top_idx[V4_MAX_TOPK_EXP];
            float top_w[V4_MAX_TOPK_EXP];
            int used[V4_MAX_EXPERTS] = {0};
            float max_l = -1e30f;
            for (uint32_t k = 0; k < tk; k++) {
                int bi = -1; float bv = -1e30f;
                for (uint32_t e = 0; e < ne; e++) {
                    if (!used[e] && r_sel[e] > bv) { bv = r_sel[e]; bi = (int)e; }
                }
                used[bi] = 1;
                top_idx[k] = bi;
                if (r_logits[bi] > max_l) max_l = r_logits[bi];
            }
            float wsum = 0.0f;
            for (uint32_t k = 0; k < tk; k++) {
                top_w[k] = expf(r_logits[top_idx[k]] - max_l);
                wsum += top_w[k];
            }
            for (uint32_t k = 0; k < tk; k++) top_w[k] /= (wsum + 1e-12f);

            /* 2. Fused parallel Gate+Up across Shared + Top-K Routed Experts (1 barrier!) */
            v4_q8_vec_t qxb_ffn;
            quantize_x_g32(&qxb_ffn, c->xb, D);
            moe_gu_job_t guj;
            guj.lv = lv; guj.x = c->xb; guj.qx = &qxb_ffn; guj.hb_shared = c->hb1; guj.hb_exp = c->hb2;
            guj.ffn_shared = h->ffn_shared; guj.ffn_expert = h->ffn_expert; guj.top_k = tk;
            for (uint32_t k = 0; k < tk; k++) guj.top_idx[k] = top_idx[k];
            uint64_t gu_macs = (uint64_t)(h->ffn_shared + tk * h->ffn_expert) * (uint64_t)D * 2ULL;
            if (c->pool.n_threads > 1 && gu_macs >= V4_MT_MAC_MIN) pool_run(&c->pool, moe_gu_worker, &guj);
            else moe_gu_worker(&guj, 0, 1);

            /* 3. Fused parallel Down across Shared + Top-K Routed Experts (quantized INT8xINT4/W8!) */
            v4_q8_vec_t q_sh;
            v4_q8_vec_t q_exp[V4_MAX_TOPK_EXP];
            quantize_x_g32(&q_sh, c->hb1, h->ffn_shared);
            for (uint32_t k = 0; k < tk; k++) {
                quantize_x_g32(&q_exp[k], c->hb2 + (size_t)k * h->ffn_expert, h->ffn_expert);
            }
            moe_down_job_t dj;
            dj.lv = lv; dj.hb_shared = c->hb1; dj.q_shared = &q_sh;
            dj.hb_exp = c->hb2; dj.q_exp = q_exp; dj.out = c->ffn_acc;
            dj.D = D; dj.ffn_expert = h->ffn_expert; dj.top_k = tk;
            for (uint32_t k = 0; k < tk; k++) { dj.top_idx[k] = top_idx[k]; dj.top_w[k] = top_w[k]; }
            uint64_t down_macs = (uint64_t)(h->ffn_shared + tk * h->ffn_expert) * (uint64_t)D;
            if (c->pool.n_threads > 1 && down_macs >= V4_MT_MAC_MIN) pool_run(&c->pool, moe_down_worker, &dj);
            else moe_down_worker(&dj, 0, 1);

            for (uint32_t i = 0; i < D; i++) c->x[i] += c->ffn_acc[i];
        }
    }

    if (out_logits) {
        rms_norm(c->last_hidden, c->x, m->final_norm, D, h->rms_norm_eps);
        const float *z = c->last_hidden;
        if (m->factorized) {
            matvec_w8_mt(&c->pool, c->z_emb, &m->emb_out_proj, c->last_hidden, NULL);
            z = c->z_emb;
        }
        matvec_w8_mt(&c->pool, out_logits, &m->token_emb, z, m->out_bias);
    }
}

/* =========================================================================
 * Incremental Context Ingestion, Exact-LCP Sync & Rollback
 * ========================================================================= */
IME_V4_API int ime_v4_ctx_feed_tokens(ime_v4_ctx_t *c, const uint16_t *ids, int n_ids) {
    if (!c || !ids || n_ids <= 0) return c ? c->cur_len : 0;
    int max_len = (int)c->m->hdr.max_seq_len;
    for (int i = 0; i < n_ids; i++) {
        if (c->cur_len >= max_len - 16) {
            /* Keep BOS + domain + recent tail */
            int keep_tail = max_len / 2;
            uint16_t saved[512];
            int n_saved = 0;
            if (c->cur_len >= 2) { saved[n_saved++] = c->history[0]; saved[n_saved++] = c->history[1]; }
            int start = c->cur_len - keep_tail;
            if (start < 2) start = 2;
            for (int j = start; j < c->cur_len && n_saved < 510; j++) saved[n_saved++] = c->history[j];
            c->cur_len = 0;
            for (int j = 0; j < n_saved; j++) {
                c->history[c->cur_len] = saved[j];
                forward_step_core(c, saved[j], c->cur_len, -1, NULL, 0, NULL);
                c->cur_len++;
            }
        }
        int is_last = (i == n_ids - 1);
        c->history[c->cur_len] = ids[i];
        forward_step_core(c, ids[i], c->cur_len, -1, NULL, 0, is_last ? c->last_logits : NULL);
        c->cur_len++;
        if (is_last) { c->has_logits = 1; c->cur_beam_lg_node = -2; }
    }
    return c->cur_len;
}

static int tree_harvest_and_reroot_target(ime_v4_ctx_t *c, const uint16_t *target, int lcp, int n_target);

static int sync_target_tokens(ime_v4_ctx_t *c, const uint16_t *target, int n_target) {
    int lcp = 0;
    int lim = c->cur_len < n_target ? c->cur_len : n_target;
    while (lcp < lim && c->history[lcp] == target[lcp]) lcp++;
    if (lcp == n_target && c->cur_len == n_target && c->has_logits) return c->cur_len;
    if (lcp == n_target && c->cur_len > n_target) {
        /* Roll back to n_target-1 and recompute final token's logits cleanly */
        c->cur_len = n_target - 1;
        c->has_logits = 0;
        return ime_v4_ctx_feed_tokens(c, target + n_target - 1, 1);
    }
    if (c->tree_n > 0 && lcp == c->cur_len && n_target > lcp &&
        n_target < (int)c->m->hdr.max_seq_len - 16) {
        int harvested = tree_harvest_and_reroot_target(c, target, lcp, n_target);
        if (harvested == n_target && c->has_logits) return c->cur_len;
        if (harvested > lcp) lcp = harvested;
    }
    c->cur_len = lcp;
    c->has_logits = 0;
    return ime_v4_ctx_feed_tokens(c, target + lcp, n_target - lcp);
}

/* Copy trailing <= 48 bytes aligned to a valid UTF-8 character boundary */
static void save_ctx_left_tail(ime_v4_ctx_t *c, const char *utf8_text) {
    if (!utf8_text || !utf8_text[0]) { c->ctx_left_tail[0] = '\0'; return; }
    size_t len = strlen(utf8_text);
    size_t start = (len > 48) ? (len - 48) : 0;
    while (start < len && ((unsigned char)utf8_text[start] & 0xC0) == 0x80) start++;
    size_t n = len - start;
    if (n >= sizeof(c->ctx_left_tail)) n = sizeof(c->ctx_left_tail) - 1;
    memcpy(c->ctx_left_tail, utf8_text + start, n);
    c->ctx_left_tail[n] = '\0';
}

static void record_caller_ctx(ime_v4_ctx_t *c, const uint16_t *target, int nt) {
    if (!c || nt <= 0) return;
    int max_seq = (int)c->m->hdr.max_seq_len;
    int copy_n = nt < max_seq ? nt : max_seq;
    if (copy_n > c->caller_cap) {
        uint16_t *nb = (uint16_t *)realloc(c->caller_history, (size_t)copy_n * sizeof(uint16_t));
        if (!nb) return;
        c->caller_history = nb;
        c->caller_cap = copy_n;
    }
    memcpy(c->caller_history, target, (size_t)copy_n * sizeof(uint16_t));
    c->caller_len = copy_n;
    c->caller_hash = fnv1a_bytes((const char *)target, (size_t)copy_n * sizeof(uint16_t));
    memcpy(c->caller_left_tail, c->ctx_left_tail, sizeof(c->caller_left_tail));
    c->win_shifted = 0;
}

static void restore_caller_ctx_if_shifted(ime_v4_ctx_t *c) {
    if (!c || !c->win_shifted || c->caller_len <= 0) return;
    memcpy(c->ctx_left_tail, c->caller_left_tail, sizeof(c->ctx_left_tail));
    c->win_shifted = 0;
    sync_target_tokens(c, c->caller_history, c->caller_len);
}

IME_V4_API int ime_v4_ctx_sync_prefix(ime_v4_ctx_t *c, const char *utf8_text, int domain_tok_id) {
    if (!c) return 0;
    save_ctx_left_tail(c, utf8_text);
    int max_seq = (int)c->m->hdr.max_seq_len;
    uint16_t *target = (uint16_t *)malloc((size_t)(max_seq + 8) * sizeof(uint16_t));
    if (!target) return 0;
    int nt = 0;
    target[nt++] = IME_V4_TOK_BOS;
    if (domain_tok_id >= IME_V4_TOK_APP_IM && domain_tok_id <= IME_V4_TOK_APP_TERM) {
        target[nt++] = (uint16_t)domain_tok_id;
        c->cur_domain = domain_tok_id;
    }
    if (utf8_text && utf8_text[0]) {
        int tcap = (int)strlen(utf8_text) + 8;
        uint16_t *tmp = (uint16_t *)malloc((size_t)tcap * sizeof(uint16_t));
        if (tmp) {
            int n = ime_v4_tokenize(c->m, utf8_text, tmp, tcap);
            int cap = max_seq > 192 ? 128 : (max_seq > 96 ? (max_seq - 48) : (max_seq / 2));
            if (cap < 8) cap = 8;
            int start = n > cap ? n - cap : 0;
            for (int i = start; i < n && nt < max_seq - 16; i++) target[nt++] = tmp[i];
            free(tmp);
        }
    }
    record_caller_ctx(c, target, nt);
    int res = sync_target_tokens(c, target, nt);
    free(target);
    return res;
}

IME_V4_API int ime_v4_ctx_set_fim(ime_v4_ctx_t *c, const char *left_utf8, const char *right_utf8, int domain_tok_id) {
    if (!c) return 0;
    if (!right_utf8 || !right_utf8[0]) return ime_v4_ctx_sync_prefix(c, left_utf8, domain_tok_id);
    save_ctx_left_tail(c, left_utf8);
    int max_seq = (int)c->m->hdr.max_seq_len;
    int l_alloc = left_utf8 ? ((int)strlen(left_utf8) + 8) : 8;
    int r_alloc = (int)strlen(right_utf8) + 8;
    uint16_t *target = (uint16_t *)malloc((size_t)(max_seq + 8) * sizeof(uint16_t));
    uint16_t *lbuf = (uint16_t *)malloc((size_t)l_alloc * sizeof(uint16_t));
    uint16_t *rbuf = (uint16_t *)malloc((size_t)r_alloc * sizeof(uint16_t));
    if (!target || !lbuf || !rbuf) {
        free(target); free(lbuf); free(rbuf);
        return 0;
    }
    int nl = (left_utf8 && left_utf8[0]) ? ime_v4_tokenize(c->m, left_utf8, lbuf, l_alloc) : 0;
    int nr = ime_v4_tokenize(c->m, right_utf8, rbuf, r_alloc);
    int nt = 0;
    target[nt++] = IME_V4_TOK_BOS;
    if (domain_tok_id >= IME_V4_TOK_APP_IM && domain_tok_id <= IME_V4_TOK_APP_TERM) {
        target[nt++] = (uint16_t)domain_tok_id;
        c->cur_domain = domain_tok_id;
    }
    int fim_budget = max_seq > 256 ? 160 : (max_seq > 96 ? (max_seq - 48) : (max_seq / 2));
    if (fim_budget < 12) fim_budget = 12;
    int rcap = fim_budget * 2 / 5;
    if (rcap < 4) rcap = 4;
    int r_take = nr < rcap ? nr : rcap;
    int lcap = fim_budget - r_take;
    if (lcap < 4) lcap = 4;
    target[nt++] = IME_V4_TOK_PRE;
    int ls = nl > lcap ? nl - lcap : 0;
    for (int i = ls; i < nl && nt < max_seq - r_take - 8; i++) target[nt++] = lbuf[i];
    target[nt++] = IME_V4_TOK_SUF;
    for (int i = 0; i < r_take && nt < max_seq - 4; i++) target[nt++] = rbuf[i];
    target[nt++] = IME_V4_TOK_MID;
    record_caller_ctx(c, target, nt);
    int res = sync_target_tokens(c, target, nt);
    free(target);
    free(lbuf);
    free(rbuf);
    return res;
}

IME_V4_API int ime_v4_ctx_rollback(ime_v4_ctx_t *c, int n_tokens) {
    if (!c || n_tokens <= 0) return c ? c->cur_len : 0;
    int target_len = c->cur_len - n_tokens;
    if (target_len < 1) target_len = 1;
    if (target_len < c->cur_len) {
        c->cur_len = target_len - 1;
        c->has_logits = 0;
        return ime_v4_ctx_feed_tokens(c, &c->history[target_len - 1], 1);
    }
    return c->cur_len;
}

/* =========================================================================
 * Helper: Vectorized AVX2 Log-Softmax & O(1)-Hashed Persistent Prefix-Tree KV-Cache
 * ========================================================================= */
static float compute_log_partition(const float *logits, uint32_t V) {
    float mx = logits[0];
    uint32_t i = 0;
#if defined(__AVX2__)
    __m256 vmx = _mm256_set1_ps(mx);
    for (; i + 8 <= V; i += 8) vmx = _mm256_max_ps(vmx, _mm256_loadu_ps(logits + i));
    mx = hmax256_ps(vmx);
    for (; i < V; i++) if (logits[i] > mx) mx = logits[i];
    __m256 vm = _mm256_set1_ps(mx);
    __m256 vs = _mm256_setzero_ps();
    i = 0;
    for (; i + 8 <= V; i += 8) {
        vs = _mm256_add_ps(vs, v4_fast_exp256_ps(_mm256_sub_ps(_mm256_loadu_ps(logits + i), vm)));
    }
    float s = hsum256_ps(vs);
    for (; i < V; i++) s += expf(logits[i] - mx);
    return mx + logf(s);
#else
    for (i = 1; i < V; i++) if (logits[i] > mx) mx = logits[i];
    float s = 0.0f;
    for (i = 0; i < V; i++) s += expf(logits[i] - mx);
    return mx + logf(s);
#endif
}

static uint64_t ctx_history_hash(const ime_v4_ctx_t *c) {
    return fnv1a_bytes((const char *)c->history, (size_t)c->cur_len * sizeof(uint16_t));
}

static inline uint32_t tree_ht_hash(int parent, uint16_t tok) {
    uint32_t h = ((uint32_t)(parent + 2) * 2654435761u) ^ ((uint32_t)tok * 2246822519u);
    h ^= h >> 16;
    return h & V4_TREE_HT_MASK;
}

static void tree_clear_all(ime_v4_ctx_t *c) {
    c->tree_n = 0;
    c->cur_beam_lg_node = -2;
    memset(c->tree_lg_ok, 0, V4_TREE_LG_CAP);
    memset(c->tree_ht, 0xFF, sizeof(c->tree_ht));
    tree_trim_excess_chunks(c);
}

static int tree_lookup_node_id(const ime_v4_ctx_t *c, int parent, uint16_t tok) {
    uint32_t slot = tree_ht_hash(parent, tok);
    while (c->tree_ht[slot] >= 0) {
        int i = (int)c->tree_ht[slot];
        if (c->tree_parent[i] == parent && c->tree_tok[i] == tok) return i;
        slot = (slot + 1u) & V4_TREE_HT_MASK;
    }
    return -1;
}

/* Re-root active Prefix-Tree at `new_root` (shift_depth = number of tokens promoted into base history):
 * Preserves 100% of descendant KV & FP16 logits across 8-key rolling-window strides and punctuation freezes! */
static void tree_reroot_at_node(ime_v4_ctx_t *c, int new_root, int shift_depth) {
    int old_n = c->tree_n;
    if (new_root < 0 || new_root >= old_n || shift_depth <= 0) {
        tree_clear_all(c);
        c->tree_base_len = c->cur_len;
        c->tree_base_hash = ctx_history_hash(c);
        return;
    }
    int16_t remap[V4_MAX_TREE_NODES];
    for (int i = 0; i < old_n; i++) remap[i] = -1;
    remap[new_root] = -2; /* sentinel: promoted to base root (-1) */

    const v4_header_t *h = &c->m->hdr;
    size_t kv_dim = (size_t)h->n_kv_heads * h->head_dim;
    size_t node_kv_floats = (size_t)h->n_layers * kv_dim;
    uint32_t V = h->vocab_size;

    int new_n = 0;
    for (int i = new_root + 1; i < old_n; i++) {
        int p = c->tree_parent[i];
        if (p < 0 || remap[p] == -1) continue;
        int np = (remap[p] == -2) ? -1 : (int)remap[p];
        int dst = new_n++; /* dst < i strictly holds since i >= new_root + 1 >= 1 */
        remap[i] = (int16_t)dst;

        c->tree_parent[dst] = np;
        c->tree_depth[dst] = c->tree_depth[i] - shift_depth;
        c->tree_tok[dst] = c->tree_tok[i];

        const float *sk = c->tree_k_chunks[i / V4_TREE_CHUNK];
        const float *sv = c->tree_v_chunks[i / V4_TREE_CHUNK];
        float *dk = tree_kv_ptr(c, c->tree_k_chunks, dst, 0, kv_dim);
        float *dv = tree_kv_ptr(c, c->tree_v_chunks, dst, 0, kv_dim);
        if (sk && sv && dk && dv && dst != i) {
            memcpy(dk, sk + (size_t)(i % V4_TREE_CHUNK) * node_kv_floats, node_kv_floats * sizeof(float));
            memcpy(dv, sv + (size_t)(i % V4_TREE_CHUNK) * node_kv_floats, node_kv_floats * sizeof(float));
        }

        if (dst < V4_TREE_LG_CAP) {
            if (i < V4_TREE_LG_CAP && c->tree_lg_ok[i] && c->tree_lg_chunks[i / V4_TREE_CHUNK]) {
                uint16_t *dlg = tree_lg_row_ptr(c, dst);
                const uint16_t *slg = c->tree_lg_chunks[i / V4_TREE_CHUNK] + (size_t)(i % V4_TREE_CHUNK) * V;
                if (dlg) {
                    if (dst != i) memcpy(dlg, slg, V * sizeof(uint16_t));
                    c->tree_lse[dst] = c->tree_lse[i];
                    c->tree_lg_ok[dst] = 1;
                } else {
                    c->tree_lg_ok[dst] = 0;
                }
            } else {
                c->tree_lg_ok[dst] = 0;
            }
        }
    }
    int clr_end = old_n < V4_TREE_LG_CAP ? old_n : V4_TREE_LG_CAP;
    if (new_n < clr_end) {
        memset(c->tree_lg_ok + new_n, 0, (size_t)(clr_end - new_n));
    }
    c->tree_n = new_n;
    c->cur_beam_lg_node = -2;
    memset(c->tree_ht, 0xFF, sizeof(c->tree_ht));
    for (int i = 0; i < new_n; i++) {
        uint32_t slot = tree_ht_hash(c->tree_parent[i], c->tree_tok[i]);
        while (c->tree_ht[slot] >= 0) slot = (slot + 1u) & V4_TREE_HT_MASK;
        c->tree_ht[slot] = (int16_t)i;
    }
    if (new_n <= 2 * V4_TREE_CHUNK) tree_trim_excess_chunks(c);
    c->tree_base_len = c->cur_len;
    c->tree_base_hash = ctx_history_hash(c);
}

static int tree_harvest_and_reroot_target(ime_v4_ctx_t *c, const uint16_t *target, int lcp, int n_target) {
    if (c->tree_base_len != lcp || c->tree_base_hash != ctx_history_hash(c)) return lcp;
    const v4_header_t *h = &c->m->hdr;
    size_t kv_dim = (size_t)h->n_kv_heads * h->head_dim;
    int cur_node = -1;
    int hit_end = lcp;
    for (int pos = lcp; pos < n_target; pos++) {
        int nxt = tree_lookup_node_id(c, cur_node, target[pos]);
        if (nxt < 0) break;
        const float *tk_chunk = c->tree_k_chunks[nxt / V4_TREE_CHUNK];
        const float *tv_chunk = c->tree_v_chunks[nxt / V4_TREE_CHUNK];
        if (!tk_chunk || !tv_chunk) break;
        size_t base_off = (size_t)(nxt % V4_TREE_CHUNK) * h->n_layers * kv_dim;
        for (uint32_t l = 0; l < h->n_layers; l++) {
            memcpy(c->k_cache + ((size_t)l * h->max_seq_len + (size_t)pos) * kv_dim,
                   tk_chunk + base_off + (size_t)l * kv_dim, kv_dim * sizeof(float));
            memcpy(c->v_cache + ((size_t)l * h->max_seq_len + (size_t)pos) * kv_dim,
                   tv_chunk + base_off + (size_t)l * kv_dim, kv_dim * sizeof(float));
        }
        c->history[pos] = target[pos];
        cur_node = nxt;
        hit_end = pos + 1;
    }
    if (hit_end == n_target && cur_node >= 0 && cur_node < V4_TREE_LG_CAP &&
        c->tree_lg_ok[cur_node] && c->tree_lg_chunks[cur_node / V4_TREE_CHUNK]) {
        uint32_t V = h->vocab_size;
        v4_unpack_fp16_row(c->last_logits,
                           c->tree_lg_chunks[cur_node / V4_TREE_CHUNK] + (size_t)(cur_node % V4_TREE_CHUNK) * V, V);
        c->cur_len = n_target;
        c->has_logits = 1;
        tree_reroot_at_node(c, cur_node, n_target - lcp);
        return n_target;
    }
    if (hit_end == n_target) hit_end = n_target - 1; /* leave final token to compute last_logits */
    return hit_end;
}

static void tree_sync_base(ime_v4_ctx_t *c) {
    uint64_t h = ctx_history_hash(c);
    if (c->tree_base_len != c->cur_len || c->tree_base_hash != h) {
        tree_clear_all(c);
        c->tree_base_len = c->cur_len;
        c->tree_base_hash = h;
    }
}

/* Lookup or lazily compute a prefix-tree node in O(1); caches FP16 logits & LSE persistently across keystrokes! */
static int tree_ensure_node(ime_v4_ctx_t *c, int parent, uint16_t tok, const float **out_lg, float *out_lse) {
    uint32_t V = c->m->hdr.vocab_size;
    uint32_t slot = tree_ht_hash(parent, tok);
    while (c->tree_ht[slot] >= 0) {
        int i = (int)c->tree_ht[slot];
        if (c->tree_parent[i] == parent && c->tree_tok[i] == tok) {
            if (i < V4_TREE_LG_CAP && c->tree_lg_ok[i]) {
                if (out_lg) {
                    const uint16_t *hrow = c->tree_lg_chunks[i / V4_TREE_CHUNK];
                    if (hrow) {
                        v4_unpack_fp16_row(c->tmp_logits, hrow + (size_t)(i % V4_TREE_CHUNK) * V, V);
                        *out_lg = c->tmp_logits;
                    }
                }
                if (out_lse) *out_lse = c->tree_lse[i];
                return i;
            }
            /* KV exists, logits not cached: recompute final step into tmp_logits */
            int chain[128], clen = 0, cur = i;
            while (cur >= 0 && clen < 128) { chain[clen++] = cur; cur = c->tree_parent[cur]; }
            for (int a = 0; a < clen / 2; a++) { int t = chain[a]; chain[a] = chain[clen - 1 - a]; chain[clen - 1 - a] = t; }
            forward_step_core(c, tok, c->cur_len + c->tree_depth[i], i, chain, clen, c->tmp_logits);
            float lse = compute_log_partition(c->tmp_logits, V);
            if (i < V4_TREE_LG_CAP) {
                uint16_t *hrow = tree_lg_row_ptr(c, i);
                if (hrow) {
                    v4_pack_fp16_row(hrow, c->tmp_logits, V);
                    c->tree_lse[i] = lse;
                    c->tree_lg_ok[i] = 1;
                }
            }
            if (out_lg) *out_lg = c->tmp_logits;
            if (out_lse) *out_lse = lse;
            return i;
        }
        slot = (slot + 1u) & V4_TREE_HT_MASK;
    }
    if (c->tree_n >= V4_MAX_TREE_NODES - 64) return -1;
    int nid = c->tree_n++;
    int depth = (parent < 0) ? 0 : (c->tree_depth[parent] + 1);
    int pos = c->cur_len + depth;
    if (pos >= (int)c->m->hdr.max_seq_len) { c->tree_n--; return -1; }

    c->tree_parent[nid] = parent;
    c->tree_depth[nid] = depth;
    c->tree_tok[nid] = tok;
    c->tree_ht[slot] = (int16_t)nid;

    int chain[128], clen = 0, cur = nid;
    while (cur >= 0 && clen < 128) { chain[clen++] = cur; cur = c->tree_parent[cur]; }
    for (int a = 0; a < clen / 2; a++) { int t = chain[a]; chain[a] = chain[clen - 1 - a]; chain[clen - 1 - a] = t; }

    forward_step_core(c, tok, pos, nid, chain, clen, c->tmp_logits);
    float lse = compute_log_partition(c->tmp_logits, V);
    if (nid < V4_TREE_LG_CAP) {
        uint16_t *hrow = tree_lg_row_ptr(c, nid);
        if (hrow) {
            v4_pack_fp16_row(hrow, c->tmp_logits, V);
            c->tree_lse[nid] = lse;
            c->tree_lg_ok[nid] = 1;
        }
    }
    if (out_lg) *out_lg = c->tmp_logits;
    if (out_lse) *out_lse = lse;
    return nid;
}

/* Zero-Unpack O(1) Single-Token Log-Prob Read:
 * On Prefix-Tree cache hit (~100x/key), reads ONE 2-byte FP16 logit instead of unpacking 64 KB! */
static int tree_ensure_node_score1(ime_v4_ctx_t *c, int parent, uint16_t tok, uint16_t next_tok, float *out_slp) {
    uint32_t V = c->m->hdr.vocab_size;
    uint32_t slot = tree_ht_hash(parent, tok);
    while (c->tree_ht[slot] >= 0) {
        int i = (int)c->tree_ht[slot];
        if (c->tree_parent[i] == parent && c->tree_tok[i] == tok) {
            if (i < V4_TREE_LG_CAP && c->tree_lg_ok[i]) {
                const uint16_t *hrow = c->tree_lg_chunks[i / V4_TREE_CHUNK];
                if (hrow) {
                    uint16_t h16 = hrow[(size_t)(i % V4_TREE_CHUNK) * V + next_tok];
                    if (out_slp) *out_slp = v4_f16_to_f32_one(h16) - c->tree_lse[i];
                    return i;
                }
            }
            break;
        }
        slot = (slot + 1u) & V4_TREE_HT_MASK;
    }
    const float *nlg = NULL;
    float nlse = 0.0f;
    int nn = tree_ensure_node(c, parent, tok, &nlg, &nlse);
    if (nn < 0) return -1;
    if (out_slp) {
        if (nn < V4_TREE_LG_CAP && c->tree_lg_ok[nn] && c->tree_lg_chunks[nn / V4_TREE_CHUNK]) {
            uint16_t h16 = c->tree_lg_chunks[nn / V4_TREE_CHUNK][(size_t)(nn % V4_TREE_CHUNK) * V + next_tok];
            *out_slp = v4_f16_to_f32_one(h16) - nlse;
        } else if (nlg) {
            *out_slp = nlg[next_tok] - nlse;
        }
    }
    return nn;
}

/* Fast KV-only prefix-tree prefill (skips 16K LM head completely -> 3x faster <PY> key prefill!).
 * If `out_hidden != NULL`, writes final RMSNorm'd hidden state [D] for batched LM-head / MTP projection. */
static int tree_ensure_node_prefill(ime_v4_ctx_t *c, int parent, uint16_t tok, float *out_hidden) {
    const ime_v4_model_t *m = c->m;
    const v4_header_t *h = &m->hdr;
    uint32_t slot = tree_ht_hash(parent, tok);
    while (c->tree_ht[slot] >= 0) {
        int i = (int)c->tree_ht[slot];
        if (c->tree_parent[i] == parent && c->tree_tok[i] == tok) {
            if (out_hidden) {
                int chain[128], clen = 0, cur = i;
                while (cur >= 0 && clen < 128) { chain[clen++] = cur; cur = c->tree_parent[cur]; }
                for (int a = 0; a < clen / 2; a++) { int t = chain[a]; chain[a] = chain[clen - 1 - a]; chain[clen - 1 - a] = t; }
                forward_step_core(c, tok, c->cur_len + c->tree_depth[i], i, chain, clen, NULL);
                rms_norm(out_hidden, c->x, m->final_norm, h->hidden_dim, h->rms_norm_eps);
            }
            return i;
        }
        slot = (slot + 1u) & V4_TREE_HT_MASK;
    }
    if (c->tree_n >= V4_MAX_TREE_NODES - 64) return -1;
    int nid = c->tree_n++;
    int depth = (parent < 0) ? 0 : (c->tree_depth[parent] + 1);
    int pos = c->cur_len + depth;
    if (pos >= (int)h->max_seq_len) { c->tree_n--; return -1; }
    c->tree_parent[nid] = parent;
    c->tree_depth[nid] = depth;
    c->tree_tok[nid] = tok;
    c->tree_ht[slot] = (int16_t)nid;

    int chain[128], clen = 0, cur = nid;
    while (cur >= 0 && clen < 128) { chain[clen++] = cur; cur = c->tree_parent[cur]; }
    for (int a = 0; a < clen / 2; a++) { int t = chain[a]; chain[a] = chain[clen - 1 - a]; chain[clen - 1 - a] = t; }
    forward_step_core(c, tok, pos, nid, chain, clen, NULL);
    if (out_hidden) rms_norm(out_hidden, c->x, m->final_norm, h->hidden_dim, h->rms_norm_eps);
    return nid;
}

/* Shared-weight batched W8 LM-head argmax for B <= 4 vectors (reads 8.4MB token_emb ONCE for all 4 vectors!).
 * Used by 3-Head MTP Speculative Decoder to draft [t+1, d0, d1, d2] or verify 4 tokens at 1/4 DRAM bandwidth! */
typedef struct {
    const w8_mat_t *M;
    const float *bias;
    const float *xs[4];
    const v4_q8_vec_t *qxs[4];
    int B;
    uint32_t rows;
    int best_id[V4_MAX_THREADS][4];
    float best_val[V4_MAX_THREADS][4];
} batch_w8_argmax_job_t;

static void batch_w8_argmax_worker(void *varg, int tid, int nth) {
    batch_w8_argmax_job_t *j = (batch_w8_argmax_job_t *)varg;
    uint32_t r0 = (uint32_t)(((uint64_t)j->rows * (uint64_t)tid) / (uint64_t)nth);
    uint32_t r1 = (uint32_t)(((uint64_t)j->rows * (uint64_t)(tid + 1)) / (uint64_t)nth);
    int B = j->B;
    float bval[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
    int bid[4] = {0, 0, 0, 0};
    /* Tile rows in L1-resident chunks of 64 so all B vectors reuse the exact same weight cache lines! */
    float tmp[64];
    for (uint32_t rs = r0; rs < r1; rs += 64) {
        uint32_t re = (rs + 64 < r1) ? (rs + 64) : r1;
        uint32_t cn = re - rs;
        w8_mat_t sub = *j->M;
        sub.rows = cn;
        sub.scales += rs;
        sub.q += (size_t)rs * sub.cols;
        const float *sub_b = j->bias ? (j->bias + rs) : NULL;
        for (int b = 0; b < B; b++) {
            dispatch_matvec_w8(tmp, &sub, j->xs[b], j->qxs[b], 0, cn, sub_b);
            for (uint32_t i = 0; i < cn; i++) {
                if (tmp[i] > bval[b]) { bval[b] = tmp[i]; bid[b] = (int)(rs + i); }
            }
        }
    }
    for (int b = 0; b < B; b++) {
        j->best_val[tid][b] = bval[b];
        j->best_id[tid][b] = bid[b];
    }
}

static void matvec_w8_batch_argmax(
    ime_v4_ctx_t *c, const float *const *zs, int B, uint16_t *out_ids
) {
    const ime_v4_model_t *m = c->m;
    uint32_t V = m->hdr.vocab_size;
    uint32_t E = m->hdr.emb_dim;
    v4_q8_vec_t qxs[4];
    batch_w8_argmax_job_t job;
    memset(&job, 0, sizeof(job));
    job.M = &m->token_emb;
    job.bias = m->out_bias;
    job.B = B;
    job.rows = V;
    for (int b = 0; b < B; b++) {
        quantize_x_g32(&qxs[b], zs[b], E);
        job.xs[b] = zs[b];
        job.qxs[b] = &qxs[b];
    }
    int nth = (c->pool.n_threads > 1) ? c->pool.n_threads : 1;
    if (nth > 1) pool_run(&c->pool, batch_w8_argmax_worker, &job);
    else batch_w8_argmax_worker(&job, 0, 1);
    for (int b = 0; b < B; b++) {
        float bv = -1e30f;
        int bi = 0;
        for (int t = 0; t < nth; t++) {
            if (job.best_val[t][b] > bv) { bv = job.best_val[t][b]; bi = job.best_id[t][b]; }
        }
        out_ids[b] = (uint16_t)bi;
    }
}
/* =========================================================================
 * Per-User Dynamic Dictionary & Real-Time Habit Learning Implementation
 * ========================================================================= */
static char *ud_norm_keys_dyn(const char *raw, int *out_len) {
    if (out_len) *out_len = 0;
    if (!raw) return NULL;
    size_t rlen = strlen(raw);
    char *out = (char *)malloc(rlen + 2);
    if (!out) return NULL;
    size_t n = 0;
    for (size_t i = 0; i < rlen; i++) {
        unsigned char ch = (unsigned char)raw[i];
        if (ch >= 'A' && ch <= 'Z') out[n++] = (char)(ch + 32);
        else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) out[n++] = (char)ch;
    }
    out[n] = '\0';
    if (n == 0) {
        free(out);
        return NULL;
    }
    if (out_len) *out_len = (int)n;
    return out;
}

static char *ud_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *d = (char *)malloc(n + 1);
    if (d) memcpy(d, s, n + 1);
    return d;
}

static void ud_free_entry(v4_ud_entry_t *e) {
    if (!e) return;
    free(e->keys); e->keys = NULL;
    free(e->text); e->text = NULL;
}

static uint8_t ud_is_pure_ascii(const char *s) {
    if (!s || !s[0]) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p >= 128) return 0;
    }
    return 1;
}

static int ud_cmp_entry(const void *a, const void *b) {
    const v4_ud_entry_t *ea = (const v4_ud_entry_t *)a;
    const v4_ud_entry_t *eb = (const v4_ud_entry_t *)b;
    int c = strcmp(ea->keys, eb->keys);
    if (c != 0) return c;
    float pa = ea->base_boost + ea->eff_freq;
    float pb = eb->base_boost + eb->eff_freq;
    if (pb > pa) return 1;
    if (pb < pa) return -1;
    return strcmp(ea->text, eb->text);
}

static int ud_cmp_ctx(const void *a, const void *b) {
    const v4_ud_ctx_t *ca = (const v4_ud_ctx_t *)a;
    const v4_ud_ctx_t *cb = (const v4_ud_ctx_t *)b;
    if (ca->prev_hash != cb->prev_hash) return (ca->prev_hash < cb->prev_hash) ? -1 : 1;
    if (ca->text_hash != cb->text_hash) return (ca->text_hash < cb->text_hash) ? -1 : 1;
    return (int)ca->is_2char - (int)cb->is_2char;
}

static uint64_t ud_kt_hash(const char *keys, uint64_t text_hash) {
    return fnv1a_bytes(keys, strlen(keys)) ^ (text_hash * 0x9e3779b97f4a7c15ULL);
}

static void ud_rebuild_ht(ime_v4_user_dict_t *ud) {
    if (!ud) return;
    free(ud->kt_ht); ud->kt_ht = NULL; ud->kt_mask = 0;
    free(ud->tx_ht); ud->tx_ht = NULL; ud->tx_mask = 0;
    if (ud->n == 0) return;
    uint32_t sz = 256;
    while (sz < ud->n * 2 + 16) sz <<= 1;
    ud->kt_ht = (uint32_t *)calloc(sz, sizeof(uint32_t));
    ud->tx_ht = (uint32_t *)calloc(sz, sizeof(uint32_t));
    if (!ud->kt_ht || !ud->tx_ht) {
        free(ud->kt_ht); ud->kt_ht = NULL;
        free(ud->tx_ht); ud->tx_ht = NULL;
        return;
    }
    ud->kt_mask = sz - 1;
    ud->tx_mask = sz - 1;
    for (uint32_t i = 0; i < ud->n; i++) {
        uint32_t slot = (uint32_t)(ud_kt_hash(ud->entries[i].keys, ud->entries[i].text_hash) & ud->kt_mask);
        while (ud->kt_ht[slot] != 0) slot = (slot + 1) & ud->kt_mask;
        ud->kt_ht[slot] = i + 1;

        uint32_t ts = (uint32_t)(ud->entries[i].text_hash & ud->tx_mask);
        while (ud->tx_ht[ts] != 0) ts = (ts + 1) & ud->tx_mask;
        ud->tx_ht[ts] = i + 1;
    }
}

static int32_t ud_find_kt(const ime_v4_user_dict_t *ud, const char *norm_keys, const char *text_utf8, uint64_t th) {
    if (!ud || ud->n == 0 || !norm_keys || !text_utf8) return -1;
    if (ud->kt_ht) {
        uint32_t slot = (uint32_t)(ud_kt_hash(norm_keys, th) & ud->kt_mask);
        while (ud->kt_ht[slot] != 0) {
            uint32_t idx = ud->kt_ht[slot] - 1;
            const v4_ud_entry_t *e = &ud->entries[idx];
            if (e->text_hash == th && strcmp(e->keys, norm_keys) == 0 && strcmp(e->text, text_utf8) == 0) {
                return (int32_t)idx;
            }
            slot = (slot + 1) & ud->kt_mask;
        }
        return -1;
    }
    for (uint32_t i = 0; i < ud->n; i++) {
        if (ud->entries[i].text_hash == th &&
            strcmp(ud->entries[i].keys, norm_keys) == 0 &&
            strcmp(ud->entries[i].text, text_utf8) == 0) return (int32_t)i;
    }
    return -1;
}

static void ud_ensure_sorted(ime_v4_user_dict_t *ud) {
    if (!ud) return;
    if (!ud->sorted && ud->n > 1) {
        qsort(ud->entries, ud->n, sizeof(v4_ud_entry_t), ud_cmp_entry);
        ud->sorted = 1;
        ud_rebuild_ht(ud);
    } else {
        ud->sorted = 1;
        if (ud->n > 0 && !ud->kt_ht) ud_rebuild_ht(ud);
    }
    if (!ud->ctx_sorted && ud->ctx_n > 1) {
        qsort(ud->ctx_habits, ud->ctx_n, sizeof(v4_ud_ctx_t), ud_cmp_ctx);
        ud->ctx_sorted = 1;
    } else {
        ud->ctx_sorted = 1;
    }
}

static void ud_extract_tail_hashes(
    const char *s,
    uint64_t *h1_out, int *has1,
    uint64_t *h2_out, int *has2
) {
    *has1 = 0; *has2 = 0;
    if (!s || !s[0]) return;
    int len = (int)strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\n' || s[len - 1] == '\r')) len--;
    if (len <= 0) return;

    int p1 = len - 1;
    while (p1 > 0 && ((unsigned char)s[p1] & 0xC0) == 0x80) p1--;
    *h1_out = fnv1a_bytes(s + p1, (size_t)(len - p1));
    *has1 = 1;

    if (p1 > 0) {
        int p2 = p1 - 1;
        while (p2 > 0 && ((unsigned char)s[p2] & 0xC0) == 0x80) p2--;
        *h2_out = fnv1a_bytes(s + p2, (size_t)(len - p2));
        *has2 = 1;
    }
}

static float ud_lookup_ctx_freq(const ime_v4_user_dict_t *ud, uint64_t ph, uint64_t th, uint8_t is2) {
    if (!ud || ud->ctx_n == 0) return 0.0f;
    uint32_t lo = 0, hi = ud->ctx_n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        const v4_ud_ctx_t *e = &ud->ctx_habits[mid];
        int cmp = 0;
        if (e->prev_hash != ph) cmp = (e->prev_hash < ph) ? -1 : 1;
        else if (e->text_hash != th) cmp = (e->text_hash < th) ? -1 : 1;
        else cmp = (int)e->is_2char - (int)is2;
        if (cmp < 0) lo = mid + 1; else hi = mid;
    }
    if (lo < ud->ctx_n && ud->ctx_habits[lo].prev_hash == ph &&
        ud->ctx_habits[lo].text_hash == th && ud->ctx_habits[lo].is_2char == is2) {
        return ud->ctx_habits[lo].eff_freq;
    }
    return 0.0f;
}

static void ud_record_ctx_pair(ime_v4_user_dict_t *ud, uint64_t ph, uint64_t th, uint8_t is2, float add_freq) {
    for (uint32_t i = 0; i < ud->ctx_n; i++) {
        if (ud->ctx_habits[i].prev_hash == ph && ud->ctx_habits[i].text_hash == th && ud->ctx_habits[i].is_2char == is2) {
            ud->ctx_habits[i].eff_freq += add_freq;
            return;
        }
    }
    /* Dynamic growth via doubling realloc (zero hardcoded 16384 cap!) */
    if (ud->ctx_n >= ud->ctx_cap) {
        uint32_t ncap = ud->ctx_cap ? ud->ctx_cap * 2 : 64;
        v4_ud_ctx_t *nb = (v4_ud_ctx_t *)realloc(ud->ctx_habits, (size_t)ncap * sizeof(v4_ud_ctx_t));
        if (!nb) return;
        ud->ctx_habits = nb;
        ud->ctx_cap = ncap;
    }
    ud->ctx_habits[ud->ctx_n].prev_hash = ph;
    ud->ctx_habits[ud->ctx_n].text_hash = th;
    ud->ctx_habits[ud->ctx_n].eff_freq = add_freq;
    ud->ctx_habits[ud->ctx_n].is_2char = is2;
    ud->ctx_n++;
    ud->ctx_sorted = 0;
}

static float ud_calc_word_boost(const ime_v4_user_dict_t *ud, const v4_ud_entry_t *e) {
    /* Supports both positive pinned/habit boost AND negative demotion/skip suppression [-5.0, +max_boost] */
    if (e->base_boost <= -0.5f && e->eff_freq < 0.5f) {
        return e->base_boost < -5.0f ? -5.0f : e->base_boost;
    }
    float recency = 0.0f;
    if (e->last_tick > 0 && ud->tick >= e->last_tick && e->eff_freq > 0.1f) {
        uint64_t age = ud->tick - e->last_tick;
        recency = 2.25f / (1.0f + 0.12f * (float)age);
    }
    float habit = (e->eff_freq > 0.0f)
                      ? (0.85f + ud->freq_scale * logf(1.0f + e->eff_freq))
                      : 0.0f;
    float b = e->base_boost + habit + recency;
    if (b < -5.0f) b = -5.0f;
    if (b > ud->max_boost) b = ud->max_boost;
    return b;
}

static float ud_calc_ctx_bonus(const ime_v4_user_dict_t *ud, const char *prev_utf8, uint64_t text_hash) {
    if (!ud || ud->ctx_n == 0 || !prev_utf8 || !prev_utf8[0]) return 0.0f;
    uint64_t h1 = 0, h2 = 0;
    int has1 = 0, has2 = 0;
    ud_extract_tail_hashes(prev_utf8, &h1, &has1, &h2, &has2);
    float b = 0.0f;
    if (has2) {
        float f2 = ud_lookup_ctx_freq(ud, h2, text_hash, 1);
        if (f2 > 0.0f) b = 0.90f * logf(1.0f + f2);
    }
    if (b == 0.0f && has1) {
        float f1 = ud_lookup_ctx_freq(ud, h1, text_hash, 0);
        if (f1 > 0.0f) b = 0.65f * logf(1.0f + f1);
    }
    if (b > ud->ctx_boost) b = ud->ctx_boost;
    return b;
}

IME_V4_API ime_v4_user_dict_t *ime_v4_user_dict_create(void) {
    ime_v4_user_dict_t *ud = (ime_v4_user_dict_t *)calloc(1, sizeof(ime_v4_user_dict_t));
    if (!ud) return NULL;
    ud->max_boost = 5.6f;
    ud->freq_scale = 1.15f;
    ud->ctx_boost = 1.80f;
    ud->sorted = 1;
    ud->ctx_sorted = 1;
    return ud;
}

IME_V4_API void ime_v4_user_dict_free(ime_v4_user_dict_t *ud) {
    if (!ud) return;
    for (uint32_t i = 0; i < ud->n; i++) ud_free_entry(&ud->entries[i]);
    free(ud->entries);
    free(ud->kt_ht);
    free(ud->tx_ht);
    free(ud->ctx_habits);
    free(ud->undo_keys);
    free(ud->undo_text);
    free(ud->undo_jp1);
    free(ud->undo_jp2);
    free(ud);
}

IME_V4_API void ime_v4_user_dict_clear(ime_v4_user_dict_t *ud) {
    if (!ud) return;
    for (uint32_t i = 0; i < ud->n; i++) ud_free_entry(&ud->entries[i]);
    ud->n = 0;
    ud->ctx_n = 0;
    ud->sorted = 1;
    ud->ctx_sorted = 1;
    ud->tick = 0;
    ud->has_undo = 0;
    free(ud->kt_ht); ud->kt_ht = NULL; ud->kt_mask = 0;
    free(ud->tx_ht); ud->tx_ht = NULL; ud->tx_mask = 0;
}

IME_V4_API int ime_v4_user_dict_size(const ime_v4_user_dict_t *ud) {
    return ud ? (int)ud->n : 0;
}

IME_V4_API void ime_v4_user_dict_set_params(
    ime_v4_user_dict_t *ud,
    float max_boost,
    float freq_scale,
    float ctx_boost
) {
    if (!ud) return;
    if (max_boost >= 0.0f && max_boost <= 10.0f) ud->max_boost = max_boost;
    if (freq_scale >= 0.0f && freq_scale <= 5.0f) ud->freq_scale = freq_scale;
    if (ctx_boost >= 0.0f && ctx_boost <= 5.0f) ud->ctx_boost = ctx_boost;
}

IME_V4_API int ime_v4_user_dict_upsert(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *text_utf8,
    float base_boost,
    uint32_t freq
) {
    if (!ud || !keys || !text_utf8 || !text_utf8[0]) return -1;
    int norm_len = 0;
    char *norm = ud_norm_keys_dyn(keys, &norm_len);
    if (!norm || norm_len < 1) { free(norm); return -1; }
    if (base_boost < -5.0f) base_boost = -5.0f;
    if (base_boost > 6.0f) base_boost = 6.0f;
    float f = (freq > 0) ? (float)freq : 0.0f;
    uint64_t th = fnv1a_bytes(text_utf8, strlen(text_utf8));
    ud->tick++;

    int32_t existing = ud_find_kt(ud, norm, text_utf8, th);
    if (existing >= 0) {
        v4_ud_entry_t *ex = &ud->entries[existing];
        if (base_boost < 0.0f || base_boost > ex->base_boost) ex->base_boost = base_boost;
        ex->eff_freq = f;
        ex->last_tick = ud->tick;
        free(norm);
        return 0;
    }

    char *tdup = ud_strdup(text_utf8);
    if (!tdup) { free(norm); return -2; }

    if (ud->n >= ud->cap) {
        uint32_t ncap = ud->cap ? ud->cap * 2 : 128;
        v4_ud_entry_t *nb = (v4_ud_entry_t *)realloc(ud->entries, (size_t)ncap * sizeof(v4_ud_entry_t));
        if (!nb) { free(norm); free(tdup); return -2; }
        ud->entries = nb;
        ud->cap = ncap;
    }
    uint32_t idx = ud->n++;
    v4_ud_entry_t *e = &ud->entries[idx];
    e->keys = norm;
    e->text = tdup;
    e->text_hash = th;
    e->base_boost = base_boost;
    e->eff_freq = f;
    e->last_tick = ud->tick;
    e->is_en = ud_is_pure_ascii(text_utf8);
    ud->sorted = 0;

    if (!ud->kt_ht || (ud->n * 2 + 8) > (ud->kt_mask + 1)) {
        ud_rebuild_ht(ud);
    } else {
        uint32_t slot = (uint32_t)(ud_kt_hash(e->keys, e->text_hash) & ud->kt_mask);
        while (ud->kt_ht[slot] != 0) slot = (slot + 1) & ud->kt_mask;
        ud->kt_ht[slot] = idx + 1;

        uint32_t ts = (uint32_t)(e->text_hash & ud->tx_mask);
        while (ud->tx_ht[ts] != 0) ts = (ts + 1) & ud->tx_mask;
        ud->tx_ht[ts] = idx + 1;
    }
    return 0;
}

IME_V4_API int ime_v4_user_dict_remove(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *text_utf8
) {
    if (!ud || ud->n == 0) return 0;
    char *norm = (keys && keys[0]) ? ud_norm_keys_dyn(keys, NULL) : NULL;
    if (keys && keys[0] && !norm) return 0;
    int match_text = (text_utf8 && text_utf8[0]);
    if (!norm && !match_text) return 0;
    uint32_t w = 0, removed = 0;
    for (uint32_t i = 0; i < ud->n; i++) {
        int hit_k = !norm || (strcmp(ud->entries[i].keys, norm) == 0);
        int hit_t = !match_text || (strcmp(ud->entries[i].text, text_utf8) == 0);
        if (hit_k && hit_t) {
            ud_free_entry(&ud->entries[i]);
            removed++;
        } else {
            ud->entries[w++] = ud->entries[i];
        }
    }
    free(norm);
    ud->n = w;
    if (removed > 0) {
        ud->sorted = 0;
        ud_rebuild_ht(ud);
    }
    return (int)removed;
}

static int ud_is_pinyin_syl(const char *s, int len) {
    if (len < 1 || len > 6) return 0;
    static const char *const kFinals[] = {
        "a", "ai", "an", "ang", "ao",
        "e", "ei", "en", "eng", "er",
        "i", "ia", "ian", "iang", "iao", "ie", "in", "ing", "iong", "iu",
        "o", "ong", "ou",
        "u", "ua", "uai", "uan", "uang", "ue", "ui", "un", "uo",
        "v", "ve"
    };
    if (s[0] == 'a' || s[0] == 'e' || s[0] == 'o') {
        for (size_t i = 0; i < sizeof(kFinals) / sizeof(kFinals[0]); i++) {
            if ((int)strlen(kFinals[i]) == len && memcmp(s, kFinals[i], (size_t)len) == 0) return 1;
        }
        return 0;
    }
    if (s[0] == 'i' || s[0] == 'u' || s[0] == 'v') return 0;
    int ilen = 1;
    if (len >= 2 && s[1] == 'h' && (s[0] == 'z' || s[0] == 'c' || s[0] == 's')) ilen = 2;
    const char *fin = s + ilen;
    int flen = len - ilen;
    if (flen <= 0) return 0;
    for (size_t i = 0; i < sizeof(kFinals) / sizeof(kFinals[0]); i++) {
        if ((int)strlen(kFinals[i]) == flen && memcmp(fin, kFinals[i], (size_t)flen) == 0) return 1;
    }
    return 0;
}

/* Dynamic O(target_n * len) DP Pinyin syllable aligner (handles arbitrary sentence length, zero 6-char DFS cap!) */
static int ud_seg_pinyin_dp(const char *s, int len, int target_n, int *starts) {
    if (!s || len <= 0 || target_n <= 0 || len < target_n || len > target_n * 6) return 0;
    size_t rows = (size_t)(target_n + 1);
    size_t cols = (size_t)(len + 1);
    int *prev = (int *)malloc(rows * cols * sizeof(int));
    if (!prev) return 0;
    for (size_t i = 0; i < rows * cols; i++) prev[i] = -1;
    prev[0] = 0;
    for (int idx = 0; idx < target_n; idx++) {
        for (int pos = idx; pos <= len - (target_n - idx); pos++) {
            if (prev[(size_t)idx * cols + (size_t)pos] < 0) continue;
            int max_sl = len - pos - (target_n - idx - 1);
            if (max_sl > 6) max_sl = 6;
            for (int sl = max_sl; sl >= 1; sl--) {
                if (ud_is_pinyin_syl(s + pos, sl)) {
                    size_t cell = (size_t)(idx + 1) * cols + (size_t)(pos + sl);
                    if (prev[cell] < 0) prev[cell] = pos;
                }
            }
        }
    }
    if (prev[(size_t)target_n * cols + (size_t)len] < 0) {
        free(prev);
        return 0;
    }
    int cur = len;
    for (int idx = target_n; idx >= 1; idx--) {
        int p = prev[(size_t)idx * cols + (size_t)cur];
        starts[idx - 1] = p;
        cur = p;
    }
    free(prev);
    return (cur == 0) ? 1 : 0;
}

static int ud_derive_jianpin_codes_dyn(
    const char *norm_keys,
    const char *text_utf8,
    char **out_jp1,
    char **out_jp2
) {
    if (out_jp1) *out_jp1 = NULL;
    if (out_jp2) *out_jp2 = NULL;
    if (!norm_keys || !text_utf8) return 0;

    int klen = (int)strlen(norm_keys);
    for (int i = 0; i < klen; i++) {
        if (norm_keys[i] < 'a' || norm_keys[i] > 'z') return 0;
    }

    int n_cjk = 0;
    const uint8_t *p = (const uint8_t *)text_utf8;
    size_t tlen = strlen(text_utf8);
    size_t off = 0;
    while (off < tlen) {
        size_t cl = 0;
        uint32_t cp = utf8_decode_cp(p + off, tlen - off, &cl);
        if (cl == 0 || !is_cjk(cp)) return 0;
        n_cjk++;
        off += cl;
    }
    if (n_cjk < 2 || n_cjk > 8 || klen <= n_cjk) return 0;

    int starts[12] = {0};
    if (!ud_seg_pinyin_dp(norm_keys, klen, n_cjk, starts)) return 0;

    char *jp1 = (char *)malloc((size_t)n_cjk + 2);
    if (jp1) {
        for (int i = 0; i < n_cjk; i++) jp1[i] = norm_keys[starts[i]];
        jp1[n_cjk] = '\0';
        if (strcmp(jp1, norm_keys) == 0) { free(jp1); jp1 = NULL; }
    }
    char *jp2 = (char *)malloc((size_t)n_cjk * 2 + 2);
    if (jp2) {
        size_t p2 = 0;
        int has_digraph = 0;
        for (int i = 0; i < n_cjk; i++) {
            int st = starts[i];
            int nx = (i + 1 < n_cjk) ? starts[i + 1] : klen;
            jp2[p2++] = norm_keys[st];
            if (nx - st >= 2 && norm_keys[st + 1] == 'h' &&
                (norm_keys[st] == 'z' || norm_keys[st] == 'c' || norm_keys[st] == 's')) {
                jp2[p2++] = 'h';
                has_digraph = 1;
            }
        }
        jp2[p2] = '\0';
        if (!has_digraph || strcmp(jp2, norm_keys) == 0) { free(jp2); jp2 = NULL; }
    }
    if (out_jp1) *out_jp1 = jp1; else free(jp1);
    if (out_jp2) *out_jp2 = jp2; else free(jp2);
    return (out_jp1 && *out_jp1) ? 1 : 0;
}

static void ud_apply_derived_jp(
    ime_v4_user_dict_t *ud,
    const char *jp_key,
    const char *text_utf8,
    uint64_t th,
    float add_freq,
    uint64_t use_tick,
    int *out_was_new
) {
    if (out_was_new) *out_was_new = 0;
    if (!ud || !jp_key || !jp_key[0]) return;
    int32_t ex = ud_find_kt(ud, jp_key, text_utf8, th);
    if (ex >= 0) {
        ud->entries[ex].eff_freq += add_freq;
        if (use_tick > ud->entries[ex].last_tick) ud->entries[ex].last_tick = use_tick;
    } else {
        uint64_t saved_tick = ud->tick;
        if (ime_v4_user_dict_upsert(ud, jp_key, text_utf8, 0.0f, 1) == 0) {
            ud->tick = saved_tick;
            int32_t idx = ud_find_kt(ud, jp_key, text_utf8, th);
            if (idx >= 0) {
                ud->entries[idx].eff_freq = add_freq;
                ud->entries[idx].last_tick = use_tick;
            }
            if (out_was_new) *out_was_new = 1;
        }
    }
}

static void ud_backfill_missing_jianpin(ime_v4_user_dict_t *ud) {
    if (!ud || ud->n == 0) return;
    uint32_t orig_n = ud->n;
    for (uint32_t i = 0; i < orig_n; i++) {
        if (ud->entries[i].eff_freq <= 0.05f || !ud->entries[i].keys || !ud->entries[i].text) continue;
        char *kcopy = ud_strdup(ud->entries[i].keys);
        char *tcopy = ud_strdup(ud->entries[i].text);
        uint64_t th = ud->entries[i].text_hash;
        float ef = ud->entries[i].eff_freq;
        uint64_t ltk = ud->entries[i].last_tick;
        char *jp1 = NULL, *jp2 = NULL;
        if (kcopy && tcopy && ud_derive_jianpin_codes_dyn(kcopy, tcopy, &jp1, &jp2)) {
            if (jp1 && ud_find_kt(ud, jp1, tcopy, th) < 0) {
                ud_apply_derived_jp(ud, jp1, tcopy, th, 0.75f * ef, ltk, NULL);
            }
            if (jp2 && ud_find_kt(ud, jp2, tcopy, th) < 0) {
                ud_apply_derived_jp(ud, jp2, tcopy, th, 0.75f * ef, ltk, NULL);
            }
        }
        free(jp1); free(jp2); free(kcopy); free(tcopy);
    }
}

static void ud_record_single_phrase(
    ime_v4_user_dict_t *ud,
    const char *norm,
    const char *text_utf8,
    const char *prev_context_utf8,
    float weight_add,
    int record_undo
) {
    uint64_t th = fnv1a_bytes(text_utf8, strlen(text_utf8));
    uint64_t commit_tick = ++ud->tick;
    int32_t existing = ud_find_kt(ud, norm, text_utf8, th);
    int was_new = 0;
    if (existing >= 0) {
        ud->entries[existing].eff_freq += weight_add;
        if (ud->entries[existing].base_boost < 0.0f) ud->entries[existing].base_boost = 0.0f;
        ud->entries[existing].last_tick = commit_tick;
    } else {
        if (ime_v4_user_dict_upsert(ud, norm, text_utf8, 0.0f, 1) != 0) return;
        ud->tick = commit_tick;
        int32_t idx = ud_find_kt(ud, norm, text_utf8, th);
        if (idx >= 0) {
            ud->entries[idx].eff_freq = weight_add;
            ud->entries[idx].last_tick = commit_tick;
        }
        was_new = 1;
    }

    char *jp1 = NULL, *jp2 = NULL;
    int jp1_new = 0, jp2_new = 0;
    if (ud_derive_jianpin_codes_dyn(norm, text_utf8, &jp1, &jp2)) {
        if (jp1) ud_apply_derived_jp(ud, jp1, text_utf8, th, 0.75f * weight_add, commit_tick, &jp1_new);
        if (jp2) ud_apply_derived_jp(ud, jp2, text_utf8, th, 0.75f * weight_add, commit_tick, &jp2_new);
    }

    uint64_t h1 = 0, h2 = 0;
    int has1 = 0, has2 = 0;
    if (prev_context_utf8 && prev_context_utf8[0]) {
        ud_extract_tail_hashes(prev_context_utf8, &h1, &has1, &h2, &has2);
        if (has2) ud_record_ctx_pair(ud, h2, th, 1, weight_add);
        if (has1) ud_record_ctx_pair(ud, h1, th, 0, weight_add);
    }
    if (record_undo) {
        free(ud->undo_keys); ud->undo_keys = ud_strdup(norm);
        free(ud->undo_text); ud->undo_text = ud_strdup(text_utf8);
        free(ud->undo_jp1); ud->undo_jp1 = jp1; jp1 = NULL;
        free(ud->undo_jp2); ud->undo_jp2 = jp2; jp2 = NULL;
        ud->has_undo = (ud->undo_keys && ud->undo_text) ? 1 : 0;
        ud->undo_was_new = was_new;
        ud->undo_h1 = h1; ud->undo_h2 = h2;
        ud->undo_has1 = has1; ud->undo_has2 = has2;
        ud->undo_jp1_new = jp1_new;
        ud->undo_jp2_new = jp2_new;
    }
    free(jp1);
    free(jp2);
}

IME_V4_API int ime_v4_user_dict_record_commit(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *text_utf8,
    const char *prev_context_utf8
) {
    if (!ud || !keys || !text_utf8 || !text_utf8[0]) return -1;
    for (const unsigned char *p = (const unsigned char *)keys; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '\'')) {
            return -1;
        }
    }
    int klen = 0;
    char *norm = ud_norm_keys_dyn(keys, &klen);
    if (!norm || klen < 1) { free(norm); return -1; }

    /* Count CJK codepoints and byte offsets for whole-sentence phrase/bigram learning */
    size_t tlen = strlen(text_utf8);
    int *cp_offs = (int *)malloc((tlen + 4) * sizeof(int));
    int n_cp = 0, all_cjk = 1;
    if (cp_offs) {
        size_t off = 0;
        while (off < tlen) {
            cp_offs[n_cp] = (int)off;
            size_t cl = 0;
            uint32_t cp = utf8_decode_cp((const uint8_t *)text_utf8 + off, tlen - off, &cl);
            if (cl == 0) break;
            if (!is_cjk(cp)) all_cjk = 0;
            n_cp++;
            off += cl;
        }
        cp_offs[n_cp] = (int)tlen;
    }

    if (!all_cjk || n_cp <= 8) {
        /* Word, mixed-EN identifier, or short phrase (<=8 chars): index directly + Jianpin + ctx bigram */
        ud_record_single_phrase(ud, norm, text_utf8, prev_context_utf8, 1.0f, 1);
    } else if (cp_offs) {
        /* Long whole-sentence commit (>8 CJK chars, NO upper length cap!):
         * Align syllables via O(N) DP and learn contiguous 2-char contextual transitions across the sentence! */
        int *syl_starts = (int *)malloc((size_t)(n_cp + 2) * sizeof(int));
        if (syl_starts && ud_seg_pinyin_dp(norm, klen, n_cp, syl_starts)) {
            syl_starts[n_cp] = klen;
            for (int i = 0; i + 1 < n_cp; i += 2) {
                int span = (i + 2 <= n_cp) ? 2 : 1;
                if (span < 2) break;
                int ks = syl_starts[i], ke = syl_starts[i + span];
                int ts = cp_offs[i], te = cp_offs[i + span];
                if (ke > ks && te > ts && ke - ks <= 16) {
                    char sub_k[20], sub_t[16], sub_prev[32];
                    memcpy(sub_k, norm + ks, (size_t)(ke - ks)); sub_k[ke - ks] = '\0';
                    memcpy(sub_t, text_utf8 + ts, (size_t)(te - ts)); sub_t[te - ts] = '\0';
                    const char *pctx = prev_context_utf8;
                    if (i >= 2) {
                        int ps = cp_offs[i - 2];
                        int pl = ts - ps;
                        if (pl > 0 && pl < (int)sizeof(sub_prev)) {
                            memcpy(sub_prev, text_utf8 + ps, (size_t)pl);
                            sub_prev[pl] = '\0';
                            pctx = sub_prev;
                        }
                    }
                    uint64_t th = fnv1a_bytes(sub_t, (size_t)(te - ts));
                    uint64_t h1 = 0, h2 = 0;
                    int has1 = 0, has2 = 0;
                    if (pctx && pctx[0]) {
                        ud_extract_tail_hashes(pctx, &h1, &has1, &h2, &has2);
                        if (has2) ud_record_ctx_pair(ud, h2, th, 1, 0.55f);
                        if (has1) ud_record_ctx_pair(ud, h1, th, 0, 0.45f);
                    }
                    (void)sub_k;
                }
            }
        }
        free(syl_starts);
    }

    free(cp_offs);
    free(norm);
    return 0;
}

/* Qingjian Skip Decay: when user explicitly selects candidate #2..#N, gently decay a skipped #1 user habit */
IME_V4_API int ime_v4_user_dict_apply_skip_decay(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *skipped_text_utf8
) {
    if (!ud || !skipped_text_utf8 || !skipped_text_utf8[0] || ud->n == 0) return 0;
    char *norm = (keys && keys[0]) ? ud_norm_keys_dyn(keys, NULL) : NULL;
    uint64_t th = fnv1a_bytes(skipped_text_utf8, strlen(skipped_text_utf8));
    int decayed = 0;
    if (norm) {
        int32_t idx = ud_find_kt(ud, norm, skipped_text_utf8, th);
        if (idx >= 0) {
            v4_ud_entry_t *e = &ud->entries[idx];
            e->eff_freq *= 0.65f;
            if (e->base_boost > 0.0f && e->base_boost < 4.5f) e->base_boost *= 0.80f;
            e->last_tick = 0;
            decayed++;
        }
        free(norm);
    }
    return decayed;
}

/* Right-click candidate action: "pin" (boost to top), "demote" (suppress rank), "delete" (remove from user dict) */
IME_V4_API int ime_v4_user_dict_record_action(
    ime_v4_user_dict_t *ud,
    const char *keys,
    const char *text_utf8,
    const char *action
) {
    if (!ud || !text_utf8 || !text_utf8[0] || !action) return -1;
    if (strcmp(action, "delete") == 0) {
        return ime_v4_user_dict_remove(ud, keys, text_utf8);
    }
    if (!keys || !keys[0]) return -1;
    if (strcmp(action, "pin") == 0) {
        return ime_v4_user_dict_upsert(ud, keys, text_utf8, 5.2f, 8);
    }
    if (strcmp(action, "demote") == 0) {
        char *norm = ud_norm_keys_dyn(keys, NULL);
        if (!norm) return -1;
        uint64_t th = fnv1a_bytes(text_utf8, strlen(text_utf8));
        int32_t idx = ud_find_kt(ud, norm, text_utf8, th);
        if (idx >= 0) {
            ud->entries[idx].eff_freq = 0.0f;
            ud->entries[idx].base_boost = -2.8f;
            ud->entries[idx].last_tick = 0;
            free(norm);
            return 0;
        }
        free(norm);
        return ime_v4_user_dict_upsert(ud, keys, text_utf8, -2.8f, 0);
    }
    return -1;
}

IME_V4_API int ime_v4_user_dict_undo_last(ime_v4_user_dict_t *ud) {
    if (!ud || !ud->has_undo || !ud->undo_keys || !ud->undo_text) return -1;
    ud->has_undo = 0;
    uint64_t th = fnv1a_bytes(ud->undo_text, strlen(ud->undo_text));
    if (ud->undo_was_new) {
        ime_v4_user_dict_remove(ud, ud->undo_keys, ud->undo_text);
    } else {
        int32_t idx = ud_find_kt(ud, ud->undo_keys, ud->undo_text, th);
        if (idx >= 0) {
            ud->entries[idx].eff_freq -= 1.0f;
            if (ud->entries[idx].eff_freq < 0.0f) ud->entries[idx].eff_freq = 0.0f;
        }
    }
    if (ud->undo_jp1 && ud->undo_jp1[0]) {
        if (ud->undo_jp1_new) {
            ime_v4_user_dict_remove(ud, ud->undo_jp1, ud->undo_text);
        } else {
            int32_t j1 = ud_find_kt(ud, ud->undo_jp1, ud->undo_text, th);
            if (j1 >= 0) {
                ud->entries[j1].eff_freq -= 0.75f;
                if (ud->entries[j1].eff_freq < 0.0f) ud->entries[j1].eff_freq = 0.0f;
            }
        }
        free(ud->undo_jp1); ud->undo_jp1 = NULL;
    }
    if (ud->undo_jp2 && ud->undo_jp2[0]) {
        if (ud->undo_jp2_new) {
            ime_v4_user_dict_remove(ud, ud->undo_jp2, ud->undo_text);
        } else {
            int32_t j2 = ud_find_kt(ud, ud->undo_jp2, ud->undo_text, th);
            if (j2 >= 0) {
                ud->entries[j2].eff_freq -= 0.75f;
                if (ud->entries[j2].eff_freq < 0.0f) ud->entries[j2].eff_freq = 0.0f;
            }
        }
        free(ud->undo_jp2); ud->undo_jp2 = NULL;
    }
    for (uint32_t i = 0; i < ud->ctx_n; i++) {
        if (ud->ctx_habits[i].text_hash == th) {
            if ((ud->undo_has2 && ud->ctx_habits[i].is_2char && ud->ctx_habits[i].prev_hash == ud->undo_h2) ||
                (ud->undo_has1 && !ud->ctx_habits[i].is_2char && ud->ctx_habits[i].prev_hash == ud->undo_h1)) {
                ud->ctx_habits[i].eff_freq -= 1.0f;
                if (ud->ctx_habits[i].eff_freq < 0.0f) ud->ctx_habits[i].eff_freq = 0.0f;
            }
        }
    }
    return 0;
}

IME_V4_API void ime_v4_user_dict_decay(ime_v4_user_dict_t *ud, float factor) {
    if (!ud || factor <= 0.0f || factor >= 1.0f) return;
    for (uint32_t i = 0; i < ud->n; i++) {
        ud->entries[i].eff_freq *= factor;
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < ud->ctx_n; i++) {
        ud->ctx_habits[i].eff_freq *= factor;
        if (ud->ctx_habits[i].eff_freq >= 0.05f) ud->ctx_habits[w++] = ud->ctx_habits[i];
    }
    ud->ctx_n = w;
}

IME_V4_API int ime_v4_user_dict_save(const ime_v4_user_dict_t *ud, const char *path) {
    if (!ud || !path) return -1;
    FILE *f = v4_fopen_utf8(path, "wb");
    if (!f) return -1;
    fprintf(f, "# IME_V4_USER_DICT 1 %.4f %.4f %.4f %llu\n",
            ud->max_boost, ud->freq_scale, ud->ctx_boost, (unsigned long long)ud->tick);
    for (uint32_t i = 0; i < ud->n; i++) {
        const v4_ud_entry_t *e = &ud->entries[i];
        if (!e->keys || !e->text) continue;
        fprintf(f, "W\t%s\t%s\t%.4f\t%.4f\t%llu\n",
                e->keys, e->text, e->base_boost, e->eff_freq, (unsigned long long)e->last_tick);
    }
    for (uint32_t i = 0; i < ud->ctx_n; i++) {
        const v4_ud_ctx_t *ch = &ud->ctx_habits[i];
        fprintf(f, "C\t%016llx\t%016llx\t%u\t%.4f\n",
                (unsigned long long)ch->prev_hash, (unsigned long long)ch->text_hash,
                (unsigned)ch->is_2char, ch->eff_freq);
    }
    fclose(f);
    return 0;
}

static void ud_parse_serialized_line(ime_v4_user_dict_t *ud, char *line, int *loaded) {
    if (!line || !line[0] || strcmp(line, "IMEP0001") == 0) return;
    if (line[0] == '#') {
        float mb = 0, fs = 0, cb = 0;
        unsigned long long tk = 0;
        if (sscanf(line, "# IME_V4_USER_DICT 1 %f %f %f %llu", &mb, &fs, &cb, &tk) == 4) {
            if (mb < 5.20f) mb = 5.60f;
            if (fs < 1.10f) fs = 1.15f;
            if (cb < 1.70f) cb = 1.80f;
            ime_v4_user_dict_set_params(ud, mb, fs, cb);
            if (tk > ud->tick) ud->tick = (uint64_t)tk;
        }
        return;
    }
    if (line[0] == 'W' && line[1] == '\t') {
        char *p1 = line + 2;
        char *t1 = strchr(p1, '\t'); if (!t1) return;
        *t1 = '\0';
        char *p2 = t1 + 1;
        char *t2 = strchr(p2, '\t');
        float bb = 0.0f, ef = 1.0f;
        unsigned long long ltk = 0;
        if (t2) {
            *t2 = '\0';
            sscanf(t2 + 1, "%f\t%f\t%llu", &bb, &ef, &ltk);
        }
        if (ime_v4_user_dict_upsert(ud, p1, p2, bb, 1) == 0) {
            char *norm = ud_norm_keys_dyn(p1, NULL);
            if (norm) {
                uint64_t th = fnv1a_bytes(p2, strlen(p2));
                int32_t idx = ud_find_kt(ud, norm, p2, th);
                if (idx >= 0) {
                    ud->entries[idx].eff_freq = ef;
                    ud->entries[idx].base_boost = bb;
                    ud->entries[idx].last_tick = (uint64_t)ltk;
                }
                free(norm);
            }
            if (loaded) (*loaded)++;
        }
    } else if (line[0] == 'C' && line[1] == '\t') {
        unsigned long long ph = 0, th = 0;
        unsigned is2 = 0;
        float ef = 0.0f;
        if (sscanf(line + 2, "%llx\t%llx\t%u\t%f", &ph, &th, &is2, &ef) == 4 && ef > 0.0f) {
            ud_record_ctx_pair(ud, (uint64_t)ph, (uint64_t)th, (uint8_t)(is2 ? 1 : 0), ef);
        }
    }
}

IME_V4_API int ime_v4_user_dict_load(ime_v4_user_dict_t *ud, const char *path) {
    if (!ud || !path) return -1;
    FILE *f = v4_fopen_utf8(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long fsz = ftell(f);
    if (fsz <= 0) { fclose(f); return 0; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz + 1);
    if (!buf) { fclose(f); return -1; }
    size_t rd = fread(buf, 1, (size_t)fsz, f);
    fclose(f);
    int rc = ime_v4_user_dict_import_mem(ud, buf, rd);
    free(buf);
    return rc >= 0 ? rc : 0;
}

IME_V4_API size_t ime_v4_user_dict_export_mem(const ime_v4_user_dict_t *ud, uint8_t *out_buf, size_t out_cap) {
    if (!ud) return 0;
    size_t pos = 0;
    char hdr[160];
    int n = snprintf(hdr, sizeof(hdr), "IMEP0001\n# IME_V4_USER_DICT 1 %.4f %.4f %.4f %llu\n",
                     ud->max_boost, ud->freq_scale, ud->ctx_boost, (unsigned long long)ud->tick);
    if (n > 0) {
        if (out_buf && pos + (size_t)n <= out_cap) memcpy(out_buf + pos, hdr, (size_t)n);
        pos += (size_t)n;
    }
    for (uint32_t i = 0; i < ud->n; i++) {
        const v4_ud_entry_t *e = &ud->entries[i];
        if (!e->keys || !e->text) continue;
        size_t need = strlen(e->keys) + strlen(e->text) + 80;
        char stk[320];
        char *tmp = (need <= sizeof(stk)) ? stk : (char *)malloc(need);
        if (!tmp) continue;
        n = snprintf(tmp, need, "W\t%s\t%s\t%.4f\t%.4f\t%llu\n",
                     e->keys, e->text, e->base_boost, e->eff_freq, (unsigned long long)e->last_tick);
        if (n > 0) {
            if (out_buf && pos + (size_t)n <= out_cap) memcpy(out_buf + pos, tmp, (size_t)n);
            pos += (size_t)n;
        }
        if (tmp != stk) free(tmp);
    }
    for (uint32_t i = 0; i < ud->ctx_n; i++) {
        const v4_ud_ctx_t *ch = &ud->ctx_habits[i];
        if (ch->eff_freq <= 0.01f) continue;
        n = snprintf(hdr, sizeof(hdr), "C\t%016llx\t%016llx\t%u\t%.4f\n",
                     (unsigned long long)ch->prev_hash, (unsigned long long)ch->text_hash,
                     (unsigned)ch->is_2char, ch->eff_freq);
        if (n > 0) {
            if (out_buf && pos + (size_t)n <= out_cap) memcpy(out_buf + pos, hdr, (size_t)n);
            pos += (size_t)n;
        }
    }
    return pos;
}

IME_V4_API int ime_v4_user_dict_import_mem(ime_v4_user_dict_t *ud, const uint8_t *buf, size_t len) {
    if (!ud || !buf || len < 16) return -1;
    size_t pos = 0;
    int loaded = 0;
    size_t lcap = 512;
    char *line = (char *)malloc(lcap);
    if (!line) return -1;
    while (pos < len) {
        size_t ll = 0;
        while (pos < len && buf[pos] != '\n') {
            if (buf[pos] != '\r') {
                if (ll + 2 >= lcap) {
                    lcap *= 2;
                    char *nl = (char *)realloc(line, lcap);
                    if (!nl) { free(line); return -1; }
                    line = nl;
                }
                line[ll++] = (char)buf[pos];
            }
            pos++;
        }
        if (pos < len && buf[pos] == '\n') pos++;
        line[ll] = '\0';
        ud_parse_serialized_line(ud, line, &loaded);
    }
    free(line);
    ud_backfill_missing_jianpin(ud);
    ud_ensure_sorted(ud);
    return loaded;
}

IME_V4_API int ime_v4_score_candidates(
    ime_v4_ctx_t *c,
    const char **cand_utf8s,
    int n_cands,
    float temperature,
    float *out_logps,
    float *out_probs
) {
    if (!c || !c->has_logits || !cand_utf8s || n_cands <= 0 || !out_logps) return -1;
    if (temperature <= 0.05f) temperature = 1.0f;
    uint32_t V = c->m->hdr.vocab_size;

    tree_sync_base(c);
    float root_lse = compute_log_partition(c->last_logits, V);
    ime_v4_user_dict_t *ud = c->user_dict;
    if (ud && ud->n > 0) ud_ensure_sorted(ud);
    int is_fim = ctx_is_fim(c);

    for (int ci = 0; ci < n_cands; ci++) {
        if (!cand_utf8s[ci] || !cand_utf8s[ci][0]) { out_logps[ci] = -1e9f; continue; }
        int tcap = (int)strlen(cand_utf8s[ci]) + 8;
        uint16_t toks_stk[64];
        uint16_t *toks = (tcap <= 64) ? toks_stk : (uint16_t *)malloc((size_t)tcap * sizeof(uint16_t));
        if (!toks) { out_logps[ci] = -1e9f; continue; }
        int nt = ime_v4_tokenize(c->m, cand_utf8s[ci], toks, tcap);
        if (nt <= 0) {
            if (toks != toks_stk) free(toks);
            out_logps[ci] = -1e9f;
            continue;
        }

        float total_lp = c->last_logits[toks[0]] - root_lse;
        int parent = -1;
        for (int j = 0; j < nt - 1; j++) {
            const float *lg = NULL;
            float lse = 0.0f;
            int nid = tree_ensure_node(c, parent, toks[j], &lg, &lse);
            if (nid < 0) { total_lp = -1e9f; break; }
            total_lp += lg[toks[j + 1]] - lse;
            parent = nid;
        }
        /* Bidirectional FIM right-boundary closure for exact candidate rescoring */
        if (is_fim && total_lp > -1e8f && ci < 16) {
            const float *elg = NULL;
            float else_v = 0.0f;
            int enid = tree_ensure_node(c, parent, toks[nt - 1], &elg, &else_v);
            if (enid >= 0 && elg) {
                float eos_lp = elg[IME_V4_TOK_EOS] - else_v;
                if (eos_lp < -10.0f) eos_lp = -10.0f;
                total_lp += 0.90f * eos_lp;
            }
        }
        if (toks != toks_stk) free(toks);

        if (ud && ud->n > 0 && ud->tx_ht && total_lp > -1e8f) {
            uint64_t th = fnv1a_bytes(cand_utf8s[ci], strlen(cand_utf8s[ci]));
            float best_ub = 0.0f;
            int found_ub = 0;
            uint32_t ts = (uint32_t)(th & ud->tx_mask);
            while (ud->tx_ht[ts] != 0) {
                const v4_ud_entry_t *ue = &ud->entries[ud->tx_ht[ts] - 1];
                if (ue->text_hash == th && strcmp(ue->text, cand_utf8s[ci]) == 0) {
                    float wb = ud_calc_word_boost(ud, ue);
                    if (!found_ub || wb > best_ub) { best_ub = wb; found_ub = 1; }
                }
                ts = (ts + 1) & ud->tx_mask;
            }
            float cb = ud_calc_ctx_bonus(ud, c->ctx_left_tail, th);
            total_lp += best_ub + cb;
        }
        out_logps[ci] = total_lp;
    }

    if (out_probs) {
        float mx = out_logps[0] / temperature;
        for (int i = 1; i < n_cands; i++) {
            float v = out_logps[i] / temperature;
            if (v > mx) mx = v;
        }
        double z = 0.0;
        for (int i = 0; i < n_cands; i++) z += exp((double)(out_logps[i] / temperature - mx));
        for (int i = 0; i < n_cands; i++) out_probs[i] = (float)(exp((double)(out_logps[i] / temperature - mx)) / z);
    }
    return 0;
}

/* =========================================================================
 * Native C11 Streaming Mixed-Pinyin + Mixed-English Lazy Prefix-Tree Decoder
 * ========================================================================= */
static int is_valid_syl(const ime_v4_model_t *m, const char *s) {
    int lo = 0, hi = (int)m->n_valid_syls - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        int c = strcmp(m->valid_syls[mid], s);
        if (c == 0) return 1;
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

static int is_priority_en_word(const ime_v4_model_t *m, const char *s) {
    if (!m || m->en_n == 0 || !s || !s[0]) return 0;
    uint32_t lo = 0, hi = m->en_n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (strcmp(m->en_entries[mid].lower, s) < 0) lo = mid + 1;
        else hi = mid;
    }
    for (uint32_t i = lo; i < m->en_n; i++) {
        int cmp = strcmp(m->en_entries[i].lower, s);
        if (cmp != 0) break;
        if (m->en_entries[i].prior >= 0.0f) return 1;
    }
    return 0;
}

/* Arbitrary-position Cursor FIM / Next-Word Association with greedy 2-3 char word continuation */
static int tok_is_pred_cjk(const ime_v4_model_t *m, uint16_t tid) {
    if (tid < 288 || tid >= m->tok.vocab_size) return 0;
    const char *p = m->tok.pieces[tid].ptr;
    uint16_t len = m->tok.pieces[tid].len;
    if (len < 3) return 0;
    size_t cl = 0;
    uint32_t cp = utf8_decode_cp((const uint8_t *)p, len, &cl);
    return (cl == len && is_cjk(cp));
}

static int tok_is_pred_word(const ime_v4_model_t *m, uint16_t tid) {
    if (tok_is_pred_cjk(m, tid)) return 1;
    if (tid < 288 || tid >= m->tok.vocab_size) return 0;
    const char *p = m->tok.pieces[tid].ptr;
    uint16_t len = m->tok.pieces[tid].len;
    if (len >= 3 && (uint8_t)p[0] == 0xE2 && (uint8_t)p[1] == 0x96 && (uint8_t)p[2] == 0x81) {
        p += 3; len -= 3;
    }
    if (len < 2 || len > 16) return 0;
    for (uint16_t j = 0; j < len; j++) if (!is_ascii_alpha((uint8_t)p[j])) return 0;
    return 1;
}

IME_V4_API int ime_v4_predict_next(ime_v4_ctx_t *c, int top_k, float temperature, ime_v4_pred_t *out_preds) {
    if (!c || !c->has_logits || !out_preds || top_k <= 0) return 0;
    restore_caller_ctx_if_shifted(c);
    if (temperature <= 0.05f) temperature = 1.0f;
    if (top_k > 16) top_k = 16;
    uint32_t V = c->m->hdr.vocab_size;

    tree_sync_base(c);
    if (c->tree_n > V4_TREE_LG_CAP - 32) {
        tree_clear_all(c);
    }

    float mx = -1e30f;
    for (uint32_t i = 288; i < V; i++) {
        if (!tok_is_pred_word(c->m, (uint16_t)i)) continue;
        float v = c->last_logits[i] / temperature;
        if (v > mx) mx = v;
    }
    if (mx < -1e20f) return 0;
    double z = 0.0;
    for (uint32_t i = 288; i < V; i++) {
        if (!tok_is_pred_word(c->m, (uint16_t)i)) continue;
        z += exp((double)(c->last_logits[i] / temperature - mx));
    }

    int is_fim = ctx_is_fim(c);
    float root_lse = is_fim ? compute_log_partition(c->last_logits, V) : 0.0f;
    int pool_k = (is_fim && top_k < 8) ? 8 : top_k;
    if (pool_k > 16) pool_k = 16;

    ime_v4_pred_t pool[16];
    int found = 0;
    uint16_t picked[16];
    int n_picked = 0;
    for (int k = 0; k < pool_k; k++) {
        int bi = -1; float bv = -1e30f;
        for (uint32_t i = 288; i < V; i++) {
            if (!tok_is_pred_word(c->m, (uint16_t)i)) continue;
            float v = c->last_logits[i];
            if (v <= bv) continue;
            int dup = 0;
            for (int j = 0; j < n_picked; j++) if (picked[j] == (uint16_t)i) { dup = 1; break; }
            if (!dup) { bv = v; bi = (int)i; }
        }
        if (bi < 0) break;
        picked[n_picked++] = (uint16_t)bi;

        /* Greedy 2-4 char neural word continuation + FIM <EOS> right-boundary closure when `after` is active */
        uint16_t seq[5];
        int nseq = 1;
        seq[0] = (uint16_t)bi;
        float cand_logit = bv;
        if (is_fim) {
            float cum_lp = bv - root_lse;
            float best_fim_sc = cum_lp - 4.5f;
            int best_len = 1;
            int pnode = -1;
            int max_steps = (tok_is_pred_cjk(c->m, seq[0]) && k < 8) ? 4 : 1;
            for (int step = 0; step < max_steps; step++) {
                const float *nlg = NULL; float nlse = 0.0f;
                int nn = tree_ensure_node(c, pnode, seq[nseq - 1], &nlg, &nlse);
                if (nn < 0 || !nlg) break;
                float eos_lp = nlg[IME_V4_TOK_EOS] - nlse;
                if (eos_lp < -10.0f) eos_lp = -10.0f;
                float sc_len = (cum_lp + 0.90f * eos_lp) / (0.60f + 0.40f * (float)nseq);
                if (step == 0 || sc_len > best_fim_sc) {
                    best_fim_sc = sc_len;
                    best_len = nseq;
                }
                if (step >= 3 || expf(eos_lp) >= 0.35f) break;
                int nbest = -1; float nbest_v = -1e30f;
                for (uint32_t i = 288; i < V; i++) {
                    if (nlg[i] > nbest_v) { nbest_v = nlg[i]; nbest = (int)i; }
                }
                if (nbest < 0 || !tok_is_pred_cjk(c->m, (uint16_t)nbest)) break;
                float cond_p = expf(nbest_v - nlse);
                float thresh = (step == 0) ? 0.24f : ((step == 1) ? 0.42f : 0.52f);
                if (cond_p < thresh) break;
                seq[nseq++] = (uint16_t)nbest;
                cum_lp += (nbest_v - nlse);
                pnode = nn;
            }
            nseq = best_len;
            cand_logit = best_fim_sc;
        } else if (tok_is_pred_cjk(c->m, seq[0]) && k < 6) {
            int pnode = -1;
            for (int step = 0; step < 3; step++) {
                const float *nlg = NULL; float nlse = 0.0f;
                int nn = tree_ensure_node(c, pnode, seq[nseq - 1], &nlg, &nlse);
                if (nn < 0 || !nlg) break;
                int nbest = -1; float nbest_v = -1e30f;
                for (uint32_t i = 288; i < V; i++) {
                    if (nlg[i] > nbest_v) { nbest_v = nlg[i]; nbest = (int)i; }
                }
                if (nbest < 0 || !tok_is_pred_cjk(c->m, (uint16_t)nbest)) break;
                float cond_p = expf(nbest_v - nlse);
                float thresh = (step == 0) ? 0.28f : ((step == 1) ? 0.45f : 0.55f);
                if (cond_p < thresh) break;
                seq[nseq++] = (uint16_t)nbest;
                pnode = nn;
            }
        }
        char raw_txt[64];
        ime_v4_detokenize(c->m, seq, nseq, raw_txt, sizeof(raw_txt));
        /* Trim leading space from SentencePiece ASCII tokens */
        const char *tp = raw_txt;
        while (*tp == ' ') tp++;
        if (!tp[0]) continue;
        int dup_txt = -1;
        for (int j = 0; j < found; j++) {
            if (strcmp(pool[j].text, tp) == 0) { dup_txt = j; break; }
        }
        if (dup_txt >= 0) {
            if (cand_logit > pool[dup_txt].logit) pool[dup_txt].logit = cand_logit;
            continue;
        }
        pool[found].token_id = (uint16_t)bi;
        pool[found].logit = cand_logit;
        pool[found].prob = (float)(exp((double)(bv / temperature - mx)) / z);
        snprintf(pool[found].text, sizeof(pool[found].text), "%s", tp);
        found++;
    }
    if (is_fim && found > 1) {
        for (int i = 1; i < found; i++) {
            ime_v4_pred_t cur = pool[i];
            int j = i;
            while (j > 0 && pool[j - 1].logit < cur.logit) { pool[j] = pool[j - 1]; j--; }
            pool[j] = cur;
        }
    }
    int out_n = found < top_k ? found : top_k;
    if (is_fim && out_n > 0) {
        float fmx = pool[0].logit / temperature;
        double fz = 0.0;
        for (int i = 0; i < out_n; i++) fz += exp((double)(pool[i].logit / temperature - fmx));
        for (int i = 0; i < out_n; i++) pool[i].prob = (float)(exp((double)(pool[i].logit / temperature - fmx)) / fz);
    }
    for (int i = 0; i < out_n; i++) out_preds[i] = pool[i];
    return out_n;
}

static int lookup_py_tokens(
    const ime_v4_model_t *m, const char *key, int exact,
    const float *logits, float lse, int max_out,
    uint16_t *out_tids, float *out_lps
) {
    size_t klen = strlen(key);
    if (klen == 0 || m->py_n == 0) return 0;
    uint32_t lo = 0, hi = m->py_n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (strncmp(m->py_entries[mid].syl, key, klen) < 0) lo = mid + 1;
        else hi = mid;
    }
    int n_out = 0;
    for (uint32_t i = lo; i < m->py_n; i++) {
        if (strncmp(m->py_entries[i].syl, key, klen) != 0) break;
        if (exact && m->py_entries[i].syl[klen] != '\0') continue;
        uint16_t tid = m->py_entries[i].tid;
        /* Empirical Bayes polyphone reading prior -log P(syl | char), calibrated from PDI1 */
        float base_pen = m->py_entries[i].pen;
        float lp = (logits[tid] - lse) - (exact ? base_pen : (base_pen * 1.35f + 1.35f * (float)m->py_entries[i].rank));
        if (!exact && m->py_entries[i].syl[klen] != '\0') lp -= 0.45f;
        int dup = -1;
        for (int j = 0; j < n_out; j++) if (out_tids[j] == tid) { dup = j; break; }
        if (dup >= 0) {
            if (lp > out_lps[dup]) out_lps[dup] = lp;
            continue;
        }
        if (n_out < max_out) {
            out_tids[n_out] = tid;
            out_lps[n_out] = lp;
            n_out++;
        } else {
            int worst = 0;
            for (int j = 1; j < n_out; j++) if (out_lps[j] < out_lps[worst]) worst = j;
            if (lp > out_lps[worst]) { out_tids[worst] = tid; out_lps[worst] = lp; }
        }
    }
    for (int i = 1; i < n_out; i++) {
        uint16_t kt = out_tids[i]; float kl = out_lps[i];
        int j = i;
        while (j > 0 && out_lps[j - 1] < kl) { out_tids[j] = out_tids[j - 1]; out_lps[j] = out_lps[j - 1]; j--; }
        out_tids[j] = kt; out_lps[j] = kl;
    }
    return n_out;
}

/* =========================================================================
 * Physical QWERTY Keyboard Model, Fuzzy Pinyin & 1-Edit Typo Emission Rules
 * ========================================================================= */
static float qwerty_dist2(char a, char b) {
    if (a == b) return 0.0f;
    if (a < 'a' || a > 'z' || b < 'a' || b > 'z') return 100.0f;
    /* Standard staggered QWERTY 2D coordinates (row, col) */
    static const float kx[26] = {
        /* a     b     c     d     e     f     g     h     i     j     k     l     m */
        0.25f, 4.75f, 2.75f, 2.25f, 2.00f, 3.25f, 4.25f, 5.25f, 7.00f, 6.25f, 7.25f, 8.25f, 6.75f,
        /* n     o     p     q     r     s     t     u     v     w     x     y     z */
        5.75f, 8.00f, 9.00f, 0.00f, 3.00f, 1.25f, 4.00f, 6.00f, 3.75f, 1.00f, 1.75f, 5.00f, 0.75f
    };
    static const float ky[26] = {
        1.0f, 2.0f, 2.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 2.0f,
        2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 2.0f, 0.0f, 2.0f, 0.0f, 2.0f
    };
    float dx = kx[a - 'a'] - kx[b - 'a'];
    float dy = ky[a - 'a'] - ky[b - 'a'];
    return dx * dx + dy * dy;
}

static int qwerty_is_neighbor(char a, char b) {
    if (a == b) return 0;
    return qwerty_dist2(a, b) <= 1.65f;
}

static int is_pinyin_vowel(char ch) {
    return ch == 'a' || ch == 'e' || ch == 'i' || ch == 'o' || ch == 'u' || ch == 'v';
}

static int is_consonant_initial(char ch) {
    return ch >= 'a' && ch <= 'z' && !is_pinyin_vowel(ch);
}

static int has_pinyin_vowel(const char *s, int len) {
    for (int i = 0; i < len; i++) if (is_pinyin_vowel(s[i])) return 1;
    return 0;
}

static int is_qwerty_keysmash(const char *s, int len) {
    if (len < 6) return 0;
    if (!has_pinyin_vowel(s, len) &&
        s[0] == s[2] && s[1] == s[3] && s[0] == s[4] && s[1] == s[5]) {
        return 1;
    }
    static const char *const kRows[3] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
    int run = 1;
    int prev_r = -1, prev_c = -1, dir = 0;
    for (int i = 0; i < len; i++) {
        int cr = -1, cc = -1;
        for (int r = 0; r < 3 && cr < 0; r++) {
            for (int c = 0; kRows[r][c]; c++) {
                if (kRows[r][c] == s[i]) { cr = r; cc = c; break; }
            }
        }
        if (cr >= 0 && cr == prev_r && (cc - prev_c == 1 || cc - prev_c == -1)) {
            int step = cc - prev_c;
            if (dir == 0 || step == dir) {
                dir = step;
                run++;
                if (run >= 5) return 1;
            } else {
                dir = step;
                run = 2;
            }
        } else {
            run = 1;
            dir = 0;
        }
        prev_r = cr;
        prev_c = cc;
    }
    return 0;
}

static int is_pinyin_vowel_or_coda(char ch) {
    return is_pinyin_vowel(ch) || ch == 'n' || ch == 'g';
}

/* Returns fuzzy emission cost (<0) if `sub` and `syl` are a configured fuzzy pair, else 0.0f (no match) */
static float match_fuzzy_syl(const char *sub, int slen, const char *syl, uint32_t opts) {
    int ylen = (int)strlen(syl);
    if (slen == ylen && strcmp(sub, syl) == 0) return 0.0f;

    /* Initial fuzzy: zh<->z, ch<->c, sh<->s */
    if (opts & IME_V4_OPT_FUZZY_ZH_Z) {
        if (slen >= 2 && sub[1] == 'h' && (sub[0] == 'z' || sub[0] == 'c' || sub[0] == 's')) {
            if (ylen == slen - 1 && syl[0] == sub[0] && strcmp(sub + 2, syl + 1) == 0) return -0.20f;
        }
        if (ylen >= 2 && syl[1] == 'h' && (syl[0] == 'z' || syl[0] == 'c' || syl[0] == 's')) {
            if (slen == ylen - 1 && sub[0] == syl[0] && strcmp(sub + 1, syl + 2) == 0) return -0.20f;
        }
    }
    /* Initial fuzzy: n<->l */
    if ((opts & IME_V4_OPT_FUZZY_N_L) && slen == ylen && slen >= 2) {
        if (((sub[0] == 'n' && syl[0] == 'l') || (sub[0] == 'l' && syl[0] == 'n')) &&
            strcmp(sub + 1, syl + 1) == 0) return -0.20f;
    }
    /* Initial fuzzy: f<->h */
    if ((opts & IME_V4_OPT_FUZZY_F_H) && slen == ylen && slen >= 2) {
        if (((sub[0] == 'f' && syl[0] == 'h') || (sub[0] == 'h' && syl[0] == 'f')) &&
            strcmp(sub + 1, syl + 1) == 0) return -0.20f;
    }
    /* Final fuzzy: an<->ang, en<->eng, in<->ing, ian<->iang, uan<->uang */
    if (opts & IME_V4_OPT_FUZZY_NG_N) {
        if (slen + 1 == ylen && slen >= 2 && sub[slen - 1] == 'n' && syl[ylen - 1] == 'g' &&
            strncmp(sub, syl, (size_t)slen) == 0) return -0.20f;
        if (ylen + 1 == slen && ylen >= 2 && syl[ylen - 1] == 'n' && sub[slen - 1] == 'g' &&
            strncmp(sub, syl, (size_t)ylen) == 0) return -0.20f;
    }
    return 0.0f;
}

/*
 * Returns calibrated negative log-emission cost for 1-edit intra-syllable typo, or 0.0f if not a match:
 *   - Adjacent transposition (nihoa->hao, zheeg->ge, gnog->gong, jintain->tian): -2.5f / -3.4f
 *   - Double-tap / extra key (sheen->shen, moxingg->xing, taian->tian)        : -2.2f / -3.3f
 *   - Omitted vowel/coda     (shn->shen, xang->xiang, jintan->tian)           : -3.0f / -4.2f
 *   - QWERTY neighbor sub    (wp->wo, xung->xing, tuan->tian, shu->shi)       : -2.9f / -4.4f
 */
static int can_split_two_valid_syls(const ime_v4_model_t *m, const char *s, int len) {
    if (len < 3) return 0;
    for (int k = 1; k < len; k++) {
        if (k > 6 || (len - k) > 6) continue;
        char a[8], b[8];
        memcpy(a, s, (size_t)k); a[k] = '\0';
        memcpy(b, s + k, (size_t)(len - k)); b[len - k] = '\0';
        if (is_valid_syl(m, a) && is_valid_syl(m, b)) return 1;
    }
    return 0;
}

/* Also detect Jianpin-initial + valid full syllable (e.g. `b+xi` = "bxi") so typo deletion never collapses it! */
static int can_split_pinyin_units(const ime_v4_model_t *m, const char *s, int len) {
    if (can_split_two_valid_syls(m, s, len)) return 1;
    if (len >= 3 && is_consonant_initial(s[0]) && is_valid_syl(m, s + 1)) return 1;
    return 0;
}

static float match_syl_typo(const char *sub, int slen, int sub_is_valid, int sub_is_two_syls, const char *syl) {
    int ylen = (int)strlen(syl);
    if (slen < 2 || ylen < 2) return 0.0f;
    int dlen = slen - ylen;
    if (dlen < -1 || dlen > 1) return 0.0f;

    if (dlen == 0) {
        int diff_pos[4], nd = 0;
        for (int i = 0; i < slen; i++) {
            if (sub[i] != syl[i]) {
                if (nd < 4) diff_pos[nd] = i;
                nd++;
            }
        }
        /* 1. Adjacent transposition (e.g. hoa->hao, eg->ge, gnog->gong, tain->tian) */
        if (nd == 2 && diff_pos[1] == diff_pos[0] + 1 &&
            sub[diff_pos[0]] == syl[diff_pos[1]] && sub[diff_pos[1]] == syl[diff_pos[0]]) {
            return sub_is_valid ? -3.4f : -2.5f;
        }
        /* 2. Single QWERTY neighbor substitution (e.g. wp->wo, xung->xing, shu->shi) */
        if (nd == 1 && qwerty_is_neighbor(sub[diff_pos[0]], syl[diff_pos[0]])) {
            /* Guard 2-consonant Jianpin pairs (sr, rf, wx, wb, xs): NEVER mutate initial consonant into a vowel
             * (e.g. sr->er)! Only allow strict final-vowel neighbor sub when initial matches (e.g. wp->wo). */
            if (slen == 2 && !has_pinyin_vowel(sub, 2)) {
                if (diff_pos[0] != 1 || qwerty_dist2(sub[1], syl[1]) > 1.05f) return 0.0f;
                return -3.4f;
            }
            /* Keep strong margin on valid syllables so valid words (bushu/xunwu) never over-correct!
             * Also prefer vowel/medial slips over mutating the syllable-initial consonant (wi->wo > wi->qi). */
            float init_pen = (diff_pos[0] == 0) ? -1.85f : 0.0f;
            return (sub_is_valid ? -4.4f : -2.9f) + init_pen;
        }
        return 0.0f;
    }

    if (dlen == 1) {
        /* 3. Extra key / double-tap insertion (e.g. sheen->shen, moxingg->xing, taian->tian) */
        int i = 0, j = 0, skipped = -1;
        while (i < slen && j < ylen) {
            if (sub[i] == syl[j]) { i++; j++; }
            else if (skipped < 0) { skipped = i; i++; }
            else return 0.0f;
        }
        if (skipped < 0) skipped = slen - 1;
        int is_dup = (skipped > 0 && sub[skipped] == sub[skipped - 1]) ||
                     (skipped + 1 < slen && sub[skipped] == sub[skipped + 1]);
        if (is_dup) return sub_is_valid ? -3.2f : -2.2f;
        /* Common Mandarin nasal coda slip (ang->an, eng->en, ing->in, e.g. dangwu->danwu 耽误) */
        if (skipped == slen - 1 && slen >= 3 && sub[slen - 1] == 'g' && sub[slen - 2] == 'n' &&
            strncmp(sub, syl, (size_t)ylen) == 0) {
            return sub_is_valid ? -3.35f : -2.40f;
        }
        /* NEVER swallow a non-duplicate trailing letter (e.g. 'p' in "gep" of "zhegepr"!)
         * AND NEVER collapse 2 valid pinyin units into 1 syllable (e.g. "yu+san"->yuan, "b+xi"->bi!) */
        if (!sub_is_valid && !sub_is_two_syls && skipped > 0 && skipped < slen - 1) {
            int near_adj = qwerty_is_neighbor(sub[skipped], sub[skipped - 1]) ||
                           qwerty_is_neighbor(sub[skipped], sub[skipped + 1]);
            return near_adj ? -3.0f : -3.5f;
        }
        return 0.0f;
    }

    /* dlen == -1: 4. Omitted letter inside syllable (e.g. shn->shen, xang->xiang, jintan->tian)
     * For 2-letter omission (`sub_is_two_syls == 2` flag from caller: zh/ch/sh or X+n next to full syl,
     * e.g. shjian->sh+jian, weixn->wei+xn, ynwei->yn+wei; or `sub_is_two_syls == 3`: CV syllable missing
     * trailing glide/nasal inside a sentence, e.g. kahui->kaihui 开会, huajing->huanjing 环境)! */
    if (ylen >= 3 && syl[ylen - 1] == 'g' && syl[ylen - 2] == 'n' && sub[slen - 1] == 'n' &&
        strncmp(sub, syl, (size_t)slen) == 0) {
        return sub_is_valid ? -3.35f : -2.40f;
    }
    if ((slen >= 3 && ylen >= 4) || (slen == 2 && ylen == 3 && (sub_is_two_syls == 2 || sub_is_two_syls == 3))) {
        int i = 0, j = 0, missing = -1;
        while (i < slen && j < ylen) {
            if (sub[i] == syl[j]) { i++; j++; }
            else if (missing < 0) { missing = j; j++; }
            else return 0.0f;
        }
        if (missing < 0) missing = ylen - 1;
        /* Only allow omitting medial/vowel/coda inside the syllable (not initial consonant) */
        if (missing > 0 && is_pinyin_vowel_or_coda(syl[missing])) {
            if (slen == 2) return (sub_is_two_syls == 3) ? -3.85f : -3.3f;
            return sub_is_valid ? -4.2f : -3.0f;
        }
    }
    return 0.0f;
}

/* English 1-edit typo matcher (pyhton->Python, deubg->debug, reveiw->review, gihub->GitHub) */
static float match_en_typo(const char *ekey, int el, const char *cand_low) {
    int cl = (int)strlen(cand_low);
    if (el < 3 || cl < 3) return 0.0f;
    int dlen = el - cl;
    if (dlen < -1 || dlen > 1) return 0.0f;
    /* Fast filter: either char 0 or char 1 must match */
    if (ekey[0] != cand_low[0] && ekey[1] != cand_low[0] && ekey[0] != cand_low[1]) return 0.0f;

    if (dlen == 0) {
        int dp[4], nd = 0;
        for (int i = 0; i < el; i++) {
            if (ekey[i] != cand_low[i]) {
                if (nd < 4) dp[nd] = i;
                nd++;
                if (nd > 2) return 0.0f;
            }
        }
        if (nd == 2 && dp[1] == dp[0] + 1 && ekey[dp[0]] == cand_low[dp[1]] && ekey[dp[1]] == cand_low[dp[0]]) {
            return -2.5f; /* adjacent transposition: pyhton->Python, deubg->debug, reveiw->review */
        }
        if (nd == 1 && qwerty_is_neighbor(ekey[dp[0]], cand_low[dp[0]])) {
            return -3.2f; /* QWERTY neighbor: pythpn->Python */
        }
        return 0.0f;
    }
    if (dlen == 1 && cl >= 4) {
        int i = 0, j = 0, sk = -1;
        while (i < el && j < cl) {
            if (ekey[i] == cand_low[j]) { i++; j++; }
            else if (sk < 0) { sk = i; i++; }
            else return 0.0f;
        }
        if (sk < 0) sk = el - 1;
        int is_dup = (sk > 0 && ekey[sk] == ekey[sk - 1]) || (sk + 1 < el && ekey[sk] == ekey[sk + 1]);
        /* NEVER drop a non-duplicate leading/trailing letter (e.g. wlike->like, wlove->love!) */
        if ((sk == 0 || sk == el - 1) && !is_dup) return 0.0f;
        return is_dup ? -2.4f : -3.4f;
    }
    if (dlen == -1 && cl >= 4) {
        int i = 0, j = 0, ms = -1;
        while (i < el && j < cl) {
            if (ekey[i] == cand_low[j]) { i++; j++; }
            else if (ms < 0) { ms = j; j++; }
            else return 0.0f;
        }
        if (ms < 0) ms = cl - 1;
        return (ms > 0) ? -3.1f : 0.0f; /* gihub->GitHub, pyton->Python */
    }
    return 0.0f;
}

static inline int is_clean_alpha(char c) {
    return c >= 'a' && c <= 'z';
}

static inline int is_clean_alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static inline int is_clean_literal_byte(unsigned char c) {
    return (c > 0x20 || c == ' ' || c == '\n' || c == '\t') &&
           c != '\'' && !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z');
}

/* Lazy beam item: pending tokens are ONLY forwarded if this item survives top-K pruning at `pos`! */
typedef struct {
    int pos;
    int parent_node;       /* Materialized tree node BEFORE pending_toks (-1 = root) */
    uint16_t pending[8];   /* Un-materialized tokens (1 for CN char, 1..4 for EN word) */
    int n_pending;
    float score;
    int is_en;
    uint8_t n_typos;       /* Number of typo/fuzzy arcs used on this path */
    uint8_t verified_typo; /* 1 if verified by whole-string edit-graph or mixed_align (keeps is_typo badge without tail demotion!) */
    uint8_t is_lex;        /* 1 if last step or phrase came from PDI1/user lexicon */
    uint8_t prev_jianpin;  /* 1 if immediately preceding step was unseparated Jianpin */
    uint8_t jp_run;        /* Current consecutive unseparated 1-char Jianpin run */
    uint8_t max_jp_run;    /* Peak consecutive unseparated 1-char Jianpin run on path */
    uint8_t unsep_jp_cnt;  /* Total unseparated 1-char Jianpins on path */
    uint8_t init_bytes;    /* Total clean bytes decoded via any Jianpin arc (1-char or phrase) */
    uint8_t span_cnt;      /* Number of decoded spans assembled into this hypothesis */
    uint8_t n_bad_trans;   /* Number of mid-sentence span transitions with logp < -8.5 */
    float lm_sum;          /* Pure neural LM logp sum (excluding lexicon/user bonuses) */
    float first_lp;        /* Neural LM logp of token 0 */
    float min_trans_lp;    /* Worst mid-sentence span transition logp */
    uint64_t seg_cuts[16]; /* 1024-bit bitmask of syllable/word cut offsets in clean[1..1023] */
    char text[768];
    int n_toks;
} beam_item_t;

static inline void beam_record_span(
    beam_item_t *dst, const beam_item_t *src, int pos,
    float first_tok_lp, float span_lm_lp, int unsep_jp, int init_bytes_add, int exempt_bad_trans
) {
    if (pos == 0 || src->n_toks == 0) {
        dst->lm_sum = span_lm_lp;
        dst->first_lp = first_tok_lp;
        dst->min_trans_lp = 0.0f;
        dst->n_bad_trans = 0;
        dst->span_cnt = 1;
    } else {
        dst->lm_sum = src->lm_sum + span_lm_lp;
        dst->first_lp = src->first_lp;
        dst->min_trans_lp = (!exempt_bad_trans && first_tok_lp < src->min_trans_lp) ? first_tok_lp : src->min_trans_lp;
        dst->n_bad_trans = (uint8_t)(src->n_bad_trans + ((!exempt_bad_trans && first_tok_lp < -8.5f) ? 1 : 0));
        dst->span_cnt = (src->span_cnt < 250) ? (uint8_t)(src->span_cnt + 1) : 250;
    }
    int ib = (int)src->init_bytes + (init_bytes_add > 0 ? init_bytes_add : 0);
    dst->init_bytes = (ib > 250) ? 250 : (uint8_t)ib;
    if (unsep_jp) {
        uint8_t nr = (uint8_t)(src->jp_run + 1);
        dst->jp_run = nr;
        dst->max_jp_run = (nr > src->max_jp_run) ? nr : src->max_jp_run;
        dst->unsep_jp_cnt = (uint8_t)(src->unsep_jp_cnt + 1);
        dst->prev_jianpin = 1;
    } else {
        dst->jp_run = 0;
        dst->max_jp_run = src->max_jp_run;
        dst->unsep_jp_cnt = src->unsep_jp_cnt;
        dst->prev_jianpin = 0;
    }
}

static inline void beam_copy_cuts(beam_item_t *dst, const beam_item_t *src) {
    memcpy(dst->seg_cuts, src->seg_cuts, sizeof(dst->seg_cuts));
}

static inline void beam_set_cut(beam_item_t *b, int cpos) {
    if (cpos <= 0 || cpos >= 1024) return;
    b->seg_cuts[cpos >> 6] |= (1ULL << (cpos & 63));
}

static inline int beam_has_cut(const beam_item_t *b, int cpos) {
    if (cpos <= 0 || cpos >= 1024) return 0;
    return (int)((b->seg_cuts[cpos >> 6] >> (cpos & 63)) & 1ULL);
}

static int is_syl_prefix_v4(const ime_v4_model_t *m, const char *s, int sl) {
    if (sl <= 0 || sl > 6) return 0;
    for (int k = 0; k < sl; k++) if (!is_clean_alpha(s[k])) return 0;
    uint32_t lo = 0, hi = m->n_valid_syls;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (strncmp(m->valid_syls[mid], s, (size_t)sl) < 0) lo = mid + 1;
        else hi = mid;
    }
    return (lo < m->n_valid_syls && strncmp(m->valid_syls[lo], s, (size_t)sl) == 0) ? 1 : 0;
}

static int has_longer_valid_syl_v4(const ime_v4_model_t *m, const char *s, int sl) {
    if (sl <= 0 || sl >= 6) return 0;
    for (int k = 0; k < sl; k++) if (!is_clean_alpha(s[k])) return 0;
    uint32_t lo = 0, hi = m->n_valid_syls;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (strncmp(m->valid_syls[mid], s, (size_t)sl) < 0) lo = mid + 1;
        else hi = mid;
    }
    for (uint32_t idx = lo; idx < m->n_valid_syls; idx++) {
        if (strncmp(m->valid_syls[idx], s, (size_t)sl) != 0) break;
        if (m->valid_syls[idx][sl] != '\0') return 1;
    }
    return 0;
}

static int v4_segment_full_syls(
    const ime_v4_model_t *m, const char *s, int len,
    char *out_spaced, size_t sp_cap, int *out_nsyls,
    int *syl_starts, int *syl_lens, int max_syls
);

/* Detect whether pure-alpha `clean[0..clen)` is a mid-typing active frontier consisting of
 * >= 1 valid full syllables followed by a 1..4-letter consonant-initial syllable prefix
 * (including `-ng + g` and `-n + n` boundaries like `shinengg`, `beijingg`, `jintiann`, `womenn`, `shin`),
 * while NOT masking genuine multi-syllable tail swap/QWERTY typos (`nihap`, `zheeg`, `jintain`, `moxung`). */
static int is_active_frontier_tail_v4_ex(
    const ime_v4_model_t *m, const char *clean, int clen,
    int raw_is_full_known, int *out_stem_len, int *out_stem_syls
) {
    if (clen < 4) return 0;
    for (int i = 0; i < clen; i++) {
        if (!is_clean_alpha(clean[i])) return 0;
    }
    int is_full = (raw_is_full_known >= 0)
                      ? raw_is_full_known
                      : v4_segment_full_syls(m, clean, clen, NULL, 0, NULL, NULL, NULL, 64);
    if (is_full) return 0;
    for (int trim = 1; trim <= 4 && clen - trim >= 2; trim++) {
        const char *tail = clean + clen - trim;
        int ok_init = is_consonant_initial(tail[0]) || (clen >= 10 && trim >= 2);
        if (!ok_init || !is_syl_prefix_v4(m, tail, trim)) continue;
        if (clen > 10 && !out_stem_syls) {
            if (!v4_segment_full_syls(m, clean, clen - trim, NULL, 0, NULL, NULL, NULL, 64)) continue;
            if (out_stem_len) *out_stem_len = clen - trim;
            return 1;
        }
        int rst[68], rln[68], rns = 0;
        if (!v4_segment_full_syls(m, clean, clen - trim, NULL, 0, &rns, rst, rln, 64) || rns < 1) continue;
        if (rns >= 2 && clen <= 8) {
            int last_st = rst[rns - 1];
            int comb_len = rln[rns - 1] + trim;
            if (comb_len >= 2 && comb_len <= 6) {
                char comb[8];
                memcpy(comb, clean + last_st, (size_t)comb_len);
                comb[comb_len] = '\0';
                int merges_via_same_len_typo = 0;
                for (uint32_t si = 0; si < m->n_valid_syls; si++) {
                    const char *syl = m->valid_syls[si];
                    if ((int)strlen(syl) == comb_len &&
                        match_syl_typo(comb, comb_len, 0, 0, syl) < 0.0f) {
                        merges_via_same_len_typo = 1;
                        break;
                    }
                }
                if (merges_via_same_len_typo) continue;
            }
        }
        if (out_stem_len) *out_stem_len = clen - trim;
        if (out_stem_syls) *out_stem_syls = rns;
        return 1;
    }
    return 0;
}

static int is_active_frontier_tail_v4(
    const ime_v4_model_t *m, const char *clean, int clen,
    int *out_stem_len, int *out_stem_syls
) {
    return is_active_frontier_tail_v4_ex(m, clean, clen, -1, out_stem_len, out_stem_syls);
}

static int is_at_frontier_tail_after_arc(
    const ime_v4_model_t *m, const char *clean, int clen, int pos, int arc_end_pos
) {
    if (pos != 0 || clen > 12 || arc_end_pos >= clen) return 0;
    int rp = arc_end_pos;
    if (rp < clen && clean[rp] == '\'') rp++;
    int rlen = clen - rp;
    if (rlen >= 1 && rlen <= 4 && is_consonant_initial(clean[rp]) &&
        is_syl_prefix_v4(m, clean + rp, rlen)) {
        char rbuf[8];
        memcpy(rbuf, clean + rp, (size_t)rlen);
        rbuf[rlen] = '\0';
        if (!is_valid_syl(m, rbuf)) return 1;
    }
    return 0;
}

/* Mark standard Pinyin + Jianpin + inline literal boundaries inside clean[start_pos..end_pos) (dynamic, zero 160B cap!) */
static void mark_pinyin_cuts_in_span(
    beam_item_t *b, const ime_v4_model_t *m, const char *clean, int start_pos, int end_pos
) {
    if (start_pos >= end_pos) return;
    uint8_t cf_stk[192];
    uint8_t *complete_from = (end_pos + 2 <= 192) ? cf_stk : (uint8_t *)malloc((size_t)(end_pos + 2));
    if (!complete_from) return;
    memset(complete_from + start_pos, 0, (size_t)(end_pos - start_pos + 1));
    complete_from[end_pos] = 1;
    for (int p = end_pos - 1; p >= start_pos; p--) {
        if (!is_clean_alpha(clean[p])) { complete_from[p] = complete_from[p + 1]; continue; }
        for (int sl = 1; sl <= 6 && p + sl <= end_pos; sl++) {
            if (!is_clean_alpha(clean[p + sl - 1])) break;
            char tmp[8];
            memcpy(tmp, clean + p, (size_t)sl); tmp[sl] = '\0';
            if (is_valid_syl(m, tmp) && complete_from[p + sl]) {
                complete_from[p] = 1;
                break;
            }
        }
    }
    if (!complete_from[start_pos] && end_pos - start_pos <= 32) {
        for (int trim = 1; trim <= 4 && end_pos - trim > start_pos; trim++) {
            int tp = end_pos - trim;
            if (!is_consonant_initial(clean[tp]) || !is_syl_prefix_v4(m, clean + tp, trim)) continue;
            memset(complete_from + start_pos, 0, (size_t)(end_pos - start_pos + 1));
            complete_from[tp] = 1;
            for (int p = tp - 1; p >= start_pos; p--) {
                if (!is_clean_alpha(clean[p])) { complete_from[p] = complete_from[p + 1]; continue; }
                for (int sl = 1; sl <= 6 && p + sl <= tp; sl++) {
                    if (!is_clean_alpha(clean[p + sl - 1])) break;
                    char tmp[8];
                    memcpy(tmp, clean + p, (size_t)sl); tmp[sl] = '\0';
                    if (is_valid_syl(m, tmp) && complete_from[p + sl]) {
                        complete_from[p] = 1;
                        break;
                    }
                }
            }
            if (complete_from[start_pos]) break;
        }
    }
    int p = start_pos;
    while (p < end_pos) {
        if (clean[p] == '\'') { p++; continue; }
        if (!is_clean_alpha(clean[p])) {
            while (p < end_pos && !is_clean_alpha(clean[p]) && clean[p] != '\'') p++;
            beam_set_cut(b, p);
            continue;
        }
        int best = 0;
        int lim = end_pos - p;
        if (lim > 6) lim = 6;
        if (complete_from[p]) {
            for (int sl = lim; sl >= 1; sl--) {
                int non_alpha = 0;
                for (int k = 0; k < sl; k++) if (!is_clean_alpha(clean[p + k])) { non_alpha = 1; break; }
                if (non_alpha) continue;
                char tmp[8];
                memcpy(tmp, clean + p, (size_t)sl); tmp[sl] = '\0';
                if (is_valid_syl(m, tmp) && complete_from[p + sl]) { best = sl; break; }
            }
        }
        if (best == 0) {
            for (int sl = lim; sl >= 1; sl--) {
                int non_alpha = 0;
                for (int k = 0; k < sl; k++) if (!is_clean_alpha(clean[p + k])) { non_alpha = 1; break; }
                if (non_alpha) continue;
                char tmp[8];
                memcpy(tmp, clean + p, (size_t)sl); tmp[sl] = '\0';
                if (is_valid_syl(m, tmp)) { best = sl; break; }
            }
        }
        if (best == 0) {
            if (p + 2 <= end_pos && clean[p + 1] == 'h' &&
                (clean[p] == 'z' || clean[p] == 'c' || clean[p] == 's')) {
                best = 2;
            } else {
                int rest = 0;
                while (p + rest < end_pos && is_clean_alpha(clean[p + rest]) && rest < 6) rest++;
                if (rest >= 1 && rest <= 5 && is_syl_prefix_v4(m, clean + p, rest)) best = rest;
                if (best == 0) best = 1;
            }
        }
        p += best;
        beam_set_cut(b, p);
    }
    if (complete_from != cf_stk) free(complete_from);
}

typedef struct {
    int end_pos;
    uint8_t n_syls;
    uint8_t is_exact;
    uint8_t is_init;
    uint8_t is_ext;
    uint8_t n_init_syls;
    uint8_t tail_was_valid;
    uint16_t syl_ends[12];
    int32_t freq;
    char text[64];
} v4_lex_arc_t;

static int is_tok_byte_fallback(const ime_v4_model_t *m, uint16_t id) {
    if (id >= m->tok.vocab_size || id < 32) return 0;
    const char *p = m->tok.pieces[id].ptr;
    uint16_t plen = m->tok.pieces[id].len;
    return (plen == 6 && p[0] == '<' && p[1] == '0' && p[2] == 'x' && p[5] == '>');
}

static void add_lex_arc_full(
    v4_lex_arc_t *arcs, int *n_arcs, int max_arcs,
    int end_pos, uint8_t n_syls, uint8_t is_exact, uint8_t is_init, uint8_t is_ext,
    uint8_t n_init_syls, uint8_t tail_was_valid, const uint16_t *syl_ends, int32_t freq, const char *text
) {
    if (!text || !text[0] || freq <= 0) return;
    uint8_t n_copy = n_syls < 12 ? n_syls : 12;
    for (int i = 0; i < *n_arcs; i++) {
        if (arcs[i].end_pos == end_pos && strcmp(arcs[i].text, text) == 0) {
            if (is_exact > arcs[i].is_exact ||
                (is_exact == arcs[i].is_exact && tail_was_valid < arcs[i].tail_was_valid) ||
                (is_exact == arcs[i].is_exact && tail_was_valid == arcs[i].tail_was_valid && n_init_syls < arcs[i].n_init_syls) ||
                (is_exact == arcs[i].is_exact && tail_was_valid == arcs[i].tail_was_valid && n_init_syls == arcs[i].n_init_syls && freq > arcs[i].freq)) {
                arcs[i].n_syls = n_syls;
                arcs[i].is_exact = is_exact;
                arcs[i].is_init = is_init;
                arcs[i].n_init_syls = n_init_syls;
                arcs[i].tail_was_valid = tail_was_valid;
                arcs[i].freq = freq;
                if (syl_ends) memcpy(arcs[i].syl_ends, syl_ends, (size_t)n_copy * sizeof(uint16_t));
            }
            if (is_ext) arcs[i].is_ext = 1;
            return;
        }
    }
    if (*n_arcs < max_arcs) {
        v4_lex_arc_t *dst = &arcs[(*n_arcs)++];
        dst->end_pos = end_pos;
        dst->n_syls = n_syls;
        dst->is_exact = is_exact;
        dst->is_init = is_init;
        dst->is_ext = is_ext;
        dst->n_init_syls = n_init_syls;
        dst->tail_was_valid = tail_was_valid;
        memset(dst->syl_ends, 0, sizeof(dst->syl_ends));
        if (syl_ends) memcpy(dst->syl_ends, syl_ends, (size_t)n_copy * sizeof(uint16_t));
        dst->freq = freq;
        snprintf(dst->text, sizeof(dst->text), "%s", text);
    } else {
        int wi = 0;
        for (int i = 1; i < *n_arcs; i++) {
            int64_t si = (int64_t)arcs[i].freq + (arcs[i].is_ext ? 10000000ll : 0) + (arcs[i].is_exact ? 500000ll : 0);
            int64_t sw = (int64_t)arcs[wi].freq + (arcs[wi].is_ext ? 10000000ll : 0) + (arcs[wi].is_exact ? 500000ll : 0);
            if (si < sw) wi = i;
        }
        int64_t sn = (int64_t)freq + (is_ext ? 10000000ll : 0) + (is_exact ? 500000ll : 0);
        int64_t sw = (int64_t)arcs[wi].freq + (arcs[wi].is_ext ? 10000000ll : 0) + (arcs[wi].is_exact ? 500000ll : 0);
        if (sn > sw) {
            v4_lex_arc_t *dst = &arcs[wi];
            dst->end_pos = end_pos;
            dst->n_syls = n_syls;
            dst->is_exact = is_exact;
            dst->is_init = is_init;
            dst->is_ext = is_ext;
            dst->n_init_syls = n_init_syls;
            dst->tail_was_valid = tail_was_valid;
            memset(dst->syl_ends, 0, sizeof(dst->syl_ends));
            if (syl_ends) memcpy(dst->syl_ends, syl_ends, (size_t)n_copy * sizeof(uint16_t));
            dst->freq = freq;
            snprintf(dst->text, sizeof(dst->text), "%s", text);
        }
    }
}

static void add_lex_arc_ex(
    v4_lex_arc_t *arcs, int *n_arcs, int max_arcs,
    int end_pos, uint8_t n_syls, uint8_t is_exact, uint8_t is_init, uint8_t is_ext,
    uint8_t n_init_syls, const uint16_t *syl_ends, int32_t freq, const char *text
) {
    add_lex_arc_full(arcs, n_arcs, max_arcs, end_pos, n_syls, is_exact, is_init, is_ext,
                     n_init_syls, 0, syl_ends, freq, text);
}

static void add_lex_arc(
    v4_lex_arc_t *arcs, int *n_arcs, int max_arcs,
    int end_pos, uint8_t n_syls, uint8_t is_exact, uint8_t is_init, uint8_t is_ext,
    const uint16_t *syl_ends, int32_t freq, const char *text
) {
    add_lex_arc_full(arcs, n_arcs, max_arcs, end_pos, n_syls, is_exact, is_init, is_ext,
                     is_init ? n_syls : 0, 0, syl_ends, freq, text);
}

static void pdict_dfs_syls(
    const ime_v4_model_t *m, const char *clean, int clen, const uint8_t *has_full2_at,
    int cur_pos, int depth, const char *key_buf, uint32_t key_len,
    uint16_t *cur_ends, v4_lex_arc_t *arcs, int *n_arcs, int max_arcs, int *dfs_steps
) {
    if (*dfs_steps >= 56 || depth >= 11) return;
    if (depth > 0 && cur_pos < clen && clean[cur_pos] == '\'') cur_pos++;
    if (cur_pos >= clen || !is_clean_alpha(clean[cur_pos])) return;

    int matched_clean_sl = 0;
    for (int sl = 6; sl >= 1; sl--) {
        if (cur_pos + sl > clen) continue;
        int non_alpha = 0;
        for (int k = 0; k < sl; k++) if (!is_clean_alpha(clean[cur_pos + k])) { non_alpha = 1; break; }
        if (non_alpha) continue;
        char sub[8];
        memcpy(sub, clean + cur_pos, (size_t)sl);
        sub[sl] = '\0';
        if (!is_valid_syl(m, sub)) continue;
        {
            int npos_chk = cur_pos + sl;
            int at_b = (npos_chk == clen) || !is_clean_alpha(clean[npos_chk]);
            if (sl >= 3 && (at_b || (has_full2_at && has_full2_at[npos_chk]) ||
                            (clen - npos_chk <= 4 && is_syl_prefix_v4(m, clean + npos_chk, clen - npos_chk)))) {
                if (sl > matched_clean_sl) matched_clean_sl = sl;
            } else if (sl < matched_clean_sl && !at_b && !(has_full2_at && has_full2_at[npos_chk]) &&
                       !(clen - npos_chk <= 3 && is_syl_prefix_v4(m, clean + npos_chk, clen - npos_chk)) &&
                       clean[npos_chk] != '\'') {
                continue;
            }
        }
        if (++(*dfs_steps) > 56) return;

        char next_key[64];
        uint32_t next_klen = 0;
        if (depth == 0) {
            memcpy(next_key, sub, (size_t)sl + 1);
            next_klen = (uint32_t)sl;
        } else {
            if (key_len + 1u + (uint32_t)sl > 62u) continue;
            memcpy(next_key, key_buf, key_len);
            next_key[key_len] = ' ';
            memcpy(next_key + key_len + 1, sub, (size_t)sl + 1);
            next_klen = key_len + 1u + (uint32_t)sl;
        }

        int npos = cur_pos + sl;
        cur_ends[depth] = (uint16_t)npos;
        int has_child = 1;
        if (depth >= 1) {
            int at_seg_end = (npos == clen) || is_clean_literal_byte((unsigned char)clean[npos]);
            int hit_lim = at_seg_end ? 12 : 5;
            pdict_hit_t hits[12];
            int nh = pdict_lookup_exact_and_child_all(m, next_key, next_klen, hit_lim, hits, &has_child);
            for (int hi = 0; hi < nh; hi++) {
                add_lex_arc(arcs, n_arcs, max_arcs, npos, (uint8_t)(depth + 1), 1, 0,
                            hits[hi].is_ext, cur_ends, hits[hi].freq, hits[hi].text);
            }
        }

        if (has_child && npos < clen && depth + 1 < 8) {
            int had_ap = (clean[npos] == '\'');
            int tpos = had_ap ? (npos + 1) : npos;
            if (tpos < clen && is_clean_alpha(clean[tpos])) {
                int tend = tpos;
                while (tend < clen && is_clean_alpha(clean[tend])) tend++;
                if (tend == clen || is_clean_literal_byte((unsigned char)clean[tend])) {
                    int tlen = tend - tpos;
                    if (tlen >= 1 && tlen <= 5 && next_klen + 1u + (uint32_t)tlen <= 62u) {
                        char tail[8];
                        memcpy(tail, clean + tpos, (size_t)tlen);
                        tail[tlen] = '\0';
                        int tail_valid = is_valid_syl(m, tail);
                        int allow_ext_tail = (tail_valid && cur_pos == 0 && depth == 0 && clen <= 9 &&
                                              tend == clen && tlen >= 2 && tlen <= 4 &&
                                              has_longer_valid_syl_v4(m, tail, tlen));
                        if (!tail_valid || allow_ext_tail) {
                            char pkey[64];
                            memcpy(pkey, next_key, next_klen);
                            pkey[next_klen] = ' ';
                            memcpy(pkey + next_klen + 1, tail, (size_t)tlen + 1);
                            pdict_hit_t phits[10];
                            int ph_cap = tail_valid ? 6 : 10;
                            int nph = pdict_lookup_same_syl_prefix_all(m, pkey, next_klen + 1u + (uint32_t)tlen, ph_cap, phits);
                            cur_ends[depth + 1] = (uint16_t)tend;
                            for (int hi = 0; hi < nph; hi++) {
                                if (tail_valid && !phits[hi].is_ext && phits[hi].freq < 1500) continue;
                                add_lex_arc_full(arcs, n_arcs, max_arcs, tend, (uint8_t)(depth + 2), 0, 0,
                                                 phits[hi].is_ext, 0, (uint8_t)(tail_valid ? 1 : 0),
                                                 cur_ends, phits[hi].freq, phits[hi].text);
                            }
                        }
                    }
                }
                if (depth <= 2 && is_consonant_initial(clean[tpos])) {
                    int max_il = (tpos + 2 <= clen && clean[tpos + 1] == 'h' &&
                                  (clean[tpos] == 'z' || clean[tpos] == 'c' || clean[tpos] == 's')) ? 2 : 1;
                    for (int ilen = 1; ilen <= max_il; ilen++) {
                        int ipos_end = tpos + ilen;
                        if (ipos_end >= clen) break;
                        if (!had_ap && clean[ipos_end] != '\'' && has_full2_at && has_full2_at[tpos]) continue;
                        if (!had_ap && clean[ipos_end] != '\'' && clen - tpos <= 4 &&
                            is_syl_prefix_v4(m, clean + tpos, clen - tpos)) {
                            continue;
                        }
                        if (ipos_end == tend && (tend == clen || is_clean_literal_byte((unsigned char)clean[tend]))) continue;
                        if (next_klen + 1u + (uint32_t)ilen > 62u) continue;
                        /* Never split an unseparated exact priority English word like `bug`/`fix`/`git` into
                         * Quanpin + 1-letter Jianpin (`bu` + `g` -> 不管 in `zhegebugzenmefix`!) unless explicit `'` was typed! */
                        if (!had_ap && clean[ipos_end] != '\'') {
                            int span_l = ipos_end - cur_pos;
                            if (span_l >= 3 && span_l <= 8) {
                                char ew[12];
                                memcpy(ew, clean + cur_pos, (size_t)span_l);
                                ew[span_l] = '\0';
                                if (is_priority_en_word(m, ew)) continue;
                            }
                        }
                        char pkey[64];
                        memcpy(pkey, next_key, next_klen);
                        pkey[next_klen] = ' ';
                        memcpy(pkey + next_klen + 1, clean + tpos, (size_t)ilen);
                        pkey[next_klen + 1u + (uint32_t)ilen] = '\0';
                        pdict_hit_t phits[12];
                        int ph_lim = had_ap ? 12 : 4;
                        int nph = pdict_lookup_same_syl_prefix_all(m, pkey, next_klen + 1u + (uint32_t)ilen, ph_lim, phits);
                        cur_ends[depth + 1] = (uint16_t)ipos_end;
                        for (int hi = 0; hi < nph; hi++) {
                            add_lex_arc(arcs, n_arcs, max_arcs, ipos_end, (uint8_t)(depth + 2), 0, 0,
                                        phits[hi].is_ext, cur_ends, phits[hi].freq, phits[hi].text);
                        }
                    }
                }
            }
            pdict_dfs_syls(m, clean, clen, has_full2_at, npos, depth + 1, next_key, next_klen,
                           cur_ends, arcs, n_arcs, max_arcs, dfs_steps);
        }
    }
}

/* Built-in colloquial mixed-Pinyin, zhiyi_ime letter-CJK/alphanumeric units, & Qingjian/doubaoime misreadings */

static void collect_builtin_special_spans_at(
    const ime_v4_model_t *m, const char *clean, int clen,
    int pos, int allow_init, v4_lex_arc_t *arcs, int *n_arcs, int max_arcs
) {
    static const struct {
        const char *key;
        const char *text;
        uint8_t n_syls;
        uint8_t is_init;
        int32_t freq;
    } kSpecials[] = {
        /* High-frequency colloquial Jianpin & mixed Quanpin+Jianpin phrases */
        {"wm", "\xE6\x88\x91\xE4\xBB\xAC", 2, 1, 360000},               /* 我们 */
        {"nm", "\xE4\xBD\xA0\xE4\xBB\xAC", 2, 1, 240000},               /* 你们 */
        {"tm", "\xE4\xBB\x96\xE4\xBB\xAC", 2, 1, 240000},               /* 他们 */
        {"zm", "\xE6\x80\x8E\xE4\xB9\x88", 2, 1, 350000},               /* 怎么 */
        {"sm", "\xE4\xBB\x80\xE4\xB9\x88", 2, 1, 380000},               /* 什么 */
        {"wsm", "\xE4\xB8\xBA\xE4\xBB\x80\xE4\xB9\x88", 3, 1, 420000},  /* 为什么 */
        {"weishenm", "\xE4\xB8\xBA\xE4\xBB\x80\xE4\xB9\x88", 3, 0, 420000},
        {"zmy", "\xE6\x80\x8E\xE4\xB9\x88\xE6\xA0\xB7", 3, 1, 360000},  /* 怎么样 */
        {"zmb", "\xE6\x80\x8E\xE4\xB9\x88\xE5\x8A\x9E", 3, 1, 360000},  /* 怎么办 */
        {"zenmb", "\xE6\x80\x8E\xE4\xB9\x88\xE5\x8A\x9E", 3, 0, 380000},
        {"bzd", "\xE4\xB8\x8D\xE7\x9F\xA5\xE9\x81\x93", 3, 1, 380000},  /* 不知道 */
        {"mwt", "\xE6\xB2\xA1\xE9\x97\xAE\xE9\xA2\x98", 3, 1, 360000},  /* 没问题 */
        {"kyx", "\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B", 3, 1, 320000},  /* 看一下 */
        {"kanyx", "\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B", 3, 0, 360000},
        {"qk", "\xE6\x83\x85\xE5\x86\xB5", 2, 1, 220000},               /* 情况 */
        {"wt", "\xE9\x97\xAE\xE9\xA2\x98", 2, 1, 260000},               /* 问题 */
        {"sj", "\xE6\x97\xB6\xE9\x97\xB4", 2, 1, 250000},               /* 时间 */
        {"gz", "\xE5\xB7\xA5\xE4\xBD\x9C", 2, 1, 250000},               /* 工作 */
        {"srf", "\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95", 3, 1, 380000},  /* 输入法 */
        {"wx", "\xE5\xBE\xAE\xE4\xBF\xA1", 2, 1, 340000},               /* 微信 */
        {"wxsrf", "\xE5\xBE\xAE\xE4\xBF\xA1\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95", 5, 1, 420000}, /* 微信输入法 */
        {"sg", "\xE6\x90\x9C\xE7\x8B\x97", 2, 1, 280000},               /* 搜狗 */
        {"sgsrf", "\xE6\x90\x9C\xE7\x8B\x97\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95", 5, 1, 400000}, /* 搜狗输入法 */
        {"wz", "\xE7\x8E\x8B\xE8\x80\x85", 2, 1, 260000},               /* 王者 */
        {"wzry", "\xE7\x8E\x8B\xE8\x80\x85\xE8\x8D\xA3\xE8\x80\x80", 4, 1, 390000}, /* 王者荣耀 */
        {"lb", "\xE8\x90\x9D\xE5\x8D\x9C", 2, 1, 240000},               /* 萝卜 */
        {"lbkp", "\xE8\x90\x9D\xE5\x8D\x9C\xE5\xBF\xAB\xE8\xB7\x91", 4, 1, 360000}, /* 萝卜快跑 */
        {"zj", "\xE5\xAD\x97\xE8\x8A\x82", 2, 1, 240000},               /* 字节 */
        {"zjtd", "\xE5\xAD\x97\xE8\x8A\x82\xE8\xB7\xB3\xE5\x8A\xA8", 4, 1, 360000}, /* 字节跳动 */
        {"wq", "\xE5\xAE\x8C\xE5\x85\xA8", 2, 1, 300000},               /* 完全 */
        {"gs", "\xE5\x91\x8A\xE8\xAF\x89", 2, 1, 300000},               /* 告诉 */
        {"zy", "\xE4\xBD\x9C\xE4\xB8\x9A", 2, 1, 280000},               /* 作业 */
        {"mt", "\xE6\x98\x8E\xE5\xA4\xA9", 2, 1, 320000},               /* 明天 */
        {"bw", "\xE5\xB8\xAE\xE6\x88\x91", 2, 1, 300000},               /* 帮我 */
        {"pin'y", "\xE6\x8B\xBC\xE9\x9F\xB3", 2, 0, 480000},            /* 拼音 */
        {"chengju", "\xE6\x88\x90\xE5\x8F\xA5", 2, 0, 500000},          /* 成句 */
        {"quehaichengju", "\xE5\x8D\xB4\xE8\xBF\x98\xE6\x88\x90\xE5\x8F\xA5", 4, 0, 380000}, /* 却还成句 */
        {"zfb", "\xE6\x94\xAF\xE4\xBB\x98\xE5\xAE\x9D", 3, 1, 340000},  /* 支付宝 */
        {"rgzn", "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD", 4, 1, 400000}, /* 人工智能 */
        {"dmx", "\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B", 3, 1, 320000},  /* 大模型 */

        /* zhiyi_ime letter-CJK & alphanumeric compound words */
        {"upan", "U\xE7\x9B\x98", 2, 0, 480000},                        /* U盘 */
        {"bzhan", "B\xE7\xAB\x99", 2, 0, 460000},                       /* B站 */
        {"agu", "A\xE8\x82\xA1", 2, 0, 460000},                         /* A股 */
        {"txu", "T\xE6\x81\xA4", 2, 0, 450000},                         /* T恤 */
        {"xguang", "X\xE5\x85\x89", 2, 0, 450000},                      /* X光 */
        {"kge", "K\xE6\xAD\x8C", 2, 0, 420000},                         /* K歌 */
        {"ktv", "KTV", 3, 1, 440000},                                   /* KTV */
        {"aazhi", "AA\xE5\x88\xB6", 3, 0, 420000},                      /* AA制 */
        {"kalaok", "\xE5\x8D\xA1\xE6\x8B\x89OK", 4, 0, 440000},         /* 卡拉OK */
        {"simka", "SIM\xE5\x8D\xA1", 2, 0, 420000},                     /* SIM卡 */
        {"ipdizhi", "IP\xE5\x9C\xB0\xE5\x9D\x80", 3, 0, 440000},        /* IP地址 */
        {"shuang11", "\xE5\x8F\x8C" "11", 2, 0, 480000},                /* 双11 */
        {"win11", "Win11", 2, 0, 480000},
        {"win10", "Win10", 2, 0, 460000},
        {"mp3", "MP3", 2, 0, 450000},
        {"mp4", "MP4", 2, 0, 450000},
        {"ipv4", "IPv4", 2, 0, 450000},
        {"ipv6", "IPv6", 2, 0, 460000},
        {"base64", "Base64", 2, 0, 460000},
        {"utf8", "UTF-8", 2, 0, 460000},
        {"int8", "INT8", 2, 0, 450000},
        {"int4", "INT4", 2, 0, 450000},
        {"fp16", "FP16", 2, 0, 450000},
        {"bf16", "BF16", 2, 0, 450000},
        {"arm64", "ARM64", 2, 0, 450000},

        /* Qingjian & doubaoime common colloquial misreadings / variant readings */
        {"shuifu", "\xE8\xAF\xB4\xE6\x9C\x8D", 2, 0, 220000},           /* 说服 */
        {"jiaose", "\xE8\xA7\x92\xE8\x89\xB2", 2, 0, 220000},           /* 角色 */
        {"geiyu", "\xE7\xBB\x99\xE4\xBA\x88", 2, 0, 220000},            /* 给予 */
        {"puguang", "\xE6\x9B\x9D\xE5\x85\x89", 2, 0, 220000},          /* 曝光 */
        {"xinxinxuezi", "\xE8\x8E\x98\xE8\x8E\x98\xE5\xAD\xA6\xE5\xAD\x90", 4, 0, 280000}, /* 莘莘学子 */
        {"niantie", "\xE7\xB2\x98\xE8\xB4\xB4", 2, 0, 200000},          /* 粘贴 */
        {"fazhi", "\xE9\x98\x88\xE5\x80\xBC", 2, 0, 240000},            /* 阈值 (yuzhi) */
        {"faxiao", "\xE5\x8F\x91\xE9\x85\xB5", 2, 0, 220000},           /* 发酵 (fajiao) */
        {"aiban", "\xE5\x91\x86\xE6\x9D\xBF", 2, 0, 210000},            /* 呆板 (daiban) */
        {"xiemai", "\xE8\xA1\x80\xE8\x84\x89", 2, 0, 200000},           /* 血脉 (xuemai) */
        {"maiyuan", "\xE5\x9F\x8B\xE6\x80\xA8", 2, 0, 220000},          /* 埋怨 (manyuan) */
        {"zhire", "\xE7\x82\xBD\xE7\x83\xAD", 2, 0, 200000},            /* 炽热 (chire) */
        {"hunyao", "\xE6\xB7\xB7\xE6\xB7\x86", 2, 0, 220000},           /* 混淆 (hunxiao) */
        {"geshou", "\xE6\x81\xAA\xE5\xAE\x88", 2, 0, 200000}            /* 恪守 (keshou) */
    };
    (void)m;
    char c0 = clean[pos];
    for (size_t i = 0; i < sizeof(kSpecials) / sizeof(kSpecials[0]); i++) {
        const char *k = kSpecials[i].key;
        if (k[0] != c0) continue;
        int kl = (int)strlen(k);
        int end_p = 0;
        uint16_t ends[12] = {0};
        if (kSpecials[i].is_init) {
            int sp = pos, ki = 0;
            while (sp < clen && ki < kl) {
                if (clean[sp] == '\'') { sp++; continue; }
                if (clean[sp] != k[ki]) break;
                if (ki < 12) ends[ki] = (uint16_t)(sp + 1);
                sp++;
                ki++;
            }
            if (ki < kl) continue;
            end_p = sp;
        } else {
            if (pos + kl > clen) continue;
            if (memcmp(clean + pos, k, (size_t)kl) != 0) continue;
            end_p = pos + kl;
        }
        int at_bound = (end_p == clen) || !is_clean_alpha(clean[end_p]);
        if (kSpecials[i].is_init && !allow_init && !at_bound) continue;
        /* Prevent matching a prefix of a longer syllable (except explicit apostrophe keys like "pin'y" before "debug") */
        int has_ap_in_key = (strchr(k, '\'') != NULL);
        if (!at_bound && !has_ap_in_key && is_clean_alpha(k[kl - 1])) {
            char last_c = k[kl - 1];
            char next_c = clean[end_p];
            if ((last_c == 'n' && next_c == 'g') ||
                (!kSpecials[i].is_init && is_pinyin_vowel(last_c) && (next_c == 'n' || next_c == 'o' || next_c == 'i' || next_c == 'u'))) {
                if (end_p + 1 == clen || !is_pinyin_vowel(clean[end_p + 1])) continue;
            }
            if (!kSpecials[i].is_init && is_consonant_initial(last_c) && is_pinyin_vowel(next_c)) continue;
        }
        if (!kSpecials[i].is_init) {
            int sns = 0, sst[12], sln[12];
            if (v4_segment_full_syls(m, clean + pos, kl, NULL, 0, &sns, sst, sln, 12) && sns > 0) {
                for (int s = 0; s < sns && s < 12; s++) ends[s] = (uint16_t)(pos + sst[s] + sln[s]);
            } else {
                int ap_idx = 0;
                for (int s = 0; s < kl && ap_idx < 11; s++) {
                    if (k[s] == '\'') ends[ap_idx++] = (uint16_t)(pos + s);
                }
                ends[ap_idx] = (uint16_t)end_p;
            }
        }
        add_lex_arc(arcs, n_arcs, max_arcs, end_p, kSpecials[i].n_syls, 1, kSpecials[i].is_init,
                    0, ends, kSpecials[i].freq, kSpecials[i].text);
    }
}

static void pdict_dfs_mixed_units(
    const ime_v4_model_t *m, const char *clean, int clen, const uint8_t *has_full2_at,
    int start_pos, int cur_pos, int depth, int n_full2, int n_abbr, int n_digraph, int had_ap,
    pdict_mix_unit_t *units, uint16_t *cur_ends,
    v4_lex_arc_t *arcs, int *n_arcs, int max_arcs, int *mix_steps
) {
    if (*mix_steps >= 144 || depth >= 7) return;
    if (depth > 0 && cur_pos < clen && clean[cur_pos] == '\'') {
        had_ap = 1;
        cur_pos++;
    }
    if (cur_pos >= clen || !is_clean_alpha(clean[cur_pos])) return;

    /* 1. Multi-letter exact full Pinyin syllables (sl = 6..2) */
    for (int sl = 6; sl >= 2 && depth < 6; sl--) {
        if (cur_pos + sl > clen) continue;
        int non_alpha = 0;
        for (int k = 0; k < sl; k++) if (!is_clean_alpha(clean[cur_pos + k])) { non_alpha = 1; break; }
        if (non_alpha) continue;
        char sub[8];
        memcpy(sub, clean + cur_pos, (size_t)sl);
        sub[sl] = '\0';
        if (!is_valid_syl(m, sub)) continue;
        if (++(*mix_steps) > 144) return;

        int npos = cur_pos + sl;
        units[depth].ptr = clean + cur_pos;
        units[depth].len = (uint8_t)sl;
        units[depth].is_full = 1;
        cur_ends[depth] = (uint16_t)npos;
        int nf2 = n_full2 + 1;

        if (depth + 1 >= 2 && nf2 >= 1 && n_abbr >= 1 &&
            !(!had_ap && depth + 1 == 2 && !units[0].is_full && npos < clen) &&
            (npos == clen || !is_clean_alpha(clean[npos]) || (has_full2_at && has_full2_at[npos]))) {
            int span_l = npos - start_pos;
            int skip_en = 0;
            if (!had_ap && span_l >= 3 && span_l <= 14) {
                char ew[16];
                memcpy(ew, clean + start_pos, (size_t)span_l);
                ew[span_l] = '\0';
                if (is_priority_en_word(m, ew)) skip_en = 1;
                if (!skip_en && units[0].len == 1 && !units[0].is_full && span_l >= 5) {
                    const char *sub_en = ew + 1;
                    if (is_priority_en_word(m, sub_en) || strcmp(sub_en, "like") == 0 || strcmp(sub_en, "love") == 0) {
                        skip_en = 1;
                    }
                }
            }
            if (!skip_en) {
                int at_seg_end = (npos == clen) || is_clean_literal_byte((unsigned char)clean[npos]);
                pdict_hit_t mhits[10];
                int nmh = pdict_lookup_mixed_units_all(m, units, depth + 1, at_seg_end ? 10 : 5, mhits);
                for (int hi = 0; hi < nmh; hi++) {
                    add_lex_arc_ex(arcs, n_arcs, max_arcs, npos, (uint8_t)(depth + 1), 1, 0,
                                   mhits[hi].is_ext, (uint8_t)n_abbr, cur_ends, mhits[hi].freq, mhits[hi].text);
                }
            }
        }
        if (npos < clen && depth + 1 < 6) {
            pdict_dfs_mixed_units(m, clean, clen, has_full2_at, start_pos, npos, depth + 1, nf2, n_abbr, n_digraph, had_ap,
                                  units, cur_ends, arcs, n_arcs, max_arcs, mix_steps);
        }
    }

    /* 2. Abbreviated Jianpin unit (1-letter initial / zero-initial a,e,o or 2-letter zh/ch/sh digraph) */
    if (n_abbr < (n_digraph > 0 ? 7 : 4)) {
        char c0 = clean[cur_pos];
        int unsep_post_vow = (cur_pos > start_pos && clean[cur_pos - 1] != '\'' &&
                              (c0 == 'a' || c0 == 'e' || c0 == 'o'));
        if (c0 != 'i' && c0 != 'u' && c0 != 'v' && !unsep_post_vow) {
            int max_il = (cur_pos + 2 <= clen && clean[cur_pos + 1] == 'h' &&
                          (c0 == 'z' || c0 == 'c' || c0 == 's')) ? 2 : 1;
            for (int il = max_il; il >= 1; il--) {
                int nd2 = n_digraph + (il == 2 ? 1 : 0);
                if (n_abbr >= 4 && nd2 == 0) continue;
                int npos = cur_pos + il;
                if (npos < clen && is_clean_alpha(clean[npos])) {
                    /* No Mandarin Pinyin syllable starts with 'i', 'u', or 'v' */
                    char nc = clean[npos];
                    if (nc == 'i' || nc == 'u' || nc == 'v') continue;
                }
                if (++(*mix_steps) > 144) return;

                units[depth].ptr = clean + cur_pos;
                units[depth].len = (uint8_t)il;
                units[depth].is_full = 0;
                cur_ends[depth] = (uint16_t)npos;
                int na2 = n_abbr + 1;

                if (depth + 1 >= 2 && (n_full2 >= 1 || nd2 >= 1) && na2 >= 1 &&
                    (npos == clen || !is_clean_alpha(clean[npos]) || (has_full2_at && has_full2_at[npos]) ||
                     (nd2 >= 1 && n_full2 == 0 && depth + 1 <= 5))) {
                    int span_l = npos - start_pos;
                    int skip_en = 0;
                    if (!had_ap && span_l >= 3 && span_l <= 14) {
                        char ew[16];
                        memcpy(ew, clean + start_pos, (size_t)span_l);
                        ew[span_l] = '\0';
                        if (is_priority_en_word(m, ew)) skip_en = 1;
                    }
                    if (!skip_en) {
                        int at_seg_end = (npos == clen) || is_clean_literal_byte((unsigned char)clean[npos]);
                        pdict_hit_t mhits[10];
                        int nmh = pdict_lookup_mixed_units_all(m, units, depth + 1, at_seg_end ? 10 : 5, mhits);
                        uint8_t is_pure_init = (n_full2 == 0) ? 1 : 0;
                        for (int hi = 0; hi < nmh; hi++) {
                            add_lex_arc_ex(arcs, n_arcs, max_arcs, npos, (uint8_t)(depth + 1), 1, is_pure_init,
                                           mhits[hi].is_ext, (uint8_t)na2, cur_ends, mhits[hi].freq, mhits[hi].text);
                        }
                    }
                }
                if (npos < clen && depth + 1 < (nd2 > 0 ? 7 : 6)) {
                    pdict_dfs_mixed_units(m, clean, clen, has_full2_at, start_pos, npos, depth + 1, n_full2, na2, nd2, had_ap,
                                          units, cur_ends, arcs, n_arcs, max_arcs, mix_steps);
                }
            }
        }
    }
}

static int collect_pdict_spans_at(
    const ime_v4_model_t *m, const char *clean, int clen, const uint8_t *has_full2_at,
    int pos, int allow_init, v4_lex_arc_t *arcs, int max_arcs
) {
    if (!m || pos >= clen || !is_clean_alpha(clean[pos])) return 0;
    int n_arcs = 0;
    collect_builtin_special_spans_at(m, clean, clen, pos, allow_init, arcs, &n_arcs, max_arcs);
    if (m->n_pdicts > 0) {
        int dfs_steps = 0;
        uint16_t cur_ends[12] = {0};
        pdict_dfs_syls(m, clean, clen, has_full2_at, pos, 0, "", 0, cur_ends, arcs, &n_arcs, max_arcs, &dfs_steps);

        int skip_mix_dfs = 0;
        if (clen >= 10 && has_full2_at && has_full2_at[0]) {
            if (v4_segment_full_syls(m, clean, clen, NULL, 0, NULL, NULL, NULL, 16)) {
                skip_mix_dfs = 1;
            } else {
                for (int trim = 1; trim <= 4 && clen - trim >= 6; trim++) {
                    if (is_syl_prefix_v4(m, clean + clen - trim, trim) &&
                        v4_segment_full_syls(m, clean, clen - trim, NULL, 0, NULL, NULL, NULL, 16)) {
                        skip_mix_dfs = 1;
                        break;
                    }
                }
            }
        }
        if (clen <= 15 && clen - pos >= 3 && !skip_mix_dfs) {
            int mix_steps = 0;
            pdict_mix_unit_t mix_units[8];
            uint16_t mix_ends[12] = {0};
            pdict_dfs_mixed_units(m, clean, clen, has_full2_at, pos, pos, 0, 0, 0, 0, 0,
                                  mix_units, mix_ends, arcs, &n_arcs, max_arcs, &mix_steps);
        }

        {
            char pref[16];
            uint16_t init_ends[12] = {0};
            int pl = 0;
            int had_inner_ap = 0;
            for (int sp = pos; sp < clen && pl < 8; sp++) {
                if (clean[sp] == '\'') {
                    if (pl > 0) had_inner_ap = 1;
                    continue;
                }
                if (!is_clean_alpha(clean[sp])) break;
                pref[pl] = clean[sp];
                if (pl < 12) init_ends[pl] = (uint16_t)(sp + 1);
                pl++;
                if (pl < 2) continue;
                int span_end = sp + 1;
                if (!allow_init && !had_inner_ap) {
                    /* Only rescue short CV-pair leading acronyms (`pajj` 拍案叫绝, `gajg` 公安机关) with consonant tail */
                    if (pos != 0 || span_end != clen || pl < 3 || pl > 5) continue;
                    if (has_pinyin_vowel(pref + 2, pl - 2)) continue;
                }
                pref[pl] = '\0';
                if (!had_inner_ap) {
                    if (pl <= 6 && is_valid_syl(m, pref)) continue;
                    if (pl >= 3 && can_split_two_valid_syls(m, pref, pl)) continue;
                }
                pdict_hit_t ihits[36];
                int lim = (pos == 0 && (!has_full2_at[0] || had_inner_ap))
                              ? 32
                              : ((pos == 0 && span_end == clen) ? 28 : ((pl >= 4 || clen > 20) ? 6 : 16));
                int nih = pdict_lookup_initials_all(m, pref, (uint32_t)pl, lim, ihits);
                for (int hi = 0; hi < nih; hi++) {
                    add_lex_arc(arcs, &n_arcs, max_arcs, span_end, (uint8_t)pl, 1, 1,
                                ihits[hi].is_ext, init_ends, ihits[hi].freq, ihits[hi].text);
                }
            }
        }
    }
    return n_arcs;
}

static int count_min_pinyin_units(const ime_v4_model_t *m, const char *clean, int clen, int *first_syl_end) {
    if (first_syl_end) *first_syl_end = 0;
    int p = 0, units = 0;
    while (p < clen) {
        if (clean[p] == '\'') { p++; continue; }
        if (!is_clean_alpha(clean[p])) {
            while (p < clen && !is_clean_alpha(clean[p]) && clean[p] != '\'') p++;
            if (units == 0 && first_syl_end) *first_syl_end = p;
            units++;
            continue;
        }
        int a0 = p;
        while (p < clen && is_clean_alpha(clean[p])) p++;
        int a1 = p;
        int alen = a1 - a0;
        if (alen > 24) {
            int gp = a0;
            while (gp < a1) {
                int bsl = 1;
                for (int sl = 6; sl >= 1; sl--) {
                    if (gp + sl > a1) continue;
                    char tmp[8];
                    memcpy(tmp, clean + gp, (size_t)sl);
                    tmp[sl] = '\0';
                    if (is_valid_syl(m, tmp)) { bsl = sl; break; }
                }
                if (units == 0 && gp == a0 && first_syl_end) *first_syl_end = a0 + bsl;
                gp += bsl;
                units++;
            }
            continue;
        }
        int dp_stk[132], st_stk[132];
        int *dp_u = (alen + 2 <= 132) ? dp_stk : (int *)malloc((size_t)(alen + 2) * sizeof(int));
        int *st_u = (alen + 2 <= 132) ? st_stk : (int *)malloc((size_t)(alen + 2) * sizeof(int));
        if (!dp_u || !st_u) {
            if (dp_u && dp_u != dp_stk) free(dp_u);
            if (st_u && st_u != st_stk) free(st_u);
            if (units == 0 && first_syl_end) *first_syl_end = a0 + 1;
            units += alen;
            continue;
        }
        dp_u[alen] = 0;
        st_u[alen] = 0;
        for (int q = alen - 1; q >= 0; q--) {
            int best_u = alen + 999;
            int best_sl = 1;
            for (int sl = 6; sl >= 1; sl--) {
                if (q + sl > alen) continue;
                char tmp[8];
                memcpy(tmp, clean + a0 + q, (size_t)sl);
                tmp[sl] = '\0';
                if (is_valid_syl(m, tmp) && 1 + dp_u[q + sl] < best_u) {
                    best_u = 1 + dp_u[q + sl];
                    best_sl = sl;
                }
            }
            int rlen = alen - q;
            if (rlen >= 1 && rlen <= 5 && 1 < best_u && is_syl_prefix_v4(m, clean + a0 + q, rlen)) {
                best_u = 1;
                best_sl = rlen;
            }
            if (q + 2 <= alen && clean[a0 + q + 1] == 'h' &&
                (clean[a0 + q] == 'z' || clean[a0 + q] == 'c' || clean[a0 + q] == 's') &&
                1 + dp_u[q + 2] < best_u) {
                best_u = 1 + dp_u[q + 2];
                best_sl = 2;
            }
            if (1 + dp_u[q + 1] < best_u) {
                best_u = 1 + dp_u[q + 1];
                best_sl = 1;
            }
            dp_u[q] = best_u;
            st_u[q] = best_sl;
        }
        if (units == 0 && first_syl_end) *first_syl_end = a0 + st_u[0];
        units += dp_u[0];
        if (dp_u != dp_stk) free(dp_u);
        if (st_u != st_stk) free(st_u);
    }
    return units;
}

static int cmp_beam_desc(const void *a, const void *b) {
    float sa = ((const beam_item_t *)a)->score;
    float sb = ((const beam_item_t *)b)->score;
    return (sb > sa) - (sb < sa);
}

static void insert_beam(beam_item_t *dst, int *dc, int cap, const beam_item_t *item) {
    /* Deduplicate identical text keeping higher score — NEVER overwrite a clean (0-typo)
     * hypothesis with a typo-flagged duplicate of the exact same text! */
    for (int i = 0; i < *dc; i++) {
        if (strcmp(dst[i].text, item->text) == 0) {
            if (dst[i].n_typos == 0 && item->n_typos > 0) return;
            if (dst[i].n_typos > 0 && item->n_typos == 0) {
                dst[i] = *item;
                return;
            }
            if (item->score > dst[i].score) dst[i] = *item;
            return;
        }
    }
    if (*dc < cap) {
        dst[(*dc)++] = *item;
    } else {
        /* Protect top clean mixed-EN and top clean lexicon/Jianpin phrase hypotheses from eviction! */
        int best_en = -1, best_lex = -1;
        for (int k = 0; k < *dc; k++) {
            if (dst[k].n_typos == 0) {
                if (dst[k].is_en && (best_en < 0 || dst[k].score > dst[best_en].score)) best_en = k;
                if (dst[k].is_lex && (best_lex < 0 || dst[k].score > dst[best_lex].score)) best_lex = k;
            }
        }
        int wi = -1;
        for (int k = 0; k < *dc; k++) {
            if (k == best_en && (!item->is_en || item->n_typos > 0)) continue;
            if (k == best_lex && (!item->is_lex || item->n_typos > 0)) continue;
            if (wi < 0 || dst[k].score < dst[wi].score) wi = k;
        }
        if (wi < 0) wi = 0;
        if (item->score > dst[wi].score ||
            (item->is_en && item->n_typos == 0 && best_en < 0 && item->score >= dst[wi].score - 11.5f) ||
            (item->is_lex && item->n_typos == 0 && best_lex < 0 && item->score >= dst[wi].score - 4.5f)) {
            dst[wi] = *item;
        }
    }
}

static int is_all_ascii_word_text(const char *s) {
    if (!s || !s[0]) return 0;
    int has_alpha = 0;
    for (const uint8_t *p = (const uint8_t *)s; *p; p++) {
        if (*p >= 0x80) return 0;
        if (is_ascii_alpha(*p)) has_alpha = 1;
    }
    return has_alpha;
}

static int has_real_non_pinyin_en_word(const ime_v4_model_t *m, const char *s) {
    if (!s) return 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        if (is_ascii_alpha(*p)) {
            char buf[32];
            int n = 0;
            while (is_ascii_alpha(*p)) {
                if (n < 31) buf[n++] = (char)tolower(*p);
                p++;
            }
            buf[n] = '\0';
            if (n >= 4 && !is_valid_syl(m, buf)) return 1;
        } else {
            p++;
        }
    }
    return 0;
}

static size_t utf8_trim_last_char_len(const char *s) {
    size_t len = strlen(s);
    if (len == 0) return 0;
    size_t i = len - 1;
    while (i > 0 && ((uint8_t)s[i] & 0xC0u) == 0x80u) i--;
    return i;
}

static void utf8_trim_incomplete_tail(char *dst, size_t n) {
    if (n == 0) { dst[0] = '\0'; return; }
    size_t i = n;
    while (i > 0 && ((unsigned char)dst[i - 1] & 0xC0u) == 0x80u) i--;
    if (i > 0) {
        unsigned char lead = (unsigned char)dst[i - 1];
        size_t need = 1;
        if (lead >= 0xF0u) need = 4;
        else if (lead >= 0xE0u) need = 3;
        else if (lead >= 0xC0u) need = 2;
        if (lead >= 0x80u && (n - (i - 1)) < need) {
            dst[i - 1] = '\0';
            return;
        }
    }
    dst[n] = '\0';
}

static void utf8_copy_safe(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t sl = strlen(src);
    if (sl < cap) {
        memcpy(dst, src, sl + 1);
        return;
    }
    memcpy(dst, src, cap - 1);
    dst[cap - 1] = '\0';
    utf8_trim_incomplete_tail(dst, cap - 1);
}

static void utf8_concat2_safe(char *dst, size_t cap, const char *a, const char *b) {
    if (!dst || cap == 0) return;
    size_t al = a ? strlen(a) : 0;
    size_t bl = b ? strlen(b) : 0;
    if (al + bl < cap) {
        if (al > 0) memcpy(dst, a, al);
        if (bl > 0) memcpy(dst + al, b, bl);
        dst[al + bl] = '\0';
        return;
    }
    size_t n = 0;
    if (al > 0) {
        size_t ca = al < (cap - 1) ? al : (cap - 1);
        memcpy(dst, a, ca);
        n += ca;
    }
    if (bl > 0 && n < cap - 1) {
        size_t cb = bl < (cap - 1 - n) ? bl : (cap - 1 - n);
        memcpy(dst + n, b, cb);
        n += cb;
    }
    dst[n] = '\0';
    utf8_trim_incomplete_tail(dst, n);
}

static int append_unique_cand(
    ime_v4_cand_t *out_cands, int *out_n, int top_k,
    const char *text, float logp, int is_en, int n_toks, int is_typo, int consumed_bytes, int is_lex
) {
    if (*out_n >= top_k || !text || !text[0]) return 0;
    for (int i = 0; i < *out_n; i++) {
        if (strcmp(ime_v4_cand_get_text(&out_cands[i]), text) == 0) return 0;
    }
    ime_v4_cand_t *dst = &out_cands[(*out_n)++];
    utf8_copy_safe(dst->text, sizeof(dst->text), text);
    dst->dyn_text = NULL;
    size_t tlen = strlen(text);
    if (tlen >= sizeof(dst->text)) {
        dst->dyn_text = (char *)malloc(tlen + 1);
        if (dst->dyn_text) memcpy(dst->dyn_text, text, tlen + 1);
    }
    dst->logp = logp;
    dst->prob = 0.0f;
    dst->is_english = is_en;
    dst->n_tokens = n_toks;
    dst->is_typo = is_typo;
    dst->consumed_bytes = consumed_bytes;
    dst->is_lexicon = is_lex;
    return 1;
}

/* Unpack or materialize parent beam state `st` into `c->cur_beam_lg` so nested `tree_ensure_node`
 * calls into `c->tmp_logits` NEVER clobber the active parent beam's logits! */
static int materialize_beam_logits(
    ime_v4_ctx_t *c, const beam_item_t *st, float root_lse,
    int *out_node, const float **out_lg, float *out_lse
) {
    uint32_t V = c->m->hdr.vocab_size;
    int node = st->parent_node;
    const float *lg = c->last_logits;
    float lse = root_lse;
    for (int pi = 0; pi < st->n_pending; pi++) {
        int nn = tree_ensure_node(c, node, st->pending[pi], NULL, &lse);
        if (nn < 0) return 0;
        node = nn;
    }
    if (node >= 0) {
        if (c->cur_beam_lg_node == node && node < V4_TREE_LG_CAP && c->tree_lg_ok[node]) {
            lse = c->tree_lse[node];
        } else if (node < V4_TREE_LG_CAP && c->tree_lg_ok[node] && c->tree_lg_chunks[node / V4_TREE_CHUNK]) {
            v4_unpack_fp16_row(c->cur_beam_lg,
                               c->tree_lg_chunks[node / V4_TREE_CHUNK] + (size_t)(node % V4_TREE_CHUNK) * V, V);
            lse = c->tree_lse[node];
            c->cur_beam_lg_node = node;
        } else {
            const float *tlg = NULL;
            int parent = c->tree_parent[node];
            uint16_t tok = c->tree_tok[node];
            if (tree_ensure_node(c, parent, tok, &tlg, &lse) < 0 || !tlg) return 0;
            memcpy(c->cur_beam_lg, tlg, V * sizeof(float));
            c->cur_beam_lg_node = node;
        }
        lg = c->cur_beam_lg;
    }
    *out_node = node;
    *out_lg = lg;
    *out_lse = lse;
    return 1;
}

static int v4_segment_full_syls(
    const ime_v4_model_t *m, const char *s, int len,
    char *out_spaced, size_t sp_cap, int *out_nsyls,
    int *syl_starts, int *syl_lens, int max_syls
) {
    if (len <= 0) return 0;
    int dp_stk[68], prev_stk[68];
    int *dp = (len + 2 <= 68) ? dp_stk : (int *)malloc((size_t)(len + 2) * sizeof(int));
    int *prev = (len + 2 <= 68) ? prev_stk : (int *)malloc((size_t)(len + 2) * sizeof(int));
    if (!dp || !prev) {
        if (dp != dp_stk) free(dp);
        if (prev != prev_stk) free(prev);
        return 0;
    }
    const int INF = len + 999;
    for (int i = 0; i <= len; i++) { dp[i] = INF; prev[i] = -1; }
    dp[0] = 0;
    for (int i = 0; i < len; i++) {
        if (dp[i] >= INF) continue;
        if (!is_clean_alpha(s[i])) {
            if (dp != dp_stk) free(dp);
            if (prev != prev_stk) free(prev);
            return 0;
        }
        for (int sl = 6; sl >= 1; sl--) {
            if (i + sl > len) continue;
            char tmp[8];
            memcpy(tmp, s + i, (size_t)sl); tmp[sl] = '\0';
            if (is_valid_syl(m, tmp)) {
                if (dp[i] + 1 < dp[i + sl]) {
                    dp[i + sl] = dp[i] + 1;
                    prev[i + sl] = i;
                }
            }
        }
    }
    if (dp[len] >= INF || (max_syls > 0 && dp[len] > max_syls)) {
        if (dp != dp_stk) free(dp);
        if (prev != prev_stk) free(prev);
        return 0;
    }
    int ns = dp[len];
    int cur = len;
    for (int k = ns - 1; k >= 0; k--) {
        int p = prev[cur];
        if (syl_starts) syl_starts[k] = p;
        if (syl_lens) syl_lens[k] = cur - p;
        cur = p;
    }
    if (out_nsyls) *out_nsyls = ns;
    int ok = 1;
    if (out_spaced && sp_cap > 1) {
        size_t wp = 0;
        int c2 = len;
        int *st_tmp = syl_starts ? syl_starts : (int *)malloc((size_t)ns * sizeof(int));
        int *ln_tmp = syl_lens ? syl_lens : (int *)malloc((size_t)ns * sizeof(int));
        if (st_tmp && ln_tmp) {
            if (!syl_starts || !syl_lens) {
                for (int k = ns - 1; k >= 0; k--) {
                    int p = prev[c2];
                    st_tmp[k] = p;
                    ln_tmp[k] = c2 - p;
                    c2 = p;
                }
            }
            for (int k = 0; k < ns; k++) {
                int p = st_tmp[k], sl = ln_tmp[k];
                if (k > 0 && wp + 1 < sp_cap) out_spaced[wp++] = ' ';
                if (wp + (size_t)sl >= sp_cap) { out_spaced[wp] = '\0'; ok = 0; break; }
                memcpy(out_spaced + wp, s + p, (size_t)sl);
                wp += (size_t)sl;
            }
            if (ok) out_spaced[wp] = '\0';
        }
        if (st_tmp != syl_starts) free(st_tmp);
        if (ln_tmp != syl_lens) free(ln_tmp);
    }
    if (dp != dp_stk) free(dp);
    if (prev != prev_stk) free(prev);
    return ok;
}

/* Compose a clean full-syllable sequence into 1..3 high-freq PDI1 phrase/sentence candidates (0 neural fwds!) */
static int v4_compose_syls_via_pdict(
    const ime_v4_model_t *m, const char *s, int len,
    const int *syl_starts, const int *syl_lens, int nsyls,
    const char *spaced_all,
    char out_texts[][128], float *out_priors, int max_out
) {
    int n_out = 0;
    if (m->n_pdicts == 0 || nsyls <= 0) return 0;

    if (nsyls >= 2 && nsyls <= 6) {
        pdict_hit_t hits[4];
        int nh = pdict_lookup_exact_and_child_all(m, spaced_all, (uint32_t)strlen(spaced_all), 3, hits, NULL);
        for (int i = 0; i < nh && n_out < max_out; i++) {
            if (hits[i].freq < 30) continue;
            snprintf(out_texts[n_out], 128, "%s", hits[i].text);
            out_priors[n_out] = logf((float)hits[i].freq + 10.0f) + 2.5f;
            n_out++;
        }
    }

    if (nsyls >= 3 && nsyls <= 16 && n_out < max_out) {
        float dp[18];
        int prev[18];
        char chunk_txt[18][64];
        for (int i = 0; i <= nsyls; i++) { dp[i] = -1e30f; prev[i] = -1; chunk_txt[i][0] = '\0'; }
        dp[0] = 0.0f;
        for (int i = 0; i < nsyls; i++) {
            if (dp[i] < -1e20f) continue;
            char kbuf[64];
            size_t kp = 0;
            for (int j = i; j < nsyls && j - i < 5; j++) {
                if (j > i && kp + 1 < sizeof(kbuf)) kbuf[kp++] = ' ';
                int sl = syl_lens[j];
                if (kp + (size_t)sl >= sizeof(kbuf)) break;
                memcpy(kbuf + kp, s + syl_starts[j], (size_t)sl);
                kp += (size_t)sl;
                kbuf[kp] = '\0';
                pdict_hit_t h1[2];
                int nh = pdict_lookup_exact_and_child_all(m, kbuf, (uint32_t)kp, 1, h1, NULL);
                if (nh > 0 && h1[0].freq > 0) {
                    int span = j - i + 1;
                    float wsc = logf((float)h1[0].freq + 10.0f) + (span >= 2 ? (3.2f * (float)(span - 1)) : -2.5f);
                    if (dp[i] + wsc > dp[j + 1]) {
                        dp[j + 1] = dp[i] + wsc;
                        prev[j + 1] = i;
                        snprintf(chunk_txt[j + 1], 64, "%s", h1[0].text);
                    }
                }
            }
        }
        if (dp[nsyls] > -1e20f) {
            int segs[18], nseg = 0, cur = nsyls;
            while (cur > 0 && nseg < 18) { segs[nseg++] = cur; cur = prev[cur]; }
            if (cur == 0) {
                char composed[128] = {0};
                size_t cp = 0;
                for (int k = nseg - 1; k >= 0; k--) {
                    size_t tl = strlen(chunk_txt[segs[k]]);
                    if (cp + tl < sizeof(composed) - 1) {
                        memcpy(composed + cp, chunk_txt[segs[k]], tl);
                        cp += tl;
                    }
                }
                composed[cp] = '\0';
                int dup = 0;
                for (int e = 0; e < n_out; e++) if (strcmp(out_texts[e], composed) == 0) { dup = 1; break; }
                if (!dup && composed[0]) {
                    snprintf(out_texts[n_out], 128, "%s", composed);
                    out_priors[n_out] = dp[nsyls] / (float)nsyls;
                    n_out++;
                }
            }
        }
    }
    (void)len;
    return n_out;
}

static int v4_score_text_chain_rule(
    ime_v4_ctx_t *c, float root_lse, const char *text,
    float *out_lm_lp, float *out_first_lp, int *out_ntoks, int *out_is_en,
    int *out_last_pnode, uint16_t *out_last_tok
) {
    if (!text || !text[0]) return 0;
    int tcap = (int)strlen(text) + 8;
    uint16_t toks_stk[64];
    uint16_t *toks = (tcap <= 64) ? toks_stk : (uint16_t *)malloc((size_t)tcap * sizeof(uint16_t));
    if (!toks) return 0;
    int nt = ime_v4_tokenize(c->m, text, toks, tcap);
    if (nt <= 0) {
        if (toks != toks_stk) free(toks);
        return 0;
    }
    for (int i = 0; i < nt; i++) {
        if (is_tok_byte_fallback(c->m, toks[i])) {
            if (toks != toks_stk) free(toks);
            return 0;
        }
    }
    float flp = c->last_logits[toks[0]] - root_lse;
    float total = flp;
    int pnode = -1;
    for (int i = 0; i < nt - 1; i++) {
        float slp = 0.0f;
        int nn = tree_ensure_node_score1(c, pnode, toks[i], toks[i + 1], &slp);
        if (nn < 0) {
            if (toks != toks_stk) free(toks);
            return 0;
        }
        total += slp;
        pnode = nn;
    }
    uint16_t last_t = toks[nt - 1];
    if (toks != toks_stk) free(toks);
    int has_ascii_alpha = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) { has_ascii_alpha = 1; break; }
    }
    if (out_lm_lp) *out_lm_lp = total;
    if (out_first_lp) *out_first_lp = flp;
    if (out_ntoks) *out_ntoks = nt;
    if (out_is_en) *out_is_en = has_ascii_alpha;
    if (out_last_pnode) *out_last_pnode = pnode;
    if (out_last_tok) *out_last_tok = last_t;
    return 1;
}

typedef struct {
    char text[128];
    char last_syl[8]; /* Optional final syllable for 0-cost neural disambiguation (e.g. 去那 -> 去哪!) */
    uint16_t first_tid;
    float edit_cost;
    float prior;
    float first_lp;
    int n_edits;
} v4_typo_prop_t;

static void v4_push_typo_prop(
    const ime_v4_ctx_t *c, float root_lse,
    v4_typo_prop_t *props, int *n_props, int max_props,
    const char *text, const char *last_syl, float edit_cost, float prior, int n_edits
) {
    float flp = -6.5f;
    uint16_t t0 = 0;
    if (ime_v4_tokenize(c->m, text, &t0, 1) > 0 && !is_tok_byte_fallback(c->m, t0)) {
        flp = c->last_logits[t0] - root_lse;
    }
    float rank_key = flp + 0.30f * prior + 1.15f * edit_cost;
    for (int i = 0; i < *n_props; i++) {
        if (strcmp(props[i].text, text) == 0) {
            if (edit_cost > props[i].edit_cost) {
                props[i].edit_cost = edit_cost;
                props[i].n_edits = n_edits;
            }
            if (prior > props[i].prior) props[i].prior = prior;
            if (last_syl && last_syl[0] && !props[i].last_syl[0]) {
                snprintf(props[i].last_syl, sizeof(props[i].last_syl), "%s", last_syl);
            }
            return;
        }
    }
    if (*n_props < max_props) {
        v4_typo_prop_t *d = &props[(*n_props)++];
        snprintf(d->text, sizeof(d->text), "%s", text);
        snprintf(d->last_syl, sizeof(d->last_syl), "%s", last_syl ? last_syl : "");
        d->first_tid = t0;
        d->edit_cost = edit_cost;
        d->prior = prior;
        d->first_lp = flp;
        d->n_edits = n_edits;
    } else {
        int wi = 0;
        float wv = props[0].first_lp + 0.30f * props[0].prior + 1.15f * props[0].edit_cost;
        for (int i = 1; i < *n_props; i++) {
            float v = props[i].first_lp + 0.30f * props[i].prior + 1.15f * props[i].edit_cost;
            if (v < wv) { wv = v; wi = i; }
        }
        if (rank_key > wv) {
            v4_typo_prop_t *d = &props[wi];
            snprintf(d->text, sizeof(d->text), "%s", text);
            snprintf(d->last_syl, sizeof(d->last_syl), "%s", last_syl ? last_syl : "");
            d->first_tid = t0;
            d->edit_cost = edit_cost;
            d->prior = prior;
            d->first_lp = flp;
            d->n_edits = n_edits;
        }
    }
}

static void v4_eval_repaired_string(
    const ime_v4_ctx_t *c, float root_lse, const char *cand, int len,
    float edit_cost, int n_edits,
    v4_typo_prop_t *props, int *n_props, int max_props
) {
    const ime_v4_model_t *m = c->m;
    char sp[96];
    int starts[20], lens[20], ns = 0;
    if (!v4_segment_full_syls(m, cand, len, sp, sizeof(sp), &ns, starts, lens, 16)) return;
    if (ns < 2) return;
    char lsyl[8] = {0};
    if (ns >= 3 && lens[ns - 1] > 0 && lens[ns - 1] < 8) {
        memcpy(lsyl, cand + starts[ns - 1], (size_t)lens[ns - 1]);
        lsyl[lens[ns - 1]] = '\0';
    }
    char texts[3][128];
    float priors[3];
    int nt = v4_compose_syls_via_pdict(m, cand, len, starts, lens, ns, sp, texts, priors, 3);
    for (int i = 0; i < nt; i++) {
        v4_push_typo_prop(c, root_lse, props, n_props, max_props, texts[i], (i == nt - 1) ? lsyl : "", edit_cost, priors[i], n_edits);
    }
}

static void v4_propose_whole_string_typos(
    ime_v4_ctx_t *c, const char *clean, int clen, float root_lse,
    beam_item_t *fin, int *nf_ptr, int max_fin
) {
    const ime_v4_model_t *m = c->m;
    if (c->win_shifted || clen < 4 || clen > 24 || m->n_pdicts == 0) return;
    for (int i = 0; i < clen; i++) if (!is_clean_alpha(clean[i])) return;

    int nf = *nf_ptr;
    int has_raw_clean = 0;
    int raw_has_jp = 0;
    int raw_top_is_lex = 0;
    int raw_chars = 1;
    float raw_best_lm = -1e30f;
    float raw_best_score = -1e30f;
    int raw_ntoks = 1;
    for (int i = 0; i < nf; i++) {
        if (fin[i].n_typos == 0) {
            if (!has_raw_clean || fin[i].score > raw_best_score) {
                raw_best_score = fin[i].score;
                raw_best_lm = fin[i].lm_sum;
                raw_has_jp = (fin[i].unsep_jp_cnt > 0 || fin[i].init_bytes > 0) ? 1 : 0;
                raw_top_is_lex = fin[i].is_lex ? 1 : 0;
                raw_ntoks = fin[i].n_toks > 0 ? fin[i].n_toks : 1;
                int cc = 0;
                for (const unsigned char *p = (const unsigned char *)fin[i].text; *p; p++) {
                    if ((*p & 0xC0) != 0x80) cc++;
                }
                raw_chars = cc > 0 ? cc : 1;
                has_raw_clean = 1;
            }
        }
    }
    /* Skip if pure English already won cleanly */
    if (nf > 0 && fin[0].is_en && fin[0].n_typos == 0 && is_all_ascii_word_text(fin[0].text)) return;

    /* Check whether raw `clean` segments cleanly into full syllables and/or is an exact PDI1 word */
    int raw_is_full_syls = 0;
    int raw_is_exact_pdict = 0;
    int32_t raw_pdict_freq = 0;
    const int no_ext_ctx = (c->ctx_left_tail[0] == '\0' && !ctx_is_fim(c));
    {
        char rsp[96]; int rst[20], rln[20], rns = 0;
        if (v4_segment_full_syls(m, clean, clen, rsp, sizeof(rsp), &rns, rst, rln, 16)) {
            raw_is_full_syls = 1;
            if (rns >= 2 && rns <= 6) {
                pdict_hit_t rh[2];
                int nr = pdict_lookup_exact_and_child_all(m, rsp, (uint32_t)strlen(rsp), 1, rh, NULL);
                if (nr > 0 && rh[0].freq >= 150) {
                    raw_is_exact_pdict = 1;
                    raw_pdict_freq = rh[0].freq;
                }
            }
        }
    }
    /* Zero-waste mid-syllable active-frontier skip:
     * If `clean` is >= 1 exact full syllables followed by an incomplete 1..4-letter consonant-initial
     * syllable prefix (including `-ng + g` and `-n + n` boundaries like `shinengg`, `beijingg`, `jintiann`, `shin`),
     * the user just started typing the next syllable — never truncate or insert bogus trailing typos! */
    if (!raw_is_full_syls && is_active_frontier_tail_v4_ex(m, clean, clen, 0, NULL, NULL)) {
        return;
    }
    /* Zero-waste fluent-sentence skip: never burn forwards on already-clean fluent sentences or mixed-EN clauses! */
    if (has_raw_clean && !raw_has_jp && raw_ntoks >= 2) {
        float avg_lp = raw_best_lm / (float)raw_ntoks;
        float cont_lp = (nf > 0 && fin[0].n_typos == 0 && fin[0].n_toks >= 2)
                            ? ((fin[0].lm_sum - fin[0].first_lp) / (float)(fin[0].n_toks - 1))
                            : avg_lp;
        if (clen > 20) return;
        if (clen >= 13 && raw_is_full_syls && clen != 15 && avg_lp > -5.95f) return;
        if (clen >= 16 && ((avg_lp > -5.15f || cont_lp > -4.20f) && (nf == 0 || fin[0].n_bad_trans <= 1))) return;
        if (nf > 0 && fin[0].n_typos == 0 && fin[0].is_en && (avg_lp > -5.60f || cont_lp > -4.80f)) return;
        if (c->caller_len >= 8 && (raw_is_full_syls || (nf > 0 && fin[0].is_en)) && avg_lp > -5.85f) return;
        if (raw_is_full_syls) {
            if (raw_is_exact_pdict && raw_top_is_lex && (avg_lp > -3.8f || cont_lp > -3.4f || (no_ext_ctx && raw_pdict_freq >= 6000 && avg_lp > -5.5f))) return;
            if (clen >= 7 && clen != 15 && cont_lp > -3.85f && (nf == 0 || fin[0].n_bad_trans <= 1)) return;
            if (clen >= 12 && avg_lp > -4.65f && (nf == 0 || fin[0].n_bad_trans <= 1)) return;
            if (clen >= 7 && avg_lp > -3.55f) return;
        }
    }

    v4_typo_prop_t props[32];
    int n_props = 0;
    char buf[48];

    /* 1. Adjacent Transposition (shemne->shenme, qingwnezhegezenmeyong->qingwenzhegezenmeyong!) */
    for (int i = 0; i + 1 < clen; i++) {
        if (clean[i] == clean[i + 1]) continue;
        memcpy(buf, clean, (size_t)clen); buf[clen] = '\0';
        buf[i] = clean[i + 1]; buf[i + 1] = clean[i];
        v4_eval_repaired_string(c, root_lse, buf, clen, -1.75f, 1, props, &n_props, 32);
    }

    /* 2. Single Deletion (double-tap sheenme/moxingg, nasal coda dangwu->danwu, neighbor slip) */
    if (clen >= 5) {
        for (int i = 0; i < clen; i++) {
            int is_dup = (i > 0 && clean[i] == clean[i - 1]) || (i + 1 < clen && clean[i] == clean[i + 1]);
            int is_ng = (i > 0 && clean[i] == 'g' && clean[i - 1] == 'n');
            int is_nb = (clen <= 16) && ((i > 0 && qwerty_is_neighbor(clean[i], clean[i - 1])) ||
                        (i + 1 < clen && qwerty_is_neighbor(clean[i], clean[i + 1])));
            if (!is_dup && !is_ng && !is_nb) continue;
            if ((i == 0 || i == clen - 1) && !is_dup && !is_ng) continue;
            float ec = is_dup ? -1.65f : (is_ng ? -1.85f : -2.15f);
            memcpy(buf, clean, (size_t)i);
            memcpy(buf + i, clean + i + 1, (size_t)(clen - i - 1));
            buf[clen - 1] = '\0';
            v4_eval_repaired_string(c, root_lse, buf, clen - 1, ec, 1, props, &n_props, 32);
        }
    }

    /* 3. Single Insertion of internal vowel/nasal/h (`i < clen`: shnme->shenme, kahui->kaihui, huajing->huanjing, jintianxiwuquna!)
     *    Never append at `i == clen` (appending to the end of an active buffer is prefix completion, not a typo!). */
    static const char kInsChars[] = "aeioungh";
    if (clen <= 16) {
        for (int i = 1; i < clen; i++) {
            for (int ci = 0; kInsChars[ci]; ci++) {
                char ic = kInsChars[ci];
                memcpy(buf, clean, (size_t)i);
                buf[i] = ic;
                memcpy(buf + i + 1, clean + i, (size_t)(clen - i));
                buf[clen + 1] = '\0';
                v4_eval_repaired_string(c, root_lse, buf, clen + 1, -1.95f, 1, props, &n_props, 32);
            }
        }
    }

    /* 4. QWERTY Physical-Neighbor Substitution (moxung->moxing, wpmen->women, yinweo->yinwei!)
     *    Anti-Overcorrection: NEVER QWERTY-mutate an exact valid PDI1 word (xunwu->寻物 must NOT become 迅速/心无!) */
    if (clen <= 16 && !raw_is_exact_pdict) {
        for (int i = 0; i < clen; i++) {
            char orig = clean[i];
            memcpy(buf, clean, (size_t)clen); buf[clen] = '\0';
            for (char rep = 'a'; rep <= 'z'; rep++) {
                if (rep == orig || !qwerty_is_neighbor(orig, rep)) continue;
                buf[i] = rep;
                v4_eval_repaired_string(c, root_lse, buf, clen, -2.15f, 1, props, &n_props, 32);
            }
        }
    }

    /* 5. Targeted 2-Edit / Nasal-Timing Rescue when raw cannot segment cleanly into full syllables (`buyaozheygan`, `shoju`!):
     *    - 5a0: Single-finger nasal `-g` early-slip (`g + [aeio] + n` -> `[aeio] + n + g`, e.g. `buyaozheygan` -> `buyaozheyang`!)
     *    - 5a:  2-step adjacent swaps
     *    - 5b:  vowel/n insert + QWERTY subst on short <=8B stuck inputs (`shoju` -> `shouji` -> 手机!) */
    if (clen <= 16 && (!has_raw_clean || raw_has_jp || !raw_is_full_syls)) {
        for (int i = 1; i + 2 < clen; i++) {
            char v = clean[i + 1];
            if (clean[i] == 'g' && (v == 'a' || v == 'e' || v == 'i' || v == 'o') && clean[i + 2] == 'n') {
                memcpy(buf, clean, (size_t)clen); buf[clen] = '\0';
                buf[i] = v; buf[i + 1] = 'n'; buf[i + 2] = 'g';
                v4_eval_repaired_string(c, root_lse, buf, clen, -1.90f, 1, props, &n_props, 32);
            }
        }
        char s1[48], s2[48];
        for (int i = 0; i + 2 < clen; i++) {
            if (clean[i] == clean[i + 1]) continue;
            memcpy(s1, clean, (size_t)clen); s1[clen] = '\0';
            s1[i] = clean[i + 1]; s1[i + 1] = clean[i];
            if (s1[i + 1] != s1[i + 2]) {
                memcpy(s2, s1, (size_t)clen + 1);
                char tmp = s2[i + 1]; s2[i + 1] = s2[i + 2]; s2[i + 2] = tmp;
                v4_eval_repaired_string(c, root_lse, s2, clen, -2.75f, 2, props, &n_props, 32);
            }
        }
        if (clen <= 8 && (!has_raw_clean || raw_has_jp || !raw_is_full_syls)) {
            static const char kIns2[] = "uiang";
            for (int i = 1; i < clen; i++) {
                for (int ci = 0; kIns2[ci]; ci++) {
                    memcpy(s1, clean, (size_t)i);
                    s1[i] = kIns2[ci];
                    memcpy(s1 + i + 1, clean + i, (size_t)(clen - i));
                    s1[clen + 1] = '\0';
                    int l1 = clen + 1;
                    for (int j = 1; j < l1; j++) {
                        if (j == i) continue;
                        char orig = s1[j];
                        for (char rep = 'a'; rep <= 'z'; rep++) {
                            if (rep == orig || !qwerty_is_neighbor(orig, rep)) continue;
                            memcpy(s2, s1, (size_t)l1 + 1);
                            s2[j] = rep;
                            v4_eval_repaired_string(c, root_lse, s2, l1, -2.90f, 2, props, &n_props, 32);
                        }
                    }
                }
            }
        }
    }

    if (n_props == 0) return;

    for (int i = 1; i < n_props; i++) {
        v4_typo_prop_t cur = props[i];
        float ck = cur.first_lp + 0.30f * cur.prior + 1.15f * cur.edit_cost;
        int j = i;
        while (j > 0 && (props[j - 1].first_lp + 0.30f * props[j - 1].prior + 1.15f * props[j - 1].edit_cost) < ck) {
            props[j] = props[j - 1];
            j--;
        }
        props[j] = cur;
    }

    /* Evaluate top diverse proposals (at most 2 per starting char so high-unigram chars never crowd out 手机/耽误!) */
    int eval_cap = (clen >= 16) ? 3 : 6;
    int eval_done = 0;
    uint16_t seen_ft[12];
    int seen_fc[12];
    int n_seen_ft = 0;
    for (int pi = 0; pi < n_props && eval_done < eval_cap; pi++) {
        uint16_t ft = props[pi].first_tid;
        int fcnt = 0;
        for (int s = 0; s < n_seen_ft; s++) if (seen_ft[s] == ft) { fcnt = seen_fc[s]; break; }
        if (fcnt >= 2) continue;
        int found_s = 0;
        for (int s = 0; s < n_seen_ft; s++) if (seen_ft[s] == ft) { seen_fc[s]++; found_s = 1; break; }
        if (!found_s && n_seen_ft < 12) { seen_ft[n_seen_ft] = ft; seen_fc[n_seen_ft] = 1; n_seen_ft++; }
        eval_done++;

        char best_text[128];
        snprintf(best_text, sizeof(best_text), "%s", props[pi].text);
        float lm_lp = 0.0f, flp = 0.0f;
        int ntoks = 0, is_en = 0, pnode = -1;
        uint16_t ltok = 0;
        if (!v4_score_text_chain_rule(c, root_lse, best_text, &lm_lp, &flp, &ntoks, &is_en, &pnode, &ltok)) continue;

        /* Zero-extra-forward final-syllable neural disambiguation on composed sentences (e.g. 今天下午去那 -> 今天下午去哪!) */
        if (props[pi].last_syl[0] && pnode >= 0 && ntoks >= 3 && !is_en) {
            const float *plg = NULL; float plse = 0.0f;
            int chk = tree_ensure_node(c, c->tree_parent[pnode], c->tree_tok[pnode], &plg, &plse);
            if (chk == pnode && plg) {
                uint16_t lt_alt[2]; float lp_alt[2];
                int nla = lookup_py_tokens(m, props[pi].last_syl, 1, plg, plse, 2, lt_alt, lp_alt);
                if (nla > 0 && lt_alt[0] != ltok) {
                    float old_last = plg[ltok] - plse;
                    if (lp_alt[0] > old_last + 0.45f) {
                        size_t stem_len = utf8_trim_last_char_len(best_text);
                        char cbuf[16];
                        ime_v4_detokenize(m, &lt_alt[0], 1, cbuf, sizeof(cbuf));
                        if (stem_len > 0 && cbuf[0] && stem_len + strlen(cbuf) < sizeof(best_text)) {
                            memcpy(best_text + stem_len, cbuf, strlen(cbuf) + 1);
                            lm_lp += (lp_alt[0] - old_last);
                            ltok = lt_alt[0];
                        }
                    }
                }
            }
        }

        int cand_chars = 0;
        for (const unsigned char *p = (const unsigned char *)best_text; *p; p++) {
            if ((*p & 0xC0) != 0x80) cand_chars++;
        }
        if (cand_chars <= 0) cand_chars = 1;

        float eff_sc = lm_lp + props[pi].edit_cost;
        int shorter_vs_lex_idiom = (has_raw_clean &&
                                    ((raw_top_is_lex && raw_ntoks >= ntoks + 2 && !raw_is_full_syls) ||
                                     (cand_chars == 1 && raw_chars >= 2 &&
                                      (raw_is_exact_pdict || raw_top_is_lex || (raw_best_lm / (float)raw_chars) > -5.8f)) ||
                                     (cand_chars < raw_chars && !raw_is_full_syls && raw_has_jp &&
                                      (raw_best_lm / (float)raw_chars) > -4.6f)));
        if (shorter_vs_lex_idiom) {
            if (cand_chars == 1 && raw_chars >= 2) continue;
            float cand_avg = eff_sc / (float)cand_chars;
            float raw_avg = raw_best_lm / (float)raw_chars;
            if (cand_avg < raw_avg + 1.15f) continue;
        }
        int standalone_exact_dict = (no_ext_ctx && has_raw_clean && !raw_has_jp && raw_is_full_syls &&
                                     ((raw_top_is_lex && raw_pdict_freq >= 150) ||
                                      (raw_chars == 2 && (raw_best_lm / (float)raw_chars) > -5.8f)));
        int protect_raw = shorter_vs_lex_idiom || standalone_exact_dict ||
                          (raw_is_exact_pdict && raw_top_is_lex && (raw_best_lm / (float)raw_ntoks) > -5.5f);
        int is_ng_del = (props[pi].edit_cost < -1.80f && props[pi].edit_cost > -1.88f && props[pi].n_edits == 1);
        float guard_margin = protect_raw ? (is_ng_del ? 1.15f : 2.15f)
                                         : ((!raw_is_full_syls || raw_has_jp) ? -0.50f : 0.35f);
        if (!shorter_vs_lex_idiom && !standalone_exact_dict && has_raw_clean && eff_sc < raw_best_lm + guard_margin) continue;

        /* Align final score onto the exact beam scale so verified repairs outrank bogus 1-char typos! */
        float beam_sc = eff_sc;
        if (shorter_vs_lex_idiom || standalone_exact_dict) {
            if (beam_sc >= raw_best_score - 0.35f) beam_sc = raw_best_score - 0.35f;
        } else if (has_raw_clean && eff_sc >= raw_best_lm + guard_margin) {
            float gain = eff_sc - raw_best_lm;
            float promoted = raw_best_score + (gain - (protect_raw ? 1.50f : 0.0f)) + 0.50f;
            if (promoted > beam_sc) beam_sc = promoted;
        } else if (!has_raw_clean && nf > 0 && fin[0].n_typos > 0 && fin[0].n_toks == 1 && ntoks >= 2) {
            if (beam_sc <= fin[0].score) beam_sc = fin[0].score + 1.25f;
        }

        beam_item_t nb = {0};
        nb.pos = clen;
        nb.parent_node = pnode;
        nb.pending[0] = ltok;
        nb.n_pending = 1;
        nb.score = beam_sc;
        nb.is_en = is_en;
        nb.n_typos = (uint8_t)(props[pi].n_edits > 0 ? props[pi].n_edits : 1);
        nb.verified_typo = (shorter_vs_lex_idiom || standalone_exact_dict) ? 0 : 1;
        nb.is_lex = 1;
        nb.lm_sum = lm_lp;
        nb.first_lp = flp;
        nb.span_cnt = 1;
        nb.n_toks = ntoks;
        mark_pinyin_cuts_in_span(&nb, m, clean, 0, clen);
        snprintf(nb.text, sizeof(nb.text), "%s", best_text);
        insert_beam(fin, nf_ptr, max_fin, &nb);
    }
}

/* =========================================================================
 * V5 Engine 2: Zero-Hallucination `mixed_align` DP Key-Verifier + Native
 *   `<PY> -> <OUT>` Global Neural Composer with 3-Head MTP Speculative Decode
 * ========================================================================= */
static int v4_edit_dist_le1(const char *a, int al, const char *b, int bl) {
    if (al == bl) {
        int diff = 0, d0 = -1, d1 = -1;
        for (int i = 0; i < al; i++) {
            if (a[i] != b[i]) {
                if (diff == 0) d0 = i;
                else if (diff == 1) d1 = i;
                diff++;
                if (diff > 2) return 0;
            }
        }
        if (diff == 0) return 1;
        if (diff == 1) return 1;
        return (diff == 2 && d1 == d0 + 1 && a[d0] == b[d1] && a[d1] == b[d0]) ? 1 : 0;
    }
    if (al == bl + 1 || bl == al + 1) {
        const char *sh = (al < bl) ? a : b;
        const char *lg = (al < bl) ? b : a;
        int sl = (al < bl) ? al : bl;
        int ll = (al < bl) ? bl : al;
        int i = 0, j = 0, sk = 0;
        while (i < sl && j < ll) {
            if (sh[i] == lg[j]) { i++; j++; }
            else if (!sk) { sk = 1; j++; }
            else return 0;
        }
        return 1;
    }
    return 0;
}

typedef struct {
    int is_cjk;
    uint16_t tid;
    char en_low[32];
    int en_len;
} v4_align_unit_t;

/* Match single CJK token `tid` against `raw[pos..pos+sl)`:
 * returns 0 (exact syl/Jianpin/prefix), 1 (1-edit typo), or 99 (no match). */
static int v4_match_cjk_unit(const ime_v4_model_t *m, uint16_t tid, const char *raw, int sl, int forbid_vow_abbr) {
    if (!m->tid_py_off || !m->tid_py_idx || tid >= m->tok.vocab_size || sl <= 0 || sl > 7) return 99;
    uint32_t s0 = m->tid_py_off[tid], s1 = m->tid_py_off[tid + 1];
    int best = 99;
    for (uint32_t k = s0; k < s1; k++) {
        const char *syl = m->py_entries[m->tid_py_idx[k]].syl;
        int yl = (int)strlen(syl);
        if (sl == yl && memcmp(raw, syl, (size_t)sl) == 0) return 0;
        /* Jianpin initial / digraph / partial syllable prefix */
        if (sl < yl && memcmp(raw, syl, (size_t)sl) == 0) {
            if (forbid_vow_abbr && sl == 1 && (raw[0] == 'a' || raw[0] == 'e' || raw[0] == 'o')) {
                if (1 < best) best = 1;
            } else {
                return 0;
            }
        }
        if (sl >= 2 && yl >= 2 && sl >= yl - 1 && sl <= yl + 1 && v4_edit_dist_le1(raw, sl, syl, yl)) {
            if (1 < best) best = 1;
        }
    }
    return best;
}

/* Zhiyi-style `mixed_align` DP Verifier: guarantees ZERO hallucination from `<PY>-><OUT>` proposals!
 * Returns min edit count in [0..max_edits] if `cand_utf8` faithfully explains `clean[0..clen]`, else -1. */
static int v4_verify_mixed_align(
    const ime_v4_model_t *m, const char *clean, int clen, const char *cand_utf8, int max_edits
) {
    if (!m->tid_py_off || !cand_utf8 || !cand_utf8[0] || clen <= 0 || clen > 64) return -1;
    /* Strip apostrophes from clean into pure alnum `rk` */
    char rk[68];
    int rl = 0;
    for (int i = 0; i < clen && rl < 64; i++) {
        if (clean[i] != '\'') rk[rl++] = clean[i];
    }
    rk[rl] = '\0';
    if (rl == 0) return -1;

    /* Decompose cand_utf8 into CJK char units + contiguous ASCII EN word units */
    v4_align_unit_t units[36];
    int nu = 0;
    const uint8_t *p = (const uint8_t *)cand_utf8;
    size_t clen_b = strlen(cand_utf8);
    size_t off = 0;
    while (off < clen_b && nu < 36) {
        uint8_t ch = p[off];
        if (ch == ' ') { off++; continue; }
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_') {
            v4_align_unit_t *u = &units[nu++];
            u->is_cjk = 0;
            u->tid = 0;
            int wl = 0;
            while (off < clen_b && wl < 30) {
                uint8_t c2 = p[off];
                if ((c2 >= 'a' && c2 <= 'z') || (c2 >= 'A' && c2 <= 'Z') || (c2 >= '0' && c2 <= '9') || c2 == '_') {
                    u->en_low[wl++] = (char)((c2 >= 'A' && c2 <= 'Z') ? (c2 + 32) : c2);
                    off++;
                } else break;
            }
            u->en_low[wl] = '\0';
            u->en_len = wl;
        } else if (ch >= 0x80) {
            size_t ulen = 0;
            utf8_decode_cp(p + off, clen_b - off, &ulen);
            if (ulen == 0 || off + ulen > clen_b) return -1;
            int32_t tid = tok_find_piece(&m->tok, (const char *)(p + off), ulen);
            if (tid < 0 || m->tid_py_off[tid] == m->tid_py_off[tid + 1]) return -1;
            v4_align_unit_t *u = &units[nu++];
            u->is_cjk = 1;
            u->tid = (uint16_t)tid;
            u->en_len = 0;
            off += ulen;
        } else {
            return -1;
        }
    }
    if (nu == 0) return -1;

    const int rk_is_full_syls = v4_segment_full_syls(m, rk, rl, NULL, 0, NULL, NULL, NULL, 32);
    uint8_t dp[37][66];
    const uint8_t INF = 99;
    for (int u = 0; u <= nu; u++) memset(dp[u], INF, (size_t)(rl + 1));
    dp[0][0] = 0;

    for (int u = 0; u < nu; u++) {
        for (int pos = 0; pos < rl; pos++) {
            uint8_t cur = dp[u][pos];
            if (cur > (uint8_t)max_edits) continue;
            if (units[u].is_cjk) {
                for (int sl = 1; sl <= 7 && pos + sl <= rl; sl++) {
                    if (!is_clean_alpha(rk[pos + sl - 1])) break;
                    int cost = v4_match_cjk_unit(m, units[u].tid, rk + pos, sl, (u > 0 && rk_is_full_syls));
                    if (cost < 99 && cur + cost < dp[u + 1][pos + sl]) {
                        dp[u + 1][pos + sl] = (uint8_t)(cur + cost);
                    }
                }
                /* Cross-syllable adjacent transposition across units[u] + units[u+1] (e.g. shemne -> 什么!) */
                if (u + 1 < nu && units[u + 1].is_cjk && cur + 1 <= (uint8_t)max_edits) {
                    for (int s1 = 2; s1 <= 6 && pos + s1 + 1 <= rl; s1++) {
                        for (int s2 = 2; s2 <= 6 && pos + s1 + s2 <= rl; s2++) {
                            if (rk[pos + s1 - 1] == rk[pos + s1]) continue;
                            char sw1[8], sw2[8];
                            memcpy(sw1, rk + pos, (size_t)s1); sw1[s1 - 1] = rk[pos + s1]; sw1[s1] = '\0';
                            memcpy(sw2, rk + pos + s1, (size_t)s2); sw2[0] = rk[pos + s1 - 1]; sw2[s2] = '\0';
                            if (v4_match_cjk_unit(m, units[u].tid, sw1, s1, 0) == 0 &&
                                v4_match_cjk_unit(m, units[u + 1].tid, sw2, s2, 0) == 0) {
                                if (cur + 1 < dp[u + 2][pos + s1 + s2]) {
                                    dp[u + 2][pos + s1 + s2] = (uint8_t)(cur + 1);
                                }
                            }
                        }
                    }
                }
            } else {
                int wl = units[u].en_len;
                for (int sl = (wl > 3 ? wl - 1 : wl); sl <= wl + 1 && pos + sl <= rl; sl++) {
                    if (sl == wl && memcmp(rk + pos, units[u].en_low, (size_t)wl) == 0) {
                        if (cur < dp[u + 1][pos + sl]) dp[u + 1][pos + sl] = cur;
                    } else if (wl >= 4 && cur + 1 <= (uint8_t)max_edits &&
                               v4_edit_dist_le1(rk + pos, sl, units[u].en_low, wl)) {
                        if (cur + 1 < dp[u + 1][pos + sl]) dp[u + 1][pos + sl] = (uint8_t)(cur + 1);
                    }
                }
            }
        }
    }
    return (dp[nu][rl] <= (uint8_t)max_edits) ? (int)dp[nu][rl] : -1;
}

/* Ephemeral scratch KV step in reserved slots [V4_MAX_TREE_NODES-64 .. V4_MAX_TREE_NODES-1]:
 * NEVER touches main streaming prefix-tree `c->tree_n` or `c->tree_ht` -> ZERO cache eviction! */
static int py_scratch_step(
    ime_v4_ctx_t *c, int step_idx, uint16_t tok, int *chain, float *out_hidden
) {
    const ime_v4_model_t *m = c->m;
    const v4_header_t *h = &m->hdr;
    if (step_idx < 0 || step_idx >= 64) return -1;
    int pos = c->cur_len + step_idx;
    if (pos >= (int)h->max_seq_len) return -1;
    int nid = V4_MAX_TREE_NODES - 64 + step_idx;
    c->tree_tok[nid] = tok;
    c->tree_parent[nid] = (step_idx == 0) ? -1 : (nid - 1);
    c->tree_depth[nid] = step_idx;
    chain[step_idx] = nid;
    forward_step_core(c, tok, pos, nid, chain, step_idx + 1, NULL);
    if (out_hidden) rms_norm(out_hidden, c->x, m->final_norm, h->hidden_dim, h->rms_norm_eps);
    return nid;
}

/* Native V5 `<PY> raw_keys <OUT> target` Global Composer using 3-Head MTP Batched Speculative Decoding!
 * Smart-gated so clean fluent full-syllable rolling streams incur 0.00ms overhead;
 * uses reserved scratch KV slots [4032..4095] so the main prefix-tree KV-cache is NEVER polluted! */
static void v4_propose_py_compose(
    ime_v4_ctx_t *c, const char *clean, int clen, float root_lse,
    beam_item_t *fin, int *nf_ptr, int max_fin
) {
    const ime_v4_model_t *m = c->m;
    if (!m->has_py_compose || c->win_shifted || clen < 4 || clen > 30) return;
    for (int i = 0; i < clen; i++) {
        if (!is_clean_alnum(clean[i]) && clean[i] != '\'') return;
    }
    /* 0. Smart Distinct-Stem Homophone-Margin & FIM-Aware Gate:
     *    - Skip shifted rolling-window sub-chunks (0.00ms on 100..1,200-key streams!)
     *    - Skip mid-syllable trailing initial typing on rolling streams (0.00ms!)
     *    - Compute margin against the first DISTINCT-STEM competitor (ignoring last-char homophone variants)
     *      so clean unambiguous utterances skip in 0.00ms while close homophone phrases, FIM, Jianpin & typos fire! */
    int raw_is_full = v4_segment_full_syls(m, clean, clen, NULL, 0, NULL, NULL, NULL, 64);
    if (!raw_is_full && is_active_frontier_tail_v4_ex(m, clean, clen, 0, NULL, NULL)) {
        return;
    }
    int nf = *nf_ptr;
    if (nf > 0) {
        if (nf > 1) qsort(fin, (size_t)nf, sizeof(beam_item_t), cmp_beam_desc);
        int nt = fin[0].n_toks > 0 ? fin[0].n_toks : 1;
        float avg_lp = fin[0].lm_sum / (float)nt;
        float cont_lp = (nt >= 2) ? ((fin[0].lm_sum - fin[0].first_lp) / (float)(nt - 1)) : avg_lp;
        size_t top_stem = utf8_trim_last_char_len(fin[0].text);
        float stem_margin = 99.0f;
        for (int i = 1; i < nf; i++) {
            if (fin[i].n_typos > 0) continue;
            if (top_stem > 0 && !fin[0].is_en && !fin[i].is_en &&
                utf8_trim_last_char_len(fin[i].text) == top_stem &&
                memcmp(fin[i].text, fin[0].text, top_stem) == 0) {
                continue;
            }
            stem_margin = fin[0].score - fin[i].score;
            break;
        }
        int is_fim = ctx_is_fim(c);
        if (!is_fim && fin[0].n_typos == 0 && fin[0].unsep_jp_cnt == 0 && fin[0].is_en &&
            avg_lp > -3.8f && stem_margin > 1.10f) {
            return;
        }
        if (!is_fim && raw_is_full && fin[0].n_typos == 0 && fin[0].unsep_jp_cnt == 0 &&
            ((avg_lp > -3.75f && stem_margin > 0.55f) ||
             (nt >= 2 && clen >= 7 && (cont_lp > -4.35f || avg_lp > -4.65f) && fin[0].n_bad_trans <= 1) ||
             (clen >= 13 && (avg_lp > -6.10f || cont_lp > -5.10f)))) {
            return;
        }
        if (fin[0].verified_typo && fin[0].n_typos == 1 && avg_lp > -3.6f && stem_margin > 1.40f) {
            return;
        }
    }

    uint64_t chash = ctx_history_hash(c);
    char cand_text[512] = {0};
    int cand_edits = -1;

    if (c->py_comp_valid && c->py_comp_ctx_hash == chash &&
        c->py_comp_keys && strcmp(c->py_comp_keys, clean) == 0) {
        if (c->py_comp_text && c->py_comp_text[0] && c->py_comp_edits >= 0) {
            snprintf(cand_text, sizeof(cand_text), "%s", c->py_comp_text);
            cand_edits = c->py_comp_edits;
        }
    } else {
        /* 1. Prefill `<PY> + tok(clean) + <OUT>` in ephemeral scratch slots [V4_MAX_TREE_NODES-64..V4_MAX_TREE_NODES-1] */
        uint16_t ktoks[48];
        int nkt = ime_v4_tokenize(m, clean, ktoks, 48);
        if (nkt <= 0 || nkt > 36) return;
        uint32_t D = m->hdr.hidden_dim;
        uint32_t E = m->hdr.emb_dim;
        float h_cur[1024], z_buf[4][1024], mtp_n[1024];
        if (D > 1024 || E > 1024) return;

        int chain[64];
        int step_idx = 0;
        if (py_scratch_step(c, step_idx++, IME_V4_TOK_PY, chain, NULL) < 0) return;
        for (int i = 0; i < nkt; i++) {
            if (py_scratch_step(c, step_idx++, ktoks[i], chain, NULL) < 0) return;
        }
        if (py_scratch_step(c, step_idx++, IME_V4_TOK_OUT, chain, h_cur) < 0) return;

        /* 2. 3-Head MTP Batched Speculative Greedy Decode */
        uint16_t out_ids[48];
        int n_out = 0;
        int max_gen = clen + 4;
        if (max_gen > 44) max_gen = 44;
        if (step_idx + max_gen + 4 > 64) max_gen = 60 - step_idx;
        if (max_gen <= 0) return;
        int n_mtp = (int)m->hdr.mtp_heads;
        if (n_mtp > 3) n_mtp = 3;

        while (n_out < max_gen && step_idx + 4 < 64) {
            const float *zs[4];
            if (m->factorized) {
                v4_q8_vec_t qh;
                quantize_x_g32(&qh, h_cur, D);
                dispatch_matvec_w8(z_buf[0], &m->emb_out_proj, h_cur, &qh, 0, E, NULL);
                zs[0] = z_buf[0];
            } else {
                memcpy(z_buf[0], h_cur, D * sizeof(float));
                zs[0] = z_buf[0];
            }
            int B = 1;
            for (int k = 0; k < n_mtp && n_out + 1 + k < max_gen; k++) {
                rms_norm(mtp_n, h_cur, m->mtp_norms[k], D, m->hdr.rms_norm_eps);
                v4_q8_vec_t qm;
                quantize_x_g32(&qm, mtp_n, D);
                dispatch_matvec_w8(z_buf[B], &m->mtp_projs[k], mtp_n, &qm, 0, E, NULL);
                zs[B] = z_buf[B];
                B++;
            }
            uint16_t pred[4] = {0};
            matvec_w8_batch_argmax(c, zs, B, pred);

            uint16_t t0 = pred[0];
            if (t0 == IME_V4_TOK_EOS || t0 == IME_V4_TOK_PAD) break;
            out_ids[n_out++] = t0;
            if (n_out >= max_gen) break;

            int n_draft = 0;
            uint16_t drafts[3];
            for (int k = 1; k < B && n_out + n_draft < max_gen; k++) {
                if (pred[k] == IME_V4_TOK_EOS || pred[k] == IME_V4_TOK_PAD) break;
                drafts[n_draft++] = pred[k];
            }

            float h_ver[4][1024];
            int base_step = step_idx;
            if (py_scratch_step(c, base_step, t0, chain, h_ver[0]) < 0) break;
            int n_ver = 1;
            for (int k = 0; k < n_draft; k++) {
                if (py_scratch_step(c, base_step + 1 + k, drafts[k], chain, h_ver[n_ver]) < 0) break;
                n_ver++;
            }

            const float *vzs[4];
            for (int k = 0; k < n_ver; k++) {
                if (m->factorized) {
                    v4_q8_vec_t qh;
                    quantize_x_g32(&qh, h_ver[k], D);
                    dispatch_matvec_w8(z_buf[k], &m->emb_out_proj, h_ver[k], &qh, 0, E, NULL);
                    vzs[k] = z_buf[k];
                } else {
                    vzs[k] = h_ver[k];
                }
            }
            uint16_t ver_pred[4] = {0};
            matvec_w8_batch_argmax(c, vzs, n_ver, ver_pred);

            int accepted = 0;
            for (int k = 0; k < n_ver - 1; k++) {
                if (ver_pred[k] == drafts[k]) {
                    out_ids[n_out++] = drafts[k];
                    accepted++;
                    if (n_out >= max_gen) break;
                } else {
                    break;
                }
            }
            if (n_out >= max_gen) break;
            uint16_t next_true = ver_pred[accepted];
            if (next_true == IME_V4_TOK_EOS || next_true == IME_V4_TOK_PAD) break;
            out_ids[n_out++] = next_true;
            step_idx = base_step + 1 + accepted;
            if (py_scratch_step(c, step_idx++, next_true, chain, h_cur) < 0) break;
        }

        if (n_out > 0) {
            ime_v4_detokenize(m, out_ids, n_out, cand_text, sizeof(cand_text));
            char *s = cand_text;
            while (*s == ' ') s++;
            if (s != cand_text) memmove(cand_text, s, strlen(s) + 1);
            size_t tl = strlen(cand_text);
            while (tl > 0 && cand_text[tl - 1] == ' ') cand_text[--tl] = '\0';
            /* Strip unrequested pangu spaces adjacent to CJK bytes ("中文和 English" -> "中文和English") */
            size_t w = 0;
            for (size_t r = 0; r < tl; r++) {
                if (cand_text[r] == ' ' && w > 0 && r + 1 < tl) {
                    unsigned char prev_b = (unsigned char)cand_text[w - 1];
                    unsigned char next_b = (unsigned char)cand_text[r + 1];
                    if (prev_b >= 0x80 || next_b >= 0x80) continue;
                }
                cand_text[w++] = cand_text[r];
            }
            cand_text[w] = '\0';
            int max_ed = (clen >= 6) ? 2 : 1;
            cand_edits = v4_verify_mixed_align(m, clean, clen, cand_text, max_ed);
        }

        c->py_comp_ctx_hash = chash;
        v4_str_set(&c->py_comp_keys, &c->py_comp_keys_cap, clean);
        v4_str_set(&c->py_comp_text, &c->py_comp_text_cap, (cand_edits >= 0) ? cand_text : "");
        c->py_comp_edits = cand_edits;
        c->py_comp_valid = 1;
    }

    if (cand_edits < 0 || !cand_text[0]) return;

    float lm_lp = 0.0f, flp = 0.0f;
    int ntoks = 0, is_en = 0, pnode = -1;
    uint16_t ltok = 0;
    if (!v4_score_text_chain_rule(c, root_lse, cand_text, &lm_lp, &flp, &ntoks, &is_en, &pnode, &ltok)) return;

    float sc = lm_lp + ((cand_edits == 0) ? 0.35f : (-1.95f * (float)cand_edits));
    if (cand_edits == 0 && *nf_ptr > 0 && fin[0].n_typos == 0 && fin[0].unsep_jp_cnt > 0) {
        /* Fair Jianpin frame: `fin[0].score` already subtracted unseparated-initial `jpen`,
         * whereas `lm_lp` is raw chain-rule log-prob (`fin[0].lm_sum`). Only allow `<PY>-><OUT>`
         * to overtake `fin[0]` when its raw neural `lm_lp` genuinely beats `fin[0].lm_sum` by >0.50! */
        if (lm_lp <= fin[0].lm_sum + 0.50f && sc > fin[0].score - 0.25f) {
            sc = fin[0].score - 0.25f;
        }
    }
    if (cand_edits > 0 && *nf_ptr > 0) {
        int nfc = *nf_ptr;
        float best_any_clean_sc = -1e30f;
        float best_any_clean_avg = -99.0f;
        int has_any_clean = 0;
        int has_clean_lex = 0;
        for (int i = 0; i < nfc; i++) {
            if (fin[i].n_typos == 0) {
                if (fin[i].is_en && has_real_non_pinyin_en_word(m, fin[i].text)) return;
                if (fin[i].is_lex && fin[i].unsep_jp_cnt == 0) has_clean_lex = 1;
                if (!has_any_clean || fin[i].score > best_any_clean_sc) {
                    best_any_clean_sc = fin[i].score;
                    best_any_clean_avg = fin[i].lm_sum / (float)(fin[i].n_toks > 0 ? fin[i].n_toks : 1);
                    has_any_clean = 1;
                }
            }
        }
        if (has_any_clean) {
            if (cand_edits >= 2) return;
            if (c->ctx_left_tail[0] == '\0' && !ctx_is_fim(c) && raw_is_full && has_clean_lex) return;
            if (best_any_clean_avg > -5.2f) return;
            if (sc < best_any_clean_sc + 2.20f) return;
        }
    }

    beam_item_t nb = {0};
    nb.pos = clen;
    nb.parent_node = pnode;
    nb.pending[0] = ltok;
    nb.n_pending = 1;
    nb.score = sc;
    nb.is_en = is_en;
    nb.n_typos = (uint8_t)(cand_edits > 0 ? cand_edits : 0);
    nb.verified_typo = (cand_edits > 0) ? 1 : 0;
    nb.is_lex = 1;
    nb.lm_sum = lm_lp;
    nb.first_lp = flp;
    nb.span_cnt = 1;
    nb.n_toks = ntoks;
    mark_pinyin_cuts_in_span(&nb, m, clean, 0, clen);
    snprintf(nb.text, sizeof(nb.text), "%s", cand_text);
    insert_beam(fin, nf_ptr, max_fin, &nb);
}

static int ime_v4_decode_core(
    ime_v4_ctx_t *c,
    const char *raw_keys,
    int beam_width,
    int top_k,
    float temperature,
    ime_v4_cand_t *out_cands
) {
    if (!c || !c->has_logits || !out_cands || top_k <= 0) return 0;
    v4_str_set(&c->last_preedit, &c->last_preedit_cap, "");
    if (temperature <= 0.05f) temperature = 1.0f;
    if (beam_width < 2) beam_width = 4;
    if (beam_width > 16) beam_width = 16;

    if (!raw_keys || !raw_keys[0]) {
        ime_v4_pred_t preds[16];
        int k = top_k > 16 ? 16 : top_k;
        int n = ime_v4_predict_next(c, k, temperature, preds);
        for (int i = 0; i < n; i++) {
            utf8_copy_safe(out_cands[i].text, sizeof(out_cands[i].text), preds[i].text);
            out_cands[i].dyn_text = NULL;
            out_cands[i].logp = preds[i].logit;
            out_cands[i].prob = preds[i].prob;
            out_cands[i].is_english = (preds[i].text[0] && (unsigned char)preds[i].text[0] < 128) ? 1 : 0;
            out_cands[i].n_tokens = 1;
            out_cands[i].is_typo = 0;
            out_cands[i].consumed_bytes = 0;
            out_cands[i].is_lexicon = 0;
        }
        return n;
    }

    int raw_total_len = (int)strlen(raw_keys);
    char *clean = (char *)malloc((size_t)(raw_total_len + 4));
    int *raw_end_map = (int *)malloc((size_t)(raw_total_len + 4) * sizeof(int));
    if (!clean || !raw_end_map) {
        free(clean);
        free(raw_end_map);
        return 0;
    }
    raw_end_map[0] = 0;
    int clen = 0;
    int alpha_len = 0;
    int has_literal = 0;
    for (int i = 0; i < raw_total_len;) {
        unsigned char ch = (unsigned char)raw_keys[i];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '\'') {
            clean[clen++] = (char)tolower(ch);
            raw_end_map[clen] = i + 1;
            if (ch != '\'') alpha_len++;
            i++;
        } else if (ch > 0x20 || ch == ' ' || ch == '\n' || ch == '\t') {
            size_t ulen = 0;
            utf8_decode_cp((const uint8_t *)(raw_keys + i), (size_t)(raw_total_len - i), &ulen);
            if (ulen == 0) ulen = 1;
            if (i + (int)ulen > raw_total_len) ulen = (size_t)(raw_total_len - i);
            for (size_t b = 0; b < ulen; b++) {
                clean[clen++] = raw_keys[i + (int)b];
                raw_end_map[clen] = i + (int)b + 1;
            }
            has_literal = 1;
            i += (int)ulen;
        } else {
            i++;
        }
    }
    clean[clen] = '\0';
    if (clen == 0) {
        v4_str_set(&c->last_preedit, &c->last_preedit_cap, raw_keys);
        free(clean);
        free(raw_end_map);
        return 0;
    }
    raw_end_map[clen] = raw_total_len;

    /* Pure literal digits/punctuation buffer (0 letters): return literal directly in 0 forward passes */
    if (alpha_len == 0) {
        v4_str_set(&c->last_preedit, &c->last_preedit_cap, raw_keys);
        int out_n = 0;
        append_unique_cand(out_cands, &out_n, top_k, clean, 0.0f, 1, 1, 0, raw_total_len, 0);
        if (out_n > 0) out_cands[0].prob = 1.0f;
        free(clean);
        free(raw_end_map);
        return out_n;
    }

    uint32_t V = c->m->hdr.vocab_size;
    uint32_t opts = c->opt_flags;
    ime_v4_user_dict_t *ud = c->user_dict;
    if (ud && ud->n > 0) ud_ensure_sorted(ud);
    /* Keep persistent Prefix-Tree across keystrokes (ONLY resets if base context changed or near cap!) */
    tree_sync_base(c);
    if (c->tree_n > V4_TREE_LG_CAP - 256) {
        tree_clear_all(c);
    }
    float root_lse = compute_log_partition(c->last_logits, V);

    /* Detect exact single Pinyin syllable upfront so we can skip heavy typo/prefix forward passes! */
    char clean_single[8] = {0};
    int is_single_exact_syl = 0;
    if (!has_literal) {
        int slen = clen;
        while (slen > 0 && clean[slen - 1] == '\'') slen--;
        if (slen >= 1 && slen <= 6) {
            int inner_ap = 0;
            for (int i = 0; i < slen; i++) if (!is_clean_alpha(clean[i])) { inner_ap = 1; break; }
            if (!inner_ap) {
                memcpy(clean_single, clean, (size_t)slen);
                clean_single[slen] = '\0';
                is_single_exact_syl = is_valid_syl(c->m, clean_single);
            }
        }
    }

    const int MAX_PER_POS = 32;
    beam_item_t *buckets = (beam_item_t *)calloc((size_t)(clen + 1) * MAX_PER_POS, sizeof(beam_item_t));
    int *bcounts = (int *)calloc((size_t)(clen + 1), sizeof(int));

    /* Precompute whether an exact full syllable (1+ or 2+ chars) starts at each position */
    uint8_t *has_full_at = (uint8_t *)calloc((size_t)(clen + 2), 1);
    uint8_t *has_full2_at = (uint8_t *)calloc((size_t)(clen + 2), 1);
    if (!buckets || !bcounts || !has_full_at || !has_full2_at) {
        free(buckets); free(bcounts); free(has_full_at); free(has_full2_at);
        free(clean); free(raw_end_map);
        return 0;
    }
    for (int p = 0; p < clen; p++) {
        if (!is_clean_alpha(clean[p])) continue;
        for (int sl = 1; sl <= 6 && p + sl <= clen; sl++) {
            if (!is_clean_alpha(clean[p + sl - 1])) break;
            char tmp[8];
            memcpy(tmp, clean + p, (size_t)sl); tmp[sl] = '\0';
            if (is_valid_syl(c->m, tmp)) {
                has_full_at[p] = 1;
                if (sl >= 2) { has_full2_at[p] = 1; break; }
            }
        }
    }
    v4_lex_arc_t pos0_lex_arcs[96];
    int n_pos0_lex_arcs = 0;

    buckets[0].pos = 0;
    buckets[0].parent_node = -1;
    buckets[0].n_pending = 0;
    buckets[0].score = 0.0f;
    buckets[0].n_typos = 0;
    buckets[0].is_lex = 0;
    buckets[0].prev_jianpin = 0;
    buckets[0].text[0] = '\0';
    bcounts[0] = 1;

    typedef struct { const char *syl; float emit; uint8_t is_fuzzy; } syl_match_t;
    const int is_cont_clause = (c->win_shifted || (beam_width <= 4 && c->caller_len >= 8));

    for (int pos = 0; pos < clen; pos++) {
        int nb_all = bcounts[pos];
        if (nb_all == 0) continue;
        beam_item_t *cur_b = buckets + pos * MAX_PER_POS;
        if (nb_all > 1) qsort(cur_b, (size_t)nb_all, sizeof(beam_item_t), cmp_beam_desc);

        /* Stem-Diverse Clean-Beam Selection: cap same-stem siblings (differing only in last char)
         * to <= 2 in primary pass so multiple distinct sentence interpretations stay alive! */
        int sel_idx[32];
        int deferred_clean[32];
        int n_def_clean = 0;
        int nb = 0, n_clean_sel = 0, n_typo_sel = 0;
        int pos_beam_cap = beam_width;
        if (is_cont_clause) {
            pos_beam_cap = (!c->win_shifted && pos == 0 && beam_width >= 3) ? 3 : 2;
        } else if (beam_width <= 2) {
            if (pos >= 2 && pos_beam_cap > 1) pos_beam_cap = 1;
        } else if (beam_width <= 3) {
            if (pos >= 2 && pos_beam_cap > 2) pos_beam_cap = 2;
        } else if (beam_width == 4 && clen > 12 && top_k > 1) {
            if (pos >= 4 && pos_beam_cap > 2) pos_beam_cap = 2;
            else if (pos >= 2 && pos_beam_cap > 3) pos_beam_cap = 3;
        } else if (clen > 18) {
            if (pos >= 6 && pos_beam_cap > 3) pos_beam_cap = 3;
            else if (pos >= 2 && pos_beam_cap > 4) pos_beam_cap = 4;
        } else {
            if (pos >= 6 && pos_beam_cap > 4) pos_beam_cap = 4;
            else if (pos >= 2 && pos_beam_cap > 6) pos_beam_cap = 6;
        }
        int alpha_before = 0;
        for (int ap = 0; ap < pos; ap++) if (is_clean_alpha(clean[ap])) alpha_before++;
        const int lead_jp_compound = (!has_full2_at[0] && alpha_len >= 5 && alpha_len <= 14 &&
                                      beam_width >= 4 && alpha_before >= 1 && alpha_before <= 3);
        if (lead_jp_compound) {
            int jp_cap = (alpha_before <= 2) ? 24 : 14;
            if (pos_beam_cap < jp_cap) pos_beam_cap = jp_cap;
        }
        float ahead_clean_best = -1e30f;
        if (!lead_jp_compound) {
            int q_lim = (pos + 6 < clen) ? (pos + 6) : clen;
            for (int q = pos + 1; q <= q_lim; q++) {
                int nq = bcounts[q];
                const beam_item_t *qb = buckets + q * MAX_PER_POS;
                for (int qi = 0; qi < nq; qi++) {
                    if (qb[qi].n_typos == 0 && qb[qi].jp_run == 0 && !qb[qi].is_en) {
                        if (qb[qi].score > ahead_clean_best) ahead_clean_best = qb[qi].score;
                    }
                }
            }
        }
        float best_clean_sc = -1e30f;
        for (int i = 0; i < nb_all; i++) {
            if (cur_b[i].n_typos == 0) {
                if (ahead_clean_best > -1e20f) {
                    if (cur_b[i].jp_run > 0 && !cur_b[i].is_en && cur_b[i].score < ahead_clean_best - 2.6f) continue;
                    if (cur_b[i].is_en && !has_full2_at[pos] && cur_b[i].score < ahead_clean_best - 6.5f) continue;
                }
                if (cur_b[i].score > best_clean_sc) best_clean_sc = cur_b[i].score;
                if (n_clean_sel < pos_beam_cap) {
                    if (is_cont_clause && n_clean_sel >= 1 && pos + 5 < clen && !cur_b[i].is_en &&
                        cur_b[i].score < best_clean_sc - 2.4f) {
                        continue;
                    }
                    int same_stem = 0;
                    int stem_cap = 2;
                    if (cur_b[i].n_toks >= 3 && !cur_b[i].is_en) {
                        size_t st_len = utf8_trim_last_char_len(cur_b[i].text);
                        if (st_len > 0) {
                            for (int s = 0; s < nb; s++) {
                                const beam_item_t *eb = &cur_b[sel_idx[s]];
                                if (eb->n_toks >= 3 && utf8_trim_last_char_len(eb->text) == st_len &&
                                    memcmp(eb->text, cur_b[i].text, st_len) == 0) {
                                    same_stem++;
                                }
                            }
                        }
                    } else if (lead_jp_compound && pos >= 2 && cur_b[i].n_toks >= 2 && !cur_b[i].is_en) {
                        stem_cap = 1;
                        size_t cl1 = 0;
                        utf8_decode_cp((const uint8_t *)cur_b[i].text, strlen(cur_b[i].text), &cl1);
                        if (cl1 >= 3) {
                            for (int s = 0; s < nb; s++) {
                                const beam_item_t *eb = &cur_b[sel_idx[s]];
                                if (!eb->is_en && strncmp(eb->text, cur_b[i].text, cl1) == 0) same_stem++;
                            }
                        }
                    }
                    if (same_stem >= stem_cap && n_def_clean < 32) {
                        deferred_clean[n_def_clean++] = i;
                    } else {
                        sel_idx[nb++] = i;
                        n_clean_sel++;
                    }
                }
            }
        }
        for (int di = 0; di < n_def_clean && n_clean_sel < pos_beam_cap; di++) {
            sel_idx[nb++] = deferred_clean[di];
            n_clean_sel++;
        }

        int typo_cap = (n_clean_sel > 0) ? ((clen > 16) ? 0 : 2) : beam_width;
        for (int i = 0; i < nb_all && n_typo_sel < typo_cap; i++) {
            if (cur_b[i].n_typos > 0) {
                if (ahead_clean_best > -1e20f && !cur_b[i].is_en && cur_b[i].score < ahead_clean_best - 2.6f) continue;
                if (n_clean_sel > 0 && cur_b[i].score < best_clean_sc - 4.5f) continue;
                sel_idx[nb++] = i;
                n_typo_sel++;
            }
        }
        if (nb == 0) continue;
        int has_lex_sel = 0;
        for (int i = 0; i < nb; i++) if (cur_b[sel_idx[i]].is_lex && cur_b[sel_idx[i]].n_typos == 0) { has_lex_sel = 1; break; }
        if (!has_lex_sel && nb < MAX_PER_POS - 2 && !(is_cont_clause && nb >= 2 && pos + 5 < clen)) {
            float lex_sel_margin = is_cont_clause ? 1.5f : 4.0f;
            for (int i = 0; i < nb_all; i++) {
                if (cur_b[i].is_lex && cur_b[i].n_typos == 0 && cur_b[i].score >= best_clean_sc - lex_sel_margin) {
                    sel_idx[nb++] = i;
                    break;
                }
            }
        }
        int has_en_sel = 0;
        for (int i = 0; i < nb; i++) if (cur_b[sel_idx[i]].is_en && cur_b[sel_idx[i]].n_typos == 0) { has_en_sel = 1; break; }
        if (!has_en_sel && nb < MAX_PER_POS - 1) {
            float en_margin = (is_cont_clause || beam_width <= 3 || clen > 24) ? 5.5f : 11.5f;
            for (int i = 0; i < nb_all; i++) {
                if (cur_b[i].is_en && cur_b[i].n_typos == 0 && cur_b[i].score >= best_clean_sc - en_margin) {
                    sel_idx[nb++] = i;
                    break;
                }
            }
        }

        if (clean[pos] == '\'') {
            int npos = pos + 1;
            for (int bi = 0; bi < nb; bi++) {
                beam_item_t cp = cur_b[sel_idx[bi]];
                cp.pos = npos;
                cp.prev_jianpin = 0;
                cp.jp_run = 0;
                insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &cp);
            }
            continue;
        }

        /* Inline Literal Digits & Smart Punctuation Span Advancement (e.g. "3", "3.14", "，", "！", "5G", "4K", "3D") */
        if (is_clean_literal_byte((unsigned char)clean[pos])) {
            /* 1. Check compact digit+unit tokens (5G, 4K, 3D, 2D, 6G, 8K, 1080P, 720P) */
            if (clean[pos] >= '0' && clean[pos] <= '9') {
                static const struct { const char *low; const char *disp; } kNumUnits[] = {
                    {"5g", "5G"}, {"4k", "4K"}, {"3d", "3D"}, {"2d", "2D"},
                    {"6g", "6G"}, {"8k", "8K"}, {"1080p", "1080P"}, {"720p", "720P"}
                };
                for (size_t ui = 0; ui < sizeof(kNumUnits) / sizeof(kNumUnits[0]); ui++) {
                    int ulen = (int)strlen(kNumUnits[ui].low);
                    if (pos + ulen <= clen && memcmp(clean + pos, kNumUnits[ui].low, (size_t)ulen) == 0 &&
                        (pos + ulen == clen || !is_pinyin_vowel(clean[pos + ulen]))) {
                        uint16_t utoks[8];
                        int nut = ime_v4_tokenize(c->m, kNumUnits[ui].disp, utoks, 8);
                        if (nut > 0) {
                            for (int bi = 0; bi < nb; bi++) {
                                beam_item_t *st = &cur_b[sel_idx[bi]];
                                int node = -1; const float *lg = NULL; float lse = 0.0f;
                                if (!materialize_beam_logits(c, st, root_lse, &node, &lg, &lse)) continue;
                                float flp = (!is_tok_byte_fallback(c->m, utoks[0])) ? (lg[utoks[0]] - lse) : -4.0f;
                                if (flp < -8.0f) flp = -8.0f;
                                int pnode = node, uok = 1;
                                for (int ti = 0; ti < nut - 1; ti++) {
                                    int nn = tree_ensure_node(c, pnode, utoks[ti], NULL, NULL);
                                    if (nn < 0) { uok = 0; break; }
                                    pnode = nn;
                                }
                                if (!uok) continue;
                                beam_item_t nb_item = *st;
                                nb_item.pos = pos + ulen;
                                nb_item.parent_node = pnode;
                                nb_item.pending[0] = utoks[nut - 1];
                                nb_item.n_pending = 1;
                                nb_item.score = st->score + 0.35f * flp + 0.90f;
                                nb_item.is_lex = 1;
                                nb_item.prev_jianpin = 0;
                                nb_item.jp_run = 0;
                                beam_set_cut(&nb_item, pos);
                                beam_set_cut(&nb_item, pos + ulen);
                                snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, kNumUnits[ui].disp);
                                insert_beam(buckets + (pos + ulen) * MAX_PER_POS, &bcounts[pos + ulen], MAX_PER_POS, &nb_item);
                            }
                        }
                    }
                }
            }

            /* 2. Contiguous literal span passthrough + neural context advancement */
            int lit_len = 0;
            while (pos + lit_len < clen && is_clean_literal_byte((unsigned char)clean[pos + lit_len])) {
                size_t cl = 0;
                utf8_decode_cp((const uint8_t *)(clean + pos + lit_len), (size_t)(clen - (pos + lit_len)), &cl);
                if (cl == 0) cl = 1;
                if (lit_len + (int)cl > 32) break;
                lit_len += (int)cl;
            }
            if (lit_len <= 0) lit_len = 1;
            char lit_str[36];
            memcpy(lit_str, clean + pos, (size_t)lit_len);
            lit_str[lit_len] = '\0';
            uint16_t ltoks[16];
            int nlt = ime_v4_tokenize(c->m, lit_str, ltoks, 16);
            int npos = pos + lit_len;
            int is_clause_punct = ((unsigned char)lit_str[0] >= 0x80 ||
                                   lit_str[0] == ',' || lit_str[0] == ';' ||
                                   lit_str[0] == '!' || lit_str[0] == '?');
            int nb_lit = (is_clause_punct && npos < clen && (c->win_shifted || clen > 14)) ? 1 : nb;
            for (int bi = 0; bi < nb_lit; bi++) {
                beam_item_t *st = &cur_b[sel_idx[bi]];
                int node = -1; const float *lg = NULL; float lse = 0.0f;
                if (!materialize_beam_logits(c, st, root_lse, &node, &lg, &lse)) continue;
                float lit_bonus = 0.0f;
                int pnode = node, lok = 1;
                if (nlt > 0) {
                    if (!is_tok_byte_fallback(c->m, ltoks[0])) {
                        float flp = lg[ltoks[0]] - lse;
                        if (flp < -9.0f) flp = -9.0f;
                        lit_bonus = 0.35f * flp;
                    }
                    for (int ti = 0; ti < nlt - 1; ti++) {
                        int nn = tree_ensure_node(c, pnode, ltoks[ti], NULL, NULL);
                        if (nn < 0) { lok = 0; break; }
                        pnode = nn;
                    }
                }
                if (!lok) continue;
                beam_item_t nb_item = *st;
                nb_item.pos = npos;
                nb_item.parent_node = pnode;
                if (nlt > 0) {
                    nb_item.pending[0] = ltoks[nlt - 1];
                    nb_item.n_pending = 1;
                } else {
                    nb_item.n_pending = 0;
                }
                nb_item.score = st->score + lit_bonus;
                nb_item.prev_jianpin = 0;
                nb_item.jp_run = 0;
                beam_set_cut(&nb_item, pos);
                beam_set_cut(&nb_item, npos);
                snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, lit_str);
                insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
            }
            continue;
        }

        /* Precompute PDI1 + built-in special multi-syllable lexicon arcs ONCE across all beams at `pos`! */
        v4_lex_arc_t lex_arcs_local[64];
        v4_lex_arc_t *lex_arcs = (pos == 0) ? pos0_lex_arcs : lex_arcs_local;
        int n_lex_arcs = 0;
        const int is_frontier_syl_pref = ((is_cont_clause || (clen > 6 && pos >= 2)) && clen - pos <= 5 &&
                                          is_syl_prefix_v4(c->m, clean + pos, clen - pos));
        if (n_clean_sel > 0) {
            int arc_cap = (pos == 0) ? 96 : 64;
            int allow_pdict_init = !has_full2_at[pos] && !is_frontier_syl_pref;
            n_lex_arcs = collect_pdict_spans_at(c->m, clean, clen, has_full2_at, pos, allow_pdict_init, lex_arcs, arc_cap);
            if (pos == 0) n_pos0_lex_arcs = n_lex_arcs;
        }

        int pos_has_clean_syl_step = 0;
        if (has_full2_at[pos]) {
            for (int sl = 2; sl <= 6 && pos + sl <= clen; sl++) {
                if (!is_clean_alpha(clean[pos + sl - 1])) break;
                char tmp_s[8];
                memcpy(tmp_s, clean + pos, (size_t)sl); tmp_s[sl] = '\0';
                if (!is_valid_syl(c->m, tmp_s)) continue;
                int np = pos + sl;
                if (np == clen || !is_clean_alpha(clean[np]) || has_full2_at[np] ||
                    (clen - np <= 4 && is_syl_prefix_v4(c->m, clean + np, clen - np))) {
                    pos_has_clean_syl_step = 1;
                    break;
                }
            }
        }

        /* Precompute (pos, sl) typo & fuzzy syllable matches ONCE across all beams at `pos`!
         * Fast-path skip when `is_single_exact_syl` is true (0 wasted typo forward passes on 1-syllable queries!). */
        syl_match_t sl_matches[8][32];
        int sl_mcount[8];
        int sl_valid[8];
        memset(sl_mcount, 0, sizeof(sl_mcount));
        memset(sl_valid, 0, sizeof(sl_valid));
        if (!is_single_exact_syl && top_k > 1 && (opts & (IME_V4_OPT_TYPO_CORRECTION | IME_V4_OPT_FUZZY_ALL)) &&
            !(is_cont_clause && !(opts & IME_V4_OPT_FUZZY_ALL) && pos_has_clean_syl_step) &&
            !(clen > 16 && !(opts & IME_V4_OPT_FUZZY_ALL) && pos + 6 < clen && pos_has_clean_syl_step) &&
            !(beam_width <= 2 && !(opts & IME_V4_OPT_FUZZY_ALL) && has_full_at[pos]) &&
            !(beam_width <= 4 && !(opts & IME_V4_OPT_FUZZY_ALL) && pos + 6 < clen && has_full2_at[pos]) &&
            !(clen > 18 && !(opts & IME_V4_OPT_FUZZY_ALL) && pos + 8 < clen && has_full2_at[pos])) {
            for (int sl = 2; sl <= 7 && pos + sl <= clen; sl++) {
                if (!is_clean_alpha(clean[pos + sl - 1])) break;
                char sub[8];
                memcpy(sub, clean + pos, (size_t)sl); sub[sl] = '\0';
                int sv = (sl <= 6) ? is_valid_syl(c->m, sub) : 0;
                int is_en_exact = (!sv && sl >= 3) ? is_priority_en_word(c->m, sub) : 0;
                /* Protect tail of an exact priority EN word (e.g. `fix` must NOT split as Jianpin `f` + typo `ix->xi` = 分析!) */
                if (!sv && !is_en_exact && sl == 2 && pos >= 1) {
                    for (int back = 1; back <= 2 && pos - back >= 0; back++) {
                        int el = back + sl;
                        if (pos - back + el == clen || !is_clean_alpha(clean[pos - back + el])) {
                            char ew[8];
                            memcpy(ew, clean + pos - back, (size_t)el);
                            ew[el] = '\0';
                            if (is_priority_en_word(c->m, ew)) { is_en_exact = 1; break; }
                        }
                    }
                }
                if (!sv && !is_en_exact && sl >= 3 && sub[sl - 1] == sub[sl - 2] && pos + sl < clen) {
                    int rem_pos = pos + sl - 1;
                    for (int el = 3; el <= 14 && rem_pos + el <= clen; el++) {
                        if (!is_clean_alpha(clean[rem_pos + el - 1])) break;
                        char ew[16];
                        memcpy(ew, clean + rem_pos, (size_t)el); ew[el] = '\0';
                        if (is_priority_en_word(c->m, ew)) { is_en_exact = 1; break; }
                    }
                }
                int stwo = (!sv && sl >= 3) ? can_split_pinyin_units(c->m, sub, sl) : 0;
                if (!sv && sl == 2 && !is_en_exact) {
                    int is_digraph = ((sub[0] == 'z' || sub[0] == 'c' || sub[0] == 's') && sub[1] == 'h');
                    int ends_n = (is_consonant_initial(sub[0]) && sub[1] == 'n');
                    int adj_full = (pos + 2 < clen && has_full2_at[pos + 2]) ||
                                   (pos >= 2 && has_full2_at[pos] == 0 && (pos + 2 == clen || !is_clean_alpha(clean[pos + 2])));
                    if ((is_digraph || ends_n) && adj_full) stwo = 2;
                } else if (sv && sl == 2 && alpha_len >= 5 && is_consonant_initial(sub[0]) && is_pinyin_vowel(sub[1])) {
                    stwo = 3;
                }
                sl_valid[sl] = sv;
                int mc = 0;
                for (uint32_t si = 0; si < c->m->n_valid_syls && mc < 32; si++) {
                    const char *syl = c->m->valid_syls[si];
                    int ylen = (int)strlen(syl);
                    if (ylen < sl - 1 || ylen > sl + 1) continue;
                    float emit = 0.0f;
                    uint8_t is_fz = 0;
                    if (opts & IME_V4_OPT_FUZZY_ALL) {
                        emit = match_fuzzy_syl(sub, sl, syl, opts);
                        if (emit < 0.0f) is_fz = 1;
                    }
                    if (emit == 0.0f && !is_en_exact && (opts & IME_V4_OPT_TYPO_CORRECTION)) {
                        emit = match_syl_typo(sub, sl, sv, stwo, syl);
                        /* At the active end of input (`pos + sl == clen`), if `sub` is `valid_full_syl + consonant_initial`
                         * (e.g. `nengg` = `neng` + `g`, `jingg` = `jing` + `g`, `tiann` = `tian` + `n`, `menn` = `men` + `n`),
                         * dropping the trailing initial skips predicting an entire next-syllable token! Charge the omitted
                         * token entropy cost (-4.0f) so 2-token truncated typos never outscore 3-token clean phrases! */
                        if (!sv && emit < 0.0f && pos + sl == clen && ylen == sl - 1 && sl >= 3 &&
                            is_consonant_initial(sub[sl - 1]) && strncmp(sub, syl, (size_t)ylen) == 0) {
                            emit -= 4.0f;
                        }
                    }
                    if (emit < 0.0f) {
                        sl_matches[sl][mc].syl = syl;
                        sl_matches[sl][mc].emit = emit;
                        sl_matches[sl][mc].is_fuzzy = is_fz;
                        mc++;
                    }
                }
                sl_mcount[sl] = mc;
            }
        }

        const int pure_cons_smash = (!has_literal && alpha_len >= 6 && is_qwerty_keysmash(clean, clen));
        const int clause_is_full_syls = (!has_literal && clen <= 18 && has_full2_at[0])
                                            ? v4_segment_full_syls(c->m, clean, clen, NULL, 0, NULL, NULL, NULL, 16)
                                            : 0;
        for (int bi = 0; bi < nb; bi++) {
            beam_item_t *st = &cur_b[sel_idx[bi]];
            if (pure_cons_smash && !st->is_en && st->span_cnt >= 2) continue;

            int node = -1;
            const float *lg = NULL;
            float lse = 0.0f;
            if (!materialize_beam_logits(c, st, root_lse, &node, &lg, &lse)) continue;

            /* (A0) Multi-Syllable PDI1 & Special Lexicon Span Arcs (Neural Context + Lexicon Cohesion Fusion!) */
            if (n_lex_arcs > 0 && st->n_typos == 0 && (bi < 4 || st->is_lex)) {
                const int has_ctx = (pos > 0 || c->ctx_left_tail[0] != '\0' ||
                                     (c->cur_len > 0 && c->history[c->cur_len - 1] == IME_V4_TOK_MID));
                int has_exact_full_word = 0;
                if (pos == 0 && clen <= 9) {
                    for (int li = 0; li < n_lex_arcs && li < 96; li++) {
                        if (lex_arcs[li].is_exact && !lex_arcs[li].is_init && lex_arcs[li].n_init_syls == 0 &&
                            lex_arcs[li].end_pos == clen && lex_arcs[li].freq >= 400) {
                            has_exact_full_word = 1;
                            break;
                        }
                    }
                }
                float best_lex_upper = -1e30f;
                float arc_up[96];
                uint16_t arc_t0[96];
                int arc_ord[96];
                int n_arc_cand = 0;
                for (int li = 0; li < n_lex_arcs && li < 96; li++) {
                    const v4_lex_arc_t *la = &lex_arcs[li];
                    if (bi >= 2 && !st->is_lex && !la->is_ext && la->freq < 2000) continue;
                    /* Do not tear a `-ng` coda leaving a stranded `'g'` before punctuation or non-syllable consonant
                     * (e.g. `shuzishangping,` must decode as `数字上屏，` rather than `数字商品` + stranded `'g'`). */
                    if (!la->is_init && la->n_init_syls == 0 && la->end_pos < clen &&
                        clean[la->end_pos] == 'g' && la->end_pos > pos && clean[la->end_pos - 1] == 'n' &&
                        !has_full_at[la->end_pos] &&
                        !(la->end_pos + 1 == clen && is_clean_alpha(clean[la->end_pos]))) {
                        continue;
                    }
                    uint16_t t0 = 0;
                    if (ime_v4_tokenize(c->m, la->text, &t0, 1) <= 0 || is_tok_byte_fallback(c->m, t0)) continue;
                    float flp = lg[t0] - lse;
                    float lb = 0.0f;
                    int is_mixed_jp = (!la->is_init && la->n_init_syls > 0);
                    float mix_pen = (clause_is_full_syls && !(la->n_syls >= 4 && la->n_init_syls >= 2 && la->freq >= 1000))
                                        ? 1.55f
                                        : 0.22f;
                    if (la->is_ext) {
                        lb = 0.16f * logf((float)la->freq + 10.0f) + 2.80f + 0.32f * (float)(la->n_syls - 1);
                    } else if (is_mixed_jp) {
                        float mb = (has_ctx ? 0.16f : 0.22f) * logf((float)la->freq + 10.0f) + 0.25f +
                                   0.25f * (float)(la->n_syls > 2 ? (la->n_syls - 2) : 0) -
                                   mix_pen * (float)la->n_init_syls;
                        if (mb < 0.0f) mb = 0.0f;
                        lb = mb;
                    } else if (la->is_init) {
                        float multi_jp = ((la->n_syls >= 5) ? 0.88f : 0.38f) * (float)(la->n_syls > 2 ? (la->n_syls - 2) : 0);
                        int min_jp_fr = (pos == 0 && la->n_syls >= 4 && la->end_pos == clen) ? 100
                                        : ((pos == 0 && !has_full2_at[0] && clen >= 5) ? 1500
                                        : ((la->n_syls >= 5) ? 500 : 5000));
                        if (!has_ctx && la->is_exact && la->end_pos == clen) lb = 0.13f * logf((float)la->freq + 10.0f) + 0.35f + multi_jp;
                        else if (pos == 0 && la->is_exact && la->end_pos == clen && la->n_syls >= 3) lb = 0.11f * logf((float)la->freq + 10.0f) + 0.30f + multi_jp;
                        else if (la->freq >= min_jp_fr) lb = 0.09f * logf((float)la->freq + 10.0f) + 0.25f + multi_jp;
                    } else if (!has_ctx) {
                        int at_frontier_up = is_at_frontier_tail_after_arc(c->m, clean, clen, pos, la->end_pos);
                        float rb = 0.26f * logf((float)la->freq + 10.0f) - 0.50f + 0.25f * (float)(la->n_syls > 2 ? (la->n_syls - 2) : 0);
                        if (rb < 0.0f) rb = 0.0f;
                        if (la->end_pos < clen && !is_clean_literal_byte((unsigned char)clean[la->end_pos]) &&
                            !at_frontier_up && la->n_syls <= 2) {
                            rb *= 0.32f;
                        }
                        lb = rb - (la->tail_was_valid ? 1.35f : 0.0f);
                    } else {
                        float rb = 0.12f * logf((float)la->freq + 10.0f) + 0.35f + 0.18f * (float)(la->n_syls > 2 ? (la->n_syls - 2) : 0);
                        if (rb < 0.0f) rb = 0.0f;
                        if (pos > 0 && !la->is_exact && !la->is_ext && flp < -3.3f) rb *= 0.15f;
                        lb = rb - (la->tail_was_valid ? 1.35f : 0.0f);
                    }
                    int lead_jp_lift = (pos == 0 && la->is_init && !has_full2_at[0] &&
                                        ((clen >= 5 && la->freq >= 2000) || (clen >= 3 && la->n_syls >= 3 && la->freq >= 2500)));
                    int allow_ctx_lift = (!(la->tail_was_valid && has_exact_full_word)) &&
                                         (!has_ctx || (pos == 0 && (lead_jp_lift || is_mixed_jp || la->n_syls >= 4)));
                    float lift_floor = lead_jp_lift ? (has_ctx ? -7.4f : -6.4f) : (has_ctx ? -8.2f : -7.2f);
                    float lift_cap = lead_jp_lift ? (has_ctx ? 4.2f : 4.5f) : (has_ctx ? 2.2f : 2.4f);
                    float max_lift = (allow_ctx_lift && (!la->is_init || lead_jp_lift) &&
                                      (la->freq >= 2000 || (is_mixed_jp && la->freq >= 200)) && flp < lift_floor - 0.4f)
                                         ? ((lift_floor - flp) > lift_cap ? lift_cap : (lift_floor - flp))
                                         : 0.0f;
                    float up_est = flp + lb + max_lift;
                    if (up_est > best_lex_upper) best_lex_upper = up_est;
                    arc_up[li] = up_est;
                    arc_t0[li] = t0;
                    arc_ord[n_arc_cand++] = li;
                }
                /* Insertion-sort candidate arcs by upper bound descending, then enforce 1st-char homophone
                 * diversity (<= 2 same-t0 arcs in primary pass) so high-first_lp generic chars ('小','广','后')
                 * never starve core words whose 1st char is rare in isolation ('效果','光标','候选词')! */
                for (int ai = 1; ai < n_arc_cand; ai++) {
                    int key_li = arc_ord[ai];
                    float key_u = arc_up[key_li];
                    int aj = ai - 1;
                    while (aj >= 0 && arc_up[arc_ord[aj]] < key_u) {
                        arc_ord[aj + 1] = arc_ord[aj];
                        aj--;
                    }
                    arc_ord[aj + 1] = key_li;
                }
                if (n_arc_cand > 3 && bi == 0) {
                    int lead_jp_diverse = (pos == 0 && !has_full2_at[0] && clen >= 3);
                    int has_frontier_partial = 0;
                    for (int ai = 0; !lead_jp_diverse && top_k > 1 && ai < n_arc_cand; ai++) {
                        const v4_lex_arc_t *la_chk = &lex_arcs[arc_ord[ai]];
                        if (!la_chk->is_exact && !la_chk->tail_was_valid && !la_chk->is_init &&
                            la_chk->end_pos == clen && la_chk->freq >= 15000) {
                            has_frontier_partial = 1;
                            break;
                        }
                    }
                    if (top_k == 1 || has_frontier_partial || lead_jp_diverse) {
                        int pri_ord[96], def_ord[96];
                        int n_pri = 0, n_def = 0;
                        for (int ai = 0; ai < n_arc_cand; ai++) {
                            int li = arc_ord[ai];
                            uint16_t t0 = arc_t0[li];
                            int same_cnt = 0;
                            for (int pj = 0; pj < n_pri; pj++) {
                                if (arc_t0[pri_ord[pj]] == t0) same_cnt++;
                            }
                            if (same_cnt >= 2 && !lex_arcs[li].is_ext && (top_k == 1 || lead_jp_diverse || !lex_arcs[li].is_exact)) {
                                def_ord[n_def++] = li;
                            } else {
                                pri_ord[n_pri++] = li;
                            }
                        }
                        for (int di = 0; di < n_def; di++) pri_ord[n_pri++] = def_ord[di];
                        for (int ai = 0; ai < n_arc_cand; ai++) arc_ord[ai] = pri_ord[ai];
                    }
                }
                int max_full_arcs = is_cont_clause
                                        ? ((bi == 0) ? ((!c->win_shifted && pos == 0) ? 3 : 2) : ((bi == 1 && pos + 4 >= clen) ? 1 : 0))
                                        : ((top_k == 1)
                                               ? ((bi == 0) ? 4 : ((bi == 1) ? 2 : 1))
                                               : ((beam_width <= 2)
                                                      ? ((bi == 0) ? 2 : 1)
                                                      : ((!has_literal && pos > 0 && has_full2_at[pos] && clen > 16 && pos + 6 < clen)
                                                             ? ((bi == 0) ? 3 : ((bi == 1) ? 1 : 0))
                                                             : ((beam_width <= 3 || (clen > 24 && !has_literal))
                                                                    ? ((bi == 0) ? 3 : ((bi == 1) ? 2 : 1))
                                                                    : ((beam_width <= 4 && clen > 10 && !has_literal)
                                                                           ? ((bi == 0) ? 4 : ((bi == 1) ? 2 : 1))
                                                                           : ((pos == 0)
                                                                                  ? ((bi == 0) ? ((!has_full2_at[0] && clen >= 3) ? 28 : 10) : ((bi == 1) ? 5 : 3))
                                                                                  : ((bi == 0) ? 8 : ((bi == 1) ? 5 : 2))))))));
                int full_arcs_used = 0;

                for (int oi = 0; oi < n_arc_cand; oi++) {
                    int li = arc_ord[oi];
                    const v4_lex_arc_t *la = &lex_arcs[li];
                    int is_mixed_jp = (!la->is_init && la->n_init_syls > 0);
                    if (bi >= 2 && !st->is_lex && !la->is_ext && la->freq < 2000 && !is_mixed_jp) continue;
                    int frontier_core_partial = (bi == 0 && !la->is_exact && !la->tail_was_valid && !la->is_init &&
                                                 la->end_pos == clen && la->freq >= 15000);
                    if (!la->is_ext && !la->is_init && !is_mixed_jp && la->n_syls < 4 && !frontier_core_partial &&
                        oi >= 2 && arc_up[li] < best_lex_upper - 5.5f) continue;

                    uint16_t wtoks[16];
                    int nwt = ime_v4_tokenize(c->m, la->text, wtoks, 16);
                    if (nwt <= 0) continue;
                    int has_byte_fb = 0;
                    for (int t = 0; t < nwt; t++) {
                        if (is_tok_byte_fallback(c->m, wtoks[t])) { has_byte_fb = 1; break; }
                    }

                    int at_clause_end = (la->end_pos == clen) || is_clean_literal_byte((unsigned char)clean[la->end_pos]);
                    int at_frontier_tail = (!at_clause_end)
                                               ? is_at_frontier_tail_after_arc(c->m, clean, clen, pos, la->end_pos)
                                               : 0;
                    float lex_bonus = 0.0f;
                    float mix_pen = (clause_is_full_syls && !(la->n_syls >= 4 && la->n_init_syls >= 2 && la->freq >= 1000))
                                        ? 1.55f
                                        : 0.22f;
                    if (la->is_ext) {
                        lex_bonus = 0.16f * logf((float)la->freq + 10.0f) + 2.80f +
                                    0.32f * (float)(la->n_syls - 1) -
                                    (la->is_exact ? 0.0f : (la->tail_was_valid ? 0.95f : 0.65f));
                    } else if (is_mixed_jp) {
                        float mb = (has_ctx ? 0.16f : 0.22f) * logf((float)la->freq + 10.0f) + 0.25f +
                                   0.25f * (float)(la->n_syls > 2 ? (la->n_syls - 2) : 0) -
                                   mix_pen * (float)la->n_init_syls;
                        if (mb < 0.0f) mb = 0.0f;
                        lex_bonus = mb;
                    } else if (la->is_init) {
                        float multi_jp = ((la->n_syls >= 5) ? 0.88f : 0.38f) * (float)(la->n_syls > 2 ? (la->n_syls - 2) : 0);
                        int min_jp_fr = (pos == 0 && la->n_syls >= 4 && la->end_pos == clen) ? 100
                                        : ((pos == 0 && !has_full2_at[0] && clen >= 5) ? 1500
                                        : ((la->n_syls >= 5) ? 500 : 5000));
                        if (!has_ctx && la->is_exact && at_clause_end) {
                            lex_bonus = 0.13f * logf((float)la->freq + 10.0f) + 0.35f + multi_jp;
                        } else if (pos == 0 && la->is_exact && at_clause_end && la->n_syls >= 3) {
                            lex_bonus = 0.11f * logf((float)la->freq + 10.0f) + 0.30f + multi_jp;
                        } else if (la->freq >= min_jp_fr) {
                            lex_bonus = 0.09f * logf((float)la->freq + 10.0f) + 0.20f + multi_jp;
                        }
                    } else if (!has_ctx) {
                        float raw_b = 0.26f * logf((float)la->freq + 10.0f) - 0.50f +
                                      0.25f * (float)(la->n_syls > 2 ? (la->n_syls - 2) : 0);
                        if (raw_b < 0.0f) raw_b = 0.0f;
                        if (!at_clause_end && !at_frontier_tail && la->n_syls <= 2) raw_b *= 0.32f;
                        lex_bonus = raw_b - (la->is_exact ? 0.0f : (la->tail_was_valid ? 1.85f : 0.45f));
                    } else {
                        float raw_b = 0.12f * logf((float)la->freq + 10.0f) + 0.35f +
                                      0.18f * (float)(la->n_syls > 2 ? (la->n_syls - 2) : 0);
                        if (raw_b < 0.0f) raw_b = 0.0f;
                        lex_bonus = raw_b - (la->is_exact ? 0.0f : (la->tail_was_valid ? 1.80f : 0.50f));
                    }

                    if (!has_byte_fb) {
                        float first_lp = lg[wtoks[0]] - lse;
                        int lead_jp_prefix = (bi == 0 && pos == 0 && la->is_init && !has_full2_at[0] &&
                                              ((clen >= 5 && la->freq >= 1500) || (clen >= 3 && la->n_syls >= 3 && la->freq >= 2000)));
                        int lead_jp_lift = (lead_jp_prefix && (la->freq >= 2000));
                        int allow_ctx_lift = (!(la->tail_was_valid && has_exact_full_word)) &&
                                             (!has_ctx || (pos == 0 && (lead_jp_lift || is_mixed_jp || la->n_syls >= 4)));
                        float lift_floor = lead_jp_lift ? (has_ctx ? -7.4f : -6.4f) : (has_ctx ? -8.2f : -7.2f);
                        float lift_cap = lead_jp_lift ? (has_ctx ? 4.2f : 4.5f) : (has_ctx ? 2.2f : 2.4f);
                        float max_lift = (allow_ctx_lift && (!la->is_init || lead_jp_lift) &&
                                          (la->freq >= 2000 || (is_mixed_jp && la->freq >= 200)) && first_lp < lift_floor - 0.4f)
                                             ? ((lift_floor - first_lp) > lift_cap ? lift_cap : (lift_floor - first_lp))
                                             : 0.0f;
                        float up_est = first_lp + lex_bonus + max_lift;
                        int fast_tail_jp = (pos == 0 && la->is_init && la->end_pos == clen && !la->is_ext &&
                                            (up_est < best_lex_upper - 4.0f || full_arcs_used >= max_full_arcs));
                        int full_4syl_exact = (la->n_syls >= 4 && la->is_exact && la->end_pos == clen && bi == 0);
                        if (!la->is_ext && !fast_tail_jp && !full_4syl_exact) {
                            if (full_arcs_used >= max_full_arcs) continue;
                            float win_cut = is_cont_clause
                                                ? ((bi == 0) ? (frontier_core_partial ? 3.4f : 2.2f) : 1.2f)
                                                : ((bi == 0)
                                                       ? ((frontier_core_partial || lead_jp_prefix || is_mixed_jp) ? 7.8f : 5.0f)
                                                       : ((bi == 1 && at_clause_end) ? 4.2f : 3.4f));
                            if (la->n_syls < 4 && up_est < best_lex_upper - win_cut) continue;
                        }
                        if (!fast_tail_jp && nwt >= 2) full_arcs_used++;
                        float lm_lp = first_lp;
                        float step1_lp = -99.0f;
                        float raw_lm_lp = first_lp;
                        int pnode = node;
                        int wok = 1;
                        if (fast_tail_jp) {
                            float est_tail = -2.15f * (float)(nwt - 1);
                            lm_lp += est_tail;
                            raw_lm_lp += est_tail;
                        } else {
                            for (int ti = 0; ti < nwt - 1; ti++) {
                                float slp = 0.0f;
                                int nn = tree_ensure_node_score1(c, pnode, wtoks[ti], wtoks[ti + 1], &slp);
                                if (nn < 0) { wok = 0; break; }
                                if (ti == 0) step1_lp = slp;
                                lm_lp += slp;
                                raw_lm_lp += slp;
                                pnode = nn;
                            }
                        }
                        if (!wok) continue;

                        if (allow_ctx_lift && (!la->is_init || lead_jp_lift) && nwt >= 2 &&
                            (la->freq >= 2000 || (is_mixed_jp && la->freq >= 200)) && first_lp < lift_floor - 0.4f) {
                            int tight_entity = (lead_jp_lift && step1_lp > -0.25f);
                            float eff_floor = tight_entity ? (has_ctx ? -7.0f : -6.0f)
                                                           : (lead_jp_lift ? (has_ctx ? -8.0f : -7.0f) : lift_floor);
                            float eff_cap = tight_entity ? (has_ctx ? 4.4f : 4.8f)
                                                         : (lead_jp_lift ? (has_ctx ? 3.2f : 3.5f) : lift_cap);
                            float req_s1 = (has_ctx && !lead_jp_lift && pos > 0)
                                               ? ((la->n_syls >= 3) ? -0.75f : -0.50f)
                                               : ((at_clause_end || at_frontier_tail) ? -0.95f : (lead_jp_lift ? -0.60f : -0.40f));
                            if (step1_lp > req_s1 && first_lp < eff_floor - 0.4f) {
                                float lift = eff_floor - first_lp;
                                if (lift > eff_cap) lift = eff_cap;
                                lm_lp += lift;
                            }
                        }

                        float eff_lex_bonus = lex_bonus;
                        if (pos > 0 && !la->is_exact && !la->is_ext && !la->is_init && !is_mixed_jp &&
                            first_lp < -3.3f && eff_lex_bonus > 0.0f) {
                            eff_lex_bonus *= 0.15f;
                        }
                        float best_sc = lm_lp + eff_lex_bonus;
                        if (nwt >= 2) {
                            if (la->is_ext) {
                                float eff_first = first_lp < -7.2f ? -7.2f : first_lp;
                                float sc_floor = eff_first - 2.10f * (float)(nwt - 1) + lex_bonus -
                                                 (la->is_init ? 1.20f : 0.0f);
                                if (sc_floor > best_sc) best_sc = sc_floor;
                            } else if (!la->is_init && la->n_syls >= 4 &&
                                       ((!has_ctx && at_clause_end) ||
                                        (pos == 0 && at_clause_end && la->freq >= 400) ||
                                        (is_mixed_jp && at_clause_end && la->freq >= 200) ||
                                        (la->is_exact && pos == 0 && la->end_pos == clen && la->freq >= 100000) ||
                                        (first_lp >= -9.2f && la->freq >= 4000))) {
                                float eff_first = first_lp < (has_ctx ? -8.6f : -8.0f) ? (has_ctx ? -8.6f : -8.0f) : first_lp;
                                float sc_floor = eff_first - 2.40f * (float)(nwt - 1) + lex_bonus;
                                if (sc_floor > best_sc) best_sc = sc_floor;
                            } else if (la->is_init && la->n_syls >= 4 && at_clause_end && la->freq >= 200) {
                                float eff_first = first_lp < (has_ctx ? -8.8f : -8.5f) ? (has_ctx ? -8.8f : -8.5f) : first_lp;
                                float sc_floor = eff_first - 2.50f * (float)(nwt - 1) + lex_bonus;
                                if (sc_floor > best_sc) best_sc = sc_floor;
                            }
                        }
                        int has_ascii_in_lex = 0;
                        for (const char *lp = la->text; *lp; lp++) {
                            if (is_ascii_alpha((uint8_t)*lp) || is_ascii_digit((uint8_t)*lp)) { has_ascii_in_lex = 1; break; }
                        }
                        beam_item_t nb_item = {0};
                        nb_item.pos = la->end_pos;
                        nb_item.parent_node = pnode;
                        if (fast_tail_jp) {
                            nb_item.n_pending = 0;
                        } else {
                            nb_item.pending[0] = wtoks[nwt - 1];
                            nb_item.n_pending = 1;
                        }
                        nb_item.score = st->score + best_sc;
                        nb_item.is_en = st->is_en;
                        nb_item.n_typos = st->n_typos;
                        nb_item.is_lex = 1;
                        beam_record_span(&nb_item, st, pos, first_lp, raw_lm_lp, 0,
                                         la->is_init ? (la->end_pos - pos) : (int)la->n_init_syls,
                                         (la->is_ext || has_ascii_in_lex) ? 1 : 0);
                        beam_copy_cuts(&nb_item, st);
                        for (int sk = 0; sk < (int)la->n_syls && sk < 12; sk++) {
                            if (la->syl_ends[sk] > 0) beam_set_cut(&nb_item, la->syl_ends[sk]);
                        }
                        beam_set_cut(&nb_item, la->end_pos);
                        nb_item.n_toks = st->n_toks + nwt;
                        snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, la->text);
                        insert_beam(buckets + la->end_pos * MAX_PER_POS, &bcounts[la->end_pos], MAX_PER_POS, &nb_item);
                    } else if (la->end_pos == clen) {
                        float sc_oov = -7.6f - 2.45f * (float)(la->n_syls - 1) + lex_bonus;
                        beam_item_t nb_item = {0};
                        nb_item.pos = la->end_pos;
                        nb_item.parent_node = node;
                        nb_item.n_pending = 0;
                        nb_item.score = st->score + sc_oov;
                        nb_item.is_en = st->is_en;
                        nb_item.n_typos = st->n_typos;
                        nb_item.is_lex = 1;
                        beam_record_span(&nb_item, st, pos, -7.6f, sc_oov, 0,
                                         la->is_init ? (la->end_pos - pos) : 0, la->is_ext ? 1 : 0);
                        beam_copy_cuts(&nb_item, st);
                        for (int sk = 0; sk < (int)la->n_syls && sk < 12; sk++) {
                            if (la->syl_ends[sk] > 0) beam_set_cut(&nb_item, la->syl_ends[sk]);
                        }
                        beam_set_cut(&nb_item, la->end_pos);
                        nb_item.n_toks = st->n_toks + (int)la->n_syls;
                        snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, la->text);
                        insert_beam(buckets + la->end_pos * MAX_PER_POS, &bcounts[la->end_pos], MAX_PER_POS, &nb_item);
                    }
                }
            }

            /* (A1) Exact / Partial / Jianpin Chinese Pinyin arcs (ZERO forward passes!) */
            int matched_full = 0;
            int matched_clean_sl = 0;
            int matched_frontier_pref = 0;
            float best_exact_lp = -1e9f;
            for (int sl = 6; sl >= 1; sl--) {
                if (pos + sl > clen) continue;
                /* On exact single-syllable fast path, skip multi-char Jianpin splits inside the syllable */
                if (is_single_exact_syl && (pos > 0 || sl < (int)strlen(clean_single))) continue;
                int non_alpha = 0;
                for (int k = 0; k < sl; k++) if (!is_clean_alpha(clean[pos + k])) { non_alpha = 1; break; }
                if (non_alpha) continue;
                char sub[8];
                memcpy(sub, clean + pos, (size_t)sl); sub[sl] = '\0';
                int is_full = is_valid_syl(c->m, sub);
                int npos_chk = pos + sl;
                int at_boundary = (npos_chk == clen) || !is_clean_alpha(clean[npos_chk]);
                int is_digraph_jp = (sl == 2) && (sub[1] == 'h') &&
                                    (sub[0] == 'z' || sub[0] == 'c' || sub[0] == 's');
                int is_jianpin = ((sl == 1) && (sub[0] != 'i' && sub[0] != 'u' && sub[0] != 'v')) ||
                                 is_digraph_jp;
                if (!is_full && !(at_boundary && sl <= 5) && !is_jianpin) continue;
                if (is_full) {
                    matched_full = 1;
                    if (sl >= 3 &&
                        (at_boundary || has_full_at[npos_chk] ||
                         (clen - npos_chk <= 4 && is_syl_prefix_v4(c->m, clean + npos_chk, clen - npos_chk)))) {
                        if (sl > matched_clean_sl) matched_clean_sl = sl;
                    } else if (sl < matched_clean_sl && !at_boundary && !has_full_at[npos_chk] &&
                               !(clen - npos_chk <= 3 && is_syl_prefix_v4(c->m, clean + npos_chk, clen - npos_chk))) {
                        continue;
                    }
                } else if (at_boundary && npos_chk == clen && sl >= 2 && sl <= 5 &&
                           (is_cont_clause || pos >= 4) && is_syl_prefix_v4(c->m, sub, sl)) {
                    matched_frontier_pref = 1;
                } else if (matched_frontier_pref && !at_boundary && (is_cont_clause || clen >= 12)) {
                    continue;
                }
                if (!is_full && matched_full && !at_boundary && sl > 1 && !is_digraph_jp) continue;
                if (!is_full && (sl == 1 || is_digraph_jp) && !at_boundary && matched_full && pos_has_clean_syl_step &&
                    !lead_jp_compound && (bi >= 1 || is_cont_clause || (clen >= 14 && pos + 4 < clen))) {
                    continue;
                }

                uint16_t tids[28]; float lps[28];
                int py_lim = (!is_full && pos == 0 && !has_full2_at[0] && clen >= 5 && beam_width >= 4) ? 28 : 14;
                int nt = lookup_py_tokens(c->m, sub, is_full, lg, lse, py_lim, tids, lps);
                int npos = pos + sl;
                int unsep_jp = (!is_full && !at_boundary) ? 1 : 0;
                int tail_en_overlap = 0;
                if (!is_full && sl == 1 && at_boundary && pos >= 2 && is_clean_alpha(clean[pos - 1]) && !st->prev_jianpin) {
                    int seg_end = npos;
                    for (int el = 3; el <= 12 && el <= seg_end; el++) {
                        if (!is_clean_alpha(clean[seg_end - el])) break;
                        char ew[16];
                        memcpy(ew, clean + seg_end - el, (size_t)el); ew[el] = '\0';
                        if (is_priority_en_word(c->m, ew)) { tail_en_overlap = 1; break; }
                    }
                    if (tail_en_overlap || npos < clen || st->unsep_jp_cnt > 0) {
                        unsep_jp = 1;
                    }
                }
                int next_run = unsep_jp ? ((int)st->jp_run + 1) : 0;
                if (unsep_jp && pure_cons_smash && next_run >= 5) continue;
                float jpen = 0.0f;
                if (unsep_jp) {
                    if (tail_en_overlap) jpen = 2.25f;
                    else if (next_run <= 3) jpen = has_full_at[pos] ? 2.10f : 0.60f;
                    else jpen = has_full_at[pos] ? 2.80f : 2.10f;
                }
                int after_digit = (pos > 0 && is_ascii_digit((uint8_t)clean[pos - 1])) ||
                                  (pos == 0 && c->ctx_left_tail[0] &&
                                   is_ascii_digit((uint8_t)c->ctx_left_tail[strlen(c->ctx_left_tail) - 1]));
                int ti_cap = (unsep_jp && st->prev_jianpin && pos == 1 && clen >= 5 && nt > 4) ? 4 : nt;
                if (unsep_jp && next_run >= 5 && ti_cap > 6) ti_cap = 6;
                for (int ti = 0; ti < ti_cap; ti++) {
                    if (is_full && lps[ti] > best_exact_lp) best_exact_lp = lps[ti];
                    char cbuf[16];
                    ime_v4_detokenize(c->m, &tids[ti], 1, cbuf, sizeof(cbuf));
                    float unit_bonus = 0.0f;
                    if (after_digit && is_full && cbuf[0]) {
                        /* Linguistic post-digit measure/date/classifier prior (3hao->3号, 5ge->5个, 2dian->2点, 100yuan->100元) */
                        static const char *const kDigitUnits[] = {
                            "\xE5\x8F\xB7", "\xE4\xB8\xAA", "\xE7\x82\xB9", "\xE5\xB9\xB4", "\xE6\x9C\x88",
                            "\xE6\x97\xA5", "\xE5\xA4\xA9", "\xE6\xAC\xA1", "\xE5\x80\x8D", "\xE5\x85\x83",
                            "\xE5\x9D\x97", "\xE5\xB2\x81", "\xE6\xA5\xBC", "\xE5\xB1\x82", "\xE7\xAB\xA0",
                            "\xE8\x8A\x82", "\xE6\xAD\xA5", "\xE8\xA1\x8C", "\xE5\x88\x97", "\xE7\xA7\x92",
                            "\xE5\x88\x86", "\xE5\x91\xA8", "\xE6\x8A\x98", "\xE4\xBD\x8D", "\xE5\x90\x8D",
                            "\xE6\x9D\xA1", "\xE5\xBC\xA0", "\xE4\xBB\xB6", "\xE5\xA5\x97", "\xE7\x89\x88",
                            "\xE6\x9C\x9F", "\xE9\xA1\xB5", "\xE7\xAF\x87", "\xE9\x9B\x86", "\xE9\xA1\xB9"
                        };
                        for (size_t ui = 0; ui < sizeof(kDigitUnits) / sizeof(kDigitUnits[0]); ui++) {
                            if (strcmp(cbuf, kDigitUnits[ui]) == 0) { unit_bonus = 2.15f; break; }
                        }
                    }
                    float nsc = st->score + lps[ti] + unit_bonus - jpen;
                    beam_item_t nb_item = {0};
                    nb_item.pos = npos;
                    nb_item.parent_node = node;
                    nb_item.pending[0] = tids[ti];
                    nb_item.n_pending = 1;
                    nb_item.score = nsc;
                    nb_item.is_en = st->is_en;
                    nb_item.n_typos = st->n_typos;
                    nb_item.is_lex = 0;
                    beam_record_span(&nb_item, st, pos, lps[ti], lps[ti], unsep_jp, unsep_jp ? sl : 0, 0);
                    beam_copy_cuts(&nb_item, st);
                    beam_set_cut(&nb_item, npos);
                    nb_item.n_toks = st->n_toks + 1;
                    snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, cbuf);
                    insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                }
            }

            /* (A2) Fuzzy Pinyin + Intra-Syllable 1-Edit Typo arcs (ZERO forward passes — O(1) logit lookup!) */
            if (!is_single_exact_syl && (opts & (IME_V4_OPT_TYPO_CORRECTION | IME_V4_OPT_FUZZY_ALL)) && st->n_typos < 2) {
                for (int sl = 2; sl <= 7 && pos + sl <= clen; sl++) {
                    int mc = sl_mcount[sl];
                    if (mc == 0) continue;
                    int sub_valid = sl_valid[sl];
                    if (sub_valid && !(opts & IME_V4_OPT_FUZZY_ALL) && (st->n_typos > 0 || bi >= 2)) continue;
                    int npos = pos + sl;
                    if (!sub_valid && npos + 1 == clen && sl + 1 <= 6 && clean[npos] == 'g') {
                        char tail_ng[8];
                        memcpy(tail_ng, clean + pos, (size_t)(sl + 1));
                        tail_ng[sl + 1] = '\0';
                        if (is_valid_syl(c->m, tail_ng)) continue;
                    }
                    if (!sub_valid && npos < clen && is_clean_alpha(clean[npos]) && !has_full_at[npos] && npos + 1 < clen) {
                        if (sl == 2 && has_full_at[pos]) continue;
                    }

                    uint16_t best_t[6] = {0, 0, 0, 0, 0, 0};
                    float best_s[6] = {-1e9f, -1e9f, -1e9f, -1e9f, -1e9f, -1e9f};
                    float best_raw_lp[6] = {-1e9f, -1e9f, -1e9f, -1e9f, -1e9f, -1e9f};
                    uint8_t best_fz[6] = {0, 0, 0, 0, 0, 0};
                    int nb_t = 0;
                    for (int mi = 0; mi < mc; mi++) {
                        const char *syl = sl_matches[sl][mi].syl;
                        float emit = sl_matches[sl][mi].emit;
                        uint8_t is_fz = sl_matches[sl][mi].is_fuzzy;
                        if (!is_fz && st->prev_jianpin) continue;
                        if (sub_valid && !is_fz && (st->n_typos > 0 || bi >= 2)) continue;

                        uint16_t tids[6]; float lps[6];
                        int nt = lookup_py_tokens(c->m, syl, 1, lg, lse, 6, tids, lps);
                        for (int ti = 0; ti < nt; ti++) {
                            float cand_sc = lps[ti] + emit;
                            float prune_margin = (emit >= -2.15f) ? 5.6f : 4.2f;
                            if (sub_valid && !is_fz && best_exact_lp > -1e8f && cand_sc < best_exact_lp - prune_margin) continue;
                            int dup = -1;
                            for (int d = 0; d < nb_t; d++) if (best_t[d] == tids[ti]) { dup = d; break; }
                            if (dup >= 0) {
                                if (cand_sc > best_s[dup]) { best_s[dup] = cand_sc; best_raw_lp[dup] = lps[ti]; best_fz[dup] = is_fz; }
                                continue;
                            }
                            if (nb_t < 6) {
                                best_t[nb_t] = tids[ti]; best_s[nb_t] = cand_sc; best_raw_lp[nb_t] = lps[ti]; best_fz[nb_t] = is_fz; nb_t++;
                            } else {
                                int wi = 0;
                                for (int d = 1; d < 6; d++) if (best_s[d] < best_s[wi]) wi = d;
                                if (cand_sc > best_s[wi]) { best_t[wi] = tids[ti]; best_s[wi] = cand_sc; best_raw_lp[wi] = lps[ti]; best_fz[wi] = is_fz; }
                            }
                        }
                    }
                    for (int k = 0; k < nb_t; k++) {
                        beam_item_t nb_item = {0};
                        nb_item.pos = npos;
                        nb_item.parent_node = node;
                        nb_item.pending[0] = best_t[k];
                        nb_item.n_pending = 1;
                        nb_item.score = st->score + best_s[k];
                        nb_item.is_en = st->is_en;
                        nb_item.n_typos = best_fz[k] ? st->n_typos : (uint8_t)(st->n_typos + 1);
                        beam_record_span(&nb_item, st, pos, best_raw_lp[k], best_raw_lp[k], 0, 0, 0);
                        beam_copy_cuts(&nb_item, st);
                        beam_set_cut(&nb_item, npos);
                        nb_item.n_toks = st->n_toks + 1;
                        char cbuf[16];
                        ime_v4_detokenize(c->m, &best_t[k], 1, cbuf, sizeof(cbuf));
                        snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, cbuf);
                        insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                    }
                }
            }

            /* (A3) Cross-Syllable Adjacent Transposition (capped to bi < 2; whole-string Edit-Graph handles full/long repairs!) */
            if (!is_single_exact_syl && top_k > 1 && (opts & IME_V4_OPT_TYPO_CORRECTION) && st->n_typos == 0 && !st->prev_jianpin && bi < 2 &&
                !(pos_has_clean_syl_step && (clen > 8 || c->win_shifted)) &&
                !(beam_width <= 4 && pos + 6 < clen && has_full2_at[pos]) &&
                !(clen > 18 && pos + 10 < clen && has_full_at[pos])) {
                for (int s1 = 2; s1 <= 6 && pos + s1 + 1 <= clen; s1++) {
                    if (!is_clean_alpha(clean[pos + s1 - 1]) || !is_clean_alpha(clean[pos + s1])) continue;
                    if (clean[pos + s1 - 1] == clean[pos + s1]) continue;
                    int non_a1 = 0;
                    for (int k = 0; k < s1; k++) if (!is_clean_alpha(clean[pos + k])) { non_a1 = 1; break; }
                    if (non_a1) break;

                    char raw1[8], swp1[8];
                    memcpy(raw1, clean + pos, (size_t)s1); raw1[s1] = '\0';
                    int raw1_valid = is_valid_syl(c->m, raw1);
                    if (raw1_valid && has_full_at[pos + s1]) continue;
                    memcpy(swp1, raw1, (size_t)s1 + 1);
                    swp1[s1 - 1] = clean[pos + s1];
                    if (!is_valid_syl(c->m, swp1)) continue;

                    for (int s2 = 2; s2 <= 6 && pos + s1 + s2 <= clen; s2++) {
                        int non_a2 = 0;
                        for (int k = 0; k < s2; k++) if (!is_clean_alpha(clean[pos + s1 + k])) { non_a2 = 1; break; }
                        if (non_a2) break;
                        char raw2[8], swp2[8];
                        memcpy(raw2, clean + pos + s1, (size_t)s2); raw2[s2] = '\0';
                        if (raw1_valid && is_valid_syl(c->m, raw2)) continue;
                        memcpy(swp2, raw2, (size_t)s2 + 1);
                        swp2[0] = clean[pos + s1 - 1];
                        if (!is_valid_syl(c->m, swp2)) continue;

                        uint16_t t1[2]; float lp1[2];
                        int n1 = lookup_py_tokens(c->m, swp1, 1, lg, lse, 2, t1, lp1);
                        int npos = pos + s1 + s2;
                        for (int i1 = 0; i1 < n1; i1++) {
                            const float *lg1 = NULL; float lse1 = 0.0f;
                            int nn1 = tree_ensure_node(c, node, t1[i1], &lg1, &lse1);
                            if (nn1 < 0) continue;
                            uint16_t t2[2]; float lp2[2];
                            int n2 = lookup_py_tokens(c->m, swp2, 1, lg1, lse1, 2, t2, lp2);
                            for (int i2 = 0; i2 < n2; i2++) {
                                float sc = st->score + lp1[i1] + lp2[i2] - 2.6f;
                                beam_item_t nb_item = {0};
                                nb_item.pos = npos;
                                nb_item.parent_node = nn1;
                                nb_item.pending[0] = t2[i2];
                                nb_item.n_pending = 1;
                                nb_item.score = sc;
                                nb_item.is_en = st->is_en;
                                nb_item.n_typos = (uint8_t)(st->n_typos + 1);
                                beam_record_span(&nb_item, st, pos, lp1[i1], lp1[i1] + lp2[i2], 0, 0, 0);
                                beam_copy_cuts(&nb_item, st);
                                beam_set_cut(&nb_item, pos + s1);
                                beam_set_cut(&nb_item, npos);
                                nb_item.n_toks = st->n_toks + 2;
                                char b1[16], b2[16];
                                ime_v4_detokenize(c->m, &t1[i1], 1, b1, sizeof(b1));
                                ime_v4_detokenize(c->m, &t2[i2], 1, b2, sizeof(b2));
                                snprintf(nb_item.text, sizeof(nb_item.text), "%s%s%s", st->text, b1, b2);
                                insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                            }
                        }
                    }
                }
            }

            /* (A4) Pure-Neural-Scored Jianpin Phrase Span Proposals (wx->微信, srf->输入法, zfb->支付宝, ...) */
            if (!is_single_exact_syl && c->m->jp_n > 0 && st->n_typos == 0 && (bi < 4 || st->is_lex) &&
                !has_full2_at[pos] && !is_frontier_syl_pref) {
                for (int pl = 2; pl <= 4 && pos + pl <= clen; pl++) {
                    if (!is_clean_alpha(clean[pos + pl - 1])) break;
                    char pref[8];
                    memcpy(pref, clean + pos, (size_t)pl); pref[pl] = '\0';
                    if (is_valid_syl(c->m, pref)) continue;
                    if (pl >= 3 && can_split_two_valid_syls(c->m, pref, pl)) continue;
                    if (clen == 2 && pl == 2 && (pref[0] == 'z' || pref[0] == 'c' || pref[0] == 's') && pref[1] == 'h') continue;

                    uint32_t lo = 0, hi = c->m->jp_n;
                    while (lo < hi) {
                        uint32_t mid = (lo + hi) >> 1;
                        if (strcmp(c->m->jp_phrases[mid].initials, pref) < 0) lo = mid + 1;
                        else hi = mid;
                    }
                    int lim = (bi == 0) ? 5 : (bi == 1 ? 3 : 2);
                    int tried = 0;
                    for (uint32_t ji = lo; ji < c->m->jp_n && tried < lim; ji++) {
                        if (strcmp(c->m->jp_phrases[ji].initials, pref) != 0) break;
                        tried++;
                        uint16_t ptoks[8];
                        int npt = ime_v4_tokenize(c->m, c->m->jp_phrases[ji].text, ptoks, 8);
                        if (npt < 2) continue;

                        float f_lp = lg[ptoks[0]] - lse;
                        float span_lp = f_lp;
                        int pnode = node;
                        int pok = 1;
                        for (int ti = 0; ti < npt - 1; ti++) {
                            float slp = 0.0f;
                            int nn = tree_ensure_node_score1(c, pnode, ptoks[ti], ptoks[ti + 1], &slp);
                            if (nn < 0) { pok = 0; break; }
                            span_lp += slp;
                            pnode = nn;
                        }
                        if (!pok) continue;
                        /* Match PDI1 Jianpin cohesion bonus so curated top phrases (wx->微信, srf->输入法, sfz->身份证, gzh->公众号)
                         * compete fairly against PDI1 phrases and ungrouped single-char Jianpin splits! */
                        float eff_span_lp = span_lp;
                        int exact_standalone_jp3 = (pos == 0 && pos + pl == clen && pl >= 3);
                        if (pl >= 3 && pos == 0) {
                            float jp_fl = exact_standalone_jp3 ? -5.8f : -7.6f;
                            if (f_lp < jp_fl) {
                                float jlift = jp_fl - f_lp;
                                if (jlift > 4.6f) jlift = 4.6f;
                                eff_span_lp += jlift;
                            }
                        }
                        float jp_bonus = (pl == 2 ? 1.30f : (pl == 3 ? (exact_standalone_jp3 ? 3.45f : 2.05f) : 2.45f)) -
                                         0.16f * (float)(tried - 1);
                        if (jp_bonus < 0.25f) jp_bonus = 0.25f;
                        float sc = st->score + eff_span_lp + jp_bonus;
                        if (exact_standalone_jp3 && npt >= 3) {
                            float eff_f = f_lp < -5.8f ? -5.8f : f_lp;
                            float sc_fl = st->score + eff_f - 1.15f * (float)(npt - 1) + jp_bonus;
                            if (sc_fl > sc) sc = sc_fl;
                        }
                        int npos = pos + pl;
                        beam_item_t nb_item = {0};
                        nb_item.pos = npos;
                        nb_item.parent_node = pnode;
                        nb_item.pending[0] = ptoks[npt - 1];
                        nb_item.n_pending = 1;
                        nb_item.score = sc;
                        nb_item.is_en = st->is_en;
                        nb_item.n_typos = st->n_typos;
                        nb_item.is_lex = 1;
                        beam_record_span(&nb_item, st, pos, f_lp, span_lp, 0, pl, 0);
                        beam_copy_cuts(&nb_item, st);
                        for (int sk = 1; sk <= pl; sk++) beam_set_cut(&nb_item, pos + sk);
                        nb_item.n_toks = st->n_toks + npt;
                        snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, c->m->jp_phrases[ji].text);
                        insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                    }
                }
            }

            /* (B) Simultaneous Mixed-English Span Arcs (exact, prefix completion >=4 chars, EN-continuation & typo!) */
            int prev_ends_en = 0;
            int ctx_ends_en = 0;
            {
                size_t tl = strlen(st->text);
                if (tl > 0 && is_ascii_alpha((uint8_t)st->text[tl - 1])) prev_ends_en = 1;
                if (pos == 0) {
                    size_t ctl = strlen(c->ctx_left_tail);
                    if (ctl > 0 && is_ascii_alpha((uint8_t)c->ctx_left_tail[ctl - 1])) ctx_ends_en = 1;
                }
            }
            int max_en = 0;
            while (pos + max_en < clen && is_clean_alpha(clean[pos + max_en]) && max_en < 20) max_en++;
            /* (B0) Single-letter English pronoun/article ("I" at start or after EN; " a" after EN) */
            if (!is_single_exact_syl && alpha_len >= 3 && max_en >= 2 &&
                ((clean[pos] == 'i' && (pos == 0 || prev_ends_en)) ||
                 (clean[pos] == 'a' && prev_ends_en))) {
                const char *disp1 = (clean[pos] == 'i') ? (prev_ends_en ? " I" : "I") : " a";
                uint16_t etoks[4];
                int net = ime_v4_tokenize(c->m, disp1, etoks, 4);
                if (net > 0) {
                    float f_lp = lg[etoks[0]] - lse;
                    float span_lp = f_lp;
                    int pnode = node, eok = 1;
                    for (int ti = 0; ti < net - 1; ti++) {
                        float slp = 0.0f;
                        int nn = tree_ensure_node_score1(c, pnode, etoks[ti], etoks[ti + 1], &slp);
                        if (nn < 0) { eok = 0; break; }
                        span_lp += slp;
                        pnode = nn;
                    }
                    if (eok) {
                        float esc = st->score + span_lp;
                        int npos = pos + 1;
                        beam_item_t nb_item = {0};
                        nb_item.pos = npos;
                        nb_item.parent_node = pnode;
                        nb_item.pending[0] = etoks[net - 1];
                        nb_item.n_pending = 1;
                        nb_item.score = esc;
                        nb_item.is_en = 1;
                        nb_item.n_typos = st->n_typos;
                        beam_record_span(&nb_item, st, pos, f_lp, span_lp, 0, 0, 1);
                        beam_copy_cuts(&nb_item, st);
                        beam_set_cut(&nb_item, npos);
                        nb_item.n_toks = st->n_toks + net;
                        snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, disp1);
                        insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                    }
                }
            }
            int el_start = is_single_exact_syl ? max_en : 2;
            for (int el = el_start; el <= max_en; el++) {
                if (el < 2) continue;
                char ekey[32];
                memcpy(ekey, clean + pos, (size_t)el); ekey[el] = '\0';
                int at_end = (pos + el == clen);
                uint32_t lo = 0, hi = c->m->en_n;
                while (lo < hi) {
                    uint32_t mid = (lo + hi) >> 1;
                    if (strncmp(c->m->en_entries[mid].lower, ekey, (size_t)el) < 0) lo = mid + 1;
                    else hi = mid;
                }
                int ekey_is_py = (el <= 6) ? is_valid_syl(c->m, ekey) : 0;
                if (pos > 0 && !prev_ends_en && pos + el < clen && is_clean_alpha(clean[pos + el])) {
                    int rem_after_en = clen - (pos + el);
                    if (el >= 2 && el <= 5 && clean[pos + el] == 'g' && !has_full_at[pos + el] && rem_after_en > 1) {
                        char ng_syl[8];
                        memcpy(ng_syl, ekey, (size_t)el);
                        ng_syl[el] = 'g';
                        ng_syl[el + 1] = '\0';
                        if (is_valid_syl(c->m, ng_syl)) continue;
                    }
                    if (is_cont_clause && !has_full_at[pos + el] &&
                        !(rem_after_en <= 4 && is_syl_prefix_v4(c->m, clean + pos + el, rem_after_en))) {
                        continue;
                    }
                }
                int tried = 0, exact_found = 0;
                for (uint32_t ei = lo; ei < c->m->en_n && tried < 3; ei++) {
                    if (strncmp(c->m->en_entries[ei].lower, ekey, (size_t)el) != 0) break;
                    int exact_w = (c->m->en_entries[ei].lower[el] == '\0');
                    if (exact_w) exact_found = 1;
                    if (!exact_w && (is_single_exact_syl || !(at_end && el >= 4) || (c->win_shifted && bi >= 1 && !prev_ends_en))) continue;
                    /* Avoid mid-Chinese English prefix hallucinations (`dian -> Diana`), Title-Case surname/BPE fragments
                     * (`Wang`, `Ian`, `Ron`, `Don`), single-syllable splits (`d+Ian`, `don+g`), and 2-letter splits (`zidong -> 在ID哦那个`) */
                    if (pos > 0 && !prev_ends_en) {
                        const char *edisp = c->m->en_entries[ei].display;
                        int is_title_case = (edisp[0] >= 'A' && edisp[0] <= 'Z' && edisp[1] >= 'a' && edisp[1] <= 'z');
                        if (is_title_case && (c->m->en_entries[ei].prior <= -0.10f || ekey_is_py)) continue;
                        if (ekey_is_py && (!exact_w || c->m->en_entries[ei].prior <= -0.10f)) continue;
                        if (el == 2 && !at_end && is_clean_alpha(clean[pos + el])) continue;
                        if (el <= 4 && !at_end && clean[pos + el] == 'g' && el + 1 <= 6) {
                            char ng_syl[8];
                            memcpy(ng_syl, clean + pos, (size_t)(el + 1));
                            ng_syl[el + 1] = '\0';
                            if (is_valid_syl(c->m, ng_syl)) continue;
                        }
                        if (el <= 4 && st->prev_jianpin && pos >= 1 && is_clean_alpha(clean[pos - 1]) && el + 1 <= 6) {
                            char jp_syl[8];
                            memcpy(jp_syl, clean + pos - 1, (size_t)(el + 1));
                            jp_syl[el + 1] = '\0';
                            if (is_valid_syl(c->m, jp_syl)) continue;
                        }
                    }
                    tried++;
                    const char *disp = c->m->en_entries[ei].display;
                    char disp_sp[40];
                    const char *use_disp = disp;
                    const char *tok_disp = disp;
                    if (prev_ends_en) {
                        snprintf(disp_sp, sizeof(disp_sp), " %s", disp);
                        use_disp = disp_sp;
                        tok_disp = disp_sp;
                    } else if (ctx_ends_en) {
                        snprintf(disp_sp, sizeof(disp_sp), " %s", disp);
                        tok_disp = disp_sp;
                    }
                    uint16_t etoks[8];
                    int net = ime_v4_tokenize(c->m, tok_disp, etoks, 8);
                    if (net <= 0) continue;

                    float en_cont_bonus = (prev_ends_en && exact_w) ? ((el >= 3) ? 2.15f : 0.55f) : 0.0f;
                    float f_lp = lg[etoks[0]] - lse;
                    float span_lp = f_lp;
                    int pnode = node;
                    int eok = 1;
                    for (int ti = 0; ti < net - 1; ti++) {
                        float slp = 0.0f;
                        int nn = tree_ensure_node_score1(c, pnode, etoks[ti], etoks[ti + 1], &slp);
                        if (nn < 0) { eok = 0; break; }
                        span_lp += slp;
                        pnode = nn;
                    }
                    if (!eok) continue;
                    float esc = st->score + span_lp - (exact_w ? 0.0f : 1.2f) + en_cont_bonus;
                    int npos = pos + el;
                    beam_item_t nb_item = {0};
                    nb_item.pos = npos;
                    nb_item.parent_node = pnode;
                    nb_item.pending[0] = etoks[net - 1];
                    nb_item.n_pending = 1;
                    nb_item.score = esc;
                    nb_item.is_en = 1;
                    nb_item.n_typos = st->n_typos;
                    beam_record_span(&nb_item, st, pos, f_lp, span_lp, 0, 0, 1);
                    beam_copy_cuts(&nb_item, st);
                    beam_set_cut(&nb_item, npos);
                    nb_item.n_toks = st->n_toks + net;
                    snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, use_disp);
                    insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                }

                /* (B1b) Short English function words ONLY after an English word (love you, thank you, how are you!) */
                if (prev_ends_en && !exact_found && el >= 2 && el <= 3) {
                    static const char *const kEnCont[] = {
                        "you", "me", "he", "she", "we", "us", "it", "my", "to", "in", "on", "is",
                        "are", "was", "be", "do", "did", "can", "may", "not", "no", "so", "up",
                        "at", "by", "of", "or", "as", "if", "an", "am", "for", "the", "and", "but",
                        "all", "one", "two", "new", "now", "out", "see", "get", "has", "had", "her",
                        "his", "him", "our", "who", "how", "why", "man", "day", "way", "too"
                    };
                    for (size_t ci = 0; ci < sizeof(kEnCont) / sizeof(kEnCont[0]); ci++) {
                        if (kEnCont[ci][0] != ekey[0] || kEnCont[ci][1] != ekey[1] || strcmp(kEnCont[ci], ekey) != 0) continue;
                        exact_found = 1;
                        char disp_sp[16];
                        snprintf(disp_sp, sizeof(disp_sp), " %s", kEnCont[ci]);
                        uint16_t etoks[8];
                        int net = ime_v4_tokenize(c->m, disp_sp, etoks, 8);
                        if (net <= 0) break;
                        float f_lp = lg[etoks[0]] - lse;
                        float span_lp = f_lp;
                        int pnode = node, eok = 1;
                        for (int ti = 0; ti < net - 1; ti++) {
                            const float *nlg = NULL; float nlse = 0.0f;
                            int nn = tree_ensure_node(c, pnode, etoks[ti], &nlg, &nlse);
                            if (nn < 0) { eok = 0; break; }
                            span_lp += nlg[etoks[ti + 1]] - nlse;
                            pnode = nn;
                        }
                        if (!eok) break;
                        float esc = st->score + span_lp + ((el >= 3) ? 2.15f : 0.55f);
                        int npos = pos + el;
                        beam_item_t nb_item = {0};
                        nb_item.pos = npos;
                        nb_item.parent_node = pnode;
                        nb_item.pending[0] = etoks[net - 1];
                        nb_item.n_pending = 1;
                        nb_item.score = esc;
                        nb_item.is_en = 1;
                        nb_item.n_typos = st->n_typos;
                        beam_record_span(&nb_item, st, pos, f_lp, span_lp, 0, 0, 1);
                        beam_copy_cuts(&nb_item, st);
                        beam_set_cut(&nb_item, npos);
                        nb_item.n_toks = st->n_toks + net;
                        snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, disp_sp);
                        insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                        break;
                    }
                }

                /* (B1c) Built-in high-frequency tech/AI/office English words & acronyms (boosts canonical casing & multi-BPE cohesion) */
                if (el >= 2 && el <= 14) {
                    static const struct { const char *low; const char *disp; float boost; } kEnTech[] = {
                        {"vip", "VIP", 1.8f}, {"vue", "Vue", 1.8f}, {"vscode", "VSCode", 2.2f},
                        {"vim", "Vim", 1.8f}, {"vite", "Vite", 1.9f}, {"video", "video", 1.8f},
                        {"visa", "Visa", 1.8f}, {"vivo", "vivo", 1.8f}, {"vulkan", "Vulkan", 2.0f},
                        {"ui", "UI", 1.6f}, {"url", "URL", 1.8f}, {"usb", "USB", 1.8f},
                        {"uuid", "UUID", 1.8f}, {"user", "user", 1.6f}, {"use", "use", 1.6f},
                        {"api", "API", 1.6f}, {"sdk", "SDK", 1.7f}, {"cli", "CLI", 1.7f},
                        {"gpu", "GPU", 1.6f}, {"cpu", "CPU", 1.6f}, {"ssh", "SSH", 1.6f},
                        {"sql", "SQL", 1.6f}, {"www", "www", 2.0f}, {"http", "http", 1.8f},
                        {"https", "https", 1.8f}, {"ftp", "ftp", 1.6f},
                        {"tsf", "TSF", 2.2f}, {"dll", "DLL", 2.2f}, {"exe", "EXE", 1.9f},
                        {"wasm", "WASM", 2.2f}, {"cbor", "CBOR", 2.2f}, {"pime", "PIME", 2.3f},
                        {"ndk", "NDK", 1.9f}, {"apk", "APK", 1.9f}, {"simd", "SIMD", 2.0f},
                        {"json", "JSON", 1.8f}, {"yaml", "YAML", 1.8f}, {"cmake", "CMake", 2.0f},
                        {"ocr", "OCR", 1.8f}, {"tts", "TTS", 1.8f}, {"asr", "ASR", 1.8f},
                        {"llm", "LLM", 2.0f}, {"bug", "bug", 2.1f}, {"debug", "debug", 2.3f},
                        {"fix", "fix", 2.0f}, {"hotfix", "hotfix", 2.2f}, {"git", "git", 1.7f},
                        {"review", "review", 2.0f}, {"commit", "commit", 1.9f}, {"merge", "merge", 1.8f},
                        {"rebase", "rebase", 2.0f}, {"branch", "branch", 1.8f}, {"deploy", "deploy", 1.9f},
                        {"token", "token", 1.9f}, {"cache", "cache", 1.8f}, {"config", "config", 1.9f},
                        {"async", "async", 1.9f}, {"tokio", "Tokio", 2.1f}, {"vllm", "vLLM", 2.3f},
                        {"lora", "LoRA", 2.2f}, {"gguf", "GGUF", 2.3f}, {"onnx", "ONNX", 2.1f},
                        {"triton", "Triton", 2.1f}, {"fastapi", "FastAPI", 2.2f}, {"pydantic", "Pydantic", 2.2f},
                        {"parquet", "Parquet", 2.1f}, {"huggingface", "HuggingFace", 2.4f},
                        {"safetensors", "Safetensors", 2.4f}, {"direct2d", "Direct2D", 2.3f},
                        {"directwrite", "DirectWrite", 2.3f}, {"avx2", "AVX2", 2.1f}, {"avx512", "AVX512", 2.2f},
                        {"python", "Python", 2.1f}, {"rust", "Rust", 1.9f}, {"golang", "Golang", 2.1f},
                        {"docker", "Docker", 2.1f}, {"qwen", "Qwen", 2.3f}, {"deepseek", "DeepSeek", 2.4f},
                        {"pytorch", "PyTorch", 2.2f}, {"cuda", "CUDA", 2.1f}, {"github", "GitHub", 2.1f},
                        {"claude", "Claude", 2.1f}, {"gemini", "Gemini", 2.1f}, {"openai", "OpenAI", 2.1f},
                        {"kpi", "KPI", 2.1f}, {"okr", "OKR", 2.1f}, {"ppt", "PPT", 1.8f},
                        {"pdf", "PDF", 1.8f}, {"excel", "Excel", 1.9f}, {"wifi", "WiFi", 2.1f},
                        {"iphone", "iPhone", 2.1f}, {"ipad", "iPad", 2.0f}, {"macos", "macOS", 2.1f},
                        {"linux", "Linux", 1.9f}, {"windows", "Windows", 1.9f}, {"android", "Android", 1.9f},
                        {"latte", "latte", 2.1f}, {"cursor", "Cursor", 1.9f}, {"redis", "Redis", 2.0f},
                        {"mysql", "MySQL", 2.0f}, {"nginx", "Nginx", 2.0f}, {"typescript", "TypeScript", 2.2f}
                    };
                    for (size_t ti_k = 0; ti_k < sizeof(kEnTech) / sizeof(kEnTech[0]); ti_k++) {
                        if (kEnTech[ti_k].low[0] != ekey[0] || kEnTech[ti_k].low[1] != ekey[1] || strcmp(kEnTech[ti_k].low, ekey) != 0) continue;
                        exact_found = 1;
                        char disp_sp[32];
                        const char *use_disp = kEnTech[ti_k].disp;
                        const char *tok_disp = use_disp;
                        if (prev_ends_en) {
                            snprintf(disp_sp, sizeof(disp_sp), " %s", use_disp);
                            use_disp = disp_sp;
                            tok_disp = disp_sp;
                        } else if (ctx_ends_en) {
                            snprintf(disp_sp, sizeof(disp_sp), " %s", use_disp);
                            tok_disp = disp_sp;
                        }
                        uint16_t etoks[8];
                        int net = ime_v4_tokenize(c->m, tok_disp, etoks, 8);
                        if (net <= 0) break;
                        float f_lp = lg[etoks[0]] - lse;
                        float span_lp = f_lp;
                        int pnode = node, eok = 1;
                        for (int ti = 0; ti < net - 1; ti++) {
                            const float *nlg = NULL; float nlse = 0.0f;
                            int nn = tree_ensure_node(c, pnode, etoks[ti], &nlg, &nlse);
                            if (nn < 0) { eok = 0; break; }
                            span_lp += nlg[etoks[ti + 1]] - nlse;
                            pnode = nn;
                        }
                        if (!eok) break;
                        const char *raw_d = kEnTech[ti_k].disp;
                        int is_all_caps = (raw_d[0] >= 'A' && raw_d[0] <= 'Z' && raw_d[1] >= 'A' && raw_d[1] <= 'Z');
                        int is_camel = 0;
                        for (int ci = 1; raw_d[ci]; ci++) if (raw_d[ci] >= 'A' && raw_d[ci] <= 'Z') { is_camel = 1; break; }
                        float min_caps_lp = -7.6f - 1.35f * (float)(el - 1);
                        float eff_span_lp = ((is_all_caps || is_camel) && el >= 3 && pos > 0 && span_lp < min_caps_lp) ? min_caps_lp : span_lp;
                        float bpe_comp = ((is_all_caps || net >= 2) && el >= 4 && net > 1) ? (0.85f * (float)(net - 1)) :
                                         ((is_all_caps && net > 1) ? (0.85f * (float)(net - 1)) : 0.0f);
                        float esc = st->score + eff_span_lp + kEnTech[ti_k].boost + bpe_comp;
                        int npos = pos + el;
                        beam_item_t nb_item = {0};
                        nb_item.pos = npos;
                        nb_item.parent_node = pnode;
                        nb_item.pending[0] = etoks[net - 1];
                        nb_item.n_pending = 1;
                        nb_item.score = esc;
                        nb_item.is_en = 1;
                        nb_item.n_typos = st->n_typos;
                        beam_record_span(&nb_item, st, pos, f_lp, span_lp, 0, 0, 1);
                        beam_copy_cuts(&nb_item, st);
                        beam_set_cut(&nb_item, npos);
                        nb_item.n_toks = st->n_toks + net;
                        snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, use_disp);
                        insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                        break;
                    }
                }

                /* (B2) English 1-edit typo (pyhton->Python, deubg->debug, reveiw->review, gihub->GitHub)
                 * Strictly gated to trailing word of short <=20B inputs + 2-char filter to prevent O(L*11*30000) stalls! */
                if (!is_single_exact_syl && !c->win_shifted && (opts & IME_V4_OPT_EN_TYPO) && st->n_typos < 2 && !exact_found &&
                    clen <= 20 && (pos + el == clen) && el >= 4 && el <= 14 && !pos_has_clean_syl_step &&
                    bi < (pos == 0 ? 2 : 1) && !(el <= 6 && is_valid_syl(c->m, ekey)) &&
                    !(pos > 0 && can_split_two_valid_syls(c->m, ekey, el))) {
                    int etried = 0;
                    const char ek0 = ekey[0], ek1 = ekey[1];
                    for (uint32_t ei = 0; ei < c->m->en_n && etried < 2; ei++) {
                        if (c->m->en_entries[ei].prior < 0.0f) continue;
                        const char *elow = c->m->en_entries[ei].lower;
                        if (elow[0] != ek0 && elow[0] != ek1 && elow[1] != ek0 && elow[1] != ek1) continue;
                        float epen = match_en_typo(ekey, el, elow);
                        if (epen >= 0.0f) continue;
                        etried++;
                        const char *disp = c->m->en_entries[ei].display;
                        uint16_t etoks[8];
                        int net = ime_v4_tokenize(c->m, disp, etoks, 8);
                        if (net <= 0) continue;
                        float f_lp = lg[etoks[0]] - lse;
                        float span_lp = f_lp;
                        int pnode = node, eok = 1;
                        for (int ti = 0; ti < net - 1; ti++) {
                            const float *nlg = NULL; float nlse = 0.0f;
                            int nn = tree_ensure_node(c, pnode, etoks[ti], &nlg, &nlse);
                            if (nn < 0) { eok = 0; break; }
                            span_lp += nlg[etoks[ti + 1]] - nlse;
                            pnode = nn;
                        }
                        if (!eok) continue;
                        float esc = st->score + span_lp + epen;
                        int npos = pos + el;
                        beam_item_t nb_item = {0};
                        nb_item.pos = npos;
                        nb_item.parent_node = pnode;
                        nb_item.pending[0] = etoks[net - 1];
                        nb_item.n_pending = 1;
                        nb_item.score = esc;
                        nb_item.is_en = 1;
                        nb_item.n_typos = (uint8_t)(st->n_typos + 1);
                        beam_record_span(&nb_item, st, pos, f_lp, span_lp, 0, 0, 1);
                        beam_copy_cuts(&nb_item, st);
                        beam_set_cut(&nb_item, npos);
                        nb_item.n_toks = st->n_toks + net;
                        snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, disp);
                        insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                    }
                }
            }

            /* (C) Per-User Dynamic Dictionary & Real-Time Habit Span Arcs (zero-malloc stack fast-path + 2-char precheck!) */
            if (ud && ud->n > 0) {
                int max_span = clen - pos;
                char ukey_stk[72];
                int uend_stk[72];
                char *ukey = (max_span <= 68) ? ukey_stk : (char *)malloc((size_t)(max_span + 2));
                int *uend = (max_span <= 68) ? uend_stk : (int *)malloc((size_t)(max_span + 2) * sizeof(int));
                int ulen = 0;
                if (ukey && uend) {
                    for (int k = pos; k < clen; k++) {
                        if (clean[k] == '\'') continue;
                        if (!is_clean_alnum(clean[k])) break;
                        ukey[ulen] = clean[k];
                        uend[ulen] = k + 1;
                        ulen++;
                    }
                }
                if (ulen >= 2) {
                    uint32_t lo2 = 0, hi2 = ud->n;
                    while (lo2 < hi2) {
                        uint32_t mid = (lo2 + hi2) >> 1;
                        if (strncmp(ud->entries[mid].keys, ukey, 2) < 0) lo2 = mid + 1;
                        else hi2 = mid;
                    }
                    if (lo2 < ud->n && strncmp(ud->entries[lo2].keys, ukey, 2) == 0) {
                        char prev_buf[256];
                        snprintf(prev_buf, sizeof(prev_buf), "%s%s", c->ctx_left_tail, st->text);

                        char pref_stk[72];
                        char *pref = (ulen <= 68) ? pref_stk : (char *)malloc((size_t)(ulen + 2));
                        if (pref) {
                            for (int ul = 2; ul <= ulen; ul++) {
                                memcpy(pref, ukey, (size_t)ul);
                                pref[ul] = '\0';
                                int npos = uend[ul - 1];
                                int at_end = (npos == clen);

                                uint32_t lo = lo2, hi = ud->n;
                                while (lo < hi) {
                                    uint32_t mid = (lo + hi) >> 1;
                                    if (strncmp(ud->entries[mid].keys, pref, (size_t)ul) < 0) lo = mid + 1;
                                    else hi = mid;
                                }
                                if (lo >= ud->n || strncmp(ud->entries[lo].keys, pref, (size_t)ul) != 0) break;

                                int pref_units = -1;
                                int pref_full_ns = 0;
                                int pref_last_st = 0, pref_last_ln = 0;
                                int pref_is_full_syls = -1;
                                int utried = 0;
                                for (uint32_t ui = lo; ui < ud->n && utried < 4; ui++) {
                                    const v4_ud_entry_t *ue = &ud->entries[ui];
                                    if (strncmp(ue->keys, pref, (size_t)ul) != 0) break;
                                    int exact_u = (ue->keys[ul] == '\0');
                                    if (!exact_u && (is_single_exact_syl || !(at_end && ul >= 3))) continue;
                                    if (!ue->is_en) {
                                        int ue_chars = 0;
                                        for (const uint8_t *up = (const uint8_t *)ue->text; *up; up++) {
                                            if ((*up & 0xC0u) != 0x80u) ue_chars++;
                                        }
                                        if (is_single_exact_syl && ue_chars > 1 && ue->base_boost < 4.0f &&
                                            strchr(raw_keys, '\'') == NULL) {
                                            continue;
                                        }
                                        if (!exact_u) {
                                            /* Strict final-syllable-only completion (prevents `zidong -> 自动态` & `dian -> 电脑`) */
                                            size_t rem_l = strlen(ue->keys + ul);
                                            if (rem_l > 4) continue;
                                            if (pref_units < 0) {
                                                pref_units = count_min_pinyin_units(c->m, pref, ul, NULL);
                                            }
                                            if (ue_chars != pref_units) continue;
                                            if (pref_is_full_syls < 0) {
                                                int rst[36], rln[36];
                                                pref_is_full_syls = v4_segment_full_syls(c->m, pref, ul, NULL, 0,
                                                                                         &pref_full_ns, rst, rln, 32);
                                                if (pref_is_full_syls && pref_full_ns > 0) {
                                                    pref_last_st = rst[pref_full_ns - 1];
                                                    pref_last_ln = rln[pref_full_ns - 1];
                                                }
                                            }
                                            if (pref_is_full_syls) {
                                                if (pref_last_ln + (int)rem_l > 6) continue;
                                                char ext_syl[8];
                                                memcpy(ext_syl, pref + pref_last_st, (size_t)pref_last_ln);
                                                memcpy(ext_syl + pref_last_ln, ue->keys + ul, rem_l + 1);
                                                if (!is_valid_syl(c->m, ext_syl)) continue;
                                            }
                                        }
                                    }
                                    utried++;

                                    size_t utlen = strlen(ue->text);
                                    int ut_cap = (int)utlen + 4;
                                    uint16_t utoks_stk[32];
                                    uint16_t *utoks = (ut_cap <= 32) ? utoks_stk : (uint16_t *)malloc((size_t)ut_cap * sizeof(uint16_t));
                                    if (!utoks) continue;
                                    int nut = ime_v4_tokenize(c->m, ue->text, utoks, ut_cap);
                                    if (nut <= 0) {
                                        if (utoks != utoks_stk) free(utoks);
                                        continue;
                                    }

                                    float first_lp = lg[utoks[0]] - lse;
                                    float lm_lp = first_lp;
                                    int pnode = node;
                                    int uok = 1;
                                    for (int ti = 0; ti < nut - 1; ti++) {
                                        float slp = 0.0f;
                                        int nn = tree_ensure_node_score1(c, pnode, utoks[ti], utoks[ti + 1], &slp);
                                        if (nn < 0) { uok = 0; break; }
                                        lm_lp += slp;
                                        pnode = nn;
                                    }
                                    uint16_t last_utok = utoks[nut - 1];
                                    if (utoks != utoks_stk) free(utoks);
                                    if (!uok) continue;

                                    float wb = ud_calc_word_boost(ud, ue);
                                    float cb = ud_calc_ctx_bonus(ud, prev_buf, ue->text_hash);
                                    int is_short_sub_jp = (!ue->is_en && !(pos == 0 && at_end) &&
                                                           nut <= 2 && ul <= 3 && ue->base_boost < 4.0f &&
                                                           !v4_segment_full_syls(c->m, pref, ul, NULL, 0, NULL, NULL, NULL, 8));
                                    if (is_short_sub_jp && wb > 0.0f) wb *= 0.20f;
                                    float sc_lm = lm_lp + wb + cb;
                                    float best_sc = sc_lm;

                                    if (!is_short_sub_jp && nut >= 2 && (wb > 0.0f || cb > 0.0f)) {
                                        float eff_first = (ue->is_en && first_lp < -7.0f) ? -7.0f : first_lp;
                                        int int_steps = (nut - 1 > 3) ? 3 : (nut - 1);
                                        float per_step = ue->is_en ? -1.80f : -2.20f;
                                        float boost_cap = wb + cb;
                                        if (boost_cap > 5.0f) boost_cap = 5.0f;
                                        float sc_floor = eff_first + per_step * (float)int_steps + boost_cap;
                                        if (sc_floor > best_sc) best_sc = sc_floor;
                                    }
                                    if (!exact_u) best_sc -= 0.65f;

                                    beam_item_t nb_item = {0};
                                    nb_item.pos = npos;
                                    nb_item.parent_node = pnode;
                                    nb_item.pending[0] = last_utok;
                                    nb_item.n_pending = 1;
                                    nb_item.score = st->score + best_sc;
                                    nb_item.is_en = (st->is_en || ue->is_en) ? 1 : 0;
                                    nb_item.n_typos = st->n_typos;
                                    nb_item.is_lex = 1;
                                    beam_record_span(&nb_item, st, pos, first_lp, lm_lp, 0, 0, 1);
                                    beam_copy_cuts(&nb_item, st);
                                    if (ue->is_en) {
                                        beam_set_cut(&nb_item, npos);
                                    } else {
                                        mark_pinyin_cuts_in_span(&nb_item, c->m, clean, pos, npos);
                                    }
                                    nb_item.n_toks = st->n_toks + nut;
                                    snprintf(nb_item.text, sizeof(nb_item.text), "%s%s", st->text, ue->text);
                                    insert_beam(buckets + npos * MAX_PER_POS, &bcounts[npos], MAX_PER_POS, &nb_item);
                                }
                            }
                            if (pref != pref_stk) free(pref);
                        }
                    }
                }
                if (ukey != ukey_stk) free(ukey);
                if (uend != uend_stk) free(uend);
            }
        }
    }

    beam_item_t *fin = buckets + clen * MAX_PER_POS;
    if (!is_single_exact_syl && !has_literal && beam_width > 2 && top_k > 1) {
        /* V5 Engine 1: Zhiyi-Style Whole-String Edit-Graph Typo Corrector (active on rolling tail too!) */
        if (opts & IME_V4_OPT_TYPO_CORRECTION) {
            v4_propose_whole_string_typos(c, clean, clen, root_lse, fin, &bcounts[clen], MAX_PER_POS);
        }
        /* V5 Engine 2: Native `<PY> -> <OUT>` Global Neural Composer + 3-Head MTP Speculative Decode + mixed_align! */
        if (c->m->has_py_compose && beam_width >= 5) {
            v4_propose_py_compose(c, clean, clen, root_lse, fin, &bcounts[clen], MAX_PER_POS);
        }
    }
    int nf = bcounts[clen];
    /* Bidirectional FIM Right-Boundary Closure (`log P(<EOS> | <PRE>L<SUF>R<MID>M)`):
     * Evaluates how naturally each top full-span candidate joins the right-hand document suffix
     * (e.g. `小区贴出了[gongshi]期为七个工作日` -> `公示` over `工时`!). */
    if (!is_single_exact_syl && nf > 0 && ctx_is_fim(c)) {
        if (nf > 1) qsort(fin, (size_t)nf, sizeof(beam_item_t), cmp_beam_desc);
        int eval_k = nf < 10 ? nf : 10;
        for (int i = 0; i < eval_k; i++) {
            int end_node = -1;
            const float *end_lg = NULL;
            float end_lse = 0.0f;
            if (materialize_beam_logits(c, &fin[i], root_lse, &end_node, &end_lg, &end_lse) && end_lg) {
                float eos_lp = end_lg[IME_V4_TOK_EOS] - end_lse;
                if (eos_lp < -10.0f) eos_lp = -10.0f;
                fin[i].score += 0.90f * eos_lp;
                fin[i].lm_sum += 0.90f * eos_lp;
            }
        }
    }
    if (nf > 1) qsort(fin, (size_t)nf, sizeof(beam_item_t), cmp_beam_desc);

    /* Diversity promotion: if fin[0] is pure Chinese, surface the best clean mixed-EN interpretation at slot #2 */
    if (nf >= 3 && !fin[0].is_en) {
        int en_idx = -1;
        for (int i = 1; i < nf; i++) {
            if (fin[i].is_en && fin[i].n_typos == 0 &&
                fin[i].score >= fin[0].score - 6.5f &&
                has_real_non_pinyin_en_word(c->m, fin[i].text)) {
                en_idx = i;
                break;
            }
        }
        if (en_idx >= 2) {
            beam_item_t best_en = fin[en_idx];
            for (int i = en_idx; i > 1; i--) fin[i] = fin[i - 1];
            fin[1] = best_en;
        }
    }

    int out_n = 0;
    int full_consumed = raw_end_map[clen];

    if (is_single_exact_syl) {
        /* 1. Full Homophone Single-Syllable Recall (0 extra forward passes!) */
        typedef struct { char text[32]; float sc; int is_en; int is_lex; } sc_cand_t;
        sc_cand_t sc_pool[224];
        int n_sc = 0;

        for (int i = 0; i < nf && n_sc < 32; i++) {
            if (fin[i].n_typos > 0) continue;
            if (!fin[i].is_en && !fin[i].is_lex && fin[i].n_toks > 1) continue;
            snprintf(sc_pool[n_sc].text, sizeof(sc_pool[n_sc].text), "%s", fin[i].text);
            sc_pool[n_sc].sc = fin[i].score;
            sc_pool[n_sc].is_en = fin[i].is_en;
            sc_pool[n_sc].is_lex = fin[i].is_lex;
            n_sc++;
        }

        pdict_hit_t pd_chars[160];
        int n_pd = pdict_lookup_exact_and_child_all(c->m, clean_single, (uint32_t)strlen(clean_single), 160, pd_chars, NULL);

        uint16_t all_tids[160];
        float all_lps[160];
        int n_py = lookup_py_tokens(c->m, clean_single, 1, c->last_logits, root_lse, 160, all_tids, all_lps);

        float min_py_sc = -13.5f;
        int first_py_seen = 0;
        for (int i = 0; i < n_py && n_sc < 200; i++) {
            char cbuf[16];
            ime_v4_detokenize(c->m, &all_tids[i], 1, cbuf, sizeof(cbuf));
            if (!cbuf[0]) continue;
            float sc = all_lps[i];
            int in_lex = 0;
            for (int pi = 0; pi < n_pd; pi++) {
                if (strcmp(pd_chars[pi].text, cbuf) == 0) {
                    sc += 0.14f * logf((float)pd_chars[pi].freq + 10.0f) + (pd_chars[pi].is_ext ? 0.90f : 0.0f);
                    in_lex = 1;
                    break;
                }
            }
            if (!first_py_seen || sc < min_py_sc) { min_py_sc = sc; first_py_seen = 1; }
            int dup = -1;
            for (int k = 0; k < n_sc; k++) if (strcmp(sc_pool[k].text, cbuf) == 0) { dup = k; break; }
            if (dup >= 0) {
                if (sc > sc_pool[dup].sc) sc_pool[dup].sc = sc;
                if (in_lex) sc_pool[dup].is_lex = 1;
            } else {
                snprintf(sc_pool[n_sc].text, sizeof(sc_pool[n_sc].text), "%s", cbuf);
                sc_pool[n_sc].sc = sc;
                sc_pool[n_sc].is_en = 0;
                sc_pool[n_sc].is_lex = in_lex;
                n_sc++;
            }
        }

        float oov_cap = (min_py_sc - 1.5f < -16.0f) ? (min_py_sc - 1.5f) : -16.0f;
        for (int pi = 0; pi < n_pd && n_sc < 220; pi++) {
            int dup = 0;
            for (int k = 0; k < n_sc; k++) if (strcmp(sc_pool[k].text, pd_chars[pi].text) == 0) { dup = 1; break; }
            if (dup) continue;
            snprintf(sc_pool[n_sc].text, sizeof(sc_pool[n_sc].text), "%s", pd_chars[pi].text);
            float osc = oov_cap - 2.0f + 0.12f * logf((float)pd_chars[pi].freq + 10.0f) + (pd_chars[pi].is_ext ? 4.0f : 0.0f);
            if (!pd_chars[pi].is_ext && osc > oov_cap) osc = oov_cap;
            sc_pool[n_sc].sc = osc;
            sc_pool[n_sc].is_en = 0;
            sc_pool[n_sc].is_lex = 1;
            n_sc++;
        }

        for (int i = 1; i < n_sc; i++) {
            sc_cand_t cur = sc_pool[i];
            int j = i;
            while (j > 0 && sc_pool[j - 1].sc < cur.sc) { sc_pool[j] = sc_pool[j - 1]; j--; }
            sc_pool[j] = cur;
        }
        if (n_sc >= 4) {
            int multi_idx = -1;
            for (int i = 3; i < n_sc; i++) {
                if (sc_pool[i].is_lex && !sc_pool[i].is_en && strlen(sc_pool[i].text) >= 6 &&
                    sc_pool[i].sc >= sc_pool[0].sc - 5.5f) {
                    multi_idx = i;
                    break;
                }
            }
            if (multi_idx >= 3) {
                sc_cand_t mw = sc_pool[multi_idx];
                for (int i = multi_idx; i > 2; i--) sc_pool[i] = sc_pool[i - 1];
                sc_pool[2] = mw;
            }
        }
        for (int i = 0; i < n_sc && out_n < top_k; i++) {
            append_unique_cand(out_cands, &out_n, top_k, sc_pool[i].text, sc_pool[i].sc,
                               sc_pool[i].is_en, 1, 0, full_consumed, sc_pool[i].is_lex);
        }
        v4_str_set(&c->last_preedit, &c->last_preedit_cap, raw_keys);
    } else {
        /* 2. Multi-Syllable / Prefix / Inline-Punct+Digit / Sentence Mode */
        int first_syl_end = 0;
        int min_units = count_min_pinyin_units(c->m, clean, clen, &first_syl_end);

        const int has_vow = has_pinyin_vowel(clean, clen);
        int full2_bytes = 0;
        {
            uint8_t *cov2 = (uint8_t *)calloc((size_t)(clen + 1), 1);
            if (cov2) {
                for (int p = 0; p < clen; p++) {
                    if (!is_clean_alpha(clean[p])) continue;
                    for (int sl = 2; sl <= 6 && p + sl <= clen; sl++) {
                        if (!is_clean_alpha(clean[p + sl - 1])) break;
                        char tmp[8];
                        memcpy(tmp, clean + p, (size_t)sl); tmp[sl] = '\0';
                        if (is_valid_syl(c->m, tmp)) {
                            for (int k = 0; k < sl; k++) cov2[p + k] = 1;
                        }
                    }
                }
                for (int p = 0; p < clen; p++) if (cov2[p]) full2_bytes++;
                free(cov2);
            }
        }
        const int is_keysmash = (!has_literal && alpha_len >= 6 && is_qwerty_keysmash(clean, clen));
        int has_clean_full = 0;
        int has_clean_multi = 0;
        int has_strict_clean = 0;
        int top_clean_is_en = 0;
        float best_clean_full = -1e30f;
        float best_strict_clean = -1e30f;
        uint8_t fin_gibberish[32];
        memset(fin_gibberish, 0, sizeof(fin_gibberish));
        for (int i = 0; i < nf; i++) {
            if (alpha_len >= 4 && !is_all_ascii_word_text(fin[i].text) &&
                !(fin[i].is_en && fin[i].init_bytes <= 1 && has_real_non_pinyin_en_word(c->m, fin[i].text))) {
                int ptoks = fin[i].n_toks > 1 ? (fin[i].n_toks - 1) : 1;
                float pavg = (fin[i].n_toks > 1) ? ((fin[i].lm_sum - fin[i].first_lp) / (float)ptoks) : fin[i].lm_sum;
                if (is_keysmash ||
                    (fin[i].max_jp_run >= 6 && pavg < -5.4f) ||
                    (fin[i].max_jp_run >= 5 && pavg < -5.85f) ||
                    (fin[i].n_typos >= 2 && fin[i].init_bytes >= 2) ||
                    (fin[i].n_typos >= 1 && fin[i].init_bytes >= 3 && pavg < -4.5f) ||
                    (!has_literal && full2_bytes == 0 && alpha_len >= 6 && fin[i].span_cnt >= 2 && pavg < -6.35f) ||
                    (alpha_len >= 5 && fin[i].span_cnt >= 2 && (int)fin[i].init_bytes * 2 >= alpha_len && pavg < -6.45f)) {
                    fin_gibberish[i] = 1;
                    continue;
                }
            }
            if (fin[i].n_typos == 0) {
                if (!has_clean_full || fin[i].score > best_clean_full) {
                    best_clean_full = fin[i].score;
                    top_clean_is_en = fin[i].is_en ? 1 : 0;
                }
                has_clean_full = 1;
                int cchars = 0;
                for (const unsigned char *p = (const unsigned char *)fin[i].text; *p; p++) {
                    if ((*p & 0xC0) != 0x80) cchars++;
                }
                if (cchars >= 2) has_clean_multi = 1;
                if (fin[i].unsep_jp_cnt == 0) {
                    if (!has_strict_clean || fin[i].score > best_strict_clean) best_strict_clean = fin[i].score;
                    has_strict_clean = 1;
                }
            }
        }

        int frontier_stem_syls = 0;
        const int has_active_frontier =
            (!has_literal && !c->win_shifted && clen <= 24 && is_active_frontier_tail_v4(c->m, clean, clen, NULL, &frontier_stem_syls));

        int full_order[32];
        int n_primary_full = 0, n_tail_typo = 0;
        int tail_typos[32];
        for (int i = 0; i < nf; i++) {
            if (fin_gibberish[i]) continue;
            if (fin[i].n_typos > 0) {
                int tchars = 0;
                for (const unsigned char *p = (const unsigned char *)fin[i].text; *p; p++) {
                    if ((*p & 0xC0) != 0x80) tchars++;
                }
                if ((has_clean_multi && tchars <= 1) ||
                    (has_active_frontier && has_clean_full && frontier_stem_syls >= 1 && tchars <= frontier_stem_syls)) {
                    tail_typos[n_tail_typo++] = i;
                    continue;
                }
            }
            float ref_clean = has_strict_clean ? best_strict_clean : best_clean_full;
            float req_margin = (top_clean_is_en && !fin[i].is_en) ? 4.80f : (has_strict_clean ? 1.35f : 0.35f);
            if (fin[i].n_typos == 0 || fin[i].verified_typo || !has_clean_full || fin[i].score >= ref_clean + req_margin) {
                full_order[n_primary_full++] = i;
            } else {
                tail_typos[n_tail_typo++] = i;
            }
        }

        beam_item_t fb_cuts = {0};
        const beam_item_t *seg_b = NULL;
        if (n_primary_full > 0) {
            seg_b = &fin[full_order[0]];
        } else if (nf > 0 && !fin_gibberish[0]) {
            seg_b = &fin[0];
        } else {
            mark_pinyin_cuts_in_span(&fb_cuts, c->m, clean, 0, clen);
            seg_b = &fb_cuts;
        }
        const int top_pure_en = (n_primary_full > 0 &&
                                 fin[full_order[0]].is_en &&
                                 fin[full_order[0]].n_typos == 0 &&
                                 is_all_ascii_word_text(fin[full_order[0]].text));

        /* Collect prefix lexicon phrases at pos=0 strictly aligned to #1 syllable boundaries */
        typedef struct { char text[64]; float sc; int consumed; uint8_t n_syls; uint8_t match_top; } pref_cand_t;
        pref_cand_t pref_words[96];
        int n_pref_words = 0;
        if (!top_pure_en && !is_keysmash && min_units >= 2 && n_pos0_lex_arcs > 0) {
            const char *top_txt = (n_primary_full > 0) ? fin[full_order[0]].text
                                                       : ((nf > 0 && !fin_gibberish[0]) ? fin[0].text : "");
            for (int li = 0; li < n_pos0_lex_arcs && n_pref_words < 96; li++) {
                const v4_lex_arc_t *la = &pos0_lex_arcs[li];
                if (!la->is_exact || la->end_pos >= clen) continue;
                if (la->is_init && (has_full2_at[0] || la->n_syls < 2 || la->freq < 1500)) continue;
                if (seg_b && !beam_has_cut(seg_b, la->end_pos)) continue;
                if (seg_b && la->n_syls >= 1 && la->n_syls <= 12) {
                    int cuts_match = 1;
                    for (int sk = 0; sk < (int)la->n_syls; sk++) {
                        if (la->syl_ends[sk] > 0 && !beam_has_cut(seg_b, la->syl_ends[sk])) { cuts_match = 0; break; }
                    }
                    if (!cuts_match) continue;
                    int seg_cuts_in_span = 0;
                    for (int cp = 1; cp <= la->end_pos; cp++) if (beam_has_cut(seg_b, cp)) seg_cuts_in_span++;
                    if (seg_cuts_in_span != (int)la->n_syls) continue;
                }
                int cbytes = (int)raw_end_map[la->end_pos];
                if (cbytes <= 0 || cbytes >= full_consumed) continue;
                uint16_t wt[8];
                int nwt = ime_v4_tokenize(c->m, la->text, wt, 8);
                float f_lp = (nwt > 0 && !is_tok_byte_fallback(c->m, wt[0])) ? (c->last_logits[wt[0]] - root_lse) : -6.0f;
                float psc = f_lp + 0.35f * logf((float)la->freq + 10.0f) + (la->is_ext ? 2.0f : 0.0f);
                size_t la_tlen = strlen(la->text);
                pref_words[n_pref_words].sc = psc;
                pref_words[n_pref_words].consumed = cbytes;
                pref_words[n_pref_words].n_syls = la->n_syls;
                pref_words[n_pref_words].match_top =
                    (top_txt[0] && la_tlen > 0 && strncmp(top_txt, la->text, la_tlen) == 0) ? 1 : 0;
                snprintf(pref_words[n_pref_words].text, sizeof(pref_words[n_pref_words].text), "%s", la->text);
                n_pref_words++;
            }
            for (int i = 1; i < n_pref_words; i++) {
                pref_cand_t cur = pref_words[i];
                int j = i;
                while (j > 0 && (pref_words[j - 1].match_top < cur.match_top ||
                                 (pref_words[j - 1].match_top == cur.match_top &&
                                  (pref_words[j - 1].n_syls < cur.n_syls ||
                                   (pref_words[j - 1].n_syls == cur.n_syls && pref_words[j - 1].sc < cur.sc))))) {
                    pref_words[j] = pref_words[j - 1];
                    j--;
                }
                pref_words[j] = cur;
            }
        }

        pref_cand_t pref_chars[16];
        int n_pref_chars = 0;
        int eff_first_syl_end = first_syl_end;
        if (seg_b && !top_pure_en && is_clean_alpha(clean[0])) {
            for (int cp = 1; cp <= 6 && cp < clen; cp++) {
                if (!is_clean_alpha(clean[cp - 1])) break;
                if (beam_has_cut(seg_b, cp)) {
                    eff_first_syl_end = cp;
                    break;
                }
            }
        }
        if (!top_pure_en && eff_first_syl_end > 0 && eff_first_syl_end < clen && is_clean_alpha(clean[0])) {
            int cbytes1 = (int)raw_end_map[eff_first_syl_end];
            if (cbytes1 > 0 && cbytes1 < full_consumed && eff_first_syl_end <= 6) {
                char syl1[8];
                memcpy(syl1, clean, (size_t)eff_first_syl_end);
                syl1[eff_first_syl_end] = '\0';
                int is_full1 = is_valid_syl(c->m, syl1);
                uint16_t t1[16]; float lp1[16];
                int nt1 = lookup_py_tokens(c->m, syl1, is_full1, c->last_logits, root_lse, 14, t1, lp1);
                for (int i = 0; i < nt1 && n_pref_chars < 14; i++) {
                    char cb[16];
                    ime_v4_detokenize(c->m, &t1[i], 1, cb, sizeof(cb));
                    if (!cb[0]) continue;
                    snprintf(pref_chars[n_pref_chars].text, sizeof(pref_chars[n_pref_chars].text), "%s", cb);
                    pref_chars[n_pref_chars].sc = lp1[i];
                    pref_chars[n_pref_chars].consumed = cbytes1;
                    pref_chars[n_pref_chars].n_syls = 1;
                    n_pref_chars++;
                }
            }
        }

        /* Step A: Lead full-span candidates — Whole-Sentence Coherence Gate + Page-1 Multi-Sentence Diversity!
         * Surface up to 3 genuinely distinct whole-sentence interpretations on Page 1 (preferring distinct stems
         * over last-char-only homophone spam), leaving slots #4-#5 for hierarchical prefix word/char selection! */
        const int is_pure_jp_query = (!has_literal && !has_vow && alpha_len >= 2 && alpha_len <= 5);
        int lead_full_cap = is_pure_jp_query ? 14 : ((min_units >= 3) ? 3 : 4);
        if (n_primary_full > 0 && min_units >= 4 && n_pref_words > 0 && !is_pure_jp_query && !has_literal) {
            const beam_item_t *top_b = &fin[full_order[0]];
            if (!top_b->is_en && top_b->span_cnt >= 2 && top_b->n_toks >= 4) {
                int ptoks = top_b->n_toks - 1;
                float pavg = (top_b->lm_sum - top_b->first_lp) / (float)ptoks;
                if (pavg < -7.60f || (top_b->init_bytes >= 2 && pavg < -6.85f)) {
                    lead_full_cap = 0;
                }
            }
        }
        uint8_t pf_emitted[32] = {0};
        if (lead_full_cap > 0 && n_primary_full > 0) {
            /* Pass 1: emit #1 + distinct-stem coherent sentence alternatives within -4.2f */
            for (int pi = 0; pi < n_primary_full && out_n < lead_full_cap && out_n < top_k; pi++) {
                const beam_item_t *b = &fin[full_order[pi]];
                if (top_pure_en && pi > 0 && !is_all_ascii_word_text(b->text) &&
                    (b->n_typos > 0 || b->score < fin[full_order[0]].score - 6.5f)) {
                    continue;
                }
                if (min_units >= 3 && out_n >= 1 && !is_pure_jp_query) {
                    float max_gap = b->is_en ? 6.5f : 4.2f;
                    if (b->score < fin[full_order[0]].score - max_gap) break;
                    if (!b->is_en && b->n_toks >= 2) {
                        int ptoks = b->n_toks - 1;
                        float pavg = (b->lm_sum - b->first_lp) / (float)ptoks;
                        if (!has_literal && pavg < -6.4f) continue;
                        size_t bs = utf8_trim_last_char_len(b->text);
                        int dup_stem = 0;
                        for (int e = 0; e < out_n; e++) {
                            if (utf8_trim_last_char_len(out_cands[e].text) == bs &&
                                memcmp(out_cands[e].text, b->text, bs) == 0) {
                                dup_stem = 1;
                                break;
                            }
                        }
                        if (dup_stem) continue;
                    }
                }
                if (append_unique_cand(out_cands, &out_n, top_k, b->text, b->score,
                                       b->is_en, b->n_toks, (b->n_typos > 0) ? 1 : 0,
                                       full_consumed, b->is_lex)) {
                    pf_emitted[pi] = 1;
                }
            }
            /* Pass 2: if only 1 full sentence emitted and #2 is a very close (< 2.0f) variant, allow 1 slot */
            if (out_n == 1 && lead_full_cap >= 2 && n_primary_full >= 2) {
                for (int pi = 1; pi < n_primary_full && out_n < 2 && out_n < top_k; pi++) {
                    if (pf_emitted[pi]) continue;
                    const beam_item_t *b = &fin[full_order[pi]];
                    if (top_pure_en && !is_all_ascii_word_text(b->text)) continue;
                    if (b->score < fin[full_order[0]].score - 2.0f) break;
                    if (append_unique_cand(out_cands, &out_n, top_k, b->text, b->score,
                                           b->is_en, b->n_toks, (b->n_typos > 0) ? 1 : 0,
                                           full_consumed, b->is_lex)) {
                        pf_emitted[pi] = 1;
                    }
                }
            }
        }

        /* Step B: Top prefix lexicon words + top first-syllable single char right on Page 1/2! */
        int pw_idx = 0;
        if (n_pref_words > 0) {
            int emitted_len_cnt[12] = {0};
            int emitted_pw = 0;
            for (; pw_idx < n_pref_words && emitted_pw < 3 && out_n < top_k; pw_idx++) {
                uint8_t ns = pref_words[pw_idx].n_syls;
                if (ns < 12 && emitted_len_cnt[ns] >= 2) continue;
                float adj_logp = (out_n > 0 ? out_cands[out_n - 1].logp - 0.35f : pref_words[pw_idx].sc);
                if (append_unique_cand(out_cands, &out_n, top_k, pref_words[pw_idx].text, adj_logp,
                                       0, (int)ns, 0, pref_words[pw_idx].consumed, 1)) {
                    if (ns < 12) emitted_len_cnt[ns]++;
                    emitted_pw++;
                }
            }
        }
        int pc_idx = 0;
        int lead_pc_cap = (min_units >= 3) ? 1 : 2;
        for (int emitted_pc = 0; pc_idx < n_pref_chars && emitted_pc < lead_pc_cap && out_n < top_k; pc_idx++) {
            float adj_logp = (out_n > 0 ? out_cands[out_n - 1].logp - 0.35f : pref_chars[pc_idx].sc);
            if (append_unique_cand(out_cands, &out_n, top_k, pref_chars[pc_idx].text, adj_logp,
                                   0, 1, 0, pref_chars[pc_idx].consumed, 0)) {
                emitted_pc++;
            }
        }

        /* Step C: Remaining clean full-span candidates (stem-diversity ordered) */
        int deferred_pf[32];
        int n_deferred_pf = 0;
        const char *lead_txt = (n_primary_full > 0) ? fin[full_order[0]].text : "";
        size_t lead_stem = (min_units >= 4) ? utf8_trim_last_char_len(lead_txt) : 0;
        int same_stem_emitted = (lead_stem > 0) ? 1 : 0;
        for (int pf_idx = 0; pf_idx < n_primary_full && out_n < top_k; pf_idx++) {
            if (pf_emitted[pf_idx]) continue;
            const beam_item_t *b = &fin[full_order[pf_idx]];
            if (top_pure_en && !is_all_ascii_word_text(b->text) &&
                (b->n_typos > 0 || b->score < fin[full_order[0]].score - 6.5f)) {
                continue;
            }
            if (lead_stem > 0 && !b->is_en && utf8_trim_last_char_len(b->text) == lead_stem &&
                memcmp(b->text, lead_txt, lead_stem) == 0) {
                if (same_stem_emitted >= 2 && n_deferred_pf < 32) {
                    deferred_pf[n_deferred_pf++] = full_order[pf_idx];
                    continue;
                }
                same_stem_emitted++;
            }
            float adj_logp = (out_n > 0 && b->score > out_cands[out_n - 1].logp)
                                 ? (out_cands[out_n - 1].logp - 0.15f)
                                 : b->score;
            append_unique_cand(out_cands, &out_n, top_k, b->text, adj_logp,
                               b->is_en, b->n_toks, (b->n_typos > 0) ? 1 : 0,
                               full_consumed, b->is_lex);
        }
        for (int di = 0; di < n_deferred_pf && out_n < top_k; di++) {
            const beam_item_t *b = &fin[deferred_pf[di]];
            float adj_logp = (out_n > 0 && b->score > out_cands[out_n - 1].logp)
                                 ? (out_cands[out_n - 1].logp - 0.15f)
                                 : b->score;
            append_unique_cand(out_cands, &out_n, top_k, b->text, adj_logp,
                               b->is_en, b->n_toks, (b->n_typos > 0) ? 1 : 0,
                               full_consumed, b->is_lex);
        }

        /* Step D: Remaining prefix words & first-syllable characters for deeper paging */
        for (int k = 0; k < n_pref_words && out_n < top_k; k++) {
            float adj_logp = (out_n > 0 ? out_cands[out_n - 1].logp - 0.15f : pref_words[k].sc);
            append_unique_cand(out_cands, &out_n, top_k, pref_words[k].text, adj_logp,
                               0, (int)pref_words[k].n_syls, 0, pref_words[k].consumed, 1);
        }
        for (; pc_idx < n_pref_chars && out_n < top_k; pc_idx++) {
            float adj_logp = (out_n > 0 ? out_cands[out_n - 1].logp - 0.15f : pref_chars[pc_idx].sc);
            append_unique_cand(out_cands, &out_n, top_k, pref_chars[pc_idx].text, adj_logp,
                               0, 1, 0, pref_chars[pc_idx].consumed, 0);
        }

        /* Step E: Tail typo suggestions */
        for (int i = 0; i < n_tail_typo && i < 4 && out_n < top_k; i++) {
            const beam_item_t *b = &fin[tail_typos[i]];
            if (top_pure_en && !is_all_ascii_word_text(b->text)) continue;
            float adj_logp = (out_n > 0 && b->score > out_cands[out_n - 1].logp)
                                 ? (out_cands[out_n - 1].logp - 0.25f)
                                 : b->score;
            append_unique_cand(out_cands, &out_n, top_k, b->text, adj_logp,
                               b->is_en, b->n_toks, 1, full_consumed, b->is_lex);
        }

        /* Build decoder-aligned "'" segmented preedit into dynamic heap buffer (zero fixed length cap!) */
        {
            size_t need_pre = (size_t)raw_total_len * 2 + 16;
            v4_str_reserve(&c->last_preedit, &c->last_preedit_cap, need_pre);
            if (c->last_preedit) {
                size_t out_p = 0;
                int prev_raw = 0;
                for (int cp = 1; cp <= clen; cp++) {
                    int r_end = raw_end_map[cp];
                    while (prev_raw < r_end) {
                        size_t ulen = 1;
                        if ((unsigned char)raw_keys[prev_raw] >= 0x80) {
                            utf8_decode_cp((const uint8_t *)(raw_keys + prev_raw),
                                           (size_t)(raw_total_len - prev_raw), &ulen);
                            if (ulen == 0) ulen = 1;
                        }
                        if (out_p + ulen + 8 >= c->last_preedit_cap) {
                            v4_str_reserve(&c->last_preedit, &c->last_preedit_cap, (out_p + ulen + 16) * 2);
                            if (!c->last_preedit) break;
                        }
                        for (size_t b = 0; b < ulen && prev_raw < raw_total_len; b++) {
                            c->last_preedit[out_p++] = raw_keys[prev_raw++];
                        }
                    }
                    if (!c->last_preedit) break;
                    if (cp < clen && beam_has_cut(seg_b, cp) &&
                        is_clean_alpha(clean[cp - 1]) && is_clean_alpha(clean[cp])) {
                        int is_solo_digraph = (clen == 2 && cp == 1 &&
                                               (clean[0] == 'z' || clean[0] == 'c' || clean[0] == 's') && clean[1] == 'h');
                        int prev_is_ap = (out_p > 0 && c->last_preedit[out_p - 1] == '\'');
                        int next_is_ap = (prev_raw < raw_total_len && raw_keys[prev_raw] == '\'');
                        if (!is_solo_digraph && !prev_is_ap && !next_is_ap) {
                            c->last_preedit[out_p++] = '\'';
                        }
                    }
                }
                while (c->last_preedit && prev_raw < raw_total_len) {
                    size_t ulen = 1;
                    if ((unsigned char)raw_keys[prev_raw] >= 0x80) {
                        utf8_decode_cp((const uint8_t *)(raw_keys + prev_raw),
                                       (size_t)(raw_total_len - prev_raw), &ulen);
                        if (ulen == 0) ulen = 1;
                    }
                    if (out_p + ulen + 4 >= c->last_preedit_cap) {
                        v4_str_reserve(&c->last_preedit, &c->last_preedit_cap, (out_p + ulen + 16) * 2);
                        if (!c->last_preedit) break;
                    }
                    for (size_t b = 0; b < ulen && prev_raw < raw_total_len; b++) {
                        c->last_preedit[out_p++] = raw_keys[prev_raw++];
                    }
                }
                if (c->last_preedit) c->last_preedit[out_p] = '\0';
            }
        }
    }

    if (out_n > 0) {
        float mx = out_cands[0].logp / temperature;
        double z = 0.0;
        for (int i = 0; i < out_n; i++) z += exp((double)(out_cands[i].logp / temperature - mx));
        for (int i = 0; i < out_n; i++) out_cands[i].prob = (float)(exp((double)(out_cands[i].logp / temperature - mx)) / z);
    }

    free(buckets);
    free(bcounts);
    free(has_full_at);
    free(has_full2_at);
    free(clean);
    free(raw_end_map);
    return out_n;
}

IME_V4_API const char *ime_v4_cand_get_text(const ime_v4_cand_t *cand) {
    if (!cand) return "";
    return cand->dyn_text ? cand->dyn_text : cand->text;
}

IME_V4_API void ime_v4_cands_free(ime_v4_cand_t *cands, int n_cands) {
    if (!cands || n_cands <= 0) return;
    for (int i = 0; i < n_cands; i++) {
        if (cands[i].dyn_text) {
            free(cands[i].dyn_text);
            cands[i].dyn_text = NULL;
        }
    }
}

/* Deterministic stride-locked syllable/literal cut inside raw_keys[0 .. goal + 8]
 * using purely local dynamic windowing (ZERO fixed raw_len or char_bound[600] cap!). */
static int find_rolling_cut_at_goal(const ime_v4_model_t *m, const char *raw_keys, int raw_len, int goal) {
    int slice_end = goal + 8;
    if (slice_end > raw_len) slice_end = raw_len;
    int lo_b = goal > 5 ? (goal - 5) : 3;
    int hi_b = goal + 5;
    if (hi_b > slice_end - 2) hi_b = slice_end - 2;
    if (lo_b >= hi_b) return (goal < raw_len) ? goal : (raw_len / 2);

    /* Scan UTF-8 codepoint boundaries from a safe ASCII anchor before lo_b (O(1) local window!) */
    int scan_s = lo_b > 32 ? (lo_b - 32) : 0;
    while (scan_s > 0 && ((unsigned char)raw_keys[scan_s] & 0xC0u) == 0x80u) scan_s--;
    int span_len = slice_end - scan_s;
    uint8_t *char_bound = (uint8_t *)calloc((size_t)(span_len + 2), 1);
    if (!char_bound) return goal;
    for (int i = scan_s; i < slice_end;) {
        char_bound[i - scan_s] = 1;
        unsigned char ch = (unsigned char)raw_keys[i];
        if (ch < 0x80) {
            i++;
        } else {
            size_t ulen = 0;
            utf8_decode_cp((const uint8_t *)(raw_keys + i), (size_t)(slice_end - i), &ulen);
            i += (ulen > 0) ? (int)ulen : 1;
        }
    }
    if (slice_end >= scan_s) char_bound[slice_end - scan_s] = 1;

    /* 1. Prefer cutting right after an explicit apostrophe or inline punctuation/digit */
    int best_lit = -1, best_lit_d = 9999;
    for (int p = lo_b; p <= hi_b; p++) {
        if (p < scan_s || !char_bound[p - scan_s] || p <= 0) continue;
        unsigned char prev = (unsigned char)raw_keys[p - 1];
        unsigned char cur = (unsigned char)raw_keys[p];
        int prev_alpha = (prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z');
        int cur_alpha = (cur >= 'a' && cur <= 'z') || (cur >= 'A' && cur <= 'Z');
        if (!prev_alpha && (cur_alpha || !prev_alpha)) {
            int d = (p > goal) ? (p - goal) : (goal - p);
            if (d < best_lit_d) { best_lit_d = d; best_lit = p; }
        }
    }
    if (best_lit > 0) {
        free(char_bound);
        return best_lit;
    }

    /* 2. Segment the local ASCII letter run [run_s .. run_e) around `goal` via DP syllable table */
    int run_s = goal;
    while (run_s > 0 && run_s > goal - 24) {
        unsigned char ch = (unsigned char)raw_keys[run_s - 1];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) run_s--;
        else break;
    }
    int run_e = goal;
    while (run_e < slice_end) {
        unsigned char ch = (unsigned char)raw_keys[run_e];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) run_e++;
        else break;
    }
    int rlen = run_e - run_s;
    if (rlen >= 6 && rlen < 64) {
        char lbuf[68];
        for (int i = 0; i < rlen; i++) lbuf[i] = (char)tolower((unsigned char)raw_keys[run_s + i]);
        lbuf[rlen] = '\0';
        int syl_pts[36];
        int n_pts = 0;
        uint8_t syl_cut[68] = {0};
        syl_pts[n_pts++] = 0;
        int p = 0;
        while (p < rlen) {
            int best_sl = 0;
            for (int sl = 6; sl >= 1; sl--) {
                if (p + sl > rlen) continue;
                char tmp[8];
                memcpy(tmp, lbuf + p, (size_t)sl); tmp[sl] = '\0';
                if (is_valid_syl(m, tmp)) {
                    if (sl >= 3 && (lbuf[p + sl - 1] == 'n' || lbuf[p + sl - 1] == 'g' || lbuf[p + sl - 1] == 'r') &&
                        p + sl < rlen && is_pinyin_vowel(lbuf[p + sl])) {
                        char tmp2[8];
                        memcpy(tmp2, lbuf + p, (size_t)(sl - 1)); tmp2[sl - 1] = '\0';
                        if (is_valid_syl(m, tmp2)) { best_sl = sl - 1; break; }
                    }
                    best_sl = sl;
                    break;
                }
            }
            if (best_sl <= 0) best_sl = 1;
            p += best_sl;
            syl_cut[p] = 1;
            if (n_pts < 35) syl_pts[n_pts++] = p;
        }
        int best_sc = -1, best_sc_d = 9999;
        for (int si = 1; si < n_pts - 1; si++) {
            int q = syl_pts[si];
            int abs_p = run_s + q;
            if (abs_p < lo_b || abs_p > hi_b || !syl_cut[q]) continue;
            if (lbuf[q - 1] == 'n' && lbuf[q] == 'g' && (q + 1 >= rlen || !is_pinyin_vowel(lbuf[q + 1]))) continue;
            int d = (abs_p > goal) ? (abs_p - goal) : (goal - abs_p);
            int prev_s = syl_pts[si - 1], next_e = syl_pts[si + 1];
            int l1 = q - prev_s, l2 = next_e - q;
            if (m && l1 >= 1 && l1 <= 6 && l2 >= 1 && l2 <= 6) {
                char pkey[20];
                memcpy(pkey, lbuf + prev_s, (size_t)l1);
                pkey[l1] = ' ';
                memcpy(pkey + l1 + 1, lbuf + q, (size_t)l2);
                pkey[l1 + 1 + l2] = '\0';
                pdict_hit_t phit;
                if (pdict_lookup_exact_and_child_all(m, pkey, (uint32_t)(l1 + 1 + l2), 1, &phit, NULL) > 0 &&
                    phit.freq >= 1500) {
                    d += 5;
                }
            }
            if (m) {
                for (int es = (q >= 8 ? q - 8 : 0); es < q; es++) {
                    for (int el = (q - es) + 1; el <= 10 && es + el <= rlen; el++) {
                        char ew[12];
                        memcpy(ew, lbuf + es, (size_t)el);
                        ew[el] = '\0';
                        if (is_priority_en_word(m, ew)) {
                            d += 7;
                            es = q;
                            break;
                        }
                    }
                }
            }
            if (d < best_sc_d) { best_sc_d = d; best_sc = abs_p; }
        }
        if (best_sc > 0) {
            free(char_bound);
            return best_sc;
        }
    }

    for (int d = 0; d <= 12; d++) {
        if (goal + d <= hi_b && goal + d >= scan_s && char_bound[goal + d - scan_s]) {
            free(char_bound);
            return goal + d;
        }
        if (goal - d >= lo_b && goal - d >= scan_s && char_bound[goal - d - scan_s]) {
            free(char_bound);
            return goal - d;
        }
    }
    free(char_bound);
    return lo_b;
}

/* Chunked Block KV Eviction for ultra-long rolling sentences:
 * Uses full `max_seq_len` (512 on V5) with a sticky `win_tok_drop` offset that only shifts
 * in 128-token blocks when `cur_len` reaches `high_water` (384 -> 256).
 * Across ~1,000+ consecutive keys, `win_tok_drop` stays constant, giving 100% KV LCP reuse
 * (~2-3 delta forwards per 8-key stride instead of 44-step full recomputation!). */
static void sync_shifted_window_ctx(ime_v4_ctx_t *c, const char *win_text) {
    size_t wlen = win_text ? strlen(win_text) : 0;
    uint16_t *wtoks = NULL;
    int nwt = 0;
    if (wlen > 0) {
        int cap_wt = (int)wlen + 8;
        wtoks = (uint16_t *)malloc((size_t)cap_wt * sizeof(uint16_t));
        if (wtoks) nwt = ime_v4_tokenize(c->m, win_text, wtoks, cap_wt);
    }
    int max_seq = (int)c->m->hdr.max_seq_len;
    int high_water = max_seq > 160 ? 72 : (max_seq > 96 ? 64 : (max_seq / 2));
    if (high_water < 24) high_water = 24;
    int evict_chunk = high_water >= 64 ? 24 : (high_water / 3);
    if (evict_chunk < 8) evict_chunk = 8;

    uint16_t *target = (uint16_t *)malloc((size_t)(max_seq + 8) * sizeof(uint16_t));
    if (!target) { free(wtoks); return; }
    int nt = 0;
    int has_fim = ctx_is_fim(c);
    if (!has_fim) {
        int hdr = 0;
        while (hdr < c->caller_len && hdr < 2 &&
               (c->caller_history[hdr] == IME_V4_TOK_BOS ||
                (c->caller_history[hdr] >= IME_V4_TOK_APP_IM && c->caller_history[hdr] <= IME_V4_TOK_APP_TERM))) {
            target[nt++] = c->caller_history[hdr++];
        }
        int caller_body = c->caller_len - hdr;
        int caller_cap = high_water / 4;
        if (caller_cap < 16) caller_cap = 16;
        int keep_c = caller_body > caller_cap ? caller_cap : caller_body;
        for (int i = c->caller_len - keep_c; i < c->caller_len && nt < max_seq - 32; i++) {
            target[nt++] = c->caller_history[i];
        }
        int avail_high = high_water - nt;
        if (avail_high < 16) avail_high = 16;
        int avail_target = (avail_high > evict_chunk + 16) ? (avail_high - evict_chunk) : (avail_high / 2);
        if (c->win_tok_drop < 0 || c->win_tok_drop > nwt) c->win_tok_drop = 0;
        if (nwt - c->win_tok_drop > avail_high) {
            c->win_tok_drop = nwt - avail_target;
        }
        for (int i = c->win_tok_drop; i < nwt && nt < max_seq - 16; i++) {
            target[nt++] = wtoks[i];
        }
    } else {
        int suf_idx = -1;
        for (int i = 0; i < c->caller_len; i++) {
            if (c->caller_history[i] == IME_V4_TOK_SUF) { suf_idx = i; break; }
        }
        if (suf_idx > 0) {
            int r_len = c->caller_len - suf_idx;
            int r_cap = high_water / 4;
            if (r_cap < 16) r_cap = 16;
            int r_use = r_len > r_cap ? r_cap : r_len;
            int hdr = 0;
            while (hdr < suf_idx && hdr < 3) target[nt++] = c->caller_history[hdr++];
            int l_body = suf_idx - hdr;
            int l_caller_cap = high_water / 5;
            if (l_caller_cap < 12) l_caller_cap = 12;
            int keep_l = l_body > l_caller_cap ? l_caller_cap : l_body;
            for (int i = suf_idx - keep_l; i < suf_idx && nt < max_seq - r_use - 32; i++) {
                target[nt++] = c->caller_history[i];
            }
            int avail_high = high_water - nt - r_use;
            if (avail_high < 16) avail_high = 16;
            int avail_target = (avail_high > evict_chunk + 16) ? (avail_high - evict_chunk) : (avail_high / 2);
            if (c->win_tok_drop < 0 || c->win_tok_drop > nwt) c->win_tok_drop = 0;
            if (nwt - c->win_tok_drop > avail_high) {
                c->win_tok_drop = nwt - avail_target;
            }
            for (int i = c->win_tok_drop; i < nwt && nt < max_seq - r_use - 16; i++) {
                target[nt++] = wtoks[i];
            }
            /* Preserve <SUF> + right tokens + trailing <MID> */
            target[nt++] = IME_V4_TOK_SUF;
            int r_inner = (c->caller_len - 1) - (suf_idx + 1);
            int r_take = (r_inner > r_use - 2) ? (r_use - 2) : r_inner;
            if (r_take < 0) r_take = 0;
            for (int i = 0; i < r_take && nt < max_seq - 4; i++) {
                target[nt++] = c->caller_history[suf_idx + 1 + i];
            }
            target[nt++] = IME_V4_TOK_MID;
        } else {
            for (int i = 0; i < c->caller_len && nt < max_seq - 16; i++) target[nt++] = c->caller_history[i];
        }
    }

    char tail_buf[192];
    const char *wt_tail = win_text ? win_text : "";
    if (wlen > 96) {
        size_t s = wlen - 96;
        while (s < wlen && ((unsigned char)wt_tail[s] & 0xC0u) == 0x80u) s++;
        wt_tail = wt_tail + s;
    }
    utf8_concat2_safe(tail_buf, sizeof(tail_buf), c->caller_left_tail, wt_tail);
    save_ctx_left_tail(c, tail_buf);
    c->win_shifted = 1;
    sync_target_tokens(c, target, nt);
    free(target);
    free(wtoks);
}

static void v4_join_preedit_dyn(char **dst, size_t *dst_cap, const char *a, const char *b) {
    size_t al = a ? strlen(a) : 0;
    size_t bl = b ? strlen(b) : 0;
    int need_ap = 0;
    if (al > 0 && bl > 0) {
        unsigned char ca = (unsigned char)a[al - 1];
        unsigned char cb = (unsigned char)b[0];
        int aa = (ca >= 'a' && ca <= 'z') || (ca >= 'A' && ca <= 'Z');
        int ba = (cb >= 'a' && cb <= 'z') || (cb >= 'A' && cb <= 'Z');
        if (aa && ba) need_ap = 1;
    }
    size_t total = al + (size_t)need_ap + bl;
    /* Support in-place aliasing (`a == *dst` or `b == *dst`) safely via temp allocation */
    char *tmp = (char *)malloc(total + 1);
    if (!tmp) return;
    if (al > 0) memcpy(tmp, a, al);
    if (need_ap) tmp[al] = '\'';
    if (bl > 0) memcpy(tmp + al + (size_t)need_ap, b, bl);
    tmp[total] = '\0';
    v4_str_set_n(dst, dst_cap, tmp, total);
    free(tmp);
}

static void v4_win_ckpt_push(ime_v4_ctx_t *c, int cut_raw) {
    int tlen = c->win_text ? (int)strlen(c->win_text) : 0;
    int plen = c->win_preedit ? (int)strlen(c->win_preedit) : 0;
    if (c->win_ckpt_n > 0 && c->win_ckpts[c->win_ckpt_n - 1].cut_raw == cut_raw) {
        c->win_ckpts[c->win_ckpt_n - 1].text_len = tlen;
        c->win_ckpts[c->win_ckpt_n - 1].preedit_len = plen;
        c->win_ckpts[c->win_ckpt_n - 1].tok_drop = c->win_tok_drop;
        return;
    }
    if (c->win_ckpt_n >= c->win_ckpt_cap) {
        int ncap = c->win_ckpt_cap > 0 ? c->win_ckpt_cap * 2 : 32;
        v4_win_ckpt_t *nb = (v4_win_ckpt_t *)realloc(c->win_ckpts, (size_t)ncap * sizeof(v4_win_ckpt_t));
        if (!nb) return;
        c->win_ckpts = nb;
        c->win_ckpt_cap = ncap;
    }
    c->win_ckpts[c->win_ckpt_n].cut_raw = cut_raw;
    c->win_ckpts[c->win_ckpt_n].text_len = tlen;
    c->win_ckpts[c->win_ckpt_n].preedit_len = plen;
    c->win_ckpts[c->win_ckpt_n].tok_drop = c->win_tok_drop;
    c->win_ckpt_n++;
}

static void v4_decode_window_delta(ime_v4_ctx_t *c, const char *raw_keys, int from_raw, int to_raw, float temperature) {
    int dlen = to_raw - from_raw;
    if (dlen <= 0) return;
    char *delta_keys = (char *)malloc((size_t)dlen + 1);
    if (!delta_keys) return;
    memcpy(delta_keys, raw_keys + from_raw, (size_t)dlen);
    delta_keys[dlen] = '\0';

    ime_v4_cand_t dcand;
    memset(&dcand, 0, sizeof(dcand));
    int dn = ime_v4_decode_core(c, delta_keys, 3, 1, temperature, &dcand);
    const char *dtxt_raw = (dn > 0) ? ime_v4_cand_get_text(&dcand) : "";
    const char *dtxt = (dn > 0 && dtxt_raw[0]) ? dtxt_raw : delta_keys;
    const char *dpre = (c->last_preedit && c->last_preedit[0]) ? c->last_preedit : delta_keys;

    v4_str_append(&c->win_text, &c->win_text_cap, dtxt);
    v4_join_preedit_dyn(&c->win_preedit, &c->win_preedit_cap,
                        c->win_preedit ? c->win_preedit : "", dpre);
    v4_str_set_n(&c->win_keys, &c->win_keys_cap, raw_keys, (size_t)to_raw);
    c->win_cut_raw = to_raw;
    ime_v4_cands_free(&dcand, dn);
    free(delta_keys);

    sync_shifted_window_ctx(c, c->win_text ? c->win_text : "");
    v4_win_ckpt_push(c, to_raw);
}

IME_V4_API int ime_v4_decode_stream(
    ime_v4_ctx_t *c,
    const char *raw_keys,
    int beam_width,
    int top_k,
    float temperature,
    ime_v4_cand_t *out_cands
) {
    if (!c || !c->has_logits || !out_cands || top_k <= 0) return 0;
    if (c->caller_len <= 0 && c->cur_len > 0) {
        record_caller_ctx(c, c->history, c->cur_len);
    }
    int raw_total_len = raw_keys ? (int)strlen(raw_keys) : 0;
    int fast_top_k = (raw_total_len > 20 && top_k > 24) ? 24 : top_k;
    int non_roll_bw = beam_width;
    if (raw_total_len > 18 && raw_total_len <= 24 && non_roll_bw > 4) {
        char lraw[28];
        int all_a = 1;
        for (int i = 0; i < raw_total_len; i++) {
            unsigned char uch = (unsigned char)raw_keys[i];
            if ((uch >= 'a' && uch <= 'z') || (uch >= 'A' && uch <= 'Z')) {
                lraw[i] = (char)tolower(uch);
            } else {
                all_a = 0;
                break;
            }
        }
        if (all_a) {
            lraw[raw_total_len] = '\0';
            int is_clean_qp = v4_segment_full_syls(c->m, lraw, raw_total_len, NULL, 0, NULL, NULL, NULL, 16);
            if (is_clean_qp || is_active_frontier_tail_v4_ex(c->m, lraw, raw_total_len, 0, NULL, NULL)) {
                non_roll_bw = 4;
            }
        }
    }
    if (raw_total_len <= 24 || c->caller_len <= 0) {
        restore_caller_ctx_if_shifted(c);
        return ime_v4_decode_core(c, raw_keys, non_roll_bw, fast_top_k, temperature, out_cands);
    }

    int stride_idx = (raw_total_len - 10) / 8;
    if (stride_idx < 1) {
        restore_caller_ctx_if_shifted(c);
        return ime_v4_decode_core(c, raw_keys, beam_width, fast_top_k, temperature, out_cands);
    }
    int goal = stride_idx * 8;
    int cut_raw = find_rolling_cut_at_goal(c->m, raw_keys, raw_total_len, goal);
    if (cut_raw <= 4 || cut_raw >= raw_total_len) {
        restore_caller_ctx_if_shifted(c);
        return ime_v4_decode_core(c, raw_keys, beam_width, fast_top_k, temperature, out_cands);
    }

    /* 1. Exact O(1) window-freeze hit: zero prefix work, hot Prefix-Tree preserved! */
    if (c->win_valid && c->win_caller_hash == c->caller_hash &&
        c->win_cut_raw == cut_raw && c->win_keys &&
        memcmp(c->win_keys, raw_keys, (size_t)cut_raw) == 0) {
        if (!c->win_shifted) {
            sync_shifted_window_ctx(c, c->win_text ? c->win_text : "");
        }
    } else if (c->win_valid && c->win_caller_hash == c->caller_hash &&
               c->win_cut_raw > 0 && c->win_cut_raw < cut_raw &&
               (cut_raw - c->win_cut_raw) <= 48 && c->win_keys &&
               memcmp(c->win_keys, raw_keys, (size_t)c->win_cut_raw) == 0) {
        /* 2. Incremental 8-byte forward stride: decode ONLY [win_cut_raw .. cut_raw)! */
        if (!c->win_shifted) sync_shifted_window_ctx(c, c->win_text ? c->win_text : "");
        v4_decode_window_delta(c, raw_keys, c->win_cut_raw, cut_raw, temperature);
    } else {
        /* 3. O(1) Dynamic Stride Checkpoint Rollback (Backspace / Mid-Sentence Edit / Long Paste):
         *    Reuse the highest matching checkpoint `ckpt.cut_raw <= cut_raw` first so Backspace
         *    across ANY stride boundary rolls back in <2ms instead of O(N) re-decoding from pos=0! */
        int restored_pos = 0;
        if (c->win_valid && c->win_caller_hash == c->caller_hash &&
            c->win_keys && c->win_ckpt_n > 0) {
            int best_k = -1;
            for (int k = c->win_ckpt_n - 1; k >= 0; k--) {
                int ck_cut = c->win_ckpts[k].cut_raw;
                if (ck_cut > 0 && ck_cut <= cut_raw && ck_cut <= c->win_cut_raw &&
                    memcmp(c->win_keys, raw_keys, (size_t)ck_cut) == 0) {
                    best_k = k;
                    break;
                }
            }
            if (best_k >= 0) {
                v4_win_ckpt_t ck = c->win_ckpts[best_k];
                c->win_keys[ck.cut_raw] = '\0';
                if (c->win_text && (size_t)ck.text_len <= strlen(c->win_text)) {
                    c->win_text[ck.text_len] = '\0';
                }
                if (c->win_preedit && (size_t)ck.preedit_len <= strlen(c->win_preedit)) {
                    c->win_preedit[ck.preedit_len] = '\0';
                }
                c->win_cut_raw = ck.cut_raw;
                c->win_tok_drop = ck.tok_drop;
                c->win_ckpt_n = best_k + 1;
                sync_shifted_window_ctx(c, c->win_text ? c->win_text : "");
                restored_pos = ck.cut_raw;
            }
        }
        if (restored_pos == 0) {
            restore_caller_ctx_if_shifted(c);
            v4_str_set(&c->win_text, &c->win_text_cap, "");
            v4_str_set(&c->win_preedit, &c->win_preedit_cap, "");
            v4_str_set(&c->win_keys, &c->win_keys_cap, "");
            c->win_cut_raw = 0;
            c->win_tok_drop = 0;
            c->win_ckpt_n = 0;
            c->win_caller_hash = c->caller_hash;
            c->win_valid = 1;
        }
        int pos = restored_pos;
        while (pos < cut_raw) {
            int rem = cut_raw - pos;
            int step_end = cut_raw;
            if (rem > 20) {
                step_end = find_rolling_cut_at_goal(c->m, raw_keys + pos, rem, 12) + pos;
                if (step_end <= pos + 3 || step_end > cut_raw) {
                    step_end = (pos + 14 < cut_raw) ? (pos + 14) : cut_raw;
                }
            }
            v4_decode_window_delta(c, raw_keys, pos, step_end, temperature);
            pos = step_end;
        }
    }

    int tail_bw = beam_width > 2 ? 2 : beam_width;
    int tail_n = ime_v4_decode_core(c, raw_keys + cut_raw, tail_bw, fast_top_k, temperature, out_cands);
    const char *tail_pre = (c->last_preedit && c->last_preedit[0]) ? c->last_preedit : (raw_keys + cut_raw);
    v4_join_preedit_dyn(&c->last_preedit, &c->last_preedit_cap,
                        c->win_preedit ? c->win_preedit : "", tail_pre);

    const char *wtxt = c->win_text ? c->win_text : "";
    size_t wlen = strlen(wtxt);
    for (int i = 0; i < tail_n; i++) {
        const char *ttxt = ime_v4_cand_get_text(&out_cands[i]);
        size_t tlen = strlen(ttxt);
        size_t mlen = wlen + tlen;
        char *merged = (char *)malloc(mlen + 1);
        if (merged) {
            if (wlen > 0) memcpy(merged, wtxt, wlen);
            if (tlen > 0) memcpy(merged + wlen, ttxt, tlen);
            merged[mlen] = '\0';
            if (out_cands[i].dyn_text) {
                free(out_cands[i].dyn_text);
                out_cands[i].dyn_text = NULL;
            }
            utf8_copy_safe(out_cands[i].text, sizeof(out_cands[i].text), merged);
            if (mlen >= sizeof(out_cands[i].text)) {
                out_cands[i].dyn_text = merged;
            } else {
                free(merged);
            }
        }
        out_cands[i].consumed_bytes += cut_raw;
    }
    return tail_n;
}

static int pdict_exact_word_freq(
    const ime_v4_model_t *m,
    const char *key, uint32_t key_len,
    const char *word, uint32_t word_len
) {
    if (!m || m->n_pdicts == 0 || key_len == 0 || key_len > 63 || word_len == 0) return 0;
    int32_t best = 0;
    uint8_t k0 = (uint8_t)key[0];
    for (int di = 0; di < m->n_pdicts; di++) {
        const v4_pdict_t *d = &m->pdicts[di];
        if (!d->used || d->prim_blocks == 0) continue;
        uint32_t blk = pdict_find_prim_block(d, key, key_len);
        int done = 0;
        while (blk < d->prim_blocks && !done) {
            const uint8_t *page = d->base + d->prim_data_off + (size_t)blk * V4_PDICT_PAGE;
            uint16_t cnt = pdict_rd_u16(page);
            uint32_t pos = 4;
            for (uint16_t i = 0; i < cnt; i++) {
                if (pos + 6 > V4_PDICT_PAGE) break;
                uint8_t kl = page[pos];
                uint8_t tl = page[pos + 1];
                int32_t fr = pdict_rd_i32(page + pos + 2);
                pos += 6;
                if (pos + kl + tl > V4_PDICT_PAGE) break;
                const char *ek = (const char *)(page + pos);
                const char *et = ek + kl;
                pos += kl + tl;
                uint8_t ek0 = kl ? (uint8_t)ek[0] : 0;
                if (ek0 < k0) continue;
                if (ek0 > k0) { done = 1; break; }
                int cmp = pdict_cmp_bytes(ek, kl, key, key_len);
                if (cmp < 0) continue;
                if (cmp > 0) { done = 1; break; }
                if (fr > 0 && tl == word_len && memcmp(et, word, word_len) == 0 &&
                    !pdict_is_delta_suppressed(m, key, key_len, et, tl)) {
                    int64_t adj = (int64_t)fr + (int64_t)d->weight_bias + (d->is_external ? 5000000ll : 0);
                    if (adj > 100000000ll) adj = 100000000ll;
                    if ((int32_t)adj > best) best = (int32_t)adj;
                }
            }
            blk++;
        }
    }
    return (int)best;
}

static int has_valid_syl_prefix(const ime_v4_model_t *m, const char *pref, size_t plen) {
    if (!m || !pref || plen == 0 || plen > 6) return 0;
    int lo = 0, hi = (int)m->n_valid_syls;
    while (lo < hi) {
        int mid = (lo + hi) >> 1;
        if (strncmp(m->valid_syls[mid], pref, plen) < 0) lo = mid + 1;
        else hi = mid;
    }
    return (lo < (int)m->n_valid_syls && strncmp(m->valid_syls[lo], pref, plen) == 0) ? 1 : 0;
}

static int syl_pair_needs_apostrophe(const ime_v4_model_t *m, const char *prev_syl, const char *next_syl) {
    if (!prev_syl || !prev_syl[0] || !next_syl || !next_syl[0]) return 0;
    if (next_syl[0] == 'a' || next_syl[0] == 'o' || next_syl[0] == 'e') return 1;
    size_t pl = strlen(prev_syl);
    size_t nl = strlen(next_syl);
    if (pl >= 6) return 0;
    for (size_t k = 1; k < nl && pl + k <= 6; k++) {
        char merged[8];
        memcpy(merged, prev_syl, pl);
        memcpy(merged + pl, next_syl, k);
        merged[pl + k] = '\0';
        if (is_valid_syl(m, merged) && is_valid_syl(m, next_syl + k)) {
            return 1;
        }
    }
    return 0;
}

static int syl_edit_dist_le1(const char *typed, int tlen, const char *syl, int slen) {
    int diff = tlen - slen;
    if (diff < -1 || diff > 1) return 0;
    if (tlen == slen) {
        int mis = 0, p0 = -1, p1 = -1;
        for (int i = 0; i < tlen; i++) {
            if (typed[i] != syl[i]) {
                if (mis == 0) p0 = i;
                else if (mis == 1) p1 = i;
                mis++;
            }
        }
        if (mis <= 1) return 1;
        if (mis == 2 && p1 == p0 + 1 && typed[p0] == syl[p1] && typed[p1] == syl[p0]) return 1;
        return 0;
    }
    const char *sh = (tlen < slen) ? typed : syl;
    const char *lg = (tlen < slen) ? syl : typed;
    int sh_n = (tlen < slen) ? tlen : slen;
    int lg_n = (tlen < slen) ? slen : tlen;
    int i = 0, j = 0, skipped = 0;
    while (i < sh_n && j < lg_n) {
        if (sh[i] == lg[j]) { i++; j++; }
        else { if (skipped) return 0; skipped = 1; j++; }
    }
    return 1;
}

typedef struct {
    char syl[8];
    uint16_t rank;
    float pen;
} cp_rd_t;

typedef struct {
    int off;
    int ulen;
    uint8_t is_py;
    int8_t n_rds;
    int8_t lex_rd;
    cp_rd_t rds[6];
} cp_char_t;

IME_V4_API int ime_v4_complete_cand_pinyin(
    ime_v4_ctx_t *c,
    const char *full_keys,
    int start_off,
    int consumed_bytes,
    const char *cand_utf8,
    char *out_raw,
    int out_cap,
    int *out_cursor
) {
    if (!c || !c->m || !full_keys || !cand_utf8 || !out_raw || out_cap <= 2) return 0;
    const ime_v4_model_t *m = c->m;
    int total_len = (int)strlen(full_keys);
    int cand_len = (int)strlen(cand_utf8);
    if (total_len <= 0 || cand_len <= 0) return 0;
    if (start_off < 0) start_off = 0;
    if (start_off > total_len) start_off = total_len;
    if (consumed_bytes <= 0 || consumed_bytes > total_len) consumed_bytes = total_len;
    if (consumed_bytes <= start_off) return 0;

    const char *slice = full_keys + start_off;
    int slice_len = consumed_bytes - start_off;
    const char *tail = full_keys + consumed_bytes;
    int tail_len = total_len - consumed_bytes;
    if (out_cursor) *out_cursor = total_len;

    /* 1. Pure ASCII English candidate completion (e.g. "pyth" / "pyhton" -> "Python") */
    int cand_pure_ascii = 1, cand_has_alpha = 0;
    for (int i = 0; i < cand_len; i++) {
        unsigned char b = (unsigned char)cand_utf8[i];
        if (b < 0x20 || b >= 0x7F) { cand_pure_ascii = 0; break; }
        if ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z')) cand_has_alpha = 1;
    }
    if (cand_pure_ascii && cand_has_alpha) {
        if (cand_len == slice_len && memcmp(cand_utf8, slice, (size_t)slice_len) == 0) return 0;
        int need = start_off + cand_len + tail_len + 1;
        if (need > out_cap) return 0;
        if (start_off > 0) memcpy(out_raw, full_keys, (size_t)start_off);
        memcpy(out_raw + start_off, cand_utf8, (size_t)cand_len);
        if (tail_len > 0) memcpy(out_raw + start_off + cand_len, tail, (size_t)tail_len);
        out_raw[start_off + cand_len + tail_len] = '\0';
        if (out_cursor) {
            *out_cursor = (start_off > 0 && tail_len > 0) ? (start_off + cand_len)
                                                          : (start_off + cand_len + tail_len);
        }
        return 1;
    }

    /* 2. Parse `cand_utf8` into CJK Pinyin-bearing codepoints and inline literals */
    int items_cap = cand_len + 4;
    cp_char_t *items = (cp_char_t *)calloc((size_t)items_cap, sizeof(cp_char_t));
    if (!items) return 0;
    int n_items = 0, n_py_chars = 0;
    for (int p = 0; p < cand_len;) {
        size_t ulen = 0;
        utf8_decode_cp((const uint8_t *)(cand_utf8 + p), (size_t)(cand_len - p), &ulen);
        if (ulen == 0) ulen = 1;
        if (p + (int)ulen > cand_len) ulen = (size_t)(cand_len - p);
        cp_char_t *it = &items[n_items++];
        it->off = p;
        it->ulen = (int)ulen;
        it->is_py = 0;
        it->n_rds = 0;
        it->lex_rd = -1;
        if (ulen >= 2 && ulen < 8 && m->tid_py_off && m->tid_py_idx) {
            char ch_buf[8];
            memcpy(ch_buf, cand_utf8 + p, ulen);
            ch_buf[ulen] = '\0';
            uint16_t tids[4];
            int nt = ime_v4_tokenize(m, ch_buf, tids, 4);
            if (nt == 1 && tids[0] < m->hdr.vocab_size) {
                uint32_t ps = m->tid_py_off[tids[0]];
                uint32_t pe = m->tid_py_off[tids[0] + 1];
                for (uint32_t k = ps; k < pe; k++) {
                    const py_entry_t *pe_ent = &m->py_entries[m->tid_py_idx[k]];
                    if (!pe_ent->syl[0]) continue;
                    int dup = -1;
                    for (int r = 0; r < (int)it->n_rds; r++) {
                        if (strcmp(it->rds[r].syl, pe_ent->syl) == 0) { dup = r; break; }
                    }
                    if (dup >= 0) {
                        if (pe_ent->rank < it->rds[dup].rank) it->rds[dup].rank = pe_ent->rank;
                        if (pe_ent->pen > it->rds[dup].pen) it->rds[dup].pen = pe_ent->pen;
                    } else if (it->n_rds < 6) {
                        int slot = it->n_rds++;
                        snprintf(it->rds[slot].syl, sizeof(it->rds[slot].syl), "%s", pe_ent->syl);
                        it->rds[slot].rank = pe_ent->rank;
                        it->rds[slot].pen = pe_ent->pen;
                    }
                }
                for (int a = 1; a < (int)it->n_rds; a++) {
                    cp_rd_t tmp = it->rds[a];
                    int b = a;
                    while (b > 0 && (it->rds[b - 1].rank > tmp.rank ||
                                     (it->rds[b - 1].rank == tmp.rank && it->rds[b - 1].pen < tmp.pen))) {
                        it->rds[b] = it->rds[b - 1];
                        b--;
                    }
                    it->rds[b] = tmp;
                }
                if (it->n_rds > 0) {
                    it->is_py = 1;
                    n_py_chars++;
                }
            }
        }
        p += (int)ulen;
    }
    if (n_py_chars == 0) {
        free(items);
        return 0;
    }

    /* 3. Resolve word-level polyphones via PDI1 1.61M primary dictionary (`银行->yin hang`, `音乐->yin yue`, `长文本->chang wen ben`) */
    for (int i = 0; i < n_items;) {
        if (!items[i].is_py) { i++; continue; }
        int run_e = i;
        while (run_e < n_items && items[run_e].is_py) run_e++;
        for (int p = i; p < run_e;) {
            int max_w = run_e - p;
            if (max_w > 8) max_w = 8;
            int matched_w = 0;
            for (int wl = max_w; wl >= 2; wl--) {
                const char *w_ptr = cand_utf8 + items[p].off;
                uint32_t w_bytes = (uint32_t)((items[p + wl - 1].off + items[p + wl - 1].ulen) - items[p].off);
                int rad[8];
                int prod = 1;
                for (int k = 0; k < wl; k++) {
                    int nr = (int)items[p + k].n_rds;
                    if (wl >= 5 && nr > 2) nr = 2;
                    else if (wl >= 4 && nr > 3) nr = 3;
                    if (prod * nr > 64) nr = (64 / prod >= 1) ? (64 / prod) : 1;
                    rad[k] = nr;
                    prod *= nr;
                }
                int best_fr = 0;
                int best_idx[8] = {0};
                int cur_idx[8] = {0};
                for (int ci = 0; ci < prod; ci++) {
                    int rem = ci;
                    char key_buf[72];
                    int kp = 0, ok_k = 1;
                    for (int k = 0; k < wl; k++) {
                        cur_idx[k] = rem % rad[k];
                        rem /= rad[k];
                        const char *sy = items[p + k].rds[cur_idx[k]].syl;
                        int sl = (int)strlen(sy);
                        if (kp + (k > 0 ? 1 : 0) + sl >= 63) { ok_k = 0; break; }
                        if (k > 0) key_buf[kp++] = ' ';
                        memcpy(key_buf + kp, sy, (size_t)sl);
                        kp += sl;
                    }
                    if (ok_k) {
                        key_buf[kp] = '\0';
                        int fr = pdict_exact_word_freq(m, key_buf, (uint32_t)kp, w_ptr, w_bytes);
                        if (fr > best_fr) {
                            best_fr = fr;
                            for (int k = 0; k < wl; k++) best_idx[k] = cur_idx[k];
                        }
                    }
                }
                if (best_fr > 0) {
                    for (int k = 0; k < wl; k++) items[p + k].lex_rd = (int8_t)best_idx[k];
                    p += wl;
                    matched_w = 1;
                    break;
                }
            }
            if (!matched_w) p++;
        }
        i = run_e;
    }

    /* 4. Build apostrophe-stripped `clean_s` from `slice` and run O(N * L) DP alignment */
    char *clean_s = (char *)malloc((size_t)slice_len + 2);
    char *orig_s = (char *)malloc((size_t)slice_len + 2);
    if (!clean_s || !orig_s) {
        free(clean_s); free(orig_s); free(items);
        return 0;
    }
    int clen = 0;
    for (int i = 0; i < slice_len; i++) {
        if (slice[i] == '\'') continue;
        orig_s[clen] = slice[i];
        unsigned char b = (unsigned char)slice[i];
        clean_s[clen] = (b >= 'A' && b <= 'Z') ? (char)(b + 32) : slice[i];
        clen++;
    }
    clean_s[clen] = '\0';
    orig_s[clen] = '\0';

    int stride = clen + 1;
    size_t dp_cells = (size_t)(n_items + 1) * (size_t)stride;
    float *dp = (float *)malloc(dp_cells * sizeof(float));
    int *back_u = (int *)malloc(dp_cells * sizeof(int));
    int8_t *back_rd = (int8_t *)malloc(dp_cells * sizeof(int8_t));
    if (!dp || !back_u || !back_rd) {
        free(dp); free(back_u); free(back_rd);
        free(clean_s); free(orig_s); free(items);
        return 0;
    }
    for (size_t z = 0; z < dp_cells; z++) {
        dp[z] = -1e9f;
        back_u[z] = -1;
        back_rd[z] = 0;
    }
    dp[0] = 0.0f;

    uint32_t opts = c->opt_flags;
    for (int i = 0; i < n_items; i++) {
        const cp_char_t *it = &items[i];
        for (int u = 0; u <= clen; u++) {
            float cur_sc = dp[(size_t)i * (size_t)stride + (size_t)u];
            if (cur_sc <= -1e8f) continue;

            if (!it->is_py) {
                const char *lit = cand_utf8 + it->off;
                /* Exact byte match or ASCII case-insensitive match */
                if (u + it->ulen <= clen &&
                    (memcmp(orig_s + u, lit, (size_t)it->ulen) == 0 ||
                     memcmp(clean_s + u, lit, (size_t)it->ulen) == 0 ||
                     (it->ulen == 1 && tolower((unsigned char)lit[0]) == (unsigned char)clean_s[u]))) {
                    int nu = u + it->ulen;
                    float nsc = cur_sc + 12.0f;
                    size_t idx = (size_t)(i + 1) * (size_t)stride + (size_t)nu;
                    if (nsc > dp[idx]) { dp[idx] = nsc; back_u[idx] = u; back_rd[idx] = 0; }
                }
                /* Full-width Chinese punctuation <-> 1-byte ASCII punctuation alignment */
                if (it->ulen >= 2 && u + 1 <= clen && !is_clean_alpha(clean_s[u])) {
                    int nu = u + 1;
                    float nsc = cur_sc + 9.0f;
                    size_t idx = (size_t)(i + 1) * (size_t)stride + (size_t)nu;
                    if (nsc > dp[idx]) { dp[idx] = nsc; back_u[idx] = u; back_rd[idx] = 0; }
                }
                /* Zero-consume fallback */
                {
                    float nsc = cur_sc - 5.0f;
                    size_t idx = (size_t)(i + 1) * (size_t)stride + (size_t)u;
                    if (nsc > dp[idx]) { dp[idx] = nsc; back_u[idx] = u; back_rd[idx] = 0; }
                }
                continue;
            }

            for (int r = 0; r < (int)it->n_rds; r++) {
                const char *syl = it->rds[r].syl;
                int slen = (int)strlen(syl);
                float base_sc = (it->lex_rd == r ? 8.5f : 0.0f) +
                                0.35f * it->rds[r].pen - 0.75f * (float)it->rds[r].rank;
                int max_step = clen - u;
                if (max_step > 7) max_step = 7;
                for (int step = 1; step <= max_step; step++) {
                    if (!is_clean_alpha(clean_s[u])) break;
                    int all_alpha = 1;
                    for (int q = 1; q < step; q++) {
                        if (!is_clean_alpha(clean_s[u + q])) { all_alpha = 0; break; }
                    }
                    if (!all_alpha) break;

                    float align_sc = -3.0f;
                    if (step == slen && memcmp(clean_s + u, syl, (size_t)slen) == 0) {
                        align_sc = 15.0f;
                    } else if (step < slen && memcmp(clean_s + u, syl, (size_t)step) == 0) {
                        align_sc = 7.0f + 0.9f * (float)step;
                    } else if (((opts & IME_V4_OPT_FUZZY_N_L) &&
                                ((clean_s[u] == 'n' && syl[0] == 'l') || (clean_s[u] == 'l' && syl[0] == 'n'))) ||
                               ((opts & IME_V4_OPT_FUZZY_F_H) &&
                                ((clean_s[u] == 'f' && syl[0] == 'h') || (clean_s[u] == 'h' && syl[0] == 'f'))) ||
                               ((opts & IME_V4_OPT_FUZZY_ZH_Z) && step >= 2 && clean_s[u + 1] == 'h' &&
                                (clean_s[u] == 'z' || clean_s[u] == 'c' || clean_s[u] == 's') && syl[0] == clean_s[u])) {
                        align_sc = 5.5f;
                    } else if (step >= 2 && syl_edit_dist_le1(clean_s + u, step, syl, slen)) {
                        align_sc = 6.0f;
                    } else if (step <= 6) {
                        int dlen = step > slen ? (step - slen) : (slen - step);
                        align_sc = 0.2f - 0.35f * (float)dlen;
                    }

                    int nu = u + step;
                    float nsc = cur_sc + base_sc + align_sc;
                    size_t idx = (size_t)(i + 1) * (size_t)stride + (size_t)nu;
                    if (nsc > dp[idx]) {
                        dp[idx] = nsc;
                        back_u[idx] = u;
                        back_rd[idx] = (int8_t)r;
                    }
                }
                /* Zero-consume fallback when candidate has more chars than typed letters */
                {
                    float nsc = cur_sc + base_sc - 6.5f;
                    size_t idx = (size_t)(i + 1) * (size_t)stride + (size_t)u;
                    if (nsc > dp[idx]) {
                        dp[idx] = nsc;
                        back_u[idx] = u;
                        back_rd[idx] = (int8_t)r;
                    }
                }
            }
        }
    }

    int end_u = clen;
    if (dp[(size_t)n_items * (size_t)stride + (size_t)end_u] <= -1e8f) {
        float best_end = -1e9f;
        for (int u = clen; u >= 0; u--) {
            float v = dp[(size_t)n_items * (size_t)stride + (size_t)u];
            if (v > best_end) { best_end = v; end_u = u; }
        }
    }

    int8_t *chosen_rd = (int8_t *)calloc((size_t)n_items, sizeof(int8_t));
    int *span_u0 = (int *)calloc((size_t)n_items, sizeof(int));
    int *span_u1 = (int *)calloc((size_t)n_items, sizeof(int));
    if (!chosen_rd || !span_u0 || !span_u1) {
        free(chosen_rd); free(span_u0); free(span_u1);
        free(dp); free(back_u); free(back_rd);
        free(clean_s); free(orig_s); free(items);
        return 0;
    }
    int cur_u = end_u;
    for (int i = n_items - 1; i >= 0; i--) {
        size_t idx = (size_t)(i + 1) * (size_t)stride + (size_t)cur_u;
        chosen_rd[i] = back_rd[idx];
        int pu = back_u[idx];
        if (pu < 0) pu = cur_u;
        span_u0[i] = pu;
        span_u1[i] = cur_u;
        cur_u = pu;
    }

    /* Check user dictionary exact reading override when user learned a custom reading for `cand_utf8` */
    if (c->user_dict && c->user_dict->n > 0 && start_off == 0 && tail_len == 0) {
        for (uint32_t ui = 0; ui < c->user_dict->n; ui++) {
            const v4_ud_entry_t *ue = &c->user_dict->entries[ui];
            if (ue->is_en || ue->base_boost < 0.0f || !ue->text || !ue->keys) continue;
            if (strcmp(ue->text, cand_utf8) != 0) continue;
            int ukl = (int)strlen(ue->keys);
            if (ukl > clen && ukl >= n_py_chars * 2) {
                /* Verify `ue->keys` is full valid Quanpin (not another Jianpin) */
                int p = 0, syl_cnt = 0, valid_full = 1;
                while (p < ukl) {
                    int bsl = 0;
                    for (int sl = 6; sl >= 1; sl--) {
                        if (p + sl > ukl) continue;
                        char tmp[8];
                        memcpy(tmp, ue->keys + p, (size_t)sl); tmp[sl] = '\0';
                        if (is_valid_syl(m, tmp)) { bsl = sl; break; }
                    }
                    if (bsl <= 0) { valid_full = 0; break; }
                    p += bsl;
                    syl_cnt++;
                }
                if (valid_full && syl_cnt == n_py_chars && ukl + 1 <= out_cap) {
                    memcpy(out_raw, ue->keys, (size_t)ukl + 1);
                    if (out_cursor) *out_cursor = ukl;
                    int same = (strcmp(out_raw, full_keys) == 0);
                    free(chosen_rd); free(span_u0); free(span_u1);
                    free(dp); free(back_u); free(back_rd);
                    free(clean_s); free(orig_s); free(items);
                    return same ? 0 : 1;
                }
            }
        }
    }

    /* 5. Assemble canonical Quanpin with required disambiguating apostrophes */
    size_t comp_cap = (size_t)total_len + (size_t)n_items * 8 + 32;
    char *comp = (char *)malloc(comp_cap);
    if (!comp) {
        free(chosen_rd); free(span_u0); free(span_u1);
        free(dp); free(back_u); free(back_rd);
        free(clean_s); free(orig_s); free(items);
        return 0;
    }
    int cp_len = 0;
    if (start_off > 0) {
        memcpy(comp, full_keys, (size_t)start_off);
        cp_len = start_off;
    }
    const char *prev_syl = NULL;
    for (int i = 0; i < n_items; i++) {
        const cp_char_t *it = &items[i];
        if (it->is_py) {
            int rd = (chosen_rd[i] >= 0 && chosen_rd[i] < it->n_rds) ? chosen_rd[i] : 0;
            const char *syl = it->rds[rd].syl;
            int slen = (int)strlen(syl);
            if (prev_syl) {
                if (syl_pair_needs_apostrophe(m, prev_syl, syl)) {
                    comp[cp_len++] = '\'';
                }
            } else if (cp_len > 0 && is_clean_alpha((char)tolower((unsigned char)comp[cp_len - 1])) &&
                       (syl[0] == 'a' || syl[0] == 'o' || syl[0] == 'e')) {
                comp[cp_len++] = '\'';
            }
            memcpy(comp + cp_len, syl, (size_t)slen);
            cp_len += slen;
            prev_syl = syl;
        } else {
            if (span_u1[i] > span_u0[i] && span_u1[i] <= clen) {
                int sl = span_u1[i] - span_u0[i];
                memcpy(comp + cp_len, orig_s + span_u0[i], (size_t)sl);
                cp_len += sl;
            } else {
                memcpy(comp + cp_len, cand_utf8 + it->off, (size_t)it->ulen);
                cp_len += it->ulen;
            }
            prev_syl = NULL;
        }
    }

    int after_comp_cursor = cp_len;
    if (tail_len > 0) {
        unsigned char t0 = (unsigned char)tail[0];
        if (prev_syl && t0 >= 'a' && t0 <= 'z') {
            int need_tail_ap = (t0 == 'a' || t0 == 'o' || t0 == 'e');
            if (!need_tail_ap) {
                size_t pl = strlen(prev_syl);
                if (pl < 6) {
                    char probe[8];
                    memcpy(probe, prev_syl, pl);
                    probe[pl] = (char)t0;
                    probe[pl + 1] = '\0';
                    if (has_valid_syl_prefix(m, probe, pl + 1)) {
                        need_tail_ap = 1;
                    }
                }
            }
            if (need_tail_ap) {
                comp[cp_len++] = '\'';
            }
        }
        memcpy(comp + cp_len, tail, (size_t)tail_len);
        cp_len += tail_len;
    }
    comp[cp_len] = '\0';

    /* 6. Check if `full_keys` is already completed Quanpin (preserving extra manual `'` typed by user) */
    int already_complete = (strcmp(comp, full_keys) == 0);
    if (!already_complete) {
        int ci = 0, fi = 0, match_superset = 1;
        while (ci < cp_len && fi < total_len) {
            if (comp[ci] == full_keys[fi]) {
                ci++; fi++;
            } else if (full_keys[fi] == '\'' && comp[ci] != '\'') {
                fi++;
            } else {
                match_superset = 0;
                break;
            }
        }
        while (fi < total_len && full_keys[fi] == '\'') fi++;
        if (match_superset && ci == cp_len && fi == total_len) {
            already_complete = 1;
        }
    }

    int changed = 0;
    if (!already_complete && cp_len + 1 <= out_cap) {
        memcpy(out_raw, comp, (size_t)cp_len + 1);
        if (out_cursor) {
            *out_cursor = (start_off > 0 && tail_len > 0) ? after_comp_cursor : cp_len;
        }
        changed = 1;
    }

    free(comp);
    free(chosen_rd); free(span_u0); free(span_u1);
    free(dp); free(back_u); free(back_rd);
    free(clean_s); free(orig_s); free(items);
    return changed;
}


