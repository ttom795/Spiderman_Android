#!/usr/bin/env python3
"""Hand edits to the lifted code that the lifter's PRE_PATCH table cannot make (an early return, a replaced
compare, a replaced branch). After a fresh liftall.py run, apply them:

  hand_edits.py GEN64_FN_DIR          (e.g. gen64/fn)

Each edit is found by its instruction address comment or label, only inside its own function, and must match
exactly once; an edit already present is left alone, so running it twice is harmless. The other PRE_PATCH
entries (fn_0030C, fn_0031E, fn_003A5, ...) come out of a fresh lift by themselves (checked against 0.1.140's
gen64: identical apart from line breaks). Exit status 1 if any anchor is missing.
"""
import os, re, sys

E = {
 "A": "    /* 0.1.123 hand edit (lift64.py PRE_PATCH 0x1417804D0, game_budget.c): no registry slot for a mesh lowlod emptied */ { extern int rt64_mesh_skip_reg(uint64_t); if (rt64_mesh_skip_reg(r8)) { rsp += 8; c->r[0] = rax; c->r[1] = rcx; c->r[2] = rdx; c->r[3] = rbx; c->r[4] = rsp; c->r[5] = rbp; c->r[6] = rsi; c->r[7] = rdi; c->r[8] = r8; c->r[9] = r9; c->r[10] = r10; c->r[11] = r11; c->r[12] = r12; c->r[13] = r13; c->r[14] = r14; c->r[15] = r15; c->xmm[2] = x2; return; } }",
 "B": "    /* 0.1.130 hand edit (lift64.py PRE_PATCH note 0x14177F1B6, game_lowlod.c): log failed model loads */ { extern void rt64_model_load_fail(uint64_t, uint64_t); if (!(uint8_t)rax) rt64_model_load_fail(rdi, rbx); }",
 "C1": "    /* 0.1.132 hand edit (lift64.py PRE_PATCH note 0x1418DB981, game_budget.c): the page's own size, not 64 MB */",
 "C2stmt": " { extern uint64_t rt64_upl_cap(uint64_t, uint64_t); (void)sub64(rdx, rt64_upl_cap(M64((uint64_t)(M64((uint64_t)(rdi + rsi + 0x17B0ull)) + (r10 << 5))), rdx), &f); }",
 "D_first_stmt": " if (!f.zf) {",
 "D_rest": [
  "        /* 0.1.132 hand edit (lift64.py PRE_PATCH note 0x1418DB9AB, game_budget.c rt64_upl_pick): pages differ in size",
  "         * since 0.1.132, so the next page is reused only if the request fits it (the game took it unchecked, safe only",
  "         * while every page was 64 MB). Else a later page that fits is swapped into its place, or a new page is made",
  "         * and swapped there after it is made (0x1418DBB79). */",
  "        extern int rt64_upl_pick(uint64_t, uint32_t, uint64_t, uint64_t);",
  "        uint32_t n_ = M32((uint64_t)(rdi + rsi + 0x17B8ull));",
  "        if ((uint32_t)r10 > n_ || rt64_upl_pick(rdi + rsi, (uint32_t)r10, (uint64_t)(uint32_t)r9, r13)) goto L_1418DBB99;",
  "        M32((uint64_t)(rdi + rsi + 0x17D8ull)) = n_;",
  "        rbx = (uint64_t)n_;                       /* as on the fall-through: ebx = page count */",
  "        goto L_1418DB9B1;",
  "    }"
 ],
 "E": "    /* 0.1.132 hand edit (lift64.py PRE_PATCH note 0x1418DBAD1): new upload page sized by rt64_upl_size */ { extern uint64_t rt64_upl_size(uint64_t, uint64_t, uint64_t); M64((uint64_t)(rsp + 0x40ull)) = rt64_upl_size(r13, (uint64_t)M32((uint64_t)(rsp + 0xB8ull)), rdi + rsi); }",
 "F": "    /* 0.1.132 hand edit (lift64.py PRE_PATCH note 0x1418DBAE7): remember the new page's size */ { extern void rt64_upl_note(uint64_t, uint64_t, uint64_t); rt64_upl_note(rax, M64((uint64_t)(rsp + 0x40ull)), (uint64_t)M32((uint64_t)(rsi + 0x1820ull))); }",
 "G": "    /* 0.1.132 hand edit (lift64.py PRE_PATCH note 0x1418DB9AB): a page made for a request that fit no existing page goes to that page's place */ { extern void rt64_upl_new_done(uint64_t); rt64_upl_new_done(rdi + rsi); }",
 "H": [
  "    /* 0.1.132 hand edit (lift64.py PRE_PATCH note 0x1419B2DAC, game_budget.c): the texture streamer's room left,",
  "       its textures counted at the size they really take after downscaling */ { extern uint64_t rt64_tex_room(uint64_t, uint64_t); rax = rt64_tex_room(M64(0x147A793C0ull), M64(0x147A793C0ull) - rax); }"
 ]
}

def func_span(lines, va):
    """[start, end) of f_<va> in a lifted file"""
    head = "void f_%s(CPU *c) {" % va
    s = next((i for i, l in enumerate(lines) if l == head), None)
    if s is None: return None
    e = next(i for i in range(s, len(lines)) if lines[i] == "}")
    return s, e + 1

def one(lines, lo, hi, pred, what):
    hits = [i for i in range(lo, hi) if pred(lines[i])]
    if len(hits) != 1: raise SystemExit("hand_edits: %s: %d matches (want 1)" % (what, len(hits)))
    return hits[0]

def edit_file(path, va, steps):
    lines = open(path).read().split("\n")
    sp = func_span(lines, va)
    if not sp: raise SystemExit("hand_edits: f_%s not in %s" % (va, path))
    lo, hi = sp
    done = 0
    for kind, anchor, payload, marker in steps:
        lo, hi = func_span(lines, va)
        if any(marker in lines[i] for i in range(lo, hi)): continue
        if kind == "after_label":
            i = one(lines, lo, hi, lambda l: l == anchor, anchor); lines[i + 1:i + 1] = payload
        elif kind == "before":
            i = one(lines, lo, hi, lambda l: l.startswith(anchor), anchor); lines[i:i] = payload
        elif kind == "restmt":   # keep the address comment, replace its statement; payload = (lines before, statement, lines after)
            i = one(lines, lo, hi, lambda l: l.startswith(anchor), anchor)
            comment = lines[i].split("*/", 1)[0] + "*/"
            pre, stmt, post = payload
            lines[i:i + 1] = pre + [comment + stmt] + post
        done += 1
    open(path, "w").write("\n".join(lines))
    return done

def main():
    if len(sys.argv) != 2: raise SystemExit(__doc__)
    d = sys.argv[1]
    n = 0
    n += edit_file(os.path.join(d, "fn_002F0.c"), "1417804D0", [("after_label", "L_1417804D0:", [E["A"]], "0.1.123 hand edit")])
    n += edit_file(os.path.join(d, "fn_002EF.c"), "14177F0F0", [("after_label", "L_14177F1B6:", [E["B"]], "0.1.130 hand edit")])
    n += edit_file(os.path.join(d, "fn_0031B.c"), "1418DB910", [
        ("restmt", "    /* 1418DB981:", ([E["C1"]], E["C2stmt"], []), "rt64_upl_cap"),
        ("restmt", "    /* 1418DB9AB:", ([], E["D_first_stmt"], E["D_rest"]), "rt64_upl_pick"),
        ("before", "    /* 1418DBAD1:", [E["E"]], "rt64_upl_size"),
        ("before", "    /* 1418DBAE7:", [E["F"]], "rt64_upl_note"),
        ("after_label", "L_1418DBB79:", [E["G"]], "rt64_upl_new_done")])
    n += edit_file(os.path.join(d, "fn_00336.c"), "1419B2D90", [("before", "    /* 1419B2DAC:", E["H"], "rt64_tex_room")])
    print("hand_edits: %d edits made" % n)

if __name__ == "__main__":
    main()
