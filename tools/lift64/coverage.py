"""Lift a random sample of .pdata functions and report unsupported instructions.
usage: coverage.py EXE [N] [SEED] [--c OUT.c]"""
import sys, os, random, time, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lift64
exe = sys.argv[1]; n = int(sys.argv[2]) if len(sys.argv) > 2 else 5000
seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
cout = sys.argv[sys.argv.index("--c") + 1] if "--c" in sys.argv else None
t0 = time.time()
im = lift64.Image(exe)
print("pdata entries %d, functions after merging chained entries %d (%.1fs)" % (im.n_pdata, len(im.groups), time.time() - t0))
random.seed(seed)
sample = random.sample(im.order, n)
L = lift64.Lifter(im)
ninsn = nfunc_ok = nbytes = ntables = nleaders = 0
bodies = []
t1 = time.time()
for s in sample:
    before = sum(L.unsupported.values())
    code, fn = L.lift_func(s)
    ninsn += len(fn.insns); nbytes += len(code); ntables += len(fn.tables)
    if sum(L.unsupported.values()) == before:
        nfunc_ok += 1
    if cout:
        bodies.append(code)
dt = time.time() - t1
bad = sum(L.unsupported.values())
print("sample: %d functions, %d instructions, %d jump tables" % (n, ninsn, ntables))
print("supported: %.3f%% of instructions; %.2f%% of functions lift with no unsupported instruction"
      % (100.0 * (ninsn - bad) / ninsn, 100.0 * nfunc_ok / n))
print("C output: %.1f bytes/instruction; lift time %.2f ms/function" % (nbytes / ninsn, 1000 * dt / n))
print("indirect jmps without a recovered jump table: %d" % L.untabled)
print("leaf functions found through calls (no .pdata): %d" % len(im.extra))
print("unsupported (count):")
for k, v in L.unsupported.most_common(40):
    print("  %6d  %s" % (v, k))
if cout:
    decl = sorted(set(sample) | L.calls)
    open(cout, "w").write(lift64.PRELUDE + "\n".join("void f_%X(CPU *c);" % d for d in decl) + "\n" + "\n".join(bodies) + "\n")
