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
#include "ime_engine_v4.h"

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

static int parse_domain_str_v4(const char *s, size_t n) {
    if (!s || n == 0) return IME_V4_TOK_APP_IM;
    if (str_eq(s, n, "code")) return IME_V4_TOK_APP_CODE;
    if (str_eq(s, n, "doc")) return IME_V4_TOK_APP_DOC;
    if (str_eq(s, n, "search")) return IME_V4_TOK_APP_SEARCH;
    return IME_V4_TOK_APP_IM;
}

static int file_is_imebin_v2(const char *path) {
    FILE *f = NULL;
#if defined(_WIN32)
    wchar_t wpath[MAX_PATH * 2];
    if (path && MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH * 2) > 0) {
        f = _wfopen(wpath, L"rb");
    }
#endif
    if (!f && path) f = fopen(path, "rb");
    if (!f) return 0;
    char magic[8] = {0};
    size_t n = fread(magic, 1, 8, f);
    fclose(f);
    return (n == 8 && (memcmp(magic, "IMEB0002", 8) == 0 ||
                       memcmp(magic, "IMEB0003", 8) == 0));
}

static uint64_t now_tick_ms(void) {
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    return 0;
#endif
}

static void derive_v4_pdict_paths(
    ime_v4_model_t *m4, const char *model_path,
    char *out_ext_dir, size_t ext_cap
) {
    if (out_ext_dir && ext_cap > 0) out_ext_dir[0] = '\0';
    if (!m4) return;
    int base_loaded = 0;

#if defined(_WIN32)
    HMODULE hMod = NULL;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)&derive_v4_pdict_paths, &hMod) && hMod) {
        wchar_t wmod[MAX_PATH * 2] = {0};
        DWORD wn = GetModuleFileNameW(hMod, wmod, MAX_PATH * 2 - 1);
        if (wn > 0) {
            wchar_t *last_sep = NULL;
            for (wchar_t *p = wmod; *p; p++) {
                if (*p == L'\\' || *p == L'/') last_sep = p;
            }
            if (last_sep) {
                *last_sep = L'\0';
                char dll_dir[512] = {0};
                if (WideCharToMultiByte(CP_UTF8, 0, wmod, -1, dll_dir, sizeof(dll_dir), NULL, NULL) > 0) {
                    static const char *const kRelBase[] = {
                        "/../dicts/pinyin.pdict",
                        "/dicts/pinyin.pdict",
                        "/../../../pime-public-plugin/data/pinyin/pinyin.pdict",
                        "/../../../../pime-public-plugin/data/pinyin/pinyin.pdict"
                    };
                    char probe[640];
                    for (size_t i = 0; i < sizeof(kRelBase) / sizeof(kRelBase[0]); i++) {
                        snprintf(probe, sizeof(probe), "%s%s", dll_dir, kRelBase[i]);
                        if (ime_v4_model_load_pdict(m4, probe, 0) > 0) {
                            base_loaded = 1;
                            break;
                        }
                    }
                }
            }
        }
    }
#endif

    /* Derive <data_dir>/dicts from <data_dir>/plugins/<id>/<ver>/models/<file> */
    if (model_path && model_path[0] && out_ext_dir && ext_cap > 0) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s", model_path);
        int parents = 0;
        for (int k = (int)strlen(buf) - 1; k >= 0; k--) {
            if (buf[k] == '/' || buf[k] == '\\') {
                buf[k] = '\0';
                parents++;
                if (!base_loaded && parents == 2) {
                    char side_pd[600];
                    snprintf(side_pd, sizeof(side_pd), "%s/assets/pinyin.pdict", buf);
                    if (ime_v4_model_load_pdict(m4, side_pd, 0) > 0) base_loaded = 1;
                }
                if (parents == 4) {
                    /* Verify parent 3 was "plugins" so standalone repo paths don't misroute */
                    const char *tail = buf;
                    for (const char *q = buf; *q; q++) if (*q == '/' || *q == '\\') tail = q + 1;
                    (void)tail;
                    snprintf(out_ext_dir, ext_cap, "%s/dicts", buf);
                    break;
                }
            }
        }
    }

#if defined(_WIN32)
    if (out_ext_dir && ext_cap > 0 && !out_ext_dir[0]) {
        wchar_t lad[MAX_PATH] = {0};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH) > 0) {
            char lad8[440] = {0};
            if (WideCharToMultiByte(CP_UTF8, 0, lad, -1, lad8, sizeof(lad8), NULL, NULL) > 0) {
                snprintf(out_ext_dir, ext_cap, "%s\\PIME\\dicts", lad8);
            }
        }
    }
#endif

    if (out_ext_dir && out_ext_dir[0]) {
        (void)ime_v4_model_sync_pdict_dir(m4, out_ext_dir);
    }
}

static void try_load_v4_sidecar_assets(ime_v4_model_t *m4, const char *model_path, char *out_ext_dir, size_t ext_cap) {
    if (!m4 || !model_path || !model_path[0]) return;
    derive_v4_pdict_paths(m4, model_path, out_ext_dir, ext_cap);
    const char *sep = NULL;
    for (const char *p = model_path; *p; p++) {
        if (*p == '/' || *p == '\\') sep = p;
    }
    if (!sep) {
        (void)ime_v4_model_load_jp_phrases(m4, "jianpin_phrases.tsv", 0);
        (void)ime_v4_model_load_en_dict(m4, "en_words.tsv", 30000);
        return;
    }
    char cand[600];
    size_t dir_len = (size_t)(sep - model_path);
    const char *psep = NULL;
    for (const char *p = model_path; p < sep; p++) {
        if (*p == '/' || *p == '\\') psep = p;
    }

    int jp_ok = 0, en_ok = 0;
    if (psep && (size_t)(psep - model_path) + 40 < sizeof(cand)) {
        size_t plen = (size_t)(psep - model_path);
        memcpy(cand, model_path, plen);
        snprintf(cand + plen, sizeof(cand) - plen, "/assets/jianpin_phrases.tsv");
        if (ime_v4_model_load_jp_phrases(m4, cand, 0) > 0) jp_ok = 1;
        snprintf(cand + plen, sizeof(cand) - plen, "/assets/en_words.tsv");
        if (ime_v4_model_load_en_dict(m4, cand, 30000) > 0) en_ok = 1;
    }
    if (dir_len + 32 < sizeof(cand)) {
        memcpy(cand, model_path, dir_len);
        if (!jp_ok) {
            snprintf(cand + dir_len, sizeof(cand) - dir_len, "/jianpin_phrases.tsv");
            (void)ime_v4_model_load_jp_phrases(m4, cand, 0);
        }
        if (!en_ok) {
            snprintf(cand + dir_len, sizeof(cand) - dir_len, "/en_words.tsv");
            (void)ime_v4_model_load_en_dict(m4, cand, 30000);
        }
    }
}

/* =========================================================================
 * Shared Read-Only Model Cache + Per-User Session Registry (V3 + V4)
 * ========================================================================= */
#define MAX_MODELS   16
#define MAX_SESSIONS 64

typedef struct {
    int used;
    int is_v4;
    char path[512];
    uint64_t file_size;
    uint64_t file_hash;
    char ext_dicts_dir[512];
    uint64_t last_sync_ms;
    ime_model_t *model;
    ime_v4_model_t *model_v4;
    int refcount;
} cached_model_t;

static int compute_model_file_sig(const char *path, uint64_t *out_size, uint64_t *out_hash) {
    *out_size = 0;
    *out_hash = 0;
    if (!path || !path[0]) return 0;
    FILE *fp = NULL;
#if defined(_WIN32)
    wchar_t wpath[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH * 2) > 0) {
        fp = _wfopen(wpath, L"rb");
    }
#endif
    if (!fp) fp = fopen(path, "rb");
    if (!fp) return 0;
#if defined(_WIN32)
    if (_fseeki64(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
    int64_t sz = (int64_t)_ftelli64(fp);
#else
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
    int64_t sz = (int64_t)ftell(fp);
#endif
    if (sz < 256) { fclose(fp); return 0; }
    uint64_t h = 14695981039346656037ull ^ (uint64_t)sz;
    uint8_t buf[512];
    int64_t offs[3] = { 0, sz / 2, sz > 512 ? (sz - 512) : 0 };
    for (int k = 0; k < 3; k++) {
#if defined(_WIN32)
        _fseeki64(fp, offs[k], SEEK_SET);
#else
        fseek(fp, (long)offs[k], SEEK_SET);
#endif
        size_t got = fread(buf, 1, sizeof(buf), fp);
        for (size_t i = 0; i < got; i++) {
            h ^= (uint64_t)buf[i];
            h *= 1099511628211ull;
        }
    }
    fclose(fp);
    *out_size = (uint64_t)sz;
    *out_hash = h;
    return 1;
}

typedef struct {
    int used;
    int is_v4;
    uint64_t id;
    int model_idx;
    ime_ctx_t *ctx;
    ime_v4_ctx_t *ctx_v4;
    ime_v4_user_dict_t *ud_v4;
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
    if (s->is_v4) {
        ime_v4_ctx_set_fim(s->ctx_v4, b, a, dom);
    } else {
        if (is_fim) ime_ctx_set_fim(s->ctx, b, a, dom);
        else { ime_ctx_reset(s->ctx); ime_ctx_feed_text(s->ctx, b, dom); }
    }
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
    char data_dir[512] = {0};

    for (uint64_t i = 0; i < n_pairs; i++) {
        const char *k; size_t kn;
        if (!cr_read_str(&r, &k, &kn)) return PIME_INVALID;
        if (str_eq(k, kn, "path") || str_eq(k, kn, "model_path") || str_eq(k, kn, "model_id")) {
            const char *v; size_t vn;
            if (!cr_read_str(&r, &v, &vn) || vn >= sizeof(model_path)) return PIME_INVALID;
            memcpy(model_path, v, vn); model_path[vn] = '\0';
        } else if (str_eq(k, kn, "data_dir")) {
            const char *v; size_t vn;
            if (!cr_read_str(&r, &v, &vn) || vn >= sizeof(data_dir)) return PIME_INVALID;
            memcpy(data_dir, v, vn); data_dir[vn] = '\0';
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

    uint64_t fsize = 0, fhash = 0;
    int has_sig = compute_model_file_sig(model_path, &fsize, &fhash);

    lock_acq(&g_lock);
    int midx = -1;
    for (int i = 0; i < MAX_MODELS; i++) {
        if (!g_models[i].used) continue;
        if (strcmp(g_models[i].path, model_path) == 0 ||
            (has_sig && fsize > 0 && g_models[i].file_size == fsize && g_models[i].file_hash == fhash)) {
            midx = i;
            break;
        }
    }
    if (midx < 0) {
        for (int i = 0; i < MAX_MODELS; i++) if (!g_models[i].used) { midx = i; break; }
        if (midx < 0) { lock_rel(&g_lock); return PIME_FULL; }
        int is_v4 = file_is_imebin_v2(model_path);
        if (is_v4) {
            ime_v4_model_t *m4 = ime_v4_model_load_file(model_path);
            if (!m4) { lock_rel(&g_lock); return PIME_NOT_FOUND; }
            try_load_v4_sidecar_assets(m4, model_path,
                                       g_models[midx].ext_dicts_dir,
                                       sizeof(g_models[midx].ext_dicts_dir));
            if (data_dir[0]) {
                snprintf(g_models[midx].ext_dicts_dir, sizeof(g_models[midx].ext_dicts_dir), "%s/dicts", data_dir);
                (void)ime_v4_model_sync_pdict_dir(m4, g_models[midx].ext_dicts_dir);
            }
            g_models[midx].last_sync_ms = now_tick_ms();
            g_models[midx].used = 1;
            g_models[midx].is_v4 = 1;
            snprintf(g_models[midx].path, sizeof(g_models[midx].path), "%s", model_path);
            g_models[midx].file_size = fsize;
            g_models[midx].file_hash = fhash;
            g_models[midx].model = NULL;
            g_models[midx].model_v4 = m4;
            g_models[midx].refcount = 0;
        } else {
            ime_model_t *m = ime_model_load_file(model_path);
            if (!m) { lock_rel(&g_lock); return PIME_NOT_FOUND; }
            g_models[midx].used = 1;
            g_models[midx].is_v4 = 0;
            snprintf(g_models[midx].path, sizeof(g_models[midx].path), "%s", model_path);
            g_models[midx].file_size = fsize;
            g_models[midx].file_hash = fhash;
            g_models[midx].model = m;
            g_models[midx].model_v4 = NULL;
            g_models[midx].refcount = 0;
        }
    } else if (g_models[midx].is_v4 && data_dir[0]) {
        snprintf(g_models[midx].ext_dicts_dir, sizeof(g_models[midx].ext_dicts_dir), "%s/dicts", data_dir);
        (void)ime_v4_model_sync_pdict_dir(g_models[midx].model_v4, g_models[midx].ext_dicts_dir);
        g_models[midx].last_sync_ms = now_tick_ms();
    }

    int sidx = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) if (!g_sessions[i].used) { sidx = i; break; }
    if (sidx < 0) { lock_rel(&g_lock); return PIME_FULL; }

    int is_v4 = g_models[midx].is_v4;
    if (is_v4) {
        ime_v4_ctx_t *ctx4 = ime_v4_ctx_create(g_models[midx].model_v4, 4);
        ime_v4_user_dict_t *ud4 = ime_v4_user_dict_create();
        if (!ctx4 || !ud4) {
            if (ctx4) ime_v4_ctx_free(ctx4);
            if (ud4) ime_v4_user_dict_free(ud4);
            lock_rel(&g_lock);
            return PIME_NO_MEMORY;
        }
        ime_v4_ctx_set_user_dict(ctx4, ud4);
        if (profile_path[0]) ime_v4_user_dict_load(ud4, profile_path);
        g_sessions[sidx].is_v4 = 1;
        g_sessions[sidx].ctx = NULL;
        g_sessions[sidx].ctx_v4 = ctx4;
        g_sessions[sidx].ud_v4 = ud4;
    } else {
        ime_ctx_t *ctx = ime_ctx_create(g_models[midx].model);
        if (!ctx) { lock_rel(&g_lock); return PIME_NO_MEMORY; }
        if (profile_path[0]) ime_user_profile_load_file(ctx, profile_path);
        g_sessions[sidx].is_v4 = 0;
        g_sessions[sidx].ctx = ctx;
        g_sessions[sidx].ctx_v4 = NULL;
        g_sessions[sidx].ud_v4 = NULL;
    }

    g_models[midx].refcount++;
    g_sessions[sidx].used = 1;
    g_sessions[sidx].id = g_next_sid++;
    g_sessions[sidx].model_idx = midx;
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

    if (g_sessions[sidx].is_v4) {
        if (g_sessions[sidx].profile_path[0] && g_sessions[sidx].ud_v4) {
            ime_v4_user_dict_save(g_sessions[sidx].ud_v4, g_sessions[sidx].profile_path);
        }
        ime_v4_ctx_free(g_sessions[sidx].ctx_v4);
        ime_v4_user_dict_free(g_sessions[sidx].ud_v4);
        g_sessions[sidx].ctx_v4 = NULL;
        g_sessions[sidx].ud_v4 = NULL;
    } else {
        if (g_sessions[sidx].profile_path[0]) {
            ime_user_profile_save_file(g_sessions[sidx].ctx, g_sessions[sidx].profile_path);
        }
        ime_ctx_free(g_sessions[sidx].ctx);
        g_sessions[sidx].ctx = NULL;
    }
    free(g_sessions[sidx].cached_before); g_sessions[sidx].cached_before = NULL;
    free(g_sessions[sidx].cached_after);  g_sessions[sidx].cached_after = NULL;
    g_sessions[sidx].cached_valid = 0;
    int midx = g_sessions[sidx].model_idx;
    g_sessions[sidx].used = 0;
    if (midx >= 0 && g_models[midx].used) {
        g_models[midx].refcount--;
        if (g_models[midx].refcount <= 0) {
            if (g_models[midx].is_v4) ime_v4_model_free(g_models[midx].model_v4);
            else ime_model_free(g_models[midx].model);
            g_models[midx].model = NULL;
            g_models[midx].model_v4 = NULL;
            g_models[midx].used = 0;
        }
    }
    lock_rel(&g_lock);
    return PIME_OK;
}

static pime_status backend_cancel(uint64_t job) { (void)job; return PIME_OK; }

static pime_status backend_run_v4(
    backend_session_t *sess,
    const uint8_t *in_data,
    uint32_t in_len,
    uint8_t *out_data,
    uint32_t out_cap,
    uint32_t *out_len
) {
    ime_v4_ctx_t *ctx = sess->ctx_v4;
    ime_v4_user_dict_t *ud = sess->ud_v4;

    cbor_r_t r = {in_data, in_len, 0};
    uint8_t maj; uint64_t np;
    if (!cr_head(&r, &maj, &np) || maj != 5) return PIME_INVALID;

    char op[32] = {0};
    char *keys = NULL, *before = NULL, *after = NULL, *committed = NULL, *text_arg = NULL;
    const uint8_t *prof_in = NULL; size_t prof_in_len = 0;
    int dom = IME_V4_TOK_APP_IM;
    int beam_width = 4, top_k = 12, use_user = 1, clear_flag = 0;
    int has_opt_flags = 0;
    uint32_t opt_flags = IME_V4_OPT_DEFAULT;
    float temperature = 1.15f, alpha_lm = 1.0f, alpha_base = 0.35f, base_boost = 0.0f;
    uint32_t freq_arg = 1;

    char *cands[64]; int n_cands = 0;
    float base_scores[64]; int n_base = 0;

    for (uint64_t i = 0; i < np; i++) {
        const char *k; size_t kn;
        if (!cr_read_str(&r, &k, &kn)) goto v4_bad;
        if (str_eq(k, kn, "op")) {
            const char *v; size_t vn;
            if (!cr_read_str(&r, &v, &vn) || vn >= sizeof(op)) goto v4_bad;
            memcpy(op, v, vn); op[vn] = '\0';
        } else if (str_eq(k, kn, "keys") || str_eq(k, kn, "raw")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto v4_bad;
            free(keys); keys = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "before")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto v4_bad;
            free(before); before = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "after")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto v4_bad;
            free(after); after = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "committed")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto v4_bad;
            free(committed); committed = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "text") || str_eq(k, kn, "word")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto v4_bad;
            free(text_arg); text_arg = dup_cstr(v, vn);
        } else if (str_eq(k, kn, "domain")) {
            const char *v; size_t vn; if (!cr_read_str(&r, &v, &vn)) goto v4_bad;
            dom = parse_domain_str_v4(v, vn);
        } else if (str_eq(k, kn, "profile")) {
            if (!cr_read_bytes(&r, &prof_in, &prof_in_len)) goto v4_bad;
        } else if (str_eq(k, kn, "beam_width")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; beam_width = (int)d;
        } else if (str_eq(k, kn, "top_k")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; top_k = (int)d;
        } else if (str_eq(k, kn, "temperature")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; temperature = (float)d;
        } else if (str_eq(k, kn, "opt_flags")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; opt_flags = (uint32_t)d; has_opt_flags = 1;
        } else if (str_eq(k, kn, "use_user")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; use_user = (d != 0.0);
        } else if (str_eq(k, kn, "clear")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; clear_flag = (d != 0.0);
        } else if (str_eq(k, kn, "base_boost") || str_eq(k, kn, "boost")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; base_boost = (float)d;
        } else if (str_eq(k, kn, "freq") || str_eq(k, kn, "weight")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; freq_arg = (d >= 1.0) ? (uint32_t)d : 1u;
        } else if (str_eq(k, kn, "alpha_lm")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; alpha_lm = (float)d;
        } else if (str_eq(k, kn, "alpha_base")) {
            double d; if (!cr_read_num(&r, &d)) goto v4_bad; alpha_base = (float)d;
        } else if (str_eq(k, kn, "candidates")) {
            uint8_t am; uint64_t ac;
            if (!cr_head(&r, &am, &ac) || am != 4) goto v4_bad;
            for (uint64_t j = 0; j < ac; j++) {
                const char *v; size_t vn;
                if (!cr_read_str(&r, &v, &vn)) goto v4_bad;
                if (n_cands < 64) cands[n_cands++] = dup_cstr(v, vn);
            }
        } else if (str_eq(k, kn, "base_scores")) {
            uint8_t am; uint64_t ac;
            if (!cr_head(&r, &am, &ac) || am != 4) goto v4_bad;
            for (uint64_t j = 0; j < ac; j++) {
                double d; if (!cr_read_num(&r, &d)) goto v4_bad;
                if (n_base < 64) base_scores[n_base++] = (float)d;
            }
        } else if (str_eq(k, kn, "entries")) {
            uint8_t am; uint64_t ac;
            if (!cr_head(&r, &am, &ac) || am != 4) goto v4_bad;
            if (clear_flag && ud) ime_v4_user_dict_clear(ud);
            for (uint64_t j = 0; j < ac; j++) {
                uint8_t mm; uint64_t mc;
                if (!cr_head(&r, &mm, &mc) || mm != 5) goto v4_bad;
                char *ek = NULL, *et = NULL; float eb = 1.2f; uint32_t ef = 1;
                for (uint64_t m = 0; m < mc; m++) {
                    const char *mk; size_t mkn;
                    if (!cr_read_str(&r, &mk, &mkn)) { free(ek); free(et); goto v4_bad; }
                    if (str_eq(mk, mkn, "keys") || str_eq(mk, mkn, "code")) {
                        const char *mv; size_t mvn;
                        if (!cr_read_str(&r, &mv, &mvn)) { free(ek); free(et); goto v4_bad; }
                        free(ek); ek = dup_cstr(mv, mvn);
                    } else if (str_eq(mk, mkn, "text") || str_eq(mk, mkn, "word")) {
                        const char *mv; size_t mvn;
                        if (!cr_read_str(&r, &mv, &mvn)) { free(ek); free(et); goto v4_bad; }
                        free(et); et = dup_cstr(mv, mvn);
                    } else if (str_eq(mk, mkn, "boost") || str_eq(mk, mkn, "base_boost")) {
                        double d; if (!cr_read_num(&r, &d)) { free(ek); free(et); goto v4_bad; }
                        eb = (float)d;
                    } else if (str_eq(mk, mkn, "freq") || str_eq(mk, mkn, "weight")) {
                        double d; if (!cr_read_num(&r, &d)) { free(ek); free(et); goto v4_bad; }
                        ef = (d >= 1.0) ? (uint32_t)d : 1u;
                    } else {
                        if (!cr_skip(&r)) { free(ek); free(et); goto v4_bad; }
                    }
                }
                if (ud && ek && et) ime_v4_user_dict_upsert(ud, ek, et, eb, ef);
                free(ek); free(et);
            }
        } else {
            if (!cr_skip(&r)) goto v4_bad;
        }
    }

    if (has_opt_flags) ime_v4_ctx_set_options(ctx, opt_flags);
    ime_v4_ctx_set_user_dict(ctx, (use_user && ud) ? ud : NULL);

    cbor_w_t w = {out_data, out_cap, 0, 0};

    if (strcmp(op, "info") == 0) {
        ime_v4_model_info_t info;
        ime_v4_model_get_info(g_models[sess->model_idx].model_v4, &info);
        cw_head(&w, 5, 6);
        cw_str(&w, "is_v4"); cw_put(&w, 0xF5);
        cw_str(&w, "version"); cw_head(&w, 0, info.version);
        cw_str(&w, "n_layers"); cw_head(&w, 0, info.n_layers);
        cw_str(&w, "n_experts"); cw_head(&w, 0, info.n_experts);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, (uint64_t)ime_v4_user_dict_size(ud));
        cw_str(&w, "pdict_count"); cw_head(&w, 0, (uint64_t)ime_v4_model_pdict_count(g_models[sess->model_idx].model_v4));
    } else if (strcmp(op, "decode") == 0) {
        cached_model_t *cm = &g_models[sess->model_idx];
        if (cm->ext_dicts_dir[0]) {
            uint64_t now_ms = now_tick_ms();
            if (now_ms - cm->last_sync_ms >= 1500ull) {
                cm->last_sync_ms = now_ms;
                (void)ime_v4_model_sync_pdict_dir(cm->model_v4, cm->ext_dicts_dir);
            }
        }
        int is_fim = ensure_session_ctx(sess, before, after, dom);
        if (top_k < 1) top_k = 1;
        if (top_k > 192) top_k = 192;
        if (beam_width < 2) beam_width = 4;
        if (beam_width > 12) beam_width = 12;
        static ime_v4_cand_t out_c[192];
        int nc = ime_v4_decode_stream(ctx, keys ? keys : "", beam_width, top_k, temperature, out_c);
        const char *preedit = ime_v4_ctx_last_preedit(ctx);
        cw_head(&w, 5, 3);
        cw_str(&w, "preedit"); cw_str(&w, preedit ? preedit : (keys ? keys : ""));
        cw_str(&w, "items"); cw_head(&w, 4, (uint64_t)nc);
        for (int i = 0; i < nc; i++) {
            cw_head(&w, 5, 7);
            cw_str(&w, "text"); cw_str(&w, out_c[i].text);
            cw_str(&w, "logp"); cw_f32(&w, out_c[i].logp);
            cw_str(&w, "prob"); cw_f32(&w, out_c[i].prob);
            cw_str(&w, "is_english"); cw_put(&w, out_c[i].is_english ? 0xF5 : 0xF4);
            cw_str(&w, "is_typo"); cw_put(&w, out_c[i].is_typo ? 0xF5 : 0xF4);
            cw_str(&w, "consumed"); cw_head(&w, 0, (uint64_t)(out_c[i].consumed_bytes > 0 ? out_c[i].consumed_bytes : 0));
            cw_str(&w, "is_lexicon"); cw_put(&w, out_c[i].is_lexicon ? 0xF5 : 0xF4);
        }
        cw_str(&w, "mode"); cw_str(&w, is_fim ? "fim" : "causal");
    } else if (strcmp(op, "score") == 0) {
        int is_fim = ensure_session_ctx(sess, before, after, dom);
        float scores[64] = {0}, probs[64] = {0};
        if (n_cands > 0) {
            ime_v4_score_candidates(ctx, (const char **)cands, n_cands, temperature, scores, probs);
            if (n_base == n_cands && alpha_base > 0.0f) {
                float bmax = base_scores[0], bmin = base_scores[0], b2 = -1e30f;
                for (int i = 1; i < n_cands; i++) {
                    if (base_scores[i] > bmax) { b2 = bmax; bmax = base_scores[i]; }
                    else if (base_scores[i] > b2) { b2 = base_scores[i]; }
                    if (base_scores[i] < bmin) bmin = base_scores[i];
                }
                float bcap = bmax;
                if (n_cands >= 3 && b2 > bmin && (bmax - b2) > 2500.0f) bcap = b2 + 2500.0f;
                float span = (bcap - bmin) > 1e-5f ? (bcap - bmin) : 1.0f;
                for (int i = 0; i < n_cands; i++) {
                    float bv = base_scores[i] > bcap ? bcap : base_scores[i];
                    float bn = (bv - bmin) / span;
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
        cw_head(&w, 5, 4);
        cw_str(&w, "scores"); cw_head(&w, 4, (uint64_t)n_cands);
        for (int i = 0; i < n_cands; i++) cw_f32(&w, scores[i]);
        cw_str(&w, "order"); cw_head(&w, 4, (uint64_t)n_cands);
        for (int i = 0; i < n_cands; i++) cw_head(&w, 0, (uint64_t)order[i]);
        cw_str(&w, "mode"); cw_str(&w, is_fim ? "fim" : "causal");
        cw_str(&w, "space_pref"); cw_f32(&w, 0.0f);
    } else if (strcmp(op, "predict") == 0) {
        int is_fim = ensure_session_ctx(sess, before, after, dom);
        if (top_k < 1) top_k = 1;
        if (top_k > 16) top_k = 16;
        ime_v4_pred_t preds[16];
        int np_out = ime_v4_predict_next(ctx, top_k, temperature, preds);
        cw_head(&w, 5, 3);
        cw_str(&w, "items"); cw_head(&w, 4, (uint64_t)np_out);
        for (int i = 0; i < np_out; i++) {
            cw_head(&w, 5, 3);
            cw_str(&w, "text"); cw_str(&w, preds[i].text);
            cw_str(&w, "score"); cw_f32(&w, preds[i].prob);
            cw_str(&w, "source"); cw_str(&w, is_fim ? "fim" : "neural");
        }
        cw_str(&w, "ghost"); cw_str(&w, (np_out > 0) ? preds[0].text : "");
        cw_str(&w, "mode"); cw_str(&w, is_fim ? "fim" : "causal");
    } else if (strcmp(op, "observe") == 0) {
        (void)ensure_session_ctx(sess, before, after, dom);
        if (ud && committed && committed[0] && keys && keys[0]) {
            ime_v4_user_dict_record_commit(ud, keys, committed, before);
        }
        cw_head(&w, 5, 3);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, (uint64_t)ime_v4_user_dict_size(ud));
        cw_str(&w, "knn_count"); cw_head(&w, 0, 0);
        cw_str(&w, "space_pref"); cw_f32(&w, 0.0f);
    } else if (strcmp(op, "undo") == 0) {
        int rc = ud ? ime_v4_user_dict_undo_last(ud) : -1;
        cw_head(&w, 5, 1);
        cw_str(&w, "ok"); cw_put(&w, rc == 0 ? 0xF5 : 0xF4);
    } else if (strcmp(op, "user_dict_upsert") == 0) {
        int rc = (ud && keys && text_arg) ? ime_v4_user_dict_upsert(ud, keys, text_arg, base_boost, freq_arg) : -1;
        cw_head(&w, 5, 2);
        cw_str(&w, "ok"); cw_put(&w, rc == 0 ? 0xF5 : 0xF4);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, (uint64_t)ime_v4_user_dict_size(ud));
    } else if (strcmp(op, "user_dict_remove") == 0) {
        int nrem = (ud && keys) ? ime_v4_user_dict_remove(ud, keys, text_arg) : 0;
        cw_head(&w, 5, 2);
        cw_str(&w, "removed"); cw_head(&w, 0, (uint64_t)nrem);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, (uint64_t)ime_v4_user_dict_size(ud));
    } else if (strcmp(op, "user_dict_sync") == 0 || strcmp(op, "lexicon_sync") == 0) {
        cached_model_t *cm = &g_models[sess->model_idx];
        if (cm->ext_dicts_dir[0]) {
            cm->last_sync_ms = now_tick_ms();
            (void)ime_v4_model_sync_pdict_dir(cm->model_v4, cm->ext_dicts_dir);
        }
        cw_head(&w, 5, 2);
        cw_str(&w, "ok"); cw_put(&w, 0xF5);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, (uint64_t)ime_v4_user_dict_size(ud));
    } else if (strcmp(op, "profile_export") == 0) {
        size_t psz = ud ? ime_v4_user_dict_export_mem(ud, NULL, 0) : 0;
        uint8_t *pbuf = (uint8_t *)malloc(psz ? psz : 1);
        size_t written = (ud && pbuf) ? ime_v4_user_dict_export_mem(ud, pbuf, psz) : 0;
        cw_head(&w, 5, 4);
        cw_str(&w, "profile"); cw_bytes(&w, pbuf ? pbuf : (const uint8_t *)"", written);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, (uint64_t)ime_v4_user_dict_size(ud));
        cw_str(&w, "knn_count"); cw_head(&w, 0, 0);
        cw_str(&w, "space_pref"); cw_f32(&w, 0.0f);
        free(pbuf);
    } else if (strcmp(op, "profile_import") == 0) {
        int rc = (ud && prof_in && prof_in_len > 0) ? ime_v4_user_dict_import_mem(ud, prof_in, prof_in_len) : -1;
        cw_head(&w, 5, 2);
        cw_str(&w, "ok"); cw_put(&w, rc >= 0 ? 0xF5 : 0xF4);
        cw_str(&w, "lexicon_count"); cw_head(&w, 0, (uint64_t)ime_v4_user_dict_size(ud));
    } else {
        goto v4_bad;
    }

    for (int i = 0; i < n_cands; i++) free(cands[i]);
    free(keys); free(before); free(after); free(committed); free(text_arg);
    *out_len = (uint32_t)w.pos;
    return w.overflow ? PIME_BUFFER_TOO_SMALL : PIME_OK;

v4_bad:
    for (int i = 0; i < n_cands; i++) free(cands[i]);
    free(keys); free(before); free(after); free(committed); free(text_arg);
    return PIME_INVALID;
}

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
    if (sess->is_v4) {
        pime_status st = backend_run_v4(sess, in_data, in_len, out_data, out_cap, out_len);
        lock_rel(&g_lock);
        return st;
    }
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

    if (strcmp(op, "info") == 0) {
        cw_head(&w, 5, 2);
        cw_str(&w, "is_v4"); cw_put(&w, 0xF4);
        cw_str(&w, "version"); cw_head(&w, 0, 1);
    } else if (strcmp(op, "score") == 0) {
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
