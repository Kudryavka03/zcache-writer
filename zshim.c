// zshim.c - libz.so shim with a per-process decompression cache ("zcache").
//
// All zlib symbols are forwarded to the real zlib-ng library (libzcore.so).
// For whitelisted processes, raw-deflate streams (inflateInit2_ with windowBits = -15,
// which is how APK/ZIP entries are read) are cached at the *content* level:
//   * the first time a compressed stream is decoded, its decompressed output and its compressed
//     input are written to a per-process temp file (unlinked right away, so it disappears when
//     the process dies), together with 4 KiB block hashes of the input and (input, output)
//     checkpoints kept in memory;
//   * when the same compressed stream is decoded again, the output is read back from the temp
//     file instead of being inflated again.  Every compressed byte the caller hands in is
//     verified against the recorded block hashes before any output that depends on it is
//     returned.  On a mismatch, or when the caller wants more data than was recorded, the real
//     inflate state is rebuilt from the bytes seen so far and decoding continues with real
//     zlib-ng (the longer stream is then recorded again).
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "zlib.h"
#include <android/dlext.h>
#define XXH_INLINE_ALL
#include "xxhash.h"
#include "tramp_names.h"

#define EXPORT __attribute__((visibility("default")))
#define HIDDEN __attribute__((visibility("hidden")))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif

#define ZS_BLK 4096u                  /* verification block of compressed input */
#define ZS_EXT (64u * 1024u)          /* file extent (allocation unit) */
#define ZS_KEYLEN 4096u               /* bytes of the first input chunk used as lookup key */
#define ZS_MAX_REC_OUT (96ull << 20)  /* max decompressed bytes recorded per stream */
#define ZS_MAX_REC_IN (48ull << 20)   /* max compressed bytes recorded per stream */
#define ZS_NBUCKET 4096u
#define ZS_NCTX 1024u
#define ZS_MAX_PER_KEY 4

/* Legacy persistent file names are kept only so startup cleanup removes leftovers. */
#define ZS_PERSIST_DATA_NAME  "zlib_ng_zcache_persist_data.bin"
#define ZS_PERSIST_IDX_NAME   "zlib_ng_zcache_persist_index.bin"
#define ZS_PERSIST_IDX_TMP    "zlib_ng_zcache_persist_index.bin.tmp"
#define ZS_TEMP_PREFIX        "zlib_ng_zcache_temp_"
#define ZS_LOG_NAME           "zlib_ng_zcache_stats.log"
#define ZS_LOG_TMP            "zlib_ng_zcache_stats.log.tmp"

/* ------------------------------------------------------------------------- */
/* data symbols (copies of zlib-ng's)                                         */
EXPORT const char deflate_copyright[] =
    " deflate 1.3.2 Copyright 1995-2026 Jean-loup Gailly and Mark Adler ";
EXPORT const char inflate_copyright[] = " inflate 1.3.2 Copyright 1995-2026 Mark Adler ";
EXPORT const char *const z_errmsg[10] = {
    "need dictionary", "stream end", "", "file error", "stream error",
    "data error", "insufficient memory", "buffer error", "incompatible version", ""};

/* ------------------------------------------------------------------------- */
/* real functions                                                             */
HIDDEN void *zs_tramp_ptrs[ZS_NTRAMP];

typedef int (*f_inflate)(z_streamp, int);
typedef int (*f_init2)(z_streamp, int, const char *, int);
typedef int (*f_init)(z_streamp, const char *, int);
typedef int (*f_strm)(z_streamp);
typedef int (*f_strm_int)(z_streamp, int);
typedef int (*f_copy)(z_streamp, z_streamp);
typedef int (*f_setdict)(z_streamp, const Bytef *, uInt);
typedef int (*f_getdict)(z_streamp, Bytef *, uInt *);
typedef int (*f_prime)(z_streamp, int, int);
typedef long (*f_mark)(z_streamp);
typedef int (*f_header)(z_streamp, gz_headerp);
typedef unsigned long (*f_codes)(z_streamp);

static struct {
    f_inflate inflate;
    f_init2 init2;
    f_init init;
    f_strm end, reset, resetkeep, sync, syncpoint;
    f_strm_int reset2, undermine, validate;
    f_copy copy;
    f_setdict setdict;
    f_getdict getdict;
    f_prime prime;
    f_mark mark;
    f_header header;
    f_codes codes;
} R;

static int zs_missing(void) { return Z_STREAM_ERROR; }

static void zs_die(const char *msg) {
    (void)!write(2, msg, strlen(msg));
    abort();
}

__attribute__((constructor)) static void zs_load_core(void);

/* The real zlib-ng library is embedded in this very file (appended at a 16 KiB aligned offset,
 * described by a trailer) and loaded straight from it, so the module only needs to replace
 * the single file /system/lib64/libz.so. */
static char g_self[512];

/* optional ASCII config block appended by the module at boot:
 *   <core trailer> <config text> "ZSHIMCONF:%010d:%010d\n" (offset, length) */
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

static void *zs_load_embedded(void) {
    Dl_info di;
    if (!dladdr((void *)&zs_load_core, &di) || !di.dli_fname) return NULL;
    snprintf(g_self, sizeof g_self, "%s", di.dli_fname);
    int fd = open(di.dli_fname, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct { char magic[16]; uint64_t off, size; } tr;
    void *h = NULL;
    off_t end = lseek(fd, 0, SEEK_END), coff, clen;
    if (zs_conf_block(fd, end, &coff, &clen)) end = coff; /* core trailer sits right before the config */
    if (end > (off_t)sizeof tr && pread(fd, &tr, sizeof tr, end - (off_t)sizeof tr) == (ssize_t)sizeof tr &&
        !memcmp(tr.magic, "ZSHIM-CORE-V1\0\0\0", 16) && tr.off % 16384 == 0 &&
        tr.off + tr.size + sizeof tr <= (uint64_t)end) {
        android_dlextinfo ex;
        memset(&ex, 0, sizeof ex);
        ex.flags = ANDROID_DLEXT_USE_LIBRARY_FD | ANDROID_DLEXT_USE_LIBRARY_FD_OFFSET;
        ex.library_fd = fd;
        ex.library_fd_offset = (off64_t)tr.off;
        h = android_dlopen_ext("libzcore.so", RTLD_NOW | RTLD_LOCAL, &ex);
    }
    close(fd);
    return h;
}

__attribute__((constructor)) static void zs_load_core(void) {
    void *h = NULL;
    if (getuid() == 0) {
        const char *e = getenv("ZSHIM_CORE");
        if (e && *e) h = dlopen(e, RTLD_NOW | RTLD_LOCAL);
    }
    if (!h) h = zs_load_embedded();
    if (!h) h = dlopen("/system/lib64/libzcore.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) zs_die("zshim: cannot load the embedded zlib-ng core\n");
    for (int i = 0; i < ZS_NTRAMP; i++) {
        void *p = dlsym(h, zs_tramp_names[i]);
        zs_tramp_ptrs[i] = p ? p : (void *)zs_missing;
    }
#define LOAD(field, name)                                   \
    do {                                                    \
        R.field = (__typeof__(R.field))dlsym(h, name);      \
        if (!R.field) zs_die("zshim: missing " name "\n");  \
    } while (0)
#define LOAD_OPT(field, name)                               \
    do {                                                    \
        R.field = (__typeof__(R.field))dlsym(h, name);      \
    } while (0)
    LOAD(inflate, "inflate");
    LOAD(init2, "inflateInit2_");
    LOAD(init, "inflateInit_");
    LOAD(end, "inflateEnd");
    LOAD(reset, "inflateReset");
    LOAD_OPT(resetkeep, "inflateResetKeep");
    LOAD(sync, "inflateSync");
    LOAD(syncpoint, "inflateSyncPoint");
    LOAD(reset2, "inflateReset2");
    LOAD_OPT(undermine, "inflateUndermine");
    LOAD_OPT(validate, "inflateValidate");
    LOAD(copy, "inflateCopy");
    LOAD(setdict, "inflateSetDictionary");
    LOAD(getdict, "inflateGetDictionary");
    LOAD(prime, "inflatePrime");
    LOAD(mark, "inflateMark");
    LOAD(header, "inflateGetHeader");
    LOAD_OPT(codes, "inflateCodesUsed");
#undef LOAD
#undef LOAD_OPT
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

static int g_fd = -1;
static const uint8_t *g_data_map;
static uint64_t g_data_map_len;
static atomic_ullong g_file_end;
static volatile uint8_t g_pop_sink;
static atomic_llong g_live_bytes;  /* bytes in allocated data extents */
static atomic_int g_rec_disabled;
static atomic_ullong g_rec_id;
static pthread_key_t g_tls_key;

static pthread_mutex_t g_ext_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *g_ext_bmap;
static uint64_t g_ext_bmap_slots;
static uint64_t g_ext_alloc_limit;
static uint64_t g_ext_cursor;

static struct {
    atomic_ullong rec_streams, rec_submit, rec_drop, rec_out_bytes;
    atomic_ullong hit_streams, hit_bytes, miss_streams;
    atomic_ullong fb_diverge, fb_extend, fb_other;
    atomic_ullong real_bytes, real_ns, hit_ns;
    atomic_ullong records, superseded;
} S;

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#define ADD(f, v) atomic_fetch_add_explicit(&S.f, (unsigned long long)(v), memory_order_relaxed)

/* ------------------------------------------------------------------------- */
/* file io + extents                                                          */
static int pwrite_fd_full(int fd, const void *buf, size_t len, uint64_t off) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len) {
        ssize_t w = pwrite(fd, p, len, (off_t)off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; len -= (size_t)w; off += (uint64_t)w;
    }
    return 0;
}

static int pread_fd_full(int fd, void *buf, size_t len, uint64_t off) {
    uint8_t *p = (uint8_t *)buf;
    while (len) {
        ssize_t r = pread(fd, p, len, (off_t)off);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;
        p += r; len -= (size_t)r; off += (uint64_t)r;
    }
    return 0;
}

static int pwrite_full(const void *buf, size_t len, uint64_t off) {
    return pwrite_fd_full(g_fd, buf, len, off);
}

static int pread_full(void *buf, size_t len, uint64_t off) {
    return pread_fd_full(g_fd, buf, len, off);
}

/* ---- write-buffer pool (bounded, reused: no page faults in steady state) ---- */
#define ZS_POOL_MAX 512 /* 32 MiB of in-flight write buffers */
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_pool[ZS_POOL_MAX];
static int g_pool_idle, g_pool_total;

static uint8_t *chunk_get(void) {
    uint8_t *p = NULL;
    int alloc = 0;
    pthread_mutex_lock(&g_pool_lock);
    if (g_pool_idle) p = g_pool[--g_pool_idle];
    else if (g_pool_total < ZS_POOL_MAX) { g_pool_total++; alloc = 1; }
    pthread_mutex_unlock(&g_pool_lock);
    if (alloc && !(p = (uint8_t *)malloc(ZS_EXT))) {
        pthread_mutex_lock(&g_pool_lock);
        g_pool_total--;
        pthread_mutex_unlock(&g_pool_lock);
    }
    return p;
}

static void chunk_put(uint8_t *p) {
    if (!p) return;
    pthread_mutex_lock(&g_pool_lock);
    g_pool[g_pool_idle++] = p;
    pthread_mutex_unlock(&g_pool_lock);
}

static void pool_trim(void) {
    pthread_mutex_lock(&g_pool_lock);
    while (g_pool_idle) {
        free(g_pool[--g_pool_idle]);
        g_pool_total--;
    }
    pthread_mutex_unlock(&g_pool_lock);
}

static int bmap_init(uint64_t alloc_limit, uint64_t bmap_slots, int reserve_slot0) {
    if (bmap_slots < alloc_limit) bmap_slots = alloc_limit;
    uint64_t words = (bmap_slots + 63ull) / 64ull;
    uint64_t *b = words ? (uint64_t *)calloc((size_t)words, sizeof(uint64_t)) : NULL;
    if (words && !b) return -1;
    pthread_mutex_lock(&g_ext_lock);
    free(g_ext_bmap);
    g_ext_bmap = b;
    g_ext_bmap_slots = bmap_slots;
    g_ext_alloc_limit = alloc_limit;
    g_ext_cursor = reserve_slot0 ? 1ull : 0ull;
    if (reserve_slot0 && bmap_slots > 0) g_ext_bmap[0] |= 1ull;
    pthread_mutex_unlock(&g_ext_lock);
    return 0;
}

static uint64_t ext_alloc(void) {
    uint64_t res = UINT64_MAX;
    pthread_mutex_lock(&g_ext_lock);
    if (!g_ext_bmap || g_ext_alloc_limit == 0 ||
        (uint64_t)atomic_load_explicit(&g_live_bytes, memory_order_relaxed) + ZS_EXT > g_cfg.max_bytes) {
        pthread_mutex_unlock(&g_ext_lock);
        return UINT64_MAX;
    }
    uint64_t lim = g_ext_alloc_limit;
    uint64_t nwords = (lim + 63ull) / 64ull;
    uint64_t start_w = (g_ext_cursor < lim ? g_ext_cursor : 0ull) / 64ull;
    for (uint64_t step = 0; step < nwords; step++) {
        uint64_t w = start_w + step;
        if (w >= nwords) w -= nwords;
        uint64_t word = g_ext_bmap[w];
        if (word == ~0ull) continue;
        unsigned bit = (unsigned)__builtin_ctzll(~word);
        uint64_t slot = w * 64ull + bit;
        if (slot >= lim) continue;
        g_ext_bmap[w] = word | (1ull << bit);
        g_ext_cursor = (slot + 1ull < lim) ? (slot + 1ull) : 0ull;
        atomic_fetch_add_explicit(&g_live_bytes, (long long)ZS_EXT, memory_order_relaxed);
        res = slot * ZS_EXT;
        break;
    }
    pthread_mutex_unlock(&g_ext_lock);
    return res;
}

static void ext_punch(uint64_t *ext, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        uint64_t s = ext[i], e = s + ZS_EXT;
        while (i + 1 < n && ext[i + 1] == e) { e += ZS_EXT; i++; } /* merge contiguous */
        fallocate(g_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)s, (off_t)(e - s));
    }
    pthread_mutex_lock(&g_ext_lock);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t slot = ext[i] / ZS_EXT;
        if (slot < g_ext_bmap_slots) {
            uint64_t mask = 1ull << (slot & 63u);
            if (g_ext_bmap[slot >> 6] & mask) {
                g_ext_bmap[slot >> 6] &= ~mask;
                atomic_fetch_sub_explicit(&g_live_bytes, (long long)ZS_EXT, memory_order_relaxed);
                if (slot < g_ext_cursor) g_ext_cursor = slot;
            }
        }
    }
    pthread_mutex_unlock(&g_ext_lock);
}

/* ---- background writer: all file writes/punches happen on one thread, in order ---- */
struct zs_rec;
static void idx_publish(struct zs_rec *n);
enum { W_WRITE, W_PUBLISH, W_PUNCH };
typedef struct zs_wj {
    struct zs_wj *next;
    int type;
    uint8_t pop;
    uint32_t len;
    uint64_t off;
    uint8_t *buf;
    struct zs_rec *rec;
    uint64_t *ext;
} zs_wj;

static pthread_mutex_t g_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_q_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_q_idle = PTHREAD_COND_INITIALIZER;
static zs_wj *g_q_head, *g_q_tail;
static int g_q_busy;
static int g_writer_ok;
static atomic_ullong g_activity;

static void q_push(zs_wj *j) {
    j->next = NULL;
    pthread_mutex_lock(&g_q_lock);
    if (g_q_tail) g_q_tail->next = j; else g_q_head = j;
    g_q_tail = j;
    pthread_cond_signal(&g_q_cond);
    pthread_mutex_unlock(&g_q_lock);
}

/* Pre-fault read-only PTEs for newly written output extents on the background writer thread
 * so the first M_REPLAY on UnityMain hits already-present PTEs with zero minor faults. */
static void populate_map_range(uint64_t off, uint32_t len) {
    static atomic_int no_madv_pop;
    const uint8_t *pmap = g_data_map;
    if (!pmap || len == 0 || off >= g_data_map_len) return;
    size_t n = (off + len <= g_data_map_len) ? (size_t)len : (size_t)(g_data_map_len - off);
    if (!atomic_load_explicit(&no_madv_pop, memory_order_relaxed)) {
        if (madvise((void *)(pmap + off), n, MADV_POPULATE_READ) == 0) return;
        if (errno == EINVAL || errno == ENOSYS)
            atomic_store_explicit(&no_madv_pop, 1, memory_order_relaxed);
    }
    uint8_t acc = 0;
    for (size_t p = 0; p < n; p += 4096) acc ^= pmap[off + p];
    acc ^= pmap[off + n - 1];
    g_pop_sink ^= acc;
}

static void commit_extent_write(const uint8_t *buf, uint32_t len, uint64_t off, uint8_t pop) {
    if (pwrite_full(buf, len, off) == 0) {
        if (pop) populate_map_range(off, len);
        unsigned long long end = (unsigned long long)off + len;
        unsigned long long cur = atomic_load_explicit(&g_file_end, memory_order_relaxed);
        while (end > cur &&
               !atomic_compare_exchange_weak_explicit(&g_file_end, &cur, end,
                                                      memory_order_release, memory_order_relaxed)) {
        }
    } else {
        atomic_store(&g_rec_disabled, 1);
    }
}

static void w_write(uint64_t off, uint8_t *buf, uint32_t len, uint8_t pop) {
    zs_wj *j = (zs_wj *)calloc(1, sizeof *j);
    if (!j) { /* degrade to a synchronous write */
        commit_extent_write(buf, len, off, pop);
        chunk_put(buf);
        return;
    }
    j->type = W_WRITE;
    j->pop = pop;
    j->off = off;
    j->buf = buf;
    j->len = len;
    q_push(j);
}

static void w_punch(uint64_t *ext, uint32_t n) { /* takes ownership of ext */
    zs_wj *j = (zs_wj *)calloc(1, sizeof *j);
    if (!j) { ext_punch(ext, n); free(ext); return; }
    j->type = W_PUNCH;
    j->ext = ext;
    j->len = n;
    q_push(j);
}

/* an append-only byte sequence stored in 64 KiB file extents; the extent being filled
 * lives in memory (cur) and is handed to the writer once full */
typedef struct {
    uint64_t *ext;
    uint32_t n, cap;
    uint64_t len;
    uint8_t *cur;
    uint8_t pop;
} zs_seq;

static void seq_abort(zs_seq *q) {
    uint8_t pop = q->pop;
    chunk_put(q->cur);
    if (q->n) w_punch(q->ext, q->n); /* queued after the pending writes */
    else free(q->ext);
    memset(q, 0, sizeof *q);
    q->pop = pop;
}

static void seq_flush(zs_seq *q) {
    if (q->cur) {
        uint32_t fill = (uint32_t)(q->len % ZS_EXT);
        w_write(q->ext[q->n - 1], q->cur, fill ? fill : ZS_EXT, q->pop);
        q->cur = NULL;
    }
}

static void seq_forget(zs_seq *q) { /* ownership moved elsewhere */
    uint8_t pop = q->pop;
    memset(q, 0, sizeof *q);
    q->pop = pop;
}

static int seq_append(zs_seq *q, const uint8_t *p, size_t n, uint64_t limit) {
    if (q->len + n > limit) return -1;
    while (n) {
        uint32_t off = (uint32_t)(q->len % ZS_EXT);
        if (off == 0) {
            if (q->n == q->cap) {
                uint32_t nc = q->cap ? q->cap * 2 : 8;
                uint64_t *v = (uint64_t *)realloc(q->ext, nc * sizeof(uint64_t));
                if (!v) return -1;
                q->ext = v;
                q->cap = nc;
            }
            if (!(q->cur = chunk_get())) return -1; /* writer is behind: give up this stream */
            uint64_t eoff = ext_alloc();
            if (eoff == UINT64_MAX) {
                chunk_put(q->cur);
                q->cur = NULL;
                return -1;
            }
            q->ext[q->n++] = eoff;
        }
        size_t k = ZS_EXT - off;
        if (k > n) k = n;
        memcpy(q->cur + off, p, k);
        q->len += k;
        p += k;
        n -= k;
        if (q->len % ZS_EXT == 0) {
            w_write(q->ext[q->n - 1], q->cur, ZS_EXT, q->pop);
            q->cur = NULL;
        }
    }
    return 0;
}

static int seq_read(const uint64_t *ext, uint64_t off, uint8_t *dst, size_t n) {
    while (n) {
        uint32_t bo = (uint32_t)(off % ZS_EXT);
        size_t k = ZS_EXT - bo;
        if (k > n) k = n;
        if (pread_full(dst, k, ext[off / ZS_EXT] + bo)) return -1;
        off += k;
        dst += k;
        n -= k;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* records                                                                    */
typedef struct { uint64_t in, out; } zs_ck;

typedef struct zs_rec {
    struct zs_rec *next;
    uint64_t id;
    uint64_t key;
    uint32_t klen;
    int ended, data_type, exhausted;
    uint64_t in_total, out_total;
    uint32_t nck, nbh, nin, nout;
    zs_ck *ck;
    uint64_t *bh;
    uint64_t *in_ext, *out_ext;
    atomic_int refs;
} zs_rec;

static pthread_mutex_t g_idx_lock = PTHREAD_MUTEX_INITIALIZER;
static zs_rec **g_idx;

static inline uint32_t bucket_of(uint64_t key) { return (uint32_t)(key ^ (key >> 29)) & (ZS_NBUCKET - 1); }

static void rec_release(zs_rec *r) {
    if (r && atomic_fetch_sub(&r->refs, 1) == 1) {
        if (r->nin) { w_punch(r->in_ext, r->nin); r->in_ext = NULL; }
        if (r->nout) { w_punch(r->out_ext, r->nout); r->out_ext = NULL; }
        free(r->ck);
        free(r->bh);
        free(r->in_ext);
        free(r->out_ext);
        free(r);
    }
}

static zs_rec *idx_find(uint64_t key, uint32_t klen) {
    zs_rec *best = NULL;
    pthread_mutex_lock(&g_idx_lock);
    for (zs_rec *r = g_idx[bucket_of(key)]; r; r = r->next) {
        if (r->key == key && r->klen == klen) { best = r; break; } /* newest first */
    }
    if (best) atomic_fetch_add(&best->refs, 1);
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
            r->next = drop;
            drop = r;
            ADD(superseded, 1);
            continue;
        }
        pp = &r->next;
    }
    n->next = g_idx[bucket_of(n->key)];
    g_idx[bucket_of(n->key)] = n;
    ADD(records, 1);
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
    /* recording */
    zs_seq hin, out;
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

static inline uint32_t cslot(const void *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 17;
    x *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(x >> 40) & (ZS_NCTX - 1);
}

static zs_ctx *ctx_get(z_streamp s) {
    if (LIKELY(atomic_load_explicit(&g_nctx, memory_order_acquire) == 0)) return NULL;
    pthread_mutex_lock(&g_ctx_lock);
    zs_ctx *c = g_ctx[cslot(s)];
    while (c && c->strm != s) c = c->next;
    pthread_mutex_unlock(&g_ctx_lock);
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
        atomic_fetch_sub(&g_nctx, 1);
    }
    pthread_mutex_unlock(&g_ctx_lock);
    return c;
}

static void ctx_put(zs_ctx *c) {
    pthread_mutex_lock(&g_ctx_lock);
    uint32_t i = cslot(c->strm);
    c->next = g_ctx[i];
    g_ctx[i] = c;
    atomic_fetch_add(&g_nctx, 1);
    pthread_mutex_unlock(&g_ctx_lock);
}

static void builder_off(zs_ctx *c) {
    c->rec_on = 0;
    seq_abort(&c->hin);
    seq_abort(&c->out);
    free(c->ck);
    free(c->bh);
    c->ck = NULL;
    c->bh = NULL;
    c->nck = c->ckcap = c->nbh = c->bhcap = 0;
    c->hs_fill = 0;
}

static void builder_on(zs_ctx *c) {
    c->rec_on = 1;
    c->hs_fill = 0;
    c->hin.pop = 0;
    c->out.pop = 1;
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
    c->delivered = c->verified = 0;
    c->slen = 0;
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
    if (seq_append(&c->hin, p, n, ZS_MAX_REC_IN)) return -1;
    while (n) {
        if (c->hs_fill == 0 && n >= ZS_BLK) {
            if (bh_push(c, XXH3_64bits(p, ZS_BLK))) return -1;
            p += ZS_BLK;
            n -= ZS_BLK;
            continue;
        }
        uint32_t k = ZS_BLK - c->hs_fill;
        if (k > n) k = (uint32_t)n;
        memcpy(c->stage + c->hs_fill, p, k);
        c->hs_fill += k;
        p += k;
        n -= k;
        if (c->hs_fill == ZS_BLK) {
            if (bh_push(c, XXH3_64bits(c->stage, ZS_BLK))) return -1;
            c->hs_fill = 0;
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

static int zs_thread_match(void) {
    if (g_cfg.nthreads == 0) return 1;
    char name[16];
    name[0] = 0;
    if (prctl(PR_GET_NAME, (unsigned long)name, 0ul, 0ul, 0ul) != 0) return 0;
    name[15] = 0;
    for (int i = 0; i < g_cfg.nthreads; i++) {
        if (g_cfg.thread_prefix[i]) {
            if (!strncmp(name, g_cfg.threads[i], g_cfg.thread_len[i])) return 1;
        } else {
            if (!strcmp(name, g_cfg.threads[i])) return 1;
        }
    }
    return 0;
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
    g_cfg.max_bytes = 768ull << 20;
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
            else if (!strcmp(k, "persist")) { /* persistence disabled in v1.7 */ }
            else if (!strcmp(k, "dir") && root) snprintf(g_cfg.dir, sizeof g_cfg.dir, "%s", v);
            else if (!strcmp(k, "threads")) parse_threads(v);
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
    pthread_mutex_lock(&g_q_lock);
    pthread_mutex_lock(&g_idx_lock);
    pthread_mutex_lock(&g_ctx_lock);
    pthread_mutex_lock(&g_ext_lock);
    pthread_mutex_lock(&g_pool_lock);
}
static void atfork_parent(void) {
    pthread_mutex_unlock(&g_pool_lock);
    pthread_mutex_unlock(&g_ext_lock);
    pthread_mutex_unlock(&g_ctx_lock);
    pthread_mutex_unlock(&g_idx_lock);
    pthread_mutex_unlock(&g_q_lock);
}
static void atfork_child(void) {
    pthread_mutex_unlock(&g_pool_lock);
    pthread_mutex_unlock(&g_ext_lock);
    pthread_mutex_unlock(&g_ctx_lock);
    pthread_mutex_unlock(&g_idx_lock);
    pthread_mutex_unlock(&g_q_lock);
    /* a forked child shares the parent's temp file: never write to it from there */
    atomic_store(&g_rec_disabled, 1);
    g_data_map = NULL;
    g_data_map_len = 0;
    atomic_store(&g_file_end, 0);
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

/* per-thread decoded-block cache + 1-slot zs_ctx recycle cache */
typedef struct {
    uint8_t *buf;
    uint64_t rid;
    uint32_t idx;
    zs_ctx *free_ctx;
} zs_tls;

static void tls_free(void *p) {
    zs_tls *t = (zs_tls *)p;
    if (t) {
        free(t->buf);
        free(t->free_ctx);
        free(t);
    }
}

static zs_tls *tls_get(void) {
    zs_tls *t = (zs_tls *)pthread_getspecific(g_tls_key);
    if (LIKELY(t)) return t;
    t = (zs_tls *)calloc(1, sizeof *t);
    if (!t) return NULL;
    t->buf = (uint8_t *)malloc(ZS_EXT);
    if (!t->buf) {
        free(t);
        return NULL;
    }
    pthread_setspecific(g_tls_key, t);
    return t;
}

static void write_log(void) {
    char tmp[800], dst[800], buf[1536];
    snprintf(tmp, sizeof tmp, "%s/%s", g_cfg.dir, ZS_LOG_TMP);
    snprintf(dst, sizeof dst, "%s/%s", g_cfg.dir, ZS_LOG_NAME);
    unsigned long long rb = S.real_bytes, rn = S.real_ns, hb = S.hit_bytes, hn = S.hit_ns;
    int n = snprintf(buf, sizeof buf,
        "pid=%d max_mb=%llu threads=%s\n"
        "records=%llu superseded=%llu live_mb=%.1f stored_out_mb=%.1f\n"
        "rec_streams=%llu rec_submit=%llu rec_drop=%llu rec_disabled=%d\n"
        "hit_streams=%llu miss_streams=%llu hit_mb=%.1f hit_ms=%.1f hit_GBps=%.2f\n"
        "real_mb=%.1f real_ms=%.1f real_GBps=%.2f\n"
        "fallback_diverge=%llu fallback_extend=%llu fallback_other=%llu\n",
        (int)getpid(), (unsigned long long)(g_cfg.max_bytes >> 20), g_cfg.threads_str,
        (unsigned long long)S.records, (unsigned long long)S.superseded,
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

/* the writer must not inherit an elevated priority / uclamp / CPU pin from the game thread */
static void writer_sched_normal(void) {
    setpriority(PRIO_PROCESS, 0, 0);
    cpu_set_t cs;
    CPU_ZERO(&cs);
    long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu <= 0 || ncpu > CPU_SETSIZE) ncpu = 8;
    for (long i = 0; i < ncpu; i++) CPU_SET((int)i, &cs);
    sched_setaffinity(0, sizeof cs, &cs);
    struct {
        uint32_t size, policy;
        uint64_t flags;
        int32_t nice;
        uint32_t prio;
        uint64_t runtime, deadline, period;
        uint32_t util_min, util_max;
    } a;
    memset(&a, 0, sizeof a);
    a.size = sizeof a;
    a.flags = 0x08 | 0x10 | 0x20 | 0x40; /* KEEP_POLICY|KEEP_PARAMS|UTIL_CLAMP_MIN|UTIL_CLAMP_MAX */
    a.util_min = 0;
    a.util_max = 1024;
    syscall(__NR_sched_setattr, 0, &a, 0);
}

static void *writer_main(void *arg) {
    (void)arg;
    prctl(PR_SET_NAME, "zcache-writer");
    writer_sched_normal();
    unsigned long long last_sig = ~0ull, last_act = 0;
    int idle_ticks = 0;
    for (;;) {
        pthread_mutex_lock(&g_q_lock);
        while (!g_q_head) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 5;
            if (pthread_cond_timedwait(&g_q_cond, &g_q_lock, &ts) == ETIMEDOUT && !g_q_head) {
                pthread_mutex_unlock(&g_q_lock);
                unsigned long long sig = S.rec_submit + S.hit_streams * 7 + S.miss_streams * 13 +
                                         S.fb_diverge + S.fb_extend + S.fb_other + S.real_bytes +
                                         S.hit_bytes + S.rec_drop;
                if (g_cfg.log && sig != last_sig) {
                    write_log();
                    last_sig = sig;
                }
                unsigned long long act = atomic_load(&g_activity);
                if (act == last_act) {
                    if (++idle_ticks >= 2) pool_trim(); /* give the buffers back after ~10 s idle */
                } else {
                    idle_ticks = 0;
                    last_act = act;
                }
                pthread_mutex_lock(&g_q_lock);
            }
        }
        zs_wj *j = g_q_head;
        g_q_head = j->next;
        if (!g_q_head) g_q_tail = NULL;
        g_q_busy = 1;
        pthread_mutex_unlock(&g_q_lock);

        switch (j->type) {
        case W_WRITE:
            commit_extent_write(j->buf, j->len, j->off, j->pop);
            chunk_put(j->buf);
            break;
        case W_PUBLISH:
            if (UNLIKELY(atomic_load_explicit(&g_rec_disabled, memory_order_relaxed)))
                rec_release(j->rec);
            else
                idx_publish(j->rec);
            break;
        case W_PUNCH:
            ext_punch(j->ext, j->len);
            free(j->ext);
            break;
        }
        free(j);
        atomic_fetch_add(&g_activity, 1);

        pthread_mutex_lock(&g_q_lock);
        g_q_busy = 0;
        if (!g_q_head) pthread_cond_broadcast(&g_q_idle);
        pthread_mutex_unlock(&g_q_lock);
    }
    return NULL;
}

static int is_digits_dot_bin(const char *p) {
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') p++;
    return !strcmp(p, ".bin");
}

static int is_cleanup_file(const char *name) {
    if (!strcmp(name, "zcache.log") || !strcmp(name, "zcache.log.tmp")) return 1;
    if (!strcmp(name, ZS_LOG_NAME) || !strcmp(name, ZS_LOG_TMP)) return 1;
    if (!strncmp(name, "zc_", 3) && is_digits_dot_bin(name + 3)) return 1;
    size_t tp = strlen(ZS_TEMP_PREFIX);
    if (!strncmp(name, ZS_TEMP_PREFIX, tp) && is_digits_dot_bin(name + tp)) return 1;
    if (!strcmp(name, ZS_PERSIST_DATA_NAME) || !strcmp(name, ZS_PERSIST_IDX_NAME) ||
        !strcmp(name, ZS_PERSIST_IDX_TMP))
        return 1;
    return 0;
}

static int zs_engine_init(const char *pkg) {
    static int once;
    if (!g_cfg.dir[0])
        snprintf(g_cfg.dir, sizeof g_cfg.dir, "/data/user/%u/%s",
                 (unsigned)(getuid() / 100000), pkg);
    if (mkdirs(g_cfg.dir) != 0) return -1;

    if (!once) {
        g_idx = (zs_rec **)calloc(ZS_NBUCKET, sizeof(zs_rec *));
        if (!g_idx || pthread_key_create(&g_tls_key, tls_free) != 0) return -1;
        pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
        once = 1;
    }

    /* Clean stale temp/log/legacy files without touching any app files. */
    DIR *d = opendir(g_cfg.dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!is_cleanup_file(de->d_name)) continue;
            char p[768];
            snprintf(p, sizeof p, "%s/%s", g_cfg.dir, de->d_name);
            unlink(p);
        }
        closedir(d);
    }

    char path[768];
    snprintf(path, sizeof path, "%s/%s%d.bin", g_cfg.dir, ZS_TEMP_PREFIX, (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    unlink(path); /* anonymous: vanishes with the process */
    struct statfs sf;
    if (fstatfs(fd, &sf) == 0) {
        uint64_t avail = (uint64_t)sf.f_bavail * (uint64_t)sf.f_bsize;
        uint64_t reserve = 2ull << 30;
        uint64_t room = avail > reserve ? avail - reserve : 0;
        if (g_cfg.max_bytes > room) g_cfg.max_bytes = room;
    }
    uint64_t slots = g_cfg.max_bytes / ZS_EXT;
    if (bmap_init(slots, slots, 0) != 0) {
        close(fd);
        return -1;
    }

    if (g_data_map) {
        munmap((void *)g_data_map, (size_t)g_data_map_len);
        g_data_map = NULL;
        g_data_map_len = 0;
    }
    if (g_fd >= 0) close(g_fd);
    g_fd = fd;
    atomic_store(&g_live_bytes, 0);
    atomic_store_explicit(&g_file_end, 0, memory_order_release);
    uint64_t map_cap = g_cfg.max_bytes ? (g_cfg.max_bytes + 2ull * ZS_EXT) : 0;
    if (map_cap > 0) {
        void *m = mmap(NULL, (size_t)map_cap, PROT_READ, MAP_SHARED, fd, 0);
        if (m != MAP_FAILED) {
            g_data_map = (const uint8_t *)m;
            g_data_map_len = map_cap;
        }
    }
    atomic_store(&g_rec_disabled, g_cfg.max_bytes == 0);
    if (!g_writer_ok) {
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        g_writer_ok = pthread_create(&t, &a, writer_main, NULL) == 0;
        pthread_attr_destroy(&a);
    }
    if (!g_writer_ok) atomic_store(&g_rec_disabled, 1);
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
    if (!zs_thread_match()) return 0;
    if (LIKELY(__atomic_load_n(&g_init_pid, __ATOMIC_ACQUIRE) == pid)) return g_inited;
    pthread_mutex_lock(&g_eng_lock);
    if (g_init_pid != pid) {
        g_inited = (zs_engine_init(g_pkg) == 0) ? 1 : 0;
        __atomic_store_n(&g_init_pid, pid, __ATOMIC_RELEASE);
    }
    int r = g_inited;
    pthread_mutex_unlock(&g_eng_lock);
    return r;
}

/* test hooks */
EXPORT void zcache_test_stats(unsigned long long *o) {
    o[0] = S.hit_streams; o[1] = S.miss_streams; o[2] = S.rec_drop; o[3] = S.fb_diverge;
    o[4] = S.fb_extend; o[5] = S.fb_other; o[6] = S.hit_bytes; o[7] = S.real_bytes;
}
EXPORT void zcache_test_sync(void) {
    pthread_mutex_lock(&g_q_lock);
    while (g_q_head || g_q_busy) pthread_cond_wait(&g_q_idle, &g_q_lock);
    pthread_mutex_unlock(&g_q_lock);
}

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
        /* hash of the partial tail block [full*BLK, in_total) */
        uint32_t tl = (uint32_t)(in_total % ZS_BLK);
        uint64_t tstart = (uint64_t)full * ZS_BLK;
        uint64_t h = 0;
        if (c->nbh == full && c->hs_fill == tl) {
            h = XXH3_64bits(c->stage, tl);
        } else if (c->hin.cur && tstart / ZS_EXT == c->hin.n - 1) {
            h = XXH3_64bits(c->hin.cur + tstart % ZS_EXT, tl); /* still in memory */
        } else {
            ok = 0; /* tail already handed to the writer: rare, just skip this record */
        }
        if (ok) {
            if (c->nbh > full) c->bh[full] = h;
            else if (bh_push(c, h)) ok = 0;
        }
    }
    zs_rec *r = ok ? (zs_rec *)calloc(1, sizeof *r) : NULL;
    if (r) {
        seq_flush(&c->hin);
        seq_flush(&c->out);
        r->id = atomic_fetch_add(&g_rec_id, 1) + 1;
        r->key = c->key;
        r->klen = c->klen;
        r->ended = c->ended;
        r->exhausted = c->exhausted;
        r->data_type = c->data_type;
        r->in_total = in_total;
        r->out_total = out_total;
        r->nck = c->nck;
        r->ck = c->ck;
        r->nbh = nbh;
        r->bh = c->bh;
        r->nin = c->hin.n;
        r->in_ext = c->hin.ext;
        r->nout = c->out.n;
        r->out_ext = c->out.ext;
        atomic_init(&r->refs, 1);
        c->ck = NULL;
        c->bh = NULL;
        c->nck = c->ckcap = c->nbh = c->bhcap = 0;
        seq_forget(&c->hin);
        seq_forget(&c->out);
        c->rec_on = 0;
        ADD(rec_submit, 1);
        ADD(rec_out_bytes, out_total);
        zs_wj *j = (zs_wj *)calloc(1, sizeof *j);
        if (j) {
            j->type = W_PUBLISH; /* after its data writes, which are queued before it */
            j->rec = r;
            q_push(j);
        } else {
            rec_release(r);
        }
    } else if (c->rec_on) {
        ADD(rec_drop, 1);
    }
    ctx_clear(c);
}

/* ------------------------------------------------------------------------- */
/* recording step                                                             */
static int step_record(zs_ctx *c, z_streamp s, int flush) {
    const uint8_t *in0 = (const uint8_t *)s->next_in;
    uInt ai = s->avail_in;
    uint8_t *out0 = (uint8_t *)s->next_out;
    uInt ao = s->avail_out;
    uint64_t t0 = now_ns();
    int ret = R.inflate(s, flush);
    uInt cons = ai - s->avail_in, prod = ao - s->avail_out;
    ADD(real_ns, now_ns() - t0);
    ADD(real_bytes, prod);
    if (!c->rec_on) return ret;
    c->exhausted = (ret == Z_BUF_ERROR && !cons && !prod && s->avail_in == 0);
    if ((cons && rec_in(c, in0, cons)) || (prod && seq_append(&c->out, out0, prod, ZS_MAX_REC_OUT))) goto off;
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
            if (XXH3_64bits(p, need) != r->bh[b]) goto bad;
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
    return -1;
}

static int serve(zs_rec *r, uint64_t off, uint8_t *dst, uint64_t len) {
    const uint8_t *pmap = g_data_map;
    uint64_t flim = pmap ? atomic_load_explicit(&g_file_end, memory_order_acquire) : 0;
    if (flim > g_data_map_len) flim = g_data_map_len;
    zs_tls *t = NULL;
    while (len) {
        uint32_t bi = (uint32_t)(off / ZS_EXT), bo = (uint32_t)(off % ZS_EXT);
        uint64_t elen = r->out_total - (uint64_t)bi * ZS_EXT;
        if (elen > ZS_EXT) elen = ZS_EXT;
        uint64_t n = elen - bo;
        if (n > len) n = len;
        uint64_t eoff = r->out_ext[bi];
        if (LIKELY(pmap != NULL && eoff + elen <= flim)) {
            memcpy(dst, pmap + eoff + bo, (size_t)n);
        } else if (n >= 8192) {
            if (pread_full(dst, (size_t)n, eoff + bo)) return -1;
        } else {
            /* small reads fallback when mmap is unavailable */
            if (!t && !(t = tls_get())) return -1;
            if (t->rid != r->id || t->idx != bi) {
                t->rid = 0;
                if (pread_full(t->buf, (size_t)elen, eoff)) return -1;
                t->rid = r->id;
                t->idx = bi;
            }
            memcpy(dst, t->buf + bo, (size_t)n);
        }
        dst += n;
        off += n;
        len -= n;
    }
    return 0;
}

static zs_ctx *ctx_alloc(const char *ver) {
    zs_tls *t = tls_get();
    zs_ctx *c = NULL;
    if (t && t->free_ctx) {
        c = t->free_ctx;
        t->free_ctx = NULL;
    } else {
        c = (zs_ctx *)malloc(sizeof *c);
        if (!c) return NULL;
    }
    memset(c, 0, offsetof(zs_ctx, stage));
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
    free(c);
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
    int rc = R.init2(s, -MAX_WBITS, c->ver[0] ? c->ver : ZLIB_VERSION, (int)sizeof(z_stream));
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
    uint8_t *P = (uint8_t *)malloc(plen ? plen : 1);
    if (!P) return -1;
    if (c->verified && seq_read(r->in_ext, 0, P, (size_t)c->verified)) { free(P); return -1; }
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
        int ret = R.inflate(s, Z_NO_FLUSH);
        uInt cons = (uInt)(plen - pos) - s->avail_in, p = cap - s->avail_out;
        pos += cons;
        prod += p;
        if (c->rec_on && p && seq_append(&c->out, tmp, p, ZS_MAX_REC_OUT)) builder_off(c);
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
        uint64_t t0 = now_ns();
        int ret = R.inflate(s, flush);
        ADD(real_ns, now_ns() - t0);
        uInt cons = (uInt)(c->plen - c->dpos) - s->avail_in, prod = ao - s->avail_out;
        ADD(real_bytes, prod);
        c->dpos += cons;
        s->next_in = uin;
        s->avail_in = uai;
        s->total_in = tin; /* those bytes were already reported as consumed */
        if (cons || prod) progressed = 1;
        if (c->rec_on) {
            if (prod && seq_append(&c->out, out0, prod, ZS_MAX_REC_OUT)) builder_off(c);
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
    else r2 = R.inflate(s, flush);
    if (r2 == Z_BUF_ERROR && progressed) return Z_OK;
    return r2;
}

static int step_replay(zs_ctx *c, z_streamp s, int flush) {
    zs_rec *r = c->rec;
    if (flush != Z_NO_FLUSH && flush != Z_SYNC_FLUSH) return fallback(c, s, flush, 2);
    uInt ao = s->avail_out;
    if (ao == 0) return Z_BUF_ERROR;
    uint64_t t0 = now_ns();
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
        if (serve(r, c->delivered, (uint8_t *)s->next_out, give)) {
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
    ADD(hit_ns, now_ns() - t0);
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
        return R.inflate(s, flush); /* state stays fresh */
    }
    if (s->avail_out == 0 || (flush != Z_NO_FLUSH && flush != Z_SYNC_FLUSH)) {
        if (ensure_real_init(c, s) != Z_OK) return Z_MEM_ERROR;
        c->mode = M_PASS;
        return R.inflate(s, flush);
    }
    uint32_t klen = s->avail_in < ZS_KEYLEN ? s->avail_in : ZS_KEYLEN;
    c->klen = klen;
    c->key = XXH3_64bits(s->next_in, klen) ^ ((uint64_t)klen * 0x9E3779B97F4A7C15ull);
    zs_rec *r = idx_find(c->key, klen);
    if (r) {
        c->rec = r;
        c->mode = M_REPLAY;
        c->delivered = c->verified = 0;
        c->slen = 0;
        ADD(hit_streams, 1);
        return step_replay(c, s, flush);
    }
    ADD(miss_streams, 1);
    if (ensure_real_init(c, s) != Z_OK) return Z_MEM_ERROR;
    if (recording_allowed()) {
        c->mode = M_RECORD;
        builder_on(c);
        ADD(rec_streams, 1);
        return step_record(c, s, flush);
    }
    c->mode = M_PASS;
    return R.inflate(s, flush);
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
        return R.inflate(s, flush);
    zs_ctx *c = ctx_get(s);
    if (!c) return R.inflate(s, flush);
    switch (c->mode) {
    case M_PENDING: return step_pending(c, s, flush);
    case M_RECORD: return step_record(c, s, flush);
    case M_REPLAY: return step_replay(c, s, flush);
    case M_DRAIN: return step_drain(c, s, flush);
    case M_BROKEN: return Z_STREAM_ERROR;
    default: return R.inflate(s, flush);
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
    int ret = R.init2(s, wb, ver, size);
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
    return R.init(s, ver, size);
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
    return R.end(s);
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
    int ret = R.reset(s);
    if (s) reset_ctx(s, ret == Z_OK);
    return ret;
}

EXPORT int inflateResetKeep(z_streamp s) {
    if (!R.resetkeep) return Z_STREAM_ERROR;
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
    int ret = R.resetkeep(s);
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
    int ret = R.reset2(s, wb);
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
    return R.copy(dest, source);
}

EXPORT int inflateSetDictionary(z_streamp s, const Bytef *d, uInt n) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return R.setdict(s, d, n);
}

EXPORT int inflateGetDictionary(z_streamp s, Bytef *d, uInt *n) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return R.getdict(s, d, n);
}

EXPORT int inflateSync(z_streamp s) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return R.sync(s);
}

EXPORT int inflateSyncPoint(z_streamp s) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return R.syncpoint(s);
}

EXPORT int inflatePrime(z_streamp s, int bits, int value) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return R.prime(s, bits, value);
}

EXPORT long inflateMark(z_streamp s) {
    if (s && ctx_detach(s)) return -(1L << 16);
    return R.mark(s);
}

EXPORT int inflateGetHeader(z_streamp s, gz_headerp h) {
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return R.header(s, h);
}

EXPORT int inflateUndermine(z_streamp s, int subvert) {
    if (!R.undermine) return Z_STREAM_ERROR;
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return R.undermine(s, subvert);
}

EXPORT int inflateValidate(z_streamp s, int check) {
    if (!R.validate) return Z_STREAM_ERROR;
    if (s && ctx_detach(s)) return Z_STREAM_ERROR;
    return R.validate(s, check);
}

EXPORT unsigned long inflateCodesUsed(z_streamp s) {
    if (!R.codes) return 0;
    if (s && ctx_detach(s)) return (unsigned long)-1;
    return R.codes(s);
}
