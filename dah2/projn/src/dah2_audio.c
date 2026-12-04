/* DAH2 - host audio mixer (see dah2_audio.h).
 *
 * Everything the game plays is Xbox ADPCM: 36 bytes per channel per block,
 * a 4-byte header (the block's first sample, the step index) and 64 nibbles.
 * The header sample is a real sample -- it continues smoothly from the
 * previous block's last one, checked against the game's own music -- so a
 * block decodes to 65 samples.
 *
 * Locking: one mutex. The game thread takes it for every parameter change;
 * the mixer holds it while it mixes one grain (512 frames, ~10.7 ms of audio,
 * well under a millisecond of work). */
#include "dah2_audio.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__vita__)
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#else
#include <SDL2/SDL.h>
#endif

/* build 120: a clock for the debug logs */
static uint64_t audio_now_us(void)
{
#if defined(__vita__)
    return sceKernelGetProcessTimeWide();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
#endif
}

#define OUT_RATE   48000
#if defined(__vita__)
#define GRAIN      1024             /* build 116: ~21 ms a grain -- more room for the mixer to be held up on its
                                     * shared core before the output runs dry (an audible pop) */
#else
#define GRAIN      512
#endif
#define GRAINS_5S  (5 * OUT_RATE / GRAIN)
#define MAX_VOICES 128
#define MAX_PKTS   64
#define BLK_FRAMES 65

typedef struct {
    const uint8_t *data;
    uint32_t bytes, frames;
} Pkt;

typedef struct {
    int used, stream, ch, fmt;
    uint32_t align, base_rate, rate;
    /* buffer voices */
    const uint8_t *data;
    uint32_t bytes, frames;
    int playing, loop, paused;
    uint64_t pos;                   /* 32.32 frames into data (or the head packet) */
    /* ADPCM: the block last decoded */
    int32_t cblk;
    const uint8_t *cbase;
    int16_t cs[2][BLK_FRAMES];
    /* interpolation window (b76, rebuilt): frames wi .. wi + 3 of the current
     * buffer or packet (wi may be negative after a packet or loop boundary:
     * the window carries over) */
    int32_t wi;
    int have_pair;
    float w[4][2];
    /* gains */
    float vol, ml, mr;              /* volume, 2D mix (left/right) */
    int is3d;
    float px, py, pz, mind, maxd, roll[16];
    int nroll;
    float tl, tr, cl, cr;           /* target and current per-channel gains */
    /* stream packets */
    Pkt q[MAX_PKTS];
    int qh, qn;
    uint32_t done;
    /* build 116: a stream that ran dry fades its last output out instead of stopping dead, and fades
     * back in when packets come again (each hard stop / start was a click: "popcorn") */
    int starved;
    uint32_t dry_at;                /* grain it ran dry in */
    float fade, last[2];
    /* build 117: a voice the game stops, restarts from the start, pauses or frees while it sounds
     * leaves a short tail -- its last output fading to nothing -- instead of a step (a click) */
    float tail[2];
    int tailn;
    uint32_t restarts;              /* restarts from the start while it played (this report) */
    /* build 120: a 3D sound the game starts and only then places (Play, then SetPosition a moment
     * later -- the title's order for every footstep and effect) waits up to two grains for its
     * position instead of opening at full volume and sliding down to its distance over the grain:
     * that full-volume start of every far-away footstep was the "popcorn" */
    int wait3d;
} Voice;

static Voice s_v[MAX_VOICES];
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static float s_master = 0.8f;
/* build 116: what the streams and the output did, for the [AUDIO] report */
static uint32_t s_grains, s_st_dry, s_st_dry_frames, s_st_back[3], s_late, s_late_max_us;
static uint32_t s_ev_play, s_ev_restart, s_ev_stop, s_ev_pause, s_ev_free;   /* build 117 */
static uint32_t s_ev_3d, s_ev_3d_late;    /* build 120: 3D starts, and those no position came for in two grains */
#define FADE_OUT 64                 /* frames (1.3 ms) */
#define FADE_IN  128
/* the master level, for the movie player's own output (dah2_movie.c) */
float dah2_audio_master(void) { return s_master; }

/* ---- Xbox ADPCM ------------------------------------------------------- */

static const int16_t k_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
static const int8_t k_index[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };

static void adpcm_block(const uint8_t *in, int ch, int16_t out[2][BLK_FRAMES])
{
    int c, g, k, pred[2], idx[2], n[2] = { 1, 1 };
    for (c = 0; c < ch; c++) {
        pred[c] = (int16_t)(in[4 * c] | (in[4 * c + 1] << 8));
        idx[c] = in[4 * c + 2];
        if (idx[c] > 88) idx[c] = 88;
        out[c][0] = (int16_t)pred[c];
    }
    in += 4 * ch;
    for (g = 0; g < 8; g++)
        for (c = 0; c < ch; c++)
            for (k = 0; k < 4; k++) {
                int byte = *in++, h;
                for (h = 0; h < 2; h++) {
                    int nib = h ? byte >> 4 : byte & 15;
                    int st = k_step[idx[c]], d = st >> 3;
                    if (nib & 1) d += st >> 2;
                    if (nib & 2) d += st >> 1;
                    if (nib & 4) d += st;
                    if (nib & 8) d = -d;
                    pred[c] += d;
                    if (pred[c] > 32767) pred[c] = 32767;
                    if (pred[c] < -32768) pred[c] = -32768;
                    idx[c] += k_index[nib];
                    if (idx[c] < 0) idx[c] = 0;
                    if (idx[c] > 88) idx[c] = 88;
                    out[c][n[c]++] = (int16_t)pred[c];
                }
            }
}

static uint32_t frames_of(const Voice *v, uint32_t bytes)
{
    switch (v->fmt) {
    case DAH2_FMT_XADPCM: return v->align ? bytes / v->align * BLK_FRAMES : 0;
    case DAH2_FMT_PCM8:   return bytes / (uint32_t)v->ch;
    default:              return bytes / (2u * (uint32_t)v->ch);
    }
}

/* Frame i of `data` (the buffer, or the current packet), as floats. */
static void fetch(Voice *v, const uint8_t *data, uint32_t i, float out[2])
{
    switch (v->fmt) {
    case DAH2_FMT_XADPCM: {
        int32_t blk = (int32_t)(i / BLK_FRAMES);
        uint32_t o = i % BLK_FRAMES;
        if (blk != v->cblk || data != v->cbase) {
            adpcm_block(data + (size_t)blk * v->align, v->ch, v->cs);
            v->cblk = blk;
            v->cbase = data;
        }
        out[0] = v->cs[0][o] * (1.0f / 32768.0f);
        out[1] = v->ch > 1 ? v->cs[1][o] * (1.0f / 32768.0f) : out[0];
        break;
    }
    case DAH2_FMT_PCM8:
        out[0] = ((int)data[i * v->ch] - 128) * (1.0f / 128.0f);
        out[1] = v->ch > 1 ? ((int)data[i * v->ch + 1] - 128) * (1.0f / 128.0f) : out[0];
        break;
    default: {
        const int16_t *p = (const int16_t *)data + (size_t)i * v->ch;
        out[0] = p[0] * (1.0f / 32768.0f);
        out[1] = v->ch > 1 ? p[1] * (1.0f / 32768.0f) : out[0];
        break;
    }
    }
}

/* ---- gains -------------------------------------------------------------- */

static void update_gains(Voice *v)
{
    float l = v->ml, r = v->mr;
    if (v->is3d) {
        float d = sqrtf(v->px * v->px + v->py * v->py + v->pz * v->pz), att, pan;
        float mind = v->mind > 0.0f ? v->mind : 1.0f, maxd = v->maxd > mind ? v->maxd : mind * 1000.0f;
        if (d <= mind)
            att = 1.0f;
        else if (v->nroll >= 2) {
            float t = (d - mind) / (maxd - mind) * (float)(v->nroll - 1);
            int k = (int)t;
            if (k >= v->nroll - 1)
                att = v->roll[v->nroll - 1];
            else
                att = v->roll[k] + (v->roll[k + 1] - v->roll[k]) * (t - (float)k);
        } else
            att = mind / (d < maxd ? d : maxd);
        /* listener space: +x right, +y ahead (the game's own orientation) */
        pan = d > 0.001f ? v->px / d : 0.0f;
        if (pan < -1.0f) pan = -1.0f;
        if (pan > 1.0f) pan = 1.0f;
        {   /* constant power, never fully one-sided */
            float th = (pan * 0.8f + 1.0f) * 0.78539816f;
            l = att * cosf(th) * 1.41421356f;
            r = att * sinf(th) * 1.41421356f;
        }
    }
    *(volatile float *)&v->tl = l * v->vol;
    *(volatile float *)&v->tr = r * v->vol;
}

/* ---- the mix ------------------------------------------------------------ */

/* Next stream packet; 0 when the queue ran dry. */
static int stream_advance(Voice *v)
{
    if (!v->qn)
        return 0;
    const uint32_t frames = v->q[v->qh].frames;
    v->qh = (v->qh + 1) % MAX_PKTS;
    v->qn--;
    v->done++;
    v->wi -= (int32_t)frames;              /* the window now counts from the new packet */
    v->cblk = -1;
    return v->qn > 0;
}

/* Frame j of the current buffer / packet for the interpolation window:
 * past the end it reads the next queued packet (streams) or the start
 * (loops), else the last frame; before the start, the first frame. */
static void win_fetch(Voice *v, const uint8_t *data, uint32_t frames, int32_t j, float out[2])
{
    if (j < 0) {
        if (v->loop && !v->stream && frames)
            j += (int32_t)frames;
        else
            j = 0;
    }
    if ((uint32_t)j >= frames) {
        if (v->stream) {
            if (v->qn > 1) {
                const Pkt *nx = &v->q[(v->qh + 1) % MAX_PKTS];
                const uint32_t k = (uint32_t)j - frames;
                if (k < nx->frames) { fetch(v, nx->data, k, out); return; }
            }
            j = frames ? (int32_t)frames - 1 : 0;
        } else if (v->loop && frames)
            j = (int32_t)((uint32_t)j % frames);
        else
            j = frames ? (int32_t)frames - 1 : 0;
    }
    fetch(v, data, (uint32_t)j, out);
}

static int sounding(const Voice *v)
{
    return v->used && !v->paused && v->rate && (v->stream ? v->qn : (v->playing && v->frames));
}
static void start_tail(Voice *v)     /* (under s_mx) */
{
    if (!sounding(v)) return;
    v->tail[0] = v->last[0]; v->tail[1] = v->last[1];
    v->tailn = FADE_OUT;
    v->last[0] = v->last[1] = 0.0f;
}
static void mix_tail(Voice *v, float *out, int n)
{
    int k, m = v->tailn < n ? v->tailn : n;
    for (k = 0; k < m; k++) {
        const float g = (float)(v->tailn - k - 1) / (float)FADE_OUT;
        out[2 * k]     += v->tail[0] * g;
        out[2 * k + 1] += v->tail[1] * g;
    }
    v->tailn = 0;
}

static void mix_voice(Voice *v, float *out, int n)
{
    /* rate and the target gains are set by the game thread without the
     * lock (see the setters below): read each once */
    uint64_t step = ((uint64_t)*(volatile uint32_t *)&v->rate << 32) / OUT_RATE;
    float tl = *(volatile float *)&v->tl, tr = *(volatile float *)&v->tr;
    float gl = v->cl, gr = v->cr, dl = (tl - v->cl) / (float)n, dr = (tr - v->cr) / (float)n;
    float fade = v->fade;
    int i, dry = 0;
    if (v->stream && v->starved) {               /* packets again after running dry: fade in */
        const uint32_t gap_ms = (s_grains - v->dry_at) * (uint32_t)GRAIN * 1000u / OUT_RATE;
        v->starved = 0;
        fade = 0.0f;
        s_st_back[gap_ms < 100u ? 0 : gap_ms < 500u ? 1 : 2]++;
    }
    for (i = 0; i < n; i++) {
        const uint8_t *data;
        uint32_t frames, idx;
        float frac, s0, s1;
        if (v->stream) {
            if (!v->qn) {
                dry = 1;
                break;                              /* starved: silence until more arrives */
            }
            data = v->q[v->qh].data;
            frames = v->q[v->qh].frames;
        } else {
            data = v->data;
            frames = v->frames;
        }
        idx = (uint32_t)(v->pos >> 32);
        if (idx >= frames) {
            if (v->stream) {
                v->pos -= (uint64_t)frames << 32;
                if (!stream_advance(v)) {
                    dry = 1;
                    break;
                }
                i--;
                continue;
            }
            if (v->loop && frames) {
                v->pos -= (uint64_t)frames << 32;
                v->wi -= (int32_t)frames;   /* the window read past the end from the start */
                i--;
                continue;
            }
            v->playing = 0;
            v->pos = 0;
            v->have_pair = 0;
            break;
        }
        {   /* the window: frames idx-1 .. idx+2 */
            const int32_t want = (int32_t)idx - 1;
            int32_t k = v->have_pair ? want - v->wi : 4;
            if (k < 0 || k > 3) k = 4;
            if (k == 4) {
                int q;
                for (q = 0; q < 4; q++) win_fetch(v, data, frames, want + q, v->w[q]);
            } else if (k) {
                int q;
                for (q = 0; q + k < 4; q++) { v->w[q][0] = v->w[q + k][0]; v->w[q][1] = v->w[q + k][1]; }
                for (; q < 4; q++) win_fetch(v, data, frames, want + q, v->w[q]);
            }
            v->wi = want;
            v->have_pair = 1;
        }
        frac = (float)(uint32_t)v->pos * (1.0f / 4294967296.0f);
        {   /* 4-point Catmull-Rom: no dull top end, no aliasing of the
             * linear interpolation's corners at the low sample rates */
            const float t = frac;
            const float *p0 = v->w[0], *p1 = v->w[1], *p2 = v->w[2], *p3 = v->w[3];
            s0 = p1[0] + 0.5f * t * (p2[0] - p0[0] + t * (2.0f * p0[0] - 5.0f * p1[0] + 4.0f * p2[0] - p3[0]
                 + t * (3.0f * (p1[0] - p2[0]) + p3[0] - p0[0])));
            s1 = p1[1] + 0.5f * t * (p2[1] - p0[1] + t * (2.0f * p0[1] - 5.0f * p1[1] + 4.0f * p2[1] - p3[1]
                 + t * (3.0f * (p1[1] - p2[1]) + p3[1] - p0[1])));
        }
        if (fade < 1.0f) {
            s0 *= fade; s1 *= fade;
            fade += 1.0f / FADE_IN;
            if (fade > 1.0f) fade = 1.0f;
        }
        v->last[0] = s0 * gl;
        v->last[1] = s1 * gr;
        out[2 * i]     += v->last[0];
        out[2 * i + 1] += v->last[1];
        gl += dl;
        gr += dr;
        v->pos += step;
    }
    if (dry) {
        /* the stream ran out mid-grain: its last output fades to nothing instead of stopping dead */
        int k, m = n - i < FADE_OUT ? n - i : FADE_OUT;
        for (k = 0; k < m; k++) {
            const float g = 1.0f - (float)(k + 1) / (float)m;
            out[2 * (i + k)]     += v->last[0] * g;
            out[2 * (i + k) + 1] += v->last[1] * g;
        }
        v->last[0] = v->last[1] = 0.0f;
        v->starved = 1;
        v->dry_at = s_grains;
        s_st_dry++;
        s_st_dry_frames += (uint32_t)(n - i);
        fade = 0.0f;
    }
    v->fade = fade;
    v->cl = tl;
    v->cr = tr;
}

static float s_mixbuf[GRAIN * 2];

static void mix_grain(int16_t *pcm, int n)
{
    int i;
    memset(s_mixbuf, 0, sizeof(float) * 2 * (size_t)n);
    /* The lock is taken per voice, not across the whole mix: the game
     * thread takes it to start, stop and feed voices, and a grain's mix
     * (every voice, 512 frames each) held it long enough that those calls
     * waited behind it. */
    for (i = 0; i < MAX_VOICES; i++) {
        Voice *v = &s_v[i];
        if (!*(volatile int *)&v->used && !*(volatile int *)&v->tailn)
            continue;
        pthread_mutex_lock(&s_mx);
        if (v->tailn)
            mix_tail(v, s_mixbuf, n);
        if (v->wait3d && sounding(v)) {
            if (--v->wait3d) { pthread_mutex_unlock(&s_mx); continue; }   /* no position yet: one grain later */
            v->cl = v->tl; v->cr = v->tr;                                  /* (none came: where it last was) */
            s_ev_3d_late++;
        }
        if (sounding(v))
            mix_voice(v, s_mixbuf, n);
        pthread_mutex_unlock(&s_mx);
    }
    s_grains++;
    if (s_grains % (uint32_t)GRAINS_5S == 0) {   /* build 116: ~5 s -- streams that ran dry, late output, packet deliveries */
        extern void dah2_dsound_stats(uint32_t *calls, uint32_t *maxgap_ms, uint32_t *in_cb, uint32_t *outside) __attribute__((weak));
        uint32_t dc = 0, dg = 0, pin = 0, pout = 0;
        if (dah2_dsound_stats) dah2_dsound_stats(&dc, &dg, &pin, &pout);
        if (s_st_dry || s_late || dg > 100u || s_ev_restart || s_ev_stop || s_ev_3d)
            fprintf(stderr, "[AUDIO] last 5 s: streams ran dry %u times (%.0f ms of their grains silent), back after <0.1 s %u, "
                            "0.1-0.5 s %u, longer %u; late output %u (longest gap %.1f ms); packet completions handed over %u times "
                            "(longest gap %u ms); packets queued %u from completion callbacks, %u otherwise; "
                            "sounds started %u, restarted from the start while playing %u, stopped while sounding %u, "
                            "paused %u, freed while sounding %u; 3D starts %u (no position within 2 grains %u)\n",
                    s_st_dry, s_st_dry_frames * 1000.0 / OUT_RATE, s_st_back[0], s_st_back[1], s_st_back[2],
                    s_late, s_late_max_us / 1000.0, dc, dg, pin, pout,
                    s_ev_play, s_ev_restart, s_ev_stop, s_ev_pause, s_ev_free, s_ev_3d, s_ev_3d_late);
        {   /* the voice restarted most: what it is */
            int vi, best = -1;
            uint32_t bn = 2;
            for (vi = 0; vi < MAX_VOICES; vi++)
                if (s_v[vi].restarts > bn) { bn = s_v[vi].restarts; best = vi; }
            if (best >= 0) {
                const Voice *b = &s_v[best];
                fprintf(stderr, "[AUDIO]   voice %d restarted %u times in 5 s: %s %d ch %u Hz, %u frames (%.2f s)%s%s, "
                                "distance %.1f, gain %.2f/%.2f\n", best, bn,
                        b->fmt == DAH2_FMT_XADPCM ? "ADPCM" : b->fmt == DAH2_FMT_PCM16 ? "PCM16" : "PCM8", b->ch, b->rate,
                        b->frames, b->rate ? (double)b->frames / b->rate : 0.0, b->loop ? " looping" : "", b->is3d ? " 3D" : "",
                        sqrtf(b->px * b->px + b->py * b->py + b->pz * b->pz), b->tl, b->tr);
            }
            for (vi = 0; vi < MAX_VOICES; vi++) s_v[vi].restarts = 0;
        }
        s_st_dry = s_st_dry_frames = s_late = s_late_max_us = 0;
        s_ev_play = s_ev_restart = s_ev_stop = s_ev_pause = s_ev_free = s_ev_3d = s_ev_3d_late = 0;
        s_st_back[0] = s_st_back[1] = s_st_back[2] = 0;
    }
    pthread_mutex_lock(&s_mx);
    {   /* DAH2_AUDIO_DEBUG: what is playing, every ~5 s */
        static int dbg = -1;
        static unsigned grains;
        if (dbg < 0) dbg = getenv("DAH2_AUDIO_DEBUG") != NULL;
        if (dbg && ++grains % (unsigned)GRAINS_5S == 0) {
            int nb = 0, ns = 0, nsq = 0;
            for (i = 0; i < MAX_VOICES; i++) {
                const Voice *v = &s_v[i];
                if (!v->used) continue;
                if (v->stream) { ns++; if (v->qn) { nsq++;
                    fprintf(stderr, "[AUDIO]  stream %d: %d packets queued, %u done, rate %u, vol %.2f gain %.2f/%.2f%s\n",
                            i, v->qn, v->done, v->rate, v->vol, v->tl, v->tr, v->paused ? " (paused)" : ""); } }
                else if (v->playing) { nb++; }
            }
            fprintf(stderr, "[AUDIO] %d buffers playing, %d streams (%d with data)\n", nb, ns, nsq);
        }
    }
    pthread_mutex_unlock(&s_mx);
    for (i = 0; i < 2 * n; i++) {
        float x = s_mixbuf[i] * s_master;
        /* soft knee above 3/4 of full scale instead of hard clipping */
        if (x > 0.75f) x = 0.75f + (x - 0.75f) / (1.0f + (x - 0.75f) * 4.0f);
        else if (x < -0.75f) x = -0.75f + (x + 0.75f) / (1.0f - (x + 0.75f) * 4.0f);
        if (x > 1.0f) x = 1.0f;
        if (x < -1.0f) x = -1.0f;
        pcm[i] = (int16_t)(x * 32767.0f);
    }
}

/* ---- output -------------------------------------------------------------- */

static FILE *s_wav;
static uint32_t s_wav_bytes, s_wav_limit;

static void wav_write(const int16_t *pcm, int n)
{
    if (!s_wav)
        return;
    fwrite(pcm, 4, (size_t)n, s_wav);
    s_wav_bytes += 4u * (uint32_t)n;
    if (s_wav_bytes >= s_wav_limit) {
        uint32_t riff = 36 + s_wav_bytes;
        fseek(s_wav, 4, SEEK_SET);  fwrite(&riff, 4, 1, s_wav);
        fseek(s_wav, 40, SEEK_SET); fwrite(&s_wav_bytes, 4, 1, s_wav);
        fclose(s_wav);
        s_wav = NULL;
        fprintf(stderr, "[AUDIO] wrote the WAV dump\n");
    }
}

static void wav_open(void)
{
    const char *path = getenv("DAH2_AUDIO_WAV");
    static const uint8_t hdr[44] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
        0x80,0xBB,0,0, 0x00,0xEE,0x02,0, 4,0, 16,0, 'd','a','t','a', 0,0,0,0 };
    if (!path)
        return;
    s_wav = fopen(path, "wb");
    if (s_wav) {
        fwrite(hdr, 1, 44, s_wav);
        s_wav_limit = OUT_RATE * 4u * (uint32_t)(getenv("DAH2_AUDIO_WAV_SECS") ? atoi(getenv("DAH2_AUDIO_WAV_SECS")) : 60);
    }
}

extern int xbox_host_thread_start(void *(*fn)(void *), void *arg, int role, size_t stack);

#if defined(__vita__)
static void *audio_thread(void *arg)
{
    static int16_t pcm[2][GRAIN * 2];
    int port, k = 0, vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    (void)arg;
    port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, GRAIN, OUT_RATE, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        fprintf(stderr, "[AUDIO] sceAudioOutOpenPort failed: 0x%08X\n", (unsigned)port);
        return NULL;
    }
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    {   /* (b63, rebuilt) two steps above the helpers it shares a core with:
         * neither the draw thread nor the title's helper threads can then
         * hold up a grain (the Vita does not time-slice a core). Mixing a
         * grain takes well under a millisecond of the 10.7 it plays for. */
        const char *e = getenv("DAH2_AUDIO_RAISE");
        const int d = e ? atoi(e) : 2, p = sceKernelGetThreadCurrentPriority();
        if (d > 0 && p - d > 64 && sceKernelChangeThreadPriority(0, p - d) >= 0)
            fprintf(stderr, "[AUDIO] mixer thread priority %d -> %d\n", p, p - d);
    }
    fprintf(stderr, "[AUDIO] sceAudioOut port %d: 48 kHz stereo, %d-frame grain\n", port, GRAIN);
    {   /* build 117: DAH2_AUDIO_CORE=0..3 puts the mixer on that core; DAH2_AUDIO_AB=<s> moves it between
         * core 3 (the helpers', the draw thread's and the system's) and core 0 (the GL thread's) every s
         * seconds -- an A/B of the late output (an output gap = an audible pop) */
        /* build 118: core 0 by default -- the 117-1 A/B: on core 3 7 output gaps of 110-175 ms in 60 s
         * (the pops), on core 0 none in 60 s */
        const char *ce = getenv("DAH2_AUDIO_CORE"), *ab = getenv("DAH2_AUDIO_AB");
        const int core = ce ? atoi(ce) : 0, abs_ = ab ? atoi(ab) : 0;
        int cur = core >= 0 && core <= 3 ? core : 3;
        uint64_t prev = 0, t0 = sceKernelGetProcessTimeWide(), next_ab = 0, last_say = 0;
        if (core >= 0 && core <= 3 && sceKernelChangeThreadCpuAffinityMask(0, SCE_KERNEL_CPU_MASK_USER_0 << core) >= 0)
            fprintf(stderr, "[AUDIO] mixer on core %d\n", core);
        if (abs_ > 0) next_ab = t0 + (uint64_t)abs_ * 1000000u;
        for (;;) {
            uint64_t now;
            mix_grain(pcm[k], GRAIN);
            sceAudioOutOutput(port, pcm[k]);          /* blocks until the previous grain played */
            k ^= 1;
            /* build 116: back here more than a grain and a half after the last time = the output
             * ran out of queued sound in between (an audible gap) */
            now = sceKernelGetProcessTimeWide();
            if (prev) {
                const uint32_t gap = (uint32_t)(now - prev);
                if (gap > (uint32_t)(GRAIN * 1500000ull / OUT_RATE)) {
                    s_late++;
                    if (gap > s_late_max_us) s_late_max_us = gap;
                    if (gap > 50000u && now - last_say > 1000000u) {   /* (one line a second at most) */
                        fprintf(stderr, "[AUDIO] output gap %.1f ms at t=%.1f s (mixer on core %d)\n",
                                gap / 1000.0, (now - t0) / 1e6, cur);
                        last_say = now;
                    }
                }
            }
            prev = now;
            if (next_ab && now >= next_ab) {
                cur = cur == 3 ? 0 : 3;
                if (sceKernelChangeThreadCpuAffinityMask(0, SCE_KERNEL_CPU_MASK_USER_0 << cur) >= 0)
                    fprintf(stderr, "[AUDIO] A/B: mixer on core %d from t=%.1f s\n", cur, (now - t0) / 1e6);
                next_ab = now + (uint64_t)abs_ * 1000000u;
            }
        }
    }
    return NULL;
}
#else
static void sdl_cb(void *ud, Uint8 *stream, int len)
{
    int n = len / 4;
    (void)ud;
    while (n > 0) {
        int m = n > GRAIN ? GRAIN : n;
        mix_grain((int16_t *)stream, m);
        wav_write((const int16_t *)stream, m);
        stream += 4 * m;
        n -= m;
    }
}

/* No audio device (the headless test harness): mix in real time anyway, so
 * streams are consumed at the pace they would be heard. */
static void *audio_thread(void *arg)
{
    static int16_t pcm[GRAIN * 2];
    struct timespec t;
    (void)arg;
    {   /* the Vita's mixer priority under the desktop's Vita-like scheduling */
        extern int xbox_vsched_on(void) __attribute__((weak));
        extern void xbox_vsched_raise(int steps) __attribute__((weak));
        if (xbox_vsched_on && xbox_vsched_on() && xbox_vsched_raise) xbox_vsched_raise(2);
    }
    clock_gettime(CLOCK_MONOTONIC, &t);
    for (;;) {
        mix_grain(pcm, GRAIN);
        wav_write(pcm, GRAIN);
        t.tv_nsec += (long)GRAIN * 1000000000L / OUT_RATE;
        while (t.tv_nsec >= 1000000000L) { t.tv_nsec -= 1000000000L; t.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    }
    return NULL;
}
#endif

void dah2_audio_start(void)
{
    static int started;
    if (started)
        return;
    started = 1;
    {
        const char *m = getenv("DAH2_VOLUME");      /* 0..100, default 80 */
        if (m) s_master = (float)atoi(m) / 100.0f;
    }
#if defined(__vita__)
    if (xbox_host_thread_start(audio_thread, NULL, 1 /* helper core */, 0x10000) != 0)
        fprintf(stderr, "[AUDIO] could not start the mixer thread\n");
#else
    wav_open();
    if (!getenv("DAH2_NO_SDL_AUDIO") && SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        SDL_AudioSpec want, have;
        SDL_AudioDeviceID dev;
        memset(&want, 0, sizeof want);
        want.freq = OUT_RATE;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = GRAIN;
        want.callback = sdl_cb;
        dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (dev) {
            SDL_PauseAudioDevice(dev, 0);
            fprintf(stderr, "[AUDIO] SDL audio: 48 kHz stereo\n");
            return;
        }
    }
    fprintf(stderr, "[AUDIO] no audio device: mixing in real time without output\n");
    xbox_host_thread_start(audio_thread, NULL, 1, 0);
#endif
}

/* ---- voices ------------------------------------------------------------- */

static Voice *V(int id)
{
    return id >= 0 && id < MAX_VOICES && s_v[id].used ? &s_v[id] : NULL;
}

int dah2_voice_new(int is_stream, uint32_t tag, int channels, uint32_t rate, uint32_t bits, uint32_t align)
{
    int i, fmt;
    if (channels < 1 || channels > 2 || !rate)
        return -1;
    if (tag == 0x0069) fmt = DAH2_FMT_XADPCM;
    else if (tag == 1 && bits == 16) fmt = DAH2_FMT_PCM16;
    else if (tag == 1 && bits == 8) fmt = DAH2_FMT_PCM8;
    else return -1;
    if (fmt == DAH2_FMT_XADPCM && !align)
        align = 36u * (uint32_t)channels;
    pthread_mutex_lock(&s_mx);
    for (i = 0; i < MAX_VOICES; i++)
        if (!s_v[i].used)
            break;
    if (i == MAX_VOICES) {
        pthread_mutex_unlock(&s_mx);
        return -1;
    }
    memset(&s_v[i], 0, sizeof s_v[i]);
    s_v[i].used = 1;
    s_v[i].stream = is_stream;
    s_v[i].ch = channels;
    s_v[i].fmt = fmt;
    s_v[i].align = align;
    s_v[i].base_rate = s_v[i].rate = rate;
    s_v[i].cblk = -1;
    s_v[i].fade = 1.0f;
    s_v[i].vol = 1.0f;
    s_v[i].ml = s_v[i].mr = channels == 1 ? 0.8f : 1.0f;
    s_v[i].mind = 1.0f;
    s_v[i].maxd = 1000.0f;
    update_gains(&s_v[i]);
    s_v[i].cl = s_v[i].tl;
    s_v[i].cr = s_v[i].tr;
    pthread_mutex_unlock(&s_mx);
    return i;
}

#define WITH_VOICE(id, body) do { Voice *v; pthread_mutex_lock(&s_mx); \
    if ((v = V(id)) != NULL) { body; } pthread_mutex_unlock(&s_mx); } while (0)
/* The per-frame updates (pitch, volume, position...) and status reads, many
 * a frame, go without the lock: only the game thread creates, frees and
 * changes voices, and what the mixer reads of these (the rate, the target
 * gains, playing/paused) is a word at a time -- a grain mixed with the old
 * value or the new one either way. */
#define WITH_VOICE_NL(id, body) do { Voice *v; \
    if ((v = V(id)) != NULL) { body; } } while (0)

void dah2_voice_free(int id) { WITH_VOICE(id, { if (sounding(v)) { start_tail(v); s_ev_free++; } v->used = 0; }); }

void dah2_voice_set_data(int id, const uint8_t *host, uint32_t bytes)
{
    WITH_VOICE(id, {
        v->data = host; v->bytes = bytes; v->frames = frames_of(v, bytes);
        v->cblk = -1; v->have_pair = 0;
        if ((uint32_t)(v->pos >> 32) >= v->frames) v->pos = 0;
    });
}

void dah2_voice_play(int id, int loop, int from_start)
{
    WITH_VOICE(id, {
        if (from_start && sounding(v)) {       /* restarted while it plays: the old position fades out */
            start_tail(v);
            v->fade = 0.0f;
            v->restarts++;
            s_ev_restart++;
        } else if (!v->playing) {
            v->fade = 0.0f;                    /* (a new start: the first 2.7 ms fade in) */
            s_ev_play++;
        }
        {   /* build 120, DAH2_AUDIO_STARTLOG=1: every start, with what the voice is and how loud it plays */
            static int sl = -1;
            if (sl < 0) sl = getenv("DAH2_AUDIO_STARTLOG") != NULL;
            if (sl && (from_start || !v->playing))
                fprintf(stderr, "[ASTART] t %.3f voice %d%s %s %dch %uHz %u frames%s%s dist %.1f vol %.2f mix %.2f/%.2f gain %.2f/%.2f\n",
                        (double)audio_now_us() / 1e6, id, v->playing ? " (restart)" : "",
                        v->fmt == DAH2_FMT_XADPCM ? "ADPCM" : v->fmt == DAH2_FMT_PCM16 ? "PCM16" : "PCM8", v->ch, v->rate,
                        v->frames, loop ? " loop" : "", v->is3d ? " 3D" : "",
                        sqrtf(v->px * v->px + v->py * v->py + v->pz * v->pz), v->vol, v->ml, v->mr, v->tl, v->tr);
        }
        if (from_start || !v->playing) { if (from_start) v->pos = 0; v->have_pair = 0; }
        if (!v->playing) { v->cl = v->tl; v->cr = v->tr; }
        if (v->is3d && (from_start || !v->playing)) { v->wait3d = 2; s_ev_3d++; }
        if (v->paused) v->fade = 0.0f;
        v->playing = 1; v->loop = loop; v->paused = 0;
    });
}

void dah2_voice_stop(int id)
{
    WITH_VOICE(id, {
        if (sounding(v)) { start_tail(v); s_ev_stop++; }
        v->playing = 0; v->pos = 0; v->have_pair = 0;
    });
}
void dah2_voice_pause(int id, int paused)
{
    /* build 117: under the lock now -- a pause leaves a tail and the resume fades in */
    WITH_VOICE(id, {
        if (paused && !v->paused && sounding(v)) { start_tail(v); s_ev_pause++; }
        if (!paused && v->paused) v->fade = 0.0f;
        *(volatile int *)&v->paused = paused;
    });
}

int dah2_voice_playing(int id)
{
    int r = 0;
    WITH_VOICE_NL(id, r = *(volatile int *)&v->playing ? (v->loop ? 3 : 1) : 0);
    return r;
}

void dah2_voice_volume(int id, int32_t hdb)
{
    float g = hdb >= 0 ? 1.0f : hdb <= -10000 ? 0.0f : powf(10.0f, (float)hdb / 2000.0f);
    WITH_VOICE_NL(id, { v->vol = g; update_gains(v); });
}

void dah2_voice_frequency(int id, uint32_t hz)
{
    WITH_VOICE_NL(id, *(volatile uint32_t *)&v->rate = hz ? (hz > 192000 ? 192000 : hz) : v->base_rate);
}

void dah2_voice_pitch(int id, int32_t pitch)
{
    float hz = 48000.0f * exp2f((float)pitch / 4096.0f);
    WITH_VOICE_NL(id, *(volatile uint32_t *)&v->rate = hz < 100.0f ? 100u : hz > 192000.0f ? 192000u : (uint32_t)hz);
}

void dah2_voice_mix2d(int id, float l, float r) { WITH_VOICE_NL(id, { v->ml = l; v->mr = r; update_gains(v); }); }
void dah2_voice_3d(int id, int on) { WITH_VOICE_NL(id, { v->is3d = on; update_gains(v); }); }
void dah2_voice_position(int id, float x, float y, float z)
{
    {   /* build 120, DAH2_AUDIO_STARTLOG: the first positions */
        static int sl = -1, n;
        if (sl < 0) sl = getenv("DAH2_AUDIO_STARTLOG") != NULL;
        if (sl && n < 400) { n++; fprintf(stderr, "[APOS] t %.3f voice %d %.2f %.2f %.2f\n", (double)audio_now_us() / 1e6, id, x, y, z); }
    }
    WITH_VOICE_NL(id, {
        v->px = x; v->py = y; v->pz = z; update_gains(v);
        if (*(volatile int *)&v->wait3d) {      /* placed: it starts at its own distance (the lock only here) */
            pthread_mutex_lock(&s_mx);
            if (v->wait3d) {
                static int sl = -1;
                if (sl < 0) sl = getenv("DAH2_AUDIO_STARTLOG") != NULL;
                v->wait3d = 0; v->cl = v->tl; v->cr = v->tr;
                if (sl) fprintf(stderr, "[A3D] t %.3f voice %d placed before it sounded: dist %.1f gain %.2f/%.2f\n",
                                (double)audio_now_us() / 1e6, id, sqrtf(x * x + y * y + z * z), v->tl, v->tr);
            }
            pthread_mutex_unlock(&s_mx);
        }
    });
}
void dah2_voice_distances(int id, float mind, float maxd)
{
    WITH_VOICE_NL(id, {
        if (mind >= 0.0f) v->mind = mind;
        if (maxd >= 0.0f) v->maxd = maxd;
        update_gains(v);
    });
}
void dah2_voice_rolloff(int id, const float *c, int n)
{
    if (n > 16) n = 16;
    WITH_VOICE_NL(id, { memcpy(v->roll, c, sizeof(float) * (size_t)(n > 0 ? n : 0)); v->nroll = n; update_gains(v); });
}

int dah2_stream_queue(int id, const uint8_t *host, uint32_t bytes)
{
    int r = -1;
    WITH_VOICE(id, {
        if (v->qn < MAX_PKTS) {
            Pkt *p = &v->q[(v->qh + v->qn) % MAX_PKTS];
            p->data = host; p->bytes = bytes; p->frames = frames_of(v, bytes);
            if (!v->qn) { v->pos = 0; v->have_pair = 0; v->cblk = -1; }
            v->qn++;
            r = 0;
        }
    });
    return r;
}

uint32_t dah2_voice_done(int id)
{
    uint32_t d = 0;
    WITH_VOICE_NL(id, d = *(volatile uint32_t *)&v->done);
    return d;
}

void dah2_stream_flush(int id)
{
    WITH_VOICE(id, { v->done += (uint32_t)v->qn; v->qn = 0; v->qh = 0; v->pos = 0; v->have_pair = 0; v->cblk = -1; });
}

static uint32_t bytes_per_frame_num(const Voice *v, uint32_t frame)
{
    switch (v->fmt) {
    case DAH2_FMT_XADPCM: return frame / BLK_FRAMES * v->align;
    case DAH2_FMT_PCM8:   return frame * (uint32_t)v->ch;
    default:              return frame * 2u * (uint32_t)v->ch;
    }
}

uint32_t dah2_voice_get_cursor(int id)
{
    uint32_t r = 0;
    WITH_VOICE(id, r = bytes_per_frame_num(v, (uint32_t)(v->pos >> 32)));
    return r;
}

void dah2_voice_set_cursor(int id, uint32_t off)
{
    WITH_VOICE(id, {
        uint32_t f = v->fmt == DAH2_FMT_XADPCM ? (v->align ? off / v->align * BLK_FRAMES : 0)
                   : v->fmt == DAH2_FMT_PCM8 ? off / (uint32_t)v->ch : off / (2u * (uint32_t)v->ch);
        v->pos = (uint64_t)f << 32;
        v->have_pair = 0;
    });
}
