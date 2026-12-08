// zcache_test.c - correctness + performance test for the zcache libz shim.
// usage: zcache_test <shim.so> <core.so> <manifest> <base.apk> [threads]
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "zlib.h"
#include "xxhash.h"

typedef int (*f_init2)(z_streamp, int, const char *, int);
typedef int (*f_inflate)(z_streamp, int);
typedef int (*f_end)(z_streamp);
typedef int (*f_reset)(z_streamp);
typedef void (*f_sync)(void);
typedef const char *(*f_ver)(void);

typedef struct { f_init2 init2; f_inflate inflate; f_end end; f_reset reset; } api_t;
static api_t CORE, SHIM;
static f_sync shim_sync;
typedef void (*f_stats)(unsigned long long *);
static f_stats shim_stats;
static const char *ver;

typedef struct { uint64_t off, csize, reach, usize; } entry_t;
static entry_t *E;
static size_t NE;
static const uint8_t *APK;
static size_t APK_SIZE;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static uint64_t fnv(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

typedef struct { uint64_t hash, out; int ret; uint64_t ns; } res_t;

enum { PAT_64K, PAT_RAND, PAT_4K, PAT_1M };

static uint32_t rnd(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }

/* read entry i like a ZIP reader: input in 16 KiB chunks up to limit, output with pattern.
 * corrupt>=0 flips one input byte at that offset. reuse!=NULL: inflateReset on that stream */
static res_t read_entry(const api_t *a, size_t i, int full, int pat, long corrupt, uint8_t *outbuf,
                        uint32_t seed, z_stream *reuse) {
    const entry_t *e = &E[i];
    uint64_t limit = full ? e->csize : e->reach;
    z_stream local, *s = reuse ? reuse : &local;
    res_t r = {0, 0, 0, 0};
    XXH64_state_t *hs = XXH64_createState(); XXH64_reset(hs, 1);
    if (reuse) {
        a->reset(s);
    } else {
        memset(s, 0, sizeof *s);
        if (a->init2(s, -15, ver, (int)sizeof(z_stream)) != Z_OK) { r.ret = -100; return r; }
    }
    uint8_t inbuf[16384];
    uint64_t fed = 0;
    uint32_t rs = seed * 2654435761u + (uint32_t)i;
    int ret = Z_OK, noprog = 0;
    for (;;) {
        if (s->avail_in == 0 && fed < limit) {
            size_t n = limit - fed > 16384 ? 16384 : (size_t)(limit - fed);
            memcpy(inbuf, APK + e->off + fed, n);
            if (corrupt >= 0 && (uint64_t)corrupt >= fed && (uint64_t)corrupt < fed + n) inbuf[corrupt - fed] ^= 0x5a;
            s->next_in = inbuf;
            s->avail_in = (uInt)n;
            fed += n;
        }
        uInt cap;
        switch (pat) {
        case PAT_RAND: cap = 1 + rnd(&rs) % (rnd(&rs) & 1 ? 64 : 131072); break;
        case PAT_4K: cap = 4096; break;
        case PAT_1M: cap = 1u << 20; break;
        default: cap = 65536;
        }
        s->next_out = outbuf;
        s->avail_out = cap;
        uInt ai = s->avail_in;
        uint64_t t0 = now_ns();
        ret = a->inflate(s, Z_NO_FLUSH);
        r.ns += now_ns() - t0;
        uInt prod = cap - s->avail_out;
        XXH64_update(hs, outbuf, prod);
        r.out += prod;
        if (ret == Z_STREAM_END) break;
        if (ret != Z_OK && ret != Z_BUF_ERROR) break;
        if (prod == 0 && ai == s->avail_in) {
            if (fed >= limit && s->avail_in == 0) { if (++noprog >= 2) break; }
            else if (ret == Z_BUF_ERROR) break;
        } else noprog = 0;
    }
    r.ret = ret;
    r.hash = XXH64_digest(hs); XXH64_freeState(hs);
    if (!reuse) a->end(s);
    return r;
}

static uint8_t *OUTBUF;

static double run_pass(const char *name, const api_t *a, int full, int pat, res_t *ref, res_t *store,
                       long corrupt_every, uint32_t seed, int reuse) {
    size_t bad = 0;
    uint64_t total = 0, ins = 0;
    z_stream rs;
    memset(&rs, 0, sizeof rs);
    if (reuse) a->init2(&rs, -15, ver, (int)sizeof(z_stream));
    unsigned long long st0[8] = {0}, st1[8] = {0};
    if (a == &SHIM && shim_stats) shim_stats(st0);
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < NE; i++) {
        long corrupt = -1;
        if (corrupt_every && i % corrupt_every == 3) corrupt = (long)(E[i].csize > 20000 ? 20000 : E[i].csize / 2);
        res_t r = read_entry(a, i, full, pat, corrupt, OUTBUF, seed, reuse ? &rs : NULL);
        total += r.out; ins += r.ns;
        if (store) store[i] = r;
        if (ref && (r.hash != ref[i].hash || r.out != ref[i].out || r.ret != ref[i].ret)) {
            if (bad < 5)
                fprintf(stderr, "  [%s] MISMATCH entry %zu: out %llu vs %llu ret %d vs %d\n", name, i,
                        (unsigned long long)r.out, (unsigned long long)ref[i].out, r.ret, ref[i].ret);
            bad++;
        }
    }
    double ms = (now_ns() - t0) / 1e6;
    if (reuse) a->end(&rs);
    printf("%-34s %8.2f ms  inflate=%7.2f ms  out=%7.2f MiB  %s\n", name, ms, ins / 1e6, total / 1048576.0,
           ref ? (bad ? "FAIL" : "OK") : "(ref)");
    if (bad) printf("   mismatches: %zu\n", bad);
    if (a == &SHIM && shim_stats) { shim_stats(st1); printf("      hit=%llu miss=%llu drop=%llu fb_div=%llu fb_ext=%llu fb_oth=%llu hitMB=%.1f realMB=%.1f\n", st1[0]-st0[0], st1[1]-st0[1], st1[2]-st0[2], st1[3]-st0[3], st1[4]-st0[4], st1[5]-st0[5], (st1[6]-st0[6])/1048576.0, (st1[7]-st0[7])/1048576.0); }
    return bad ? -1 : ins / 1e6;
}

typedef struct { int full, pat; res_t *ref; size_t bad; uint32_t seed; } thr_arg;
static void *thr(void *p) {
    thr_arg *t = (thr_arg *)p;
    uint8_t *ob = (uint8_t *)malloc(1u << 20);
    for (size_t k = 0; k < NE; k++) {
        size_t i = (k * 7 + t->seed) % NE;
        res_t r = read_entry(&SHIM, i, t->full, t->pat, -1, ob, t->seed, NULL);
        if (r.hash != t->ref[i].hash || r.out != t->ref[i].out || r.ret != t->ref[i].ret) t->bad++;
    }
    free(ob);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "usage\n"); return 1; }
    void *hs = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!hs) { fprintf(stderr, "dlopen shim: %s\n", dlerror()); return 2; }
    void *hc = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    if (!hc) { fprintf(stderr, "dlopen core: %s\n", dlerror()); return 2; }
    SHIM.init2 = (f_init2)dlsym(hs, "inflateInit2_");
    SHIM.inflate = (f_inflate)dlsym(hs, "inflate");
    SHIM.end = (f_end)dlsym(hs, "inflateEnd");
    SHIM.reset = (f_reset)dlsym(hs, "inflateReset");
    shim_sync = (f_sync)dlsym(hs, "zcache_test_sync");
    shim_stats = (f_stats)dlsym(hs, "zcache_test_stats");
    CORE.init2 = (f_init2)dlsym(hc, "inflateInit2_");
    CORE.inflate = (f_inflate)dlsym(hc, "inflate");
    CORE.end = (f_end)dlsym(hc, "inflateEnd");
    CORE.reset = (f_reset)dlsym(hc, "inflateReset");
    ver = ((f_ver)dlsym(hc, "zlibVersion"))();
    if (CORE.inflate == SHIM.inflate) { fprintf(stderr, "shim==core?\n"); return 3; }
    int threads = argc > 5 ? atoi(argv[5]) : 0;

    FILE *f = fopen(argv[3], "r");
    size_t cap = 2048;
    E = malloc(cap * sizeof *E);
    unsigned long long a, b, c, d;
    while (fscanf(f, "%llu %llu %llu %llu", &a, &b, &c, &d) == 4) {
        if (NE == cap) E = realloc(E, (cap *= 2) * sizeof *E);
        E[NE++] = (entry_t){a, b, c, d};
    }
    fclose(f);
    int fd = open(argv[4], O_RDONLY);
    struct stat st;
    fstat(fd, &st);
    APK_SIZE = st.st_size;
    APK = mmap(NULL, APK_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    madvise((void *)APK, APK_SIZE, MADV_WILLNEED);
    OUTBUF = malloc(1u << 20);
    printf("entries=%zu zlib=%s\n", NE, ver);

    res_t *ref_reach = calloc(NE, sizeof(res_t)), *ref_full = calloc(NE, sizeof(res_t)),
          *ref_cor = calloc(NE, sizeof(res_t));
    run_pass("core  reach 64K (warm-up)", &CORE, 0, PAT_64K, NULL, NULL, 0, 1, 0);
    double t_core = run_pass("core  reach 64K", &CORE, 0, PAT_64K, NULL, ref_reach, 0, 1, 0);
    run_pass("core  full  64K", &CORE, 1, PAT_64K, NULL, ref_full, 0, 1, 0);
    run_pass("core  reach rand (check pattern)", &CORE, 0, PAT_RAND, ref_reach, NULL, 0, 2, 0);
    run_pass("core  reach corrupt/7", &CORE, 0, PAT_64K, NULL, ref_cor, 7, 1, 0);

    int fail = 0;
    double t;
    if (getenv("ZT_PROFILE")) {
        run_pass("P1 record", &SHIM, 1, PAT_64K, ref_full, NULL, 0, 1, 0);
        if (shim_sync) shim_sync();
        for (int k = 0; k < 10; k++) run_pass("P2 replay full 64K", &SHIM, 1, PAT_64K, ref_full, NULL, 0, 1, 0);
        if (atoi(getenv("ZT_PROFILE")) != 2) for (int k = 0; k < 10; k++) run_pass("P3 core full 64K", &CORE, 1, PAT_64K, ref_full, NULL, 0, 1, 0);
        return 0;
    }
#define CHK(x) do { if ((x) < 0) fail++; } while (0)
    CHK(t = run_pass("S1 shim reach 64K   (record)", &SHIM, 0, PAT_64K, ref_reach, NULL, 0, 1, 0));
    if (shim_sync) shim_sync();
    CHK(t = run_pass("S2 shim reach rand  (replay)", &SHIM, 0, PAT_RAND, ref_reach, NULL, 0, 3, 0));
    double t_hit = run_pass("S2b shim reach 64K  (replay)", &SHIM, 0, PAT_64K, ref_reach, NULL, 0, 1, 0);
    CHK(t_hit);
    CHK(t = run_pass("S3 shim full 4K     (extend)", &SHIM, 1, PAT_4K, ref_full, NULL, 0, 1, 0));
    if (shim_sync) shim_sync();
    CHK(t = run_pass("S4 shim full rand   (replay)", &SHIM, 1, PAT_RAND, ref_full, NULL, 0, 4, 0));
    CHK(t = run_pass("S4b shim full 1M    (replay)", &SHIM, 1, PAT_1M, ref_full, NULL, 0, 1, 0));
    CHK(t = run_pass("S5 shim reach 64K   (partial)", &SHIM, 0, PAT_64K, ref_reach, NULL, 0, 1, 0));
    CHK(t = run_pass("S7 shim reach 64K reuse(reset)", &SHIM, 0, PAT_64K, ref_reach, NULL, 0, 1, 1));
    if (shim_sync) shim_sync();
    double t_hit2 = run_pass("S8 shim reach 64K   (replay)", &SHIM, 0, PAT_64K, ref_reach, NULL, 0, 1, 0);
    CHK(t_hit2);
    double t_hit3 = run_pass("S8b shim reach 64K  (replay)", &SHIM, 0, PAT_64K, ref_reach, NULL, 0, 1, 0);
    CHK(t_hit3);
    if (t_hit3 > 0 && t_hit3 < t_hit2) t_hit2 = t_hit3;
    CHK(t = run_pass("S6 shim reach corrupt/7", &SHIM, 0, PAT_64K, ref_cor, NULL, 7, 1, 0));
    if (shim_sync) shim_sync();
    CHK(t = run_pass("S9 shim reach 64K after corrupt", &SHIM, 0, PAT_64K, ref_reach, NULL, 0, 1, 0));
    if (threads > 0) {
        pthread_t th[16];
        thr_arg ta[16];
        uint64_t t0 = now_ns();
        for (int i = 0; i < threads && i < 16; i++) {
            ta[i] = (thr_arg){1, PAT_RAND, ref_full, 0, (uint32_t)(i + 11)};
            pthread_create(&th[i], NULL, thr, &ta[i]);
        }
        size_t bad = 0;
        for (int i = 0; i < threads && i < 16; i++) { pthread_join(th[i], NULL); bad += ta[i].bad; }
        printf("%-34s %8.2f ms  %s\n", "MT shim full rand x threads", (now_ns() - t0) / 1e6, bad ? "FAIL" : "OK");
        if (bad) fail++;
    }
    printf("SUMMARY: %s  core=%.2f ms  replay=%.2f ms (%.2fx)\n", fail ? "FAIL" : "PASS", t_core, t_hit2,
           t_hit2 > 0 ? t_core / t_hit2 : 0);
    return fail ? 1 : 0;
}
