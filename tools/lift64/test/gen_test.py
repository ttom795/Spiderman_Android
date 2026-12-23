"""Pick self-contained leaf functions, lift them, and write the host test inputs:
  lifted.c   the lifted functions + a table {va, fn, name}
  image.bin  the PE image as mapped in memory (loaded at ImageBase by harness.c)
usage: gen_test.py EXE OUTDIR [N] [SEED] [MIN_INSNS]"""
import sys, os, random
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import lift64
from capstone import x86
exe, outd = sys.argv[1], sys.argv[2]
want = int(sys.argv[3]) if len(sys.argv) > 3 else 60
seed = int(sys.argv[4]) if len(sys.argv) > 4 else 5
min_insns = int(sys.argv[5]) if len(sys.argv) > 5 else 3
im = lift64.Image(exe)
L = lift64.Lifter(im)
BAD = {"call", "syscall", "rdtsc", "cpuid", "int", "int3", "ud2", "hlt", "xgetbv", "rcpps", "rcpss", "rsqrtps", "rsqrtss"}
random.seed(seed)
cands = random.sample(im.order, 40000)
picked = []
for s in cands:
    fn = lift64.Func(im, s)
    ins = list(fn.insns.values())
    if not (min_insns <= len(ins) <= 400) or fn.tables:
        continue
    ok = True
    for i in ins:
        mn = i.mnemonic
        if mn in BAD or mn.startswith("lock") or mn.startswith("v") or "gs:" in i.op_str or "fs:" in i.op_str:
            ok = False; break
        if mn == "jmp" or mn in lift64.JCC:
            o = i.operands[0]
            if o.type != x86.X86_OP_IMM or not fn.inside(o.imm):
                ok = False; break
    if not ok:
        continue
    before = sum(L.unsupported.values())
    code, _ = L.lift_func(s)
    if sum(L.unsupported.values()) != before or "rt_call" in code:
        continue
    picked.append((s, code, len(ins)))
    if len(picked) >= want:
        break
with open(os.path.join(outd, "lifted.c"), "w") as f:
    f.write(lift64.PRELUDE)
    for s, _, _ in picked:
        f.write("void f_%X(CPU *c);\n" % s)
    for _, code, _ in picked:
        f.write(code + "\n")
    f.write("typedef struct { uint64_t va; void (*fn)(CPU *); int ninsn; } LiftedFn;\n")
    f.write("const LiftedFn g_lifted[] = {\n" + "".join("  {0x%Xull, f_%X, %d},\n" % (s, s, n) for s, _, n in picked) + "};\n")
    f.write("const int g_nlifted = %d;\n" % len(picked))
with open(os.path.join(outd, "image.bin"), "wb") as f:
    f.write(im.img)
with open(os.path.join(outd, "image.base"), "w") as f:
    f.write("%d %d\n" % (im.base, len(im.img)))
print("picked %d functions (%d instructions)" % (len(picked), sum(n for _, _, n in picked)))
