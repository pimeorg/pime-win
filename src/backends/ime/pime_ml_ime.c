/*
 * pime_ml_ime.c - Native PIME ml.infer backend (`pime_ml_ime.dll` / `libpime_ml_ime.so`)
 *
 * Implements E:\pime\pime-core\include\pime\backend.h (`pime_ml_backend_query`) directly!
 * Drop `pime_ml_ime.dll` into PIME's `backend_dir` so ANY PIME WASM/Lua plugin can invoke
 * IME-5.5M-Nano / IME-32.5M-Pro via `ml.infer` with full per-user dynamic personalization
 * (User Lexicon + Word Bigrams + CN-EN Spacing Style + 64-dim INT8 Episodic kNN-LM Memory)
 * and automatic Cursor FIM (`before` + `after`)!
 *
 * Zero external dependencies (embedded RFC 8949 definite-length CBOR codec + ime_engine.c).
 */

#include "pime/backend.h"
#include "ime_engine.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION pime_lock_t;
static void lock_init(pime_lock_t *l) { InitializeCriticalSection(l); }
static void lock_acq(pime_lock_t *l) { EnterCriticalSection(l); }
static void lock_rel(pime_lock_t *l) { LeaveCriticalSection(l); }
#else
#include <pthread.h>
typedef pthread_mutex_t pime_lock_t;
static void lock_init(pime_lock_t *l) { pthread_mutex_init(l, NULL); }
static void lock_acq(pime_lock_t *l) { pthread_mutex_lock(l); }
static void lock_rel(pime_lock_t *l) { pthread_mutex_unlock(l); }
#endif

/* =========================================================================
 * Minimal Zero-Dependency RFC 8949 CBOR Reader & Writer
 * ========================================================================= */
typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
} cbor_r_t;

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    int overflow;
} cbor_w_t;

static int cr_head(cbor_r_t *r, uint8_t *major, uint64_t *val) {
    if (r->pos >= r->len) return 0;
    uint8_t b = r->buf[r->pos++];
    *major = b >> 5;
    uint8_t ai = b & 0x1F;
    if (ai < 24) { *val = ai; return 1; }
    if (ai == 24) { if (r->pos + 1 > r->len) return 0; *val = r->buf[r->pos++]; return 1; }
    if (ai == 25) {
        if (r->pos + 2 > r->len) return 0;
        *val = ((uint64_t)r->buf[r->pos] << 8) | r->buf[r->pos + 1]; r->pos += 2; return 1;
    }
    if (ai == 26) {
        if (r->pos + 4 > r->len) return 0;
        *val = ((uint64_t)r->buf[r->pos] << 24) | ((uint64_t)r->buf[r->pos + 1] << 16) |
               ((uint64_t)r->buf[r->pos + 2] << 8) | r->buf[r->pos + 3];
        r->pos += 4; return 1;
    }
    if (ai == 27) {
        if (r->pos + 8 > r->len) return 0;
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = (v << 8) | r->buf[r->pos++];
        *val = v; return 1;
    }
    return 0;
}

static int cr_skip(cbor_r_t *r) {
    uint8_t maj; uint64_t val;
    if (!cr_head(r, &maj, &val)) return 0;
    if (maj == 0 || maj == 1 || maj == 7) return 1;
    if (maj == 2 || maj == 3) { if (r->pos + val > r->len) return 0; r->pos += (size_t)val; return 1; }
    if (maj == 4) { for (uint64_t i = 0; i < val; i++) if (!cr_skip(r)) return 0; return 1; }
    if (maj == 5) { for (uint64_t i = 0; i < val * 2; i++) if (!cr_skip(r)) return 0; return 1; }
    if (maj == 6) return cr_skip(r);
    return 0;
}

static int cr_read_str(cbor_r_t *r, const char **out_p, size_t *out_n) {
    uint8_t maj; uint64_t val;
    /* Accept both CBOR text (maj=3) and bytes (maj=2): pime-core Lua encodes Lua strings as maj=2 */
    if (!cr_head(r, &maj, &val) || (maj != 3 && maj != 2) || r->pos + val > r->len) return 0;
    *out_p = (const char *)(r->buf + r->pos); *out_n = (size_t)val;
    r->pos += (size_t)val;
    return 1;
}

static int cr_read_bytes(cbor_r_t *r, const uint8_t **out_p, size_t *out_n) {
    uint8_t maj; uint64_t val;
    if (!cr_head(r, &maj, &val) || (maj != 2 && maj != 3) || r->pos + val > r->len) return 0;
    *out_p = r->buf + r->pos; *out_n = (size_t)val;
    r->pos += (size_t)val;
    return 1;
}

static int cr_read_num(cbor_r_t *r, double *out) {
    if (r->pos >= r->len) return 0;
    uint8_t b = r->buf[r->pos];
    uint8_t maj = b >> 5, ai = b & 0x1F;
    if (maj == 7 && ai == 26) {
        if (r->pos + 5 > r->len) return 0;
        uint32_t u = ((uint32_t)r->buf[r->pos + 1] << 24) | ((uint32_t)r->buf[r->pos + 2] << 16) |
                     ((uint32_t)r->buf[r->pos + 3] << 8) | r->buf[r->pos + 4];
        float f; memcpy(&f, &u, 4); *out = (double)f; r->pos += 5; return 1;
    }
    if (maj == 7 && ai == 27) {
        if (r->pos + 9 > r->len) return 0;
        uint64_t u = 0;
        for (int i = 1; i <= 8; i++) u = (u << 8) | r->buf[r->pos + i];
        double d; memcpy(&d, &u, 8); *out = d; r->pos += 9; return 1;
    }
    uint64_t v;
    if (!cr_head(r, &maj, &v)) return 0;
    if (maj == 0) { *out = (double)v; return 1; }
    if (maj == 1) { *out = -1.0 - (double)v; return 1; }
    if (maj == 7 && (v == 20 || v == 21)) { *out = (v == 21) ? 1.0 : 0.0; return 1; }
    return 0;
}

static int str_eq(const char *p, size_t n, const char *lit) {
    return strlen(lit) == n && memcmp(p, lit, n) == 0;
}

static char *dup_cstr(const char *p, size_t n) {
    char *s = (char *)malloc(n + 1);
    if (!s) return NULL;
    memcpy(s, p, n); s[n] = '\0';
    return s;
}

static void cw_put(cbor_w_t *w, uint8_t b) {
    if (w->pos < w->cap) w->buf[w->pos] = b;
    else w->overflow = 1;
    w->pos++;
}

static void cw_head(cbor_w_t *w, uint8_t maj, uint64_t val) {
    uint8_t m = (uint8_t)(maj << 5);
    if (val < 24) { cw_put(w, m | (uint8_t)val); }
    else if (val <= 0xFF) { cw_put(w, m | 24); cw_put(w, (uint8_t)val); }
    else if (val <= 0xFFFF) { cw_put(w, m | 25); cw_put(w, (uint8_t)(val >> 8)); cw_put(w, (uint8_t)val); }
    else if (val <= 0xFFFFFFFFULL) {
        cw_put(w, m | 26);
        cw_put(w, (uint8_t)(val >> 24)); cw_put(w, (uint8_t)(val >> 16));
        cw_put(w, (uint8_t)(val >> 8)); cw_put(w, (uint8_t)val);
    } else {
        cw_put(w, m | 27);
        for (int s = 56; s >= 0; s -= 8) cw_put(w, (uint8_t)(val >> s));
    }
}

static void cw_str(cbor_w_t *w, const char *s) {
    size_t n = strlen(s);
    cw_head(w, 3, n);
    for (size_t i = 0; i < n; i++) cw_put(w, (uint8_t)s[i]);
}

static void cw_bytes(cbor_w_t *w, const uint8_t *p, size_t n) {
    cw_head(w, 2, n);
    for (size_t i = 0; i < n; i++) cw_put(w, p[i]);
}

static void cw_f32(cbor_w_t *w, float f) {
    uint32_t u; memcpy(&u, &f, 4);
    cw_put(w, (7 << 5) | 26);
    cw_put(w, (uint8_t)(u >> 24)); cw_put(w, (uint8_t)(u >> 16));
    cw_put(w, (uint8_t)(u >> 8)); cw_put(w, (uint8_t)u);
}

static int parse_domain_str(const char *s, size_t n) {
    if (!s || n == 0) return IME_TOK_APP_IM;
    if (str_eq(s, n, "code")) return IME_TOK_APP_CODE;
    if (str_eq(s, n, "doc")) return IME_TOK_APP_DOC;
    if (str_eq(s, n, "search")) return IME_TOK_APP_SEARCH;
    return IME_TOK_APP_IM;
}

/* =========================================================================
 * Shared Read-Only Model Cache + Per-User Session Registry
 * ========================================================================= */
#define MAX_MODELS   8
#define MAX_SESSIONS 64

typedef struct {
    int used;
    char path[512];
    ime_model_t *model;
    int refcount;
} cached_model_t;

typedef struct {
    int used;
    uint64_t id;
    int model_idx;
    ime_ctx_t *ctx;
    char profile_path[512];
    /* Prefix KV-cache key: reuse hot KV cache across keystrokes when (before, after, dom) unchanged */
    char *cached_before;
    char *cached_after;
    int cached_dom;
    int cached_valid;
} backend_session_t;

static int ensure_session_ctx(backend_session_t *s, const char *before, const char *after, int dom) {
    const char *b = before ? before : "";
    const char *a = after ? after : "";
    int is_fim = (a[0] != '\0');
    if (s->cached_valid && s->cached_dom == dom &&
        s->cached_before && s->cached_after &&
        strcmp(s->cached_before, b) == 0 && strcmp(s->cached_after, a) == 0) {
        return is_fim;
    }
    if (is_fim) ime_ctx_set_fim(s->ctx, b, a, dom);
    else { ime_ctx_reset(s->ctx); ime_ctx_feed_text(s->ctx, b, dom); }
    free(s->cached_before);
    free(s->cached_after);
    s->cached_before = dup_cstr(b, strlen(b));
    s->cached_after = dup_cstr(a, strlen(a));
    s->cached_dom = dom;
    s->cached_valid = (s->cached_before != NULL && s->cached_after != NULL);
    return is_fim;
}

static int g_init = 0;
static pime_lock_t g_lock;
static cached_model_t g_models[MAX_MODELS];
static backend_session_t g_sessions[MAX_SESSIONS];
static uint64_t g_next_sid = 1;

static void ensure_init(void) {
    if (!g_init) {
        lock_init(&g_lock);
        memset(g_models, 0, sizeof(g_models));
        memset(g_sessions, 0, sizeof(g_sessions));
        g_init = 1;
    }
}

static pime_status backend_load(const uint8_t *desc, uint32_t len, uint64_t *out_session) {
    if (!desc || len == 0 || !out_session) return PIME_INVALID;
    ensure_init();

    cbor_r_t r = {desc, len, 0};
    uint8_t maj; uint64_t n_pairs;
    if (!cr_head(&r, &maj, &n_pairs) || maj != 5) return PIME_INVALID;

    char model_path[512] = {0};
    char profile_path[512] = {0};

    for (uint64_t i = 0; i < n_pairs; i++) {
        const char *k; size_t kn;
        if (!cr_read_str(&r, &k, &kn)) return PIME_INVALID;
        if (str_eq(k, kn, "path") || str_eq(k, kn, "model_path") || str_eq(k, kn, "model_id")) {
            const char *v; size_t vn;
            if (!cr_read_str(&r, &v, &vn) || vn >= sizeof(model_path)) return PIME_INVALID;
            memcpy(model_path, v, vn); model_path[vn] = '\0';
        } else if (str_eq(k, kn, "profile_path")) {
            const char *v; size_t vn;
            if (!cr_read_str(&r, &v, &vn) || vn >= sizeof(profile_path)) return PIME_INVALID;
            memcpy(profile_path, v, vn); profile_path[vn] = '\0';
        } else if (str_eq(k, kn, "options")) {
            uint8_t om; uint64_t oc;
            if (!cr_head(&r, &om, &oc)) return PIME_INVALID;
            if (om == 5) {
                for (uint64_t j = 0; j < oc; j++) {
                    const char *ok; size_t okn;
                    if (!cr_read_str(&r, &ok, &okn)) return PIME_INVALID;
                    if (str_eq(ok, okn, "profile_path")) {
                        const char *ov; size_t ovn;
                        if (!cr_read_str(&r, &ov, &ovn) || ovn >= sizeof(profile_path)) return PIME_INVALID;
                        memcpy(profile_path, ov, ovn); profile_path[ovn] = '\0';
                    } else {
                        if (!cr_skip(&r)) return PIME_INVALID;
                    }
                }
            } else {
                /* non-map options: rewind not needed, only skip if compound */
                if (om == 2 || om == 3) { if (r.pos + oc > r.len) return PIME_INVALID; r.pos += (size_t)oc; }
                else if (om == 4) { for (uint64_t j = 0; j < oc; j++) if (!cr_skip(&r)) return PIME_INVALID; }
            }
        } else {
            if (!cr_skip(&r)) return PIME_INVALID;
        }
    }
    if (!model_path[0]) return PIME_INVALID;

    lock_acq(&g_lock);
    int midx = -1;
    for (int i = 0; i < MAX_MODELS; i++) {
        if (g_models[i].used && strcmp(g_models[i].path, model_path) == 0) { midx = i; break; }
    }
    if (midx < 0) {
        for (int i = 0; i < MAX_MODELS; i++) if (!g_models[i].used) { midx = i; break; }
        if (midx < 0) { lock_rel(&g_lock); return PIME_FULL; }
        ime_model_t *m = ime_model_load_file(model_path);
        if (!m) { lock_rel(&g_lock); return PIME_NOT_FOUND; }
        g_models[midx].used = 1;
        snprintf(g_models[midx].path, sizeof(g_models[midx].path), "%s", model_path);
        g_models[midx].model = m;
        g_models[midx].refcount = 0;
    }

    int sidx = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) if (!g_sessions[i].used) { sidx = i; break; }
    if (sidx < 0) { lock_rel(&g_lock); return PIME_FULL; }

    ime_ctx_t *ctx = ime_ctx_create(g_models[midx].model);
    if (!ctx) { lock_rel(&g_lock); return PIME_NO_MEMORY; }
    if (profile_path[0]) ime_user_profile_load_file(ctx, profile_path);

    g_models[midx].refcount++;
    g_sessions[sidx].used = 1;
    g_sessions[sidx].id = g_next_sid++;
    g_sessions[sidx].model_idx = midx;
    g_sessions[sidx].ctx = ctx;
    g_sessions[sidx].cached_before = NULL;
    g_sessions[sidx].cached_after = NULL;
    g_sessions[sidx].cached_dom = 0;
    g_sessions[sidx].cached_valid = 0;
    snprintf(g_sessions[sidx].profile_path, sizeof(g_sessions[sidx].profile_path), "%s", profile_path);
    *out_session = g_sessions[sidx].id;
    lock_rel(&g_lock);
    return PIME_OK;
}

static pime_status backend_free(uint64_t sid) {
    ensure_init();
    lock_acq(&g_lock);
    int sidx = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) if (g_sessions[i].used && g_sessions[i].id == sid) { sidx = i; break; }
    if (sidx < 0) { lock_rel(&g_lock); return PIME_NOT_FOUND; }

    if (g_sessions[sidx].profile_path[0]) {
        ime_user_profile_save_file(g_sessions[sidx].ctx, g_sessions[sidx].profile_path);
    }
    ime_ctx_free(g_sessions[sidx].ctx);
    free(g_sessions[sidx].cached_before); g_sessions[sidx].cached_before = NULL;
    free(g_sessions[sidx].cached_after);  g_sessions[sidx].cached_after = NULL;
    g_sessions[sidx].cached_valid = 0;
    int midx = g_sessions[sidx].model_idx;
    g_sessions[sidx].used = 0;
    if (midx >= 0 && g_models[midx].used) {
        g_models[midx].refcount--;
        if (g_models[midx].refcount <= 0) {
            ime_model_free(g_models[midx].model);
            g_models[midx].used = 0;
        }
    }
    lock_rel(&g_lock);
    return PIME_OK;
}

static pime_status backend_cancel(uint64_t job) { (void)job; return PIME_OK; }

static pime_status backend_run(
    uint64_t sid,
    const uint8_t *in_data,
    uint32_t in_len,
    uint8_t *out_data,
    uint32_t out_cap,
    uint32_t *out_len
) {
    if (!in_data || in_len == 0 || !out_len) return PIME_INVALID;
    ensure_init();

    lock_acq(&g_lock);
    backend_session_t *sess = NULL;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].used && g_sessions[i].id == sid) { sess = &g_sessions[i]; break; }
    }
    if (!sess) { lock_rel(&g_lock); return PIME_STALE; }
    ime_ctx_t *ctx = sess->ctx;

    cbor_r_t r = {in_data, in_len, 0};
    uint8_t maj; uint64_t np;
    if (!cr_head(&r, &maj, &np) || maj != 5) { lock_rel(&g_lock); return PIME_INVALID; }

    char op[32] = {0};
    char *before = NULL, *after = NULL, *committed = NULL, *prev_word = NULL, *tsv = NULL;
    size_t tsv_len = 0;
    const uint8_t *prof_in = NULL; size_t prof_in_len = 0;
    int dom = IME_TOK_APP_IM;
    int top_k = 5, ghost_toks = 4, use_user = 1, clear_flag = 0;
    float length_penalty = 0.65f, alpha_lm = 1.0f, alpha_base = 0.35f, space_pref_set = -2.0f;

    char *cands[64]; int n_cands = 0;
    float base_scores[64]; int n_base = 0;

    for (uint64_t i = 0; i < np; i++) {
        const char *k; size_t kn;
        if (!cr_read_str(&r, &k, &kn)) { goto bad_input; }
        if (str_eq(k, kn, "op")) {
            const char *v; size_t vn;
            if (!cr_read_str(&r, &v, &vn) || vn >= sizeof(op)) goto bad_input;
            memcpy(op, v, vn); op[vn] = '\0';
        } else if (str_eq(k, kn, "before")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto bad_input;
            before = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "after")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto bad_input;
            after = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "committed")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto bad_input;
            committed = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "prev_word")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto bad_input;
            prev_word = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "domain")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto bad_input;
            dom = parse_domain_str(v, vn);
        } else if (str_eq(k, kn, "tsv")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto bad_input;
            tsv = dup_cstr(v, vn); tsv_len = vn;
        } else if (str_eq(k, kn, "profile")) {
            if (!cr_read_bytes(&r, &prof_in, &prof_in_len)) goto bad_input;
        } else if (str_eq(k, kn, "top_k")) {
            double d; if (!cr_read_num(&r, &d)) goto bad_input; top_k = (int)d;
        } else if (str_eq(k, kn, "ghost_tokens")) {
            double d; if (!cr_read_num(&r, &d)) goto bad_input; ghost_toks = (int)d;
        } else if (str_eq(k, kn, "use_user")) {
            double d; if (!cr_read_num(&r, &d)) goto bad_input; use_user = (d != 0.0);
        } else if (str_eq(k, kn, "clear")) {
            double d; if (!cr_read_num(&r, &d)) goto bad_input; clear_flag = (d != 0.0);
        } else if (str_eq(k, kn, "length_penalty")) {
            double d; if (!cr_read_num(&r, &d)) goto bad_input; length_penalty = (float)d;
        } else if (str_eq(k, kn, "alpha_lm")) {
            double d; if (!cr_read_num(&r, &d)) goto bad_input; alpha_lm = (float)d;
        } else if (str_eq(k, kn, "alpha_base")) {
            double d; if (!cr_read_num(&r, &d)) goto bad_input; alpha_base = (float)d;
        } else if (str_eq(k, kn, "space_pref")) {
            double d; if (!cr_read_num(&r, &d)) goto bad_input; space_pref_set = (float)d;
        } else if (str_eq(k, kn, "candidates")) {
            uint8_t am; uint64_t ac;
            if (!cr_head(&r, &am, &ac) || am != 4) goto bad_input;
            for (uint64_t j = 0; j < ac; j++) {
                const char *v; size_t vn;
                if (!cr_read_str(&r, &v, &vn)) goto bad_input;
                if (n_cands < 64) cands[n_cands++] = dup_cstr(v, vn);
            }
        } else if (str_eq(k, kn, "base_scores")) {
            uint8_t am; uint64_t ac;
            if (!cr_head(&r, &am, &ac) || am != 4) goto bad_input;
            for (uint64_t j = 0; j < ac; j++) {
                double d; if (!cr_read_num(&r, &d)) goto bad_input;
                if (n_base < 64) base_scores[n_base++] = (float)d;
            }
        } else if (str_eq(k, kn, "words")) {
            uint8_t am; uint64_t ac;
            if (!cr_head(&r, &am, &ac) || am != 4) goto bad_input;
            for (uint64_t j = 0; j < ac; j++) {
                uint8_t mm; uint64_t mc;
                if (!cr_head(&r, &mm, &mc) || mm != 5) goto bad_input;
                char *wt = NULL; float ww = 1.0f; uint16_t wm = IME_DOM_ALL;
                for (uint64_t m = 0; m < mc; m++) {
                    const char *mk; size_t mkn; if (!cr_read_str(&r, &mk, &mkn)) { free(wt); goto bad_input; }
                    if (str_eq(mk, mkn, "text") || str_eq(mk, mkn, "word")) {
                        const char *mv; size_t mvn; if (!cr_read_str(&r, &mv, &mvn)) { free(wt); goto bad_input; }
                        wt = dup_cstr(mv, mvn);
                    } else if (str_eq(mk, mkn, "weight") || str_eq(mk, mkn, "count")) {
                        double d; if (!cr_read_num(&r, &d)) { free(wt); goto bad_input; }
                        ww = (float)d;
                    } else if (str_eq(mk, mkn, "domain")) {
                        const char *mv; size_t mvn; if (!cr_read_str(&r, &mv, &mvn)) { free(wt); goto bad_input; }
                        int did = parse_domain_str(mv, mvn);
                        wm = (did == IME_TOK_APP_CODE) ? IME_DOM_CODE : (did == IME_TOK_APP_DOC ? IME_DOM_DOC : IME_DOM_IM);
                    } else { if (!cr_skip(&r)) { free(wt); goto bad_input; } }
                }
                if (wt) { ime_user_lexicon_upsert(ctx, wt, ww, wm); free(wt); }
            }
        } else if (str_eq(k, kn, "bigrams")) {
            uint8_t am; uint64_t ac;
            if (!cr_head(&r, &am, &ac) || am != 4) goto bad_input;
            for (uint64_t j = 0; j < ac; j++) {
                uint8_t mm; uint64_t mc;
                if (!cr_head(&r, &mm, &mc) || mm != 5) goto bad_input;
                char *pw = NULL, *nw = NULL; float ww = 1.0f;
                for (uint64_t m = 0; m < mc; m++) {
                    const char *mk; size_t mkn; if (!cr_read_str(&r, &mk, &mkn)) { free(pw); free(nw); goto bad_input; }
                    if (str_eq(mk, mkn, "prev")) {
                        const char *mv; size_t mvn; if (!cr_read_str(&r, &mv, &mvn)) { free(pw); free(nw); goto bad_input; }
                        pw = dup_cstr(mv, mvn);
                    } else if (str_eq(mk, mkn, "next")) {
                        const char *mv; size_t mvn; if (!cr_read_str(&r, &mv, &mvn)) { free(pw); free(nw); goto bad_input; }
                        nw = dup_cstr(mv, mvn);
                    } else if (str_eq(mk, mkn, "weight") || str_eq(mk, mkn, "count")) {
                        double d; if (!cr_read_num(&r, &d)) { free(pw); free(nw); goto bad_input; }
                        ww = (float)d;
                    } else { if (!cr_skip(&r)) { free(pw); free(nw); goto bad_input; } }
                }
                if (pw && nw) ime_user_bigram_upsert(ctx, pw, nw, ww);
                free(pw); free(nw);
            }
        } else {
            if (!cr_skip(&r)) goto bad_input;
        }
    }

    cbor_w_t w = {out_data, out_cap, 0, 0};

    if (strcmp(op, "score") == 0) {
        int is_fim = ensure_session_ctx(sess, before, after, dom);

        float scores[64] = {0};
        if (n_cands > 0) {
            ime_score_candidates(ctx, (const char **)cands, n_cands, length_penalty, use_user, scores);
            /* Optional fusion with upstream PIME pime-pinyin-rank base scores.
             * Note: pime-pinyin-translate emits millibit log2 scores (1000 * log2(freq)),
             * so linear min-max normalization preserves exact log-probability differences. */
            if (n_base == n_cands && alpha_base > 0.0f) {
                float bmax = base_scores[0], bmin = base_scores[0], b2 = -1e30f;
                for (int i = 1; i < n_cands; i++) {
                    if (base_scores[i] > bmax) { b2 = bmax; bmax = base_scores[i]; }
                    else if (base_scores[i] > b2) { b2 = base_scores[i]; }
                    if (base_scores[i] < bmin) bmin = base_scores[i];
                }
                /* Clamp single-candidate rank spikes (e.g. pinyin-rank pick/recency boost)
                 * so they cannot squash all other dictionary candidates to 0. */
                float bcap = bmax;
                if (n_cands >= 3 && b2 > bmin && (bmax - b2) > 2500.0f) {
                    bcap = b2 + 2500.0f;
                }
                float span = (bcap - bmin) > 1e-5f ? (bcap - bmin) : 1.0f;
                for (int i = 0; i < n_cands; i++) {
                    float bv = base_scores[i] > bcap ? bcap : base_scores[i];
                    float bn = (bv - bmin) / span; /* [0, 1] */
                    scores[i] = alpha_lm * scores[i] + alpha_base * (bn * 2.2f);
                }
            }
        }
        int order[64];
        for (int i = 0; i < n_cands; i++) order[i] = i;
        for (int i = 1; i < n_cands; i++) {
            int cur = order[i], j = i;
            while (j > 0 && scores[order[j - 1]] < scores[cur]) { order[j] = order[j - 1]; j--; }
            order[j] = cur;
        }
        ime_user_stats_t st; ime_user_get_stats(ctx, &st);
        cw_head(&w, 5, 4);
        cw_str(&w, "scores"); cw_head(&w, 4, (uint64_t)n_cands);
        for (int i = 0; i < n_cands; i++) cw_f32(&w, scores[i]);
        cw_str(&w, "order"); cw_head(&w, 4, (uint64_t)n_cands);
        for (int i = 0; i < n_cands; i++) cw_head(&w, 0, (uint64_t)order[i]);
        cw_str(&w, "mode"); cw_str(&w, is_fim ? "fim" : "causal");
        cw_str(&w, "space_pref"); cw_f32(&w, st.cn_en_space_pref);
    } else if (strcmp(op, "predict") == 0) {
        int is_fim = ensure_session_ctx(sess, before, after, dom);

        if (top_k < 1) top_k = 1;
        if (top_k > 16) top_k = 16;
        ime_pred_t preds[16];
        int np_out = use_user
            ? ime_predict_personalized(ctx, prev_word, top_k, preds)
            : ime_predict_next(ctx, top_k, preds, 0);
        char ghost[128] = {0};
        if (ghost_toks > 0) ime_predict_ghost(ctx, ghost_toks, ghost, sizeof(ghost));

        cw_head(&w, 5, 3);
        cw_str(&w, "items"); cw_head(&w, 4, (uint64_t)np_out);
        for (int i = 0; i < np_out; i++) {
            cw_head(&w, 5, 3);
            cw_str(&w, "text"); cw_str(&w, preds[i].text);
            cw_str(&w, "score"); cw_f32(&w, preds[i].prob);
            cw_str(&w, "source"); cw_str(&w, preds[i].source);
        }
        cw_str(&w, "ghost"); cw_str(&w, ghost);
        cw_str(&w, "mode"); cw_str(&w, is_fim ? "fim" : "causal");
    } else if (strcmp(op, "observe") == 0) {
        (void)ensure_session_ctx(sess, before, after, dom);
        if (committed && committed[0]) ime_user_observe_commit(ctx, prev_word, committed, dom);
        ime_user_stats_t st; ime_user_get_stats(ctx, &st);
        cw_head(&w, 5, 4);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, st.lexicon_count);
        cw_str(&w, "word_bigram_count"); cw_head(&w, 0, st.word_bigram_count);
        cw_str(&w, "knn_count"); cw_head(&w, 0, st.knn_count);
        cw_str(&w, "space_pref"); cw_f32(&w, st.cn_en_space_pref);
    } else if (strcmp(op, "undo") == 0) {
        int rc = ime_user_undo_last_commit(ctx);
        cw_head(&w, 5, 1);
        cw_str(&w, "ok"); cw_put(&w, rc == 0 ? 0xF5 : 0xF4);
    } else if (strcmp(op, "lexicon_sync") == 0) {
        if (clear_flag) ime_user_cache_clear(ctx);
        if (space_pref_set >= -1.0f) ime_user_set_space_pref(ctx, space_pref_set);
        int added = (tsv && tsv_len > 0) ? ime_user_lexicon_import_tsv(ctx, tsv, tsv_len) : 0;
        ime_user_stats_t st; ime_user_get_stats(ctx, &st);
        cw_head(&w, 5, 4);
        cw_str(&w, "imported_tsv"); cw_head(&w, 0, (uint64_t)added);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, st.lexicon_count);
        cw_str(&w, "word_bigram_count"); cw_head(&w, 0, st.word_bigram_count);
        cw_str(&w, "knn_count"); cw_head(&w, 0, st.knn_count);
    } else if (strcmp(op, "profile_export") == 0) {
        size_t psz = ime_user_profile_export(ctx, NULL, 0);
        uint8_t *pbuf = (uint8_t *)malloc(psz ? psz : 1);
        size_t written = ime_user_profile_export(ctx, pbuf, psz);
        ime_user_stats_t st; ime_user_get_stats(ctx, &st);
        cw_head(&w, 5, 4);
        cw_str(&w, "profile"); cw_bytes(&w, pbuf, written);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, st.lexicon_count);
        cw_str(&w, "knn_count"); cw_head(&w, 0, st.knn_count);
        cw_str(&w, "space_pref"); cw_f32(&w, st.cn_en_space_pref);
        free(pbuf);
    } else if (strcmp(op, "profile_import") == 0) {
        int rc = (prof_in && prof_in_len > 0) ? ime_user_profile_import(ctx, prof_in, prof_in_len) : -1;
        cw_head(&w, 5, 1);
        cw_str(&w, "ok"); cw_put(&w, rc == 0 ? 0xF5 : 0xF4);
    } else {
        goto bad_input;
    }

    for (int i = 0; i < n_cands; i++) free(cands[i]);
    free(before); free(after); free(committed); free(prev_word); free(tsv);
    lock_rel(&g_lock);

    *out_len = (uint32_t)w.pos;
    return w.overflow ? PIME_BUFFER_TOO_SMALL : PIME_OK;

bad_input:
    for (int i = 0; i < n_cands; i++) free(cands[i]);
    free(before); free(after); free(committed); free(prev_word); free(tsv);
    lock_rel(&g_lock);
    return PIME_INVALID;
}

PIME_API pime_status pime_ml_backend_query(uint32_t abi_major, pime_ml_backend *out) {
    if (abi_major != PIME_ABI_MAJOR || !out || out->size < sizeof(pime_ml_backend)) return PIME_INVALID;
    out->version = PIME_ABI_MAJOR;
    out->load = backend_load;
    out->run = backend_run;
    out->cancel = backend_cancel;
    out->free = backend_free;
    return PIME_OK;
}
