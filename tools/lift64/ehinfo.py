"""Exception-handling data of a PE32+ image, for lift64.

The lifter needs to know, for every function, the addresses inside it where
execution can RESUME after an exception: the catch continuations of C++
try/catch (__CxxFrameHandler3/4) and the __except blocks of SEH
(__C_specific_handler). Those addresses get labels and the function gets an
exception anchor (see x64.h EH_ANCHOR), so the runtime can longjmp back into
the function's host frame and `goto` the label.

Handler kinds are told apart by their handler data, not by address:
  * __C_specific_handler / __GSHandlerCheck_SEH: a scope table
    (count, then {begin, end, handler, jumpTarget} RVAs); jumpTarget != 0 is an
    __except block.
  * __CxxFrameHandler3 / __GSHandlerCheck_EH: an RVA to FuncInfo (magic
    0x1993052x). The catch funclets return the continuation address in rax
    (`lea rax, [rip+cont]`), so the funclets are scanned for it.
  * __CxxFrameHandler4 / __GSHandlerCheck_EH4: an RVA to a compressed FuncInfo4
    (vcruntime ehdata4_export.h). Continuation addresses are in the handler map.
The kind of each handler routine is decided once, from the data of the first
functions that use it (see classify()).
"""
import struct, collections

UNW_FLAG_EHANDLER, UNW_FLAG_UHANDLER, UNW_FLAG_CHAININFO = 1, 2, 4

# FH4 compressed unsigned integers (vcruntime FH4::ReadUnsigned)
_NEGLEN = [1, 2, 1, 3, 1, 2, 1, 4, 1, 2, 1, 3, 1, 2, 1, 5]
_SHIFT = [32 - 7 * 1, 32 - 7 * 2, 32 - 7 * 1, 32 - 7 * 3, 32 - 7 * 1, 32 - 7 * 2, 32 - 7 * 1, 32 - 7 * 4,
          32 - 7 * 1, 32 - 7 * 2, 32 - 7 * 1, 32 - 7 * 3, 32 - 7 * 1, 32 - 7 * 2, 32 - 7 * 1, 0]


class Reader:
    def __init__(self, img, rva):
        self.img, self.p = img, rva

    def u(self):
        b = self.img[self.p] & 0x0F
        n = _NEGLEN[b]
        end = self.p + n
        v = struct.unpack_from("<I", self.img, end - 4)[0] >> _SHIFT[b]
        self.p = end
        return v

    def i32(self):
        v = struct.unpack_from("<i", self.img, self.p)[0]
        self.p += 4
        return v

    def b(self):
        v = self.img[self.p]
        self.p += 1
        return v


def unwind_handler(img, u):
    """(flags, handler_rva, handler_data_rva) of an UNWIND_INFO, following no chain."""
    hdr = img[u]
    flags, cnt = hdr >> 3, img[u + 2]
    off = u + 4 + ((cnt + 1) & ~1) * 2
    if flags & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER):
        return flags, struct.unpack_from("<I", img, off)[0], off + 4
    return flags, None, None


class EHInfo:
    """targets[func_root_va] -> set of resume VAs; kinds[handler_rva] -> 'seh'|'fh3'|'fh4'|'gs'."""

    def __init__(self, im):
        self.im = im
        img, base = im.img, im.base
        d = im.pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
        self.entries = []          # (begin_rva, end_rva, unwind_rva)
        for k in range(d.Size // 12):
            b, e, u = struct.unpack_from("<III", img, d.VirtualAddress + 12 * k)
            if b and e > b:
                self.entries.append((b, e, u))
        users = collections.defaultdict(list)
        for b, e, u in self.entries:
            fl, h, hd = unwind_handler(img, u)
            if h is not None:
                users[h].append((b, e, u, hd))
        self.kinds = {h: self.classify(v) for h, v in users.items()}
        self.targets = collections.defaultdict(set)
        self.funclet_parent = {}
        self.stats = collections.Counter()
        self.errors = collections.Counter()
        for h, lst in users.items():
            kind = self.kinds[h]
            for b, e, u, hd in lst:
                try:
                    if kind in ("seh", "gs_seh"):
                        self._seh(b, hd, kind)
                    elif kind in ("fh4", "gs_fh4"):
                        self._fh4(b, hd, kind)
                    elif kind in ("fh3", "gs_fh3"):
                        self._fh3(b, hd, kind)
                except Exception as ex:   # malformed / unexpected data: report, keep going
                    self.errors["%s %s" % (kind, type(ex).__name__)] += 1

    # ------------------------------------------------------------ classify
    def classify(self, lst):
        """Decide a handler routine's kind from the data of the functions that use it.
        Every candidate must decode strictly; a routine whose data fits none is 'gs'
        (__GSHandlerCheck: a stack-cookie check with no resume points)."""
        img = self.im.img
        votes = collections.Counter()
        for b, e, u, hd in lst[:60]:
            rva = struct.unpack_from("<I", img, hd)[0]
            magic = struct.unpack_from("<I", img, rva)[0] if 0 < rva < len(img) - 4 else None
            if magic is not None and 0x19930520 <= magic <= 0x19930522:
                votes["fh3"] += 1
            elif self._looks_seh(b, e, hd):
                votes["seh"] += 1
            elif self._looks_fh4(rva):
                votes["fh4"] += 1
            else:
                votes["gs"] += 1
        if not votes:
            return "none"
        return votes.most_common(1)[0][0]

    def _looks_seh(self, b, e, hd):
        img = self.im.img
        cnt = struct.unpack_from("<I", img, hd)[0]
        if not (0 < cnt < 64) or hd + 4 + 16 * cnt > len(img):
            return False
        for s in range(cnt):
            bg, en, hh, jt = struct.unpack_from("<IIII", img, hd + 4 + 16 * s)
            if not (bg < en and self.im.in_exec(self.im.base + bg) and self.im.in_exec(self.im.base + en - 1)):
                return False
            if hh > 1 and not (0 < hh < len(img)):     # 1 = EXCEPTION_EXECUTE_HANDLER constant filter
                return False
            if jt and not self.im.in_exec(self.im.base + jt):
                return False
        return True

    def _looks_fh4(self, rva):
        """a strict decode of a FuncInfo4 header (vcruntime ehdata4_export.h)"""
        img = self.im.img
        if not (0 < rva < len(img) - 32):
            return False
        try:
            r = Reader(img, rva)
            hdr = r.b()
            if hdr & 0x80:                       # reserved bit
                return False
            if hdr >> 2 & 1:
                r.u()
            for bit in (3, 4):                   # unwind map, try map
                if hdr >> bit & 1:
                    d = r.i32()
                    if not (0 < d < len(img)):
                        return False
            if hdr >> 1 & 1:                     # separated: a segment map
                d = r.i32()
                if not (0 < d < len(img)):
                    return False
            else:
                d = r.i32()                      # IP-to-state map
                if not (0 <= d < len(img)):
                    return False
            if hdr >> 4 & 1 == 0 and hdr >> 3 & 1 == 0:
                return False                     # neither unwind nor try map: not FH4 data
            return True
        except (IndexError, struct.error):
            return False

    # ------------------------------------------------------------ SEH
    def _seh(self, b, hd, kind):
        img, base = self.im.img, self.im.base
        cnt = struct.unpack_from("<I", img, hd)[0]
        for s in range(min(cnt, 256)):
            bg, en, hh, jt = struct.unpack_from("<IIII", img, hd + 4 + 16 * s)
            if jt:
                self.targets[base + b].add(base + jt)
                self.stats["seh_except"] += 1

    # ------------------------------------------------------------ FH3
    def _fh3(self, b, hd, kind):
        """FuncInfo { magic, maxState, dispUnwindMap, nTryBlocks, dispTryBlockMap, nIPMapEntries,
        dispIPtoStateMap, dispUwindHelp, dispESTypeList, EHFlags }; TryBlockMapEntry { tryLow, tryHigh,
        catchHigh, nCatches, dispHandlerArray }; HandlerType { adjectives, dispType, dispCatchObj,
        dispOfHandler, dispFrame }. Continuations come from the funclets (lea rax, [rip+cont])."""
        img, base = self.im.img, self.im.base
        fi = struct.unpack_from("<I", img, hd)[0]
        magic, maxst, dunw, ntry, dtry = struct.unpack_from("<IiIII", img, fi)
        for t in range(min(ntry, 4096)):
            lo, hi, ch, ncatch, dh = struct.unpack_from("<iiiiI", img, dtry + 20 * t)
            for c in range(min(ncatch, 256)):
                adj, dtype, dco, dfun, dframe = struct.unpack_from("<IIiII", img, dh + 20 * c)
                self.funclet_parent[base + dfun] = base + b
                for cont in self._funclet_conts(base + dfun):
                    self.targets[base + b].add(cont)
                    self.stats["fh3_cont"] += 1

    def _funclet_conts(self, fva):
        """addresses loaded into rax by `lea rax, [rip+X]` in a catch funclet (its continuation)."""
        im = self.im
        out = []
        a, end = fva, fva + 0x400
        for _ in range(400):
            i = im.insn(a)
            if not i:
                break
            if i.mnemonic == "lea" and i.op_str.startswith("rax, [rip"):
                out.append(a + i.size + i.operands[1].mem.disp)
            if i.mnemonic in ("ret", "int3", "jmp") and i.mnemonic != "jmp" or a >= end:
                break
            a += i.size
        return out

    # ------------------------------------------------------------ FH4
    def _fh4(self, b, hd, kind):
        img, base = self.im.img, self.im.base
        fi = struct.unpack_from("<I", img, hd)[0]
        r = Reader(img, fi)
        hdr = r.b()
        is_catch, is_sep, bbt, has_unw, has_try = hdr & 1, hdr >> 1 & 1, hdr >> 2 & 1, hdr >> 3 & 1, hdr >> 4 & 1
        if bbt:
            r.u()
        if has_unw:
            r.i32()
        dtry = r.i32() if has_try else 0
        if not dtry:
            return
        root = self.im.root_of(base + b) if hasattr(self.im, "root_of") else base + b
        starts = sorted({s for s, _ in self.im.groups.get(root, [(base + b, 0)])} | {base + b})
        t = Reader(img, dtry)
        ntry = t.u()
        for _ in range(min(ntry, 4096)):
            t.u(); t.u(); t.u()                 # tryLow, tryHigh, catchHigh
            dh = t.i32()
            h = Reader(img, dh)
            nh = h.u()
            for _ in range(min(nh, 256)):
                hh = h.b()
                adjectives, disp_type, disp_cobj, cont_rva, cont_n = hh & 1, hh >> 1 & 1, hh >> 2 & 1, hh >> 3 & 1, hh >> 4 & 3
                if adjectives:
                    h.u()
                if disp_type:
                    h.i32()
                if disp_cobj:
                    h.u()
                dfun = h.i32()
                self.funclet_parent[base + dfun] = root
                conts = []
                for _ in range(cont_n):
                    conts.append(("rva", h.i32()) if cont_rva else ("off", h.u()))
                for how, v in conts:
                    if how == "rva":
                        cands = [base + v]
                    else:
                        cands = [s + v for s in starts]
                    for cva in cands:
                        if self._inside(root, cva):
                            self.targets[root].add(cva)
                            self.stats["fh4_cont"] += 1
                            break
                    else:
                        self.errors["fh4 continuation outside function"] += 1
                if not conts:
                    # no continuation in the data: the funclet returns it in rax (as in FH3)
                    for cva in self._funclet_conts(base + dfun):
                        if self._inside(root, cva):
                            self.targets[root].add(cva)
                            self.stats["fh4_cont_funclet"] += 1

    def _inside(self, root, va):
        for s, e in self.im.groups.get(root, []):
            if s <= va < e:
                return True
        return False


if __name__ == "__main__":
    import sys, os
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import lift64
    im = lift64.Image(sys.argv[1])
    eh = EHInfo(im)
    kinds = collections.Counter(eh.kinds.values())
    print("handler routines:", {"%X" % (im.base + h): k for h, k in eh.kinds.items()})
    print("kinds:", dict(kinds))
    print("functions with resume targets:", len(eh.targets), "targets:", sum(len(v) for v in eh.targets.values()))
    print("stats:", dict(eh.stats), "errors:", dict(eh.errors))
