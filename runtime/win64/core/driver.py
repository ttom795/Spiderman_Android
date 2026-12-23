"""Host start-up driver: lift, build and run Spider-Man.exe's start-up on this
x86-64 Linux machine, growing the set of lifted functions on demand.

    python3 -I runtime/win64/core/driver.py Spider-Man.exe WORKDIR [--rounds N] [--batch N]

Each round:
  1. lift the functions still wanted (breadth-first along direct calls, at most
     --batch new ones per round) into WORKDIR/fn/f_<VA>.c, one file each, and
     compile each once to an object (cached across rounds and runs);
  2. write the function table (rt64_funcs) and stubs for direct-call targets
     not lifted yet (a stub asks for its own address: rt_call -> exit 3);
  3. link with the runtime and run it. Exit 3 (RT64_EXIT_NEED) adds the
     addresses it asked for and loops; exit 5 (RT64_EXIT_MISSING) stops with
     the import that has no implementation; anything else stops.
The run log is WORKDIR/run.log; the shims hit, in order, are in WORKDIR/shims.txt.
"""
import bisect, sys, os, re, subprocess, argparse, collections, time, glob
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
WIN64 = os.path.dirname(HERE)
ROOT = os.path.dirname(os.path.dirname(WIN64))
LIFT = os.path.join(ROOT, "tools", "lift64")
sys.path.insert(0, LIFT)
import lift64  # noqa: E402

CC = os.environ.get("CC", "clang")
CFLAGS = ["-O1", "-w", "-fno-strict-aliasing", "-I" + LIFT]
RT_CFLAGS = ["-O1", "-g", "-w", "-D_GNU_SOURCE", "-DK32_INTERNAL", "-I" + WIN64, "-I" + LIFT, "-pthread"]
# RT64_GPU=1: SDL windows, the D3D11/DXGI bridge and the host dxvk build (tools/dxvkhost,
# RT64_DXVK_BUILD, default /home/claude/work/dxvkhost), run under Xvfb on lavapipe.
GPU = bool(os.environ.get("RT64_GPU"))
DXVK_BUILD = os.environ.get("RT64_DXVK_BUILD", "/home/claude/work/dxvkhost")
DXVK_INC = os.path.join(os.path.dirname(os.path.dirname(WIN64)), "android", "app", "jni", "dxvk", "include", "native")
def sdl_flags(kind):
    try: return subprocess.run(["sdl2-config", "--" + kind], capture_output=True, text=True, check=True).stdout.split()
    except Exception: return []
if GPU: RT_CFLAGS += ["-DU32_SDL"] + sdl_flags("cflags")
BRIDGE_CFLAGS = ["-O1", "-g", "-w", "-std=gnu11", "-isystem", DXVK_INC, "-isystem", os.path.join(DXVK_INC, "windows"),
                 "-isystem", os.path.join(DXVK_INC, "directx")]
# D3D12: vkd3d-proton's headers (copied into vkd3d_inc) and its x86-64 build (tools/vkd3d/build.sh)
VKD3D_HOST = os.environ.get("RT64_VKD3D_DIR", "/home/claude/work/vkd3d-host-libs")
VK_INC = os.environ.get("RT64_VK_INC", "/home/claude/work/vkd3d/khronos/Vulkan-Headers/include")
D3D12_CFLAGS = ["-O1", "-g", "-w", "-std=gnu11", "-I" + os.path.join(WIN64, "vkd3d_inc"), "-I" + WIN64, "-I" + LIFT,
                "-isystem", VK_INC] + sdl_flags("cflags")
CALL_RE = re.compile(r"\bf_([0-9A-F]+)\(c\)")


def runtime_sources():
    srcs = [s for s in sorted(glob.glob(os.path.join(HERE, "*.c"))) if os.path.basename(s) != "main_android.c"]  # phone entry point
    for pat in ("vreg.c", "stub_*.c", "dynload.c", "k32_*.c", "d3dcompile.c", "bcrypt.c", "ole.c", "mmdevice.c",
                "user32*.c", "rawinput.c", "xinput.c", "ds4.c", "game_*.c"):
        srcs += sorted(glob.glob(os.path.join(WIN64, pat)))
    srcs += sorted(glob.glob(os.path.join(LIFT, "rt", "*.c")))     # exceptions (eh.c)
    if GPU: srcs += [os.path.join(WIN64, n) for n in ("d3d11_bridge.c", "d3d11_thunks.c", "d3d12_bridge.c", "d3d12_thunks.c", "d3d12_sync.c")]
    blobs = os.path.join(WIN64, "..", "..", "gen64", "d3dc_quad_blobs.c")     # precompiled Quad* shaders, as on the phone
    if os.path.exists(blobs): srcs.append(os.path.abspath(blobs))
    # recompiled DLLs (tools/lift64/liftall.py --prefix bink ... gen64/bink), as on the phone
    srcs += sorted(os.path.abspath(x) for x in glob.glob(os.path.join(WIN64, "..", "..", "gen64", "bink", "*.c")))
    return srcs


def build_runtime(work, log):
    """compile the runtime files; files that don't compile yet (other threads' work in progress) are left out"""
    od = os.path.join(work, "rt"); os.makedirs(od, exist_ok=True)
    objs, skipped = [], []
    jobs = []
    for s in runtime_sources():
        o = os.path.join(od, os.path.basename(s)[:-2] + ".o")
        deps = [s] + glob.glob(os.path.join(WIN64, "*.h")) + glob.glob(os.path.join(HERE, "*.h")) + [os.path.join(LIFT, "x64.h")] \
            + glob.glob(os.path.join(LIFT, "rt", "*.h"))
        if os.path.exists(o) and os.path.getmtime(o) >= max(os.path.getmtime(d) for d in deps):
            objs.append(o); continue
        jobs.append((s, o))
    def cc(j):
        s, o = j
        b = os.path.basename(s)
        flags = BRIDGE_CFLAGS if b.startswith("d3d11_") else D3D12_CFLAGS if b in ("d3d12_bridge.c", "d3d12_thunks.c") else RT_CFLAGS
        r = subprocess.run([CC] + flags + ["-c", s, "-o", o], capture_output=True, text=True)
        return s, o, r
    with ThreadPoolExecutor(2) as ex:
        for s, o, r in ex.map(cc, jobs):
            if r.returncode == 0: objs.append(o)
            else:
                skipped.append(os.path.basename(s))
                log("compile of %s failed (%d): %s" % (os.path.basename(s), r.returncode, (r.stderr or "").strip()[-400:]))
                if os.path.exists(o): os.remove(o)
    # a skipped file must not leave a stale object behind; objects of files that later stop compiling are dropped above
    objs = [o for o in objs if os.path.basename(o)[:-2] + ".c" not in skipped]
    if skipped: log("runtime files left out (do not compile yet): " + ", ".join(skipped))
    if os.environ.get("RT64_NO_K32"):
        objs = [o for o in objs if not os.path.basename(o).startswith("k32_")]
        log("kernel32 module left out (RT64_NO_K32)")
    # duplicate definitions between k32 work in progress and the core are resolved by registry priority,
    # but duplicate *symbols* would break the link: those files are dropped by link() on failure
    return objs


class Driver:
    def __init__(self, exe, work, batch):
        self.exe, self.work, self.batch = exe, work, batch
        self.fn_dir = os.path.join(work, "fn"); os.makedirs(self.fn_dir, exist_ok=True)
        self.t0 = time.time()
        self.logf = open(os.path.join(work, "driver.log"), "a")
        self.log("loading image")
        self.im = lift64.Image(exe)
        self.L = lift64.Lifter(self.im)
        self.lifted = {}          # va -> set of direct callees
        for f in glob.glob(os.path.join(self.fn_dir, "f_*.c")):
            va = int(os.path.basename(f)[2:-2], 16)
            self.lifted[va] = set(int(x, 16) for x in CALL_RE.findall(open(f).read())) - {va}
        self.wanted = collections.deque()
        self.failed = set()
        self.x64_mtime = os.path.getmtime(os.path.join(LIFT, "x64.h"))
        self.relift_if_lifter_changed()

    def relift_if_lifter_changed(self):
        """the lifter changed since these files were made: lift them again, rewriting only files whose text changed"""
        stamp = os.path.join(self.work, "lifter.stamp")
        newest = max(os.path.getmtime(os.path.join(LIFT, f)) for f in ("lift64.py", "x64.h"))
        if not self.lifted or (os.path.exists(stamp) and os.path.getmtime(stamp) >= newest): 
            open(stamp, "a").close(); os.utime(stamp, (newest, newest)); return
        self.log("lifter changed: lifting %d functions again" % len(self.lifted))
        changed = 0
        for va in sorted(self.lifted):
            try:
                code, _ = self.L.lift_func(va)
            except Exception as e:  # noqa: BLE001
                self.log("lift failed for %#x: %s" % (va, e)); continue
            callees = set(int(x, 16) for x in CALL_RE.findall(code)) - {va}
            text = lift64.PRELUDE + "".join("void f_%X(CPU *c);\n" % x for x in sorted(callees | {va})) + code + "\n"
            p = os.path.join(self.fn_dir, "f_%X.c" % va)
            if open(p).read() != text:
                open(p, "w").write(text); changed += 1
            self.lifted[va] = callees
        self.log("lifter changed: %d files differ" % changed)
        open(stamp, "a").close(); os.utime(stamp, (newest, newest))

    def log(self, msg):
        line = "[driver %6.1fs] %s" % (time.time() - self.t0, msg)
        print(line, flush=True); self.logf.write(line + "\n"); self.logf.flush()

    def in_exec(self, va):
        r = va - self.im.base
        return any(a <= r < b for a, b in self.im.exec_ranges)

    def table_of(self, va, cap=40000):
        """code pointers in the largest zero-bounded pointer table holding va (constructor lists, vtables)"""
        import struct
        img = self.im.img
        best = []
        i = img.find(struct.pack("<Q", va))
        while i >= 0:
            if i % 8 == 0 and not self.in_exec(self.im.base + i):
                lo = hi = i
                while lo >= 8 and struct.unpack_from("<Q", img, lo - 8)[0] and (i - lo) < cap * 8: lo -= 8
                while hi + 16 <= len(img) and struct.unpack_from("<Q", img, hi + 8)[0] and (hi - i) < cap * 8: hi += 8
                out = [v for v in (struct.unpack_from("<Q", img, k)[0] for k in range(lo, hi + 8, 8)) if self.in_exec(v)]
                if len(out) > len(best): best = out
            i = img.find(struct.pack("<Q", va), i + 1)
        return best

    def want(self, va):
        if va not in self.lifted and va not in self.failed and va not in self.wanted:
            self.wanted.appendleft(va)          # asked-for addresses first

    def lift_round(self):
        new = []
        queue = collections.deque(self.wanted); self.wanted.clear()
        seen = set(queue)
        while queue and len(new) < self.batch:
            va = queue.popleft()
            if va in self.lifted or va in self.failed: continue
            try:
                code, _ = self.L.lift_func(va)
            except Exception as e:  # noqa: BLE001
                self.log("lift failed for %#x: %s" % (va, e)); self.failed.add(va); continue
            callees = set(int(x, 16) for x in CALL_RE.findall(code)) - {va}
            decls = "".join("void f_%X(CPU *c);\n" % x for x in sorted(callees | {va}))
            with open(os.path.join(self.fn_dir, "f_%X.c" % va), "w") as f:
                f.write(lift64.PRELUDE + decls + code + "\n")
            self.lifted[va] = callees; new.append(va)
            for x in sorted(callees):
                if x not in self.lifted and x not in seen: queue.append(x); seen.add(x)
        for va in queue:                           # carry the rest to the next round
            if va not in self.lifted: self.wanted.append(va)
        return new

    def compile_fns(self):
        todo = []
        for va in self.lifted:
            c = os.path.join(self.fn_dir, "f_%X.c" % va); o = c[:-2] + ".o"
            if not os.path.exists(o) or os.path.getmtime(o) < max(os.path.getmtime(c), self.x64_mtime): todo.append((c, o))
        def cc(j):
            c, o = j
            r = subprocess.run([CC] + CFLAGS + ["-c", c, "-o", o], capture_output=True, text=True)
            return c, r
        bad = []
        with ThreadPoolExecutor(2) as ex:
            for c, r in ex.map(cc, todo):
                if r.returncode: bad.append(c); self.log("compile failed: %s\n%s" % (c, r.stderr[-600:]))
        return len(todo), bad

    def write_tables(self):
        lifted = sorted(self.lifted)
        referenced = set()
        for cs in self.lifted.values(): referenced |= cs
        stubs = sorted(referenced - set(lifted))
        p = os.path.join(self.work, "tables.c")
        with open(p, "w") as f:
            f.write('#include "x64.h"\n#include <stddef.h>\n')
            f.write("typedef struct { uint64_t va; void (*fn)(CPU *); } RtFunc;\n")
            f.write("".join("void f_%X(CPU *c);\n" % v for v in lifted))
            for v in stubs:     # not lifted yet: ask for it (rt_call finds no lifted code -> RT64_EXIT_NEED)
                f.write("void f_%X(CPU *c) { rt_call(c, 0x%Xull); }\n" % (v, v))
            f.write("const RtFunc rt64_funcs[] = {\n")
            f.write("".join("    { 0x%Xull, f_%X },\n" % (v, v) for v in lifted))
            f.write("    { 0, NULL } };\nconst size_t rt64_nfuncs = %d;\n" % len(lifted))
        o = p[:-2] + ".o"
        subprocess.run([CC] + CFLAGS + ["-c", p, "-o", o], check=True)
        return o, len(stubs)

    def link(self, rt_objs, tables_o):
        exe = os.path.join(self.work, "rt64_host")
        fn_objs = [os.path.join(self.fn_dir, "f_%X.o" % v) for v in sorted(self.lifted)]
        rsp = os.path.join(self.work, "objs.rsp")
        with open(rsp, "w") as f: f.write("\n".join(fn_objs + [tables_o]) + "\n")
        objs = list(rt_objs)
        while True:
            libs = ["-lm"]
            if GPU:
                d = os.path.join(DXVK_BUILD, "dxvk")
                libs = [os.path.join(d, "libdxvk_d3d11.so"), "-Wl,-rpath," + d] + sdl_flags("libs") + libs
            r = subprocess.run([CC, "-fuse-ld=lld", "-no-pie", "-pthread", "-o", exe] + objs + ["@" + rsp] + libs, capture_output=True, text=True)
            if r.returncode == 0: return exe
            # duplicate symbols from work-in-progress runtime files: drop the file named in the error and retry
            m = re.search(r"multiple definition of [`'](\w+)'.*?\n.*?first defined here", r.stderr, re.S) or \
                re.search(r"duplicate symbol: (\w+)", r.stderr)
            dropped = None
            for o in objs:
                if "/rt/k32_" in o and os.path.basename(o) in r.stderr: dropped = o; break
            if not dropped:
                self.log("link failed:\n" + r.stderr[-1500:]); return None
            self.log("link: leaving out %s (does not link yet)" % os.path.basename(dropped))
            objs.remove(dropped)

    def run(self, exe):
        need = os.path.join(self.work, "need.txt"); miss = os.path.join(self.work, "missing.txt")
        for p in (need, miss):
            if os.path.exists(p): os.remove(p)
        env = dict(os.environ, RT64_NEED_FILE=need, RT64_MISSING_FILE=miss, RT64_TRACE_SHIMS="1",
                   RT64_LOG=os.path.join(self.work, "run.log"))
        open(env["RT64_LOG"], "w").close()
        save = os.path.join(self.work, "save"); os.makedirs(save, exist_ok=True)
        try:
            cmd = [exe, self.exe, os.path.dirname(os.path.abspath(self.exe)), save]
            if GPU:
                icd = sorted(glob.glob("/usr/share/vulkan/icd.d/lvp_icd*.json"))
                if icd: env["VK_ICD_FILENAMES"] = icd[0]
                env.setdefault("RT64_VKD3D_DIR", VKD3D_HOST)
                env.setdefault("DXVK_LOG_LEVEL", "warn")
                cmd = ["xvfb-run", "-a", "-s", "-screen 0 1280x720x24"] + cmd
            r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=600)
            code = r.returncode
        except subprocess.TimeoutExpired:
            code = -999
        needs = [int(x, 16) for x in open(need).read().split()] if os.path.exists(need) else []
        missing = open(miss).read().split() if os.path.exists(miss) else []
        return code, needs, missing

    def loop(self, rounds):
        rt_objs = build_runtime(self.work, self.log)
        if not self.lifted:
            pe = self.im.pe
            self.want(self.im.base + pe.OPTIONAL_HEADER.AddressOfEntryPoint)
            # TLS callbacks run before the entry point
            tls = pe.OPTIONAL_HEADER.DATA_DIRECTORY[9]
            if tls.VirtualAddress:
                import struct
                cbs = struct.unpack_from("<Q", self.im.img, tls.VirtualAddress + 24)[0]
                k = 0
                while cbs:
                    v = struct.unpack_from("<Q", self.im.img, cbs - self.im.base + 8 * k)[0]
                    if not v: break
                    self.want(v); k += 1
        for rnd in range(rounds):
            new = self.lift_round()
            ncomp, bad = self.compile_fns()
            if bad: self.log("stopping: %d functions failed to compile" % len(bad)); return
            tables_o, nstubs = self.write_tables()
            exe = self.link(rt_objs, tables_o)
            if not exe: return
            code, needs, missing = self.run(exe)
            self.log("round %d: +%d lifted (%d total, %d compiled, %d stubs) -> exit %d%s" % (
                rnd, len(new), len(self.lifted), ncomp, nstubs, code,
                (" need " + " ".join("%#x" % n for n in needs)) if needs else ""))
            if needs and (code == 3 or any(n not in self.lifted for n in needs)):   # a thread may ask while another crashes
                for n in needs:
                    self.want(n)
                    # start-up walks long runs of neighbouring functions (static initialisers); taking
                    # every .pdata function within 64 KB of a missing one saves hundreds of rounds
                    if not hasattr(self, "_starts"): self._starts = sorted(self.im.func_starts)
                    lo = bisect.bisect_left(self._starts, n - 0x10000); hi = bisect.bisect_right(self._starts, n + 0x10000)
                    for v in self._starts[lo:hi]: self.want(v)
                    tab = [v for v in self.table_of(n) if v not in self.lifted]
                    if len(tab) > 1:
                        self.log("  %#x is in a pointer table: queueing %d more entries" % (n, len(tab)))
                        for v in tab: self.want(v)
                continue
            if code == 3 and self.wanted: continue
            if code == 5: self.log("stopping: import with no implementation: " + ", ".join(missing))
            else: self.log("stopping: exit code %d (see run.log)" % code)
            return
        self.log("stopping: round limit")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe"); ap.add_argument("work")
    ap.add_argument("--rounds", type=int, default=50)
    ap.add_argument("--batch", type=int, default=300)
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)
    d = Driver(a.exe, a.work, a.batch)
    d.loop(a.rounds)


if __name__ == "__main__":
    main()
