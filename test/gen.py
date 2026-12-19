#!/usr/bin/env python3
"""Deterministic test/benchmark data generator.

python3 -I test/gen.py --lines N [--kind KIND] [--seed S] [--bytes B]

KIND: random20  random ASCII lines of ~20 chars (design target)
      urls      URL-like lines with long common prefixes
      zipf      many duplicates (Zipf distributed words)
      sorted    already sorted lines      reverse   reverse sorted
      numeric   'word,number,number' columns (for -t, -k2,2n)
      mixed     a bit of everything (fields, numbers, months, versions, units)
      fewdistinct  only 10 distinct lines
--bytes B stops after roughly B bytes (overrides --lines).
"""
import argparse
import random
import sys

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lines", type=int, default=100000)
    ap.add_argument("--bytes", type=int, default=0)
    ap.add_argument("--kind", default="random20")
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    r = random.Random(a.seed)
    out = sys.stdout.buffer
    alnum = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
    months = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"]
    words = ["".join(r.choice("abcdefghij") for _ in range(r.randint(2, 9))) for _ in range(5000)]
    zipf_w = [1.0 / (i + 1) for i in range(len(words))]
    import itertools
    zipf_cum = list(itertools.accumulate(zipf_w))
    hosts = ["www.example.com", "www.example.org", "cdn.example.net", "a.b.c.example.dk"]

    def line(i):
        k = a.kind
        if k == "random20":
            return "".join(r.choice(alnum) for _ in range(r.randint(10, 30)))
        if k == "urls":
            return "https://%s/%s/%s/%d" % (r.choice(hosts), r.choice(words), r.choice(words), r.randint(0, 99999))
        if k == "zipf":
            return r.choices(words, cum_weights=zipf_cum)[0]
        if k == "sorted" or k == "reverse":
            return "%012d" % (i if k == "sorted" else 10**11 - i)
        if k == "numeric":
            return "%s,%d,%.3f" % (r.choice(words), r.randint(-10**6, 10**6), r.uniform(-1e4, 1e4))
        if k == "fewdistinct":
            return "line-%d" % r.randint(0, 9)
        # mixed
        f = [r.choice(words), str(r.randint(-5000, 5000)), r.choice(months),
             "%d.%d.%d" % (r.randint(0, 9), r.randint(0, 20), r.randint(0, 9)),
             "%d%s" % (r.randint(0, 999), r.choice(["", "K", "M", "G"])),
             "%.2e" % r.uniform(-1e6, 1e6)]
        r.shuffle(f)
        sep = r.choice([" ", "  ", "\t", ","])
        s = sep.join(f[: r.randint(1, len(f))])
        if r.random() < 0.1:
            s = "  " + s.upper()
        return s

    n = 0
    i = 0
    buf = []
    while True:
        if a.bytes:
            if n >= a.bytes:
                break
        elif i >= a.lines:
            break
        s = line(i) + "\n"
        buf.append(s)
        n += len(s)
        i += 1
        if len(buf) >= 10000:
            out.write("".join(buf).encode())
            buf = []
    out.write("".join(buf).encode())

if __name__ == "__main__":
    main()
