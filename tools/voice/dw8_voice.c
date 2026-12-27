// SPDX-License-Identifier: MIT
// Sound conversion for the Steam voice pack (tools/voice): Ogg Vorbis (stb_vorbis) and MS ADPCM
// to ATRAC9, mono, 48 kHz. The ATRAC9 encoder is the inverse of LibAtrac9's decoder (Alex Barney, MIT),
// whose tables and bit allocation it uses, so that both sides always agree.
#include "unpack.c"
#include "imdct.c"
#include "bit_allocation.h"
#include "decinit.h"
#include "decoder.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_STDIO
#include "stb_vorbis.c"
#undef L
#undef C
#undef R
#define API __declspec(dllexport)
enum { N = 256, UNITS = 30 };

// ---- Bits
typedef struct { uint8_t *buf; int pos; } Bits;
static void put(Bits *b, unsigned v, int n) {
    while (n--) { if (v >> n & 1) b->buf[b->pos >> 3] |= 0x80 >> (b->pos & 7); b->pos++; }
}

// ---- Scale factors: every coding mode the decoder reads for a first channel, the shortest wins
static int huff_bits(const HuffmanCodebook *h, int v) { int n = h->Bits[v]; return n ? n : 1000; }
static int code_sf(Bits *b, const int *sf, int units, const int *prev, int prev_units, int first) {
    int best = 1 << 30, mode = 1, a = 0, c = 0, w = 0, lo = 31, hi = 0, v[UNITS];
    for (int i = 0; i < units; i++) lo = Min(lo, sf[i]), hi = Max(hi, sf[i]);
    for (int n = 2; n <= 5; n++) {  // 1: fixed length
        int base = n < 5 ? lo : 0, cost = 2 + 2 + (n < 5 ? 5 : 0) + n * units;
        if (hi - base < 1 << n && cost < best) best = cost, mode = 1, a = n, c = base;
    }
    for (int k = 0; k < 8; k++) {  // 0: differences on one of eight curves
        int min = 99, max = -99;
        for (int i = 0; i < units; i++) v[i] = sf[i] + ScaleFactorWeights[k][i], min = Min(min, v[i]), max = Max(max, v[i]);
        if (min > 31) min = 31;
        for (int n = 3; n <= 6; n++) if (max - min < 1 << n) {
            const HuffmanCodebook *h = &HuffmanScaleFactorsUnsigned[n];
            int cost = 2 + 3 + 5 + 2 + n;
            for (int i = 1; i < units; i++) cost += huff_bits(h, (v[i] - v[i - 1]) & (h->ValueMax - 1));
            if (cost < best) best = cost, mode = 0, a = n, c = min, w = k;
        }
    }
    int same = Min(units, prev_units), rest = 5 * (units - same);
    if (!first && same > 0) {
        for (int n = 2; n <= 5; n++) {  // 2: distance to the frame before
            const HuffmanCodebook *h = &HuffmanScaleFactorsSigned[n];
            int cost = 2 + 2 + rest, ok = 1;
            for (int i = 0; i < same && ok; i++) {
                int d = sf[i] - prev[i];
                if (n < 5 ? d < -(1 << (n - 1)) || d >= 1 << (n - 1) : 0) ok = 0;
                else cost += huff_bits(h, d & ((1 << n) - 1));
            }
            if (ok && cost < best) best = cost, mode = 2, a = n;
        }
        int min = 99, max = -99;
        for (int i = 0; i < same; i++) v[i] = sf[i] - prev[i], min = Min(min, v[i]), max = Max(max, v[i]);
        if (min > 15) min = 15;
        if (min >= -16) for (int n = 1; n <= 4; n++) if (max - min < 1 << n) {  // 3: differences on the frame before
            const HuffmanCodebook *h = &HuffmanScaleFactorsUnsigned[n];
            int cost = 2 + 5 + 2 + n + rest;
            for (int i = 1; i < same; i++) cost += huff_bits(h, (v[i] - v[i - 1]) & (h->ValueMax - 1));
            if (cost < best) best = cost, mode = 3, a = n, c = min;
        }
    }
    if (!b) return best;
    put(b, mode, 2);
    if (mode == 1) {
        put(b, a - 2, 2); if (a < 5) put(b, c, 5);
        for (int i = 0; i < units; i++) put(b, sf[i] - c, a);
    } else if (mode == 0) {
        const HuffmanCodebook *h = &HuffmanScaleFactorsUnsigned[a];
        for (int i = 0; i < units; i++) v[i] = sf[i] + ScaleFactorWeights[w][i] - c;
        put(b, w, 3); put(b, c, 5); put(b, a - 3, 2); put(b, v[0], a);
        for (int i = 1; i < units; i++) { int d = (v[i] - v[i - 1]) & (h->ValueMax - 1); put(b, h->Codes[d], h->Bits[d]); }
    } else if (mode == 2) {
        const HuffmanCodebook *h = &HuffmanScaleFactorsSigned[a];
        put(b, a - 2, 2);
        for (int i = 0; i < same; i++) { int d = (sf[i] - prev[i]) & ((1 << a) - 1); put(b, h->Codes[d], h->Bits[d]); }
    } else {
        const HuffmanCodebook *h = &HuffmanScaleFactorsUnsigned[a];
        for (int i = 0; i < same; i++) v[i] = sf[i] - prev[i] - c;
        put(b, c + 16, 5); put(b, a - 1, 2); put(b, v[0], a);
        for (int i = 1; i < same; i++) { int d = (v[i] - v[i - 1]) & (h->ValueMax - 1); put(b, h->Codes[d], h->Bits[d]); }
    }
    if (mode >= 2) for (int i = same; i < units; i++) put(b, sf[i], 5);
    return best;
}

// ---- One frame
typedef struct {
    Atrac9Handle at9;
    double x[N], thr[UNITS];  // spectrum, allowed noise per coefficient (energy)
    int prev[31], prev_units, bands, last_bands;
    int cost_unit[2][UNITS][32];  // bits of a unit per codebook set and precision, -1 unknown
} Enc;

static int quant(double v, double inv, int max) { int q = (int)lrint(v * inv); return q > max ? max : q < -max ? -max : q; }

static int unit_values(Enc *e, Channel *c, int u, int p, int fine, int *q, int *f) {
    double s = 1.0 / SpectrumScale[c->ScaleFactors[u]];
    int n = QuantUnitToCoeffCount[u], o = QuantUnitToCoeffIndex[u], max = (1 << p) - 1;
    for (int i = 0; i < n; i++) {
        double v = e->x[o + i] * s;
        q[i] = quant(v, QuantizerInverseStepSize[p], max);
        if (f) f[i] = fine ? quant(v - q[i] * QuantizerStepSize[p], 1.0 / QuantizerFineStepSize[fine], (1 << fine) - 1) : 0;
    }
    return n;
}
static int unit_spectrum(Enc *e, Channel *c, Bits *b, int u, int p) {  // bits of the coarse values
    int q[16], n = unit_values(e, c, u, p, 0, q, NULL), bits = p + 1;
    if (bits > 7) { if (b) for (int i = 0; i < n; i++) put(b, q[i] & ((1 << bits) - 1), bits); return n * bits; }
    const HuffmanCodebook *h = &HuffmanSpectrum[c->CodebookSet[u]][bits][QuantUnitToCodebookIndex[u]];
    int sum = 0, mask = (1 << h->ValueBits) - 1;
    for (int i = 0; i < n; i += h->ValueCount) {
        int v = 0;
        for (int k = h->ValueCount - 1; k >= 0; k--) v = v << h->ValueBits | (q[i + k] & mask);
        if (!h->Bits[v]) v ^= 1;  // no code for silence in some books: the smallest value instead
        if (b) put(b, h->Codes[v], h->Bits[v]);
        sum += huff_bits(h, v);
    }
    return sum;
}

static void allocate(Block *k, Channel *c, int mode, int su, int sv, int eu, int ev, int boundary) {
    k->GradientMode = mode; k->GradientStartUnit = su; k->GradientStartValue = sv;
    k->GradientEndUnit = eu; k->GradientEndValue = ev; k->GradientBoundary = boundary;
    CreateGradient(k); CalculatePrecisions(c);
}
static int total_bits(Enc *e, Channel *c, int units, int limit) {
    int sum = 0;
    for (int u = 0; u < units && sum <= limit; u++) {
        int p = c->Precisions[u], *cost = &e->cost_unit[0][u][p];
        if (*cost < 0) *cost = unit_spectrum(e, c, NULL, u, p);
        sum += *cost + (c->PrecisionsFine[u] ? (c->PrecisionsFine[u] + 1) * QuantUnitToCoeffCount[u] : 0);
    }
    return sum;
}
// How audible the rounding noise is: noise over the allowed noise, soft per unit, wider units count more.
static double badness(Enc *e, Channel *c, int units) {
    double sum = 0;
    for (int u = 0; u < units; u++) {
        double st = SpectrumScale[c->ScaleFactors[u]] * (c->PrecisionsFine[u] ? QuantizerFineStepSize[c->PrecisionsFine[u]] : QuantizerStepSize[c->Precisions[u]]);
        double r = st * st / 12 / e->thr[u];
        sum += (u < 8 ? 0.5 : u < 20 ? 1.0 : 0.8) * pow(r, 0.6);
    }
    return sum;
}

static void use_bands(Enc *e, Block *k, Channel *c, int bands, const int *sf) {
    int units = BandToQuantUnitCount[bands];
    k->BandCount = bands; k->QuantizationUnitCount = k->ExtensionUnit = c->CodedQuantUnits = units;
    memset(c->ScaleFactors, 0, sizeof c->ScaleFactors); memcpy(c->ScaleFactors, sf, units * sizeof *sf);
    CalculateMask(c); CalculateSpectrumCodebookIndex(c); memset(e->cost_unit, -1, sizeof e->cost_unit);
}
static void encode_frame(Enc *e, Bits *b, int first, int limit_bytes) {
    Block *k = &e->at9.Frame.Blocks[0]; Channel *c = &k->Channels[0];
    int units = BandToQuantUnitCount[e->bands], start = b->pos, limit = limit_bytes * 8, sf[31] = {0};
    k->FirstInSuperframe = first;
    double en[UNITS];
    for (int u = 0; u < units; u++) {
        double peak = 0; en[u] = 0; int n = QuantUnitToCoeffCount[u], o = QuantUnitToCoeffIndex[u], s = 0;
        for (int i = 0; i < n; i++) { double a = fabs(e->x[o + i]); peak = a > peak ? a : peak; en[u] += a * a; }
        en[u] /= n; while (s < 31 && SpectrumScale[s] < peak) s++;
        sf[u] = s;
    }
    // Allowed noise: the energy around a unit, falling off fast to lower and slower to higher pitches, and a floor.
    for (int u = 0; u < units; u++) {
        double t = 0;
        for (int j = 0; j < units; j++) {
            double d = u - j, fall = d >= 0 ? pow(10, -0.9 * d) : pow(10, 1.8 * d);
            t += en[j] * fall;
        }
        double quiet = u < 2 ? 40 : u < 20 ? 0.6 : 0.6 * pow(10, 0.13 * (u - 20));
        e->thr[u] = t * (u < 8 ? 0.004 : u < 16 ? 0.008 : 0.02) + quiet;
    }
    double best = 1e300; int pick[7] = {-1};
    // Like Sony's own voice files: 14 bands (15 kHz), curve 2 from unit 20..23 on; fewer bands only where a
    // sudden loud frame does not fit.
    for (int bands = e->bands; bands >= 4; bands--) {
    if (pick[0] >= 0) break;
    units = BandToQuantUnitCount[bands];
    use_bands(e, k, c, bands, sf);
    int keep = !first && bands == e->last_bands, head = 2 + (keep ? 0 : 5) + 1 + code_sf(NULL, sf, units, e->prev, e->prev_units, first);
    const int mode = 2, room = limit - head - 16;
    {
        for (int su = 20; su <= 23; su++) {
            // the lowest start value (finest) that fits
            int lo = 0, hi = 32;
            while (lo < hi) {
                int mid = (lo + hi) / 2;
                if (mid < 32) allocate(k, c, mode, su, mid, 31, 31, 0);
                if (mid == 32 || total_bits(e, c, units, room) <= room) hi = mid; else lo = mid + 1;
            }
            if (lo > 31) continue;
            int sv = lo, ev = 31, end = 31, bl = 0, bh = Min(15, units);
            while (bl < bh) {  // one more bit for the first units as far as it fits
                int mid = (bl + bh + 1) / 2; allocate(k, c, mode, su, sv, end, ev, mid);
                if (total_bits(e, c, units, room) <= room) bl = mid; else bh = mid - 1;
            }
            allocate(k, c, mode, su, sv, end, ev, bl);
            double bad = badness(e, c, units);
            if (bad < best) { best = bad; int t[7] = {mode, su, sv, end, ev, bl, bands}; memcpy(pick, t, sizeof t); }
        }
    }
    }
    if (pick[0] < 0) abort();
    units = BandToQuantUnitCount[pick[6]]; use_bands(e, k, c, pick[6], sf);
    int keep = !first && pick[6] == e->last_bands; e->last_bands = pick[6];
    allocate(k, c, pick[0], pick[1], pick[2], pick[3], pick[4], pick[5]);
    put(b, !first, 1); put(b, keep, 1);
    if (!keep) { put(b, pick[6] - 3, 4); put(b, 0, 1); }
    put(b, pick[0], 2);
    put(b, pick[1], 5); put(b, pick[2], 5);
    put(b, pick[5], 4);
    put(b, 0, 1);
    code_sf(b, c->ScaleFactors, units, e->prev, e->prev_units, first);
    for (int u = 0; u < units; u++) unit_spectrum(e, c, b, u, c->Precisions[u]);
    for (int u = 0; u < units; u++) if (c->PrecisionsFine[u]) {
        int q[16], f[16], n = unit_values(e, c, u, c->Precisions[u], c->PrecisionsFine[u], q, f), w = c->PrecisionsFine[u] + 1;
        for (int i = 0; i < n; i++) put(b, f[i] & ((1 << w) - 1), w);
    }
    b->pos = (b->pos + 7) & ~7;
    if (b->pos - start > limit) abort();  // cannot happen: the choice above counted the same bits
    memcpy(e->prev, c->ScaleFactors, sizeof e->prev); e->prev_units = units;
}

static void spectrum(Mdct *m, const float *x0, const float *x1, double *out) {
    const double *w = MdctWindow[2]; double d[N]; const int h = N / 2;
    for (int i = 0; i < h; i++) {
        d[i + h] = w[i] * x0[i] - w[N - 1 - i] * x0[N - 1 - i];
        d[h - 1 - i] = -w[N - 1 - i] * x1[i] - w[i] * x1[N - 1 - i];
    }
    Dct4(m, d, out);
    for (int i = 0; i < N; i++) out[i] *= 2.0 / N;
}

static const uint8_t *cfg_of(uint32_t v, uint8_t *c) { for (int i = 0; i < 4; i++) c[i] = (uint8_t)(v >> (24 - 8 * i)); return c; }
API int voice_init(void) { uint8_t c[4]; Atrac9Handle *h = calloc(1, sizeof *h); int r = InitDecoder(h, (uint8_t *)cfg_of(0xfe7005f0, c), 16); free(h); return r; }

// Mono float samples (16-bit range) to ATRAC9 superframes. The first 256 samples a decoder gives are lead-in.
API int at9_encode(const float *pcm, int count, uint32_t config, int bands, uint8_t *out, int room) {
    Enc *e = calloc(1, sizeof *e); uint8_t cfg[4];
    // InitDecoder rebuilds shared tables with the same values; voice_init() must have run once before threads start
    if (InitDecoder(&e->at9, (uint8_t *)cfg_of(config, cfg), 16) || e->at9.Config.ChannelCount != 1 || e->at9.Config.FrameSamples != N) { free(e); return -1; }
    int per = e->at9.Config.FramesPerSuperframe, size = e->at9.Config.SuperframeBytes;
    int supers = (count + N + per * N - 1) / (per * N);
    if (supers * size > room) { free(e); return -2; }
    memset(out, 0, (size_t)supers * size); e->bands = bands;
    float blocks[2][N];
    for (int s = 0; s < supers; s++) {
        Bits b = {out + (size_t)s * size, 0};
        for (int f = 0; f < per; f++) {
            for (int j = 0; j < 2; j++) for (int i = 0; i < N; i++) {
                int at = (s * per + f + j - 1) * N + i; blocks[j][i] = at >= 0 && at < count ? pcm[at] : 0;
            }
            spectrum(&e->at9.Frame.Blocks[0].Channels[0].Mdct, blocks[0], blocks[1], e->x);
            int left = size - b.pos / 8;
            encode_frame(e, &b, f == 0, left / (per - f));
        }
    }
    free(e); return supers * size;
}
API int at9_decode(const uint8_t *in, int bytes, uint32_t config, int16_t *out, int room) {
    Atrac9Handle *h = calloc(1, sizeof *h); uint8_t cfg[4]; int n = 0;
    if (InitDecoder(h, (uint8_t *)cfg_of(config, cfg), 16)) { free(h); return -1; }
    int per = h->Config.FramesPerSuperframe, size = h->Config.SuperframeBytes, sm = h->Config.FrameSamples * h->Config.ChannelCount;
    uint8_t *pad = calloc(1, size + 16);
    for (int s = 0; s + size <= bytes && n + per * sm <= room; s += size) {
        int at = 0, used; memcpy(pad, in + s, size);
        for (int f = 0; f < per; f++) { int r = Decode(h, pad + at, (uint8_t *)(out + n), &used); if (r) { free(pad); free(h); return -1000 - r; } at += used; n += sm; }
        if (at > size) { free(pad); free(h); return -2; }
    }
    free(pad); free(h); return n;
}
API int ogg_decode(const uint8_t *in, int bytes, int *channels, int *rate, int16_t **out) { return stb_vorbis_decode_memory(in, bytes, channels, rate, out); }
API void voice_free(void *p) { free(p); }

// MS ADPCM, mono, blocks of `block` bytes
API int adpcm_decode(const uint8_t *in, int bytes, int block, int16_t *out) {
    static const int step[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
    static const int c1[7] = {256, 512, 0, 192, 240, 460, 392}, c2[7] = {0, -256, 0, 64, 0, -208, -232};
    int n = 0;
    for (int o = 0; o + block <= bytes; o += block) {
        const uint8_t *p = in + o; int k = p[0]; if (k > 6) return -1;
        int d = (int16_t)(p[1] | p[2] << 8), s1 = (int16_t)(p[3] | p[4] << 8), s2 = (int16_t)(p[5] | p[6] << 8);
        out[n++] = (int16_t)s2; out[n++] = (int16_t)s1;
        for (int i = 14; i < block * 2; i++) {
            int q = i & 1 ? p[i / 2] & 15 : p[i / 2] >> 4, sq = q > 7 ? q - 16 : q;
            int v = (s1 * c1[k] + s2 * c2[k]) / 256 + sq * d;
            v = Clamp16(v); out[n++] = (int16_t)v; s2 = s1; s1 = v;
            d = step[q] * d / 256; if (d < 16) d = 16;
        }
    }
    return n;
}

static float dot(const float *h, const float *x) {
    #pragma clang fp reassociate(on) contract(fast)
    float s = 0; for (int j = 0; j < 48; j++) s += h[j] * x[j]; return s;
}
// Windowed sinc to 48 kHz. The filter is tabulated: every phase that occurs where there are few (44100 -> 160), else 2048 phases with interpolation.
#define HALF 24
static void taps(float *h, double frac, double cut) {
    double v[2 * HALF], sum = 0;
    for (int j = 0; j < 2 * HALF; j++) {
        double t = frac - (j - HALF + 1), a = M_PI * t * cut, w = 0.5 + 0.5 * cos(M_PI * t / (HALF + 0.5));
        sum += v[j] = (fabs(a) < 1e-9 ? 1 : sin(a) / a) * w;
    }
    for (int j = 0; j < 2 * HALF; j++) h[j] = (float)(v[j] / sum);
}
API int resample48(const int16_t *in, int count, double rate, float *out, int room) {
    int n = (int)floor(count * 48000.0 / rate + 0.5), r = (int)rate; if (n > room || r != rate || r < 1000 || r > 192000) return -1;
    if (r == 48000) { for (int i = 0; i < n; i++) out[i] = in[i]; return n; }
    double cut = r < 48000 ? 0.97 : 0.97 * 48000 / r; int a = r, b = 48000; while (b) { int t = a % b; a = b; b = t; }
    int den = 48000 / a, exact = den <= 2048, phases = exact ? den : 2048;
    float *tab = malloc((phases + 1) * 2 * HALF * sizeof(float)), *buf = calloc(count + 4 * HALF, sizeof(float));
    for (int p = 0; p <= phases; p++) taps(tab + p * 2 * HALF, (double)p / phases, cut);
    for (int i = 0; i < count; i++) buf[i + 2 * HALF] = in[i];
    for (int i = 0; i < n; i++) {
        long long at = (long long)i * r; int c = (int)(at / 48000), f = (int)(at % 48000); const float *x = buf + 2 * HALF + c - HALF + 1; float s = 0;
        if (c >= count + HALF) { out[i] = 0; continue; }
        if (exact) {
            const float *h = tab + (size_t)(f / a) * 2 * HALF;
            s = dot(h, x);
        } else {
            double q = f * 2048.0 / 48000; int p = (int)q; float w = (float)(q - p); const float *h = tab + (size_t)p * 2 * HALF;
            s = dot(h, x) * (1 - w) + dot(h + 2 * HALF, x) * w;
        }
        out[i] = s;
    }
    free(tab); free(buf); return n;
}

// For checks: what each frame of a stream uses. 8 ints a frame: bands, extension band, gradient mode, boundary, extension mode, bytes, start value, first unit
API int at9_frames(const uint8_t *in, int bytes, uint32_t config, int *out, int frames) {
    Atrac9Handle *h = calloc(1, sizeof *h); uint8_t cfg[4]; int n = 0; int16_t pcm[N * 2];
    if (InitDecoder(h, (uint8_t *)cfg_of(config, cfg), 16)) { free(h); return -1; }
    int per = h->Config.FramesPerSuperframe, size = h->Config.SuperframeBytes;
    for (int s = 0; s + size + 8 <= bytes; s += size) for (int f = 0, at = 0; f < per && n < frames; f++) {
        int used; if (Decode(h, in + s + at, (uint8_t *)pcm, &used)) { free(h); return -2; }
        Block *k = &h->Frame.Blocks[0]; int v[8] = {k->BandCount, k->BandExtensionEnabled ? k->ExtensionBand : 0, k->GradientMode, k->GradientBoundary, k->HasExtensionData ? k->Channels[0].BexMode : -1, used, k->GradientStartValue, k->GradientStartUnit};
        memcpy(out + 8 * n++, v, sizeof v); at += used;
    }
    free(h); return n;
}
