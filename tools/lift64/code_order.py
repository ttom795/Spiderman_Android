#!/usr/bin/env python3
"""Link order for libmain.so from profiler runs (0.1.135+, core/prof.c code_dump).

The log of a profiler run (core/prof.c, rt64_prof_start) holds, at 3, 6 and 10 minutes:
  profile: code in use so far: ... ; F game functions sampled ...
  profile: code pages k/K: <base64>      (ignored since 0.1.137: Android's mincore() reports every page of
                                          libmain.so as in memory, so this bitmap is always full)
  profile: hot functions k/K: <base64>   uint32 LE (guest address - 0x140000000), most samples first

Usage: code_order.py ORDER_OUT NM_OUTPUT LOG [LOG ...]
  NM_OUTPUT = `llvm-nm -n --defined-only` of any unstripped libmain.so of these sources
  (android/app/build/intermediates/cxx/Release/*/obj/arm64-v8a/libmain.so), used to skip names that no
  longer exist. The game functions of the first log come first (most sampled first), then those only the
  later logs saw. ORDER_OUT gets one symbol per line for lld's --symbol-ordering-file, between the runtime's
  markers rt64_hot_code_begin and rt64_hot_code_end (core/prof.c keeps the code between them read in).
"""
import base64, re, sys


def hot_list(lines):
    """the hot function list of the last complete dump in a log"""
    part_re = re.compile(r"profile: hot functions (\d+)/(\d+): (\S*)")
    dumps, cur = [], None
    for ln in lines:
        m = part_re.search(ln)
        if not m:
            continue
        k, n, data = int(m.group(1)), int(m.group(2)), m.group(3)
        if k == 1:
            cur = {"n": n, "parts": {}}
            dumps.append(cur)
        if cur is not None and cur["n"] == n:
            cur["parts"][k] = data
    for d in reversed(dumps):
        if len(d["parts"]) == d["n"]:
            raw = b"".join(base64.b64decode(d["parts"][k]) for k in sorted(d["parts"]))
            return [0x140000000 + int.from_bytes(raw[i:i + 4], "little") for i in range(0, len(raw) - 3, 4)]
    return None


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        sys.exit(2)
    out, nmf, logs = sys.argv[1], sys.argv[2], sys.argv[3:]
    syms = []
    for ln in open(nmf):
        p = ln.split()
        if len(p) == 3 and p[1] in "tT":
            syms.append((int(p[0], 16), p[2]))
    syms.sort()
    size = {syms[k][1]: syms[k + 1][0] - syms[k][0] for k in range(len(syms) - 1)}
    order, seen, missing = [], set(), 0
    for log in logs:
        hot = hot_list(open(log, errors="replace").read().splitlines())
        if hot is None:
            sys.exit("%s: no complete hot function list (was the profiler on, and did the run last 3 minutes?)" % log)
        for va in hot:
            n = "f_%X" % va
            if n in seen:
                continue
            if n not in size:
                missing += 1
                continue
            order.append(n); seen.add(n)
    with open(out, "w") as f:
        f.write("rt64_hot_code_begin\n" + "\n".join(order) + "\nrt64_hot_code_end\n")
    print("order file: %d game functions, %.1f MB of code (%d names not in this build)" %
          (len(order), sum(size.get(n, 0) for n in order) / 1048576, missing))


if __name__ == "__main__":
    main()
