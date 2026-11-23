#!/usr/bin/env python3
# pwm_shaper_design.py - designs the PWM noise shaper of src/rpi/audio.c
# (pwm_taps[]) and scores it by simulation.
#
# What the firmware does (pwm_start / pwm_emit / pwm_quant):
#   - the PWM clock is PLLD (500 MHz) / PWM_CLK_DIV = /7, no fraction;
#   - the PWM runs at PWM_OSR = 4 times the producer's rate: each int16
#     sample becomes 4 PWM words, stepped linearly from the previous sample
#     and ending on this one;
#   - range = round(500e6 / (div * rate * OSR)) counts (381 at 46875 Hz);
#   - value = sample * range + range/2 in 16.16, plus FIR error feedback
#     (Q12 taps on a Q14 error), rounded to a count and clipped to
#     0..range (a clip resets the shaper).
#
# The shaper: NTF = 1 - sum h_k z^-k, k = 1..4, the minimum of
#   integral |NTF|^2 (A(f)^2 in 20 Hz - 20 kHz + LAMBDA) df
# - a weighted linear-prediction problem, solved exactly.  LAMBDA bounds the
# out-of-band gain (and so the extra swing the feedback adds); 1e-5 scored
# best in simulation at OSR 4 and keeps the NTF peak under NTF_PEAK_MAX_DB.
#
# Why this one (MEASURED 2026-11, Pi 3B+ jack, 1 kHz M5000 tone at gain 10,
# A-weighted THD+N for a loud / mid / quiet note; the real Music 5000:
# 0.56 / 1.43 / 58 %):
#   /2, OSR 1, first-order (as shipped for years)   3.74 / 3.91 / 11.4 % (gain 16)
#   /12, OSR 1, first-order                         0.67 / 3.63 / 36.5 %
#   /7, OSR 4, this shaper, linear interpolation    0.81 / 1.24 / 12.9 %  <- chosen
#   /8, OSR 4, this shaper                          0.72 / 1.19 / 12.7 %, but +1000 ppm sharp
# A second-order shaper with zeros at ~8 kHz, OSR 2, TPDF dither, and
# second-order shaping at OSR 1 all measured worse; /4 and /6 at OSR 4 are
# worse on loud notes (the pin's edge non-linearity, which this model does
# not see - the simulation alone prefers the smaller divisors).  A MASH
# fractional divider for exact pitch cost about 6 dB of noise.
#
# The model is the firmware's quantiser, bit for bit; the PWM itself is
# taken as ideal (the duty sequence held for one PWM period: a fixed
# in-band droop, the same for every row, so it is left out).
# Score: A-weighted THD+N of a 1 kHz sine, 20 Hz - 20 kHz, relative to the
# fundamental, at -10, -28 and -50 dBFS (int16 full scale).
#
# Needs numpy (2.x) and scipy.
#   tools/pwm_shaper_design.py           print the C table for audio.c
#   tools/pwm_shaper_design.py --table   also simulate: the shipped
#                                        first-order quantiser against this
#                                        shaper (and LAMBDA alternatives)
#                                        over several divisors

import sys
import numpy as np
from scipy.linalg import solve_toeplitz

PLLD_HZ = 500e6
RATE = 46875                    # the Music 5000's, and BeebSID's
OSR = 4                         # PWM_OSR
DIV = 7                         # PWM_CLK_DIV
TAPS = 4                        # FIR order
LAMBDA = 1e-5                   # out-of-band weight, chosen at OSR 4
Q_COEF = 12                     # coefficients in Q12
# A multi-bit quantiser with FIR error feedback cannot go unstable, but every
# dB of out-of-band gain is more HF energy for the pin's edge non-linearity
# to fold back into the band, which this model cannot see.  A hedge, not a
# derived figure.
NTF_PEAK_MAX_DB = 18.0
# What audio.c holds: regenerating must reproduce it exactly.
IN_FIRMWARE = (11038, -10645, 3747, -86)

N_ANALYSE = 1 << 14             # input samples analysed (0.35 s)
N_SETTLE = 2048                 # input samples run first and discarded
# ~1 kHz, a whole number of cycles in the analysis length: no leakage
TONE_HZ = round(1000.0 * N_ANALYSE / RATE) * RATE / N_ANALYSE
LEVELS_DBFS = (-10.0, -28.0, -50.0)
TABLE_DIVS = (2, 4, 6, 7, 8, 12)
TABLE_LAMBDAS = (1e-4, 1e-3)    # alternatives shown against LAMBDA


def pwm_range(div, osr, rate=RATE):
    """PWM full-scale count, rounded as pwm_start() does."""
    return int((PLLD_HZ + div * rate * osr / 2) // (div * rate * osr))


def a_weight(f):
    """IEC 61672 A-weighting, linear magnitude, 0 dB at 1 kHz."""
    f2 = np.asarray(f, dtype=float) ** 2
    ra = (12194.0 ** 2 * f2 ** 2) / ((f2 + 20.6 ** 2) *
                                     np.sqrt((f2 + 107.7 ** 2) * (f2 + 737.9 ** 2)) *
                                     (f2 + 12194.0 ** 2))
    return ra / 0.7943282347242815          # A(1 kHz) = -2.0 dB unnormalised


# ---------------------------------------------------------------------------
# Design
# ---------------------------------------------------------------------------

def weight_autocorr(fs, n_lags, lam):
    """r[k] = integral over 0..fs/2 of W(f) cos(2 pi f k / fs) df, with
    W = A(f)^2 in 20 Hz - 20 kHz plus lam everywhere (normalised so that
    lam = 1 weighs out-of-band noise like in-band noise at 1 kHz)."""
    f = np.linspace(0.0, fs / 2, 20001)
    w = np.where((f >= 20.0) & (f <= 20000.0), a_weight(f) ** 2, 0.0) + lam
    k = np.arange(n_lags)[:, None]
    return np.trapezoid(w * np.cos(2 * np.pi * f * k / fs), f, axis=1)


def design(fs, lam):
    """Weighted LPC: the FIR NTF of order TAPS minimising the weighted
    noise. c = [1, -h]; minimise c'Rc with c0 = 1 => R[1:,1:] h = r[1:].
    Returned in Q12, as the C table holds them."""
    r = weight_autocorr(fs, TAPS + 1, lam)
    h = solve_toeplitz(r[:TAPS], r[1:TAPS + 1])
    q = np.round(h * (1 << Q_COEF)).astype(np.int64)
    # |h| < 8 keeps pwm_quant()'s feedback sum in int32
    assert np.all(np.abs(q) < 8 << Q_COEF), h
    return q


def ntf_peak_db(hq):
    c = np.concatenate(([1.0], -np.asarray(hq) / (1 << Q_COEF)))
    return 20 * np.log10(np.max(np.abs(np.fft.rfft(c, 4096))))


# ---------------------------------------------------------------------------
# Simulation (vectorised over lanes: one lane = quantiser x div x level)
# ---------------------------------------------------------------------------

def simulate(osr, lanes, n_in):
    """lanes: list of dict(taps (Q12, or None = first-order truncating, as
    shipped before), range, amp).  Returns the duty sequences, shape
    (lanes, n_in * osr)."""
    nl = len(lanes)
    t = np.arange(n_in + 1)
    amps = np.array([ln["amp"] for ln in lanes])[:, None]
    x = np.round(amps * np.sin(2 * np.pi * TONE_HZ * t / RATE)).astype(np.int64)
    x = np.clip(x, -32768, 32767)
    rng = np.array([ln["range"] for ln in lanes], dtype=np.int64)
    first = np.array([ln["taps"] is None for ln in lanes])
    taps = np.zeros((nl, TAPS), dtype=np.int64)
    for i, ln in enumerate(lanes):
        if ln["taps"] is not None:
            taps[i] = ln["taps"]
    e = np.zeros((nl, TAPS), dtype=np.int64)       # e[:,0] = newest
    sh = {1: 0, 2: 1, 4: 2}[osr]
    out = np.empty((nl, n_in * osr), dtype=np.int64)
    half = rng << 15
    for n in range(n_in):
        # x[n] -> x[n + 1], ending on x[n + 1]: pwm_emit() from prev
        acc = x[:, n] * rng + half
        step = ((x[:, n + 1] - x[:, n]) * rng) >> sh
        for k in range(osr):
            acc = acc + step
            v = (x[:, n + 1] * rng + half) if k == osr - 1 else acc
            # first-order: Q16 error, truncating quantiser
            # FIR: Q14 error, Q12 taps, rounding quantiser
            vv = v + np.where(first, e[:, 0], (taps * e).sum(axis=1) >> 10)
            o = (vv + np.where(first, 0, 0x8000)) >> 16
            err = vv - (o << 16)
            e[:, 1:] = e[:, :-1]
            e[:, 0] = np.where(first, err, err >> 2)
            clip = (o < 0) | (o > rng)
            o = np.clip(o, 0, rng)
            e[clip] = 0
            out[:, n * osr + k] = o
    return out


def thdn_db(duty, rng, fs):
    """A-weighted THD+N (dB re the fundamental), 20 Hz - 20 kHz."""
    y = (duty - rng / 2.0) / rng
    n = len(y)
    spec = np.abs(np.fft.rfft(y - y.mean())) ** 2   # coherent: no window
    f = np.fft.rfftfreq(n, 1.0 / fs)
    fund = np.abs(f - TONE_HZ) < 0.5 * fs / n
    band = (f >= 20.0) & (f <= 20000.0) & ~fund
    p_fund = spec[fund].sum()
    p_noise = (spec[band] * a_weight(f[band]) ** 2).sum()
    return 10 * np.log10(p_noise / p_fund)


def table(hq):
    rows = [("first-order, OSR 1 (old)", 1, None)]
    rows.append(("lambda %g, OSR 4 (chosen)" % LAMBDA, OSR, hq))
    for lam in TABLE_LAMBDAS:
        rows.append(("lambda %g, OSR 4" % lam, OSR, design(RATE * OSR, lam)))
    print("\nA-weighted THD+N, dB re 1 kHz fundamental, 20 Hz-20 kHz "
          "(levels %s dBFS), ideal PWM" % "/".join("%g" % lv for lv in LEVELS_DBFS))
    print("%-27s" % "" + "".join("  %-17s" % ("/%d" % dv) for dv in TABLE_DIVS))
    n_in = N_SETTLE + N_ANALYSE
    for name, osr, taps in rows:
        specs = [(dv, lv) for dv in TABLE_DIVS for lv in LEVELS_DBFS]
        lanes = [dict(taps=taps, range=pwm_range(dv, osr),
                      amp=32768 * 10 ** (lv / 20)) for (dv, lv) in specs]
        out = simulate(osr, lanes, n_in)
        skip = N_SETTLE * osr
        res = {sp: thdn_db(out[i, skip:], lanes[i]["range"], RATE * osr)
               for i, sp in enumerate(specs)}
        cells = ["%5.1f/%5.1f/%5.1f" % tuple(res[(dv, lv)] for lv in LEVELS_DBFS)
                 for dv in TABLE_DIVS]
        print("%-27s" % name + "".join("  %-17s" % c for c in cells))
    for osr in (1, OSR):
        print("ranges at OSR %d: " % osr +
              "  ".join("/%d=%d" % (dv, pwm_range(dv, osr)) for dv in TABLE_DIVS))


def main():
    hq = design(RATE * OSR, LAMBDA)
    peak = ntf_peak_db(hq)
    assert peak <= NTF_PEAK_MAX_DB, peak
    print("/* tools/pwm_shaper_design.py: Q12 error-feedback taps at OSR %d,\n"
          "   lambda %g, NTF peak %+.1f dB */" % (OSR, LAMBDA, peak))
    print("static const int16_t pwm_taps[PWM_SHAPER_TAPS] = { %s };" %
          ", ".join("%d" % v for v in hq))
    if tuple(int(v) for v in hq) != IN_FIRMWARE:
        print("NOTE: differs from audio.c's %s" % (IN_FIRMWARE,))
    if "--table" in sys.argv:
        table(hq)


if __name__ == "__main__":
    main()
