// Port (Oblivion 0.2.7, Adreno): mark pixel-shader float maths RelaxedPrecision
// (GLSL mediump). Adreno 6xx runs 16-bit floats at twice the rate of 32-bit.
// Values that end up in texture coordinates, sample arguments or depth keep
// full precision: a backward slice from those uses (through function/private
// variables: anything stored to a marked variable is marked) is excluded.
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdint>
#include <cstdlib>
#include "../spirv/spirv_code_buffer.h"

namespace dxvk {

  namespace {
    enum : uint32_t {
      OpExtInst = 12, OpEntryPoint = 15, OpTypeFloat = 22, OpTypeVector = 23,
      OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpInBoundsAccessChain = 66,
      OpDecorate = 71, OpFunction = 54,
      OpImageSampleImplicitLod = 87, OpImageGather = 96, OpImageDrefGather = 97,
      OpImageFetch = 95, OpImageRead = 98, OpImageQuerySizeLod = 103, OpImageQueryLod = 105,
      OpFNegate = 127, OpFAdd = 129, OpFSub = 131, OpFMul = 133, OpFDiv = 135, OpFRem = 140, OpFMod = 141,
      OpVectorTimesScalar = 142, OpMatrixTimesScalar = 143, OpVectorTimesMatrix = 144,
      OpMatrixTimesVector = 145, OpMatrixTimesMatrix = 146, OpDot = 148,
      DecorationBuiltIn = 11, DecorationRelaxedPrecision = 0, BuiltInFragDepth = 22,
      ExecutionModelFragment = 4,
    };
    bool isArith(uint32_t op) {
      switch (op) {
        case OpFNegate: case OpFAdd: case OpFSub: case OpFMul: case OpFDiv: case OpFRem: case OpFMod:
        case OpVectorTimesScalar: case OpMatrixTimesScalar: case OpVectorTimesMatrix:
        case OpMatrixTimesVector: case OpMatrixTimesMatrix: case OpDot: case OpExtInst:
          return true;
        default: return false;
      }
    }
    bool isPreamble(uint32_t op) {
      switch (op) {
        case 17: case 10: case 11: case 14: case 15: case 16:      // capability .. execution mode
        case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 317: case 330:  // debug
        case 71: case 72: case 73: case 74: case 75: case 332: case 5632: case 5633:  // annotations
        case 331:  // ExecutionModeId
          return true;
        default: return false;
      }
    }
  }

  SpirvCodeBuffer relaxFragmentPrecision(SpirvCodeBuffer&& in) {
    // Off by default: TJ saw blue, pixelly grass with it on (0.2.7 f1599091).
    static const bool s_off = std::getenv("DXVK_RELAX") == nullptr;
    if (s_off) return std::move(in);
    const uint32_t* w = in.data();
    const uint32_t n = in.dwords();
    if (n < 5) return std::move(in);

    // pass 1: index
    struct Ins { uint32_t at, len, op; };
    std::vector<Ins> ins;
    ins.reserve(n / 4);
    bool frag = false;
    std::unordered_set<uint32_t> floatTypes;
    std::unordered_map<uint32_t, uint32_t> def;          // result id -> instruction index
    std::unordered_set<uint32_t> fragDepthVars, relaxed;
    std::unordered_map<uint32_t, std::vector<uint32_t>> storesTo, chainsOf;  // ptr -> values / chain ids
    for (uint32_t p = 5; p < n; ) {
      uint32_t len = w[p] >> 16, op = w[p] & 0xFFFF;
      if (!len || p + len > n) return std::move(in);
      Ins i = { p, len, op };
      switch (op) {
        case OpEntryPoint: if (w[p + 1] == ExecutionModelFragment) frag = true; break;
        case OpTypeFloat: if (w[p + 2] == 32) floatTypes.insert(w[p + 1]); break;
        case OpTypeVector: if (floatTypes.count(w[p + 2])) floatTypes.insert(w[p + 1]); break;
        case OpDecorate:
          if (len >= 4 && w[p + 2] == DecorationBuiltIn && w[p + 3] == BuiltInFragDepth) fragDepthVars.insert(w[p + 1]);
          if (len >= 3 && w[p + 2] == DecorationRelaxedPrecision) relaxed.insert(w[p + 1]);
          break;
        case OpStore: storesTo[w[p + 1]].push_back(w[p + 2]); break;
        case OpAccessChain: case OpInBoundsAccessChain: if (len >= 4) chainsOf[w[p + 3]].push_back(w[p + 2]); break;
        default: break;
      }
      ins.push_back(i);
      p += len;
    }
    if (!frag) return std::move(in);
    // result ids: most value-producing ops are [type, result, ...]
    for (uint32_t k = 0; k < ins.size(); k++) {
      const Ins& i = ins[k];
      if (i.len >= 3 && (isArith(i.op) || i.op == OpLoad || i.op == OpVariable || i.op == OpAccessChain ||
          i.op == OpInBoundsAccessChain || (i.op >= 77 && i.op <= 83) /* composite/shuffle/copy */ ||
          (i.op >= 109 && i.op <= 126) /* conversions, bitcast */ || (i.op >= 160 && i.op <= 205) /* logic, select, compare, derivatives */))
        def[w[i.at + 2]] = k;
    }

    // pass 2: backward slice from sample arguments and depth output
    std::unordered_set<uint32_t> keep;
    std::vector<uint32_t> work;
    auto mark = [&](uint32_t id) { if (keep.insert(id).second) work.push_back(id); };
    for (const Ins& i : ins) {
      if (i.op >= OpImageSampleImplicitLod && i.op <= OpImageQueryLod && i.len > 4)
        for (uint32_t j = 4; j < i.len; j++) mark(w[i.at + j]);   // coordinate, dref, image operands
      if (i.op == OpStore && fragDepthVars.count(w[i.at + 1])) mark(w[i.at + 2]);
    }
    for (uint32_t v : fragDepthVars) mark(v);
    while (!work.empty()) {
      uint32_t id = work.back(); work.pop_back();
      auto s = storesTo.find(id);
      if (s != storesTo.end()) for (uint32_t v : s->second) mark(v);
      auto c = chainsOf.find(id);
      if (c != chainsOf.end()) for (uint32_t v : c->second) mark(v);
      auto d = def.find(id);
      if (d == def.end()) continue;
      const Ins& i = ins[d->second];
      for (uint32_t j = 3; j < i.len; j++) mark(w[i.at + j]);
      if (i.op == OpAccessChain || i.op == OpInBoundsAccessChain) {
        // a load through a chain: anything stored through sibling chains of the same base
        auto cc = chainsOf.find(w[i.at + 3]);
        if (cc != chainsOf.end()) for (uint32_t v : cc->second) mark(v);
      }
    }

    // pass 3: decorate
    std::vector<uint32_t> deco;
    for (const Ins& i : ins) {
      if (!isArith(i.op) || i.len < 3) continue;
      uint32_t type = w[i.at + 1], res = w[i.at + 2];
      if (!floatTypes.count(type) || keep.count(res) || relaxed.count(res)) continue;
      deco.push_back((3u << 16) | OpDecorate);
      deco.push_back(res);
      deco.push_back(DecorationRelaxedPrecision);
    }
    if (deco.empty()) return std::move(in);
    uint32_t at = n;
    for (const Ins& i : ins) if (!isPreamble(i.op)) { at = i.at; break; }
    std::vector<uint32_t> out;
    out.reserve(n + deco.size());
    out.insert(out.end(), w, w + at);
    out.insert(out.end(), deco.begin(), deco.end());
    out.insert(out.end(), w + at, w + n);
    return SpirvCodeBuffer(uint32_t(out.size()), out.data());
  }

}
