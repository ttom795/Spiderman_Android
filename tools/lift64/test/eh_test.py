#!/usr/bin/env python3
"""Driver for test/eh_harness.c: lifts what a test reaches, builds, runs, repeats.

  eh_test.py EXE OUTDIR seh|cxx|rethrow  run a test; functions are added as the run
                                      asks for them (exit 3 + OUTDIR/need)
  eh_test.py EXE OUTDIR unwind N SEED [all|fpreg]
                                      RtlVirtualUnwind against N random functions
                                      (fpreg: only ones with a frame register)

Each lifted function is its own .c/.o in OUTDIR/fn (kept between runs), so a
rebuild only compiles what is new. Python runs with -I; the exe is only data.
"""
import os, sys, re, random, subprocess, struct, concurrent.futures as cf

HERE = os.path.dirname(os.path.abspath(__file__))
LIFT = os.path.dirname(HERE)
sys.path.insert(0, LIFT)
import lift64  # noqa: E402

CC = os.environ.get("CC", "clang")
CFLAGS = ["-O1", "-w", "-fno-strict-aliasing", "-I" + LIFT]

ROOTS = {
    # the thread-naming function, its __C_specific_handler
    "seh": [0x141CAB540, 0x143640064],
    # try { return f(); } catch (...) { return 0; }, _CxxThrowException, __CxxFrameHandler4
    "cxx": [0x14363794C, 0x14363EF0C, 0x14363DF5C],
    # the same, with f = a container resize whose catch (...) frees and rethrows
    "rethrow": [0x14363794C, 0x141C6B5D0, 0x14363EF0C, 0x14363DF5C],
}
STUBS = {"cxx": {0x141C2B450, 0x14363E700}, "rethrow": {0x141C2B450, 0x14363E700},
         "seh": {0x141C2B450, 0x14363E700}}       # defined by the harness


def setup(im, out):
    os.makedirs(os.path.join(out, "fn"), exist_ok=True)
    with open(os.path.join(out, "image.bin"), "wb") as f:
        f.write(bytes(im.img))
    with open(os.path.join(out, "image.base"), "w") as f:
        f.write("%d %d\n" % (im.base, len(im.img)))
    with open(os.path.join(out, "imports.txt"), "w") as f:
        for iat, name in sorted(im.imports.items()):
            f.write("%x %s\n" % (iat, name))


def lift_one(L, out, va):
    c = os.path.join(out, "fn", "f_%X.c" % va)
    if not os.path.exists(c):
        code, _ = L.lift_func(va)
        callees = sorted(set(int(x, 16) for x in re.findall(r"\bf_([0-9A-F]+)\(c\)", code)) - {va})
        with open(c, "w") as f:
            f.write('#include "x64.h"\n')
            f.write("".join("void f_%X(CPU *c);\n" % t for t in callees))
            f.write(code + "\n")
    src = open(c).read()
    return sorted(set(int(x, 16) for x in re.findall(r"\bf_([0-9A-F]+)\(c\)", src)) - {va})


def compile_one(out, va):
    c = os.path.join(out, "fn", "f_%X.c" % va)
    o = c[:-2] + ".o"
    if not os.path.exists(o) or os.path.getmtime(o) < os.path.getmtime(c):
        subprocess.run([CC] + CFLAGS + ["-c", c, "-o", o], check=True)
    return o


def build(im, L, out, funcs, stubs, extra_src=()):
    # direct-call closure (minus the harness's stubs)
    todo, done = list(funcs), set()
    while todo:
        va = todo.pop()
        if va in done or va in stubs:
            continue
        done.add(va)
        for t in lift_one(L, out, va):
            if t not in done and t not in stubs:
                todo.append(t)
    with cf.ThreadPoolExecutor(2) as ex:
        objs = list(ex.map(lambda v: compile_one(out, v), sorted(done)))
    table = os.path.join(out, "table.c")
    with open(table, "w") as f:
        f.write('#include "x64.h"\ntypedef struct { uint64_t va; void (*fn)(CPU *); } LiftedFn;\n')
        f.write("".join("void f_%X(CPU *c);\n" % v for v in sorted(done)))
        f.write("const LiftedFn g_lifted[] = {\n%s};\n" % "".join("  { 0x%Xull, f_%X },\n" % (v, v) for v in sorted(done)))
        f.write("const int g_nlifted = %d;\n" % len(done))
    exe = os.path.join(out, "eh_harness")
    subprocess.run([CC, "-O1", "-g", "-w", "-I" + LIFT, os.path.join(HERE, "eh_harness.c"),
                    os.path.join(LIFT, "rt", "eh.c"), table] + list(extra_src) + objs + ["-lm", "-no-pie", "-o", exe],
                   check=True)
    return exe, len(done)


def run_test(im, L, out, test):
    funcs = set(ROOTS[test])
    stubs = STUBS.get(test, set())
    for it in range(60):
        for fn in ("need", "missing"):
            p = os.path.join(out, fn)
            if os.path.exists(p):
                os.remove(p)
        exe, n = build(im, L, out, funcs, stubs)
        r = subprocess.run([exe, out, test], capture_output=True, text=True, timeout=120)
        sys.stdout.write(r.stdout)
        if r.returncode == 3:
            need = [int(x, 16) for x in open(os.path.join(out, "need")).read().split()]
            print("  (%d functions lifted) run %d needs %s" % (n, it, " ".join("%X" % v for v in need)))
            funcs |= set(need)
            continue
        if r.returncode == 5:
            print("  missing import:", open(os.path.join(out, "missing")).read().strip())
        sys.stdout.write(r.stderr[-3000:])
        print("  %s: exit %d with %d functions lifted" % (test, r.returncode, n))
        return r.returncode
    return 1


def frame_reg_funcs(im):
    """.pdata functions whose unwind info uses a frame register (UWOP_SET_FPREG)"""
    d = im.pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
    out = set()
    for k in range(d.Size // 12):
        b, e, u = struct.unpack_from("<III", im.img, d.VirtualAddress + 12 * k)
        if b and im.img[u + 3] & 15:
            out.add(im.base + b)
    return out


def run_unwind(im, L, out, n, seed, kind="all"):
    """functions whose first call (before any branch) is a direct call: the probe replaces that callee"""
    rnd = random.Random(seed)
    order = list(im.order)
    if kind == "fpreg":
        fr = frame_reg_funcs(im)
        order = [v for v in order if v in fr]
    rnd.shuffle(order)
    picked, probes = [], set()
    for va in order:
        if len(picked) >= n:
            break
        a, ok = va, False
        for _ in range(200):
            i = im.insn(a)
            if not i:
                break
            if i.mnemonic == "call":
                if i.operands[0].type == lift64.x86.X86_OP_IMM:
                    t = i.operands[0].imm
                    ok = t not in picked and t != va and im.in_exec(t)
                    callee = t
                break
            if i.mnemonic.startswith("j") or i.mnemonic in ("ret", "int3", "ud2"):
                break
            a += i.size
        if ok and va not in probes:
            picked.append(va)
            probes.add(callee)
    picked = [v for v in picked if v not in probes]
    with open(os.path.join(out, "unwind_funcs.txt"), "w") as f:
        f.write("".join("%x\n" % v for v in picked))
    # lift the picked functions alone; every function they call is a probe (only
    # the first call is ever reached: the probe stops the run there)
    objs, callees = [], set()
    for va in picked:
        callees |= set(lift_one(L, out, va))
    with cf.ThreadPoolExecutor(2) as ex:
        objs = list(ex.map(lambda v: compile_one(out, v), picked))
    callees = callees - set(picked) - {0x141C2B450, 0x14363E700}       # the harness defines those
    probe_c = os.path.join(out, "probes.c")
    with open(probe_c, "w") as f:
        f.write('#include "x64.h"\nvoid eh_probe(CPU *c);\n')
        f.write("".join("void f_%X(CPU *c) { eh_probe(c); }\n" % t for t in sorted(callees)))
    table = os.path.join(out, "table.c")
    with open(table, "w") as f:
        f.write('#include "x64.h"\ntypedef struct { uint64_t va; void (*fn)(CPU *); } LiftedFn;\n')
        f.write("".join("void f_%X(CPU *c);\n" % v for v in sorted(picked)))
        f.write("const LiftedFn g_lifted[] = {\n%s};\n" % "".join("  { 0x%Xull, f_%X },\n" % (v, v) for v in sorted(picked)))
        f.write("const int g_nlifted = %d;\n" % len(picked))
    exe = os.path.join(out, "eh_harness_unwind")
    subprocess.run([CC, "-O1", "-g", "-w", "-I" + LIFT, os.path.join(HERE, "eh_harness.c"),
                    os.path.join(LIFT, "rt", "eh.c"), table, probe_c] + objs + ["-lm", "-no-pie", "-o", exe], check=True)
    r = subprocess.run([exe, out, "unwind"], capture_output=True, text=True, timeout=600)
    sys.stdout.write(r.stdout + r.stderr[-2000:])
    print("  unwind: %d functions picked" % len(picked))
    return r.returncode


def main():
    exe, out, test = sys.argv[1], sys.argv[2], sys.argv[3]
    im = lift64.Image(exe)
    L = lift64.Lifter(im)
    setup(im, out)
    if test == "unwind":
        n = int(sys.argv[4]) if len(sys.argv) > 4 else 200
        seed = int(sys.argv[5]) if len(sys.argv) > 5 else 1
        kind = sys.argv[6] if len(sys.argv) > 6 else "all"
        sys.exit(run_unwind(im, L, out, n, seed, kind))
    sys.exit(run_test(im, L, out, test))


if __name__ == "__main__":
    main()
