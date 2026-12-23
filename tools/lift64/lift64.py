#!/usr/bin/env python3
"""x86-64 -> C static recompiler (prototype) for 64-bit Windows PE images.

Usage:
  lift64.py EXE --func 0x140001000 [--func ...] [-o out.c]   lift chosen functions
  lift64.py EXE --range 0 100 -o out.c                       lift .pdata groups [0,100)

Conventions (see x64.h):
  * one C function per guest function: void f_<VA>(CPU *c)
  * GPRs in locals (rax..r15), spilled to c->r[] around calls (SPILL/LOAD)
  * flags in a local Flags f, computed eagerly; dead ones are removed by the C compiler
  * identity memory: a guest address is a host pointer (M8/M16/M32/M64/MX)
  * call: push the return address on the guest stack, call the lifted callee
    (direct) or rt_call(c, target) (indirect / import / unknown); the callee's
    `ret` pops it. A jmp to another function is a tail call.
Functions come from .pdata; entries chained by UNW_FLAG_CHAININFO (cold parts
split out by the compiler) are merged into their root function.
"""
import sys, re, struct, argparse, collections
import capstone
from capstone import x86

GPR64 = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
         "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"]
REG = {}  # capstone name -> (local, size, high)
for k, n in enumerate(GPR64):
    REG[n] = (n, 8, False)
for n, l in zip(["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"], GPR64):
    REG[n] = (l, 4, False)
for n, l in zip(["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"], GPR64):
    REG[n] = (l, 2, False)
for n, l in zip(["al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil"], GPR64):
    REG[n] = (l, 1, False)
for n, l in zip(["ah", "ch", "dh", "bh"], ["rax", "rcx", "rdx", "rbx"]):
    REG[n] = (l, 1, True)
for k in range(8, 16):
    REG["r%dd" % k] = ("r%d" % k, 4, False)
    REG["r%dw" % k] = ("r%d" % k, 2, False)
    REG["r%db" % k] = ("r%d" % k, 1, False)
UT = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
ST = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
MASK = {1: 0xFF, 2: 0xFFFF, 4: 0xFFFFFFFF, 8: 0xFFFFFFFFFFFFFFFF}
SPILL = " ".join("c->r[%d] = %s;" % (k, n) for k, n in enumerate(GPR64)) + " @XS@"
LOAD = " ".join("%s = c->r[%d];" % (n, k) for k, n in enumerate(GPR64)) + " @XL@"

COND = {
    "o": "f.of", "no": "!f.of", "b": "f.cf", "ae": "!f.cf", "e": "f.zf", "ne": "!f.zf",
    "be": "(f.cf || f.zf)", "a": "(!f.cf && !f.zf)", "s": "f.sf", "ns": "!f.sf",
    "p": "f.pf", "np": "!f.pf", "l": "(f.sf != f.of)", "ge": "(f.sf == f.of)",
    "le": "(f.zf || f.sf != f.of)", "g": "(!f.zf && f.sf == f.of)",
}
JCC = {"j" + k: v for k, v in COND.items()}
CMPPRED = {"eq": 0, "lt": 1, "le": 2, "unord": 3, "neq": 4, "nlt": 5, "nle": 6, "ord": 7}


# Immediates changed in the recompiled code, by instruction address: {va: (old, new)}.
# The game's bindless descriptor allocator (f_1418D40B0 / f_1418D5380, heaps made in f_1418D4020 and
# the pool set-up at 0x1418D4E29) sizes each shader-visible CBV/SRV/UAV heap at 1,000,000 entries and
# checks "full" against the same constant; when full it moves to the next heap of the frame's pool
# (making one if needed). Four of them live at once: about 256 MB of GPU memory on Turnip (64-byte
# descriptors) plus vkd3d's bookkeeping. 262,144 entries per heap is far above what one frame uses at
# phone settings, and a frame that needs more just gets another heap. All five must change together.
DESCRIPTOR_HEAP_ENTRIES = 262144
IMM_PATCH = {
    0x1418D404F: (1000000, DESCRIPTOR_HEAP_ENTRIES),   # f_1418D4020: CreateDescriptorHeap NumDescriptors
    0x1418D41D5: (1000000, DESCRIPTOR_HEAP_ENTRIES),   # f_1418D40B0: cmp (used + needed), capacity
    0x1418D422D: (1000000, DESCRIPTOR_HEAP_ENTRIES),   # f_1418D40B0: new heap when the pool runs out
    0x1418D4E29: (1000000, DESCRIPTOR_HEAP_ENTRIES),   # pool set-up: the first heap of each pool
    0x1418D53AA: (1000000, DESCRIPTOR_HEAP_ENTRIES),   # f_1418D5380: cmp (used + needed), capacity
}

# Instructions replaced by C, by address: {va: (code, next_va)}; code runs instead of the instruction
# and control continues at next_va (None: the code ends the block itself).
# The CRT's fmod (f around 0x14369C100) takes an x87 path (fld, fprem loop, fstp) for large ratios:
# x = [rsp+0x30], y = [rsp+0x40]; fprem gives the truncating remainder, i.e. C fmod. The game hit it
# after loading a save (0.1.37: "unsupported: ffree st(0)" at 0x14369C14C).
CODE_PATCH = {
    0x14369C14C: ("{ double x_ = MF64((uint64_t)(rsp + 0x30ull)), y_ = MF64((uint64_t)(rsp + 0x40ull)); "
                  "double r_ = fmod(x_, y_); MF64((uint64_t)(rsp + 0x30ull)) = r_; MF64((uint64_t)(rsp + 0x40ull)) = y_; "
                  "Xmm t_ = {0}; t_.d[0] = r_; x0 = t_; }", 0x14369C220),
}
# C run before an instruction (the instruction itself is still translated), by address.
# Shadows off (rt64_no_shadows, game_budget.c): the game's shadow-caster submission sees no
# casters, so it skips the caster culling/submission jobs (and draws nothing into the shadow maps).
#   0x1417453A3: f_141745340 (SubmitShadowCastersAsync): ebx = caster count, 0 -> returns no job
#   0x141742AF4: after "mov eax, [r13+0x70]" (terrain caster count) in the CSM set-up: 0 -> no terrain job
#   0x14174745A: f_141747420 (SubmitTerrainShadowCastersAsync): ebx = terrain caster count
PRE_PATCH = {
    # Texture mip drop (0.1.49): the streamer drops min(Q - min(Q, tex[0x99]), tex[0x98]) mips per
    # texture, Q = the global texture quality level at 0x14609DB14 (Ultra 0 .. Low 3). Every read of Q
    # below goes into that formula (no table lookups), so rt64_tex_q() raises Low to 3 + rt64_tex_extra;
    # the per-texture cap tex[0x98] keeps each texture within the mips it can drop.
    0x1416B5DF2: "{ extern void rt64_tex_q(void); rt64_tex_q(); }",
    0x1416FDA9E: "{ extern void rt64_tex_q(void); rt64_tex_q(); }",
    0x141798E7A: "{ extern void rt64_tex_q(void); rt64_tex_q(); }",
    0x1419A9A29: "{ extern void rt64_tex_q(void); rt64_tex_q(); }",
    0x1419B4AD9: "{ extern void rt64_tex_q(void); rt64_tex_q(); }",
    0x1419B6D84: "{ extern void rt64_tex_q(void); rt64_tex_q(); }",
    0x1419B6DA4: "{ extern void rt64_tex_q(void); rt64_tex_q(); }",
    0x1419B8118: "{ extern void rt64_tex_q(void); rt64_tex_q(); }",
    0x1419B8141: "{ extern void rt64_tex_note(uint32_t); rt64_tex_note((uint32_t)r8); }",   # mips dropped for this texture: one histogram line
    0x1417453A3: "{ extern int rt64_no_shadows; if (rt64_no_shadows) rbx = 0; }",
    0x141742AF4: "{ extern int rt64_no_shadows; if (rt64_no_shadows) rax = 0; }",
    0x14174745A: "{ extern int rt64_no_shadows; if (rt64_no_shadows) rbx = 0; }",
    # (0.1.46 also forced f_1418969C0 to 0 as an "is ray tracing active" check: it also feeds the renderer's
    #  frame set-up (f_1419213FE -> f_1419223E0), and the game then drew almost nothing (pink/black). Removed.)
    # LevelOfDetail -> LOD distance scale (render settings +0x88; Lowest 0.4, then 0.6/0.8/1.0/1.2): scaled by
    # rt64_lod_mul (game_budget.c, 0.5: Lowest becomes 0.2) so objects drop to simpler models / out sooner.
    0x1418914DA: "{ extern float rt64_lod_mul; x0.f[0] *= rt64_lod_mul; }",
    # Model LOD clamp (0.1.109, game_lodclamp.c, RT64_LODCLAMP): the PS4/PS5 perf specs' "Model LoD Clamp" kept
    # in model +0x54; raised when a model is set up (end of f_1417624D0) and whenever the game stores it (f_14175EE20).
    0x141762657: "{ extern void rt64_lodclamp_model(uint64_t); rt64_lodclamp_model(rdi); }",
    # 0.1.123 (game_budget.c rt64_mesh_skip_reg): empty meshes (lowlod's dropped LODs) take no model-mesh registry
    # slot. Hand-inserted in gen64 fn_002F0.c after L_1417804D0 as "if (skip) { <the function's ret> }"; a relift
    # must do the same (a PRE_PATCH can't return by itself).
    # 0x1417804D0: "{ extern int rt64_mesh_skip_reg(uint64_t); if (rt64_mesh_skip_reg(r8)) { ...ret... } }",
    # 0.1.130 hand edit in gen64 fn_002EF.c at L_14177F1B6 (model load callback f_14177F0F0 exit): if (!(uint8_t)rax) rt64_model_load_fail(rdi, rbx); (game_lowlod.c)
    # 0.1.132 hand edits in gen64 fn_0031B.c (per-frame upload page allocator f_1418DB910, 64 MB pages): 0x1418DB981 cmp uses rt64_upl_cap(page wrapper, need); 0x1418DBAD1 new page Width = rt64_upl_size(r13 size, [rsp+0xb8] alignment, rdi+rsi slot base); 0x1418DBAE7 rt64_upl_note(rax wrapper, width, frame slot) (game_budget.c); 0x1418DB9AB reuse branch: rt64_upl_pick swaps the first page the request fits into place, else goto L_1418DB9B1 (new page), and at L_1418DBB79 rt64_upl_new_done swaps the new page into place
    # 0.1.132 hand edit in gen64 fn_00336.c f_1419B2D90 (texture streamer room left = TextureAlloc budget - counted textures) before 0x1419B2DAC ret: rax = rt64_tex_room(budget, counted) (game_budget.c)
    # 0.1.133 (game_budget.c, geometry pool owners + room kept for Spider-Man; also hand-inserted in gen64 fn_0030C.c):
    # f_141863A40 is the model buffer pool's allocator (pool 0x1478B8160; rsp = entry - 0x68 from 0x141863A7C on:
    # name [rsp+0x90], return address [rsp+0x68], size [rsp+0x80] / r8d); f_141864040 frees.
    0x141863A7C: "{ extern int rt64_geo_admit(uint64_t, uint32_t, uint64_t, uint64_t); if (!rt64_geo_admit(rbx, (uint32_t)r8, M64((uint64_t)(rsp + 0x90ull)), M64((uint64_t)(rsp + 0x68ull)))) goto L_141863AFB; }",
    0x141863ABF: "{ extern void rt64_geo_done(uint64_t, uint64_t, uint32_t, uint64_t, uint64_t); rt64_geo_done(rbx, rax, M32((uint64_t)(rsp + 0x80ull)), M64((uint64_t)(rsp + 0x90ull)), M64((uint64_t)(rsp + 0x68ull))); }",
    0x141864040: "{ extern void rt64_geo_free(uint64_t, uint64_t); rt64_geo_free(rcx, rdx); }",
    # 0.1.134 (d3d12_bridge.c rt64_tex_thin_row): the row copies of the game's three whole-texture upload fill loops
    # (f_1418F20xx/25xx/2Axx; memcpy(rcx dst, rdx src, r8 bytes); ebx = row, r14 = source slice, [r15-4] = source row
    # pitch, rsi = layout entry + 0x14). Rows of one-mip textures told their stored (smaller) size are thinned here
    # and the memcpy gets 0 bytes. Also hand-inserted in gen64 fn_0031E.c.
    0x1418F22A7: "{ extern uint64_t rt64_tex_thin_row(uint64_t, uint64_t, uint64_t, uint32_t, uint64_t, uint32_t, uint64_t); r8 = rt64_tex_thin_row(rcx, rdx, r8, (uint32_t)rbx, r14, M32((uint64_t)(r15 - 4ull)), rsi - 0x14ull); }",
    0x1418F2797: "{ extern uint64_t rt64_tex_thin_row(uint64_t, uint64_t, uint64_t, uint32_t, uint64_t, uint32_t, uint64_t); r8 = rt64_tex_thin_row(rcx, rdx, r8, (uint32_t)rbx, r14, M32((uint64_t)(r15 - 4ull)), rsi - 0x14ull); }",
    0x1418F2C77: "{ extern uint64_t rt64_tex_thin_row(uint64_t, uint64_t, uint64_t, uint32_t, uint64_t, uint32_t, uint64_t); r8 = rt64_tex_thin_row(rcx, rdx, r8, (uint32_t)rbx, r14, M32((uint64_t)(r15 - 4ull)), rsi - 0x14ull); }",
    0x14175EE96: "{ extern uint8_t rt64_lodclamp_for(uint64_t, uint8_t); rdi = (rdi & ~0xFFull) | rt64_lodclamp_for(rbx, (uint8_t)rdi); }",
    # 0.1.139 (k32_sync.c rt64_spin_rest): the frame loop f_141D2B6C0 waits for two frame counters to meet (up to
    # 10 or 150 ms, constants 0x143D158B8 / 0x143D1CDB0) by spinning on QueryPerformanceCounter with 20 pauses
    # (f_141BBF4A0, nops here) per round. In TJ's 0.1.136 profile f_141D2B6C0 was 2-12% of the samples spent outside
    # game code (mostly clock reads). A 50 us sleep per round frees the fast core. Also hand-inserted in gen64 fn_003A5.c.
    0x141D2B896: "{ extern void rt64_spin_rest(void); rt64_spin_rest(); }",
    # Console perf spec (0.1.109, game_perfspec.c, RT64_PERFSPEC): force PS4 Base, then lower its values.
    0x140CE54F2: "{ extern int rt64_perfspec_type(int, uint64_t); rcx = (uint32_t)rt64_perfspec_type((int)(uint32_t)rcx, rsp + 0x40ull); M32(0x147BE74D8ull) = (uint32_t)rcx; }",
    0x140CE5619: "{ extern void rt64_perfspec_lower(uint64_t); rt64_perfspec_lower(rbx); }",
    0x1419A9FEF: "{ extern void rt64_tex_nohd(uint64_t); rt64_tex_nohd(rdx); }",   # 0.1.111 game_texhd.c
    0x1419AA093: "{ extern void rt64_tex_nohd(uint64_t); rt64_tex_nohd(rdx); }",   # 0.1.111 game_texhd.c
    0x1419AB609: "{ extern void rt64_tex_nohd(uint64_t); rt64_tex_nohd(rdx); }",   # 0.1.111 game_texhd.c
    0x1419AB7BC: "{ extern void rt64_tex_nohd(uint64_t); rt64_tex_nohd(rdx); }",   # 0.1.111 game_texhd.c
    # Streaming distance (0.1.75). f_141F82990 picks the open-world "open units" (streaming zones) to have
    # loaded: it finds candidates within 90.5 m of the player (global 0x1463D5CFC), then keeps a unit if
    # distance^2 < r^2, r = unit +0x1C for units not loaded yet (0x141F82B4A) and the larger unit +0x20 for
    # units already loaded (0x141F82C32, the hysteresis). Both radii x rt64_stream_mul (game_budget.c,
    # RT64_STREAM_MUL): zones load in later and drop out sooner. The distance is to the zone, so the zone the
    # player is in stays loaded at any multiplier. (The loader setting "Default Tile Radius", global
    # 0x147C8C164, is only read by f_141F82E30 into 0x1463D5CF8, whose getter f_141F82880 nothing calls.)
    # Instantiation budgets (0.1.80): the settings global 0x147A87E60 (debug menu f_141F662F0) holds the per-frame
    # time the game spends turning loaded zones/assets into objects: zone 0.004..0.008 s, asset 0.004..0.008 s
    # (log 467703f2). At ~9 fps that is ~70 ms a second, so models stay cubes long after they load, while the main
    # thread sits ~50% idle waiting for the render thread. Each read x rt64_inst_mul (game_budget.c, RT64_INST_MUL).
    0x14162391F: "{ extern float rt64_inst_mul; x0.f[0] *= rt64_inst_mul; }",   # asset min (f_141623xxx)
    0x141623932: "{ extern float rt64_inst_mul; x1.f[0] *= rt64_inst_mul; }",   # asset max
    0x141A1E457: "{ extern float rt64_inst_mul; x0.f[0] *= rt64_inst_mul; }",   # zone min (f_141A1Exxx)
    0x141A1E473: "{ extern float rt64_inst_mul; x1.f[0] *= rt64_inst_mul; }",   # zone max
    # 0.1.115: the asset instantiation loop (f_141624930) stops when its time budget (0x1474228A8, seconds) is used
    # up (1) or when nothing is left to instantiate (0); counted for the 20-second report (game_budget.c).
    0x1416249CD: "{ extern void rt64_inst_exit(int, double); if ((uint8_t)rbx) rt64_inst_exit(1, MF64(0x1474228A8ull)); }",
    0x1416249DD: "{ extern void rt64_inst_exit(int, double); if (!(uint8_t)rax) rt64_inst_exit(0, MF64(0x1474228A8ull)); }",
    # Render thread (0.1.79). The main thread's biggest wait (141bbf3fa<-141896b2e, 6-14 s of 20 s) is
    # SleepConditionVariableCS in f_141896A70: it waits for the game's render thread (loop f_141895F80) to
    # finish the previous frame, i.e. its state word 0x147A2FD68 back at 1 (2 = kicked, 3/4/5 = its phases).
    # rt64_rstate() marks that thread and times each phase (threads.c) for the 20-second report.
    0x141895FCA: "{ extern void rt64_rstate(int); rt64_rstate(1); }",
    0x14189607A: "{ extern void rt64_rstate(int); rt64_rstate(3); }",
    0x1418964C8: "{ extern void rt64_rstate(int); rt64_rstate(4); }",
    0x14189672B: "{ extern void rt64_rstate(int); rt64_rstate(5); }",
    0x1418968D9: "{ extern void rt64_rstate(int); rt64_rstate(1); }",
    0x141F82B4F: "{ extern float rt64_stream_mul; x1.f[0] *= rt64_stream_mul; }",
    0x141F82C37: "{ extern float rt64_stream_mul; x1.f[0] *= rt64_stream_mul; }",
    # "Buf STG": the 128 MB UPLOAD staging buffer for streamed assets (D3D12_RESOURCE_DESC built on the stack,
    # Width at [rbp-0x60]); the buffer object takes its capacity from that desc. rt64_stg_bytes (game_budget.c).
    0x1418FFFD0: "{ extern uint64_t rt64_stg_bytes; if (rt64_stg_bytes) M64((uint64_t)(rbp - 0x60ull)) = rt64_stg_bytes; }",
    # the game's CRT memcpy/memmove and memset (x86 SSE code, up to 12% of CPU samples) -> the phone's own
    # LZ4_decompress_safe(src, dst, srcSize, dstCapacity): the asset streamer's hottest
    # function (2-12% of game CPU); runtime/win64/game_lz4.c, fuzz-tested against the system liblz4
    0x141BC5170: "{ extern int rt64_lz4_decompress_safe(const char *, char *, int, int); rax = (uint32_t)rt64_lz4_decompress_safe((const char *)(uintptr_t)rcx, (char *)(uintptr_t)rdx, (int)r8, (int)r9); @RET@ }",
    0x14363E050: "{ extern void *memmove(void *, const void *, unsigned long); memmove((void *)(uintptr_t)rcx, (const void *)(uintptr_t)rdx, (unsigned long)r8); rax = rcx; goto L_14363E07E; }",
    0x14363E700: "{ extern void *memset(void *, int, unsigned long); memset((void *)(uintptr_t)rcx, (int)(uint8_t)rdx, (unsigned long)r8); rax = rcx; goto L_14363E83E; }",
}
CODE_PATCH_SKIP = {0x14369C14E, 0x14369C150, 0x14369C154, 0x14369C158, 0x14369C15A, 0x14369C160,
                   0x14369C162, 0x14369C164, 0x14369C168, 0x14369C16C, 0x14369C16E, 0x14369C172,
                   0x14369C176, 0x14369C17C}

class Unsupported(Exception):
    pass


# --------------------------------------------------------------------------- PE image
class Image:
    def __init__(self, path):
        import pefile
        self.pe = pe = pefile.PE(path, fast_load=True)
        pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
        self.base = pe.OPTIONAL_HEADER.ImageBase
        self.img = pe.get_memory_mapped_image()
        self.size = len(self.img)
        self.exec_ranges = [(s.VirtualAddress, s.VirtualAddress + s.Misc_VirtualSize)
                            for s in pe.sections if s.Characteristics & 0x20000000]
        self.imports = {}  # IAT VA -> "dll!name"
        for e in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
            for imp in e.imports:
                nm = imp.name.decode() if imp.name else "#%d" % imp.ordinal
                self.imports[imp.address] = "%s!%s" % (e.dll.decode(), nm)
        self._load_pdata()
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        self.md.detail = True
        self._cache = {}
        self.extra = {}

    def u32(self, rva):
        return struct.unpack_from("<I", self.img, rva)[0]

    def in_exec(self, va):
        rva = va - self.base
        return any(a <= rva < b for a, b in self.exec_ranges)

    def _load_pdata(self):
        d = self.pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
        ents = []
        for k in range(d.Size // 12):
            b, e, u = struct.unpack_from("<III", self.img, d.VirtualAddress + 12 * k)
            if b and e > b:
                ents.append((b, e, u))
        root = {}
        byb = {b: (b, e, u) for b, e, u in ents}

        def chain_parent(u):
            u &= ~1
            hdr = self.img[u]
            flags, count = hdr >> 3, self.img[u + 2]
            if flags & 4:
                off = u + 4 + ((count + 1) & ~1) * 2
                return struct.unpack_from("<I", self.img, off)[0]
            return None
        for b, e, u in ents:
            r, seen = b, 0
            p = chain_parent(byb[r][2])
            while p is not None and p in byb and seen < 32:
                r = p; seen += 1
                p = chain_parent(byb[r][2])
            root[b] = r
        groups = collections.defaultdict(list)
        for b, e, u in ents:
            groups[root[b]].append((b, e))
        self.groups = {self.base + r: sorted((self.base + b, self.base + e) for b, e in v)
                       for r, v in groups.items()}
        self.func_starts = set(self.groups)
        self.order = sorted(self.groups)
        self.n_pdata = len(ents)

    def note_func(self, va):
        """a direct call / tail-jump target outside the current function: a function.
        Leaf functions have no .pdata entry on x64, so they are only found this way;
        their extent is bounded by the next .pdata function."""
        if va in self.groups or not self.in_exec(va):
            return va in self.groups
        if va not in self.extra:
            import bisect
            k = bisect.bisect_right(self.order, va)
            end = self.order[k] if k < len(self.order) else va + 0x10000
            self.extra[va] = [(va, end)]
            self.func_starts.add(va)
        return True

    def insn(self, va):
        i = self._cache.get(va)
        if i is None:
            rva = va - self.base
            try:
                i = next(self.md.disasm(self.img[rva:rva + 15], va, 1))
            except StopIteration:
                i = False
            if len(self._cache) > 400000:
                self._cache.clear()
            self._cache[va] = i
        return i


# --------------------------------------------------------------------------- one function
class Func:
    def __init__(self, im, start, entries=()):
        """entries: extra places where execution can start (exception resume points);
        they become labels and discovery starts from them too, since code that only
        runs after an exception is not reachable from the function's own entry."""
        self.im, self.start = im, start
        self.ranges = im.groups.get(start) or im.extra.get(start) or [(start, start + 0x10000)]
        self.insns = {}
        self.entries = [e for e in entries if self.inside(e)]
        self.leaders = {start} | set(self.entries)
        self.tables = {}  # jmp VA -> list of targets
        self._discover()

    def inside(self, a):
        return any(b <= a < e for b, e in self.ranges)

    def _discover(self):
        im, work = self.im, [self.start] + list(self.entries)
        while work:
            a = work.pop()
            while a not in self.insns and self.inside(a):
                i = im.insn(a)
                if not i:
                    break
                self.insns[a] = i
                mn, nxt = i.mnemonic, a + i.size
                ops = i.operands
                if mn in JCC or mn in ("jrcxz", "jecxz", "loop", "loope", "loopne"):
                    t = ops[0].imm
                    if self.inside(t) and t not in self.im.func_starts or t == self.start:
                        self.leaders.add(t); work.append(t)
                    self.leaders.add(nxt)
                elif mn == "jmp":
                    if ops[0].type == x86.X86_OP_IMM:
                        t = ops[0].imm
                        if self.inside(t) and (t not in im.func_starts or t == self.start):
                            self.leaders.add(t); work.append(t)
                    elif ops[0].type == x86.X86_OP_REG:
                        tbl = self._jumptable(a)
                        if tbl:
                            self.tables[a] = tbl
                            for t in tbl:
                                self.leaders.add(t); work.append(t)
                    break
                elif mn in ("ret", "int3", "ud2", "hlt", "retf", "iretq") or (mn == "int" and ops and ops[0].imm in (0x29, 0x2C)):
                    break
                a = nxt

    def _jumptable(self, ja):
        """MSVC x64 switch:  lea rB,[__ImageBase]; [movzx rI, byte [rB+idx+BYTES];]
        mov rT, dword [rB+rI*4+TABLE]; add rT, rB; jmp rT. Entries are RVAs."""
        im = self.im
        prev = sorted(a for a in self.insns if a < ja)[-12:]
        seq = [self.insns[a] for a in prev]
        tbl_rva = byte_rva = None
        bound = None
        idx = None            # register family of the table index: a bound only counts if the cmp is on it
        def fam(i, reg):
            n = i.reg_name(reg) or ""
            return REG[n][0] if n in REG else n
        for i in reversed(seq):
            if tbl_rva is not None and i.mnemonic in ("jmp", "ret", "int3", "ud2", "hlt"):
                # the end of an earlier block (often another switch's own jmp): nothing before it
                # flows into this table's setup, so its cmp or byte map is not this table's
                break
            if i.mnemonic in ("mov", "movsxd") and len(i.operands) == 2 and i.operands[1].type == x86.X86_OP_MEM \
                    and i.operands[1].mem.scale == 4 and i.operands[1].size == 4 and tbl_rva is None:
                tbl_rva = i.operands[1].mem.disp
                idx = fam(i, i.operands[1].mem.index) if i.operands[1].mem.index else None
            elif i.mnemonic == "movzx" and i.operands[1].type == x86.X86_OP_MEM and i.operands[1].size == 1 \
                    and tbl_rva is not None and byte_rva is None and i.operands[1].mem.index \
                    and i.operands[0].type == x86.X86_OP_REG and fam(i, i.operands[0].reg) == idx:
                # only the byte map that feeds the table index (movzx eax, byte [rB+rI+MAP]); an
                # unrelated byte load nearby (movzx ecx, byte [rdx+0x20]) is not one
                byte_rva = i.operands[1].mem.disp
                # with a byte map the bound applies to the byte map's index
                idx = fam(i, i.operands[1].mem.index) if i.operands[1].mem.index else idx
            elif i.mnemonic == "cmp" and i.operands[1].type == x86.X86_OP_IMM and bound is None and tbl_rva is not None \
                    and i.operands[0].type == x86.X86_OP_REG and fam(i, i.operands[0].reg) == idx:
                bound = i.operands[1].imm + 1
            elif tbl_rva is not None and bound is not None and idx and i.operands and i.operands[0].type == x86.X86_OP_REG \
                    and fam(i, i.operands[0].reg) == idx and i.mnemonic not in ("cmp", "test", "push", "bt"):
                # the bounded index is computed here (movzx eax, byte [r15]): anything earlier,
                # such as another switch's byte map, belongs to a different value
                break
            elif tbl_rva is not None and bound is None and idx and i.operands and i.operands[0].type == x86.X86_OP_REG \
                    and fam(i, i.operands[0].reg) == idx and i.mnemonic not in ("cmp", "test", "push", "bt"):
                # the index register is written here: an earlier cmp on it bounds another value.
                # Follow a plain register copy (movsxd rax, edx: the bound is on edx); anything else
                # computed into it leaves the bound unknown (read up to the first non-code entry).
                if i.mnemonic in ("mov", "movsxd", "movzx", "movsx") and len(i.operands) == 2 \
                        and i.operands[1].type == x86.X86_OP_REG:
                    idx = fam(i, i.operands[1].reg)
                else:
                    idx = "-"
                    break
        if tbl_rva is None or not (0 < tbl_rva < im.size):
            return None
        if byte_rva is not None and 0 < byte_rva < im.size:
            nb = bound or 256
            n = max(im.img[byte_rva:byte_rva + nb]) + 1
        else:
            n = bound or 1024
        out = []
        for k in range(min(n, 4096)):
            if tbl_rva + 4 * k + 4 > im.size:
                break
            t = im.base + im.u32(tbl_rva + 4 * k)
            if not self.inside(t):
                # End of the table. A "bound" taken from a nearby cmp can belong to another
                # register (memcpy: cmp r8,0x80 before a table indexed by r8>>4), so keep the
                # entries read so far instead of giving up; any other target still reaches rt_call.
                break
            out.append(t)
        return sorted(set(out)) or None


# --------------------------------------------------------------------------- C emission
class Lifter:
    def __init__(self, im, strict=True, eh=True):
        """eh: True builds the image's exception-handling resume points (ehinfo.EHInfo);
        an EHInfo instance is used as is; False/None lifts without exception anchors."""
        self.im, self.strict = im, strict
        if eh is True:
            import os
            d = os.path.dirname(os.path.abspath(__file__))
            if d not in sys.path:
                sys.path.insert(0, d)      # python -I leaves the script's folder off the path
            import ehinfo
            eh = ehinfo.EHInfo(im)
        self.eh = eh or None
        self.unsupported = collections.Counter()
        self.calls = set()
        self.untabled = 0   # indirect jmps with no recovered jump table (tail calls through a pointer)

    # ---- operands ----
    def rget(self, name):
        if name not in REG:
            raise Unsupported("reg " + name)
        l, s, h = REG[name]
        if h:
            return "((uint8_t)(%s >> 8))" % l
        return l if s == 8 else "((%s)%s)" % (UT[s], l)

    def rset(self, name, e):
        if name not in REG:
            raise Unsupported("reg " + name)
        l, s, h = REG[name]
        if h:
            return "%s = (%s & ~0xFF00ull) | ((uint64_t)(uint8_t)(%s) << 8);" % (l, l, e)
        if s == 8:
            return "%s = (uint64_t)(%s);" % (l, e)
        if s == 4:
            return "%s = (uint32_t)(%s);" % (l, e)
        return "%s = (%s & ~0x%Xull) | (%s)(%s);" % (l, l, MASK[s], UT[s], e)

    def addr(self, i, op):
        m, parts = op.mem, []
        if m.base:
            b = i.reg_name(m.base)
            if b == "rip":
                return "0x%Xull" % ((i.address + i.size + m.disp) & MASK[8])
            if b not in REG or REG[b][1] < 4:
                raise Unsupported("addr base " + b)
            parts.append(REG[b][0] if REG[b][1] == 8 else "(uint64_t)(uint32_t)" + REG[b][0])
        if m.index:
            x = i.reg_name(m.index)
            if x not in REG or REG[x][1] < 4:
                raise Unsupported("addr index " + x)
            xe = REG[x][0] if REG[x][1] == 8 else "(uint64_t)(uint32_t)" + REG[x][0]
            parts.append("%s*%d" % (xe, m.scale) if m.scale != 1 else xe)
        if m.disp or not parts:
            parts.append("0x%Xull" % (m.disp & MASK[8]))
        if m.segment:
            s = i.reg_name(m.segment)
            if s == "gs":
                parts.append("c->gs_base")
            elif s == "fs":
                parts.append("c->fs_base")
            elif s not in ("ds", "ss", "es", "cs"):
                raise Unsupported("segment " + s)
        return "(uint64_t)(%s)" % " + ".join(parts)

    def mem(self, size, a):
        if size not in (1, 2, 4, 8):
            raise Unsupported("mem size %d" % size)
        return {1: "M8", 2: "M16", 4: "M32", 8: "M64"}[size] + "(" + a + ")"

    def get(self, i, op, size=None):
        size = size or op.size
        if op.type == x86.X86_OP_REG:
            return self.rget(i.reg_name(op.reg))
        if op.type == x86.X86_OP_IMM:
            imm = op.imm
            p = IMM_PATCH.get(i.address)
            if p and (imm & MASK[size]) == p[0]:
                imm = p[1]
            return "((%s)0x%Xull)" % (UT[size], imm & MASK[size])
        if op.type == x86.X86_OP_MEM:
            return self.mem(size, self.addr(i, op))
        raise Unsupported("operand")

    def set(self, i, op, e):
        if op.type == x86.X86_OP_REG:
            return self.rset(i.reg_name(op.reg), e)
        if op.type == x86.X86_OP_MEM:
            return "%s = (%s)(%s);" % (self.mem(op.size, self.addr(i, op)), UT[op.size], e)
        raise Unsupported("set operand")

    def is_xmm(self, i, op):
        return op.type == x86.X86_OP_REG and i.reg_name(op.reg).startswith("xmm")

    def xreg(self, i, op):
        n = i.reg_name(op.reg)
        if not n.startswith("xmm"):
            raise Unsupported("reg " + n)
        return "x%d" % int(n[3:])

    def xval(self, i, op):
        """the whole 128-bit value of an xmm register or a 16-byte memory operand
        (smaller memory operands are zero-extended)"""
        if op.type == x86.X86_OP_REG:
            if isinstance(op, PseudoX):
                return op.expr
            return self.xreg(i, op)
        if op.type == x86.X86_OP_MEM:
            a = self.addr(i, op)
            if op.size == 16:
                return "MX(%s)" % a
            if op.size == 8:
                return "((Xmm){.q = {M64(%s), 0}})" % a
            if op.size == 4:
                return "((Xmm){.u = {M32(%s), 0, 0, 0}})" % a
            raise Unsupported("xmm mem size %d" % op.size)
        raise Unsupported("xmm operand")

    def xdst(self, i, op):
        if isinstance(op, PseudoX):
            return op.expr
        return self.xreg(i, op)

    # ---- control flow ----
    def target_code(self, fn, t, tail):
        if t in fn.leaders and fn.inside(t):
            return "goto L_%X;" % t
        if self.im.note_func(t):
            self.calls.add(t)
            return "{ %s f_%X(c); return; }" % (SPILL, t)
        return "{ %s rt_call(c, 0x%Xull); return; }" % (SPILL, t)

    # ---- function ----
    def lift_func(self, start):
        resume = sorted(self.eh.targets.get(start, ())) if self.eh else []
        fn = Func(self.im, start, resume)
        resume = fn.entries
        body = []
        addrs = sorted(fn.insns)
        prev_end = None
        for a in addrs:
            i = fn.insns[a]
            if prev_end is not None and prev_end != a:
                # gap: the previous instruction fell through to an address not decoded
                body.append("    " + self.target_code(fn, prev_end, True) if fn.inside(prev_end) and prev_end in fn.insns
                            else "    rt_trap(c, 0x%Xull, \"fell out of function\");" % prev_end)
            if a in fn.leaders:
                body.append("L_%X:" % a)
            try:
                code = self.insn(fn, i)
            except Unsupported as ex:
                key = "%s %s" % (i.mnemonic, ex.args[0] if ex.args else "")
                self.unsupported[key.strip()] += 1
                code = "rt_trap(c, 0x%Xull, \"unsupported: %s %s\");" % (a, i.mnemonic, i.op_str.replace('"', ''))
            body.append("    /* %X: %s %s */ %s" % (a, i.mnemonic, i.op_str, code))
            prev_end = a + i.size
            if i.mnemonic in ("ret", "jmp", "int3", "ud2", "hlt"):
                prev_end = None
        if prev_end is not None:
            body.append("    rt_trap(c, 0x%Xull, \"fell out of function\");" % prev_end)
        # labels referenced but not emitted (targets of instructions that failed to decode)
        emitted = {a for a in addrs if a in fn.leaders}
        missing = [t for t in fn.leaders if t not in emitted]
        out = ["void f_%X(CPU *c) {" % start,
               "    uint64_t " + ", ".join("%s = c->r[%d]" % (n, k) for k, n in enumerate(GPR64)) + ";",
               "    Flags f = c->f; (void)f;"]
        if resume:
            # exception anchor: every exit unlinks it; a resume reloads the registers
            # (the runtime put the target context in CPU) and jumps to the label
            out += ["    static const uint64_t eh_t_[] = { %s };" % ", ".join("0x%Xull" % t for t in resume),
                    "    EHAnchor eh_a_;",
                    "    EH_ENTER(eh_a_, 0x%Xull, eh_t_, %d);" % (start, len(resume)),
                    "    if (_setjmp(eh_a_.jb)) {",
                    "        %s @XA@ f = c->f;" % LOAD,
                    "        switch (c->eh_rip) { %s }" % " ".join("case 0x%Xull: goto L_%X;" % (t, t) for t in resume),
                    "        rt_trap(c, c->eh_rip, \"exception resume address without a label\");",
                    "    }"]
            # unlink before leaving: a tail call replaces this frame, so it unlinks before the call
            def _leave(ln):
                ln = re.sub(r"((?:f_[0-9A-F]+|rt_call)\(c[^;]*\);) return;", r"EH_LEAVE(eh_a_); \1 return@;", ln)
                return ln.replace("return;", "EH_LEAVE(eh_a_); return;").replace("return@;", "return;")
            body = [_leave(ln) for ln in body]
        out += body
        # xmm registers as locals (0.1.48): the ones this function names are loaded from CPU at entry,
        # written back at calls / returns / jumps out (@XS@), xmm0-3 reloaded after a call (@XL@: return
        # values, float results of host shims) and all of them after an exception resume (@XA@).
        used = sorted({int(m) for m in re.findall(r"(?<![\w.])x(1[0-5]|[0-9])(?![\w])", "\n".join(out))})
        xs = " ".join("c->xmm[%d] = x%d;" % (k, k) for k in used)
        xl = " ".join("x%d = c->xmm[%d];" % (k, k) for k in used if k <= 3)
        xa = " ".join("x%d = c->xmm[%d];" % (k, k) for k in used)
        out = [ln.replace("@XS@", xs).replace("@XL@", xl).replace("@XA@", xa) for ln in out]
        if used:
            out.insert(2, "    Xmm " + ", ".join("x%d = c->xmm[%d]" % (k, k) for k in used) + ";")
        for t in missing:
            out.append("L_%X: rt_trap(c, 0x%Xull, \"undecodable target\");" % (t, t))
        out.append("}")
        return "\n".join(out), fn

    # ---- instructions ----
    def insn(self, fn, i):
        if i.address in CODE_PATCH:
            code, nxt = CODE_PATCH[i.address]
            return code + (" " + self.target_code(fn, nxt, False) if nxt is not None else "")
        if i.address in CODE_PATCH_SKIP:
            return "/* replaced by CODE_PATCH */"
        if i.address in PRE_PATCH:
            pre = PRE_PATCH[i.address]
            del PRE_PATCH[i.address]          # translate the instruction itself without the prefix
            try:
                return pre.replace("@RET@", "rsp += 8; %s return;" % SPILL) + " " + self.insn(fn, i)
            finally:
                PRE_PATCH[i.address] = pre
        mn = i.mnemonic
        ops = i.operands
        if mn.startswith("rep ") or mn.startswith("repe ") or mn.startswith("repne ") or mn.startswith("repz ") or mn.startswith("repnz "):
            pre, base = mn.split(" ", 1)
            if base == "ret":                       # "rep ret": an old AMD branch-predictor idiom, a plain ret
                return self.i_ret(fn, i, ops)
            return self.string_op(i, base, pre)
        if mn.startswith("lock "):
            return self.lock_op(i, mn[5:])
        if mn in ("movsb", "movsw", "movsd", "movsq", "stosb", "stosw", "stosd", "stosq",
                  "lodsb", "lodsw", "lodsd", "lodsq", "scasb", "scasw", "scasd", "scasq",
                  "cmpsb", "cmpsw", "cmpsd", "cmpsq") and not any(self.is_xmm(i, o) for o in ops):
            return self.string_op(i, mn, None)
        h = getattr(self, "i_" + mn, None)
        if h:
            return h(fn, i, ops)
        if mn in JCC:
            return "if (%s) %s" % (JCC[mn], self.target_code(fn, ops[0].imm, False))
        if mn.startswith("cmov") and mn[4:] in COND:
            src = self.get(i, ops[1])
            d = ops[0]
            return self.set(i, d, "%s ? %s : %s" % (COND[mn[4:]], src, self.get(i, d)))
        if mn.startswith("set") and mn[3:] in COND:
            return self.set(i, ops[0], "(%s) ? 1 : 0" % COND[mn[3:]])
        if mn.startswith("vf"):
            return self.fma(i, ops)
        if mn.startswith("v"):
            return self.vex(fn, i, ops)
        r = self.sse(i, mn, ops)
        if r is not None:
            return r
        raise Unsupported("")

    # ---- integer ----
    def i_nop(self, fn, i, ops): return ";"
    i_pause = i_lfence = i_sfence = i_prefetcht0 = i_prefetcht1 = i_prefetcht2 = i_prefetchnta = i_prefetchw = i_nop
    i_clflush = i_endbr64 = i_nop

    def i_mfence(self, fn, i, ops): return "__atomic_thread_fence(__ATOMIC_SEQ_CST);"

    def i_int(self, fn, i, ops):
        # int 0x29 = __fastfail, int 0x2c = assertion failure: both end the process
        return "rt_trap(c, 0x%Xull, \"int 0x%X\");" % (i.address, ops[0].imm)

    def i_int3(self, fn, i, ops): return "rt_trap(c, 0x%Xull, \"int3\");" % i.address
    def i_ud2(self, fn, i, ops): return "rt_trap(c, 0x%Xull, \"ud2\");" % i.address
    def i_hlt(self, fn, i, ops): return "rt_trap(c, 0x%Xull, \"hlt\");" % i.address

    def i_mov(self, fn, i, ops):
        if any(self.is_xmm(i, o) for o in ops):
            raise Unsupported("xmm")
        return self.set(i, ops[0], self.get(i, ops[1], ops[0].size))
    i_movabs = i_mov

    def i_lea(self, fn, i, ops):
        m = ops[1]
        a = self.addr(i, m)
        if m.mem.segment:
            raise Unsupported("lea seg")
        return self.rset(i.reg_name(ops[0].reg), a)

    def i_movzx(self, fn, i, ops):
        return self.set(i, ops[0], self.get(i, ops[1]))

    def i_movsx(self, fn, i, ops):
        return self.set(i, ops[0], "(%s)(%s)%s" % (UT[ops[0].size], ST[ops[1].size], self.get(i, ops[1])))
    i_movsxd = i_movsx

    def i_cdqe(self, fn, i, ops): return "rax = (uint64_t)(int64_t)(int32_t)rax;"
    def i_cwde(self, fn, i, ops): return "rax = (uint32_t)(int32_t)(int16_t)rax;"
    def i_cbw(self, fn, i, ops): return self.rset("ax", "(int16_t)(int8_t)rax")
    def i_cdq(self, fn, i, ops): return "rdx = ((int32_t)rax < 0) ? 0xFFFFFFFFull : 0;"
    def i_cqo(self, fn, i, ops): return "rdx = (uint64_t)((int64_t)rax >> 63);"
    def i_cwd(self, fn, i, ops): return self.rset("dx", "((int16_t)rax < 0) ? 0xFFFF : 0")

    def binop(self, i, ops, fn_name, store=True):
        n = ops[0].size * 8
        a = self.get(i, ops[0]); b = self.get(i, ops[1], ops[0].size)
        e = "%s%d(%s, %s, &f)" % (fn_name, n, a, b)
        return self.set(i, ops[0], e) if store else "(void)%s;" % e

    def i_add(self, fn, i, ops): return self.binop(i, ops, "add")
    def i_adc(self, fn, i, ops): return self.binop(i, ops, "adc")
    def i_sub(self, fn, i, ops):
        if ops[0].type == x86.X86_OP_REG and ops[1].type == x86.X86_OP_REG and ops[0].reg == ops[1].reg:
            return self.set(i, ops[0], "logic%d(0, &f)" % (ops[0].size * 8)) + " f.cf = 0; f.of = 0;"
        return self.binop(i, ops, "sub")
    def i_sbb(self, fn, i, ops): return self.binop(i, ops, "sbb")
    def i_cmp(self, fn, i, ops): return self.binop(i, ops, "sub", False)

    def logic(self, i, ops, op, store=True):
        n = ops[0].size * 8
        if op == "^" and ops[1].type == x86.X86_OP_REG and ops[0].type == x86.X86_OP_REG and ops[0].reg == ops[1].reg:
            e = "logic%d(0, &f)" % n
        else:
            e = "logic%d((%s)(%s %s %s), &f)" % (n, UT[ops[0].size], self.get(i, ops[0]), op, self.get(i, ops[1], ops[0].size))
        return self.set(i, ops[0], e) if store else "(void)%s;" % e

    def i_and(self, fn, i, ops): return self.logic(i, ops, "&")
    def i_or(self, fn, i, ops): return self.logic(i, ops, "|")
    def i_xor(self, fn, i, ops): return self.logic(i, ops, "^")
    def i_test(self, fn, i, ops): return self.logic(i, ops, "&", False)

    def i_not(self, fn, i, ops): return self.set(i, ops[0], "~%s" % self.get(i, ops[0]))
    def i_inc(self, fn, i, ops): return self.set(i, ops[0], "inc%d(%s, &f)" % (ops[0].size * 8, self.get(i, ops[0])))
    def i_dec(self, fn, i, ops): return self.set(i, ops[0], "dec%d(%s, &f)" % (ops[0].size * 8, self.get(i, ops[0])))
    def i_neg(self, fn, i, ops): return self.set(i, ops[0], "neg%d(%s, &f)" % (ops[0].size * 8, self.get(i, ops[0])))

    def shift(self, i, ops, name):
        n = ops[0].size * 8
        cnt = self.get(i, ops[1], 1) if len(ops) > 1 else "1"
        return self.set(i, ops[0], "%s%d(%s, (uint32_t)%s, &f)" % (name, n, self.get(i, ops[0]), cnt))
    def i_shl(self, fn, i, ops): return self.shift(i, ops, "shl")
    i_sal = i_shl
    def i_shr(self, fn, i, ops): return self.shift(i, ops, "shr")
    def i_sar(self, fn, i, ops): return self.shift(i, ops, "sar")
    def i_rol(self, fn, i, ops): return self.shift(i, ops, "rol")
    def rotc(self, i, ops, left):
        # rotate through carry (N+1 bits), inline so x64.h (and every generated file) stays unchanged
        n = ops[0].size * 8
        T = UT[ops[0].size]
        cnt = self.get(i, ops[1], 1) if len(ops) > 1 else "1"
        if left:
            step = "uint32_t nc_ = (uint32_t)((a_ >> %d) & 1); a_ = (%s)((a_ << 1) | (%s)c_); c_ = nc_;" % (n - 1, T, T)
            of = "f.of = (uint32_t)(((a_ >> %d) & 1) ^ c_);" % (n - 1)
        else:
            step = "uint32_t nc_ = (uint32_t)(a_ & 1); a_ = (%s)((a_ >> 1) | ((%s)c_ << %d)); c_ = nc_;" % (T, T, n - 1)
            of = "f.of = (uint32_t)(((a_ >> %d) ^ (a_ >> %d)) & 1);" % (n - 1, n - 2)
        expr = ("({ %s a_ = %s; uint32_t n_ = ((uint32_t)%s) & %d; n_ %%= %d; uint32_t c_ = f.cf; "
                "for (uint32_t k_ = 0; k_ < n_; k_++) { %s } if (n_) { f.cf = c_; %s } a_; })"
                % (T, self.get(i, ops[0]), cnt, 63 if n == 64 else 31, n + 1, step, of))
        return self.set(i, ops[0], expr)
    def i_rcl(self, fn, i, ops): return self.rotc(i, ops, True)
    def i_rcr(self, fn, i, ops): return self.rotc(i, ops, False)
    def i_movnti(self, fn, i, ops): return self.i_mov(fn, i, ops)   # non-temporal hint only
    def i_ror(self, fn, i, ops): return self.shift(i, ops, "ror")

    def shd(self, i, ops, left):
        s = ops[0].size
        if s not in (4, 8):
            raise Unsupported("shxd16")
        n = s * 8
        a, b, cnt = self.get(i, ops[0]), self.get(i, ops[1]), self.get(i, ops[2], 1)
        m = n - 1
        if left:
            e = "(%s)((%s << _n) | (%s >> (%d - _n)))" % (UT[s], a, b, n)
            cf = "(%s >> (%d - _n)) & 1" % (a, n)
        else:
            e = "(%s)((%s >> _n) | (%s << (%d - _n)))" % (UT[s], a, b, n)
            cf = "(%s >> (_n - 1)) & 1" % a
        return ("{ uint32_t _n = (uint32_t)%s & %d; if (_n) { f.cf = (uint32_t)(%s); %s r_ = %s; "
                "f.zf = r_ == 0; f.sf = (%s)r_ < 0; f.pf = par8(r_); %s } }"
                % (cnt, 63 if s == 8 else 31, cf, UT[s], e, ST[s], self.set(i, ops[0], "r_")))
    def i_shld(self, fn, i, ops): return self.shd(i, ops, True)
    def i_shrd(self, fn, i, ops): return self.shd(i, ops, False)

    def i_imul(self, fn, i, ops):
        if len(ops) == 1:
            return self.muldiv(i, ops, "imul")
        s = ops[0].size; n = s * 8
        a = self.get(i, ops[1] if len(ops) == 3 else ops[0], s)
        b = self.get(i, ops[2] if len(ops) == 3 else ops[1], s)
        return self.set(i, ops[0], "imul%d(%s, %s, &f)" % (n, a, b))

    def i_mul(self, fn, i, ops): return self.muldiv(i, ops, "mul")
    def i_div(self, fn, i, ops): return self.muldiv(i, ops, "div")
    def i_idiv(self, fn, i, ops): return self.muldiv(i, ops, "idiv")

    def muldiv(self, i, ops, kind):
        s = ops[0].size; v = self.get(i, ops[0])
        W = {1: "uint16_t", 2: "uint32_t", 4: "uint64_t", 8: "unsigned __int128"}[s]
        SW = {1: "int16_t", 2: "int32_t", 4: "int64_t", 8: "__int128"}[s]
        if s == 1:
            lo_get = "(uint16_t)rax"
            put = lambda q, r: self.rset("al", q) + " " + self.rset("ah", r)
        else:
            lo, hi = {2: ("ax", "dx"), 4: ("eax", "edx"), 8: ("rax", "rdx")}[s]
            lo_get = "(((%s)(%s)%s << %d) | (%s)%s)" % (W, UT[s], self.rget(hi), s * 8, UT[s], self.rget(lo))
            put = lambda q, r: self.rset(lo, q) + " " + self.rset(hi, r)
        if kind == "mul":
            if s == 1:
                return ("{ uint16_t p_ = (uint16_t)((uint8_t)rax * (uint16_t)%s); %s f.cf = f.of = (p_ >> 8) != 0; }"
                        % (v, self.rset("ax", "p_")))
            return ("{ %s p_ = (%s)%s * (%s)(%s)%s; %s f.cf = f.of = (%s)(p_ >> %d) != 0; }"
                    % (W, W, self.rget({2: "ax", 4: "eax", 8: "rax"}[s]), W, UT[s], v,
                       put("(%s)p_" % UT[s], "(%s)(p_ >> %d)" % (UT[s], s * 8)), UT[s], s * 8))
        if kind == "imul":
            if s == 1:
                return ("{ int16_t p_ = (int16_t)((int8_t)rax * (int8_t)%s); %s f.cf = f.of = p_ != (int8_t)p_; }"
                        % (v, self.rset("ax", "p_")))
            return ("{ %s p_ = (%s)(%s)%s * (%s)(%s)%s; %s f.cf = f.of = p_ != (%s)(%s)p_; }"
                    % (SW, SW, ST[s], self.rget({2: "ax", 4: "eax", 8: "rax"}[s]), SW, ST[s], v,
                       put("(%s)p_" % UT[s], "(%s)(p_ >> %d)" % (UT[s], s * 8)), SW, ST[s]))
        trap = "rt_trap(c, 0x%Xull, \"divide error\");" % i.address
        if kind == "div":
            return ("{ %s d_ = (%s)%s; if (!d_) %s %s n_ = %s; %s q_ = n_ / d_; if (q_ >> %d) %s %s }"
                    % (W, UT[s], v, trap, W, lo_get, W, s * 8, trap, put("(%s)q_" % UT[s], "(%s)(n_ %% d_)" % UT[s])))
        return ("{ %s d_ = (%s)(%s)%s; if (!d_) %s %s n_ = (%s)%s; if (d_ == -1 && n_ == (%s)((%s)1 << %d) * -1) %s "
                "%s q_ = n_ / d_; if (q_ != (%s)q_) %s %s }"
                % (SW, SW, ST[s], v, trap, SW, SW, lo_get, SW, SW, s * 8 * 2 - 1, trap,
                   SW, ST[s], trap, put("(%s)q_" % UT[s], "(%s)(n_ %% d_)" % UT[s])))

    def i_xchg(self, fn, i, ops):
        a, b = ops
        if a.type == x86.X86_OP_REG and b.type == x86.X86_OP_REG and a.reg == b.reg:
            return self.set(i, a, self.get(i, a))   # xchg eax,eax still zero-extends
        if a.type == x86.X86_OP_MEM or b.type == x86.X86_OP_MEM:
            m, r = (a, b) if a.type == x86.X86_OP_MEM else (b, a)
            return ("{ %s o_ = __atomic_exchange_n((%s *)P(%s), %s, __ATOMIC_SEQ_CST); %s }"
                    % (UT[m.size], UT[m.size], self.addr(i, m), self.get(i, r), self.set(i, r, "o_")))
        return "{ %s t_ = %s; %s %s }" % (UT[a.size], self.get(i, a), self.set(i, a, self.get(i, b)), self.set(i, b, "t_"))

    def bt(self, i, ops, op):
        s = ops[0].size; n = s * 8
        if ops[0].type == x86.X86_OP_MEM and ops[1].type == x86.X86_OP_REG:
            # bit string: the offset may reach outside the operand
            base = self.addr(i, ops[0])
            off = "(int64_t)(%s)%s" % (ST[ops[1].size], self.get(i, ops[1]))
            a = "(%s + (uint64_t)((%s >> 3) & ~%dll))" % (base, off, s - 1)
            bit = "(uint32_t)(%s & %d)" % (off, n - 1)
            mem = self.mem(s, "a_")
            code = "{ uint64_t a_ = %s; uint32_t b_ = %s; f.cf = (uint32_t)((%s >> b_) & 1); " % (a, bit, mem)
        else:
            bit = "(uint32_t)(%s & %d)" % (self.get(i, ops[1], ops[1].size if ops[1].type != x86.X86_OP_IMM else 1), n - 1)
            code = "{ uint32_t b_ = %s; f.cf = (uint32_t)((%s >> b_) & 1); " % (bit, self.get(i, ops[0]))
            mem = None
        tgt = mem
        upd = {"bts": "| ((%s)1 << b_)", "btr": "& ~((%s)1 << b_)", "btc": "^ ((%s)1 << b_)"}.get(op)
        if upd:
            upd = upd % UT[s]
            if tgt:
                code += "%s = (%s)(%s %s); " % (tgt, UT[s], tgt, upd)
            else:
                code += self.set(i, ops[0], "%s %s" % (self.get(i, ops[0]), upd)) + " "
        return code + "}"
    def i_bt(self, fn, i, ops): return self.bt(i, ops, "bt")
    def i_bts(self, fn, i, ops): return self.bt(i, ops, "bts")
    def i_btr(self, fn, i, ops): return self.bt(i, ops, "btr")
    def i_btc(self, fn, i, ops): return self.bt(i, ops, "btc")

    def i_bsf(self, fn, i, ops):
        return "{ uint64_t d_ = %s; BSF(d_, (%s)%s, f); %s }" % (REG[i.reg_name(ops[0].reg)][0], UT[ops[1].size], self.get(i, ops[1]), self.set(i, ops[0], "d_"))
    def i_bsr(self, fn, i, ops):
        return "{ uint64_t d_ = %s; BSR(d_, (%s)%s, f); %s }" % (REG[i.reg_name(ops[0].reg)][0], UT[ops[1].size], self.get(i, ops[1]), self.set(i, ops[0], "d_"))
    def i_tzcnt(self, fn, i, ops):
        s = ops[0].size
        return "{ %s v_ = %s; f.cf = v_ == 0; %s f.zf = v_ != 0 && (v_ & 1); }" % (
            UT[s], self.get(i, ops[1]), self.set(i, ops[0], "v_ ? __builtin_ctzll(v_) : %d" % (s * 8)))
    def i_lzcnt(self, fn, i, ops):
        s = ops[0].size
        return "{ %s v_ = %s; f.cf = v_ == 0; %s f.zf = v_ && (v_ >> %d); }" % (
            UT[s], self.get(i, ops[1]), self.set(i, ops[0], "v_ ? __builtin_clzll(v_) - %d : %d" % (64 - s * 8, s * 8)), s * 8 - 1)
    def i_popcnt(self, fn, i, ops):
        return "{ uint64_t v_ = %s; f.zf = v_ == 0; f.cf = f.of = f.sf = f.pf = 0; %s }" % (
            self.get(i, ops[1]), self.set(i, ops[0], "__builtin_popcountll(v_)"))
    def i_bswap(self, fn, i, ops):
        s = ops[0].size
        return self.set(i, ops[0], "__builtin_bswap%d(%s)" % (s * 8, self.get(i, ops[0])))

    def i_push(self, fn, i, ops):
        s = ops[0].size if ops[0].type != x86.X86_OP_IMM else 8
        if s == 2:
            return "rsp -= 2; M16(rsp) = %s;" % self.get(i, ops[0])
        v = self.get(i, ops[0]) if ops[0].type != x86.X86_OP_IMM else "0x%Xull" % (ops[0].imm & MASK[8])
        return "{ uint64_t v_ = %s; rsp -= 8; M64(rsp) = v_; }" % v

    def i_pop(self, fn, i, ops):
        if ops[0].size == 2:
            return "{ uint16_t v_ = M16(rsp); rsp += 2; %s }" % self.set(i, ops[0], "v_")
        return "{ uint64_t v_ = M64(rsp); rsp += 8; %s }" % self.set(i, ops[0], "v_")

    def i_leave(self, fn, i, ops): return "rsp = rbp; rbp = M64(rsp); rsp += 8;"

    def eflags(self):
        return "((uint64_t)f.cf | 2 | (f.pf << 2) | (f.zf << 6) | (f.sf << 7) | (c->df << 10) | (f.of << 11) | 0x200)"
    def i_pushfq(self, fn, i, ops): return "rsp -= 8; M64(rsp) = %s;" % self.eflags()
    def i_popfq(self, fn, i, ops):
        return ("{ uint64_t e_ = M64(rsp); rsp += 8; f.cf = e_ & 1; f.pf = (e_ >> 2) & 1; f.zf = (e_ >> 6) & 1; "
                "f.sf = (e_ >> 7) & 1; c->df = (e_ >> 10) & 1; f.of = (e_ >> 11) & 1; }")
    def i_lahf(self, fn, i, ops): return self.rset("ah", "(f.cf | 2 | (f.pf << 2) | (f.zf << 6) | (f.sf << 7))")
    def i_sahf(self, fn, i, ops):
        return "{ uint32_t e_ = (uint32_t)(rax >> 8); f.cf = e_ & 1; f.pf = (e_ >> 2) & 1; f.zf = (e_ >> 6) & 1; f.sf = (e_ >> 7) & 1; }"
    def i_clc(self, fn, i, ops): return "f.cf = 0;"
    def i_stc(self, fn, i, ops): return "f.cf = 1;"
    def i_cmc(self, fn, i, ops): return "f.cf ^= 1;"
    def i_cld(self, fn, i, ops): return "c->df = 0;"
    def i_std(self, fn, i, ops): return "c->df = 1;"

    def i_rdtsc(self, fn, i, ops): return "{ uint64_t t_ = rt_rdtsc(); rax = (uint32_t)t_; rdx = t_ >> 32; }"
    def i_cpuid(self, fn, i, ops): return "%s rt_cpuid(c); %s" % (SPILL, LOAD)
    def i_xgetbv(self, fn, i, ops): return "rax = 3; rdx = 0;"   # XCR0: x87 + SSE state only, no AVX

    def i_xadd(self, fn, i, ops): return self.lock_op(i, "xadd")
    def i_cmpxchg(self, fn, i, ops): return self.lock_op(i, "cmpxchg")

    def i_cmpxchg16b(self, fn, i, ops):
        a = self.addr(i, ops[0])
        return ("{ unsigned __int128 e_ = ((unsigned __int128)rdx << 64) | rax, n_ = ((unsigned __int128)rcx << 64) | rbx; "
                "f.zf = __atomic_compare_exchange_n((unsigned __int128 *)P(%s), &e_, n_, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); "
                "if (!f.zf) { rax = (uint64_t)e_; rdx = (uint64_t)(e_ >> 64); } }" % a)

    # ---- calls / jumps ----
    def i_call(self, fn, i, ops):
        ret = i.address + i.size
        push = "rsp -= 8; M64(rsp) = 0x%Xull;" % ret
        o = ops[0]
        if o.type == x86.X86_OP_IMM:
            t = o.imm
            if self.im.note_func(t):
                self.calls.add(t)
                return "%s %s f_%X(c); %s" % (push, SPILL, t, LOAD)
            return "%s %s rt_call(c, 0x%Xull); %s" % (push, SPILL, t, LOAD)
        tgt = self.get(i, o, 8)
        cmt = ""
        if o.type == x86.X86_OP_MEM and o.mem.base and i.reg_name(o.mem.base) == "rip":
            iat = (i.address + i.size + o.mem.disp) & MASK[8]
            cmt = " /* %s */" % self.im.imports.get(iat - self.im.base + self.im.base, "")
            if iat in self.im.imports:
                cmt = " /* %s */" % self.im.imports[iat]
        return "{ uint64_t t_ = %s; %s %s rt_call(c, t_); %s }%s" % (tgt, push, SPILL, LOAD, cmt)

    def i_ret(self, fn, i, ops):
        extra = ops[0].imm if ops else 0
        return "rsp += %d; %s return;" % (8 + extra, SPILL)

    def i_jmp(self, fn, i, ops):
        o = ops[0]
        if o.type == x86.X86_OP_IMM:
            return self.target_code(fn, o.imm, True)
        tgt = self.get(i, o, 8)
        if i.address in fn.tables:
            cases = " ".join("case 0x%Xull: goto L_%X;" % (t, t) for t in fn.tables[i.address])
            return "{ uint64_t t_ = %s; switch (t_) { %s default: { %s rt_call(c, t_); return; } } }" % (tgt, cases, SPILL)
        self.untabled += 1
        return "{ uint64_t t_ = %s; %s rt_call(c, t_); return; }" % (tgt, SPILL)

    def i_jrcxz(self, fn, i, ops): return "if (!rcx) %s" % self.target_code(fn, ops[0].imm, False)
    def i_jecxz(self, fn, i, ops): return "if (!(uint32_t)rcx) %s" % self.target_code(fn, ops[0].imm, False)
    def i_loop(self, fn, i, ops): return "if (--rcx) %s" % self.target_code(fn, ops[0].imm, False)
    def i_loope(self, fn, i, ops): return "if (--rcx && f.zf) %s" % self.target_code(fn, ops[0].imm, False)
    def i_loopne(self, fn, i, ops): return "if (--rcx && !f.zf) %s" % self.target_code(fn, ops[0].imm, False)

    # ---- string ops ----
    def string_op(self, i, base, pre):
        s = {"b": 1, "w": 2, "d": 4, "q": 8}[base[-1]]
        kind = base[:-1]
        step = "(c->df ? -%d : %d)" % (s, s)
        acc = self.rget({1: "al", 2: "ax", 4: "eax", 8: "rax"}[s])
        M = {1: "M8", 2: "M16", 4: "M32", 8: "M64"}[s]
        if kind == "stos":
            one = "%s(rdi) = %s; rdi += %s;" % (M, acc, step)
        elif kind == "movs":
            one = "%s(rdi) = %s(rsi); rdi += %s; rsi += %s;" % (M, M, step, step)
        elif kind == "lods":
            one = "%s rsi += %s;" % (self.rset({1: "al", 2: "ax", 4: "eax", 8: "rax"}[s], "%s(rsi)" % M), step)
        elif kind == "scas":
            one = "(void)sub%d(%s, %s(rdi), &f); rdi += %s;" % (s * 8, acc, M, step)
        elif kind == "cmps":
            one = "(void)sub%d(%s(rsi), %s(rdi), &f); rsi += %s; rdi += %s;" % (s * 8, M, M, step, step)
        else:
            raise Unsupported("string " + base)
        if not pre:
            return "{ %s }" % one
        if kind in ("scas", "cmps"):
            cond = "f.zf" if pre in ("repe", "repz", "rep") else "!f.zf"
            return "while (rcx) { %s rcx--; if (!(%s)) break; }" % (one, cond)
        if kind == "stos" and s == 1:
            return "if (rcx) { if (!c->df) { memset((void *)P(rdi), (uint8_t)rax, rcx); rdi += rcx; rcx = 0; } else while (rcx) { %s rcx--; } }" % one
        if kind == "movs" and s == 1:
            return "while (rcx) { %s rcx--; }" % one
        return "while (rcx) { %s rcx--; }" % one

    # ---- locked read-modify-write ----
    def lock_op(self, i, op):
        ops = i.operands
        d = ops[0]
        s = d.size; n = s * 8; T = UT[s]
        if d.type != x86.X86_OP_MEM:
            if op in ("xadd", "cmpxchg"):
                pass
            else:
                raise Unsupported("lock reg")
        if d.type == x86.X86_OP_MEM:
            p = "((%s *)P(%s))" % (T, self.addr(i, d))
        else:
            p = None
        if op in ("add", "sub", "and", "or", "xor"):
            v = self.get(i, ops[1], s)
            fa = {"add": "add", "sub": "sub", "and": "and", "or": "or", "xor": "xor"}[op]
            if op in ("add", "sub"):
                return "{ %s v_ = %s; %s o_ = __atomic_fetch_%s(%s, v_, __ATOMIC_SEQ_CST); (void)%s%d(o_, v_, &f); }" % (T, v, T, fa, p, op, n)
            cop = {"and": "&", "or": "|", "xor": "^"}[op]
            return "{ %s v_ = %s; %s o_ = __atomic_fetch_%s(%s, v_, __ATOMIC_SEQ_CST); (void)logic%d((%s)(o_ %s v_), &f); }" % (T, v, T, fa, p, n, T, cop)
        if op in ("inc", "dec"):
            return "{ %s o_ = __atomic_fetch_%s(%s, 1, __ATOMIC_SEQ_CST); (void)%s%d(o_, &f); }" % (T, "add" if op == "inc" else "sub", p, op, n)
        if op == "neg":
            return "{ %s o_ = __atomic_load_n(%s, __ATOMIC_SEQ_CST); while (!__atomic_compare_exchange_n(%s, &o_, (%s)-o_, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)); (void)neg%d(o_, &f); }" % (T, p, p, T, n)
        if op == "not":
            return "{ (void)__atomic_fetch_xor(%s, (%s)~0ull, __ATOMIC_SEQ_CST); }" % (p, T)
        if op == "xadd":
            r = ops[1]
            if p is None:
                return "{ %s a_ = %s, b_ = %s; %s %s }" % (T, self.get(i, d), self.get(i, r), self.set(i, r, "a_"), self.set(i, d, "add%d(a_, b_, &f)" % n))
            return "{ %s v_ = %s; %s o_ = __atomic_fetch_add(%s, v_, __ATOMIC_SEQ_CST); (void)add%d(o_, v_, &f); %s }" % (T, self.get(i, r), T, p, n, self.set(i, r, "o_"))
        if op == "cmpxchg":
            r = ops[1]
            acc = {1: "al", 2: "ax", 4: "eax", 8: "rax"}[s]
            if p is None:
                return ("{ %s o_ = %s; (void)sub%d(%s, o_, &f); if (f.zf) { %s } else { %s } }"
                        % (T, self.get(i, d), n, self.rget(acc), self.set(i, d, self.get(i, r)), self.rset(acc, "o_")))
            return ("{ %s e_ = %s, o_; o_ = e_; int ok_ = __atomic_compare_exchange_n(%s, &o_, %s, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); "
                    "(void)sub%d(e_, o_, &f); if (!ok_) { %s } }" % (T, self.rget(acc), p, self.get(i, r), n, self.rset(acc, "o_")))
        if op in ("bts", "btr", "btc") and ops[1].type == x86.X86_OP_IMM:
            b = ops[1].imm & (n - 1)
            fa = {"bts": "or", "btr": "and", "btc": "xor"}[op]
            mask = ("(%s)~((%s)1 << %d)" if op == "btr" else "((%s)1 << %d)") % ((T, T, b) if op == "btr" else (T, b))
            return "{ %s o_ = __atomic_fetch_%s(%s, %s, __ATOMIC_SEQ_CST); f.cf = (o_ >> %d) & 1; }" % (T, fa, p, mask, b)
        if op in ("bts", "btr", "btc") and ops[1].type == x86.X86_OP_REG and p is not None:
            # bit string with a register offset (signed; may reach outside the operand), atomic
            off = "(int64_t)(%s)%s" % (ST[ops[1].size], self.get(i, ops[1]))
            fa = {"bts": "or", "btr": "and", "btc": "xor"}[op]
            mask = "(%s)~((%s)1 << b_)" % (T, T) if op == "btr" else "((%s)1 << b_)" % T
            return ("{ int64_t o64_ = %s; %s *p_ = (%s *)P(%s + (uint64_t)((o64_ >> 3) & ~%dll)); uint32_t b_ = (uint32_t)(o64_ & %d); "
                    "%s o_ = __atomic_fetch_%s(p_, %s, __ATOMIC_SEQ_CST); f.cf = (uint32_t)((o_ >> b_) & 1); }"
                    % (off, T, T, self.addr(i, d), s - 1, n - 1, T, fa, mask))
        if op == "xchg":
            return self.i_xchg(None, i, ops)
        if op == "cmpxchg16b":
            return self.i_cmpxchg16b(None, i, ops)
        raise Unsupported("lock " + op)

    # ---- SSE ----
    LANES = {"ps": ("f", 4, "float"), "pd": ("d", 2, "double"), "ss": ("f", 1, "float"), "sd": ("d", 1, "double")}
    FARITH = {"add": "a + b", "sub": "a - b", "mul": "a * b", "div": "a / b"}
    PINT = {  # mnemonic: (lane field, count, C type, expr)
        "paddb": ("b", 16, "uint8_t", "a + b"), "paddw": ("w", 8, "uint16_t", "a + b"),
        "paddd": ("u", 4, "uint32_t", "a + b"), "paddq": ("q", 2, "uint64_t", "a + b"),
        "psubb": ("b", 16, "uint8_t", "a - b"), "psubw": ("w", 8, "uint16_t", "a - b"),
        "psubd": ("u", 4, "uint32_t", "a - b"), "psubq": ("q", 2, "uint64_t", "a - b"),
        "pand": ("q", 2, "uint64_t", "a & b"), "pandn": ("q", 2, "uint64_t", "~a & b"),
        "por": ("q", 2, "uint64_t", "a | b"), "pxor": ("q", 2, "uint64_t", "a ^ b"),
        "andps": ("q", 2, "uint64_t", "a & b"), "andnps": ("q", 2, "uint64_t", "~a & b"),
        "orps": ("q", 2, "uint64_t", "a | b"), "xorps": ("q", 2, "uint64_t", "a ^ b"),
        "andpd": ("q", 2, "uint64_t", "a & b"), "andnpd": ("q", 2, "uint64_t", "~a & b"),
        "orpd": ("q", 2, "uint64_t", "a | b"), "xorpd": ("q", 2, "uint64_t", "a ^ b"),
        "pcmpeqb": ("b", 16, "uint8_t", "a == b ? 0xFF : 0"), "pcmpeqw": ("w", 8, "uint16_t", "a == b ? 0xFFFF : 0"),
        "pcmpeqd": ("u", 4, "uint32_t", "a == b ? 0xFFFFFFFFu : 0"), "pcmpeqq": ("q", 2, "uint64_t", "a == b ? ~0ull : 0"),
        "pcmpgtb": ("sb", 16, "int8_t", "a > b ? -1 : 0"), "pcmpgtw": ("sw", 8, "int16_t", "a > b ? -1 : 0"),
        "pcmpgtd": ("i", 4, "int32_t", "a > b ? -1 : 0"), "pcmpgtq": ("sq", 2, "int64_t", "a > b ? -1 : 0"),
        "pmullw": ("w", 8, "uint16_t", "a * b"), "pmulld": ("u", 4, "uint32_t", "a * b"),
        "pmulhw": ("sw", 8, "int16_t", "(int16_t)(((int32_t)a * b) >> 16)"),
        "pmulhuw": ("w", 8, "uint16_t", "(uint16_t)(((uint32_t)a * b) >> 16)"),
        "pmaxsd": ("i", 4, "int32_t", "a > b ? a : b"), "pminsd": ("i", 4, "int32_t", "a < b ? a : b"),
        "pmaxud": ("u", 4, "uint32_t", "a > b ? a : b"), "pminud": ("u", 4, "uint32_t", "a < b ? a : b"),
        "pmaxsw": ("sw", 8, "int16_t", "a > b ? a : b"), "pminsw": ("sw", 8, "int16_t", "a < b ? a : b"),
        "pmaxub": ("b", 16, "uint8_t", "a > b ? a : b"), "pminub": ("b", 16, "uint8_t", "a < b ? a : b"),
        "pmaxsb": ("sb", 16, "int8_t", "a > b ? a : b"), "pminsb": ("sb", 16, "int8_t", "a < b ? a : b"),
        "pmaxuw": ("w", 8, "uint16_t", "a > b ? a : b"), "pminuw": ("w", 8, "uint16_t", "a < b ? a : b"),
        "pavgb": ("b", 16, "uint8_t", "(a + b + 1) >> 1"), "pavgw": ("w", 8, "uint16_t", "(a + b + 1) >> 1"),
        "paddsb": ("sb", 16, "int8_t", "sat8s(a + b)"), "paddsw": ("sw", 8, "int16_t", "sat16s(a + b)"),
        "paddusb": ("b", 16, "uint8_t", "sat8u(a + b)"), "paddusw": ("w", 8, "uint16_t", "sat16u(a + b)"),
        "psubsb": ("sb", 16, "int8_t", "sat8s(a - b)"), "psubsw": ("sw", 8, "int16_t", "sat16s(a - b)"),
        "psubusb": ("b", 16, "uint8_t", "sat8u(a - b)"), "psubusw": ("w", 8, "uint16_t", "sat16u(a - b)"),
        "pabsd": ("i", 4, "int32_t", "b < 0 ? -b : b"), "pabsw": ("sw", 8, "int16_t", "b < 0 ? -b : b"),
        "pabsb": ("sb", 16, "int8_t", "b < 0 ? -b : b"),
        "addps": ("f", 4, "float", "a + b"), "subps": ("f", 4, "float", "a - b"), "mulps": ("f", 4, "float", "a * b"),
        "divps": ("f", 4, "float", "a / b"), "minps": ("f", 4, "float", "minf_x(a, b)"), "maxps": ("f", 4, "float", "maxf_x(a, b)"),
        "addpd": ("d", 2, "double", "a + b"), "subpd": ("d", 2, "double", "a - b"), "mulpd": ("d", 2, "double", "a * b"),
        "divpd": ("d", 2, "double", "a / b"), "minpd": ("d", 2, "double", "mind_x(a, b)"), "maxpd": ("d", 2, "double", "maxd_x(a, b)"),
        "sqrtps": ("f", 4, "float", "sqrtf(b)"), "sqrtpd": ("d", 2, "double", "sqrt(b)"),
        "rcpps": ("f", 4, "float", "1.0f / b"), "rsqrtps": ("f", 4, "float", "1.0f / sqrtf(b)"),
        "cvtdq2ps": (("f", "i"), 4, "float", "(float)b"), "cvttps2dq": (("i", "f"), 4, "int32_t", "cvtt_f2i32(b)"),
        "cvtps2dq": (("i", "f"), 4, "int32_t", "cvt_f2i32(b)"),
    }
    SCAL = {"addss": ("f", "float", "a + b"), "subss": ("f", "float", "a - b"), "mulss": ("f", "float", "a * b"),
            "divss": ("f", "float", "a / b"), "minss": ("f", "float", "minf_x(a, b)"), "maxss": ("f", "float", "maxf_x(a, b)"),
            "sqrtss": ("f", "float", "sqrtf(b)"), "rcpss": ("f", "float", "1.0f / b"), "rsqrtss": ("f", "float", "1.0f / sqrtf(b)"),
            "addsd": ("d", "double", "a + b"), "subsd": ("d", "double", "a - b"), "mulsd": ("d", "double", "a * b"),
            "divsd": ("d", "double", "a / b"), "minsd": ("d", "double", "mind_x(a, b)"), "maxsd": ("d", "double", "maxd_x(a, b)"),
            "sqrtsd": ("d", "double", "sqrt(b)")}

    def xsrc_scalar(self, i, op, field, ctype):
        if op.type == x86.X86_OP_MEM:
            return "%s(%s)" % ("MF32" if field == "f" else "MF64", self.addr(i, op))
        return "%s.%s[0]" % (self.xval(i, op), field)

    def sse(self, i, mn, ops):
        if mn in self.PINT:
            fld, cnt, ct, ex = self.PINT[mn]
            df, sf = (fld if isinstance(fld, tuple) else (fld, fld))
            d = self.xdst(i, ops[0]); s = self.xval(i, ops[1])
            if mn in ("xorps", "pxor", "xorpd") and not isinstance(ops[0], PseudoX) and ops[1].type == x86.X86_OP_REG and ops[0].reg == ops[1].reg:
                return "memset(&%s, 0, 16);" % d
            FT = {"f": "float", "d": "double", "i": "int32_t", "u": "uint32_t", "q": "uint64_t", "sq": "int64_t",
                  "b": "uint8_t", "sb": "int8_t", "w": "uint16_t", "sw": "int16_t"}
            return ("{ Xmm a_ = %s, b_ = %s; for (int k = 0; k < %d; k++) { %s a = a_.%s[k]; %s b = b_.%s[k]; (void)a; (void)b; a_.%s[k] = (%s)(%s); } %s = a_; }"
                    % (d, s, cnt, FT[df], df, FT[sf], sf, df, ct, ex, d))
        if mn in self.SCAL:
            fld, ct, ex = self.SCAL[mn]
            d = self.xdst(i, ops[0])
            return "{ %s b = %s, a = %s.%s[0]; (void)a; %s.%s[0] = %s; }" % (ct, self.xsrc_scalar(i, ops[1], fld, ct), d, fld, d, fld, ex)
        if mn in ("movaps", "movups", "movapd", "movupd", "movdqa", "movdqu", "lddqu", "movntps", "movntdq", "movntpd", "movdqa"):
            if ops[0].type == x86.X86_OP_MEM:
                return "MX(%s) = %s;" % (self.addr(i, ops[0]), self.xval(i, ops[1]))
            return "%s = %s;" % (self.xdst(i, ops[0]), self.xval(i, ops[1]))
        if mn in ("movss", "movsd"):
            fld, M, s = ("f", "MF32", 4) if mn == "movss" else ("d", "MF64", 8)
            if ops[0].type == x86.X86_OP_MEM:
                return "%s(%s) = %s.%s[0];" % (M, self.addr(i, ops[0]), self.xval(i, ops[1]), fld)
            d = self.xdst(i, ops[0])
            if ops[1].type == x86.X86_OP_MEM:
                return "{ Xmm t_ = {0}; t_.%s[0] = %s(%s); %s = t_; }" % (fld, M, self.addr(i, ops[1]), d)
            return "%s.%s[0] = %s.%s[0];" % (d, fld, self.xval(i, ops[1]), fld)
        if mn in ("movd", "movq"):
            s = 4 if mn == "movd" else 8
            fld = "u" if s == 4 else "q"
            if self.is_xmm(i, ops[0]) or isinstance(ops[0], PseudoX):
                d = self.xdst(i, ops[0])
                if self.is_xmm(i, ops[1]):
                    return "{ Xmm t_ = {0}; t_.q[0] = %s.q[0]; %s = t_; }" % (self.xval(i, ops[1]), d)
                return "{ Xmm t_ = {0}; t_.%s[0] = %s; %s = t_; }" % (fld, self.get(i, ops[1], s), d)
            return self.set(i, ops[0], "%s.%s[0]" % (self.xval(i, ops[1]), fld))
        if mn in ("movlps", "movlpd", "movhps", "movhpd"):
            k = 0 if "l" == mn[3] else 1
            if ops[0].type == x86.X86_OP_MEM:
                return "M64(%s) = %s.q[%d];" % (self.addr(i, ops[0]), self.xval(i, ops[1]), k)
            return "%s.q[%d] = M64(%s);" % (self.xdst(i, ops[0]), k, self.addr(i, ops[1]))
        if mn == "movlhps":
            return "%s.q[1] = %s.q[0];" % (self.xdst(i, ops[0]), self.xval(i, ops[1]))
        if mn == "movhlps":
            return "%s.q[0] = %s.q[1];" % (self.xdst(i, ops[0]), self.xval(i, ops[1]))
        if mn in ("movmskps", "movmskpd", "pmovmskb"):
            fld, n, sh = {"movmskps": ("u", 4, 31), "movmskpd": ("q", 2, 63), "pmovmskb": ("b", 16, 7)}[mn]
            return "{ Xmm s_ = %s; uint32_t m_ = 0; for (int k = 0; k < %d; k++) m_ |= (uint32_t)((s_.%s[k] >> %d) & 1) << k; %s }" % (
                self.xval(i, ops[1]), n, fld, sh, self.set(i, ops[0], "m_"))
        if mn in ("comiss", "ucomiss", "comisd", "ucomisd"):
            fld = "f" if mn.endswith("ss") else "d"
            ct = "float" if fld == "f" else "double"
            return "ucomi(%s.%s[0], %s, &f);" % (self.xval(i, ops[0]), fld, self.xsrc_scalar(i, ops[1], fld, ct))
        if mn.startswith("cmp") and mn[-2:] in ("ps", "ss", "pd", "sd"):
            sfx = mn[-2:]; pred = mn[3:-2]
            if pred == "":
                p = ops[2].imm & 7
            elif pred in CMPPRED:
                p = CMPPRED[pred]
            else:
                raise Unsupported("cmp pred " + pred)
            fld, cnt = {"ps": ("f", 4), "ss": ("f", 1), "pd": ("d", 2), "sd": ("d", 1)}[sfx]
            ifld = "u" if fld == "f" else "q"
            d = self.xdst(i, ops[0])
            if cnt == 1:
                ct = "float" if fld == "f" else "double"
                return "{ %s b = %s; %s.%s[0] = cmpf_pred(%s.%s[0], b, %d) ? ~(%s)0 : 0; }" % (
                    ct, self.xsrc_scalar(i, ops[1], fld, ct), d, ifld, d, fld, p, "uint32_t" if fld == "f" else "uint64_t")
            return "{ Xmm a_ = %s, b_ = %s; for (int k = 0; k < %d; k++) a_.%s[k] = cmpf_pred(a_.%s[k], b_.%s[k], %d) ? ~(%s)0 : 0; %s = a_; }" % (
                d, self.xval(i, ops[1]), cnt, ifld, fld, fld, p, "uint32_t" if fld == "f" else "uint64_t", d)
        if mn == "shufps":
            m = ops[2].imm
            d = self.xdst(i, ops[0])
            return "{ Xmm a_ = %s, b_ = %s, r_; r_.u[0] = a_.u[%d]; r_.u[1] = a_.u[%d]; r_.u[2] = b_.u[%d]; r_.u[3] = b_.u[%d]; %s = r_; }" % (
                d, self.xval(i, ops[1]), m & 3, (m >> 2) & 3, (m >> 4) & 3, (m >> 6) & 3, d)
        if mn == "shufpd":
            m = ops[2].imm
            d = self.xdst(i, ops[0])
            return "{ Xmm a_ = %s, b_ = %s, r_; r_.q[0] = a_.q[%d]; r_.q[1] = b_.q[%d]; %s = r_; }" % (d, self.xval(i, ops[1]), m & 1, (m >> 1) & 1, d)
        if mn == "pshufd":
            m = ops[2].imm
            return "{ Xmm b_ = %s, r_; r_.u[0] = b_.u[%d]; r_.u[1] = b_.u[%d]; r_.u[2] = b_.u[%d]; r_.u[3] = b_.u[%d]; %s = r_; }" % (
                self.xval(i, ops[1]), m & 3, (m >> 2) & 3, (m >> 4) & 3, (m >> 6) & 3, self.xdst(i, ops[0]))
        if mn in ("pshuflw", "pshufhw"):
            m = ops[2].imm; o = 0 if mn == "pshuflw" else 4
            sel = " ".join("r_.w[%d] = b_.w[%d];" % (o + k, o + ((m >> (2 * k)) & 3)) for k in range(4))
            return "{ Xmm b_ = %s, r_ = b_; %s %s = r_; }" % (self.xval(i, ops[1]), sel, self.xdst(i, ops[0]))
        UNP = {"unpcklps": ("u", 4, 0), "unpckhps": ("u", 4, 1), "unpcklpd": ("q", 2, 0), "unpckhpd": ("q", 2, 1),
               "punpcklbw": ("b", 16, 0), "punpckhbw": ("b", 16, 1), "punpcklwd": ("w", 8, 0), "punpckhwd": ("w", 8, 1),
               "punpckldq": ("u", 4, 0), "punpckhdq": ("u", 4, 1), "punpcklqdq": ("q", 2, 0), "punpckhqdq": ("q", 2, 1)}
        if mn in UNP:
            fld, n, hi = UNP[mn]
            d = self.xdst(i, ops[0])
            return "{ Xmm a_ = %s, b_ = %s, r_; for (int k = 0; k < %d; k++) { r_.%s[2 * k] = a_.%s[k + %d]; r_.%s[2 * k + 1] = b_.%s[k + %d]; } %s = r_; }" % (
                d, self.xval(i, ops[1]), n // 2, fld, fld, hi * n // 2, fld, fld, hi * n // 2, d)
        SH = {"psllw": ("w", 16, "<<"), "pslld": ("u", 32, "<<"), "psllq": ("q", 64, "<<"),
              "psrlw": ("w", 16, ">>"), "psrld": ("u", 32, ">>"), "psrlq": ("q", 64, ">>"),
              "psraw": ("sw", 16, ">>"), "psrad": ("i", 32, ">>")}
        if mn in SH:
            fld, bits, op = SH[mn]
            d = self.xdst(i, ops[0])
            cnt = "%d" % ops[1].imm if ops[1].type == x86.X86_OP_IMM else "%s.q[0]" % self.xval(i, ops[1])
            arith = fld in ("sw", "i")
            body = ("a_.%s[k] = (n_ >= %d) ? (a_.%s[k] < 0 ? -1 : 0) : (a_.%s[k] >> n_);" % (fld, bits, fld, fld)) if arith else \
                   ("a_.%s[k] = (n_ >= %d) ? 0 : (a_.%s[k] %s n_);" % (fld, bits, fld, op))
            return "{ Xmm a_ = %s; uint64_t n_ = %s; for (int k = 0; k < %d; k++) %s %s = a_; }" % (d, cnt, 128 // bits, body, d)
        if mn in ("pslldq", "psrldq"):
            n = ops[1].imm
            d = self.xdst(i, ops[0])
            if mn == "pslldq":
                return "{ Xmm a_ = %s, r_ = {0}; for (int k = %d; k < 16; k++) r_.b[k] = a_.b[k - %d]; %s = r_; }" % (d, min(n, 16), n, d)
            return "{ Xmm a_ = %s, r_ = {0}; for (int k = 0; k + %d < 16; k++) r_.b[k] = a_.b[k + %d]; %s = r_; }" % (d, n, n, d)
        PACK = {"packssdw": ("i", 4, "w", "sat16s"), "packsswb": ("sw", 8, "b", "sat8s"),
                "packuswb": ("sw", 8, "b", "sat8u"), "packusdw": ("i", 4, "w", "sat16u")}
        if mn in PACK:
            sf, n, df, fn_ = PACK[mn]
            d = self.xdst(i, ops[0])
            return "{ Xmm a_ = %s, b_ = %s, r_; for (int k = 0; k < %d; k++) { r_.%s[k] = %s(a_.%s[k]); r_.%s[k + %d] = %s(b_.%s[k]); } %s = r_; }" % (
                d, self.xval(i, ops[1]), n, df, fn_, sf, df, n, fn_, sf, d)
        if mn in ("pinsrw", "pinsrd", "pinsrq", "pinsrb"):
            fld, s, n = {"pinsrw": ("w", 2, 8), "pinsrd": ("u", 4, 4), "pinsrq": ("q", 8, 2), "pinsrb": ("b", 1, 16)}[mn]
            return "%s.%s[%d] = (%s)%s;" % (self.xdst(i, ops[0]), fld, ops[2].imm % n, UT[s], self.get(i, ops[1], s))
        if mn in ("pextrw", "pextrd", "pextrq", "pextrb", "extractps"):
            fld, s, n = {"pextrw": ("w", 2, 8), "pextrd": ("u", 4, 4), "pextrq": ("q", 8, 2), "pextrb": ("b", 1, 16), "extractps": ("u", 4, 4)}[mn]
            v = "%s.%s[%d]" % (self.xval(i, ops[1]), fld, ops[2].imm % n)
            if ops[0].type == x86.X86_OP_MEM:
                return "%s = %s;" % (self.mem(s, self.addr(i, ops[0])), v)
            return self.set(i, ops[0], v)
        if mn == "insertps":
            m = ops[2].imm; d = self.xdst(i, ops[0])
            src = "MF32(%s)" % self.addr(i, ops[1]) if ops[1].type == x86.X86_OP_MEM else "%s.f[%d]" % (self.xval(i, ops[1]), (m >> 6) & 3)
            z = " ".join("r_.u[%d] = 0;" % k for k in range(4) if m & (1 << k))
            return "{ Xmm r_ = %s; r_.f[%d] = %s; %s %s = r_; }" % (d, (m >> 4) & 3, src, z, d)
        if mn in ("blendps", "blendpd", "pblendw"):
            fld, n = {"blendps": ("u", 4), "blendpd": ("q", 2), "pblendw": ("w", 8)}[mn]
            m = ops[2].imm; d = self.xdst(i, ops[0])
            sel = " ".join("r_.%s[%d] = b_.%s[%d];" % (fld, k, fld, k) for k in range(n) if m & (1 << k))
            return "{ Xmm r_ = %s, b_ = %s; %s %s = r_; }" % (d, self.xval(i, ops[1]), sel, d)
        if mn in ("blendvps", "blendvpd", "pblendvb"):
            fld, n, sh = {"blendvps": ("u", 4, 31), "blendvpd": ("q", 2, 63), "pblendvb": ("b", 16, 7)}[mn]
            d = self.xdst(i, ops[0])
            return "{ Xmm r_ = %s, b_ = %s, m_ = x0; for (int k = 0; k < %d; k++) if ((m_.%s[k] >> %d) & 1) r_.%s[k] = b_.%s[k]; %s = r_; }" % (
                d, self.xval(i, ops[1]), n, fld, sh, fld, fld, d)
        if mn == "pshufb":
            d = self.xdst(i, ops[0])
            return "{ Xmm a_ = %s, m_ = %s, r_; for (int k = 0; k < 16; k++) r_.b[k] = (m_.b[k] & 0x80) ? 0 : a_.b[m_.b[k] & 15]; %s = r_; }" % (d, self.xval(i, ops[1]), d)
        if mn in ("roundss", "roundsd", "roundps", "roundpd"):
            fld, n = {"roundss": ("f", 1), "roundsd": ("d", 1), "roundps": ("f", 4), "roundpd": ("d", 2)}[mn]
            m = ops[2].imm; d = self.xdst(i, ops[0])
            if n == 1:
                src = self.xsrc_scalar(i, ops[1], fld, "")
                return "%s.%s[0] = round_mode(%s, %d, c->mxcsr);" % (d, fld, src, m)
            return "{ Xmm b_ = %s; for (int k = 0; k < %d; k++) b_.%s[k] = round_mode(b_.%s[k], %d, c->mxcsr); %s = b_; }" % (self.xval(i, ops[1]), n, fld, fld, m, d)
        if mn in ("dpps",):
            m = ops[2].imm; d = self.xdst(i, ops[0])
            return ("{ Xmm a_ = %s, b_ = %s; float s_ = 0; for (int k = 0; k < 4; k++) if (%d & (16 << k)) s_ += a_.f[k] * b_.f[k]; "
                    "for (int k = 0; k < 4; k++) a_.f[k] = (%d & (1 << k)) ? s_ : 0.0f; %s = a_; }" % (d, self.xval(i, ops[1]), m, m, d))
        if mn in ("haddps", "hsubps"):
            o = "+" if mn == "haddps" else "-"
            d = self.xdst(i, ops[0])
            return "{ Xmm a_ = %s, b_ = %s, r_; r_.f[0] = a_.f[0] %s a_.f[1]; r_.f[1] = a_.f[2] %s a_.f[3]; r_.f[2] = b_.f[0] %s b_.f[1]; r_.f[3] = b_.f[2] %s b_.f[3]; %s = r_; }" % (d, self.xval(i, ops[1]), o, o, o, o, d)
        if mn in ("movsldup", "movshdup", "movddup"):
            d = self.xdst(i, ops[0]); s = self.xval(i, ops[1])
            if mn == "movddup":
                return "{ Xmm b_ = %s; b_.q[1] = b_.q[0]; %s = b_; }" % (s, d)
            o = 0 if mn == "movsldup" else 1
            return "{ Xmm b_ = %s, r_; r_.u[0] = r_.u[1] = b_.u[%d]; r_.u[2] = r_.u[3] = b_.u[%d]; %s = r_; }" % (s, o, 2 + o, d)
        if mn in ("pmovzxbw", "pmovzxbd", "pmovzxwd", "pmovzxdq", "pmovsxbw", "pmovsxbd", "pmovsxwd", "pmovsxdq", "pmovzxbq", "pmovzxwq", "pmovsxwq", "pmovsxbq"):
            sx = mn[4] == "s"
            sf = {"b": "b", "w": "w", "d": "u"}[mn[6]]; df = {"w": "w", "d": "u", "q": "q"}[mn[7]]
            if sx:
                sf = {"b": "sb", "w": "sw", "u": "i"}[sf]
            dsz = {"w": 2, "d": 4, "q": 8}[mn[7]]
            n = 16 // dsz
            src = "MX(%s)" % self.addr(i, ops[1]) if ops[1].type == x86.X86_OP_MEM else self.xval(i, ops[1])
            return "{ Xmm b_ = %s, r_; for (int k = 0; k < %d; k++) r_.%s[k] = b_.%s[k]; %s = r_; }" % (src, n, df, sf, self.xdst(i, ops[0]))
        if mn == "pmuludq":
            d = self.xdst(i, ops[0])
            return "{ Xmm a_ = %s, b_ = %s; a_.q[0] = (uint64_t)a_.u[0] * b_.u[0]; a_.q[1] = (uint64_t)a_.u[2] * b_.u[2]; %s = a_; }" % (d, self.xval(i, ops[1]), d)
        if mn == "pmaddubsw":   # SSSE3: unsigned bytes of dst x signed bytes of src, pairs added with signed saturation
            d = self.xdst(i, ops[0])
            return ("{ Xmm a_ = %s, b_ = %s, r_; for (int k = 0; k < 8; k++) { int32_t t_ = (int32_t)a_.b[2*k] * b_.sb[2*k] + (int32_t)a_.b[2*k+1] * b_.sb[2*k+1]; "
                    "r_.sw[k] = (int16_t)(t_ > 32767 ? 32767 : t_ < -32768 ? -32768 : t_); } %s = r_; }" % (d, self.xval(i, ops[1]), d))
        if mn in ("addsubps", "addsubpd"):   # SSE3: subtract in even lanes, add in odd lanes
            d = self.xdst(i, ops[0])
            if mn == "addsubps":
                return "{ Xmm a_ = %s, b_ = %s; a_.f[0] -= b_.f[0]; a_.f[1] += b_.f[1]; a_.f[2] -= b_.f[2]; a_.f[3] += b_.f[3]; %s = a_; }" % (d, self.xval(i, ops[1]), d)
            return "{ Xmm a_ = %s, b_ = %s; a_.d[0] -= b_.d[0]; a_.d[1] += b_.d[1]; %s = a_; }" % (d, self.xval(i, ops[1]), d)
        if mn == "pmaddwd":
            d = self.xdst(i, ops[0])
            return "{ Xmm a_ = %s, b_ = %s, r_; for (int k = 0; k < 4; k++) r_.i[k] = a_.sw[2*k] * b_.sw[2*k] + a_.sw[2*k+1] * b_.sw[2*k+1]; %s = r_; }" % (d, self.xval(i, ops[1]), d)
        if mn in ("ptest",):
            return "{ Xmm a_ = %s, b_ = %s; f.zf = !((a_.q[0] & b_.q[0]) | (a_.q[1] & b_.q[1])); f.cf = !((~a_.q[0] & b_.q[0]) | (~a_.q[1] & b_.q[1])); f.of = f.sf = f.pf = 0; }" % (self.xval(i, ops[0]), self.xval(i, ops[1]))
        if mn == "palignr":
            n = ops[2].imm; d = self.xdst(i, ops[0])
            return "{ uint8_t t_[32]; Xmm a_ = %s, b_ = %s, r_ = {0}; memcpy(t_, &b_, 16); memcpy(t_ + 16, &a_, 16); for (int k = 0; k < 16; k++) if (k + %d < 32) r_.b[k] = t_[k + %d]; %s = r_; }" % (d, self.xval(i, ops[1]), n, n, d)
        # conversions
        if mn in ("cvtsi2ss", "cvtsi2sd"):
            s = ops[1].size; fld = "f" if mn.endswith("ss") else "d"; ct = "float" if fld == "f" else "double"
            return "%s.%s[0] = (%s)(%s)%s;" % (self.xdst(i, ops[0]), fld, ct, ST[s], self.get(i, ops[1], s))
        if mn in ("cvttss2si", "cvtss2si", "cvttsd2si", "cvtsd2si"):
            fld = "f" if "ss" in mn else "d"
            s = ops[0].size
            fnn = ("cvtt" if mn.startswith("cvtt") else "cvt") + "_f2i%d" % (s * 8)
            return self.set(i, ops[0], "(%s)%s(%s)" % (UT[s], fnn, self.xsrc_scalar(i, ops[1], fld, "")))
        if mn == "cvtss2sd":
            return "%s.d[0] = (double)%s;" % (self.xdst(i, ops[0]), self.xsrc_scalar(i, ops[1], "f", "float"))
        if mn == "cvtsd2ss":
            return "%s.f[0] = (float)%s;" % (self.xdst(i, ops[0]), self.xsrc_scalar(i, ops[1], "d", "double"))
        if mn == "cvtps2pd":
            src = "((Xmm){.q = {M64(%s), 0}})" % self.addr(i, ops[1]) if ops[1].type == x86.X86_OP_MEM else self.xval(i, ops[1])
            return "{ Xmm b_ = %s, r_; r_.d[0] = b_.f[0]; r_.d[1] = b_.f[1]; %s = r_; }" % (src, self.xdst(i, ops[0]))
        if mn == "cvtpd2ps":
            return "{ Xmm b_ = %s, r_ = {0}; r_.f[0] = (float)b_.d[0]; r_.f[1] = (float)b_.d[1]; %s = r_; }" % (self.xval(i, ops[1]), self.xdst(i, ops[0]))
        if mn == "cvtdq2pd":
            src = "((Xmm){.q = {M64(%s), 0}})" % self.addr(i, ops[1]) if ops[1].type == x86.X86_OP_MEM else self.xval(i, ops[1])
            return "{ Xmm b_ = %s, r_; r_.d[0] = b_.i[0]; r_.d[1] = b_.i[1]; %s = r_; }" % (src, self.xdst(i, ops[0]))
        if mn in ("cvttpd2dq", "cvtpd2dq"):
            fnn = "cvtt_f2i32" if mn.startswith("cvtt") else "cvt_f2i32"
            return "{ Xmm b_ = %s, r_ = {0}; r_.i[0] = %s(b_.d[0]); r_.i[1] = %s(b_.d[1]); %s = r_; }" % (self.xval(i, ops[1]), fnn, fnn, self.xdst(i, ops[0]))
        if mn in ("ldmxcsr",):
            return "c->mxcsr = M32(%s);" % self.addr(i, ops[0])
        if mn in ("stmxcsr",):
            return "M32(%s) = c->mxcsr;" % self.addr(i, ops[0])
        # x87 control word: the game has no x87 math, but setjmp/longjmp save and restore it
        if mn in ("fnstcw", "fstcw"):
            return "M16(%s) = c->fpcw ? c->fpcw : 0x027F;" % self.addr(i, ops[0])
        if mn == "fldcw":
            return "c->fpcw = M16(%s);" % self.addr(i, ops[0])
        if mn in ("fninit", "finit", "fnclex", "fclex", "fwait", "wait"):
            return ";"
        return None

    # ---- VEX (AVX-128 forms only) ----
    def vex(self, fn, i, ops):
        mn = i.mnemonic
        if mn not in ("vzeroupper", "vzeroall") and any(i.reg_name(o.reg).startswith("ymm") for o in ops if o.type == x86.X86_OP_REG):
            raise Unsupported("ymm")
        base = mn[1:]
        if mn in ("vzeroupper", "vzeroall"):
            return ";"   # no ymm state is modelled
        if mn.startswith("vfmadd") or mn.startswith("vfmsub") or mn.startswith("vfnmadd") or mn.startswith("vfnmsub"):
            return self.fma(i, ops)
        if len(ops) == 3 and ops[2].type != x86.X86_OP_IMM or (len(ops) == 4):
            # 3-operand form: dst = src1 OP src2 (dst's upper bits from src1)
            d, s1, rest = ops[0], ops[1], list(ops[2:])
            px = PseudoX("v_")
            r = self.sse(i, base, [px] + rest)
            if r is None and base in ("cvtsi2ss", "cvtsi2sd", "cvtss2sd", "cvtsd2ss", "sqrtss", "sqrtsd", "roundss", "roundsd"):
                r = None
            if r is None:
                raise Unsupported("vex " + base)
            return "{ Xmm v_ = %s; %s %s = v_; }" % (self.xval(i, s1), r, self.xreg(i, d))
        if base in ("movss", "movsd") and len(ops) == 3:
            raise Unsupported("vmovs 3op")
        r = self.sse(i, base, ops)
        if r is None:
            raise Unsupported("vex " + base)
        return r

    def fma(self, i, ops):
        mn = i.mnemonic
        neg_mul = "nm" in mn
        sub = "sub" in mn
        order = mn[-5:-2]  # 132 / 213 / 231
        sfx = mn[-2:]
        if sfx not in ("ss", "sd", "ps", "pd"):
            raise Unsupported("fma " + mn)
        fld = "f" if sfx in ("ss", "ps") else "d"
        n = {"ss": 1, "sd": 1, "ps": 4, "pd": 2}[sfx]
        fmaf = "fmaf" if fld == "f" else "fma"
        A, B, C = "a_.%s[k]" % fld, "b_.%s[k]" % fld, "c_.%s[k]" % fld
        x, y, z = {"132": (A, C, B), "213": (B, A, C), "231": (B, C, A)}[order]
        if neg_mul:
            x = "-" + x
        if sub:
            z = "-" + z
        d = self.xreg(i, ops[0])
        if n == 1 and ops[2].type == x86.X86_OP_MEM:
            third = "((Xmm){.q = {M64(%s), 0}})" % self.addr(i, ops[2]) if fld == "d" else "((Xmm){.u = {M32(%s), 0, 0, 0}})" % self.addr(i, ops[2])
        else:
            third = self.xval(i, ops[2])
        return "{ Xmm a_ = %s, b_ = %s, c_ = %s; for (int k = 0; k < %d; k++) a_.%s[k] = %s(%s, %s, %s); %s = a_; }" % (
            d, self.xval(i, ops[1]), third, n, fld, fmaf, x, y, z, d)


class PseudoX:
    """stands in for an xmm destination register held in a C temporary (VEX 3-operand forms)"""
    type = x86.X86_OP_REG
    reg = -1
    size = 16

    def __init__(self, expr):
        self.expr = expr


# monkeypatch helpers so PseudoX works with is_xmm/xreg
_orig_is_xmm = Lifter.is_xmm
def _is_xmm(self, i, op):
    if isinstance(op, PseudoX):
        return True
    return _orig_is_xmm(self, i, op)
Lifter.is_xmm = _is_xmm


PRELUDE = '#include "x64.h"\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe")
    ap.add_argument("--func", action="append", default=[])
    ap.add_argument("--range", nargs=2, type=int)
    ap.add_argument("-o", "--out")
    a = ap.parse_args()
    im = Image(a.exe)
    L = Lifter(im)
    starts = [int(x, 16) for x in a.func]
    if a.range:
        starts += im.order[a.range[0]:a.range[1]]
    out = [PRELUDE]
    bodies = []
    for s in starts:
        code, _ = L.lift_func(s)
        bodies.append(code)
    decls = sorted(set(starts) | L.calls)
    out += ["void f_%X(CPU *c);" % s for s in decls]
    out += bodies
    text = "\n".join(out) + "\n"
    if a.out:
        open(a.out, "w").write(text)
    else:
        sys.stdout.write(text)
    if L.unsupported:
        print("unsupported:", dict(L.unsupported.most_common(20)), file=sys.stderr)


if __name__ == "__main__":
    main()
