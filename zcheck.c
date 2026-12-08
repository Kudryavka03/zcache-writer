// zcheck.c - On-device compatibility probe, stock libz extractor, and core embedder.
// Compiled standalone (libc + libdl only, never links libz.so).
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "zlib.h"

#define CORE_MAGIC "ZSHIM-CORE-V1\0\0\0"
#define PAGE_ALIGN 16384u
#define TEST_SIZE (128u * 1024u)

static int read_file_all(const char *path, uint8_t **out_buf, size_t *out_len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return -1;
    }
    size_t cap = (size_t)st.st_size;
    if (cap == 0) cap = 4096;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        close(fd);
        return -1;
    }
    size_t len = 0;
    for (;;) {
        if (len == cap) {
            size_t ncap = cap * 2;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                close(fd);
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t r = read(fd, buf + len, cap - len);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return -1;
        }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(fd);
    *out_buf = buf;
    *out_len = len;
    return 0;
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static int write_zeros_fd(int fd, size_t len) {
    static const uint8_t zeros[4096] = {0};
    while (len) {
        size_t chunk = len > sizeof zeros ? sizeof zeros : len;
        if (write_all_fd(fd, zeros, chunk) != 0) return -1;
        len -= chunk;
    }
    return 0;
}

static int is_elf64_aarch64_dyn(const uint8_t *buf, size_t len) {
    if (len < sizeof(Elf64_Ehdr)) return 0;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)buf;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) return 0;
    if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_ident[EI_DATA] != ELFDATA2LSB) return 0;
    if (eh->e_type != ET_DYN || eh->e_machine != EM_AARCH64) return 0;
    return 1;
}

static int has_core_trailer(const uint8_t *buf, size_t len, uint64_t *out_off, uint64_t *out_sz) {
    if (len < 32) return 0;
    const uint8_t *tr = buf + len - 32;
    if (memcmp(tr, CORE_MAGIC, 16) != 0) return 0;
    uint64_t off = 0, sz = 0;
    memcpy(&off, tr + 16, 8);
    memcpy(&sz, tr + 24, 8);
    if ((off % PAGE_ALIGN) != 0 || off > len - 32 || sz > len - 32 - off) return 0;
    if (off + sz + 32 != len) return 0;
    if (out_off) *out_off = off;
    if (out_sz) *out_sz = sz;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* copy-stock: safely extract underlying file even if currently bind-mounted */
static int is_mounted_path(const char *target) {
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) return -1;
    char line[2048];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char mnt[512];
        if (sscanf(line, "%*d %*d %*s %*s %511s", mnt) == 1) {
            if (strcmp(mnt, target) == 0) {
                found = 1;
                break;
            }
        }
    }
    fclose(f);
    return found;
}

static int copy_stock_direct(const char *src, const char *dst) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (read_file_all(src, &buf, &len) != 0) {
        fprintf(stderr, "zcheck: cannot read %s: %s\n", src, strerror(errno));
        return 1;
    }
    if (!is_elf64_aarch64_dyn(buf, len)) {
        fprintf(stderr, "zcheck: %s is not an ELF64 AArch64 shared library\n", src);
        free(buf);
        return 1;
    }
    if (has_core_trailer(buf, len, NULL, NULL)) {
        fprintf(stderr, "zcheck: %s contains ZSHIM-CORE-V1 trailer (not stock)\n", src);
        free(buf);
        return 1;
    }
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp.%d", dst, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, "zcheck: cannot create %s: %s\n", tmp, strerror(errno));
        free(buf);
        return 1;
    }
    if (write_all_fd(fd, buf, len) != 0 || close(fd) != 0) {
        fprintf(stderr, "zcheck: write failed for %s: %s\n", tmp, strerror(errno));
        unlink(tmp);
        free(buf);
        return 1;
    }
    free(buf);
    if (rename(tmp, dst) != 0) {
        fprintf(stderr, "zcheck: rename %s -> %s failed: %s\n", tmp, dst, strerror(errno));
        unlink(tmp);
        return 1;
    }
    return 0;
}

static int cmd_copy_stock(const char *src, const char *dst) {
    int mounted = is_mounted_path(src);
    if (mounted < 0) {
        fprintf(stderr, "zcheck: cannot read /proc/self/mountinfo\n");
        return 1;
    }
    if (!mounted) {
        return copy_stock_direct(src, dst);
    }

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "zcheck: fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        if (unshare(CLONE_NEWNS) != 0) {
            fprintf(stderr, "zcheck: unshare(CLONE_NEWNS) failed: %s\n", strerror(errno));
            _exit(2);
        }
        if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
            fprintf(stderr, "zcheck: mount MS_PRIVATE failed: %s\n", strerror(errno));
            _exit(3);
        }
        for (int i = 0; i < 8; i++) {
            int m = is_mounted_path(src);
            if (m <= 0) break;
            if (umount2(src, MNT_DETACH) != 0) {
                fprintf(stderr, "zcheck: umount2(%s) failed: %s\n", src, strerror(errno));
                _exit(4);
            }
        }
        if (is_mounted_path(src) != 0) {
            fprintf(stderr, "zcheck: %s is still mounted in private namespace\n", src);
            _exit(5);
        }
        _exit(copy_stock_direct(src, dst));
    }

    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return 1;
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "zcheck: copy-stock child failed (status=0x%x)\n", st);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* probe: verify dlopen, exported symbols, CRC32/Adler32, deflate & inflate  */
static uint32_t ref_crc32(uint32_t crc, const uint8_t *buf, size_t len) {
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; i++) {
        c ^= buf[i];
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
        }
    }
    return ~c;
}

static uint32_t ref_adler32(uint32_t adler, const uint8_t *buf, size_t len) {
    uint32_t s1 = adler & 0xFFFFu;
    uint32_t s2 = (adler >> 16) & 0xFFFFu;
    for (size_t i = 0; i < len; i++) {
        s1 += buf[i];
        if (s1 >= 65521u) s1 -= 65521u;
        s2 += s1;
        if (s2 >= 65521u) s2 -= 65521u;
    }
    return (s2 << 16) | s1;
}

static int check_stock_exports(void *handle, const char *stock_path) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (read_file_all(stock_path, &buf, &len) != 0) {
        fprintf(stderr, "zcheck: cannot read stock ref %s: %s\n", stock_path, strerror(errno));
        return -1;
    }
    if (!is_elf64_aarch64_dyn(buf, len)) {
        fprintf(stderr, "zcheck: invalid stock ref ELF %s\n", stock_path);
        free(buf);
        return -1;
    }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)buf;
    if (eh->e_shoff == 0 || eh->e_shentsize != sizeof(Elf64_Shdr) ||
        eh->e_shoff > len || (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > len - eh->e_shoff) {
        fprintf(stderr, "zcheck: stock ref %s has no valid section headers\n", stock_path);
        free(buf);
        return -1;
    }
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(buf + eh->e_shoff);
    int checked = 0;
    for (uint16_t i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_DYNSYM) continue;
        if (sh[i].sh_link >= eh->e_shnum) continue;
        const Elf64_Shdr *strsh = &sh[sh[i].sh_link];
        if (sh[i].sh_offset > len || sh[i].sh_size > len - sh[i].sh_offset ||
            strsh->sh_offset > len || strsh->sh_size > len - strsh->sh_offset) {
            free(buf);
            return -1;
        }
        const Elf64_Sym *syms = (const Elf64_Sym *)(buf + sh[i].sh_offset);
        size_t nsyms = sh[i].sh_size / sizeof(Elf64_Sym);
        const char *strs = (const char *)(buf + strsh->sh_offset);
        size_t strsz = strsh->sh_size;
        for (size_t j = 0; j < nsyms; j++) {
            uint8_t bind = ELF64_ST_BIND(syms[j].st_info);
            uint8_t type = ELF64_ST_TYPE(syms[j].st_info);
            if (bind != STB_GLOBAL || (type != STT_FUNC && type != STT_OBJECT)) continue;
            if (syms[j].st_shndx == SHN_UNDEF) continue;
            if (syms[j].st_name >= strsz) continue;
            const char *name = strs + syms[j].st_name;
            size_t maxn = strsz - syms[j].st_name;
            if (!memchr(name, '\0', maxn) || !name[0] || name[0] == '_') continue;
            dlerror();
            void *p = dlsym(handle, name);
            if (!p) {
                fprintf(stderr, "zcheck: missing exported symbol '%s' required by %s\n", name, stock_path);
                free(buf);
                return -1;
            }
            checked++;
        }
        break;
    }
    free(buf);
    if (checked == 0) {
        fprintf(stderr, "zcheck: no dynamic symbols found in %s\n", stock_path);
        return -1;
    }
    return 0;
}

typedef const char *(*f_zlibVersion)(void);
typedef int (*f_deflateInit2)(z_streamp, int, int, int, int, int, const char *, int);
typedef int (*f_deflate)(z_streamp, int);
typedef int (*f_deflateEnd)(z_streamp);
typedef int (*f_inflateInit2)(z_streamp, int, const char *, int);
typedef int (*f_inflate)(z_streamp, int);
typedef int (*f_inflateEnd)(z_streamp);
typedef uLong (*f_crc32)(uLong, const Bytef *, uInt);
typedef uLong (*f_adler32)(uLong, const Bytef *, uInt);
typedef int (*f_compress2)(Bytef *, uLongf *, const Bytef *, uLong, int);
typedef int (*f_uncompress)(Bytef *, uLongf *, const Bytef *, uLong);

static void fill_test_buffer(uint8_t *buf, size_t n) {
    /* 0..32 KiB: repetitive structured */
    for (size_t i = 0; i < n / 4; i++) {
        buf[i] = (uint8_t)(((i * 3u) + (i >> 5)) & 0x1fu);
        if ((i & 63u) == 0) buf[i] = 'Z';
    }
    /* 32..64 KiB: ASCII frequency-varied */
    static const char dict[] = "eeeeetaoinsrhldcumfpgwybvkxjqz   \n";
    for (size_t i = n / 4; i < n / 2; i++) {
        buf[i] = (uint8_t)dict[(i * 17u + (i >> 6)) % (sizeof(dict) - 1u)];
    }
    /* 64..96 KiB: short-stride */
    for (size_t i = n / 2; i < (n * 3u) / 4u; i++) {
        buf[i] = (uint8_t)(((i % 13u) * 19u) ^ ((i >> 8) & 0xffu));
    }
    /* 96..128 KiB: xorshift64 pseudorandom */
    uint64_t x = 0x9e3779b97f4a7c15ull;
    for (size_t i = (n * 3u) / 4u; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        buf[i] = (uint8_t)(x >> 56);
    }
}

static int run_inflate_full(f_inflateInit2 fn_init2, f_inflate fn_inf, f_inflateEnd fn_end,
                            const char *ver, int wb, const uint8_t *comp, size_t clen,
                            const uint8_t *orig, uint8_t *out, size_t orig_len) {
    z_stream s;
    memset(&s, 0, sizeof s);
    if (fn_init2(&s, wb, ver, (int)sizeof s) != Z_OK) return -1;
    s.next_in = (Bytef *)comp;
    s.avail_in = (uInt)clen;
    s.next_out = out;
    s.avail_out = (uInt)orig_len;
    int ret = fn_inf(&s, Z_FINISH);
    uLong got = s.total_out;
    fn_end(&s);
    if (ret != Z_STREAM_END || got != orig_len) return -1;
    if (memcmp(out, orig, orig_len) != 0) return -1;
    return 0;
}

static int run_inflate_chunked(f_inflateInit2 fn_init2, f_inflate fn_inf, f_inflateEnd fn_end,
                               const char *ver, int wb, const uint8_t *comp, size_t clen,
                               const uint8_t *orig, uint8_t *out, size_t orig_len) {
    z_stream s;
    memset(&s, 0, sizeof s);
    if (fn_init2(&s, wb, ver, (int)sizeof s) != Z_OK) return -1;
    size_t in_off = 0, out_off = 0;
    int ret = Z_OK;
    for (;;) {
        if (s.avail_in == 0 && in_off < clen) {
            size_t k = clen - in_off;
            if (k > 4096u) k = 4096u;
            s.next_in = (Bytef *)(comp + in_off);
            s.avail_in = (uInt)k;
            in_off += k;
        }
        size_t rem_out = orig_len - out_off;
        uInt out_chunk = rem_out > 4096u ? 4096u : (uInt)rem_out;
        s.next_out = out + out_off;
        s.avail_out = out_chunk;
        uInt ai = s.avail_in;
        ret = fn_inf(&s, Z_NO_FLUSH);
        uInt prod = out_chunk - s.avail_out;
        out_off += prod;
        if (ret == Z_STREAM_END) break;
        if (ret != Z_OK && ret != Z_BUF_ERROR) { fn_end(&s); return -1; }
        if (prod == 0 && ai == s.avail_in && in_off >= clen && s.avail_in == 0) {
            fn_end(&s);
            return -1;
        }
    }
    fn_end(&s);
    if (out_off != orig_len || memcmp(out, orig, orig_len) != 0) return -1;
    return 0;
}

static int cmd_probe(const char *cand_in, const char *stock_ref) {
    char cand_buf[PATH_MAX];
    const char *cand = cand_in;
    if (!strchr(cand_in, '/')) {
        snprintf(cand_buf, sizeof cand_buf, "./%s", cand_in);
        cand = cand_buf;
    }

    dlerror();
    void *h = dlopen(cand, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "zcheck: dlopen(%s) failed: %s\n", cand, dlerror());
        return 1;
    }

    if (stock_ref && check_stock_exports(h, stock_ref) != 0) {
        dlclose(h);
        return 1;
    }

#define SYM(var, type, name)                                     \
    type var = (type)dlsym(h, name);                             \
    do {                                                         \
        if (!var) {                                              \
            fprintf(stderr, "zcheck: missing symbol %s\n", name); \
            dlclose(h);                                          \
            return 1;                                            \
        }                                                        \
    } while (0)

    SYM(fn_ver, f_zlibVersion, "zlibVersion");
    SYM(fn_def_init2, f_deflateInit2, "deflateInit2_");
    SYM(fn_def, f_deflate, "deflate");
    SYM(fn_def_end, f_deflateEnd, "deflateEnd");
    SYM(fn_inf_init2, f_inflateInit2, "inflateInit2_");
    SYM(fn_inf, f_inflate, "inflate");
    SYM(fn_inf_end, f_inflateEnd, "inflateEnd");
    SYM(fn_crc32, f_crc32, "crc32");
    SYM(fn_adler32, f_adler32, "adler32");
    SYM(fn_comp2, f_compress2, "compress2");
    SYM(fn_uncomp, f_uncompress, "uncompress");

    static const char *const core_inf[] = {
        "inflateInit_", "inflateReset", "inflateReset2", "inflateCopy",
        "inflateSetDictionary", "inflateGetDictionary", "inflateSync",
        "inflateSyncPoint", "inflatePrime", "inflateMark", "inflateGetHeader",
    };
    for (size_t i = 0; i < sizeof core_inf / sizeof core_inf[0]; i++) {
        if (!dlsym(h, core_inf[i])) {
            fprintf(stderr, "zcheck: missing core symbol %s\n", core_inf[i]);
            dlclose(h);
            return 1;
        }
    }
#undef SYM

    const char *ver = fn_ver();
    if (!ver || !ver[0]) {
        fprintf(stderr, "zcheck: zlibVersion() returned empty\n");
        dlclose(h);
        return 1;
    }

    uint8_t *orig = (uint8_t *)malloc(TEST_SIZE);
    size_t comp_cap = TEST_SIZE + 16384u;
    uint8_t *comp = (uint8_t *)malloc(comp_cap);
    uint8_t *out = (uint8_t *)malloc(TEST_SIZE);
    if (!orig || !comp || !out) {
        free(orig); free(comp); free(out); dlclose(h);
        return 1;
    }
    fill_test_buffer(orig, TEST_SIZE);

    static const size_t hash_lens[] = {0, 1, 32, 4097, TEST_SIZE};
    for (size_t i = 0; i < sizeof hash_lens / sizeof hash_lens[0]; i++) {
        size_t hl = hash_lens[i];
        uint32_t got_crc = (uint32_t)fn_crc32(0u, orig, (uInt)hl);
        uint32_t exp_crc = ref_crc32(0u, orig, hl);
        if (got_crc != exp_crc) {
            fprintf(stderr, "zcheck: crc32 mismatch at len=%zu (got=0x%08x exp=0x%08x)\n",
                    hl, got_crc, exp_crc);
            free(orig); free(comp); free(out); dlclose(h);
            return 1;
        }
        uint32_t got_adl = (uint32_t)fn_adler32(1u, orig, (uInt)hl);
        uint32_t exp_adl = ref_adler32(1u, orig, hl);
        if (got_adl != exp_adl) {
            fprintf(stderr, "zcheck: adler32 mismatch at len=%zu (got=0x%08x exp=0x%08x)\n",
                    hl, got_adl, exp_adl);
            free(orig); free(comp); free(out); dlclose(h);
            return 1;
        }
    }

    static const struct { int level; int wb; } cases[] = {
        {1, -15}, {6, -15}, {9, -15}, {6, 15}, {6, 31},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        z_stream ds;
        memset(&ds, 0, sizeof ds);
        if (fn_def_init2(&ds, cases[i].level, Z_DEFLATED, cases[i].wb, 8,
                         Z_DEFAULT_STRATEGY, ver, (int)sizeof ds) != Z_OK) {
            fprintf(stderr, "zcheck: deflateInit2_ failed (lvl=%d wb=%d)\n",
                    cases[i].level, cases[i].wb);
            free(orig); free(comp); free(out); dlclose(h);
            return 1;
        }
        ds.next_in = orig;
        ds.avail_in = (uInt)TEST_SIZE;
        ds.next_out = comp;
        ds.avail_out = (uInt)comp_cap;
        int dret = fn_def(&ds, Z_FINISH);
        size_t clen = ds.total_out;
        fn_def_end(&ds);
        if (dret != Z_STREAM_END || clen == 0) {
            fprintf(stderr, "zcheck: deflate failed (lvl=%d wb=%d ret=%d)\n",
                    cases[i].level, cases[i].wb, dret);
            free(orig); free(comp); free(out); dlclose(h);
            return 1;
        }
        if (run_inflate_full(fn_inf_init2, fn_inf, fn_inf_end, ver, cases[i].wb,
                             comp, clen, orig, out, TEST_SIZE) != 0) {
            fprintf(stderr, "zcheck: inflate(full) mismatch (lvl=%d wb=%d)\n",
                    cases[i].level, cases[i].wb);
            free(orig); free(comp); free(out); dlclose(h);
            return 1;
        }
        if (run_inflate_chunked(fn_inf_init2, fn_inf, fn_inf_end, ver, cases[i].wb,
                                comp, clen, orig, out, TEST_SIZE) != 0) {
            fprintf(stderr, "zcheck: inflate(chunked) mismatch (lvl=%d wb=%d)\n",
                    cases[i].level, cases[i].wb);
            free(orig); free(comp); free(out); dlclose(h);
            return 1;
        }
    }

    uLongf c2len = (uLongf)comp_cap;
    if (fn_comp2(comp, &c2len, orig, (uLong)TEST_SIZE, 6) != Z_OK) {
        fprintf(stderr, "zcheck: compress2 failed\n");
        free(orig); free(comp); free(out); dlclose(h);
        return 1;
    }
    uLongf u2len = (uLongf)TEST_SIZE;
    if (fn_uncomp(out, &u2len, comp, c2len) != Z_OK ||
        u2len != TEST_SIZE || memcmp(out, orig, TEST_SIZE) != 0) {
        fprintf(stderr, "zcheck: uncompress mismatch\n");
        free(orig); free(comp); free(out); dlclose(h);
        return 1;
    }

    printf("zcheck: probe OK (%s, zlib=%s)\n", cand_in, ver);
    free(orig);
    free(comp);
    free(out);
    dlclose(h);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* embed: patch DT_SONAME -> "libzcor" and embed core into shim at 16K align */
static int vaddr_to_off(const Elf64_Ehdr *eh, const uint8_t *buf, size_t len,
                        uint64_t vaddr, uint64_t *out_off) {
    if (eh->e_phoff == 0 || eh->e_phentsize != sizeof(Elf64_Phdr) ||
        eh->e_phoff > len || (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > len - eh->e_phoff)
        return -1;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(buf + eh->e_phoff);
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (vaddr >= ph[i].p_vaddr && vaddr - ph[i].p_vaddr < ph[i].p_filesz) {
            uint64_t off = ph[i].p_offset + (vaddr - ph[i].p_vaddr);
            if (off < len) {
                *out_off = off;
                return 0;
            }
        }
    }
    return -1;
}

static int patch_soname_libzcor(uint8_t *buf, size_t len) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)buf;
    size_t dyn_off = 0, dyn_sz = 0;
    size_t str_off = 0, str_sz = 0;

    if (eh->e_shoff != 0 && eh->e_shentsize == sizeof(Elf64_Shdr) &&
        eh->e_shoff <= len && (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) <= len - eh->e_shoff) {
        const Elf64_Shdr *sh = (const Elf64_Shdr *)(buf + eh->e_shoff);
        for (uint16_t i = 0; i < eh->e_shnum; i++) {
            if (sh[i].sh_type == SHT_DYNAMIC && sh[i].sh_link < eh->e_shnum) {
                const Elf64_Shdr *strsh = &sh[sh[i].sh_link];
                if (sh[i].sh_offset <= len && sh[i].sh_size <= len - sh[i].sh_offset &&
                    strsh->sh_offset <= len && strsh->sh_size <= len - strsh->sh_offset) {
                    dyn_off = (size_t)sh[i].sh_offset;
                    dyn_sz = (size_t)sh[i].sh_size;
                    str_off = (size_t)strsh->sh_offset;
                    str_sz = (size_t)strsh->sh_size;
                    break;
                }
            }
        }
    }

    if (dyn_sz == 0) {
        if (eh->e_phoff == 0 || eh->e_phentsize != sizeof(Elf64_Phdr) ||
            eh->e_phoff > len || (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > len - eh->e_phoff) {
            return -1;
        }
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(buf + eh->e_phoff);
        for (uint16_t i = 0; i < eh->e_phnum; i++) {
            if (ph[i].p_type == PT_DYNAMIC &&
                ph[i].p_offset <= len && ph[i].p_filesz <= len - ph[i].p_offset) {
                dyn_off = (size_t)ph[i].p_offset;
                dyn_sz = (size_t)ph[i].p_filesz;
                break;
            }
        }
        if (dyn_sz == 0) return -1;
        uint64_t strtab_va = 0, strsz_val = 0;
        int has_va = 0, has_sz = 0;
        const Elf64_Dyn *dyn = (const Elf64_Dyn *)(buf + dyn_off);
        for (size_t i = 0; i < dyn_sz / sizeof(Elf64_Dyn); i++) {
            if (dyn[i].d_tag == DT_NULL) break;
            if (dyn[i].d_tag == DT_STRTAB) { strtab_va = dyn[i].d_un.d_ptr; has_va = 1; }
            else if (dyn[i].d_tag == DT_STRSZ) { strsz_val = dyn[i].d_un.d_val; has_sz = 1; }
        }
        uint64_t off64 = 0;
        if (!has_va || !has_sz || vaddr_to_off(eh, buf, len, strtab_va, &off64) != 0) return -1;
        if (off64 > len || strsz_val > len - off64) return -1;
        str_off = (size_t)off64;
        str_sz = (size_t)strsz_val;
    }

    const Elf64_Dyn *dyn = (const Elf64_Dyn *)(buf + dyn_off);
    uint64_t soname_idx = 0;
    int has_soname = 0;
    for (size_t i = 0; i < dyn_sz / sizeof(Elf64_Dyn); i++) {
        if (dyn[i].d_tag == DT_NULL) break;
        if (dyn[i].d_tag == DT_SONAME) {
            soname_idx = dyn[i].d_un.d_val;
            has_soname = 1;
            break;
        }
    }
    if (!has_soname || soname_idx >= str_sz) {
        fprintf(stderr, "zcheck: core library missing DT_SONAME\n");
        return -1;
    }
    for (size_t i = 0; i < dyn_sz / sizeof(Elf64_Dyn); i++) {
        if (dyn[i].d_tag == DT_NULL) break;
        if ((dyn[i].d_tag == DT_NEEDED || dyn[i].d_tag == DT_RPATH || dyn[i].d_tag == DT_RUNPATH) &&
            dyn[i].d_un.d_val == soname_idx) {
            fprintf(stderr, "zcheck: DT_SONAME shares string with another dynamic entry\n");
            return -1;
        }
    }

    char *s = (char *)(buf + str_off + soname_idx);
    size_t max_len = str_sz - (size_t)soname_idx;
    size_t old_len = strnlen(s, max_len);
    if (old_len == max_len || old_len < 7u) {
        fprintf(stderr, "zcheck: DT_SONAME too short (%zu) to patch to libzcor\n", old_len);
        return -1;
    }
    memcpy(s, "libzcor", 7);
    memset(s + 7, 0, old_len - 7u);
    return 0;
}

static int cmd_embed(const char *shim_path, const char *core_path, const char *out_path) {
    uint8_t *shim = NULL, *core = NULL;
    size_t shim_len = 0, core_len = 0;
    if (read_file_all(shim_path, &shim, &shim_len) != 0) {
        fprintf(stderr, "zcheck: cannot read shim %s: %s\n", shim_path, strerror(errno));
        return 1;
    }
    if (!is_elf64_aarch64_dyn(shim, shim_len)) {
        fprintf(stderr, "zcheck: invalid shim ELF %s\n", shim_path);
        free(shim);
        return 1;
    }
    uint64_t prev_off = 0, prev_sz = 0;
    size_t raw_len = shim_len;
    if (has_core_trailer(shim, shim_len, &prev_off, &prev_sz)) {
        raw_len = (size_t)prev_off;
    }

    if (read_file_all(core_path, &core, &core_len) != 0) {
        fprintf(stderr, "zcheck: cannot read core %s: %s\n", core_path, strerror(errno));
        free(shim);
        return 1;
    }
    if (!is_elf64_aarch64_dyn(core, core_len) || has_core_trailer(core, core_len, NULL, NULL)) {
        fprintf(stderr, "zcheck: invalid core ELF %s\n", core_path);
        free(shim);
        free(core);
        return 1;
    }
    if (patch_soname_libzcor(core, core_len) != 0) {
        free(shim);
        free(core);
        return 1;
    }

    uint64_t off = ((uint64_t)raw_len + PAGE_ALIGN - 1u) & ~((uint64_t)PAGE_ALIGN - 1u);
    size_t pad = (size_t)(off - raw_len);
    uint8_t trailer[32];
    memcpy(trailer, CORE_MAGIC, 16);
    memcpy(trailer + 16, &off, 8);
    uint64_t csz64 = (uint64_t)core_len;
    memcpy(trailer + 24, &csz64, 8);

    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp.%d", out_path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, "zcheck: cannot create %s: %s\n", tmp, strerror(errno));
        free(shim);
        free(core);
        return 1;
    }
    int ok = write_all_fd(fd, shim, raw_len) == 0 &&
             write_zeros_fd(fd, pad) == 0 &&
             write_all_fd(fd, core, core_len) == 0 &&
             write_all_fd(fd, trailer, sizeof trailer) == 0;
    if (ok) (void)fchmod(fd, 0644);
    if (close(fd) != 0) ok = 0;
    free(shim);
    free(core);
    if (!ok || rename(tmp, out_path) != 0) {
        fprintf(stderr, "zcheck: failed writing %s: %s\n", out_path, strerror(errno));
        unlink(tmp);
        return 1;
    }
    printf("zcheck: embedded %s (%zu B) at 0x%llx -> %s\n",
           core_path, core_len, (unsigned long long)off, out_path);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "usage:\n"
                "  zcheck copy-stock <src.so> <dst.so>\n"
                "  zcheck probe <cand.so> [stock_ref.so]\n"
                "  zcheck embed <shim_in.so> <core_in.so> <out.so>\n");
        return 2;
    }
    if (strcmp(argv[1], "copy-stock") == 0 && argc == 4) {
        return cmd_copy_stock(argv[2], argv[3]);
    }
    if (strcmp(argv[1], "probe") == 0 && (argc == 3 || argc == 4)) {
        return cmd_probe(argv[2], argc == 4 ? argv[3] : NULL);
    }
    if (strcmp(argv[1], "embed") == 0 && argc == 5) {
        return cmd_embed(argv[2], argv[3], argv[4]);
    }
    fprintf(stderr, "zcheck: invalid arguments\n");
    return 2;
}
