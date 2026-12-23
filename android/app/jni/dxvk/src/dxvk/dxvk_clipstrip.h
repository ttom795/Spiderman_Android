#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <vector>

// PORT 0.25 (from Skyrim+): Mali GPUs (Exynos, Dimensity, Tensor, Kirin) lack the
// shaderClipDistance Vulkan feature. Every D3D9 vertex shader DXVK builds declares the
// ClipDistance capability and writes a 6-float gl_ClipDistance output; on a driver without
// the feature those outputs are mangled and the geometry explodes into streaks. When the
// device lacks the feature we rewrite each module first, exactly as Winlator's Mali builds
// do: the capability and the BuiltIn decoration go and the clip-distance array becomes an
// ordinary Private variable (so the writes go nowhere). User clip planes then do nothing,
// which is all they could do on those GPUs anyway. GPUs with the feature (every Adreno)
// never take this path. Ported from the Skyrim+ mod's skytouch.c spv_strip_clip().

namespace dxvk {

  // set once at device creation: the GPU has no shaderClipDistance feature
  inline std::atomic<bool> g_stripClipDistance = { false };

  namespace clipstrip {

    constexpr uint32_t OP_ENTRYPOINT    = 15;
    constexpr uint32_t OP_CAPABILITY    = 17;
    constexpr uint32_t OP_TYPEPOINTER   = 32;
    constexpr uint32_t OP_VARIABLE      = 59;
    constexpr uint32_t OP_FUNCTIONCALL  = 57;
    constexpr uint32_t OP_ACCESSCHAIN   = 65;
    constexpr uint32_t OP_INBOUNDSCHAIN = 66;
    constexpr uint32_t OP_PTRACCESSCHAIN= 67;
    constexpr uint32_t OP_DECORATE      = 71;
    constexpr uint32_t OP_MEMBERDECORATE= 72;
    constexpr uint32_t CAP_CLIPDISTANCE = 32;
    constexpr uint32_t DEC_BUILTIN      = 11;
    constexpr uint32_t BI_CLIPDISTANCE  = 3;
    constexpr uint32_t SC_OUTPUT        = 3;
    constexpr uint32_t SC_PRIVATE       = 6;

    inline bool isChain(uint32_t op) {
      return op == OP_ACCESSCHAIN || op == OP_INBOUNDSCHAIN || op == OP_PTRACCESSCHAIN;
    }

    // Rewrites a SPIR-V module so its ClipDistance output becomes a Private variable.
    // Returns true and fills `out` on success; false to use the original unchanged.
    inline bool strip(const uint32_t* in, size_t nwords, std::vector<uint32_t>& out) {
      if (nwords < 5 || in[0] != 0x07230203u)
        return false;
      uint32_t version = in[1];
      uint32_t bound   = in[3];
      if (bound < 2 || bound > (1u << 22))
        return false;

      uint32_t var = 0;
      int has_cap = 0, nvar = 0;
      for (size_t i = 5; i < nwords;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffff;
        if (wc == 0 || i + wc > nwords) return false;
        if (op == OP_CAPABILITY && wc == 2 && in[i + 1] == CAP_CLIPDISTANCE) has_cap = 1;
        if (op == OP_DECORATE && wc >= 4 && in[i + 2] == DEC_BUILTIN && in[i + 3] == BI_CLIPDISTANCE) {
          var = in[i + 1]; nvar++;
        }
        if (op == OP_MEMBERDECORATE && wc >= 5 && in[i + 3] == DEC_BUILTIN && in[i + 4] == BI_CLIPDISTANCE)
          return false;   // gl_PerVertex block form: not what DXVK's D3D9 compilers emit
        i += wc;
      }
      if (!has_cap) return false;
      if (nvar > 1 || var >= bound) return false;

      std::vector<uint32_t> ptr_sc(bound, 0), ptr_pt(bound, 0), newptr(bound, 0);
      std::vector<uint8_t>  derived(bound, 0);
      uint32_t var_type = 0, var_at = 0, nb = 0, nnew = 0;

      for (size_t i = 5; i < nwords;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffff;
        if (op == OP_TYPEPOINTER && wc == 4 && in[i + 1] < bound) {
          ptr_sc[in[i + 1]] = in[i + 2] + 1;   // +1: 0 means "not a pointer type"
          ptr_pt[in[i + 1]] = in[i + 3];
        }
        if (var && op == OP_VARIABLE && wc >= 4 && in[i + 2] == var) {
          if (in[i + 3] != SC_OUTPUT || in[i + 1] >= bound || ptr_sc[in[i + 1]] != SC_OUTPUT + 1)
            return false;
          var_type = in[i + 1];
          var_at = (uint32_t) i;
        }
        i += wc;
      }
      if (var && !var_type) return false;

      if (var) {
        derived[var] = 1;
        for (size_t i = 5; i < nwords;) {
          uint32_t wc = in[i] >> 16, op = in[i] & 0xffff;
          if (isChain(op) && wc >= 4 && in[i + 3] < bound && derived[in[i + 3]]) {
            uint32_t rt = in[i + 1];
            if (rt >= bound || in[i + 2] >= bound || ptr_sc[rt] != SC_OUTPUT + 1) return false;
            derived[in[i + 2]] = 1;
            newptr[rt] = 1;
          }
          if (op == OP_FUNCTIONCALL)
            for (uint32_t k = 4; k < wc; k++)
              if (in[i + k] < bound && derived[in[i + k]]) return false;   // passed as a pointer
          i += wc;
        }
        newptr[var_type] = 1;
        nb = bound;
        for (uint32_t i = 1; i < bound; i++)
          if (newptr[i]) { newptr[i] = nb++; nnew++; }
      }

      size_t maxw = nwords + 4 * nnew + 8;
      out.assign(maxw, 0);
      out[0] = in[0]; out[1] = in[1]; out[2] = in[2]; out[3] = var ? nb : bound; out[4] = in[4];
      size_t o = 5;
      for (size_t i = 5; i < nwords;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffff;
        if (o + wc + 4 * nnew > maxw) return false;
        if (op == OP_CAPABILITY && wc == 2 && in[i + 1] == CAP_CLIPDISTANCE) { i += wc; continue; }
        if (var && op == OP_DECORATE && wc >= 4 && in[i + 1] == var && in[i + 2] == DEC_BUILTIN) { i += wc; continue; }
        if (var && op == OP_ENTRYPOINT && version < 0x00010400u) {
          size_t s = i + 3, start = o;
          while (s < i + wc && ((in[s] >> 24) & 0xff) && ((in[s] >> 16) & 0xff) && ((in[s] >> 8) & 0xff) && (in[s] & 0xff)) s++;
          s++;                                        // the word holding the terminating zero
          if (s > i + wc) return false;
          uint32_t k;
          for (k = 0; k < s - i; k++) out[o++] = in[i + k];
          for (; k < wc; k++) if (in[i + k] != var) out[o++] = in[i + k];
          out[start] = ((o - start) << 16) | OP_ENTRYPOINT;
          i += wc;
          continue;
        }
        if (var && i == var_at) {
          for (uint32_t k = 1; k < bound; k++) {
            if (!newptr[k]) continue;
            out[o++] = (4u << 16) | OP_TYPEPOINTER;
            out[o++] = newptr[k];
            out[o++] = SC_PRIVATE;
            out[o++] = ptr_pt[k];
          }
          for (uint32_t k = 0; k < wc; k++) out[o++] = in[i + k];
          out[o - wc + 1] = newptr[var_type];
          out[o - wc + 3] = SC_PRIVATE;
          i += wc;
          continue;
        }
        for (uint32_t k = 0; k < wc; k++) out[o++] = in[i + k];
        if (var && isChain(op) && wc >= 4 && in[i + 3] < bound && derived[in[i + 3]])
          out[o - wc + 1] = newptr[in[i + 1]];
        i += wc;
      }
      out.resize(o);
      return true;
    }

  }
}
