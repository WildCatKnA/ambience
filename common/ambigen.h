/*
 * Ambience - procedural animation generator (shared by Linux and Windows).
 *
 * The whole "video" is synthesised from code: a dark canvas with drifting,
 * pulsing coloured plasma blobs.  The picture is evaluated on a 26x14 grid
 * (the native resolution of the original clip) and is a pure function of
 * time t in seconds, so playback is deterministic, independent of frame rate
 * and needs no data files at all.
 */
#ifndef AMBIENCE_AMBIGEN_H
#define AMBIENCE_AMBIGEN_H

#include <math.h>
#include <stdint.h>

#define AMBIGEN_W 26
#define AMBIGEN_H 14
#define AMBIGEN_NB 9
#define AMBIGEN_ASPECT_W 854
#define AMBIGEN_ASPECT_H 480

static uint32_t ambigen_hash(uint32_t x, uint32_t y, uint32_t seed)
{
    uint32_t n = x * 374761393u + y * 668265263u + seed * 1442695041u;
    n = (n ^ (n >> 13)) * 1274126177u;
    n ^= n >> 16;
    return n;
}

static double ambigen_rand(uint32_t x, uint32_t y, uint32_t seed)
{
    return (double)(ambigen_hash(x, y, seed) & 0xffffffu) / 16777216.0;
}

static double ambigen_vnoise(double x, double y, uint32_t seed)
{
    double fx = floor(x);
    double fy = floor(y);
    int ix = (int)fx;
    int iy = (int)fy;
    double tx = x - fx;
    double ty = y - fy;
    double ux = tx * tx * (3.0 - 2.0 * tx);
    double uy = ty * ty * (3.0 - 2.0 * ty);
    double a = ambigen_rand((uint32_t)ix, (uint32_t)iy, seed);
    double b = ambigen_rand((uint32_t)(ix + 1), (uint32_t)iy, seed);
    double c = ambigen_rand((uint32_t)ix, (uint32_t)(iy + 1), seed);
    double d = ambigen_rand((uint32_t)(ix + 1), (uint32_t)(iy + 1), seed);
    return (a * (1.0 - ux) + b * ux) * (1.0 - uy) +
           (c * (1.0 - ux) + d * ux) * uy;
}

static double ambigen_fbm(double x, double y, uint32_t seed)
{
    double s = 0.0, amp = 0.5, f = 1.0, norm = 0.0;
    int o;
    for (o = 0; o < 3; ++o) {
        s += amp * ambigen_vnoise(x * f, y * f, seed + (uint32_t)o * 17u);
        norm += amp;
        amp *= 0.5;
        f *= 2.03;
    }
    return s / norm;
}

static double ambigen_smooth(double a, double b, double x)
{
    double t = (x - a) / (b - a);
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return t * t * (3.0 - 2.0 * t);
}

static void ambigen_hsv(double h, double s, double v, double *r, double *g, double *b)
{
    double hh = (h - floor(h)) * 6.0;
    int i = (int)floor(hh) % 6;
    double f = hh - floor(hh);
    double p = v * (1.0 - s);
    double q = v * (1.0 - s * f);
    double t = v * (1.0 - s * (1.0 - f));
    switch (i) {
    case 0: *r = v; *g = t; *b = p; break;
    case 1: *r = q; *g = v; *b = p; break;
    case 2: *r = p; *g = v; *b = t; break;
    case 3: *r = p; *g = q; *b = v; break;
    case 4: *r = t; *g = p; *b = v; break;
    default: *r = v; *g = p; *b = q; break;
    }
}

static void ambigen_frame(double t, uint8_t out[AMBIGEN_H][AMBIGEN_W][3])
{
    const double asp = (double)AMBIGEN_W / (double)AMBIGEN_H;
    const double pi2 = 6.283185307179586;
    double xw[AMBIGEN_H][AMBIGEN_W];
    double yw[AMBIGEN_H][AMBIGEN_W];
    double dens[AMBIGEN_H][AMBIGEN_W];
    double cr[AMBIGEN_H][AMBIGEN_W];
    double cg[AMBIGEN_H][AMBIGEN_W];
    double cb[AMBIGEN_H][AMBIGEN_W];
    int x, y, k;

    for (y = 0; y < AMBIGEN_H; ++y) {
        for (x = 0; x < AMBIGEN_W; ++x) {
            double u = (x + 0.5) / AMBIGEN_W;
            double v = (y + 0.5) / AMBIGEN_H;
            double px = (u - 0.5) * asp;
            double py = v - 0.5;
            /* Organic wobble: domain-warp the plasma field with scrolling fbm. */
            xw[y][x] = px + 0.20 * (ambigen_fbm(u * 2.6 + 3.1, v * 2.6 + 7.7 + t * 0.06, 1337u) - 0.5);
            yw[y][x] = py + 0.20 * (ambigen_fbm(u * 2.6 + 11.2, v * 2.6 + 2.4 - t * 0.05, 1342u) - 0.5);
            dens[y][x] = 0.0;
            cr[y][x] = cg[y][x] = cb[y][x] = 0.0;
        }
    }

    /* Metaball-like blobs: Lissajous drift, breathing radius, slow hue cycle. */
    for (k = 0; k < AMBIGEN_NB; ++k) {
        double r[20];
        int i;
        for (i = 0; i < 20; ++i)
            r[i] = ambigen_rand((uint32_t)k, (uint32_t)i, 91u);
        double w1 = 0.18 + 0.20 * r[0];
        double w2 = 0.20 + 0.22 * r[1];
        double cx = (0.62 * r[4] - 0.31) + 0.55 * sin(w1 * t + pi2 * r[4]);
        double cy = (0.30 * r[6] - 0.15) + 0.36 * sin(w2 * t + pi2 * r[6]);
        double rad = (0.17 + 0.14 * r[8]) *
                     (0.75 + 0.35 * sin((0.22 + 0.28 * r[9]) * t + pi2 * r[10]));
        double act_s = sin((0.11 + 0.13 * r[11]) * t + pi2 * r[12]) +
                       0.3 * sin(0.45 * t * r[13] + pi2 * r[14]);
        double act = ambigen_smooth(-0.35, 0.5, act_s);
        double hue = r[15] + (0.025 + 0.03 * r[16]) * t;
        double ang = 0.4 * t * (0.25 + r[17]) + pi2 * r[18];
        double ca = cos(ang), sa = sin(ang);
        double elong = 1.0 + 0.35 * sin(0.5 * t + pi2 * r[19]);
        double br, bg, bb;
        double inv_r2 = 1.0 / (rad * rad);
        ambigen_hsv(hue, 0.9, 1.0, &br, &bg, &bb);
        if (act <= 0.0)
            continue;
        for (y = 0; y < AMBIGEN_H; ++y) {
            for (x = 0; x < AMBIGEN_W; ++x) {
                double dx = xw[y][x] - cx;
                double dy = yw[y][x] - cy;
                double ex = (dx * ca + dy * sa) * elong;
                double ey = -dx * sa + dy * ca;
                double d2 = (ex * ex + ey * ey) * inv_r2;
                double f = exp(-d2 * 1.5) * act;
                if (f < 1e-6)
                    continue;
                dens[y][x] += f;
                cr[y][x] += f * br;
                cg[y][x] += f * bg;
                cb[y][x] += f * bb;
            }
        }
    }

    /* Tone mapping: combine, boost saturation, apply global breathing pulse. */
    double env = 0.82 + 0.18 * sin(0.43 * t + 0.7) + 0.08 * sin(0.91 * t + 2.1);
    env *= 0.62 + 0.38 * ambigen_smooth(-0.5, 0.5,
             sin(0.16 * t + 1.0) + 0.4 * sin(0.047 * t));
    if (env < 0.0)
        env = 0.0;

    for (y = 0; y < AMBIGEN_H; ++y) {
        for (x = 0; x < AMBIGEN_W; ++x) {
            double d = dens[y][x];
            if (d < 0.012) {
                out[y][x][0] = out[y][x][1] = out[y][x][2] = 0;
                continue;
            }
            double crv = cr[y][x] / (d + 1e-6);
            double cgv = cg[y][x] / (d + 1e-6);
            double cbv = cb[y][x] / (d + 1e-6);
            double gray = (crv + cgv + cbv) / 3.0;
            crv = gray + (crv - gray) * 1.22;
            cgv = gray + (cgv - gray) * 1.22;
            cbv = gray + (cbv - gray) * 1.22;
            double inten = 1.0 - exp(-2.6 * d);
            inten *= 0.86 + 0.14 * ambigen_smooth(0.0, 0.9, d);
            double mul = inten * env;
            crv = crv * mul;
            cgv = cgv * mul;
            cbv = cbv * mul;
            if (crv < 0.0) crv = 0.0; else if (crv > 1.0) crv = 1.0;
            if (cgv < 0.0) cgv = 0.0; else if (cgv > 1.0) cgv = 1.0;
            if (cbv < 0.0) cbv = 0.0; else if (cbv > 1.0) cbv = 1.0;
            out[y][x][0] = (uint8_t)(crv * 255.0 + 0.5);
            out[y][x][1] = (uint8_t)(cgv * 255.0 + 0.5);
            out[y][x][2] = (uint8_t)(cbv * 255.0 + 0.5);
        }
    }
}

#endif /* AMBIENCE_AMBIGEN_H */
