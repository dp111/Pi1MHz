#!/usr/bin/env python3
# make_m5000_filter.py - makes src/m5000_filter.h, the Music 5000 output filter
# (M5000_Filter=hardware), from the real unit's schematic.
#
# The output stage (schematic: stardot, hoglet, file id 95262; right channel,
# left identical):
#   - the DAC's complementary current outputs into 1k || 22nF each (R25/C19,
#     R27/C20);
#   - a TL072 difference amplifier, 15k all round, 3n3 across R30 and R29;
#   - a Sallen-Key low-pass, R31 = R32 = 15k, C23 = C24 = 3n3, gain 1.5;
#   - 1k to the DIN socket.  No series capacitor: DC-coupled.
# Measured on a real M5000 (2026-11-22, UMC1820): within 0.6/1.1 dB of this
# model from 100 Hz to 18 kHz.
#
# Method:
#   1. solve the stage by nodal analysis, then fit two real poles plus one
#      complex pair to it (better than 0.05 dB);
#   2. map the poles to z by z = exp(sT) (matched-z);
#   3. fit both biquads' numerators (six taps) so that the digital filter,
#      times the output path it drives, equals the real unit: the analogue
#      stage times the real DAC's sample-and-hold at 46875 Hz.  One filter
#      per output path:
#        jack  46875 Hz - the PWM: its 4x linear interpolation times the
#              sink's EQ for it (tools/pwm_interp_eq.py, flat to 0.28 dB),
#              and the Pi 3B+ headphone jack's own low-pass, 1 pole at 25.8 kHz;
#        pin   46875 Hz - the same PWM and the Beeb's audio path
#              from the 1MHz bus pin: a 2-pole low-pass, 7.0 kHz Q 0.69.
#              Its 95 Hz high-pass is left alone (no bass boost);
#        hdmi  48000 Hz - nothing: no hold, the sink is taken as flat;
#        flat  46875 Hz - nothing: for recordings, whose player is not ours.
#      The paths were MEASURED 2026-11-23 (3B+, Master 128 audio out,
#      UMC1820; M5000 sine tones 50 Hz-15 kHz with the filter off; each
#      model within 0.25 dB).  (A plain bilinear transform is 5 dB too dull
#      at 10 kHz and 26 dB at 18 kHz.)
#   4. quantise to Q2.29, two biquads of unity DC gain, and check the
#      quantised filter times its path against the target.
#
# Needs numpy and scipy.  Usage: tools/make_m5000_filter.py > src/m5000_filter.h

import os
import sys
import numpy as np
from scipy.optimize import least_squares

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pwm_interp_eq   # noqa: E402  the PWM sink's interpolation and its EQ

M5000_RATE = 46875.0
Q = 29


def stage(f):
    """The analogue output stage, normalised to 0 dB at DC."""
    def raw(f):
        s = 2j * np.pi * f
        r_dac, c_dac, r, c = 1e3, 22e-9, 15e3, 3.3e-9
        y_a = 1 / r_dac + s * c_dac           # each DAC output's load
        y_p = 1 / r + s * c                   # R29 || C21 to ground
        y_f = 1 / r + s * c                   # R30 || C22, the feedback
        # unknowns: V(A), V(B), V(+), V(out); DAC current +1 into A, -1 into B
        m = np.array([[y_a + 1 / r, 0, -1 / r, 0],
                      [0, y_a + 1 / r, -1 / r, 0],
                      [0, -1 / r, 1 / r + y_p, 0],
                      [-1 / r, 0, 1 / r + y_f, -y_f]], dtype=complex)
        v1 = np.linalg.solve(m, np.array([1, -1, 0, 0], dtype=complex))[3]
        w0, k = 1 / (r * c), 1 + 15e3 / 30e3
        qf = 1 / (3 - k)
        return v1 * k * w0 ** 2 / (s * s + s * w0 / qf + w0 * w0)
    return raw(f) / raw(1.0)


def fit_poles():
    f = np.logspace(1, np.log10(40000), 300)
    s = 2j * np.pi * f
    h = np.array([stage(x) for x in f])

    def model(p):
        w1, w2, w0, qf = p
        return 1 / ((s / w1 + 1) * (s / w2 + 1)) * w0 ** 2 / (s * s + s * w0 / qf + w0 * w0)

    def resid(p):
        m = model(p)
        return np.concatenate([20 * np.log10(np.abs(m) / np.abs(h)), 5 * np.angle(m / h)])

    p = least_squares(resid, [2e4, 5e4, 2e4, 0.67],
                      bounds=([1e3, 1e3, 1e3, 0.3], [1e7, 1e7, 1e6, 3])).x
    err = np.max(np.abs(20 * np.log10(np.abs(model(p)) / np.abs(h))))
    w1, w2, w0, qf = p
    return [-w1, -w2] + list(np.roots([1, w0 / qf, w0 * w0])), p, err


def path(name, f):
    """The magnitude of the output path after the filter, 1.0 at DC."""
    if name in ("hdmi", "flat"):
        return np.ones_like(f)
    fn = f / M5000_RATE
    pwm = pwm_interp_eq.interp(fn) * pwm_interp_eq.eq_response(fn)   # the sink's EQ x interpolation
    s = 1j * f
    if name == "jack":
        return pwm * np.abs(1 / (1 + s / 25.8e3))
    f0, q = 7.0e3, 0.69
    return pwm * np.abs(1 / (1 + s / (f0 * q) + (s / f0) ** 2))


def design(fs, path_name):
    poles, p, fit_err = fit_poles()
    zp = np.exp(np.array(poles) / fs)
    pair_real = np.real(np.poly(zp[:2]))          # 1, a1, a2: the two real poles
    pair_cplx = np.real(np.poly(zp[2:]))          # the Sallen-Key pair

    f = np.linspace(20, 20000, 500)
    real = np.abs([stage(x) for x in f]) * np.abs(np.sinc(f / M5000_RATE))
    pth = path(path_name, f)
    zinv = np.exp(-2j * np.pi * f / fs)

    def resp(b, a_):
        return np.polyval(b[::-1], zinv) / np.polyval(a_[::-1], zinv)

    def unpack(x):
        b1 = np.array(x[:3])
        b2 = np.array(x[3:])
        return b1 / (np.sum(b1) / np.sum(pair_real)), b2 / (np.sum(b2) / np.sum(pair_cplx))

    def resid(x):
        b1, b2 = unpack(x)
        w = np.where(f < 15000, 1.0, 0.3)
        return 20 * np.log10(np.abs(resp(b1, pair_real) * resp(b2, pair_cplx)) * pth / real) * w

    # The fit has local minima (the pin's lands on one 0.8 dB out from the
    # plain start): several fixed starts, the best kept.
    starts = [[np.sum(pair_real) / 3] * 3 + [np.sum(pair_cplx), 0.0, 0.0]]
    rng = np.random.default_rng(5000)
    starts += [list(rng.uniform(-1.0, 1.0, 6)) for _ in range(24)]
    fits = [least_squares(resid, x0) for x0 in starts]
    b1, b2 = unpack(min(fits, key=lambda r: r.cost).x)
    sos = [(b1, pair_real), (b2, pair_cplx)]

    def quant(x):
        assert abs(x) < 4.0, "coefficient outside Q2.29"
        return int(round(x * (1 << Q)))

    qsos = [([quant(v) for v in bb], [quant(v) for v in aa[1:]]) for bb, aa in sos]
    h = np.ones_like(zinv)
    for bb, aa in qsos:
        bq = np.array(bb) / (1 << Q)
        aq = np.concatenate([[1.0], np.array(aa) / (1 << Q)])
        h = h * resp(bq, aq)
    err = 20 * np.log10(np.abs(h) * pth / real)
    fg = np.linspace(20, fs / 2 * 0.999, 2000)
    zg = np.exp(-2j * np.pi * fg / fs)
    hg = np.ones_like(zg)
    for bb, aa in qsos:
        hg = hg * np.polyval((np.array(bb) / (1 << Q))[::-1], zg) / \
            np.polyval(np.concatenate([[1.0], np.array(aa) / (1 << Q)])[::-1], zg)
    peak = 20 * np.log10(np.max(np.abs(hg)))
    return qsos, p, fit_err, err, f, peak


FILTERS = (
    (46875, "jack", "46875_jack", "PWM to the Pi's headphone jack"),
    (46875, "pin", "46875_pin", "PWM to the Beeb's 1MHz bus audio pin"),
    (48000, "hdmi", "48000", "HDMI (and its recordings)"),
    (46875, "flat", "46875_flat", "recordings: the real unit, no output path"),
)


def main():
    out = sys.stdout
    out.write("/* m5000_filter.h - GENERATED by tools/make_m5000_filter.py: do not edit.\n"
              "   The real Music 5000's output stage as two biquads, Q2.%d, one per\n"
              "   output path: each makes that path sound like the real unit.  See the\n"
              "   generator for the schematic, the measured paths and the method. */\n\n" % Q)
    out.write("#ifndef M5000_FILTER_H\n#define M5000_FILTER_H\n\n#include <stdint.h>\n\n")
    out.write("#define M5000_FILTER_Q %d\n\n" % Q)
    out.write("typedef struct { int32_t b[3]; int32_t a[2]; } m5000_biquad_t;\n\n")
    for fs, pth, name, what in FILTERS:
        qsos, p, fit_err, err, f, peak = design(float(fs), pth)
        w1, w2, w0, qf = p
        out.write("/* %d Hz, %s: analogue fit %.0f Hz, %.0f Hz, f0 %.0f Hz Q %.3f (%.3f dB);\n"
                  "   quantised filter x path vs the real unit: max %.2f dB to 10 kHz, %.2f dB\n"
                  "   to 20 kHz; filter peak %.2f dB */\n"
                  % (fs, what, w1 / 2 / np.pi, w2 / 2 / np.pi, w0 / 2 / np.pi, qf, fit_err,
                     np.max(np.abs(err[f <= 10000])), np.max(np.abs(err)), peak))
        out.write("static const m5000_biquad_t m5000_filter_%s[2] = {\n" % name)
        for bb, aa in qsos:
            out.write("   { { %d, %d, %d }, { %d, %d } },\n" % (bb[0], bb[1], bb[2], aa[0], aa[1]))
        out.write("};\n\n")
    out.write("#endif\n")


if __name__ == "__main__":
    main()
