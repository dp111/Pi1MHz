#!/usr/bin/env python3
# pwm_interp_eq.py - designs the PWM sink's interpolation EQ (pwm_eq_taps[]
# in src/rpi/audio.c) and prints its C table and its fit.
#
# The PWM runs at PWM_OSR = 4 times the producer's rate and steps linearly
# from one sample to the next (pwm_emit_*): a triangular kernel, then each
# word held for one PWM period.  Its response depends only on f / rate:
#   I(f) = [sin(pi f/fs) / (4 sin(pi f/(4 fs)))]^2 * sinc(f / (4 fs))
# - -1.27 dB at 10 kHz and -2.93 dB at 15 kHz at 46875 Hz.  Every producer
# on the PWM (Music 5000, BeebSID, the video player) gets it, so the sink
# takes it out, before the interpolation, with a linear-phase FIR at the
# producer's rate, 7 taps, symmetric about x[n-3]:
#   y[n] = c0 x[n-3] + c1 (x[n-2] + x[n-4]) + c2 (x[n-1] + x[n-5]) + c3 (x[n] + x[n-6])
# unity at DC, fitted to 1 / I(f) up to EQ_TOP of the rate (20 kHz at
# 46875 Hz): within 0.28 dB there (5 taps: 0.59).  Q14 taps.  The Music 5000's per-path filters
# (tools/make_m5000_filter.py) count the EQ x interpolation as the PWM's
# response, so they import eq_response() from here.
#
# Needs numpy and scipy.  Usage: tools/pwm_interp_eq.py

import numpy as np
from scipy.optimize import least_squares

PWM_OSR = 4
Q = 14
EQ_TOP = 20000.0 / 46875.0          # fraction of the rate the fit covers


def interp(fn):
    """The interpolation + hold, at frequency fn = f / rate."""
    fo = PWM_OSR
    return np.abs((np.sin(np.pi * fn) / (PWM_OSR * np.sin(np.pi * fn / fo))) ** 2 * np.sinc(fn / fo))


NT = 3                              # c1..c3; c0 follows from unity at DC


def cos_resp(c, fn):
    w = 2 * np.pi * np.asarray(fn)
    r = c[0] + 0 * w
    for k in range(1, len(c)):
        r = r + 2 * c[k] * np.cos(k * w)
    return r


def taps_float():
    fn = np.linspace(1e-4, EQ_TOP, 400)
    target = 1.0 / interp(fn)

    def full(c):
        return np.concatenate([[1.0 - 2 * np.sum(c)], c])

    c = least_squares(lambda c: 20 * np.log10(np.abs(cos_resp(full(c), fn)) / target),
                      [-0.1] + [0.0] * (NT - 1)).x
    return full(c)


def taps_q():
    q = [int(round(v * (1 << Q))) for v in taps_float()[1:]]
    return [(1 << Q) - 2 * sum(q)] + q             # exact unity at DC


def eq_response(fn):
    """The quantised EQ's magnitude at fn = f / rate."""
    return np.abs(cos_resp(np.array(taps_q()) / (1 << Q), fn))


def main():
    t = taps_q()
    print("/* tools/pwm_interp_eq.py: Q%d, c0 on x[n-3], ck on x[n-3-k] + x[n-3+k] */" % Q)
    print("static const int32_t pwm_eq_taps[PWM_EQ_TAPS] = { %s };" % ", ".join(str(v) for v in t))
    for f in (1000, 5000, 10000, 15000, 20000, 23000):
        fn = f / 46875.0
        print("  %5d Hz at 46875: interp %6.2f dB, eq %6.2f dB, total %6.2f dB" %
              (f, 20 * np.log10(interp(fn)), 20 * np.log10(eq_response(fn)),
               20 * np.log10(interp(fn) * eq_response(fn))))
    fn = np.linspace(1e-4, EQ_TOP, 400)
    err = 20 * np.log10(interp(fn) * eq_response(fn))
    print("  max error to %.0f Hz at 46875: %.3f dB; EQ peak %.2f dB" %
          (EQ_TOP * 46875, np.max(np.abs(err)), 20 * np.log10(np.max(eq_response(np.linspace(0, 0.5, 500))))))


if __name__ == "__main__":
    main()
