#!/usr/bin/env python3
"""Lift a whole PE image for a device build (no on-demand lifting there).

  liftall.py EXE OUTDIR [--jobs 2] [--per-file 240]

Writes OUTDIR/fn_XXXXX.c (one per 32 KB window of the image), OUTDIR/tables.c (VA ->
function table the runtime's rt_call searches) and OUTDIR/liftall.log.

Which functions:
  1. every root function in .pdata (chained cold parts are merged by the lifter);
  2. every direct call / tail-call target they reach (leaf functions have no
     .pdata on x64), transitively;
  3. code pointers stored in the image's data (vtables, callback tables,
     constructor lists) that don't land inside a function already known:
     those are leaf functions only reached indirectly.
A function that fails to lift, or is referenced but not lifted, gets a stub
that calls rt_call(c, va): on the device that traps with the address in log.txt.
"""
import sys, os, re, struct, argparse, time, collections, bisect
from multiprocessing import Pool

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import lift64  # noqa: E402

CALL_RE = re.compile(r"\bf_([0-9A-F]+)\(c\)")
# code addresses taken with a RIP-relative lea (function pointers passed as arguments, e.g. to the
# CRT's array constructor iterator, which calls them through Control Flow Guard): never in a data table
LEA_RE = re.compile(r"lea \w+, \[rip [+-] 0x[0-9a-f]+\] \*/ \w+ = \(uint64_t\)\(0x([0-9A-F]+)ull\)")
_L = None


def _init(exe):
    global _L
    _L = lift64.Lifter(lift64.Image(exe))


def _lift(va):
    try:
        code, _ = _L.lift_func(va)
    except Exception as e:  # noqa: BLE001
        return va, None, str(e)
    return va, code, None


def reloc_slots(im):
    """RVAs of every 64-bit absolute pointer in the image (base relocations, type DIR64)."""
    d = im.pe.OPTIONAL_HEADER.DATA_DIRECTORY[5]
    out, off, end = [], d.VirtualAddress, d.VirtualAddress + d.Size
    while off + 8 <= end:
        page, size = struct.unpack_from("<II", im.img, off)
        if size < 8: break
        for k in range(8, size, 2):
            e = struct.unpack_from("<H", im.img, off + k)[0]
            if e >> 12 == 10: out.append(page + (e & 0xFFF))   # IMAGE_REL_BASED_DIR64
        off += size
    return out


def data_code_pointers(im, ranges_sorted):
    """Stored code pointers (from the relocation table, so only real pointers) in
    non-executable sections that point at an executable address which is not
    inside a known function, or is a known function's start."""
    starts = [a for a, _ in ranges_sorted]
    base, img = im.base, im.img
    exec_ranges = [(base + a, base + b) for a, b in im.exec_ranges]
    out = set()
    for rva in reloc_slots(im):
        v = struct.unpack_from("<Q", img, rva)[0]       # (pointers stored in code, mov r64,imm64, count too)
        if not any(x <= v < y for x, y in exec_ranges):
            continue
        i = bisect.bisect_right(starts, v) - 1
        if i >= 0 and ranges_sorted[i][0] <= v < ranges_sorted[i][1] and v != ranges_sorted[i][0]:
            continue                            # inside a known function
        out.add(v)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe"); ap.add_argument("out")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--per-file", type=int, default=240)
    ap.add_argument("--prefix", default="rt64", help="table symbols: PREFIX_funcs / PREFIX_nfuncs (another module: e.g. bink)")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    logf = open(os.path.join(a.out, "liftall.log"), "w")
    t0 = time.time()

    def log(m):
        line = "[liftall %7.1fs] %s" % (time.time() - t0, m)
        print(line, flush=True); logf.write(line + "\n"); logf.flush()

    im = lift64.Image(a.exe)
    roots = list(im.order)
    # function extents from .pdata (begin, end) as VAs, for the data-pointer filter
    ranges = sorted(set(piece for pieces in im.groups.values() for piece in pieces))
    extra = data_code_pointers(im, ranges) - set(roots)
    # exports and the entry point: a DLL's leaf exports have no .pdata entry and nothing in the
    # image calls them (BinkGetError, BinkSetVolume...)
    import pefile
    im.pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
    exec_rva = lambda r: any(x <= r < y for x, y in im.exec_ranges)
    ents = [im.pe.OPTIONAL_HEADER.AddressOfEntryPoint]
    if hasattr(im.pe, "DIRECTORY_ENTRY_EXPORT"):
        ents += [e.address for e in im.pe.DIRECTORY_ENTRY_EXPORT.symbols if e.address and not e.forwarder]
    extra |= {im.base + r for r in ents if r and exec_rva(r)} - set(roots)
    log("%d .pdata functions, %d more code pointers in data" % (len(roots), len(extra)))

    # Code is kept zlib-compressed in memory (2 GB of C is ~10x smaller), then written in address
    # order so the same function always lands in the same file; files whose text is unchanged are
    # not rewritten, so a small lifter change only recompiles the files it touched.
    import zlib
    lifted, failed, code_z = {}, {}, {}
    exec_va = [(im.base + x, im.base + y) for x, y in im.exec_ranges]
    in_exec = lambda t: any(x <= t < y for x, y in exec_va)
    n_lea = [0]
    todo = collections.deque(roots + sorted(extra)); seen = set(todo)
    with Pool(a.jobs, initializer=_init, initargs=(a.exe,)) as pool:
        while todo:
            batch = [todo.popleft() for _ in range(min(len(todo), 4000))]
            for va, code, err in pool.imap_unordered(_lift, batch, chunksize=64):
                if code is None:
                    failed[va] = err; continue
                callees = set(int(x, 16) for x in CALL_RE.findall(code)) - {va}
                lifted[va] = callees
                code_z[va] = zlib.compress(code.encode(), 3)
                for c in callees:
                    if c not in seen: seen.add(c); todo.append(c)
                for x in LEA_RE.findall(code):            # taken code addresses: indirect-call targets
                    t = int(x, 16)
                    if t not in seen and t != va and in_exec(t): seen.add(t); todo.append(t); n_lea[0] += 1
            log("lifted %d, failed %d, queued %d" % (len(lifted), len(failed), len(todo)))
    for va, e in sorted(failed.items())[:50]:
        log("lift failed %#x: %s" % (va, e))
    # Files cover fixed 32 KB windows of the image (about 270 functions each), so adding or changing a
    # function only changes the file of its window: incremental device rebuilds stay small.
    order = sorted(lifted)
    buckets = collections.OrderedDict()
    for v in order: buckets.setdefault((v - im.base) >> 15, []).append(v)
    nfiles = rewritten = 0
    keep = set()
    for key, chunk in buckets.items():
        parts = [lift64.PRELUDE]
        for v in chunk:
            parts.append("".join("void f_%X(CPU *c);\n" % x for x in sorted(lifted[v] | {v})))
            parts.append(zlib.decompress(code_z[v]).decode() + "\n")
        text = "".join(parts)
        name = "fn_%05X.c" % key; keep.add(name)
        p = os.path.join(a.out, name)
        old = open(p).read() if os.path.exists(p) else None
        if old != text:
            open(p, "w").write(text); rewritten += 1
        nfiles += 1
    for x in os.listdir(a.out):                       # files of windows that no longer have functions
        if x.startswith("fn_") and x.endswith(".c") and x not in keep: os.remove(os.path.join(a.out, x))
    log("%d of %d files changed; %d functions found through lea-taken addresses" % (rewritten, nfiles, n_lea[0]))
    vas = sorted(lifted)
    referenced = set()
    for cs in lifted.values(): referenced |= cs
    stubs = sorted(referenced - set(vas))
    import io
    with io.StringIO() as f:
        f.write('#include "x64.h"\n#include <stddef.h>\n')
        f.write("typedef struct { uint64_t va; void (*fn)(CPU *); } RtFunc;\n")
        f.write("".join("void f_%X(CPU *c);\n" % v for v in vas))
        for v in stubs:   # referenced but not lifted (lift failed): rt_call traps with the address
            f.write("void f_%X(CPU *c) { rt_call(c, 0x%Xull); }\n" % (v, v))
        f.write("const RtFunc %s_funcs[] = {\n" % a.prefix)
        f.write("".join("    { 0x%Xull, f_%X },\n" % (v, v) for v in vas))
        f.write("    { 0, NULL } };\nconst size_t %s_nfuncs = %d;\n" % (a.prefix, len(vas)))
        tt = f.getvalue()
    tp = os.path.join(a.out, "tables.c")
    if not os.path.exists(tp) or open(tp).read() != tt:
        open(tp, "w").write(tt)
    total = sum(os.path.getsize(os.path.join(a.out, x)) for x in os.listdir(a.out) if x.endswith(".c"))
    log("done: %d functions in %d files (%.0f MB of C), %d stubs, %d failed"
        % (len(vas), nfiles, total / 1e6, len(stubs), len(failed)))


if __name__ == "__main__":
    main()
