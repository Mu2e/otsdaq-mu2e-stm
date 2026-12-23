#!/usr/bin/env python3
"""
Calculate the raw prescale needed to keep the STM DAQ data rate under a target.

Model
-----
Raw stream : continuous, SAMPLE_RATE_HZ * BYTES_PER_SAMPLE per detector
             (300 MHz * 2 B = 600 MB/s), independent of pulse frequency.
             Prescaled by P (keep 1 in P)  ->  600 MB/s / P per detector.
ZS stream  : one fixed-length window per pulse, never prescaled
             -> f_i * (zs_samples_i * BYTES_PER_SAMPLE + header)

    total = N_det * raw_rate / P + sum_i f_i * zs_bytes_i  <=  target
    P     = ceil( N_det * raw_rate / (target - ZS rate) )

If the ZS stream alone meets or exceeds the target, no raw prescale can help:
a warning is printed to stderr and the script exits with status 2.

ZS window length is read from the STM XML config (env var STM_XML) via
get_xml_node_value(), or can be overridden with --zs-samples.

Examples
--------
    ./calc_raw_prescale.py --freq HPGe=30 LaBr3=10 --rate 100
    ./calc_raw_prescale.py --freq HPGe=30 LaBr3=10 --rate 100 --zs-samples HPGe=150 LaBr3=150
"""
import argparse
import math
import sys
from utils.config import get_xml_node_value

# ---------------------------------------------------------------------------
# Constants
# ---------------------------------------------------------------------------
SAMPLE_RATE_MHZ = int(get_xml_node_value("fw/fADC"))
BYTES_PER_SAMPLE = 2

ZS_NODES = {
    "hpge":  "zs/hpge/",
    "labr": "zs/labr/",
}

def zs_samples_from_xml(det):
    if det not in ZS_NODES:
        sys.exit(f"error: no XML node configured for '{det}' in ZS_NODES; use --zs-samples")
    before = ZS_NODES[det]+"store_before_peak"
    after = ZS_NODES[det]+"store_after_peak"
    val = float(get_xml_node_value(before))+float(get_xml_node_value(after))
    val = val * SAMPLE_RATE_MHZ
    return val

def is_prime(n):
    """Trial-division primality test (fine for prescale-sized integers)."""
    if n < 2:
        return False
    if n % 2 == 0:
        return n == 2
    for d in range(3, math.isqrt(n) + 1, 2):
        if n % d == 0:
            return False
    return True

def nearest_primes(x):
    """
    Closest primes either side of x.

    Returns (below, above): below is the largest prime <= x (None if x < 2),
    above is the smallest prime >= x. If x is itself prime, both equal x.
    """
    above = max(2, math.ceil(x))
    while not is_prime(above):
        above += 1

    below = math.floor(x)
    while below >= 2 and not is_prime(below):
        below -= 1
    if below < 2:
        below = None
    return below, above


def parse_kv(items, what):
    out = {}
    for item in items or []:
        try:
            k, v = item.split("=", 1)
            out[k] = float(v)
        except ValueError:
            sys.exit(f"error: bad {what} '{item}', expected NAME=VALUE")
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--freq", nargs="+", required=True, metavar="NAME=kHz",
                    help="pulse frequency per detector in kHz, e.g. hpge=30 labr=10")
    ap.add_argument("--rate", type=float, required=True, metavar="MB/s",
                    help="maximum allowed total data rate in MB/s")
    ap.add_argument("--zs-samples", nargs="*", metavar="NAME=N",
                    help="override ZS window length (samples) instead of reading the XML")
    ap.add_argument("--zs-header-bytes", type=float, default=0.0, metavar="B",
                    help="extra bytes per ZS pulse (header etc.), default 0")
    ap.add_argument("--mib", action="store_true",
                    help="treat MB as MiB (2**20) instead of 10**6 bytes")
    args = ap.parse_args()

    mb = 2**20 if args.mib else 1e6
    freqs = parse_kv(args.freq, "--freq")
    zs_over = parse_kv(args.zs_samples, "--zs-samples")
    target = args.rate * mb  # bytes/s

    raw_per_det = SAMPLE_RATE_MHZ * 1e6 * BYTES_PER_SAMPLE  # bytes/s, constant
    raw_rate = zs_rate = 0.0
    rows = []
    for det, f_khz in freqs.items():
        n = zs_over[det] if det in zs_over else zs_samples_from_xml(det)
        zs_b = n * BYTES_PER_SAMPLE + args.zs_header_bytes
        f = f_khz * 1e3
        raw_rate += raw_per_det
        zs_rate += f * zs_b
        rows.append((det, f_khz, n, zs_b, raw_per_det / mb, f * zs_b / mb))

    print(f"{'detector':<8} {'kHz':>8} {'ZS samp':>9} {'ZS B/pulse':>11} "
          f"{'raw MB/s':>10} {'ZS MB/s':>10}")
    for det, fk, n, zb, rr, zr in rows:
        print(f"{det:<8} {fk:>8.2f} {n:>9.1f} {zb:>11.1f} {rr:>10.3f} {zr:>10.3f}")
    print(f"\nUnprescaled: raw {raw_rate/mb:.3f} + ZS {zs_rate/mb:.3f} "
          f"= {(raw_rate+zs_rate)/mb:.3f} MB/s   (target {args.rate:.3f} MB/s)")

    if zs_rate >= target:
        print(f"\nWARNING: ZS data alone is {zs_rate/mb:.3f} MB/s, which meets or "
              f"exceeds the {args.rate:.3f} MB/s target. No raw prescale can meet "
              f"this requirement.", file=sys.stderr)
        return 2

    p_exact = raw_rate / (target - zs_rate)
    p = max(1, math.ceil(p_exact))
    achieved = zs_rate + raw_rate / p

    if p_exact <= 1:
        print("\nNo raw prescale needed (prescale = 1).")
    else:
        print(f"\nRequired raw prescale: {p}   (exact {p_exact:.3f}, i.e. keep 1 in {p} raw events)")
    print(f"Resulting rate: {achieved/mb:.3f} MB/s "
          f"(raw {raw_rate/p/mb:.3f} + ZS {zs_rate/mb:.3f})")

    if p_exact > 1:
        below, above = nearest_primes(p_exact)
        print("\nNearest prime prescales:")
        for label, q in (("below", below), ("above", above)):
            if q is None:
                print(f"  {label}: none")
                continue
            r = zs_rate + raw_rate / q
            status = "meets target" if r <= target else "EXCEEDS target"
            print(f"  {label}: {q:<6d} -> {r/mb:.3f} MB/s ({status})")

    return 0

if __name__ == "__main__":
    sys.exit(main())
