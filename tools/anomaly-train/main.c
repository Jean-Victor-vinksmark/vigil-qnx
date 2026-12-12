/*
 * anomaly-train — trains anomaly v2 (#32) and writes src/anomaly/model.h.
 *
 *   make model            # = build/host/anomaly-train src/anomaly/model.h
 *
 * 1. Data: synthetic ECG recordings through the real pipeline
 *    (synth.h -> rpeak.h -> rules.h), harder than the unit tests on purpose:
 *    heart rate 45-150 bpm, noise 5-80 uV, sinus rhythm with 1-7 % RR
 *    variability and up to 10 % ectopic beats, AFib with an RR spread from
 *    +/-20 % (mildly irregular) to +/-45 %. One sample = the features of
 *    rules.h on a full 32-RR window, every 8 beats.
 * 2. Model: logistic regression on the same features as v1 (nRMSSD, CV,
 *    pNN50), standardised, full-batch gradient descent, small L2.
 * 3. Threshold: a monitor must not cry wolf, so the decision threshold is
 *    the lowest one that keeps at least the specificity of v1 on the
 *    training windows (same false-alarm budget), not 0.5.
 * 4. Evaluation on recordings never seen in training (other seeds):
 *    v1 (af_score >= 0.70) against v2 (probability >= threshold).
 *
 * Plain C, no library: the output is a header of constants, so the target
 * gains no runtime dependency.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vigil/protocol.h"
#include "../../src/anomaly/rpeak.h"
#include "../../src/anomaly/rules.h"
#include "../../src/anomaly/synth.h"

#define NF        3
#define REC_S     90.0
#define WIN_EVERY 8

typedef struct { double x[NF]; double v1; int y; int hard; } sample_t;

typedef struct { sample_t *s; size_t n, cap; } set_t;

static void push(set_t *d, const sample_t *s)
{
    if (d->n == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 4096;
        d->s = realloc(d->s, d->cap * sizeof *d->s);
        if (!d->s) { perror("realloc"); exit(1); }
    }
    d->s[d->n++] = *s;
}

static double urand(uint64_t *r)
{
    *r ^= *r << 13; *r ^= *r >> 7; *r ^= *r << 17;
    return ((double)(*r >> 11) + 0.5) / 9007199254740992.0;
}

static double lerp(uint64_t *r, double lo, double hi) { return lo + (hi - lo) * urand(r); }

/* One recording with random settings drawn from seed. */
static void record(set_t *d, uint64_t seed)
{
    uint64_t r = seed * 0x9E3779B97F4A7C15ull + 1;
    int afib = urand(&r) < 0.5;
    synth_t s;
    synth_init(&s, afib ? lerp(&r, 60, 150) : lerp(&r, 45, 150),
               afib ? SYNTH_AFIB : SYNTH_NORMAL, lerp(&r, 5, 80), seed + 17);
    int hard;
    if (afib) {
        s.af_spread = lerp(&r, 0.20, 0.45);
        hard = s.af_spread < 0.28;
    } else {
        s.rr_jitter    = lerp(&r, 0.01, 0.07);
        s.ectopic_rate = urand(&r) < 0.5 ? lerp(&r, 0.0, 0.10) : 0.0;
        hard = s.rr_jitter > 0.05 || s.ectopic_rate > 0.05;
    }
    s.beat_len_s = synth_next_beat_len(&s);

    rpeak_t det;
    rules_t ru;
    rpeak_init(&det);
    rules_init(&ru);
    unsigned beats = 0;
    for (uint64_t i = 1; i <= (uint64_t)(REC_S * VIGIL_SAMPLE_HZ); i++) {
        uint32_t rr;
        if (!rpeak_feed(&det, i * VIGIL_PERIOD_NS,
                        synth_step(&s, 1.0 / VIGIL_SAMPLE_HZ), &rr) || !rr)
            continue;
        rules_feed(&ru, rr);
        if (ru.n < RULES_WIN || ++beats % WIN_EVERY)
            continue;
        sample_t x = { { ru.f.nrmssd, ru.f.cv, ru.f.pnn50 }, ru.f.af_score, afib, hard };
        push(d, &x);
    }
}

typedef struct { double mean[NF], scale[NF], w[NF], b; } model_t;

static double prob(const model_t *m, const double *x)
{
    double z = m->b;
    for (int k = 0; k < NF; k++)
        z += m->w[k] * (x[k] - m->mean[k]) / m->scale[k];
    return 1.0 / (1.0 + exp(-z));
}

static void train(model_t *m, const set_t *d)
{
    memset(m, 0, sizeof *m);
    for (int k = 0; k < NF; k++) {
        double s = 0, q = 0;
        for (size_t i = 0; i < d->n; i++) s += d->s[i].x[k];
        m->mean[k] = s / d->n;
        for (size_t i = 0; i < d->n; i++)
            q += (d->s[i].x[k] - m->mean[k]) * (d->s[i].x[k] - m->mean[k]);
        m->scale[k] = sqrt(q / d->n);
        if (m->scale[k] < 1e-9) m->scale[k] = 1;
    }
    const double lr = 0.5, l2 = 1e-3;
    for (int it = 0; it < 4000; it++) {
        double gw[NF] = { 0 }, gb = 0;
        for (size_t i = 0; i < d->n; i++) {
            double e = prob(m, d->s[i].x) - d->s[i].y;
            for (int k = 0; k < NF; k++)
                gw[k] += e * (d->s[i].x[k] - m->mean[k]) / m->scale[k];
            gb += e;
        }
        for (int k = 0; k < NF; k++)
            m->w[k] -= lr * (gw[k] / d->n + l2 * m->w[k]);
        m->b -= lr * gb / d->n;
    }
}

typedef struct { size_t tp, tn, fp, fn; } conf_t;

static void score(conf_t *c, int pred, int y)
{
    if (pred && y) c->tp++;
    else if (!pred && !y) c->tn++;
    else if (pred) c->fp++;
    else c->fn++;
}

static void report(FILE *f, const char *name, const conf_t *c)
{
    size_t n = c->tp + c->tn + c->fp + c->fn;
    fprintf(f, "| %s | %.1f %% | %.1f %% | %.1f %% | %zu |\n", name,
            100.0 * (c->tp + c->tn) / n,
            c->tp + c->fn ? 100.0 * c->tp / (c->tp + c->fn) : 0,
            c->tn + c->fp ? 100.0 * c->tn / (c->tn + c->fp) : 0, n);
}

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : "src/anomaly/model.h";
    set_t tr = { 0 }, te = { 0 };
    for (uint64_t k = 0; k < 400; k++) record(&tr, k);
    for (uint64_t k = 1000; k < 1200; k++) record(&te, k);

    model_t m;
    train(&m, &tr);

    /* Same false-alarm budget as v1 on the training set. */
    size_t neg = 0, v1_fp = 0;
    for (size_t i = 0; i < tr.n; i++)
        if (!tr.s[i].y) { neg++; v1_fp += tr.s[i].v1 >= RULES_AF_ON; }
    double thr = 0.5;
    for (double t = 0.05; t < 0.995; t += 0.005) {
        size_t fp = 0;
        for (size_t i = 0; i < tr.n; i++)
            fp += !tr.s[i].y && prob(&m, tr.s[i].x) >= t;
        if (fp <= v1_fp) { thr = t; break; }
    }
    printf("anomaly-train: v1 false alarms on training: %zu / %zu windows, "
           "v2 threshold %.3f for the same budget\n", v1_fp, neg, thr);

    conf_t v1 = { 0 }, v2 = { 0 }, v1h = { 0 }, v2h = { 0 };
    for (size_t i = 0; i < te.n; i++) {
        const sample_t *s = &te.s[i];
        int p1 = s->v1 >= RULES_AF_ON, p2 = prob(&m, s->x) >= thr;
        score(&v1, p1, s->y);
        score(&v2, p2, s->y);
        if (s->hard) { score(&v1h, p1, s->y); score(&v2h, p2, s->y); }
    }

    printf("anomaly-train: %zu training windows (400 recordings), "
           "%zu test windows (200 other recordings)\n\n", tr.n, te.n);
    printf("| Detector | Accuracy | Sensitivity (AFib found) | Specificity (no false alarm) | Windows |\n");
    printf("|---|---|---|---|---|\n");
    report(stdout, "v1 rules, all", &v1);
    report(stdout, "v2 model, all", &v2);
    report(stdout, "v1 rules, hard cases", &v1h);
    report(stdout, "v2 model, hard cases", &v2h);

    FILE *f = fopen(out, "w");
    if (!f) { perror(out); return 1; }
    fprintf(f,
        "/*\n"
        " * model.h — anomaly v2 (#32): logistic regression on the v1 features.\n"
        " *\n"
        " * GENERATED by tools/anomaly-train (`make model`), do not edit by hand.\n"
        " * Trained on %zu windows of 32 RR from 400 synthetic recordings; see\n"
        " * docs/ANOMALY-MODEL.md for the data, the method and the scores.\n"
        " *\n"
        " * P(AFib) = 1 / (1 + exp(-(b + sum w[k] * (x[k] - mean[k]) / scale[k])))\n"
        " * with x = { nRMSSD, CV, pNN50 } from rules.h. No library, no allocation.\n"
        " *\n"
        " * SPDX-License-Identifier: Apache-2.0\n"
        " */\n"
        "#ifndef VIGIL_ANOMALY_MODEL_H\n#define VIGIL_ANOMALY_MODEL_H\n\n"
        "#include <math.h>\n\n"
        "#define MODEL_NF 3\n"
        "/* decision threshold: same false-alarm rate as v1 on training data */\n"
        "#define MODEL_AF_THRESHOLD %.3f\n\n", tr.n, thr);
    fprintf(f, "static const double model_mean[MODEL_NF]  = { %.9g, %.9g, %.9g };\n",
            m.mean[0], m.mean[1], m.mean[2]);
    fprintf(f, "static const double model_scale[MODEL_NF] = { %.9g, %.9g, %.9g };\n",
            m.scale[0], m.scale[1], m.scale[2]);
    fprintf(f, "static const double model_w[MODEL_NF]     = { %.9g, %.9g, %.9g };\n",
            m.w[0], m.w[1], m.w[2]);
    fprintf(f, "static const double model_b               = %.9g;\n\n", m.b);
    fprintf(f,
        "/* Probability of AFib for one window (0..1). */\n"
        "static inline double model_af_prob(double nrmssd, double cv, double pnn50)\n"
        "{\n"
        "    const double x[MODEL_NF] = { nrmssd, cv, pnn50 };\n"
        "    double z = model_b;\n"
        "    for (int k = 0; k < MODEL_NF; k++)\n"
        "        z += model_w[k] * (x[k] - model_mean[k]) / model_scale[k];\n"
        "    return 1.0 / (1.0 + exp(-z));\n"
        "}\n\n"
        "#endif /* VIGIL_ANOMALY_MODEL_H */\n");
    fclose(f);
    fprintf(stderr, "anomaly-train: wrote %s\n", out);
    free(tr.s);
    free(te.s);
    return 0;
}
