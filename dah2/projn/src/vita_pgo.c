/*
 * Profile collection for a training build (cmake -DDAH2_PGO=gen).
 *
 * The training build is compiled with -fprofile-generate and
 * -fprofile-info-section=gcov_info: every translation unit's arc counters
 * are described by a gcov_info record, and a pointer to each record sits in
 * the "gcov_info" section (the vitasdk's libgcov has no file I/O of its own,
 * it is the freestanding one). This thread waits until the times in
 * DAH2_PGO_SECS (default "300,540" seconds after start), then turns every
 * record into the .gcda file GCC reads back with -fprofile-use, through
 * __gcov_info_to_gcda, and writes it to ux0:data/dah2/pgo/<object>.gcda.
 * A later dump overwrites the earlier one with the larger counts. The test
 * script collects the folder; the release build (-DDAH2_PGO=use) is then
 * compiled with those counts, so GCC knows which code is hot and which
 * branches are taken.
 *
 * The counters are updated without atomics (-fprofile-update=single) and are
 * read here while the game runs; a count off by a few is harmless
 * (-fprofile-correction on the release build).
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

#if defined(DAH2_PGO_GEN)

#define PGO_DIR "ux0:data/dah2/pgo"

struct gcov_info;
extern void __gcov_info_to_gcda(const struct gcov_info *info,
                                void (*filename_fn)(const char *, void *),
                                void (*dump_fn)(const void *, unsigned, void *),
                                void *(*allocate_fn)(unsigned, void *),
                                void *arg);
extern const struct gcov_info *const __start_gcov_info[];
extern const struct gcov_info *const __stop_gcov_info[];

typedef struct {
    char name[256];
    uint8_t *buf;
    uint32_t len, cap;
    int oom;
} PgoFile;

static void pgo_name(const char *f, void *arg)
{
    PgoFile *p = arg;
    const char *b = strrchr(f, '/');
    b = b ? b + 1 : f;
    snprintf(p->name, sizeof p->name, PGO_DIR "/%s", b);
    p->len = 0;
}

static void pgo_data(const void *d, unsigned n, void *arg)
{
    PgoFile *p = arg;
    if (p->oom)
        return;
    if (p->len + n > p->cap) {
        uint32_t cap = p->cap ? p->cap : 1u << 20;
        uint8_t *nb;
        while (cap < p->len + n) cap *= 2;
        nb = realloc(p->buf, cap);
        if (!nb) { p->oom = 1; return; }
        p->buf = nb;
        p->cap = cap;
    }
    memcpy(p->buf + p->len, d, n);
    p->len += n;
}

static void *pgo_alloc(unsigned n, void *arg)
{
    (void)arg;
    return malloc(n);
}

static void pgo_dump_all(uint32_t at_s)
{
    static PgoFile f;
    const struct gcov_info *const *i;
    uint32_t files = 0, failed = 0;
    uint64_t bytes = 0, t0 = sceKernelGetProcessTimeWide();
    char line[160];
    SceUID fd;

    sceIoMkdir(PGO_DIR, 0777);
    for (i = __start_gcov_info; i < __stop_gcov_info; i++) {
        if (!*i) continue;
        f.len = 0;
        f.oom = 0;
        f.name[0] = 0;
        __gcov_info_to_gcda(*i, pgo_name, pgo_data, pgo_alloc, &f);
        if (!f.name[0] || f.oom) { failed++; continue; }
        fd = sceIoOpen(f.name, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd < 0) { failed++; continue; }
        if (sceIoWrite(fd, f.buf, f.len) != (int)f.len) failed++;
        else { files++; bytes += f.len; }
        sceIoClose(fd);
    }
    fd = sceIoOpen(PGO_DIR "/index.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        int n = snprintf(line, sizeof line, "%u files, %llu bytes, %u failed, dumped %u s after start\n",
                         files, (unsigned long long)bytes, failed, at_s);
        sceIoWrite(fd, line, n);
        sceIoClose(fd);
    }
    fprintf(stderr, "[PGO] profile at %u s: %u files, %llu KB, %u failed, %.1f s to write\n",
            at_s, files, (unsigned long long)(bytes >> 10), failed,
            (sceKernelGetProcessTimeWide() - t0) / 1e6);
#if defined(DAH2_CLANG_PGO_GEN)
    {   /* build 102t: the clang-built game code's counters (-fprofile-instr-generate, LLVM's profile
         * runtime for the Vita: projn/vita/clangpgo, psp2-tooling's) as one raw profile, written by the
         * runtime through newlib's stdio -- no buffer of the whole profile. On the PC:
         * llvm-profdata merge --sparse -o dah2.profdata dah2.profraw */
        extern void __llvm_profile_set_filename(const char *name);
        extern int __llvm_profile_write_file(void);
        extern uint64_t __llvm_profile_get_size_for_buffer(void);
        const uint64_t t1 = sceKernelGetProcessTimeWide();
        int r;
        __llvm_profile_set_filename(PGO_DIR "/dah2.profraw");
        r = __llvm_profile_write_file();
        fprintf(stderr, "[PGO] clang profile at %u s: %s (%llu KB), %.1f s to write\n", at_s,
                r == 0 ? "written" : "NOT written", (unsigned long long)(__llvm_profile_get_size_for_buffer() >> 10),
                (sceKernelGetProcessTimeWide() - t1) / 1e6);
    }
#endif
}

static void *pgo_thread(void *arg)
{
    const char *e = getenv("DAH2_PGO_SECS");
    const char *s = e && *e ? e : "300,540";
    uint64_t start = (uint64_t)(uintptr_t)arg;
    while (*s) {
        char *end;
        long at = strtol(s, &end, 10);
        if (end == s) break;
        if (at > 0) {
            for (;;) {
                uint64_t now = sceKernelGetProcessTimeWide();
                if (now - start >= (uint64_t)at * 1000000u) break;
                sceKernelDelayThread(500000);
            }
            pgo_dump_all((uint32_t)at);
        }
        s = *end == ',' ? end + 1 : end;
    }
    return NULL;
}

void vita_pgo_start(void)
{
    pthread_t th;
    pthread_attr_t a;
    unsigned n = (unsigned)(__stop_gcov_info - __start_gcov_info);
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 128 * 1024);
    if (pthread_create(&th, &a, pgo_thread, (void *)(uintptr_t)sceKernelGetProcessTimeWide()) == 0)
        pthread_detach(th);
    pthread_attr_destroy(&a);
    fprintf(stderr, "[PGO] training build: %u profiled objects; profile written to " PGO_DIR
            " at %s s\n", n, getenv("DAH2_PGO_SECS") ? getenv("DAH2_PGO_SECS") : "300,540");
}

#else

void vita_pgo_start(void) {}

#endif
