#!/usr/bin/env python3
"""Generate the D3D11/DXGI COM bridge thunks (runtime/win64/d3d11_thunks.c).

Lifted code calls COM methods as Win64 calls through vtables: `call [vtbl+slot*8]`
with `this` in rcx. dxvk-native's objects are host C++ objects whose vtables use
the host ABI (dxvk-native defines STDMETHODCALLTYPE empty: SysV on Linux and
Android). The bridge gives the game wrapper objects whose vtables hold thunk
addresses (pseudo-module "d3d11_vt"); each thunk is a C function taking the
guest CPU (registered with W64_FLOAT_ARGS, so float arguments work in any
position), which reads the Win64 arguments, translates the ones that need it
and calls the dxvk object through its C vtable (lpVtbl, same slot order as the
C++ vtable: the interfaces have no virtual destructor).

Input: the C (non-__cplusplus) Vtbl structs and MIDL_INTERFACE lines of dxvk's
include/native/directx/{d3d11,d3d11_1..4,dxgi,dxgi1_2..6}.h.

Argument translation, decided per parameter from its declared type:
  I* p                 (I a known interface, or IUnknown)  in: wrapper -> dxvk object
  I *const *pp, Num*   in array: each element unwrapped (count from the Num* parameter)
  I **pp               out: dxvk object -> wrapper (out array when a Num* count comes before it)
  void **ppv + REFIID  out by IID: wrapped as the interface named by the IID
  FLOAT                float argument (xmm0-3, or the low 32 bits of a stack slot)
  HWND / HWND*         translated to/from the SDL window dxvk-native expects
  LPCWSTR              UTF-16 (Windows) -> wchar_t (UTF-32 on Linux/Android)
  everything else      passed through (struct layouts checked identical: see README)
Methods listed in OVERRIDES are written by hand in d3d11_bridge.c.

Usage: comgen.py DXVK_DIRECTX_INCLUDE_DIR OUT.c OUT_IFACES.h
"""
import re, sys, os

HEADERS = ['d3d11.h', 'd3d11_1.h', 'd3d11_2.h', 'd3d11_3.h', 'd3d11_4.h',
           'dxgi.h', 'dxgi1_2.h', 'dxgi1_3.h', 'dxgi1_4.h', 'dxgi1_5.h', 'dxgi1_6.h']

# Hand-written in d3d11_bridge.c (same name: br_<Origin>_<Method>).
OVERRIDES = {
    'IUnknown_QueryInterface', 'IUnknown_AddRef', 'IUnknown_Release',
    'IDXGIAdapter_GetDesc', 'IDXGIAdapter1_GetDesc1', 'IDXGIAdapter2_GetDesc2', 'IDXGIAdapter4_GetDesc3',
    'IDXGIAdapter3_QueryVideoMemoryInfo',
    'IDXGIOutput_GetDesc', 'IDXGIOutput6_GetDesc1',
    'IDXGIFactory_CreateSwapChain', 'IDXGIFactory2_CreateSwapChainForHwnd',
    'IDXGIFactory2_CreateSwapChainForCoreWindow', 'IDXGIFactory2_CreateSwapChainForComposition',
    'IDXGISwapChain_GetDesc', 'IDXGISwapChain_SetFullscreenState', 'IDXGISwapChain_GetFullscreenState',
    'IDXGISwapChain3_CheckColorSpaceSupport', 'IDXGISwapChain3_SetColorSpace1', 'IDXGISwapChain4_SetHDRMetaData',
    'IDXGIOutput_TakeOwnership', 'IDXGIOutput_SetGammaControl',
    'ID3D11DeviceChild_SetPrivateDataInterface', 'IDXGIObject_SetPrivateDataInterface',
}

def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', lambda m: m.group(0) if m.group(0).startswith('/***') else ' ', s, flags=re.S)
    return re.sub(r'//[^\n]*', '', s)

class Param:
    def __init__(self, text):
        text = ' '.join(text.split())
        m = re.match(r'(.*?)(\w+)\s*((?:\[\s*\w*\s*\])*)$', text)
        if not m: raise ValueError('param: ' + text)
        self.type = m.group(1).strip()
        self.name = m.group(2)
        self.array = bool(m.group(3))
        if self.array: self.type += ' *'
        self.type = re.sub(r'\s*\*\s*', ' *', self.type).replace('* *', '**').strip()
        self.type = self.type.replace(' *const *', ' *const *')
        self.kind = None

class Method:
    def __init__(self, ret, name, params, origin):
        self.ret, self.name, self.params, self.origin = ret, name, params, origin

def parse():
    ifaces = {}       # name -> dict(guid, parent, methods[list of Method in slot order])
    inc = sys.argv[1]
    for h in HEADERS:
        s = strip_comments(open(os.path.join(inc, h), encoding='utf-8', errors='replace').read())
        guids = {}
        for m in re.finditer(r'MIDL_INTERFACE\("([0-9a-fA-F-]+)"\)\s*(\w+)\s*:\s*public\s+(\w+)', s):
            guids[m.group(2)] = (m.group(1), m.group(3))
        for m in re.finditer(r'typedef struct (\w+)Vtbl \{(.*?)\}\s*\1Vtbl;', s, flags=re.S):
            name, body = m.group(1), m.group(2)
            methods = []; origin = None
            for part in re.split(r'(/\*\*\* \w+ methods \*\*\*/)', body):
                mm = re.match(r'/\*\*\* (\w+) methods \*\*\*/', part)
                if mm: origin = mm.group(1); continue
                for e in re.finditer(r'([\w\s\*]+?)\s*\(\s*STDMETHODCALLTYPE\s*\*\s*(\w+)\s*\)\s*\((.*?)\)\s*;', part, flags=re.S):
                    ret = ' '.join(e.group(1).split())
                    ps = [p for p in (x.strip() for x in e.group(3).split(',')) if p]
                    params = [Param(p) for p in ps[1:]]     # drop This
                    methods.append(Method(ret, e.group(2), params, origin))
            if name in guids:
                ifaces[name] = dict(guid=guids[name][0], parent=guids[name][1], methods=methods, header=h)
            else:
                ifaces[name] = dict(guid=None, parent=None, methods=methods, header=h)
    return ifaces

def is_count(q):
    n = q.name.lower()
    return q.type == 'UINT' and (q.name.startswith('Num') or n.endswith('count'))

def count_param(params, j):
    """The element count of the array parameter j: the nearest count before it, else after it."""
    before = [q.name for q in reversed(params[:j]) if is_count(q)]
    if before: return before[0]
    after = [q.name for q in params[j + 1:] if is_count(q)]
    return after[0] if after else None

INT_TYPES = {'UINT', 'INT', 'int', 'BOOL', 'WINBOOL', 'UINT8', 'UINT64', 'SIZE_T', 'HANDLE', 'DWORD', 'ULONG', 'LONG',
             'REFIID', 'REFGUID', 'HMODULE', 'HMONITOR', 'HDC', 'UINT16', 'INT64', 'LONGLONG', 'ULONGLONG',
             'LPSTR', 'LPCSTR', 'LPVOID', 'LPCVOID'}
STRUCT8 = {'LUID', 'SIZE', 'POINT'}     # 8-byte structs by value: one integer register in both ABIs

def guid_c(g):
    a = g.split('-')
    d4 = a[3] + a[4]
    b = ', '.join('0x' + d4[i:i + 2] for i in range(0, 16, 2))
    return '{0x%s, 0x%s, 0x%s, {%s}}' % (a[0], a[1], a[2], b)

def main():
    ifaces = parse()
    names = set(ifaces) | {'IUnknown'}
    # keep interfaces whose ancestry reaches IUnknown through known parents and that have a GUID
    def chain(n):
        out = []
        while n and n != 'IUnknown':
            out.append(n); n = ifaces[n]['parent'] if n in ifaces else None
            if n is None: return None
        return out
    known = sorted(n for n in ifaces if ifaces[n]['guid'] and chain(n) is not None)
    knownset = set(known) | {'IUnknown'}
    iface_re = re.compile(r'^(?:const\s+)?(%s)\s*(\*(?:const\s*)?\*?|\*\*)$' % '|'.join(sorted(knownset, key=len, reverse=True)))

    # classify params
    problems = []
    origins = {}      # origin_method name -> Method
    for n in known:
        for i, m in enumerate(ifaces[n]['methods']):
            key = '%s_%s' % (m.origin, m.name)
            if key in origins: continue
            origins[key] = m
            has_riid = any(p.type in ('REFIID', 'const IID *', 'REFGUID') and 'riid' in p.name.lower() or p.type == 'REFIID' for p in m.params)
            bind = {}           # array param index -> count param name (or ('ptr', name) for a UINT * count)
            pending = None
            for j, p in enumerate(m.params):
                mi = iface_re.match(p.type)
                stars = mi.group(2).replace(' ', '') if mi else ''
                if is_count(p): pending = p.name; continue
                if mi and (stars == '*const*' or (stars == '**' and 'Get' in m.name)):
                    if pending: bind[j] = pending; pending = None
                    else:
                        stem = re.sub(r'^p+', '', p.name).lower().rstrip('s')
                        after = [q for q in m.params[j + 1:] if (is_count(q) or (q.name.startswith('pNum') and q.type == 'UINT *'))
                                 and stem and stem in q.name.lower()]
                        if after: bind[j] = after[0].name if is_count(after[0]) else ('ptr', after[0].name)
            for j, p in enumerate(m.params):
                t = p.type
                mi = iface_re.match(t)
                if t in ('FLOAT', 'float', 'const FLOAT', 'const float'):
                    p.kind = ('float',)
                elif mi:
                    it, stars = mi.group(1), mi.group(2).replace(' ', '')
                    if stars == '*':
                        p.kind = ('in', it)
                    elif stars in ('*const*',):
                        cnt = bind.get(j)
                        if not cnt or isinstance(cnt, tuple): problems.append('%s.%s: array %s without count' % (key, p.name, t)); p.kind = ('pass',)
                        else: p.kind = ('inarr', it, cnt)
                    elif stars == '**':
                        cnt = bind.get(j)
                        if isinstance(cnt, tuple): p.kind = ('outarrp', it, cnt[1])
                        elif cnt: p.kind = ('outarr', it, cnt)
                        else: p.kind = ('out', it)
                    else:
                        problems.append('%s.%s: %s' % (key, p.name, t)); p.kind = ('pass',)
                elif t == 'void **' and has_riid:
                    riid = next(q.name for q in m.params if q.type == 'REFIID')
                    p.kind = ('outiid', riid)
                elif t == 'HWND':
                    p.kind = ('hwnd',)
                elif t == 'HWND *':
                    p.kind = ('hwndout',)
                elif t in ('LPCWSTR', 'const WCHAR *', 'const wchar_t *'):
                    p.kind = ('wstr',)
                elif t in ('LPWSTR', 'WCHAR *'):
                    problems.append('%s.%s: wide out string %s' % (key, p.name, t)); p.kind = ('pass',)
                elif t in STRUCT8:
                    p.kind = ('struct8',)
                elif t.endswith('*') or t in INT_TYPES \
                        or re.match(r'^(D3D\w*|DXGI_\w*|D3D11_\w*)$', t) and not t.endswith('_DESC') and not t.endswith('_DESC1'):
                    p.kind = ('pass',)
                else:
                    problems.append('%s.%s: by-value %s (check)' % (key, p.name, t)); p.kind = ('pass',)
            if m.ret not in ('HRESULT', 'ULONG', 'UINT', 'void', 'BOOL', 'WINBOOL', 'FLOAT', 'INT', 'D3D11_DEVICE_CONTEXT_TYPE',
                             'D3D_FEATURE_LEVEL', 'UINT64', 'HANDLE', 'D3D11_FENCE_FLAG', 'DXGI_COLOR_SPACE_TYPE', 'D3D11_RESOURCE_DIMENSION',
                             'DXGI_MULTIPLANE_OVERLAY_YCbCr_FLAGS'):
                problems.append('%s: return %s (check)' % (key, m.ret))

    # ---------------------------------------------------------------- emit
    o = []
    w = o.append
    w('/* GENERATED by tools/comgen/comgen.py from dxvk-native\'s include/native/directx headers.')
    w(' * Do not edit: change the generator (or d3d11_bridge.c for the hand-written methods). */')
    w('#include "d3d11_br.h"')
    w('#include "d3d11_ifaces.h"\n')
    # interface table
    w('/* ---- interfaces: GUID, parent, vtable length ---- */')
    idx = {n: i for i, n in enumerate(known)}
    for n in known:
        w('static const GUID G_%s = %s;' % (n, guid_c(ifaces[n]['guid'])))
    w('const BrIface br_ifaces[] = {')
    for n in known:
        par = ifaces[n]['parent']
        w('    { "%s", &G_%s, %d, %d },' % (n, n, idx[par] if par in idx else -1, len(ifaces[n]['methods'])))
    w('};')
    w('const int br_niface = %d;' % len(known))
    hdr = ['/* GENERATED by tools/comgen/comgen.py: interface indices of br_ifaces[]. */', '#pragma once']
    hdr += ['#define BRI_%s %d' % (n, idx[n]) for n in known] + ['#define BRI_IUnknown (-1)']
    open(sys.argv[3], 'w').write('\n'.join(hdr) + '\n')
    # vtable method names per interface (slot order) -> origin thunk names
    w('\n/* ---- slot -> thunk name, per interface ---- */')
    for n in known:
        w('static const char *const S_%s[] = { %s };' % (n, ', '.join('"%s_%s"' % (m.origin, m.name) for m in ifaces[n]['methods'])))
    w('const char *const *const br_slots[] = { %s };' % ', '.join('S_' + n for n in known))
    w('')
    # thunks
    w('/* ---- thunks: Win64 guest call -> dxvk host call ---- */')
    emitted = []
    for key in sorted(origins):
        m = origins[key]
        if key in OVERRIDES: emitted.append(key); continue
        origin = m.origin
        if origin not in knownset or origin == 'IUnknown':
            if origin == 'IUnknown': continue
        hosttype = origin if origin != 'IUnknown' else 'IUnknown'
        lines = []
        L = lines.append
        L('static void br_%s(CPU *c) {' % key)
        L('    %s *self = (%s *)br_unwrap_this(c);' % (hosttype, hosttype))
        pre, call, post, fin = [], [], [], []
        for j, p in enumerate(m.params):
            a = j + 1      # Win64 arg index (0 = this)
            k = p.kind
            if k[0] == 'float':
                pre.append('    FLOAT %s = br_argf(c, %d);' % (p.name, a)); call.append(p.name)
            elif k[0] == 'in':
                pre.append('    %s *%s = (%s *)br_unwrap(br_arg(c, %d));' % (k[1], p.name, k[1], a)); call.append(p.name)
            elif k[0] == 'inarr':
                cnt = k[2]
                pre.append('    %s *const *g_%s = (%s *const *)(uintptr_t)br_arg(c, %d);' % (k[1], p.name, k[1], a))
                pre.append('    void *t_%s[BR_MAX_ARR]; %s *const *%s = (%s *const *)br_unwrap_arr(t_%s, (void *const *)g_%s, %s);'
                           % (p.name, k[1], p.name, k[1], p.name, p.name, cnt))
                call.append(p.name)
            elif k[0] == 'out':
                pre.append('    %s **g_%s = (%s **)(uintptr_t)br_arg(c, %d); %s *h_%s = NULL;' % (k[1], p.name, k[1], a, k[1], p.name))
                call.append('g_%s ? &h_%s : NULL' % (p.name, p.name))
                post.append('    if (g_%s) *g_%s = (%s *)br_wrap(h_%s, BRI_%s);' % (p.name, p.name, k[1], p.name, k[1]))
            elif k[0] == 'outarr':
                cnt = k[2]
                pre.append('    %s **%s = (%s **)(uintptr_t)br_arg(c, %d);' % (k[1], p.name, k[1], a)); call.append(p.name)
                post.append('    br_wrap_arr((void **)%s, %s, BRI_%s);' % (p.name, cnt, k[1]))
            elif k[0] == 'outarrp':
                pre.append('    %s **%s = (%s **)(uintptr_t)br_arg(c, %d);' % (k[1], p.name, k[1], a)); call.append(p.name)
                post.append('    if (%s) br_wrap_arr((void **)%s, *%s, BRI_%s);' % (k[2], p.name, k[2], k[1]))
            elif k[0] == 'outiid':
                pre.append('    void **g_%s = (void **)(uintptr_t)br_arg(c, %d); void *h_%s = NULL;' % (p.name, a, p.name))
                call.append('g_%s ? &h_%s : NULL' % (p.name, p.name))
                post.append('    if (g_%s) *g_%s = br_wrap_iid(h_%s, %s);' % (p.name, p.name, p.name, k[1]))
            elif k[0] == 'struct8':
                pre.append('    %s %s; { uint64_t v_ = br_arg(c, %d); memcpy(&%s, &v_, 8); }' % (p.type, p.name, a, p.name)); call.append(p.name)
            elif k[0] == 'hwnd':
                pre.append('    HWND %s = br_hwnd_in((HWND)(uintptr_t)br_arg(c, %d));' % (p.name, a)); call.append(p.name)
            elif k[0] == 'hwndout':
                pre.append('    HWND *%s = (HWND *)(uintptr_t)br_arg(c, %d);' % (p.name, a)); call.append(p.name)
                post.append('    if (%s) *%s = br_hwnd_out(*%s);' % (p.name, p.name, p.name))
            elif k[0] == 'wstr':
                pre.append('    wchar_t w_%s[256]; LPCWSTR %s = br_wstr(w_%s, 256, br_arg(c, %d));' % (p.name, p.name, p.name, a)); call.append(p.name)
            else:
                t = p.type
                pre.append('    %s %s = (%s)%sbr_arg(c, %d);' % (t, p.name, t, '(uintptr_t)' if t.endswith('*') or t in ('HANDLE', 'HMODULE', 'HMONITOR', 'HDC') else '', a))
                call.append(p.name)
        if m.name == 'GetPrivateData':
            post.append('    if (r >= 0) br_fix_private_data(%s, %s);' % (m.params[1].name, m.params[2].name))
        lines += [x for x in pre if 'BR_MAX_ARR' not in x] + [x for x in pre if 'BR_MAX_ARR' in x]
        callexpr = 'self->lpVtbl->%s(%s)' % (m.name, ', '.join(['self'] + call))
        if m.ret == 'void':
            L('    %s;' % callexpr)
            lines += post
            L('    c->r[0] = 0;')
        elif m.ret == 'FLOAT':
            L('    FLOAT r = %s;' % callexpr)
            lines += post
            L('    c->xmm[0].f[0] = r; c->xmm[0].f[1] = c->xmm[0].f[2] = c->xmm[0].f[3] = 0;')
        else:
            L('    %s r = %s;' % (m.ret, callexpr))
            lines += post
            L('    c->r[0] = (uint64_t)(int64_t)r;')
        L('}')
        o.extend(lines)
        emitted.append(key)
    # registration table
    w('\n/* ---- registration (pseudo-module "d3d11_vt"; every thunk takes CPU *) ---- */')
    for key in sorted(OVERRIDES):
        if key in origins or key.startswith('IUnknown_'): w('void br_%s(CPU *c);' % key)
    w('const BrShim br_thunks[] = {')
    for key in sorted(set(emitted) | {k for k in OVERRIDES if k.startswith('IUnknown_')}):
        w('    { "d3d11_vt", "%s", (void (*)(void))br_%s },' % (key, key))
    w('    { 0, 0, 0 }\n};')
    open(sys.argv[2], 'w').write('\n'.join(o) + '\n')
    nm = sum(len(ifaces[n]['methods']) for n in known)
    print('%d interfaces, %d vtable slots, %d distinct methods (%d hand-written)' % (len(known), nm, len(origins), len([k for k in origins if k in OVERRIDES])))
    for p in problems: print('CHECK:', p)

if __name__ == '__main__':
    main()
