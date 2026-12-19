#!/usr/bin/env python3
"""Differential tester: parsort vs. GNU sort, byte for byte.

Usage: python3 -I test/difftest.py PARSORT [--cases N] [--seed S] [--sort SORT]
                                    [--locales C,C.UTF-8] [--keep DIR] [--threads LIST]

For each case a random input and a random GNU sort option set are generated;
both programs are run with identical arguments, input and locale.  stdout,
exit status and (for -c) the normalised stderr must be identical.
Failing cases are written to DIR (default /tmp/parsort-fail) as
case-N.in / case-N.args / case-N.env for reproduction.
"""
import argparse
import os
import random
import subprocess
import sys
import shlex
WORK = None
RUN_TIMEOUT = float(os.environ.get("DIFFTEST_TIMEOUT", "120"))

MONTHS = ["Jan", "feb", "MAR", "apr", "May", "jun", "JUL", "aug", "Sep", "oct",
          "Nov", "dec", "janx", "  Mar", "xyz"]
UNITS = ["", "", "K", "k", "M", "G", "T", "P", "E", "Z", "Y", "R", "Q", "x", "Ki"]


def rnd_number(r):
    s = ""
    if r.random() < 0.3:
        s += r.choice(["-", "+", " ", "  ", "\t", "--", "-0"])
    intpart = "".join(r.choice("0123456789") for _ in range(r.randint(0, 6)))
    if r.random() < 0.2 and len(intpart) > 3:
        intpart = intpart[:1] + "," + intpart[1:]
    s += intpart
    if r.random() < 0.4:
        s += "." + "".join(r.choice("0123456789") for _ in range(r.randint(0, 4)))
    if r.random() < 0.15:
        s += r.choice(["e5", "E-3", "e", "e+2"])
    if r.random() < 0.3:
        s += r.choice(UNITS)
    if r.random() < 0.05:
        s = r.choice(["nan", "NaN", "inf", "-inf", "0x1A", "-nan", "infinity", "1e400", "-0", "0"])
    return s


def rnd_word(r, alphabet):
    return "".join(r.choice(alphabet) for _ in range(r.randint(0, 8)))


def rnd_version(r):
    parts = [str(r.randint(0, 20)) for _ in range(r.randint(1, 4))]
    v = r.choice(["", "lib", "foo-", "a", ".", "..", ".hidden", "x~", "~"]) + ".".join(parts)
    if r.random() < 0.3:
        v += r.choice([".tar.gz", "~rc1", "a", "-beta2", ".txt", "~", ".0"])
    return v


ALPHA_PLAIN = "abcABC xyz-_.,:;\t019"
ALPHA_BYTES = [chr(c) for c in range(1, 128)]


def rnd_field(r, kind):
    if kind == "num":
        return rnd_number(r)
    if kind == "month":
        return r.choice(MONTHS)
    if kind == "version":
        return rnd_version(r)
    if kind == "bytes":
        return rnd_word(r, ALPHA_BYTES)
    return rnd_word(r, ALPHA_PLAIN)


def rnd_line(r, kind, nul_mode):
    nfields = r.randint(0, 5)
    seps = [" ", "  ", "\t", ",", ":", " \t", "a"]
    out = ""
    for i in range(nfields):
        k = kind if kind != "mixed" else r.choice(["num", "month", "version", "plain", "bytes"])
        out += rnd_field(r, k)
        if i + 1 < nfields:
            out += r.choice(seps)
    b = out.encode("latin-1", "replace")
    if r.random() < 0.08:
        # high bytes: valid UTF-8 or invalid sequences
        b += r.choice([b"\xc3\xa6", b"\xc3\x86", b"\xe2\x82\xac", b"\xff", b"\x80abc", b"\xc3"])
    if r.random() < 0.05:
        b = b"\x01\x7f" + b
    if nul_mode and r.random() < 0.2:
        b += b"\n" + rnd_word(r, ALPHA_PLAIN).encode()
    if not nul_mode and r.random() < 0.03:
        b += b"\x00" + rnd_word(r, ALPHA_PLAIN).encode()
    return b


def rnd_input(r, nul_mode):
    kind = r.choice(["num", "month", "version", "plain", "bytes", "mixed", "mixed"])
    n = r.choice([0, 1, 2, 5, 20, 50, 200, 1000])
    lines = []
    for _ in range(n):
        if lines and r.random() < 0.25:
            lines.append(r.choice(lines))          # duplicates
        else:
            lines.append(rnd_line(r, kind, nul_mode))
    eol = b"\0" if nul_mode else b"\n"
    data = eol.join(lines)
    if lines and r.random() < 0.85:
        data += eol
    return data


GLOBAL_FLAGS = "bdfghiMnrV"   # R handled separately (random)


def rnd_keyspec(r):
    f1 = r.randint(1, 4)
    spec = str(f1)
    if r.random() < 0.3:
        spec += "." + str(r.randint(1, 4))
    if r.random() < 0.3:
        spec += "".join(r.sample("bdfghiMnrV", r.randint(1, 2)))
    if r.random() < 0.6:
        f2 = r.randint(f1, f1 + 2)
        spec += "," + str(f2)
        if r.random() < 0.3:
            spec += "." + str(r.randint(0, 4))
        if r.random() < 0.3:
            spec += "".join(r.sample("bdfghiMnrV", r.randint(1, 2)))
    return spec


def rnd_args(r, nul_mode):
    """Random option set.  Units are shuffled, but -k units keep their
    relative order (key order is significant)."""
    units = []
    if r.random() < 0.5:
        units.append(["-" + "".join(r.sample(GLOBAL_FLAGS, r.choice([1, 1, 1, 2])))])
    keys = [["-k", rnd_keyspec(r)] for _ in range(r.choice([0, 0, 1, 1, 2, 3]))]
    if r.random() < 0.35:
        units.append(["-t", r.choice([",", ":", " ", "\t", "a", "\\0"])])
    if r.random() < 0.25:
        units.append(["-s"])
    if r.random() < 0.25:
        units.append(["-u"])
    if r.random() < 0.1:
        units.append([r.choice(["-c", "-C", "--check=quiet"])])
    if r.random() < 0.05:
        units.append([r.choice(["--sort=numeric", "--sort=month", "--sort=version",
                                "--sort=human-numeric", "--sort=general-numeric"])])
    if nul_mode:
        units.append(["-z"])
    r.shuffle(units)
    # merge keys back in at random positions, preserving their order
    for k in keys:
        units.insert(r.randint(0, len(units)), k)
    # keep keys ordered: re-sort key units by original index
    ki = iter(keys)
    units = [next(ki) if u[0] == "-k" else u for u in units]
    return [x for u in units for x in u]


def run(prog, args, data, env, path=None):
    cmd = [prog] + args + (path if isinstance(path, list) else ([path] if path else []))
    try:
        p = subprocess.run(cmd, input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           env=env, timeout=RUN_TIMEOUT)
    except subprocess.TimeoutExpired:
        return 124, b"", b"TIMEOUT"
    return p.returncode, p.stdout, p.stderr


def norm_stderr(err, prog):
    # normalise the program name prefix (GNU prints argv[0] as given)
    for name in (prog, os.path.basename(prog)):
        if err.startswith(name.encode() + b":"):
            return b"PROG:" + err[len(name) + 1:]
    return err


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("parsort")
    ap.add_argument("--sort", default="sort")
    ap.add_argument("--cases", type=int, default=500)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--locales", default="C,C.UTF-8")
    ap.add_argument("--keep", default="/tmp/parsort-fail")
    ap.add_argument("--threads", default="", help="comma list of --parallel values to add")
    ap.add_argument("--extra", default="", help="extra args for parsort only (e.g. '-S 1k')")
    ap.add_argument("--max-fail", type=int, default=20)
    a = ap.parse_args()

    r = random.Random(a.seed)
    locales = a.locales.split(",")
    threads = [t for t in a.threads.split(",") if t]
    extra = shlex.split(a.extra)
    import shutil
    import tempfile
    global WORK
    work = tempfile.mkdtemp(prefix="parsort-difftest-")   # removed at the end
    WORK = work
    fails = 0
    stats = {"pass": 0, "fail": 0, "err-both": 0}
    for case in range(a.cases):
        nul_mode = r.random() < 0.12
        data = rnd_input(r, nul_mode)
        args = rnd_args(r, nul_mode)
        loc = r.choice(locales)
        env = dict(os.environ)
        for k in list(env):
            if k.startswith("LC_") or k == "LANG":
                del env[k]
        env["LC_ALL"] = loc
        pargs = list(args) + extra
        if threads:
            pargs += ["--parallel", r.choice(threads)]
        files = None
        mode = r.random()
        has_check = any(x in ("-c", "-C", "--check=quiet") for x in args)
        if mode < 0.35 and not has_check:
            # input as 1-3 files (random split; files may be empty or lack the
            # final delimiter); 1/3 of these: -m on files pre-sorted by GNU sort
            eol = b"\0" if nul_mode else b"\n"
            parts = data.split(eol)
            nf = r.randint(1, 3)
            cuts = sorted(r.randint(0, len(parts)) for _ in range(nf - 1))
            chunks, prev = [], 0
            for c in cuts + [len(parts)]:
                chunks.append(eol.join(parts[prev:c]))
                prev = c
            tdir = work
            for old in os.listdir(tdir):
                os.unlink(os.path.join(tdir, old))
            files = []
            merge = mode < 0.12
            for fi, ch in enumerate(chunks):
                fn = os.path.join(tdir, "in%d" % fi)
                if merge:
                    gs = run(a.sort, args, ch, env)
                    ch = gs[1]
                elif ch and r.random() < 0.7:
                    ch += eol
                with open(fn, "wb") as f:
                    f.write(ch)
                files.append(fn)
            if merge:
                args = args + ["-m"]
                pargs = pargs + ["-m"]
            data = b""
        g = run(a.sort, args, data, env, files)
        p = run(a.parsort, pargs, data, env, files)
        ok = (g[0] == p[0] and g[1] == p[1])
        if ok and g[0] == 1:   # -c disorder message must match too
            ok = norm_stderr(g[2], a.sort) == norm_stderr(p[2], a.parsort)
        if g[0] == 2 and p[0] == 2:
            stats["err-both"] += 1
        if ok:
            stats["pass"] += 1
            continue
        stats["fail"] += 1
        fails += 1
        # everything needed to understand and reproduce the failure
        d = os.path.join(a.keep, "case-%d" % case)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "stdin"), "wb") as f:
            f.write(data)
        fnames = []
        if files:
            for fi, fn in enumerate(files):
                shutil.copy(fn, os.path.join(d, "in%d" % fi))
                fnames.append("in%d" % fi)
        LIM = 1 << 20
        for nm, res in (("gnu", g), ("parsort", p)):
            with open(os.path.join(d, nm + ".out"), "wb") as f:
                f.write(res[1][:LIM])
            with open(os.path.join(d, nm + ".err"), "wb") as f:
                f.write(res[2][:LIM])
            with open(os.path.join(d, nm + ".rc"), "w") as f:
                f.write("%d\n" % res[0])
        penv = {k: v for k, v in env.items()
                if k.startswith("PARSORT_") or k in ("LC_ALL", "TMPDIR", "LOCPATH", "OMP_NUM_THREADS")}
        envs = " ".join("%s=%s" % (k, shlex.quote(v)) for k, v in sorted(penv.items()))
        q = lambda l: " ".join(shlex.quote(x) for x in l)
        inp = q(fnames) if files else "< stdin"
        with open(os.path.join(d, "repro.sh"), "w") as f:
            f.write("#!/bin/sh\n# run from this directory; compares parsort with GNU sort\n"
                    "PARSORT=${PARSORT:-parsort}; SORT=${SORT:-sort}\n"
                    "env %s \"$PARSORT\" %s %s > parsort.now; echo \"parsort rc=$?\"\n"
                    "env %s \"$SORT\" %s %s > gnu.now; echo \"gnu rc=$?\"\n"
                    "cmp parsort.now gnu.now && echo SAME\n" % (envs, q(pargs), inp, envs, q(args), inp))
        os.chmod(os.path.join(d, "repro.sh"), 0o755)
        with open(os.path.join(d, "info.txt"), "w") as f:
            f.write("gnu:     %s %s\nparsort: %s %s\nenv: %s\ngnu rc=%d parsort rc=%d\n" %
                    (a.sort, q(args), a.parsort, q(pargs), envs, g[0], p[0]))
            if env.get("TMPDIR"):
                f.write("TMPDIR listing after the run (parsort* files, max 200):\n")
                k = 0
                for root, _, fs in os.walk(env["TMPDIR"]):
                    for x in fs:
                        if x.startswith("parsort") and k < 200:
                            f.write("  %s\n" % os.path.join(root, x))
                            k += 1
        print("FAIL case %d: %s sort %s  (gnu rc=%d, parsort rc=%d)  -> %s/" %
              (case, envs, q(args), g[0], p[0], d))
        if g[0] != p[0]:
            print("   gnu stderr: %r\n   par stderr: %r" % (g[2][:200], p[2][:200]))
        if fails >= a.max_fail:
            break
    shutil.rmtree(work, ignore_errors=True)
    print("difftest: seed=%d cases=%d pass=%d fail=%d (both-error=%d)" %
          (a.seed, stats["pass"] + stats["fail"], stats["pass"], stats["fail"], stats["err-both"]))
    sys.exit(1 if stats["fail"] else 0)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        # subprocess.run() kills the running child on KeyboardInterrupt; then
        # die *by SIGINT* so that the calling shell stops too (bash ignores
        # its own SIGINT if the child exits normally)
        import shutil
        import signal
        if WORK:
            shutil.rmtree(WORK, ignore_errors=True)
        sys.stderr.write("difftest: interrupted\n")
        signal.signal(signal.SIGINT, signal.SIG_DFL)
        os.kill(os.getpid(), signal.SIGINT)
