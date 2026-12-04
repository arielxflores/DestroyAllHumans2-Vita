/* See recomp_hostctx.h. */
#include "recomp_hostctx.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

uintptr_t g_xbox_bias[256];
#if defined(RECOMP_CTX_REG)
static void recomp_ctx_bias_refresh(void);
#endif

#define MAX_REGIONS 32
static struct { uint32_t guest; uintptr_t host; uint32_t size; } s_regions[MAX_REGIONS];
static int s_nregions;

void xbox_HostMapReset(void)
{
    for (unsigned i = 0; i < 256; i++)
        g_xbox_bias[i] = (uintptr_t)0 - ((uintptr_t)i << 24);
    s_nregions = 0;
}

void xbox_HostMapRegion(uint32_t guest, void *host, uint32_t size, int canonical)
{
    uint32_t first = guest >> 24;
    uint32_t last  = (uint32_t)(((uint64_t)guest + (size ? size : 1) - 1) >> 24);
    uintptr_t bias = (uintptr_t)host - (uintptr_t)guest;

    for (uint32_t i = first; i <= last && i < 256; i++)
        g_xbox_bias[i] = bias;
#if defined(RECOMP_CTX_REG)
    if (first == 0)
        recomp_ctx_bias_refresh();         /* register files made before RAM was mapped */
#endif
    if (canonical && s_nregions < MAX_REGIONS) {
        s_regions[s_nregions].guest = guest;
        s_regions[s_nregions].host  = (uintptr_t)host;
        s_regions[s_nregions].size  = size;
        s_nregions++;
    }
}

uint32_t xbox_HostToGuest(const void *p)
{
    uintptr_t h = (uintptr_t)p;
    for (int i = 0; i < s_nregions; i++)
        if (h >= s_regions[i].host && h - s_regions[i].host < s_regions[i].size)
            return s_regions[i].guest + (uint32_t)(h - s_regions[i].host);
    return 0;
}

#if defined(RECOMP_CTX_REG)
#define MAX_CTX 128
static RecompCtx *volatile s_ctx[MAX_CTX];
static volatile int s_nctx;
int recomp_ctx_count(void) { return s_nctx; }
RecompCtx *recomp_ctx_get(int i) { return (i >= 0 && i < s_nctx) ? s_ctx[i] : NULL; }

static void recomp_ctx_bias_refresh(void)
{
    for (int i = 0; i < s_nctx && i < MAX_CTX; i++)
        if (s_ctx[i]) s_ctx[i]->r_bias = (uint32_t)g_xbox_bias[0];
}

RecompCtx *recomp_ctx_new(void)
{
    RecompCtx *c = NULL;
    if (posix_memalign((void **)&c, 64, sizeof(*c)) != 0 || !c) {
        fprintf(stderr, "recomp_ctx_new: out of memory\n");
        abort();
    }
    memset(c, 0, sizeof(*c));
    c->r_fs_base = 0x00004000u;           /* XBOX_TIB_MAIN, as the TLS default was */
    c->r_fp_control_word = 0x037Fu;
    c->r_fp_cc = 0x4000u;
    c->r_bias = (uint32_t)g_xbox_bias[0];
    {
        int i = __sync_fetch_and_add(&s_nctx, 1);
        if (i < MAX_CTX) { c->r_index = (uint32_t)i; s_ctx[i] = c; }
        else { __sync_fetch_and_sub(&s_nctx, 1); c->r_index = 0xFFFFFFFFu; }
    }
    return c;
}
#endif
