/*
 * dpdfnet_ladspa: DPDFNet speech enhancement and fused studio voice chain as
 * mono LADSPA plugins.
 *
 * Exports two plugins:
 *   0: dpdfnet_mono     Bare DPDFNet neural denoiser (4 ports: Input, Output,
 *                       Attenuation limit (dB), latency). Kept compatible with
 *                       existing benchmarks and custom PipeWire graphs.
 *   1: studiomic_voice  All-in-one fused studio voice processor: DPDFNet +
 *                       adaptive silence bypass + STFT speech-relative soft
 *                       expander + sibilant-ratio dynamic de-esser + fitted
 *                       linear-phase studio EQ & 80 Hz HPF + speech-gated AGC +
 *                       gentle 1.5:1 soft-knee studio compressor + soft peak
 *                       limiter & +-0.95 ceiling. Runs in one STFT pass with
 *                       zero extra latency (60 ms total) and zero heap
 *                       allocation in run().
 *
 * DPDFNet (Ceva, Apache-2.0, arXiv:2512.16420) takes one 10 ms STFT frame per
 * call plus a recurrent state vector. Both the light (dpdfnet2_48khz_hr) and
 * quality (dpdfnet8_48khz_hr) models run on Ceva's native W7A8 AVX2/AVX-VNNI C
 * runtime when supported, falling back to ONNX Runtime otherwise.
 *
 * Environment overrides:
 *   DPDFNET_ENGINE=auto|native|onnx   Select inference engine (default auto).
 *   DPDFNET_MODEL=<path>              ONNX model path override.
 *   DPDFNET_WEIGHTS=<path>            Native weights.f32 path override.
 *   DPDFNET_NATIVE_MODEL=2|8          Native model ID override.
 *   DPDFNET_BYPASS=0|1                Override adaptive silence bypass.
 *   DPDFNET_DEBUG=1                   Print CPU/wall timing and bypass stats.
 */

#define _GNU_SOURCE
#include <dpdfnet.h>
#include <kiss_fftr.h>
#include <ladspa.h>
#include <locale.h>
#include <math.h>
#include <onnxruntime_c_api.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif

#ifndef DPDFNET_MODEL_PATH
#define DPDFNET_MODEL_PATH ""
#endif
#ifndef DPDFNET_WEIGHTS_PATH
#define DPDFNET_WEIGHTS_PATH ""
#endif
#ifndef DPDFNET_NATIVE_ID
#define DPDFNET_NATIVE_ID 0
#endif
#ifndef DPDFNET_LIGHT_MODEL_PATH
#define DPDFNET_LIGHT_MODEL_PATH ""
#endif

/* Port indices for dpdfnet_mono */
#define PORT_IN 0
#define PORT_OUT 1
#define PORT_ATTEN 2
#define PORT_LATENCY 3

/* Additional port indices for studiomic_voice */
#define SPORT_TARGET_LUFS 3
#define SPORT_MAX_GAIN 4
#define SPORT_STUDIO_EQ 5
#define SPORT_DYNAMICS 6
#define SPORT_BYPASS 7
#define SPORT_LATENCY 8

#define LOOKAHEAD 4
#define CHUNK 4096
#define BYPASS_HANGOVER 35  /* 350 ms quiet tail before bypassing the model */
#define BYPASS_FADE 4       /* 40 ms smooth fade out into silence */
#define BYPASS_PREROLL 2    /* 20 ms pre-roll to prime conv3 buffers on wake */
#define COMP_SUBBLOCK 48    /* 1 ms sub-blocks at 48 kHz for smooth compressor */

static const OrtApi *ort;
static OrtEnv *ort_env;
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static int instances;
static locale_t c_locale;

/* Fitted 1/3-octave studio voice EQ curve (22 bands, 100 Hz..12.7 kHz) plus
 * 80 Hz high-pass and ultrasonic roll-off, matched to the offline studio
 * reference after DPDFNet2 + clean studio dynamics. */
static const float STUDIO_EQ_HZ[] = {
    20.0f,    55.0f,    80.0f,    100.0f,   125.99f,  158.74f,  200.0f,
    251.98f,  317.48f,  400.0f,   503.97f,  634.96f,  800.0f,   1007.94f,
    1269.92f, 1600.0f,  2015.87f, 2539.84f, 3200.0f,  4031.75f, 5079.68f,
    6400.0f,  8063.49f, 10159.37f,12800.0f, 16000.0f, 20000.0f, 24000.0f
};
static const float STUDIO_EQ_DB[] = {
    -24.0f, -10.0f, -2.5f,  -1.43f, -2.72f, -3.41f, -0.97f,
     1.55f,  1.67f,  2.33f,  2.95f,  1.17f,  0.07f,  1.58f,
     2.25f,  2.00f,  2.93f,  3.42f,  4.06f,  4.30f,  5.02f,
     5.80f,  3.73f, -0.68f, -2.46f, -4.00f, -8.00f, -14.0f
};
#define STUDIO_EQ_N ((int)(sizeof(STUDIO_EQ_HZ) / sizeof(STUDIO_EQ_HZ[0])))

typedef struct {
    /* mode */
    int studio; /* 0 = bare dpdfnet_mono, 1 = fused studiomic_voice */

    /* host */
    unsigned long rate;
    LADSPA_Data *in, *out, *atten, *latency;
    LADSPA_Data *target_lufs, *max_gain, *studio_eq, *dynamics, *bypass_ctl;

    /* model geometry */
    int win, hop, bins;
    float *window;

    /* STFT */
    kiss_fftr_cfg fwd, inv;
    float *fft_time;
    kiss_fft_cpx *fft_freq;

    /* streaming buffers */
    float *inbuf;  /* win */
    int incount;
    float *olabuf; /* win */
    float *hist;   /* LOOKAHEAD + 1 noisy spectra, bins * 2 floats each */
    unsigned long frame_no;
    float *fifo; /* output ring, power-of-two size */
    unsigned long fifo_mask, fifo_rd, fifo_wr;

    /* adaptive silence bypass */
    int bypass_env; /* -1 = use port/default, 0 = force off, 1 = force on */
    float noise_floor_rms;
    float noise_floor_pk;
    int quiet_frames;
    int bypassed;
    int wake_fade; /* smooth fade-in hops after waking */
    unsigned long frames_total, frames_bypassed;

    /* fused STFT studio post-processor (precomputed tables + state) */
    float *eq_studio;   /* bins: 80 Hz HPF + fitted studio curve */
    float *eq_hpf_only; /* bins: 80 Hz HPF only (when Studio EQ = 0) */
    float *sib_bell;    /* bins: smooth 4.5-10.5 kHz de-esser bell */
    int sib_lo, sib_hi, body_lo, body_hi;
    float exp_speech_db;
    float exp_gain;
    float deess_gain;

    /* fused time-domain studio dynamics state */
    float agc_gain_db;
    float agc_gain_lin;
    float comp_env;
    float comp_gain;
    float comp_a_att, comp_a_rel;

    /* native engine (Ceva W7A8 C runtime); NULL when ONNX Runtime runs the model */
    dpdfnet_model *native;

    /* ONNX Runtime */
    OrtSession *session;
    OrtMemoryInfo *meminfo;
    char *name_spec_in, *name_state_in, *name_spec_out, *name_state_out;
    float *spec_in, *spec_out;
    float *state[2];
    int state_len;
    OrtValue *v_spec_in, *v_spec_out;
    OrtValue *v_state[2];
    int cur;
    float *init_state;
    int counted;
    unsigned logged;

    /* debug */
    int debug;
    double *times, *times_wall;
    unsigned long ntimes, times_cap;
} Plugin;

static int check(OrtStatus *st, const char *what)
{
    if (!st)
        return 0;
    fprintf(stderr, "dpdfnet_ladspa: %s: %s\n", what, ort->GetErrorMessage(st));
    ort->ReleaseStatus(st);
    return -1;
}

static double clock_ms(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static char *meta(OrtModelMetadata *md, OrtAllocator *al, const char *key)
{
    char *v = NULL;
    if (ort->ModelMetadataLookupCustomMetadataMap(md, al, key, &v) || !v)
        return NULL;
    char *copy = strdup(v);
    al->Free(al, v);
    return copy;
}

static int parse_floats(const char *csv, float *dst, int n)
{
    char *end;
    for (int i = 0; i < n; i++) {
        dst[i] = strtof_l(csv, &end, c_locale);
        if (end == csv)
            return -1;
        csv = end;
        if (*csv == ',')
            csv++;
    }
    return 0;
}

static void destroy(Plugin *p)
{
    if (!p)
        return;
    dpdfnet_destroy(p->native);
    for (int i = 0; i < 2; i++)
        if (p->v_state[i])
            ort->ReleaseValue(p->v_state[i]);
    if (p->v_spec_in)
        ort->ReleaseValue(p->v_spec_in);
    if (p->v_spec_out)
        ort->ReleaseValue(p->v_spec_out);
    if (p->session)
        ort->ReleaseSession(p->session);
    if (p->meminfo)
        ort->ReleaseMemoryInfo(p->meminfo);
    free(p->fwd);
    free(p->inv);
    pthread_mutex_lock(&init_lock);
    if (p->counted && --instances == 0 && ort_env) {
        ort->ReleaseEnv(ort_env);
        ort_env = NULL;
    }
    pthread_mutex_unlock(&init_lock);
    free(p->name_spec_in);
    free(p->name_state_in);
    free(p->name_spec_out);
    free(p->name_state_out);
    free(p->window);
    free(p->inbuf);
    free(p->olabuf);
    free(p->hist);
    free(p->fifo);
    free(p->eq_studio);
    free(p->eq_hpf_only);
    free(p->sib_bell);
    free(p->times);
    free(p->times_wall);
    free(p->init_state);
    free(p->spec_in);
    free(p->spec_out);
    free(p->state[0]);
    free(p->state[1]);
    free(p->fft_time);
    free(p->fft_freq);
    free(p);
}

/* SHA-256, to check the weights file against the hash in the model metadata. */
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const unsigned char *b)
{
    uint32_t w[64], a[8];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 |
               (uint32_t)b[4 * i + 2] << 8 | b[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(a, h, sizeof a);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = a[7] + (ROR32(a[4], 6) ^ ROR32(a[4], 11) ^ ROR32(a[4], 25)) +
                      ((a[4] & a[5]) ^ (~a[4] & a[6])) + K256[i] + w[i];
        uint32_t t2 = (ROR32(a[0], 2) ^ ROR32(a[0], 13) ^ ROR32(a[0], 22)) +
                      ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
        memmove(a + 1, a, 7 * sizeof a[0]);
        a[4] += t1;
        a[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++)
        h[i] += a[i];
}

static void sha256_hex(const unsigned char *d, size_t len, char out[65])
{
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    size_t i = 0;
    for (; i + 64 <= len; i += 64)
        sha256_block(h, d + i);
    unsigned char tail[128] = {0};
    size_t rem = len - i;
    memcpy(tail, d + i, rem);
    tail[rem] = 0x80;
    size_t tl = rem < 56 ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8;
    for (int k = 0; k < 8; k++)
        tail[tl - 1 - k] = (unsigned char)(bits >> (8 * k));
    sha256_block(h, tail);
    if (tl == 128)
        sha256_block(h, tail + 64);
    for (int k = 0; k < 8; k++)
        snprintf(out + 8 * k, 9, "%08x", h[k]);
}

static float *read_weights(const char *path, size_t count, const char *sha_hex)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    float *w = malloc(count * sizeof(float));
    int bad = !w || fread(w, sizeof(float), count, f) != count || fgetc(f) != EOF;
    fclose(f);
    if (!bad) {
        char got[65];
        sha256_hex((const unsigned char *)w, count * sizeof(float), got);
        bad = strcmp(got, sha_hex) != 0;
    }
    if (bad) {
        free(w);
        return NULL;
    }
    return w;
}

static int init_native(Plugin *p, const char *wpath, int nid, unsigned long rate)
{
    if (!dpdfnet_cpu_supported())
        return -1;
    dpdfnet_model_id id = nid == 8 ? DPDFNET_MODEL_8 : DPDFNET_MODEL_2;
    const dpdfnet_model_info *info = dpdfnet_get_model_info(id);
    if (!info || info->abi_version != DPDFNET_ABI_VERSION || info->sample_rate != rate)
        return -1;
    float *w = read_weights(wpath, info->weight_floats, info->weights_sha256);
    if (!w) {
        fprintf(stderr, "dpdfnet_ladspa: %s: not the %s weights (size or SHA-256)\n", wpath,
                info->name);
        return -1;
    }
    p->native = dpdfnet_create(id, w, info->weight_floats);
    free(w);
    if (!p->native)
        return -1;
    p->hop = (int)info->hop_samples;
    p->win = 2 * p->hop;
    p->bins = p->hop + 1;
    p->state_len = (int)info->state_floats;
    p->state[0] = calloc(p->state_len, sizeof(float));
    p->state[1] = calloc(p->state_len, sizeof(float));
    p->init_state = calloc(p->state_len, sizeof(float));
    if (!p->state[0] || !p->state[1] || !p->init_state || dpdfnet_init_state(id, p->state[0]))
        return -1;
    memcpy(p->init_state, p->state[0], (size_t)p->state_len * sizeof(float));
    return 0;
}

static float interp_log_eq(float hz)
{
    if (hz <= STUDIO_EQ_HZ[0])
        return STUDIO_EQ_DB[0];
    if (hz >= STUDIO_EQ_HZ[STUDIO_EQ_N - 1])
        return STUDIO_EQ_DB[STUDIO_EQ_N - 1];
    float lh = log2f(hz);
    for (int i = 0; i < STUDIO_EQ_N - 1; i++) {
        if (hz <= STUDIO_EQ_HZ[i + 1]) {
            float l0 = log2f(STUDIO_EQ_HZ[i]);
            float l1 = log2f(STUDIO_EQ_HZ[i + 1]);
            float t = (lh - l0) / (l1 - l0);
            return STUDIO_EQ_DB[i] + t * (STUDIO_EQ_DB[i + 1] - STUDIO_EQ_DB[i]);
        }
    }
    return STUDIO_EQ_DB[STUDIO_EQ_N - 1];
}

static int init_studio_tables(Plugin *p)
{
    p->eq_studio = malloc((size_t)p->bins * sizeof(float));
    p->eq_hpf_only = malloc((size_t)p->bins * sizeof(float));
    p->sib_bell = calloc((size_t)p->bins, sizeof(float));
    if (!p->eq_studio || !p->eq_hpf_only || !p->sib_bell)
        return -1;

    float bin_hz = (float)p->rate / (float)p->win;
    p->sib_lo = p->bins;
    p->sib_hi = 0;
    p->body_lo = p->bins;
    p->body_hi = 0;

    for (int k = 0; k < p->bins; k++) {
        float hz = k * bin_hz;
        float db = interp_log_eq(hz < 20.0f ? 20.0f : hz);
        p->eq_studio[k] = (k == 0) ? 0.0f : powf(10.0f, db / 20.0f);

        /* 80 Hz 2nd-order Butterworth HPF magnitude for flat/custom-EQ mode */
        if (k == 0) {
            p->eq_hpf_only[k] = 0.0f;
        } else {
            float r = 80.0f / hz;
            float r4 = r * r * r * r;
            p->eq_hpf_only[k] = 1.0f / sqrtf(1.0f + r4);
        }

        if (hz >= 4500.0f && hz <= 10500.0f) {
            float x = (hz - 4500.0f) / 6000.0f;
            float s = sinf((float)M_PI * x);
            p->sib_bell[k] = s > 0.0f ? powf(s, 0.7f) : 0.0f;
            if (k < p->sib_lo)
                p->sib_lo = k;
            if (k + 1 > p->sib_hi)
                p->sib_hi = k + 1;
        }
        if (hz >= 300.0f && hz <= 3000.0f) {
            if (k < p->body_lo)
                p->body_lo = k;
            if (k + 1 > p->body_hi)
                p->body_hi = k + 1;
        }
    }

    p->exp_speech_db = -30.0f;
    p->exp_gain = 1.0f;
    p->deess_gain = 1.0f;
    p->agc_gain_db = 0.0f;
    p->agc_gain_lin = 1.0f;
    p->comp_env = 0.0f;
    p->comp_gain = 1.0f;
    p->comp_a_att = 1.0f - expf(-(float)COMP_SUBBLOCK / (0.015f * (float)p->rate));
    p->comp_a_rel = 1.0f - expf(-(float)COMP_SUBBLOCK / (0.090f * (float)p->rate));
    return 0;
}

static LADSPA_Handle instantiate_common(unsigned long rate, int studio)
{
    Plugin *p = calloc(1, sizeof *p);
    if (!p)
        return NULL;
    p->studio = studio;
    p->rate = rate;
    p->debug = getenv("DPDFNET_DEBUG") != NULL;
    const char *byp = getenv("DPDFNET_BYPASS");
    p->bypass_env = byp ? (atoi(byp) ? 1 : 0) : -1;
    p->noise_floor_rms = 1e-4f;
    p->noise_floor_pk = 4e-4f;

    /* Native engine for BOTH dpdfnet2 and dpdfnet8 when AVX2+FMA and weights check out. */
    const char *eng = getenv("DPDFNET_ENGINE");
    int force_native = eng && !strcmp(eng, "native");
    int use_light = 0;
    if (!(eng && !strcmp(eng, "onnx"))) {
        const char *wpath = getenv("DPDFNET_WEIGHTS");
        if (!wpath || !*wpath)
            wpath = DPDFNET_WEIGHTS_PATH;
        const char *mid = getenv("DPDFNET_NATIVE_MODEL");
        int nid = mid && *mid ? atoi(mid) : DPDFNET_NATIVE_ID;
        if (*wpath && (nid == 2 || nid == 8)) {
            if (init_native(p, wpath, nid, rate) == 0)
                goto common;
            if (force_native)
                goto fail;
            use_light = nid == 8 && *DPDFNET_LIGHT_MODEL_PATH;
            fprintf(stderr, "dpdfnet_ladspa: native engine unavailable, using %s on ONNX Runtime\n",
                    use_light ? "the light model" : "the model");
            dpdfnet_destroy(p->native);
            p->native = NULL;
            free(p->state[0]);
            free(p->state[1]);
            free(p->init_state);
            p->state[0] = p->state[1] = p->init_state = NULL;
        }
    }

    const char *path = getenv("DPDFNET_MODEL");
    if (!path || !*path)
        path = use_light ? DPDFNET_LIGHT_MODEL_PATH : DPDFNET_MODEL_PATH;
    if (!*path) {
        fprintf(stderr, "dpdfnet_ladspa: no model path (set DPDFNET_MODEL)\n");
        goto fail;
    }

    pthread_mutex_lock(&init_lock);
    if (!ort)
        ort = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!c_locale)
        c_locale = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    int env_ok = c_locale != (locale_t)0;
    if (env_ok && !ort_env)
        env_ok = !check(ort->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "dpdfnet", &ort_env),
                        "CreateEnv");
    if (env_ok) {
        instances++;
        p->counted = 1;
    }
    pthread_mutex_unlock(&init_lock);
    if (!env_ok)
        goto fail;

    OrtSessionOptions *so;
    if (check(ort->CreateSessionOptions(&so), "CreateSessionOptions"))
        goto fail;
    int opts_bad =
        check(ort->SetIntraOpNumThreads(so, 1), "intra threads") ||
        check(ort->SetInterOpNumThreads(so, 1), "inter threads") ||
        check(ort->SetSessionExecutionMode(so, ORT_SEQUENTIAL), "execution mode") ||
        check(ort->SetSessionGraphOptimizationLevel(so, ORT_ENABLE_ALL), "graph level") ||
        check(ort->AddSessionConfigEntry(so, "session.intra_op.allow_spinning", "0"), "spin") ||
        check(ort->AddSessionConfigEntry(so, "session.inter_op.allow_spinning", "0"), "spin");
    OrtStatus *st = opts_bad ? NULL : ort->CreateSession(ort_env, path, so, &p->session);
    ort->ReleaseSessionOptions(so);
    if (opts_bad || check(st, path))
        goto fail;

    OrtAllocator *al;
    if (check(ort->GetAllocatorWithDefaultOptions(&al), "allocator"))
        goto fail;

    char *n;
    if (check(ort->SessionGetInputName(p->session, 0, al, &n), "input 0"))
        goto fail;
    p->name_spec_in = strdup(n), al->Free(al, n);
    if (check(ort->SessionGetInputName(p->session, 1, al, &n), "input 1"))
        goto fail;
    p->name_state_in = strdup(n), al->Free(al, n);
    if (check(ort->SessionGetOutputName(p->session, 0, al, &n), "output 0"))
        goto fail;
    p->name_spec_out = strdup(n), al->Free(al, n);
    if (check(ort->SessionGetOutputName(p->session, 1, al, &n), "output 1"))
        goto fail;
    p->name_state_out = strdup(n), al->Free(al, n);

    OrtModelMetadata *md;
    if (check(ort->SessionGetModelMetadata(p->session, &md), "metadata"))
        goto fail;
    char *m_sr = meta(md, al, "sample_rate");
    char *m_fft = meta(md, al, "n_fft");
    char *m_state = meta(md, al, "state_size");
    char *m_erb_n = meta(md, al, "erb_norm_state_size");
    char *m_spec_n = meta(md, al, "spec_norm_state_size");
    char *m_erb = meta(md, al, "erb_norm_init");
    char *m_spec = meta(md, al, "spec_norm_init");
    int ok = m_sr && m_fft && m_state && m_erb_n && m_spec_n && m_erb && m_spec;
    int erb_n = 0, spec_n = 0;
    if (ok) {
        p->win = atoi(m_fft);
        p->hop = p->win / 2;
        p->bins = p->win / 2 + 1;
        p->state_len = atoi(m_state);
        erb_n = atoi(m_erb_n);
        spec_n = atoi(m_spec_n);
        ok = p->win > 0 && p->win <= 8192 && p->state_len >= erb_n + spec_n && erb_n > 0 &&
             spec_n > 0;
    }
    if (!ok) {
        fprintf(stderr, "dpdfnet_ladspa: %s lacks the streaming metadata\n", path);
    } else if ((unsigned long)atol(m_sr) != rate) {
        fprintf(stderr, "dpdfnet_ladspa: model is %s Hz, host is %lu Hz\n", m_sr, rate);
        ok = 0;
    }
    if (ok) {
        p->state[0] = calloc(p->state_len, sizeof(float));
        p->state[1] = calloc(p->state_len, sizeof(float));
        if (!p->state[0] || !p->state[1] ||
            parse_floats(m_erb, p->state[0], erb_n) ||
            parse_floats(m_spec, p->state[0] + erb_n, spec_n)) {
            fprintf(stderr, "dpdfnet_ladspa: bad state metadata\n");
            ok = 0;
        }
    }
    free(m_sr); free(m_fft); free(m_state); free(m_erb_n); free(m_spec_n);
    free(m_erb); free(m_spec);
    ort->ReleaseModelMetadata(md);
    if (!ok)
        goto fail;

common:
    p->window = malloc(p->win * sizeof(float));
    for (int i = 0; i < p->win; i++) {
        double s = sin(0.5 * M_PI * (i + 0.5) / (p->win / 2.0));
        p->window[i] = (float)sin(0.5 * M_PI * s * s);
    }

    p->fft_time = calloc(p->win, sizeof(float));
    p->fft_freq = calloc(p->bins, sizeof(kiss_fft_cpx));
    p->inbuf = calloc(p->win, sizeof(float));
    p->olabuf = calloc(p->win, sizeof(float));
    p->hist = calloc((size_t)(LOOKAHEAD + 1) * p->bins * 2, sizeof(float));
    p->spec_in = calloc(p->bins * 2, sizeof(float));
    p->spec_out = calloc(p->bins * 2, sizeof(float));
    unsigned long cap = 1;
    while (cap < (unsigned long)(p->win + CHUNK + p->hop) * 2)
        cap <<= 1;
    p->fifo = calloc(cap, sizeof(float));
    p->fifo_mask = cap - 1;
    p->fifo_wr = p->win;
    if (p->debug) {
        p->times_cap = 1000000;
        p->times = malloc(p->times_cap * sizeof(double));
        p->times_wall = malloc(p->times_cap * sizeof(double));
    }
    if (!p->fft_time || !p->fft_freq || !p->inbuf || !p->olabuf || !p->hist ||
        !p->spec_in || !p->spec_out || !p->fifo || !p->window ||
        (p->debug && (!p->times || !p->times_wall)))
        goto fail;
    if (studio && init_studio_tables(p) < 0)
        goto fail;

    p->fwd = kiss_fftr_alloc(p->win, 0, NULL, NULL);
    p->inv = kiss_fftr_alloc(p->win, 1, NULL, NULL);
    if (!p->fwd || !p->inv)
        goto fail;

    if (p->native) {
        for (int i = 0; i < 2; i++) {
            if (dpdfnet_process(p->native, p->spec_in, p->state[p->cur], p->spec_out,
                                p->state[p->cur ^ 1]))
                goto fail;
            p->cur ^= 1;
        }
        memcpy(p->state[0], p->init_state, (size_t)p->state_len * sizeof(float));
        p->cur = 0;
        memset(p->spec_in, 0, (size_t)p->bins * 2 * sizeof(float));
        return p;
    }

    if (check(ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &p->meminfo),
              "meminfo"))
        goto fail;
    int64_t spec_shape[4] = {1, 1, p->bins, 2};
    int64_t state_shape[1] = {p->state_len};
    size_t spec_bytes = (size_t)p->bins * 2 * sizeof(float);
    size_t state_bytes = (size_t)p->state_len * sizeof(float);
    if (check(ort->CreateTensorWithDataAsOrtValue(p->meminfo, p->spec_in, spec_bytes,
                  spec_shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &p->v_spec_in), "spec in") ||
        check(ort->CreateTensorWithDataAsOrtValue(p->meminfo, p->spec_out, spec_bytes,
                  spec_shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &p->v_spec_out), "spec out") ||
        check(ort->CreateTensorWithDataAsOrtValue(p->meminfo, p->state[0], state_bytes,
                  state_shape, 1, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &p->v_state[0]), "state 0") ||
        check(ort->CreateTensorWithDataAsOrtValue(p->meminfo, p->state[1], state_bytes,
                  state_shape, 1, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &p->v_state[1]), "state 1"))
        goto fail;
    p->cur = 0;

    {
        p->init_state = malloc(state_bytes);
        if (!p->init_state)
            goto fail;
        memcpy(p->init_state, p->state[0], state_bytes);
        const char *in_names[2] = {p->name_spec_in, p->name_state_in};
        const char *out_names[2] = {p->name_spec_out, p->name_state_out};
        for (int i = 0; i < 2; i++) {
            const OrtValue *ins[2] = {p->v_spec_in, p->v_state[p->cur]};
            OrtValue *outs[2] = {p->v_spec_out, p->v_state[p->cur ^ 1]};
            int bad = check(ort->Run(p->session, NULL, in_names, ins, 2, out_names, 2, outs),
                            "warm-up");
            p->cur ^= 1;
            if (bad)
                goto fail;
        }
        memcpy(p->state[0], p->init_state, state_bytes);
        p->cur = 0;
    }
    memset(p->spec_in, 0, spec_bytes);
    return p;

fail:
    destroy(p);
    return NULL;
}

static LADSPA_Handle instantiate_bare(const LADSPA_Descriptor *d, unsigned long rate)
{
    (void)d;
    return instantiate_common(rate, 0);
}

static LADSPA_Handle instantiate_studio(const LADSPA_Descriptor *d, unsigned long rate)
{
    (void)d;
    return instantiate_common(rate, 1);
}

static void connect_port_bare(LADSPA_Handle h, unsigned long port, LADSPA_Data *loc)
{
    Plugin *p = h;
    switch (port) {
    case PORT_IN: p->in = loc; break;
    case PORT_OUT: p->out = loc; break;
    case PORT_ATTEN: p->atten = loc; break;
    case PORT_LATENCY: p->latency = loc; break;
    }
}

static void connect_port_studio(LADSPA_Handle h, unsigned long port, LADSPA_Data *loc)
{
    Plugin *p = h;
    switch (port) {
    case PORT_IN: p->in = loc; break;
    case PORT_OUT: p->out = loc; break;
    case PORT_ATTEN: p->atten = loc; break;
    case SPORT_TARGET_LUFS: p->target_lufs = loc; break;
    case SPORT_MAX_GAIN: p->max_gain = loc; break;
    case SPORT_STUDIO_EQ: p->studio_eq = loc; break;
    case SPORT_DYNAMICS: p->dynamics = loc; break;
    case SPORT_BYPASS: p->bypass_ctl = loc; break;
    case SPORT_LATENCY: p->latency = loc; break;
    }
}

static int run_model_step(Plugin *p, const float *spec_in, float *spec_out)
{
    if (p->native) {
        if (dpdfnet_process(p->native, spec_in, p->state[p->cur], spec_out,
                            p->state[p->cur ^ 1])) {
            if (p->logged++ < 5)
                fprintf(stderr, "dpdfnet_ladspa: native process failed\n");
            return -1;
        }
    } else {
        if (spec_in != p->spec_in)
            memcpy(p->spec_in, spec_in, (size_t)p->bins * 2 * sizeof(float));
        const char *in_names[2] = {p->name_spec_in, p->name_state_in};
        const char *out_names[2] = {p->name_spec_out, p->name_state_out};
        const OrtValue *ins[2] = {p->v_spec_in, p->v_state[p->cur]};
        OrtValue *outs[2] = {p->v_spec_out, p->v_state[p->cur ^ 1]};
        OrtStatus *st = ort->Run(p->session, NULL, in_names, ins, 2, out_names, 2, outs);
        if (st) {
            if (p->logged++ < 5)
                check(st, "Run");
            else
                ort->ReleaseStatus(st);
            return -1;
        }
        if (spec_out != p->spec_out)
            memcpy(spec_out, p->spec_out, (size_t)p->bins * 2 * sizeof(float));
    }
    p->cur ^= 1;
    return 0;
}

/* Fused STFT studio voice processing on p->spec_out (bins complex floats). */
static void studio_stft_process(Plugin *p, int do_eq, int do_dyn)
{
    const int bins = p->bins;
    float *sp = p->spec_out;

    if (do_dyn) {
        /* 1. Speech-relative soft downward expander (cleans room decay & gaps) */
        double sum_p = 0.0;
        for (int k = 0; k < bins; k++) {
            float re = sp[2 * k], im = sp[2 * k + 1];
            sum_p += (double)(re * re + im * im);
        }
        float e_db = 10.0f * log10f((float)(sum_p / (double)bins) + 1e-14f);
        if (e_db > p->exp_speech_db)
            p->exp_speech_db = 0.08f * e_db + 0.92f * p->exp_speech_db;
        else if (e_db > p->exp_speech_db - 18.0f)
            p->exp_speech_db = 0.004f * e_db + 0.996f * p->exp_speech_db;

        float thr = p->exp_speech_db - 17.5f;
        float g_tgt = 1.0f;
        if (e_db < thr) {
            /* 2.8:1 soft downward expansion down to -26 dB floor */
            float red_db = (thr - e_db) * (1.0f - 1.0f / 2.8f);
            if (red_db > 26.0f)
                red_db = 26.0f;
            g_tgt = powf(10.0f, -red_db / 20.0f);
        }
        float a_exp = g_tgt > p->exp_gain ? 0.92f : 0.33f;
        p->exp_gain += a_exp * (g_tgt - p->exp_gain);

        /* 2. Sibilant-ratio dynamic de-esser (4.5-10.5 kHz vs 300-3000 Hz) */
        float e_sib = 1e-12f, e_body = 1e-12f;
        for (int k = p->body_lo; k < p->body_hi; k++) {
            float re = sp[2 * k], im = sp[2 * k + 1];
            e_body += re * re + im * im;
        }
        for (int k = p->sib_lo; k < p->sib_hi; k++) {
            float re = sp[2 * k], im = sp[2 * k + 1];
            e_sib += re * re + im * im;
        }
        float ratio_db = 10.0f * log10f(e_sib / e_body);
        float excess = ratio_db + 11.0f;
        float de_tgt = 1.0f;
        if (excess > 0.0f) {
            float red = excess * 0.35f;
            if (red > 8.0f)
                red = 8.0f;
            de_tgt = powf(10.0f, -red / 20.0f);
        }
        float a_de = de_tgt < p->deess_gain ? 0.65f : 0.25f;
        p->deess_gain += a_de * (de_tgt - p->deess_gain);
    }

    /* 3. Apply combined gain: expander * de-esser bell * (studio EQ or 80 Hz HPF) */
    const float *eq = do_eq ? p->eq_studio : p->eq_hpf_only;
    const float g_exp = do_dyn ? p->exp_gain : 1.0f;
    const float de_amt = do_dyn ? (1.0f - p->deess_gain) : 0.0f;

    if (de_amt > 1e-4f) {
        const float *bell = p->sib_bell;
        for (int k = 0; k < bins; k++) {
            float g = g_exp * eq[k] * (1.0f - de_amt * bell[k]);
            sp[2 * k] *= g;
            sp[2 * k + 1] *= g;
        }
    } else {
        for (int k = 0; k < bins; k++) {
            float g = g_exp * eq[k];
            sp[2 * k] *= g;
            sp[2 * k + 1] *= g;
        }
    }
}

/* Fused time-domain studio dynamics on one synthesized hop (p->hop samples). */
static void studio_time_dynamics(Plugin *p, float *hop_buf, float target_lufs, float max_gain_db)
{
    const int hop = p->hop;

    /* 1. Speech-gated causal AGC */
    double ss = 0.0;
    for (int i = 0; i < hop; i++)
        ss += (double)hop_buf[i] * (double)hop_buf[i];
    float rms = sqrtf((float)(ss / (double)hop) + 1e-14f);
    float cur_db = 20.0f * log10f(rms * p->agc_gain_lin + 1e-12f);
    /* Active-frame RMS sits ~1 dB below K-weighted targetLufs so speech p95 lands at -19 dBFS */
    float target_rms_db = target_lufs - 1.0f;
    if (cur_db > -48.0f) {
        float err = target_rms_db - cur_db;
        float coeff = err > 0.0f ? 0.03f : 0.05f;
        p->agc_gain_db += coeff * err;
        if (p->agc_gain_db < -12.0f)
            p->agc_gain_db = -12.0f;
        if (p->agc_gain_db > max_gain_db)
            p->agc_gain_db = max_gain_db;
    }
    float g0 = p->agc_gain_lin;
    float g1 = powf(10.0f, p->agc_gain_db / 20.0f);
    float dg = (g1 - g0) / (float)hop;
    for (int i = 0; i < hop; i++)
        hop_buf[i] *= (g0 + dg * (float)i);
    p->agc_gain_lin = g1;

    /* 2. Gentle 1.5:1 soft-knee RMS studio compressor (-18 dB, 6 dB knee) */
    const float comp_thresh = -18.0f;
    const float comp_slope = 1.0f - 1.0f / 1.5f;
    for (int pos = 0; pos < hop; pos += COMP_SUBBLOCK) {
        int n = hop - pos < COMP_SUBBLOCK ? hop - pos : COMP_SUBBLOCK;
        float sub_ss = 0.0f;
        for (int i = 0; i < n; i++) {
            float v = hop_buf[pos + i];
            sub_ss += v * v;
        }
        float lvl = sqrtf(sub_ss / (float)n + 1e-14f);
        float a = lvl > p->comp_env ? p->comp_a_att : p->comp_a_rel;
        p->comp_env += a * (lvl - p->comp_env);
        float over = 20.0f * log10f(p->comp_env + 1e-12f) - comp_thresh;
        float gr_db = 0.0f;
        if (over >= 3.0f) {
            gr_db = over * comp_slope;
        } else if (over > -3.0f) {
            float xk = over + 3.0f;
            gr_db = comp_slope * (xk * xk) / 12.0f;
        }
        float cg0 = p->comp_gain;
        float cg1 = powf(10.0f, -gr_db / 20.0f);
        float dcg = (cg1 - cg0) / (float)n;
        for (int i = 0; i < n; i++)
            hop_buf[pos + i] *= (cg0 + dcg * (float)i);
        p->comp_gain = cg1;
    }

    /* 3. Smooth soft-knee peak limiter (-2.2 dBFS = 0.78) + hard +-0.89 (-1.01 dBFS) ceiling */
    const float lim = 0.78f;
    const float ceil_v = 0.89f;
    const float head = ceil_v - lim;
    for (int i = 0; i < hop; i++) {
        float v = hop_buf[i];
        float av = fabsf(v);
        if (av > lim) {
            float s = lim + head * tanhf((av - lim) / head);
            if (s > ceil_v)
                s = ceil_v;
            hop_buf[i] = v < 0.0f ? -s : s;
        }
    }
}

/* One model frame: p->inbuf holds win samples. Pushes hop samples to the FIFO.
 * Returns 0, or -1 when the model failed. */
static int run_frame(Plugin *p, float atten_lin, int allow_bypass,
                     int do_eq, int do_dyn, float target_lufs, float max_gain_db)
{
    double t0 = 0, w0 = 0;
    if (p->debug) {
        t0 = clock_ms(CLOCK_THREAD_CPUTIME_ID);
        w0 = clock_ms(CLOCK_MONOTONIC);
    }
    p->frames_total++;

    /* Measure input frame RMS and peak for adaptive silence detection */
    float in_ss = 0.0f, in_pk = 0.0f;
    for (int i = 0; i < p->win; i++) {
        float x = p->inbuf[i];
        float ax = fabsf(x);
        in_ss += x * x;
        if (ax > in_pk)
            in_pk = ax;
        p->fft_time[i] = x * p->window[i];
    }
    float in_rms = sqrtf(in_ss / (float)p->win + 1e-14f);

    /* Adaptive silence detection.
     * While running, DPDFNet itself tells us whether speech is present (see output
     * energy check below) and calibrates both the room's steady RMS floor and its
     * steady peak floor. While bypassed, wake immediately on any RMS rise (+8 dB)
     * or sharp transient peak (+9.5 dB over the room's own peak floor). */
    int input_wake = (in_rms > p->noise_floor_rms * 2.5f && in_rms > 6e-5f) ||
                     (in_pk > p->noise_floor_pk * 3.0f && in_pk > 3e-4f);
    if (!allow_bypass) {
        p->quiet_frames = 0;
    } else if (p->bypassed) {
        if (input_wake) {
            p->quiet_frames = 0;
        } else {
            /* Track slow room-tone drift while bypassed */
            p->noise_floor_rms = 0.98f * p->noise_floor_rms + 0.02f * in_rms;
            p->noise_floor_pk = 0.98f * p->noise_floor_pk + 0.02f * in_pk;
            if (p->noise_floor_rms < 1e-5f)
                p->noise_floor_rms = 1e-5f;
            if (p->noise_floor_pk < 4e-5f)
                p->noise_floor_pk = 4e-5f;
            p->quiet_frames++;
        }
    }

    int enter_bypass = allow_bypass && (p->quiet_frames > BYPASS_HANGOVER + BYPASS_FADE);

    /* Keep hist updated during active speech, transition, and every other deep-silence frame */
    if (!enter_bypass || p->quiet_frames <= BYPASS_HANGOVER + BYPASS_FADE + LOOKAHEAD + 2 ||
        (p->frame_no & 1) == 0) {
        kiss_fftr(p->fwd, p->fft_time, p->fft_freq);
        memcpy(p->spec_in, p->fft_freq, (size_t)p->bins * 2 * sizeof(float));
        memcpy(p->hist + (size_t)(p->frame_no % (LOOKAHEAD + 1)) * p->bins * 2, p->spec_in,
               (size_t)p->bins * 2 * sizeof(float));
    } else {
        memset(p->hist + (size_t)(p->frame_no % (LOOKAHEAD + 1)) * p->bins * 2, 0,
               (size_t)p->bins * 2 * sizeof(float));
    }

    if (enter_bypass) {
        p->bypassed = 1;
        p->frames_bypassed++;
        p->frame_no++;
        for (int i = 0; i < p->hop; i++)
            p->fifo[(p->fifo_wr++) & p->fifo_mask] = p->olabuf[i];
        memmove(p->olabuf, p->olabuf + p->hop, (size_t)(p->win - p->hop) * sizeof(float));
        memset(p->olabuf + (p->win - p->hop), 0, (size_t)p->hop * sizeof(float));
        memmove(p->inbuf, p->inbuf + p->hop, (size_t)(p->win - p->hop) * sizeof(float));
        p->incount -= p->hop;
        if (p->debug && p->ntimes < p->times_cap) {
            p->times[p->ntimes] = clock_ms(CLOCK_THREAD_CPUTIME_ID) - t0;
            p->times_wall[p->ntimes++] = clock_ms(CLOCK_MONOTONIC) - w0;
        }
        return 0;
    }

    /* Waking from bypass: reset model state and prime with buffered pre-roll spectra */
    if (p->bypassed) {
        p->bypassed = 0;
        p->wake_fade = 1;
        memcpy(p->state[p->cur], p->init_state, (size_t)p->state_len * sizeof(float));
        unsigned long back = p->frame_no >= BYPASS_PREROLL ? BYPASS_PREROLL : p->frame_no;
        for (unsigned long b = back; b >= 1; b--) {
            const float *prev =
                p->hist + (size_t)((p->frame_no - b) % (LOOKAHEAD + 1)) * p->bins * 2;
            if (run_model_step(p, prev, p->spec_out) < 0)
                return -1;
        }
        kiss_fftr(p->fwd, p->fft_time, p->fft_freq);
        memcpy(p->spec_in, p->fft_freq, (size_t)p->bins * 2 * sizeof(float));
        memcpy(p->hist + (size_t)(p->frame_no % (LOOKAHEAD + 1)) * p->bins * 2, p->spec_in,
               (size_t)p->bins * 2 * sizeof(float));
    }

    if (run_model_step(p, p->spec_in, p->spec_out) < 0)
        return -1;

    /* Guard against non-finite model output and measure denoised speech energy */
    double out_sp_p = 0.0;
    for (int i = 0; i < p->bins * 2; i++) {
        float v = p->spec_out[i];
        if (!isfinite(v)) {
            if (p->logged++ < 5)
                fprintf(stderr, "dpdfnet_ladspa: non-finite model output, state reset\n");
            memcpy(p->state[p->cur], p->init_state, (size_t)p->state_len * sizeof(float));
            memset(p->spec_out, 0, (size_t)p->bins * 2 * sizeof(float));
            out_sp_p = 0.0;
            break;
        }
        out_sp_p += (double)v * (double)v;
    }
    /* Output-guided silence tracker: Parseval RMS of denoised output.
     * When DPDFNet itself outputs < -70 dBFS (3.2e-4) AND input isn't spiking above
     * the calibrated room noise floor, count as quiet room tone and update the floor. */
    float out_rms = sqrtf((float)(out_sp_p / ((double)p->win * (double)p->win * 0.5)) + 1e-18f);
    if (allow_bypass) {
        if (out_rms < 3.2e-4f && !input_wake) {
            p->quiet_frames++;
            if (p->frame_no < 10) {
                p->noise_floor_rms = in_rms;
                p->noise_floor_pk = in_pk;
            } else {
                p->noise_floor_rms = 0.92f * p->noise_floor_rms + 0.08f * in_rms;
                p->noise_floor_pk = 0.92f * p->noise_floor_pk + 0.08f * in_pk;
            }
            if (p->noise_floor_rms < 1e-5f)
                p->noise_floor_rms = 1e-5f;
            if (p->noise_floor_pk < 4e-5f)
                p->noise_floor_pk = 4e-5f;
        } else if (out_rms >= 3.2e-4f) {
            p->quiet_frames = 0;
        } else {
            /* Input spike that DPDFNet completely suppressed (e.g., keystroke or loud fan):
             * stay awake while the spike lasts, and let the floor adapt gently. */
            p->quiet_frames = 0;
            p->noise_floor_rms = 0.98f * p->noise_floor_rms + 0.02f * in_rms;
            p->noise_floor_pk = 0.98f * p->noise_floor_pk + 0.02f * in_pk;
        }
    }

    if (atten_lin > 0.0f && p->frame_no >= LOOKAHEAD) {
        const float *noisy =
            p->hist + (size_t)((p->frame_no - LOOKAHEAD) % (LOOKAHEAD + 1)) * p->bins * 2;
        for (int i = 0; i < p->bins * 2; i++)
            p->spec_out[i] = atten_lin * noisy[i] + (1.0f - atten_lin) * p->spec_out[i];
    }

    /* Smooth fade-out right before entering bypass */
    if (allow_bypass && p->quiet_frames > BYPASS_HANGOVER) {
        int step = p->quiet_frames - BYPASS_HANGOVER;
        float fade = 1.0f - (float)step / (float)(BYPASS_FADE + 1);
        if (fade < 0.0f)
            fade = 0.0f;
        for (int i = 0; i < p->bins * 2; i++)
            p->spec_out[i] *= fade;
    } else if (p->wake_fade) {
        p->wake_fade = 0;
    }

    /* Fused STFT studio voice processing (zero extra FFT, zero extra latency!) */
    if (p->studio)
        studio_stft_process(p, do_eq, do_dyn);

    p->frame_no++;

    memcpy(p->fft_freq, p->spec_out, (size_t)p->bins * 2 * sizeof(float));
    kiss_fftri(p->inv, p->fft_freq, p->fft_time);
    const float norm = 1.0f / (float)p->win;
    for (int i = 0; i < p->win; i++)
        p->olabuf[i] += p->fft_time[i] * norm * p->window[i];

    /* Fused time-domain studio dynamics on the finalized hop */
    if (p->studio && do_dyn)
        studio_time_dynamics(p, p->olabuf, target_lufs, max_gain_db);

    for (int i = 0; i < p->hop; i++)
        p->fifo[(p->fifo_wr++) & p->fifo_mask] = p->olabuf[i];
    memmove(p->olabuf, p->olabuf + p->hop, (size_t)(p->win - p->hop) * sizeof(float));
    memset(p->olabuf + (p->win - p->hop), 0, (size_t)p->hop * sizeof(float));
    memmove(p->inbuf, p->inbuf + p->hop, (size_t)(p->win - p->hop) * sizeof(float));
    p->incount -= p->hop;

    if (p->debug && p->ntimes < p->times_cap) {
        p->times[p->ntimes] = clock_ms(CLOCK_THREAD_CPUTIME_ID) - t0;
        p->times_wall[p->ntimes++] = clock_ms(CLOCK_MONOTONIC) - w0;
    }
    return 0;
}

static void reset_stream(Plugin *p)
{
    memset(p->olabuf, 0, (size_t)p->win * sizeof(float));
    p->incount = 0;
    p->fifo_rd = p->fifo_wr;
    for (int i = 0; i < p->win; i++)
        p->fifo[(p->fifo_wr++) & p->fifo_mask] = 0.0f;
}

static void run(LADSPA_Handle h, unsigned long n)
{
    Plugin *p = h;
#if defined(__SSE__)
    unsigned int csr = _mm_getcsr();
    _mm_setcsr(csr | 0x8040);
#endif
    if (p->latency)
        *p->latency = (float)(p->win + LOOKAHEAD * p->hop);
    float atten_lin = 0.0f;
    if (p->atten) {
        float db = *p->atten;
        db = db < 0.0f ? 0.0f : db > 100.0f ? 100.0f : db;
        atten_lin = powf(10.0f, -db / 20.0f);
    }

    int allow_bypass = p->bypass_env >= 0
                           ? p->bypass_env
                           : (p->studio && p->bypass_ctl ? (*p->bypass_ctl >= 0.5f) : 1);
    int do_eq = p->studio && (!p->studio_eq || *p->studio_eq >= 0.5f);
    int do_dyn = p->studio && (!p->dynamics || *p->dynamics >= 0.5f);
    float target_lufs = (p->studio && p->target_lufs) ? *p->target_lufs : -23.0f;
    float max_gain_db = (p->studio && p->max_gain) ? *p->max_gain : 24.0f;

    unsigned long done = 0;
    while (done < n) {
        unsigned long c = n - done < CHUNK ? n - done : CHUNK;
        int failed = 0;
        for (unsigned long i = 0; i < c && !failed; i++) {
            float x = p->in[done + i];
            p->inbuf[p->incount++] = isfinite(x) ? x : 0.0f;
            if (p->incount == p->win &&
                run_frame(p, atten_lin, allow_bypass, do_eq, do_dyn, target_lufs, max_gain_db) < 0)
                failed = 1;
        }
        if (failed) {
            for (unsigned long k = 0; k < c; k++)
                p->out[done + k] = p->in[done + k];
            reset_stream(p);
        } else {
            for (unsigned long i = 0; i < c; i++)
                p->out[done + i] = p->fifo_rd == p->fifo_wr
                                       ? 0.0f
                                       : p->fifo[(p->fifo_rd++) & p->fifo_mask];
        }
        done += c;
    }
#if defined(__SSE__)
    _mm_setcsr(csr);
#endif
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void report(const char *what, double *v, unsigned long n, double budget)
{
    qsort(v, n, sizeof(double), cmp_double);
    double sum = 0;
    for (unsigned long i = 0; i < n; i++)
        sum += v[i];
    fprintf(stderr,
            "dpdfnet_ladspa: %s per frame (ms): mean %.2f p50 %.2f p95 %.2f p99 %.2f max %.2f"
            " (budget %.1f)\n",
            what, sum / n, v[n / 2], v[n * 95 / 100], v[n * 99 / 100], v[n - 1], budget);
}

static void cleanup(LADSPA_Handle h)
{
    Plugin *p = h;
    if (p->debug && p->ntimes) {
        double budget = 1e3 * p->hop / p->rate;
        fprintf(stderr, "dpdfnet_ladspa: %lu frames (%lu bypassed, %.1f%%)\n", p->ntimes,
                p->frames_bypassed,
                p->frames_total ? 100.0 * (double)p->frames_bypassed / (double)p->frames_total : 0.0);
        report("CPU time ", p->times, p->ntimes, budget);
        report("wall time", p->times_wall, p->ntimes, budget);
    }
    destroy(p);
}

/* Descriptor 0: bare dpdfnet_mono */
static const char *port_names_bare[] = {"Input", "Output", "Attenuation limit (dB)", "latency"};
static const LADSPA_PortDescriptor port_desc_bare[] = {
    LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_OUTPUT | LADSPA_PORT_CONTROL,
};
static const LADSPA_PortRangeHint port_hints_bare[] = {
    {0, 0, 0},
    {0, 0, 0},
    {LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_DEFAULT_MAXIMUM, 0, 100},
    {LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_INTEGER, 0, 65536},
};

static const LADSPA_Descriptor descriptor_bare = {
    .UniqueID = 4770001,
    .Label = "dpdfnet_mono",
    .Properties = 0,
    .Name = "DPDFNet speech enhancer (mono)",
    .Maker = "meros/studiomic",
    .Copyright = "MIT; DPDFNet model weights are Apache-2.0 (Ceva)",
    .PortCount = 4,
    .PortDescriptors = port_desc_bare,
    .PortNames = port_names_bare,
    .PortRangeHints = port_hints_bare,
    .instantiate = instantiate_bare,
    .connect_port = connect_port_bare,
    .run = run,
    .cleanup = cleanup,
};

/* Descriptor 1: fused studiomic_voice */
static const char *port_names_studio[] = {
    "Input",
    "Output",
    "Attenuation limit (dB)",
    "Target loudness (LUFS)",
    "Max gain (dB)",
    "Studio EQ",
    "Dynamics",
    "Silence bypass",
    "latency",
};
static const LADSPA_PortDescriptor port_desc_studio[] = {
    LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_OUTPUT | LADSPA_PORT_CONTROL,
};
static const LADSPA_PortRangeHint port_hints_studio[] = {
    {0, 0, 0},
    {0, 0, 0},
    {LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_DEFAULT_MAXIMUM, 0, 100},
    {LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_DEFAULT_MIDDLE, -60, 0},
    {LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_DEFAULT_MIDDLE, 0, 60},
    {LADSPA_HINT_TOGGLED | LADSPA_HINT_DEFAULT_1, 0, 1},
    {LADSPA_HINT_TOGGLED | LADSPA_HINT_DEFAULT_1, 0, 1},
    {LADSPA_HINT_TOGGLED | LADSPA_HINT_DEFAULT_1, 0, 1},
    {LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_INTEGER, 0, 65536},
};

static const LADSPA_Descriptor descriptor_studio = {
    .UniqueID = 4770002,
    .Label = "studiomic_voice",
    .Properties = 0,
    .Name = "Studiomic fused neural + studio voice processor (mono)",
    .Maker = "meros/studiomic",
    .Copyright = "MIT; DPDFNet model weights are Apache-2.0 (Ceva)",
    .PortCount = 9,
    .PortDescriptors = port_desc_studio,
    .PortNames = port_names_studio,
    .PortRangeHints = port_hints_studio,
    .instantiate = instantiate_studio,
    .connect_port = connect_port_studio,
    .run = run,
    .cleanup = cleanup,
};

const LADSPA_Descriptor *ladspa_descriptor(unsigned long index)
{
    if (index == 0)
        return &descriptor_bare;
    if (index == 1)
        return &descriptor_studio;
    return NULL;
}
