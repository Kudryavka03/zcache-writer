// zshim.c - merged zlib-ng + zcache pure in-memory LRU cache ("zcache").
//
// Compiled directly into libz.so alongside zlib-ng (no separate embedded ELF or
// dlopen/dlsym shim, no background writer thread, and no temp files).
// For whitelisted processes, raw-deflate streams (inflateInit2_ with windowBits = -15,
// which is how APK/ZIP entries are read) are cached in a bounded RAM LRU pool
// (default 256 MiB):
//   * the first time a compressed stream is decoded, its decompressed output and compressed
//     input backup are recorded into 64 KiB slabs (drawn from 1 MiB superblocks); full/large
//     (>= 32 KiB) slabs transfer ownership directly to the cache record with zero copy, while
//     small (< 32 KiB) remainders pack into a single small tail allocation alongside 4 KiB XXH3
//     block hashes and checkpoints;
//   * when the same stream is decoded again, verified hits serve directly from the slabs/tail
//     in RAM and promote the entry to the front of the LRU list; when capacity is reached,
//     least recently used entries are evicted synchronously and their slabs return to the pool.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "zcache_real_api.h"
#define XXH_INLINE_ALL
#include "xxhash.h"

#define EXPORT __attribute__((visibility("default")))
#define HIDDEN __attribute__((visibility("hidden")))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

#define ZS_BLK 4096u                  /* verification block of compressed input */
#define ZS_EXT_SHIFT 16u
#define ZS_EXT (1u << ZS_EXT_SHIFT)   /* 64 KiB slab & staging chunk size */
#define ZS_SLAB_KEEP_THRESH 32768u    /* keep partial tail slab directly if >= 32 KiB */
#define ZS_TAIL_PACK_MAX 65408u       /* max combined tail bytes (strictly inside Scudo Primary) */
#define ZS_SB_SLABS 16u               /* 16 * 64 KiB = 1 MiB per superblock */
#define ZS_SB_BYTES ((uint64_t)ZS_SB_SLABS * ZS_EXT)
#define ZS_KEYLEN 4096u               /* bytes of the first input chunk used as lookup key */
#define ZS_MAX_REC_OUT (64ull << 20)  /* max decompressed bytes recorded per stream */
#define ZS_MAX_REC_IN (32ull << 20)   /* max compressed bytes recorded per stream */
#define ZS_DEFAULT_MAX_MB 256ull      /* default RAM LRU capacity in MiB */
#define ZS_NBUCKET 4096u
#define ZS_NCTX 1024u
#define ZS_MAX_PER_KEY 4

#define ZS_LOG_NAME           "zlib_ng_zcache_stats.log"
#define ZS_LOG_TMP            "zlib_ng_zcache_stats.log.tmp"

/* ------------------------------------------------------------------------- */
/* self-path discovery (used to read optional ZSHIMCONF trailer)               */
static char g_self[512];

/* optional ASCII config block appended by the module at boot:
 *   <libz.so> <config text> "ZSHIMCONF:%010d:%010d\n" (offset, length) */
static int zs_conf_block(int fd, off_t end, off_t *coff, off_t *clen) {
    char t[33];
    if (end < 32 || pread(fd, t, 32, end - 32) != 32 || memcmp(t, "ZSHIMCONF:", 10) || t[20] != ':' || t[31] != '\n')
        return 0;
    t[20] = 0;
    t[31] = 0;
    *coff = (off_t)strtoll(t + 10, NULL, 10);
    *clen = (off_t)strtoll(t + 21, NULL, 10);
    return *coff >= 32 && *clen >= 0 && *coff + *clen + 32 == end;
}

__attribute__((constructor)) static void zs_find_self(void) {
    Dl_info di;
    if (dladdr((void *)&zs_find_self, &di) && di.dli_fname)
        snprintf(g_self, sizeof g_self, "%s", di.dli_fname);
}

/* ------------------------------------------------------------------------- */
/* global engine state                                                        */
#define ZS_MAX_THREADS 16
static pthread_mutex_t g_eng_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_eng_pid;
static int g_engaged;
static pid_t g_init_pid;
static int g_inited;
static char g_pkg[256];

static struct {
    int log;
    uint64_t max_bytes;
    uint32_t min_out;
    char dir[512];
    int nthreads; /* 0 = all threads */
    char threads[ZS_MAX_THREADS][16];
    uint8_t thread_prefix[ZS_MAX_THREADS];
    uint8_t thread_len[ZS_MAX_THREADS];
    char threads_str[256];
} g_cfg;

static atomic_llong g_live_bytes;     /* total RAM held by live records (including unreferenced-by-index) */
static atomic_llong g_inflight_bytes; /* bytes held in staging chunks */
static atomic_int g_rec_disabled;
static atomic_ullong g_rec_id;
static pthread_key_t g_tls_key;

static struct {
    atomic_ullong rec_streams, rec_submit, rec_drop, rec_out_bytes;
    atomic_ullong hit_streams, hit_bytes, miss_streams;
    atomic_ullong fb_diverge, fb_extend, fb_other;
    atomic_ullong real_bytes, real_ns, hit_ns;
    atomic_ullong records, superseded, evicted;
} S;

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#ifdef ZCACHE_TEST_EXPORTS
#define STATS_ON() 1
#else
#define STATS_ON() UNLIKELY(g_cfg.log)
#endif
#define ADD(f, v) do { if (STATS_ON()) atomic_fetch_add_explicit(&S.f, (unsigned long long)(v), memory_order_relaxed); } while (0)

/* ------------------------------------------------------------------------- */
/* 1 MiB superblock-backed 64 KiB slab pool                                  */
#define ZS_INFLIGHT_MAX (128ull << 20)   /* max staging memory */
static pthread_mutex_t g_slab_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_slab_free;
static uint64_t g_slab_total_bytes;

static int lru_evict_for_slab(void);

static inline uint8_t *slab_pop_locked(void) {
    void *p = g_slab_free;
    if (p) g_slab_free = *(void **)p;
    return (uint8_t *)p;
}

static void slab_free_batch(uint8_t *const *slabs, uint32_t n) {
    if (!slabs || !n) return;
    pthread_mutex_lock(&g_slab_lock);
    for (uint32_t i = 0; i < n; i++) {
        void *p = slabs[i];
        if (p) {
            *(void **)p = g_slab_free;
            g_slab_free = p;
        }
    }
    pthread_mutex_unlock(&g_slab_lock);
}

static uint8_t *slab_alloc(void) {
    pthread_mutex_lock(&g_slab_lock);
    uint8_t *p = slab_pop_locked();
    if (p) {
        pthread_mutex_unlock(&g_slab_lock);
        return p;
    }
    uint64_t budget = g_cfg.max_bytes + (8ull << 20);
    int can_grow = (g_slab_total_bytes + ZS_SB_BYTES <= budget);
    if (can_grow) g_slab_total_bytes += ZS_SB_BYTES;
    pthread_mutex_unlock(&g_slab_lock);

    if (can_grow) {
        uint8_t *sb = (uint8_t *)malloc((size_t)ZS_SB_BYTES);
        if (!sb) {
            pthread_mutex_lock(&g_slab_lock);
            g_slab_total_bytes -= ZS_SB_BYTES;
            pthread_mutex_unlock(&g_slab_lock);
            return NULL;
        }
        pthread_mutex_lock(&g_slab_lock);
        for (uint32_t i = ZS_SB_SLABS - 1; i >= 1; i--) {
            void *s = sb + (size_t)i * ZS_EXT;
            *(void **)s = g_slab_free;
            g_slab_free = s;
        }
        pthread_mutex_unlock(&g_slab_lock);
        return sb;
    }

    for (int tries = 0; tries < 8; tries++) {
        if (!lru_evict_for_slab()) break;
        pthread_mutex_lock(&g_slab_lock);
        p = slab_pop_locked();
        pthread_mutex_unlock(&g_slab_lock);
        if (p) return p;
    }
    return NULL;
}

static uint8_t *chunk_get(void) {
    long long cur = atomic_load_explicit(&g_inflight_bytes, memory_order_relaxed);
    for (;;) {
        if (cur < 0 || (uint64_t)cur + ZS_EXT > ZS_INFLIGHT_MAX) return NULL;
        if (atomic_compare_exchange_weak_explicit(&g_inflight_bytes, &cur, cur + (long long)ZS_EXT,
                                                  memory_order_relaxed, memory_order_relaxed))
            break;
    }
    uint8_t *p = slab_alloc();
    if (!p) {
        atomic_fetch_sub_explicit(&g_inflight_bytes, (long long)ZS_EXT, memory_order_relaxed);
        return NULL;
    }
    return p;
}

/* ---- synchronous record structures ---- */
struct zs_rec;
static void idx_publish(struct zs_rec *n);
static void rec_release(struct zs_rec *r);

/* in-memory staged byte sequence during M_RECORD */
typedef struct {
    uint8_t **chunks;
    uint32_t n, cap;
    uint64_t len;
} zs_buf;

static void buf_abort(zs_buf *q) {
    if (q->n) {
        slab_free_batch(q->chunks, q->n);
        atomic_fetch_sub_explicit(&g_inflight_bytes, (long long)q->n * (long long)ZS_EXT, memory_order_relaxed);
    }
    free(q->chunks);
    memset(q, 0, sizeof *q);
}

static int buf_append(zs_buf *q, const uint8_t *p, size_t n, uint64_t limit) {
    if (q->len + n > limit) return -1;
    while (n) {
        uint32_t off = (uint32_t)(q->len % ZS_EXT);
        if (off == 0) {
            if (q->n == q->cap) {
                uint32_t nc = q->cap ? q->cap * 2 : 8;
                uint8_t **v = (uint8_t **)realloc(q->chunks, nc * sizeof(uint8_t *));
                if (!v) return -1;
                q->chunks = v;
                q->cap = nc;
            }
            uint8_t *ch = chunk_get();
            if (!ch) return -1;
            q->chunks[q->n++] = ch;
        }
        size_t k = ZS_EXT - off;
        if (k > n) k = n;
        memcpy(q->chunks[q->n - 1] + off, p, k);
        q->len += k;
        p += k;
        n -= k;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* records                                                                    */
typedef struct { uint64_t in, out; } zs_ck;

typedef struct zs_rec {
    struct zs_rec *next;                /* hash bucket chain (and temp drop list) */
    struct zs_rec *lru_prev, *lru_next; /* doubly-linked LRU (protected by g_idx_lock) */
    uint64_t id;
    uint64_t key;
    uint32_t klen;
    uint8_t in_idx, tail_owned;
    int ended, data_type, exhausted;
    uint64_t in_total, out_total;
    uint64_t mem_bytes;                 /* exact accounted RAM bytes */
    uint32_t out_nslab, in_nslab;
    uint32_t out_tlen, in_tlen;
    uint8_t *tail;                      /* inline inside rec alloc when small, else separate malloc */
    uint32_t nck, nbh;
    zs_ck *ck;
    uint64_t *bh;
    atomic_int refs;
    uint8_t *slabs[];                   /* [0..out_nslab-1]=out slabs, [out_nslab..+in_nslab-1]=in slabs */
} zs_rec;
_Static_assert(sizeof(zs_rec) % 8 == 0, "zs_rec must be 8-byte aligned");

static pthread_mutex_t g_idx_lock = PTHREAD_MUTEX_INITIALIZER;
static zs_rec **g_idx;
static zs_rec *g_lru_head, *g_lru_tail;
static uint64_t g_lru_bytes;

static inline uint32_t bucket_of(uint64_t key) { return (uint32_t)(key ^ (key >> 29)) & (ZS_NBUCKET - 1); }

static void lru_push_front(zs_rec *r) {
    r->lru_prev = NULL;
    r->lru_next = g_lru_head;
    if (g_lru_head) g_lru_head->lru_prev = r;
    else g_lru_tail = r;
    g_lru_head = r;
}

static void lru_unlink(zs_rec *r) {
    if (r->lru_prev) r->lru_prev->lru_next = r->lru_next;
    else g_lru_head = r->lru_next;
    if (r->lru_next) r->lru_next->lru_prev = r->lru_prev;
    else g_lru_tail = r->lru_prev;
    r->lru_prev = r->lru_next = NULL;
}

static void lru_touch(zs_rec *r) {
    if (r != g_lru_head) {
        lru_unlink(r);
        lru_push_front(r);
    }
}

static void hash_unlink(zs_rec *r) {
    zs_rec **pp = &g_idx[bucket_of(r->key)];
    while (*pp) {
        if (*pp == r) {
            *pp = r->next;
            return;
        }
        pp = &(*pp)->next;
    }
}

static void rec_release(zs_rec *r) {
    if (r && atomic_fetch_sub(&r->refs, 1) == 1) {
        atomic_fetch_sub_explicit(&g_live_bytes, (long long)r->mem_bytes, memory_order_relaxed);
        uint32_t nslabs = r->out_nslab + r->in_nslab;
        if (nslabs) slab_free_batch(r->slabs, nslabs);
        if (r->tail_owned) free(r->tail);
        free(r);
    }
}

static int lru_evict_for_slab(void) {
    zs_rec *victim = NULL;
    pthread_mutex_lock(&g_idx_lock);
    zs_rec *fallback_v = NULL;
    for (zs_rec *r = g_lru_tail; r; r = r->lru_prev) {
        if (r->out_nslab + r->in_nslab == 0) continue;
        if (atomic_load_explicit(&r->refs, memory_order_relaxed) == 1) {
            victim = r;
            break;
        }
        if (!fallback_v) fallback_v = r;
    }
    if (!victim) victim = fallback_v;
    if (victim) {
        lru_unlink(victim);
        hash_unlink(victim);
        g_lru_bytes -= victim->mem_bytes;
        victim->in_idx = 0;
        ADD(evicted, 1);
    }
    pthread_mutex_unlock(&g_idx_lock);
    if (!victim) return 0;
    rec_release(victim);
    return 1;
}

static zs_rec *idx_find(uint64_t key, uint32_t klen) {
    zs_rec *best = NULL;
    pthread_mutex_lock(&g_idx_lock);
    for (zs_rec *r = g_idx[bucket_of(key)]; r; r = r->next) {
        if (r->key == key && r->klen == klen) { best = r; break; } /* newest first */
    }
    if (best) {
        lru_touch(best);
        atomic_fetch_add(&best->refs, 1);
    }
    pthread_mutex_unlock(&g_idx_lock);
    return best;
}

/* is a's compressed input a prefix of b's (by block hashes)? */
static int bh_prefix(const zs_rec *a, const zs_rec *b, int strict) {
    if (a->in_total > b->in_total) return 0;
    uint64_t full = a->in_total / ZS_BLK;
    for (uint64_t i = 0; i < full; i++)
        if (a->bh[i] != b->bh[i]) return 0;
    if (a->in_total % ZS_BLK) {
        /* a partial tail block can only be compared when both end at the same offset */
        if (a->in_total != b->in_total) return !strict;
        if (a->bh[full] != b->bh[full]) return 0;
    }
    return 1;
}

static void idx_publish(zs_rec *n) {
    zs_rec *drop = NULL;
    pthread_mutex_lock(&g_idx_lock);
    zs_rec **pp = &g_idx[bucket_of(n->key)];
    for (zs_rec *r = *pp; r; r = r->next) {
        if (r->key == n->key && r->klen == n->klen && bh_prefix(n, r, 1) && r->out_total >= n->out_total &&
            (r->ended || !n->ended) && (r->exhausted || !n->exhausted)) {
            pthread_mutex_unlock(&g_idx_lock);
            rec_release(n);
            return;
        }
    }
    int same = 0;
    while (*pp) {
        zs_rec *r = *pp;
        if (r->key == n->key && r->klen == n->klen && (bh_prefix(r, n, 0) || ++same >= ZS_MAX_PER_KEY)) {
            *pp = r->next;
            if (r->in_idx) {
                lru_unlink(r);
                g_lru_bytes -= r->mem_bytes;
                r->in_idx = 0;
            }
            r->next = drop;
            drop = r;
            ADD(superseded, 1);
            continue;
        }
        pp = &r->next;
    }
    if (n->mem_bytes <= g_cfg.max_bytes) {
        while (g_lru_tail && g_lru_bytes + n->mem_bytes > g_cfg.max_bytes) {
            zs_rec *v = g_lru_tail;
            lru_unlink(v);
            hash_unlink(v);
            g_lru_bytes -= v->mem_bytes;
            v->in_idx = 0;
            v->next = drop;
            drop = v;
            ADD(evicted, 1);
        }
        n->next = g_idx[bucket_of(n->key)];
        g_idx[bucket_of(n->key)] = n;
        lru_push_front(n);
        g_lru_bytes += n->mem_bytes;
        n->in_idx = 1;
        ADD(records, 1);
    } else {
        n->next = drop;
        drop = n;
        ADD(rec_drop, 1);
    }
    pthread_mutex_unlock(&g_idx_lock);
    while (drop) {
        zs_rec *nx = drop->next;
        rec_release(drop);
        drop = nx;
    }
}

/* ------------------------------------------------------------------------- */
/* stream contexts                                                            */
enum { M_PENDING, M_RECORD, M_REPLAY, M_DRAIN, M_PASS, M_BROKEN };

typedef struct zs_ctx {
    struct zs_ctx *next;
    z_streamp strm;
    int mode;
    int rec_on;
    int real_inited;
    char ver[16];
    int ended, data_type, exhausted;
    uint64_t key;
    uint32_t klen;
    uint64_t key_hash;
    const uint8_t *key_in_ptr;
    uint8_t key_hash_valid;
    uint64_t stage_hash;
    uint32_t stage_hash_len;
    /* recording */
    zs_buf hin, out;
    zs_ck *ck;
    uint32_t nck, ckcap;
    uint64_t *bh;
    uint32_t nbh, bhcap;
    uint32_t hs_fill;
    /* replay */
    zs_rec *rec;
    uint64_t delivered, verified;
    uint32_t slen;
    /* drain: contiguous compressed prefix and the first byte real zlib has not seen yet */
    uint8_t *pend;
    size_t plen, dpos;
    uint8_t stage[ZS_BLK]; /* shared staging block for M_RECORD and M_REPLAY; keep last */
} zs_ctx;

static pthread_mutex_t g_ctx_lock = PTHREAD_MUTEX_INITIALIZER;
static zs_ctx *g_ctx[ZS_NCTX];
static atomic_int g_nctx;
static atomic_ullong g_ctx_epoch;

/* per-thread fast caches: 1-slot free ctx, last active stream ctx, and thread match */
typedef struct {
    zs_ctx *free_ctx;
    z_streamp last_strm;
    zs_ctx *last_ctx;
    unsigned long long last_epoch;
    pid_t thr_pid;
    int thr_match;
} zs_tls;

static void ctx_destroy(zs_ctx *c);

static void tls_free(void *p) {
    zs_tls *t = (zs_tls *)p;
    if (t) {
        ctx_destroy(t->free_ctx);
        free(t);
    }
}

static zs_tls *tls_get(void) {
    zs_tls *t = (zs_tls *)pthread_getspecific(g_tls_key);
    if (LIKELY(t)) return t;
    t = (zs_tls *)calloc(1, sizeof *t);
    if (!t) return NULL;
    pthread_setspecific(g_tls_key, t);
    return t;
}

static inline uint32_t cslot(const void *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 17;
    x *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(x >> 40) & (ZS_NCTX - 1);
}

static zs_ctx *ctx_get(z_streamp s) {
    if (LIKELY(atomic_load_explicit(&g_nctx, memory_order_acquire) == 0)) return NULL;
    zs_tls *t = (zs_tls *)pthread_getspecific(g_tls_key);
    if (LIKELY(t && t->last_strm == s)) {
        unsigned long long ep = atomic_load_explicit(&g_ctx_epoch, memory_order_acquire);
        if (LIKELY(t->last_epoch == ep)) return t->last_ctx;
    }
    pthread_mutex_lock(&g_ctx_lock);
    zs_ctx *c = g_ctx[cslot(s)];
    while (c && c->strm != s) c = c->next;
    unsigned long long ep = atomic_load_explicit(&g_ctx_epoch, memory_order_relaxed);
    pthread_mutex_unlock(&g_ctx_lock);
    if (t && c) {
        t->last_strm = s;
        t->last_ctx = c;
        t->last_epoch = ep;
    }
    return c;
}

static zs_ctx *ctx_take(z_streamp s) {
    if (LIKELY(atomic_load_explicit(&g_nctx, memory_order_acquire) == 0)) return NULL;
    pthread_mutex_lock(&g_ctx_lock);
    zs_ctx **pp = &g_ctx[cslot(s)];
    while (*pp && (*pp)->strm != s) pp = &(*pp)->next;
    zs_ctx *c = *pp;
    if (c) {
        *pp = c->next;
        atomic_fetch_add_explicit(&g_ctx_epoch, 1, memory_order_release);
        atomic_fetch_sub(&g_nctx, 1);
    }
    pthread_mutex_unlock(&g_ctx_lock);
    if (c) {
        zs_tls *t = (zs_tls *)pthread_getspecific(g_tls_key);
        if (t && t->last_strm == s) {
            t->last_strm = NULL;
            t->last_ctx = NULL;
        }
    }
    return c;
}

static void ctx_put(zs_ctx *c) {
    pthread_mutex_lock(&g_ctx_lock);
    uint32_t i = cslot(c->strm);
    c->next = g_ctx[i];
    g_ctx[i] = c;
    atomic_fetch_add(&g_nctx, 1);
    unsigned long long ep = atomic_load_explicit(&g_ctx_epoch, memory_order_relaxed);
    pthread_mutex_unlock(&g_ctx_lock);
    zs_tls *t = (zs_tls *)pthread_getspecific(g_tls_key);
    if (t) {
        t->last_strm = c->strm;
        t->last_ctx = c;
        t->last_epoch = ep;
    }
}

static void builder_off(zs_ctx *c) {
    c->rec_on = 0;
    buf_abort(&c->hin);
    buf_abort(&c->out);
    if (c->ckcap > 1024) {
        free(c->ck);
        c->ck = NULL;
        c->ckcap = 0;
    }
    if (c->bhcap > 1024) {
        free(c->bh);
        c->bh = NULL;
        c->bhcap = 0;
    }
    c->nck = c->nbh = 0;
    c->hs_fill = 0;
    c->key_hash_valid = 0;
    c->stage_hash_len = 0;
}

static void builder_on(zs_ctx *c) {
    c->rec_on = 1;
    c->hs_fill = 0;
    c->stage_hash_len = 0;
}

static void ctx_clear(zs_ctx *c) {
    builder_off(c);
    free(c->pend);
    rec_release(c->rec);
    c->pend = NULL;
    c->plen = c->dpos = 0;
    c->rec = NULL;
    c->mode = M_PENDING;
    c->ended = c->data_type = c->exhausted = 0;
    c->key = 0;
    c->klen = 0;
    c->key_hash_valid = 0;
    c->stage_hash_len = 0;
    c->delivered = c->verified = 0;
    c->slen = 0;
}

static void ctx_destroy(zs_ctx *c) {
    if (!c) return;
    ctx_clear(c);
    free(c->ck);
    free(c->bh);
    free(c);
}

static int ck_push(zs_ctx *c, uint64_t in, uint64_t out) {
    if (c->nck && c->ck[c->nck - 1].out == out) return 0; /* keep the earliest input for an output */
    if (c->nck == c->ckcap) {
        uint32_t n = c->ckcap ? c->ckcap * 2 : 32;
        zs_ck *p = (zs_ck *)realloc(c->ck, n * sizeof(zs_ck));
        if (!p) return -1;
        c->ck = p;
        c->ckcap = n;
    }
    c->ck[c->nck].in = in;
    c->ck[c->nck].out = out;
    c->nck++;
    return 0;
}

static int bh_push(zs_ctx *c, uint64_t h) {
    if (c->nbh == c->bhcap) {
        uint32_t n = c->bhcap ? c->bhcap * 2 : 32;
        uint64_t *p = (uint64_t *)realloc(c->bh, n * sizeof(uint64_t));
        if (!p) return -1;
        c->bh = p;
        c->bhcap = n;
    }
    c->bh[c->nbh++] = h;
    return 0;
}

/* append consumed compressed bytes: store + hash in 4 KiB blocks */
static int rec_in(zs_ctx *c, const uint8_t *p, size_t n) {
    if (buf_append(&c->hin, p, n, ZS_MAX_REC_IN)) return -1;
    while (n) {
        if (c->hs_fill == 0 && n >= ZS_BLK) {
            uint64_t h;
            if (c->key_hash_valid && c->nbh == 0 && c->klen == ZS_BLK && p == c->key_in_ptr) {
                h = c->key_hash;
                c->key_hash_valid = 0;
            } else {
                h = XXH3_64bits(p, ZS_BLK);
            }
            if (bh_push(c, h)) return -1;
            p += ZS_BLK;
            n -= ZS_BLK;
            continue;
        }
        int reuse_short = (c->key_hash_valid && c->nbh == 0 && c->hs_fill == 0 &&
                           n == c->klen && n < ZS_BLK && p == c->key_in_ptr);
        uint32_t k = ZS_BLK - c->hs_fill;
        if (k > n) k = (uint32_t)n;
        c->stage_hash_len = 0;
        memcpy(c->stage + c->hs_fill, p, k);
        c->hs_fill += k;
        p += k;
        n -= k;
        if (c->hs_fill == ZS_BLK) {
            if (bh_push(c, XXH3_64bits(c->stage, ZS_BLK))) return -1;
            c->hs_fill = 0;
        } else if (reuse_short) {
            c->stage_hash = c->key_hash;
            c->stage_hash_len = c->hs_fill;
            c->key_hash_valid = 0;
        }
    }
    return 0;
}

static int recording_allowed(void) { return !atomic_load_explicit(&g_rec_disabled, memory_order_relaxed); }

/* ------------------------------------------------------------------------- */
/* config / engagement                                                        */
static int read_small(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t r = read(fd, buf + n, cap - 1 - n);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    buf[n] = 0;
    return (int)n;
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

static void parse_threads(char *v) {
    g_cfg.nthreads = 0;
    g_cfg.threads_str[0] = 0;
    size_t slen = 0;
    char *save = NULL;
    for (char *tok = strtok_r(v, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *t = trim(tok);
        if (!*t) continue;
        if (!strcmp(t, "*")) {
            g_cfg.nthreads = 0;
            snprintf(g_cfg.threads_str, sizeof g_cfg.threads_str, "*");
            return;
        }
        if (g_cfg.nthreads >= ZS_MAX_THREADS) break;
        size_t len = strlen(t);
        uint8_t pref = 0;
        if (len > 0 && t[len - 1] == '*') {
            pref = 1;
            t[--len] = 0;
            if (len == 0) {
                g_cfg.nthreads = 0;
                snprintf(g_cfg.threads_str, sizeof g_cfg.threads_str, "*");
                return;
            }
        }
        if (len > 15) len = 15;
        int idx = g_cfg.nthreads++;
        memcpy(g_cfg.threads[idx], t, len);
        g_cfg.threads[idx][len] = 0;
        g_cfg.thread_prefix[idx] = pref;
        g_cfg.thread_len[idx] = (uint8_t)len;
        if (slen < sizeof(g_cfg.threads_str) - 1) {
            int w = snprintf(g_cfg.threads_str + slen, sizeof(g_cfg.threads_str) - slen,
                             "%s%s%s", slen ? "," : "", g_cfg.threads[idx], pref ? "*" : "");
            if (w > 0) {
                slen += (size_t)w;
                if (slen >= sizeof(g_cfg.threads_str)) slen = sizeof(g_cfg.threads_str) - 1;
            }
        }
    }
    if (g_cfg.nthreads == 0) snprintf(g_cfg.threads_str, sizeof g_cfg.threads_str, "*");
}

static int zs_thread_match_fast(pid_t pid, int engine_ready) {
    if (g_cfg.nthreads == 0) return 1;
    if (engine_ready) {
        zs_tls *t = (zs_tls *)pthread_getspecific(g_tls_key);
        if (LIKELY(t && t->thr_match == 1 && t->thr_pid == pid)) return 1;
    }
    char name[16];
    name[0] = 0;
    if (prctl(PR_GET_NAME, (unsigned long)name, 0ul, 0ul, 0ul) != 0) return 0;
    name[15] = 0;
    int matched = 0;
    for (int i = 0; i < g_cfg.nthreads; i++) {
        if (g_cfg.thread_prefix[i]) {
            if (!strncmp(name, g_cfg.threads[i], g_cfg.thread_len[i])) { matched = 1; break; }
        } else {
            if (!strcmp(name, g_cfg.threads[i])) { matched = 1; break; }
        }
    }
    if (matched && engine_ready) {
        zs_tls *t = tls_get();
        if (t) {
            t->thr_pid = pid;
            t->thr_match = 1;
        }
    }
    return matched;
}

/* returns -1 undecided (zygote-like), 0 off, 1 on */
static int zs_decide(char *pkg, size_t pkgcap) {
    char cmd[256];
    if (read_small("/proc/self/cmdline", cmd, sizeof cmd) <= 0) return -1;
    if (!cmd[0] || !strcmp(cmd, "zygote64") || !strcmp(cmd, "zygote") || !strcmp(cmd, "usap64") ||
        !strcmp(cmd, "usap32") || !strcmp(cmd, "<pre-initialized>") || !strcmp(cmd, "app_process64"))
        return -1;
    const char *base = strrchr(cmd, '/');
    base = base ? base + 1 : cmd;

    const char *conf = "/system/etc/zcache.conf";
    int root = getuid() == 0;
    if (root) {
        const char *e = getenv("ZCACHE_CONF");
        if (e && *e) conf = e;
    }
    char buf[8192];
    int got = -1;
    if (!(root && getenv("ZCACHE_CONF")) && g_self[0]) {
        int fd = open(g_self, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            off_t end = lseek(fd, 0, SEEK_END), coff, clen;
            if (zs_conf_block(fd, end, &coff, &clen) && clen < (off_t)sizeof buf &&
                pread(fd, buf, (size_t)clen, coff) == (ssize_t)clen) {
                buf[clen] = 0;
                got = (int)clen;
            }
            close(fd);
        }
    }
    if (got < 0 && read_small(conf, buf, sizeof buf) < 0) return 0;

    int match = 0;
    g_cfg.log = 0;
    g_cfg.max_bytes = ZS_DEFAULT_MAX_MB << 20;
    g_cfg.min_out = 1024;
    g_cfg.dir[0] = 0;
    g_cfg.nthreads = 1;
    memcpy(g_cfg.threads[0], "UnityMain", 10);
    g_cfg.thread_prefix[0] = 0;
    g_cfg.thread_len[0] = 9;
    snprintf(g_cfg.threads_str, sizeof g_cfg.threads_str, "UnityMain");
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *l = trim(line);
        if (!*l || *l == '#') continue;
        char *eq = strchr(l, '=');
        if (eq) {
            *eq = 0;
            char *k = trim(l), *v = trim(eq + 1);
            if (!strcmp(k, "max_mb")) g_cfg.max_bytes = (uint64_t)strtoull(v, NULL, 10) << 20;
            else if (!strcmp(k, "min_out")) g_cfg.min_out = (uint32_t)strtoul(v, NULL, 10);
            else if (!strcmp(k, "log")) g_cfg.log = atoi(v);
            else if (!strcmp(k, "dir") && root) snprintf(g_cfg.dir, sizeof g_cfg.dir, "%s", v);
            else if (!strcmp(k, "threads")) parse_threads(v);
            /* cold_mode / persist / core are ignored in pure RAM LRU mode */
            continue;
        }
        if (!strcmp(l, cmd) || !strcmp(l, base)) match = 1;
    }
    if (!match) return 0;
    snprintf(pkg, pkgcap, "%s", cmd);
    char *colon = strchr(pkg, ':');
    if (colon) *colon = 0;
    return 1;
}

static void atfork_prepare(void) {
    pthread_mutex_lock(&g_idx_lock);
    pthread_mutex_lock(&g_ctx_lock);
    pthread_mutex_lock(&g_slab_lock);
}
static void atfork_parent(void) {
    pthread_mutex_unlock(&g_slab_lock);
    pthread_mutex_unlock(&g_ctx_lock);
    pthread_mutex_unlock(&g_idx_lock);
}
static void atfork_child(void) {
    pthread_mutex_unlock(&g_slab_lock);
    pthread_mutex_unlock(&g_ctx_lock);
    pthread_mutex_unlock(&g_idx_lock);
    /* do not grow parent cache state after fork */
    atomic_store(&g_rec_disabled, 1);
    pid_t pid = getpid();
    g_eng_pid = pid;
    if (g_inited) g_init_pid = pid;
}

static int mkdirs(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0700);
            *p = '/';
        }
    }
    return (mkdir(tmp, 0700) == 0 || errno == EEXIST) ? 0 : -1;
}

static void write_log(void) {
    if (!g_cfg.dir[0] || mkdirs(g_cfg.dir) != 0) return;
    char tmp[800], dst[800], buf[1536];
    snprintf(tmp, sizeof tmp, "%s/%s", g_cfg.dir, ZS_LOG_TMP);
    snprintf(dst, sizeof dst, "%s/%s", g_cfg.dir, ZS_LOG_NAME);
    unsigned long long rb = S.real_bytes, rn = S.real_ns, hb = S.hit_bytes, hn = S.hit_ns;
    int n = snprintf(buf, sizeof buf,
        "pid=%d mode=ram-slab max_mb=%llu min_out=%u threads=%s\n"
        "records=%llu superseded=%llu evicted=%llu live_mb=%.1f stored_out_mb=%.1f\n"
        "rec_streams=%llu rec_submit=%llu rec_drop=%llu rec_disabled=%d\n"
        "hit_streams=%llu miss_streams=%llu hit_mb=%.1f hit_ms=%.1f hit_GBps=%.2f\n"
        "real_mb=%.1f real_ms=%.1f real_GBps=%.2f\n"
        "fallback_diverge=%llu fallback_extend=%llu fallback_other=%llu\n",
        (int)getpid(), (unsigned long long)(g_cfg.max_bytes >> 20), g_cfg.min_out, g_cfg.threads_str,
        (unsigned long long)S.records, (unsigned long long)S.superseded,
        (unsigned long long)S.evicted,
        (double)atomic_load(&g_live_bytes) / 1048576.0, S.rec_out_bytes / 1048576.0,
        (unsigned long long)S.rec_streams, (unsigned long long)S.rec_submit, (unsigned long long)S.rec_drop,
        atomic_load(&g_rec_disabled),
        (unsigned long long)S.hit_streams, (unsigned long long)S.miss_streams, hb / 1048576.0, hn / 1e6,
        hn ? hb / (double)hn : 0.0, rb / 1048576.0, rn / 1e6, rn ? rb / (double)rn : 0.0,
        (unsigned long long)S.fb_diverge, (unsigned long long)S.fb_extend, (unsigned long long)S.fb_other);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    (void)!write(fd, buf, (size_t)n);
    close(fd);
    rename(tmp, dst);
}

static void maybe_write_log(void) {
    if (LIKELY(!g_cfg.log)) return;
    static atomic_ullong g_last_log_ns;
    static atomic_ullong g_last_sig;
    uint64_t now = now_ns();
    unsigned long long prev = atomic_load_explicit(&g_last_log_ns, memory_order_relaxed);
    if (now >= prev && now - prev < 5000000000ull) return;
    if (!atomic_compare_exchange_strong_explicit(&g_last_log_ns, &prev, (unsigned long long)now,
                                                 memory_order_relaxed, memory_order_relaxed))
        return;
    unsigned long long sig = S.rec_submit + S.hit_streams * 7 + S.miss_streams * 13 +
                             S.fb_diverge + S.fb_extend + S.fb_other + S.real_bytes +
                             S.hit_bytes + S.rec_drop + S.evicted;
    unsigned long long old_sig = atomic_exchange_explicit(&g_last_sig, sig, memory_order_relaxed);
    if (sig != old_sig) write_log();
}

static int zs_engine_init(const char *pkg) {
    static int once;
    if (!g_cfg.dir[0])
        snprintf(g_cfg.dir, sizeof g_cfg.dir, "/data/user/%u/%s",
                 (unsigned)(getuid() / 100000), pkg);

    if (!once) {
        g_idx = (zs_rec **)calloc(ZS_NBUCKET, sizeof(zs_rec *));
        if (!g_idx || pthread_key_create(&g_tls_key, tls_free) != 0) return -1;
        pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
        once = 1;
    }

    atomic_store(&g_rec_disabled, g_cfg.max_bytes == 0);
    return 0;
}

static int zs_engaged(void) {
    pid_t pid = getpid();
    if (UNLIKELY(__atomic_load_n(&g_eng_pid, __ATOMIC_ACQUIRE) != pid)) {
        pthread_mutex_lock(&g_eng_lock);
        if (g_eng_pid != pid) {
            int dec = zs_decide(g_pkg, sizeof g_pkg);
            if (dec >= 0) {
                g_engaged = dec;
                __atomic_store_n(&g_eng_pid, pid, __ATOMIC_RELEASE);
            }
        }
        int decided = (g_eng_pid == pid) ? g_engaged : 0;
        pthread_mutex_unlock(&g_eng_lock);
        if (!decided) return 0;
    } else if (!g_engaged) {
        return 0;
    }
    int engine_ready = (__atomic_load_n(&g_init_pid, __ATOMIC_ACQUIRE) == pid && g_inited);
    if (!zs_thread_match_fast(pid, engine_ready)) return 0;
    if (LIKELY(engine_ready)) return 1;
    pthread_mutex_lock(&g_eng_lock);
    if (g_init_pid != pid) {
        g_inited = (zs_engine_init(g_pkg) == 0) ? 1 : 0;
        __atomic_store_n(&g_init_pid, pid, __ATOMIC_RELEASE);
    }
    int r = g_inited;
    pthread_mutex_unlock(&g_eng_lock);
    if (r && g_cfg.nthreads > 0) {
        zs_tls *t = tls_get();
        if (t) {
            t->thr_pid = pid;
            t->thr_match = 1;
        }
    }
    return r;
}

#ifdef ZCACHE_TEST_EXPORTS
/* test hooks (compiled out of production libz.so unless ZCACHE_TEST_EXPORTS is enabled) */
EXPORT void zcache_test_stats(unsigned long long *o) {
    o[0] = S.hit_streams; o[1] = S.miss_streams; o[2] = S.rec_drop; o[3] = S.fb_diverge;
    o[4] = S.fb_extend; o[5] = S.fb_other; o[6] = S.hit_bytes; o[7] = S.real_bytes;
}
EXPORT void zcache_test_cold_stats(unsigned long long *o) {
    o[0] = 0;
    o[1] = 0;
    o[2] = 0;
    o[3] = S.evicted;
    o[4] = (unsigned long long)atomic_load_explicit(&g_live_bytes, memory_order_relaxed);
    o[5] = (unsigned long long)atomic_load_explicit(&g_live_bytes, memory_order_relaxed);
}
EXPORT void zcache_test_sync(void) {
}
EXPORT long zcache_test_evict(int pct) {
    (void)pct;
    return 0;
}
#endif /* ZCACHE_TEST_EXPORTS */

/* ------------------------------------------------------------------------- */
/* stream finalisation: turn a recording into a published record              */
static void ctx_finish(zs_ctx *c) {
    if (c->rec_on && c->nck && c->exhausted && !c->ended && c->ck[c->nck - 1].out == c->out.len)
        c->ck[c->nck - 1].in = c->hin.len; /* all input seen, nothing more came out */
    else
        c->exhausted = 0;
    int ok = c->rec_on && c->nck && c->out.len >= g_cfg.min_out && recording_allowed();
    uint64_t in_total = ok ? c->ck[c->nck - 1].in : 0, out_total = ok ? c->ck[c->nck - 1].out : 0;
    if (ok && (c->hin.len < in_total || c->out.len < out_total || out_total == 0)) ok = 0;
    uint32_t full = (uint32_t)(in_total / ZS_BLK), nbh = (uint32_t)((in_total + ZS_BLK - 1) / ZS_BLK);
    if (ok && c->nbh < full) ok = 0;
    if (ok && (in_total % ZS_BLK)) {
        uint32_t tl = (uint32_t)(in_total % ZS_BLK);
        uint64_t tstart = (uint64_t)full * ZS_BLK;
        uint64_t h = 0;
        if (c->nbh == full && c->hs_fill == tl) {
            h = (full == 0 && c->stage_hash_len == tl) ? c->stage_hash : XXH3_64bits(c->stage, tl);
        } else if (tstart / ZS_EXT < c->hin.n) {
            h = XXH3_64bits(c->hin.chunks[tstart / ZS_EXT] + (tstart % ZS_EXT), tl);
        } else {
            ok = 0;
        }
        if (ok) {
            if (c->nbh > full) c->bh[full] = h;
            else if (bh_push(c, h)) ok = 0;
        }
    }
    uint32_t out_full = ok ? (uint32_t)(out_total >> ZS_EXT_SHIFT) : 0;
    uint32_t out_rem  = ok ? (uint32_t)(out_total & (ZS_EXT - 1)) : 0;
    uint32_t in_full  = ok ? (uint32_t)(in_total >> ZS_EXT_SHIFT) : 0;
    uint32_t in_rem   = ok ? (uint32_t)(in_total & (ZS_EXT - 1)) : 0;
    uint32_t out_nslab = out_full, out_tlen = out_rem;
    if (out_tlen >= ZS_SLAB_KEEP_THRESH) { out_nslab++; out_tlen = 0; }
    uint32_t in_nslab = in_full, in_tlen = in_rem;
    if (in_tlen >= ZS_SLAB_KEEP_THRESH) { in_nslab++; in_tlen = 0; }
    if (out_tlen + in_tlen > ZS_TAIL_PACK_MAX) {
        if (out_tlen >= in_tlen) { out_nslab++; out_tlen = 0; }
        else { in_nslab++; in_tlen = 0; }
    }
    if (ok && (out_nslab > c->out.n || in_nslab > c->hin.n ||
               (out_tlen && out_full >= c->out.n) || (in_tlen && in_full >= c->hin.n)))
        ok = 0;
    size_t nslabs_tot = (size_t)out_nslab + (size_t)in_nslab;
    size_t off_ck = sizeof(zs_rec) + nslabs_tot * sizeof(uint8_t *);
    size_t off_bh = off_ck + (size_t)c->nck * sizeof(zs_ck);
    size_t meta_sz = off_bh + (size_t)nbh * sizeof(uint64_t);
    size_t tail_sz = (size_t)out_tlen + (size_t)in_tlen;
    int inline_tail = (tail_sz > 0 && meta_sz + tail_sz <= ZS_TAIL_PACK_MAX);
    size_t rec_alloc_sz = inline_tail ? (meta_sz + tail_sz) : meta_sz;
    uint64_t mem_bytes = ok
        ? ((uint64_t)meta_sz + (uint64_t)nslabs_tot * (uint64_t)ZS_EXT + (uint64_t)tail_sz)
        : 0;
    if (ok && mem_bytes > g_cfg.max_bytes) ok = 0;
    zs_rec *r = ok ? (zs_rec *)malloc(rec_alloc_sz) : NULL;
    if (r) memset(r, 0, sizeof(zs_rec));
    uint8_t *tail = NULL;
    if (r && tail_sz > 0) {
        if (inline_tail) {
            tail = (uint8_t *)r + meta_sz;
            r->tail_owned = 0;
        } else {
            tail = (uint8_t *)malloc(tail_sz);
            r->tail_owned = 1;
        }
    }
    if (r && (tail || tail_sz == 0)) {
        if (out_nslab) memcpy(r->slabs, c->out.chunks, (size_t)out_nslab * sizeof(uint8_t *));
        if (in_nslab) memcpy(r->slabs + out_nslab, c->hin.chunks, (size_t)in_nslab * sizeof(uint8_t *));
        if (out_tlen) memcpy(tail, c->out.chunks[out_full], out_tlen);
        if (in_tlen) memcpy(tail + out_tlen, c->hin.chunks[in_full], in_tlen);
        if (c->out.n > out_nslab) slab_free_batch(c->out.chunks + out_nslab, c->out.n - out_nslab);
        if (c->hin.n > in_nslab) slab_free_batch(c->hin.chunks + in_nslab, c->hin.n - in_nslab);
        atomic_fetch_sub_explicit(&g_inflight_bytes,
                                  (long long)((uint64_t)c->out.n + (uint64_t)c->hin.n) * (long long)ZS_EXT,
                                  memory_order_relaxed);
        free(c->out.chunks);
        free(c->hin.chunks);
        memset(&c->out, 0, sizeof c->out);
        memset(&c->hin, 0, sizeof c->hin);

        zs_ck *r_ck = (zs_ck *)((uint8_t *)r + off_ck);
        uint64_t *r_bh = (uint64_t *)((uint8_t *)r + off_bh);
        if (c->nck) memcpy(r_ck, c->ck, (size_t)c->nck * sizeof(zs_ck));
        if (nbh) memcpy(r_bh, c->bh, (size_t)nbh * sizeof(uint64_t));

        r->id = atomic_fetch_add(&g_rec_id, 1) + 1;
        r->key = c->key;
        r->klen = c->klen;
        r->ended = c->ended;
        r->exhausted = c->exhausted;
        r->data_type = c->data_type;
        r->in_total = in_total;
        r->out_total = out_total;
        r->mem_bytes = mem_bytes;
        r->out_nslab = out_nslab;
        r->in_nslab = in_nslab;
        r->out_tlen = out_tlen;
        r->in_tlen = in_tlen;
        r->tail = tail;
        r->nck = c->nck;
        r->ck = r_ck;
        r->nbh = nbh;
        r->bh = r_bh;
        atomic_init(&r->refs, 1);
        atomic_fetch_add_explicit(&g_live_bytes, (long long)mem_bytes, memory_order_relaxed);

        c->nck = 0;
        c->nbh = 0;
        c->rec_on = 0;
        ADD(rec_submit, 1);
        ADD(rec_out_bytes, out_total);
        idx_publish(r);
    } else {
        if (!inline_tail) free(tail);
        free(r);
        if (c->rec_on) ADD(rec_drop, 1);
    }
    ctx_clear(c);
    maybe_write_log();
}

/* ------------------------------------------------------------------------- */
/* recording step                                                             */
static int step_record(zs_ctx *c, z_streamp s, int flush) {
    const uint8_t *in0 = (const uint8_t *)s->next_in;
    uInt ai = s->avail_in;
    uint8_t *out0 = (uint8_t *)s->next_out;
    uInt ao = s->avail_out;
    uint64_t t0 = UNLIKELY(g_cfg.log) ? now_ns() : 0;
    int ret = zng_real_inflate(s, flush);
    uInt cons = ai - s->avail_in, prod = ao - s->avail_out;
    if (UNLIKELY(g_cfg.log)) atomic_fetch_add_explicit(&S.real_ns, (unsigned long long)(now_ns() - t0), memory_order_relaxed);
    ADD(real_bytes, prod);
    if (!c->rec_on) return ret;
    c->exhausted = (ret == Z_BUF_ERROR && !cons && !prod && s->avail_in == 0);
    uint64_t out_lim = g_cfg.max_bytes < ZS_MAX_REC_OUT ? g_cfg.max_bytes : ZS_MAX_REC_OUT;
    uint64_t in_lim = g_cfg.max_bytes < ZS_MAX_REC_IN ? g_cfg.max_bytes : ZS_MAX_REC_IN;
    if ((cons && rec_in(c, in0, cons)) || (prod && buf_append(&c->out, out0, prod, out_lim)) ||
        c->hin.len > in_lim || c->out.len + c->hin.len > g_cfg.max_bytes) goto off;
    if (ret == Z_STREAM_END) {
        c->ended = 1;
        if (ck_push(c, c->hin.len, c->out.len)) goto off;
        c->ck[c->nck - 1].in = c->hin.len;
    } else if (prod) {
        if (ck_push(c, c->hin.len, c->out.len)) goto off;
    }
    c->data_type = s->data_type;
    if (ret < 0 && ret != Z_BUF_ERROR) goto off;
    return ret;
off:
    builder_off(c);
    ADD(rec_drop, 1);
    if (c->mode == M_RECORD) c->mode = M_PASS;
    return ret;
}

/* ------------------------------------------------------------------------- */
/* replay helpers                                                             */
static uint64_t ck_in_for_out(const zs_rec *r, uint64_t T) {
    uint32_t lo = 0, hi = r->nck - 1; /* smallest checkpoint with out >= T */
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (r->ck[mid].out >= T) hi = mid; else lo = mid + 1;
    }
    return r->ck[lo].in;
}

static uint64_t allowed_out(const zs_rec *r, uint64_t verified) {
    if (r->nck == 0 || r->ck[0].in > verified) return 0; /* largest checkpoint with in <= verified */
    uint32_t lo = 0, hi = r->nck - 1;
    while (lo < hi) {
        uint32_t mid = (lo + hi + 1) / 2;
        if (r->ck[mid].in <= verified) lo = mid; else hi = mid - 1;
    }
    return r->ck[lo].out;
}

/* Consume n caller bytes, verifying complete blocks.  All-or-nothing: on a mismatch the
 * state is left unchanged and -1 is returned. */
static int consume_verify(zs_ctx *c, const uint8_t *p, size_t n) {
    const zs_rec *r = c->rec;
    uint64_t v0 = c->verified;
    uint32_t s0 = c->slen;
    while (n) {
        uint64_t b = c->verified / ZS_BLK, bs = b * ZS_BLK, be = bs + ZS_BLK;
        if (be > r->in_total) be = r->in_total;
        uint32_t blen = (uint32_t)(be - bs), need = blen - c->slen;
        if (c->slen == 0 && n >= need) {
            uint64_t h;
            if (c->key_hash_valid && b == 0 && need == c->klen && p == c->key_in_ptr) {
                h = c->key_hash;
                c->key_hash_valid = 0;
            } else {
                h = XXH3_64bits(p, need);
            }
            if (h != r->bh[b]) goto bad;
            c->verified = be;
            p += need;
            n -= need;
            continue;
        }
        uint32_t k = n < need ? (uint32_t)n : need;
        memcpy(c->stage + c->slen, p, k);
        c->slen += k;
        p += k;
        n -= k;
        if (c->slen == blen) {
            if (XXH3_64bits(c->stage, blen) != r->bh[b]) goto bad;
            c->verified = be;
            c->slen = 0;
        }
    }
    return 0;
bad:
    c->verified = v0;
    c->slen = s0;
    c->key_hash_valid = 0;
    return -1;
}

static int serve(zs_ctx *c, zs_rec *r, uint64_t off, uint8_t *dst, uint64_t len) {
    (void)c;
    if (UNLIKELY(off > r->out_total || len > r->out_total - off)) return -1;
    uint64_t slab_end = r->out_tlen ? ((uint64_t)r->out_nslab << ZS_EXT_SHIFT) : r->out_total;
    while (len && off < slab_end) {
        uint32_t idx = (uint32_t)(off >> ZS_EXT_SHIFT);
        uint32_t so = (uint32_t)(off & (ZS_EXT - 1));
        uint64_t avail = slab_end - off;
        uint64_t k = ZS_EXT - so;
        if (k > avail) k = avail;
        if (k > len) k = len;
        memcpy(dst, r->slabs[idx] + so, (size_t)k);
        dst += k;
        off += k;
        len -= k;
    }
    if (len) {
        if (UNLIKELY(!r->tail)) return -1;
        uint64_t toff = off - slab_end;
        memcpy(dst, r->tail + toff, (size_t)len);
    }
    return 0;
}

static int rec_copy_in(const zs_rec *r, uint8_t *dst, uint64_t len) {
    if (UNLIKELY(len > r->in_total)) return -1;
    uint8_t *const *in_slabs = r->slabs + r->out_nslab;
    uint64_t slab_end = r->in_tlen ? ((uint64_t)r->in_nslab << ZS_EXT_SHIFT) : r->in_total;
    uint64_t off = 0;
    while (len && off < slab_end) {
        uint32_t idx = (uint32_t)(off >> ZS_EXT_SHIFT);
        uint64_t avail = slab_end - off;
        uint64_t k = ZS_EXT;
        if (k > avail) k = avail;
        if (k > len) k = len;
        memcpy(dst, in_slabs[idx], (size_t)k);
        dst += k;
        off += k;
        len -= k;
    }
    if (len) {
        if (UNLIKELY(!r->tail)) return -1;
        uint64_t toff = off - slab_end;
        memcpy(dst, r->tail + r->out_tlen + toff, (size_t)len);
    }
    return 0;
}

static zs_ctx *ctx_alloc(const char *ver) {
    zs_tls *t = tls_get();
    zs_ctx *c = NULL;
    if (t && t->free_ctx) {
        c = t->free_ctx;
        t->free_ctx = NULL;
        zs_ck *ck = c->ck;
        uint32_t ckcap = c->ckcap;
        uint64_t *bh = c->bh;
        uint32_t bhcap = c->bhcap;
        memset(c, 0, offsetof(zs_ctx, stage));
        c->ck = ck;
        c->ckcap = ckcap;
        c->bh = bh;
        c->bhcap = bhcap;
    } else {
        c = (zs_ctx *)malloc(sizeof *c);
        if (!c) return NULL;
        memset(c, 0, offsetof(zs_ctx, stage));
    }
    if (ver) snprintf(c->ver, sizeof c->ver, "%s", ver);
    return c;
}

static void ctx_recycle(zs_ctx *c) {
    if (!c) return;
    ctx_clear(c);
    zs_tls *t = (zs_tls *)pthread_getspecific(g_tls_key);
    if (t && !t->free_ctx) {
        t->free_ctx = c;
        return;
    }
    ctx_destroy(c);
}

static int ensure_real_init(zs_ctx *c, z_streamp s) {
    if (LIKELY(c->real_inited)) return Z_OK;
    Bytef *uin = (Bytef *)s->next_in;
    uInt uai = s->avail_in;
    Bytef *uout = (Bytef *)s->next_out;
    uInt uao = s->avail_out;
    uLong tin = s->total_in, tout = s->total_out;
    int dt = s->data_type;
    uLong adler = s->adler;
    s->state = NULL;
    int rc = zng_real_inflateInit2_(s, -MAX_WBITS, c->ver[0] ? c->ver : ZLIB_VERSION, (int)sizeof(z_stream));
    s->next_in = uin;
    s->avail_in = uai;
    s->next_out = uout;
    s->avail_out = uao;
    s->total_in = tin;
    s->total_out = tout;
    s->data_type = dt;
    s->adler = adler;
    if (rc == Z_OK) c->real_inited = 1;
    else s->state = (struct internal_state *)c;
    return rc;
}

/* Rebuild the real inflate state from the replayed prefix so that it has produced exactly
 * c->delivered bytes.  If capture is set the regenerated prefix becomes the start of a new
 * recording.  On success c->pend/plen hold the compressed prefix and c->dpos the first byte
 * real zlib has not consumed yet. */
static int rebuild(zs_ctx *c, z_streamp s, int capture) {
    zs_rec *r = c->rec;
    size_t plen = (size_t)(c->verified + c->slen);
    if (c->verified > r->in_total) return -1;
    uint8_t *P = (uint8_t *)malloc(plen ? plen : 1);
    if (!P) return -1;
    if (c->verified && rec_copy_in(r, P, c->verified)) { free(P); return -1; }
    memcpy(P + c->verified, c->stage, c->slen);

    if (ensure_real_init(c, s) != Z_OK) { free(P); return -1; }

    Bytef *uin = (Bytef *)s->next_in;
    uInt uai = s->avail_in;
    Bytef *uout = s->next_out;
    uInt uao = s->avail_out;
    uLong tin = s->total_in, tout = s->total_out;
    int dt = s->data_type;
    uLong adler = s->adler;
    uint64_t D = c->delivered, prod = 0;
    size_t pos = 0;
    int rc = 0;
    builder_off(c);
    if (capture) builder_on(c);
    uint8_t *tmp = (uint8_t *)malloc(ZS_EXT);
    if (!tmp) rc = -1;
    while (rc == 0 && prod < D) {
        uInt cap = (D - prod) > ZS_EXT ? ZS_EXT : (uInt)(D - prod);
        s->next_in = P + pos;
        s->avail_in = (uInt)(plen - pos);
        s->next_out = tmp;
        s->avail_out = cap;
        int ret = zng_real_inflate(s, Z_NO_FLUSH);
        uInt cons = (uInt)(plen - pos) - s->avail_in, p = cap - s->avail_out;
        pos += cons;
        prod += p;
        if (c->rec_on && p && buf_append(&c->out, tmp, p, g_cfg.max_bytes < ZS_MAX_REC_OUT ? g_cfg.max_bytes : ZS_MAX_REC_OUT)) builder_off(c);
        if (ret == Z_STREAM_END) {
            if (prod != D) rc = -1;
            break;
        }
        if ((ret != Z_OK && ret != Z_BUF_ERROR) || (!cons && !p)) rc = -1;
    }
    free(tmp);
    if (rc == 0 && c->rec_on) {
        int okc = rec_in(c, P, plen) == 0;
        for (uint32_t i = 0; okc && i < r->nck; i++) {
            const zs_ck *k = &r->ck[i];
            if (k->out > D) break;
            if (k->in <= pos && ck_push(c, k->in, k->out)) okc = 0;
        }
        if (okc && D && ck_push(c, pos, D)) okc = 0;
        if (!okc) builder_off(c);
    } else {
        builder_off(c);
    }
    s->next_in = uin;
    s->avail_in = uai;
    s->next_out = uout;
    s->avail_out = uao;
    s->total_in = tin;
    s->total_out = tout;
    s->data_type = dt;
    s->adler = adler;
    if (rc) {
        free(P);
        return -1;
    }
    free(c->pend);
    c->pend = P;
    c->plen = plen;
    c->dpos = pos;
    return 0;
}

static int step_drain(zs_ctx *c, z_streamp s, int flush);

static int fallback(zs_ctx *c, z_streamp s, int flush, int why) {
    if (why == 0) ADD(fb_diverge, 1); else if (why == 1) ADD(fb_extend, 1); else ADD(fb_other, 1);
    if (rebuild(c, s, recording_allowed())) {
        c->mode = M_BROKEN;
        return Z_DATA_ERROR;
    }
    rec_release(c->rec);
    c->rec = NULL;
    c->ended = 0;
    c->exhausted = 0;
    c->mode = M_DRAIN;
    return step_drain(c, s, flush);
}

static int step_drain(zs_ctx *c, z_streamp s, int flush) {
    int progressed = 0;
    if (c->dpos < c->plen) {
        if (s->avail_out == 0) return Z_BUF_ERROR;
        Bytef *uin = (Bytef *)s->next_in;
        uInt uai = s->avail_in;
        uLong tin = s->total_in;
        uint8_t *out0 = (uint8_t *)s->next_out;
        uInt ao = s->avail_out;
        s->next_in = c->pend + c->dpos;
        s->avail_in = (uInt)(c->plen - c->dpos);
        uint64_t t0 = UNLIKELY(g_cfg.log) ? now_ns() : 0;
        int ret = zng_real_inflate(s, flush);
        if (UNLIKELY(g_cfg.log)) atomic_fetch_add_explicit(&S.real_ns, (unsigned long long)(now_ns() - t0), memory_order_relaxed);
        uInt cons = (uInt)(c->plen - c->dpos) - s->avail_in, prod = ao - s->avail_out;
        ADD(real_bytes, prod);
        c->dpos += cons;
        s->next_in = uin;
        s->avail_in = uai;
        s->total_in = tin; /* those bytes were already reported as consumed */
        if (cons || prod) progressed = 1;
        if (c->rec_on) {
            uint64_t out_lim = g_cfg.max_bytes < ZS_MAX_REC_OUT ? g_cfg.max_bytes : ZS_MAX_REC_OUT;
            if (prod && (buf_append(&c->out, out0, prod, out_lim) || c->out.len + c->hin.len > g_cfg.max_bytes)) builder_off(c);
            else if (ret == Z_STREAM_END) {
                c->ended = 1;
                if (ck_push(c, c->dpos, c->out.len)) builder_off(c);
                else c->ck[c->nck - 1].in = c->dpos;
            } else if (prod && ck_push(c, c->dpos, c->out.len)) builder_off(c);
            c->data_type = s->data_type;
        }
        if (ret == Z_STREAM_END) return ret;
        if (ret < 0 && ret != Z_BUF_ERROR) { builder_off(c); return ret; }
        if (c->dpos < c->plen) return progressed ? Z_OK : ret;
    }
    /* internal input drained: continue on the caller's input */
    free(c->pend);
    c->pend = NULL;
    c->plen = c->dpos = 0;
    c->mode = c->rec_on ? M_RECORD : M_PASS;
    if (s->avail_out == 0) return progressed ? Z_OK : Z_BUF_ERROR;
    int r2;
    if (c->mode == M_RECORD) r2 = step_record(c, s, flush);
    else r2 = zng_real_inflate(s, flush);
    if (r2 == Z_BUF_ERROR && progressed) return Z_OK;
    return r2;
}

static int step_replay(zs_ctx *c, z_streamp s, int flush) {
    zs_rec *r = c->rec;
    if (flush != Z_NO_FLUSH && flush != Z_SYNC_FLUSH) return fallback(c, s, flush, 2);
    uInt ao = s->avail_out;
    if (ao == 0) return Z_BUF_ERROR;
    uint64_t t0 = UNLIKELY(g_cfg.log) ? now_ns() : 0;
    uint64_t hlen = c->verified + c->slen;
    uint64_t want = c->delivered + ao;
    uint64_t T = want < r->out_total ? want : r->out_total;
    int need_end = (r->ended || r->exhausted) && T == r->out_total;
    uint64_t need_in;
    if (need_end) need_in = r->in_total;
    else if (T > c->delivered) need_in = ck_in_for_out(r, T);
    else need_in = hlen;
    uint64_t need_v = need_end ? r->in_total : ((need_in + ZS_BLK - 1) / ZS_BLK) * ZS_BLK;
    if (need_v > r->in_total) need_v = r->in_total;
    uInt take = 0;
    if (need_v > hlen) {
        uint64_t m = need_v - hlen;
        take = s->avail_in < m ? s->avail_in : (uInt)m;
    }
    if (take) {
        if (consume_verify(c, (const uint8_t *)s->next_in, take)) return fallback(c, s, flush, 0);
        s->next_in += take;
        s->avail_in -= take;
        s->total_in += take;
    }
    uint64_t A = allowed_out(r, c->verified);
    uint64_t lim = T < A ? T : A;
    uint64_t give = lim > c->delivered ? lim - c->delivered : 0;
    if (give) {
        if (serve(c, r, c->delivered, (uint8_t *)s->next_out, give)) {
            int rr = fallback(c, s, flush, 2);
            return (take && rr == Z_BUF_ERROR) ? Z_OK : rr;
        }
        s->next_out += give;
        s->avail_out -= (uInt)give;
        s->total_out += give;
        c->delivered += give;
        ADD(hit_bytes, give);
    }
    s->data_type = r->data_type;
    if (UNLIKELY(g_cfg.log)) atomic_fetch_add_explicit(&S.hit_ns, (unsigned long long)(now_ns() - t0), memory_order_relaxed);
    int at_end = c->delivered == r->out_total && c->verified + c->slen >= r->in_total;
    if (r->ended && at_end) return Z_STREAM_END;
    if (r->exhausted && at_end && s->avail_in == 0)
        return (give || take) ? Z_OK : Z_BUF_ERROR; /* real zlib has nothing more either */
    if (c->delivered == r->out_total && s->avail_out > 0 && !r->ended &&
        !(r->exhausted && !at_end && s->avail_in == 0)) {
        int rr = fallback(c, s, flush, 1);
        return ((give || take) && rr == Z_BUF_ERROR) ? Z_OK : rr;
    }
    if (give || take) return Z_OK;
    /* No progress although the caller has no more input to give (end of its data):
     * real zlib may still be able to produce output from the bytes seen so far
     * (e.g. a partially verified last block), so let it decide. */
    if (s->avail_in == 0) return fallback(c, s, flush, 2);
    return Z_BUF_ERROR;
}

static int step_pending(zs_ctx *c, z_streamp s, int flush) {
    if (s->avail_in == 0) {
        if (ensure_real_init(c, s) != Z_OK) return Z_MEM_ERROR;
        return zng_real_inflate(s, flush); /* state stays fresh */
    }
    if (s->avail_out == 0 || (flush != Z_NO_FLUSH && flush != Z_SYNC_FLUSH)) {
        if (ensure_real_init(c, s) != Z_OK) return Z_MEM_ERROR;
        c->mode = M_PASS;
        return zng_real_inflate(s, flush);
    }
    uint32_t klen = s->avail_in < ZS_KEYLEN ? s->avail_in : ZS_KEYLEN;
    uint64_t khash = XXH3_64bits(s->next_in, klen);
    c->klen = klen;
    c->key = khash ^ ((uint64_t)klen * 0x9E3779B97F4A7C15ull);
    c->key_hash = khash;
    c->key_in_ptr = (const uint8_t *)s->next_in;
    c->key_hash_valid = 1;
    zs_rec *r = idx_find(c->key, klen);
    if (r) {
        c->rec = r;
        c->mode = M_REPLAY;
        c->delivered = c->verified = 0;
        c->slen = 0;
        ADD(hit_streams, 1);
        maybe_write_log();
        int rr = step_replay(c, s, flush);
        c->key_hash_valid = 0;
        return rr;
    }
    ADD(miss_streams, 1);
    if (ensure_real_init(c, s) != Z_OK) {
        c->key_hash_valid = 0;
        return Z_MEM_ERROR;
    }
    if (recording_allowed()) {
        c->mode = M_RECORD;
        builder_on(c);
        ADD(rec_streams, 1);
        int rr = step_record(c, s, flush);
        c->key_hash_valid = 0;
        return rr;
    }
    c->key_hash_valid = 0;
    c->mode = M_PASS;
    return zng_real_inflate(s, flush);
}

/* bring the real state in sync (used before non-inflate calls on a stream) */
static int ctx_detach(z_streamp s) {
    zs_ctx *c = ctx_get(s);
    if (!c) return 0;
    if (c->mode == M_BROKEN) return -1;
    if (ensure_real_init(c, s) != Z_OK) return -1;
    if (c->mode == M_REPLAY) {
        if (rebuild(c, s, 0)) {
            c->mode = M_BROKEN;
            return -1;
        }
        c->mode = M_DRAIN;
    }
    if (c->mode == M_DRAIN && c->dpos < c->plen) {
        c->mode = M_BROKEN;
        return -1;
    }
    ctx_recycle(ctx_take(s));
    return 0;
}

/* ------------------------------------------------------------------------- */
/* exported zlib API                                                          */
EXPORT int inflate(z_streamp s, int flush) {
    if (LIKELY(atomic_load_explicit(&g_nctx, memory_order_relaxed) == 0) || UNLIKELY(!s))
        return zng_real_inflate(s, flush);
    zs_ctx *c = ctx_get(s);
    if (!c) return zng_real_inflate(s, flush);
    switch (c->mode) {
    case M_PENDING: return step_pending(c, s, flush);
    case M_RECORD: return step_record(c, s, flush);
    case M_REPLAY: return step_replay(c, s, flush);
    case M_DRAIN: return step_drain(c, s, flush);
    case M_BROKEN: return Z_STREAM_ERROR;
    default: return zng_real_inflate(s, flush);
    }
}

EXPORT int inflateInit2_(z_streamp s, int wb, const char *ver, int size) {
    if (s) {
        zs_ctx *old = ctx_take(s);
        if (old) {
            if (!old->real_inited) s->state = NULL;
            ctx_recycle(old);
        }
    }
    if (s && wb == -MAX_WBITS && ver && ver[0] == ZLIB_VERSION[0] &&
        size == (int)sizeof(z_stream) && s->zalloc == NULL && s->zfree == NULL && zs_engaged()) {
        zs_ctx *c = ctx_alloc(ver);
        if (c) {
            c->strm = s;
            c->mode = M_PENDING;
            c->real_inited = 0;
            s->msg = NULL;
            s->total_in = 0;
            s->total_out = 0;
            s->adler = 0;
            s->data_type = 0;
            s->state = (struct internal_state *)c;
            ctx_put(c);
            return Z_OK;
        }
    }
    int ret = zng_real_inflateInit2_(s, wb, ver, size);
    if (ret == Z_OK && wb == -MAX_WBITS && zs_engaged()) {
        zs_ctx *c = ctx_alloc(ver);
        if (c) {
            c->strm = s;
            c->mode = M_PENDING;
            c->real_inited = 1;
            ctx_put(c);
        }
    }
    return ret;
}

EXPORT int inflateInit_(z_streamp s, const char *ver, int size) {
    if (s) {
        zs_ctx *old = ctx_take(s);
        if (old) {
            if (!old->real_inited) s->state = NULL;
            ctx_recycle(old);
        }
    }
    return zng_real_inflateInit_(s, ver, size);
}

EXPORT int inflateEnd(z_streamp s) {
    zs_ctx *c = s ? ctx_take(s) : NULL;
    if (c) {
        int had_real = c->real_inited;
        ctx_finish(c);
        ctx_recycle(c);
        if (!had_real) {
            s->state = NULL;
            return Z_OK;
        }
    }
    return zng_real_inflateEnd(s);
}

static void reset_ctx(z_streamp s, int keep_engaged) {
    zs_ctx *c = ctx_get(s);
    if (!c) return;
    if (keep_engaged) {
        ctx_finish(c); /* back to PENDING, stays in the map */
    } else {
        c = ctx_take(s);
        if (c) { ctx_finish(c); ctx_recycle(c); }
    }
}

EXPORT int inflateReset(z_streamp s) {
    zs_ctx *c = s ? ctx_get(s) : NULL;
    if (c && !c->real_inited) {
        ctx_finish(c);
        s->total_in = 0;
        s->total_out = 0;
        s->msg = NULL;
        s->adler = 0;
        s->data_type = 0;
        return Z_OK;
    }
    int ret = zng_real_inflateReset(s);
    if (s) reset_ctx(s, ret == Z_OK);
    return ret;
}

EXPORT int inflateResetKeep(z_streamp s) {
    zs_ctx *c = s ? ctx_get(s) : NULL;
    if (c && !c->real_inited) {
        ctx_finish(c);
        s->total_in = 0;
        s->total_out = 0;
        s->msg = NULL;
        s->adler = 0;
        s->data_type = 0;
        return Z_OK;
    }
    int ret = zng_real_inflateResetKeep(s);
    if (s) reset_ctx(s, ret == Z_OK);
    return ret;
}

EXPORT int inflateReset2(z_streamp s, int wb) {
    zs_ctx *c = s ? ctx_get(s) : NULL;
    if (c && !c->real_inited) {
        if (wb == -MAX_WBITS) {
            ctx_finish(c);
            s->total_in = 0;
            s->total_out = 0;
            s->msg = NULL;
            s->adler = 0;
            s->data_type = 0;
            return Z_OK;
        }
        if (ensure_real_init(c, s) != Z_OK) return Z_MEM_ERROR;
    }
    int ret = zng_real_inflateReset2(s, wb);
    if (s) reset_ctx(s, ret == Z_OK && wb == -MAX_WBITS);
    return ret;
}

EXPORT int inflateCopy(z_streamp dest, z_streamp source) {
    if (dest) {
        zs_ctx *old = ctx_take(dest);
        if (old) {
            if (!old->real_inited) dest->state = NULL;
            ctx_recycle(old);
        }
    }
    if (source && ctx_detach(source)) return Z_STREAM_ERROR;
    return zng_real_inflateCopy(dest, source);
}

EXPORT int inflateSetDictionary(z_streamp s, const Bytef *d, uInt n) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return zng_real_inflateSetDictionary(s, d, n);
}

EXPORT int inflateGetDictionary(z_streamp s, Bytef *d, uInt *n) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return zng_real_inflateGetDictionary(s, d, n);
}

EXPORT int inflateSync(z_streamp s) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return zng_real_inflateSync(s);
}

EXPORT int inflateSyncPoint(z_streamp s) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return zng_real_inflateSyncPoint(s);
}

EXPORT int inflatePrime(z_streamp s, int bits, int value) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return zng_real_inflatePrime(s, bits, value);
}

EXPORT long inflateMark(z_streamp s) {
    if (s && ctx_detach(s)) return -(1L << 16);
    return zng_real_inflateMark(s);
}

EXPORT int inflateGetHeader(z_streamp s, gz_headerp h) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return zng_real_inflateGetHeader(s, h);
}

EXPORT int inflateUndermine(z_streamp s, int subvert) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return zng_real_inflateUndermine(s, subvert);
}

EXPORT int inflateValidate(z_streamp s, int check) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return zng_real_inflateValidate(s, check);
}

EXPORT unsigned long inflateCodesUsed(z_streamp s) {
    if (s && ctx_detach(s)) return (unsigned long)-1;
    return zng_real_inflateCodesUsed(s);
}
