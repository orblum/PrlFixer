// Shader token-stream fixes for Parallels' D3D11 -> Metal translation (used by PrlFixer.dll and by
// test/fix_test.cpp, so the code that is tested is the code that runs in the game).
//
// f16clamp: measured (test/ops_test, test/conv_test): the f32tof16 instruction on Parallels converts with
// round-to-nearest and turns values beyond the half range into +-INF (0x7C00/0xFC00). D3D11 (WARP) clamps
// them to +-65504 (0x7BFF/0xFBFF). Render-target writes and typed UAV stores already clamp correctly.
// Fix: before every f32tof16, clamp its source into [-65504, 65504] in a new temp register:
//     min rT.xyzw, <src>, l(65504,65504,65504,65504)
//     max rT.xyzw, rT.xyzw, l(-65504,...)
//     f32tof16 <dst>, rT.xyzw
#pragma once
#include <windows.h>
#include <vector>

namespace fx {

enum { OP_MIN = 51, OP_MAX = 52, OP_DCL_TEMPS = 104, OP_CUSTOMDATA = 53, OP_F32TOF16 = 130 };

// Length in dwords of the operand starting at p (0 on malformed input).
static UINT OperandLen(const UINT* p, const UINT* end) {
    if (p >= end) return 0;
    const UINT* q = p; UINT tok = *q++;
    if (tok & 0x80000000u) { while (q < end && (*q++ & 0x80000000u)) {} }
    UINT type = (tok >> 12) & 0xFF, numComp = tok & 3;
    if (type == 4) q += numComp == 2 ? 4 : 1;            // immediate32
    else if (type == 5) q += numComp == 2 ? 8 : 2;       // immediate64
    UINT nIdx = (tok >> 20) & 3;
    for (UINT i = 0; i < nIdx; ++i) {
        UINT rep = (tok >> (22 + 3 * i)) & 7;
        if (rep == 0) q += 1; else if (rep == 1) q += 2;
        else if (rep == 2) { UINT n = OperandLen(q, end); if (!n) return 0; q += n; }
        else if (rep == 3) { q += 1; UINT n = OperandLen(q, end); if (!n) return 0; q += n; }
        else if (rep == 4) { q += 2; UINT n = OperandLen(q, end); if (!n) return 0; q += n; }
        else return 0;
    }
    return q <= end ? (UINT)(q - p) : 0;
}

struct Stats { long patched = 0, skippedNoTemps = 0, skippedHs = 0, malformed = 0; };

// Returns true and fills out when the shader contains f32tof16 and was rewritten.
static bool PatchF32toF16(const UINT* code, std::vector<UINT>& out, Stats* st = nullptr) {
    if (!code) return false;
    UINT len = code[1], type = (code[0] >> 16) & 0xFFFF;
    if (len < 2 || len > (1u << 24)) return false;
    // pass 1: find dcl_temps and f32tof16
    UINT tempsAt = 0, nTemps = 0, nF16 = 0;
    for (UINT i = 2; i < len;) {
        UINT tok = code[i], op = tok & 0x7FF, il = (tok >> 24) & 0x7F;
        if (op == OP_CUSTOMDATA) { if (i + 1 >= len || code[i + 1] < 2) { if (st) st->malformed++; return false; } i += code[i + 1]; continue; }
        if (!il) { if (st) st->malformed++; return false; }
        if (op == OP_DCL_TEMPS) { tempsAt = i; nTemps = code[i + 1]; }
        if (op == OP_F32TOF16) nF16++;
        i += il;
    }
    if (!nF16) return false;
    if (type == 3) { if (st) st->skippedHs++; return false; }   // hull shaders have per-phase temps
    if (!tempsAt) { if (st) st->skippedNoTemps++; return false; }
    const UINT T = nTemps;
    out.clear(); out.reserve(len + nF16 * 24);
    out.push_back(code[0]); out.push_back(0);
    const float hi = 65504.f, lo = -65504.f; UINT uhi, ulo; memcpy(&uhi, &hi, 4); memcpy(&ulo, &lo, 4);
    const UINT dstT = 2u | (0u << 2) | (0xFu << 4) | (0u << 12) | (1u << 20);          // rT.xyzw (mask mode)
    const UINT srcT = 2u | (1u << 2) | (0xE4u << 4) | (0u << 12) | (1u << 20);         // rT.xyzw (swizzle mode)
    const UINT imm4 = 2u | (4u << 12);                                                 // l(a,b,c,d)
    for (UINT i = 2; i < len;) {
        UINT tok = code[i], op = tok & 0x7FF, il = (tok >> 24) & 0x7F;
        if (op == OP_CUSTOMDATA) { UINT n = code[i + 1]; out.insert(out.end(), code + i, code + i + n); i += n; continue; }
        if (op == OP_DCL_TEMPS) { out.push_back(tok); out.push_back(nTemps + 1); i += il; continue; }
        if (op == OP_F32TOF16) {
            const UINT* p = code + i + 1; const UINT* end = code + i + il;
            if (tok & 0x80000000u) { if (st) st->malformed++; return false; }   // no extended opcode expected here
            UINT dl = OperandLen(p, end); if (!dl) { if (st) st->malformed++; return false; }
            UINT sl = OperandLen(p + dl, end); if (!sl || 1 + dl + sl != il) { if (st) st->malformed++; return false; }
            // min rT, src, 65504
            out.push_back(OP_MIN | ((1 + 2 + sl + 5) << 24)); out.push_back(dstT); out.push_back(T);
            out.insert(out.end(), p + dl, p + dl + sl);
            out.push_back(imm4); for (int k = 0; k < 4; ++k) out.push_back(uhi);
            // max rT, rT, -65504
            out.push_back(OP_MAX | ((1 + 2 + 2 + 5) << 24)); out.push_back(dstT); out.push_back(T); out.push_back(srcT); out.push_back(T);
            out.push_back(imm4); for (int k = 0; k < 4; ++k) out.push_back(ulo);
            // f32tof16 dst, rT
            out.push_back((tok & ~(0x7Fu << 24)) | ((1 + dl + 2) << 24));
            out.insert(out.end(), p, p + dl); out.push_back(srcT); out.push_back(T);
            i += il; continue;
        }
        out.insert(out.end(), code + i, code + i + il);
        i += il;
    }
    out[1] = (UINT)out.size();
    if (st) st->patched++;
    return true;
}

// cbfix: measured (test/cbdecl_test): a dynamically indexed read of a constant buffer past the size declared in the
// shader (dcl_constantbuffer cbN[size], dynamicIndexed) returns 0 on Parallels, while D3D11 (WARP) returns the bound
// buffer's data. Genshin's instanced foliage VS declares 2 instances' worth (cb5[18]) and draws 3 -> the 3rd instance
// gets a zero matrix and is missing from the GBuffer (blue silhouette / vanishing tree).
// Fix: raise the declared size of every dynamically indexed constant buffer to 4096 (D3D11 maximum). Measured: with
// that declaration Parallels matches WARP, including reads past the end of the bound buffer (0).
// Raise every dynamicIndexed dcl_constantbuffer smaller than target to target. slots (optional) gets a bit per such cb register, origMax the largest original size.
static bool PatchCbDynSize(const UINT* code, std::vector<UINT>& out, long* count = nullptr, UINT target = 4096, UINT* slots = nullptr, UINT* origMax = nullptr) {
    if (!code) return false;
    UINT len = code[1]; if (len < 2 || len > (1u << 24)) return false;
    out.assign(code, code + len);
    long n = 0;
    for (UINT i = 2; i < len;) {
        UINT tok = code[i], op = tok & 0x7FF, il = (tok >> 24) & 0x7F;
        if (op == OP_CUSTOMDATA) { if (i + 1 >= len || code[i + 1] < 2) return false; i += code[i + 1]; continue; }
        if (!il) return false;
        if (op == 89 && (tok & (1u << 11)) && il == 4 && !(tok & 0x80000000u)) {   // dcl_constantbuffer, dynamicIndexed
            UINT ot = code[i + 1];
            bool simple = !(ot & 0x80000000u) && ((ot >> 12) & 0xFF) == 8 && ((ot >> 20) & 3) == 2 && ((ot >> 22) & 7) == 0 && ((ot >> 25) & 7) == 0;
            if (simple) { if (slots && code[i + 2] < 32) *slots |= 1u << code[i + 2]; if (origMax && code[i + 3] > *origMax) *origMax = code[i + 3]; }
            if (simple && code[i + 3] < target) { out[i + 3] = target; ++n; }
        }
        i += il;
    }
    if (count) *count += n;
    return n > 0;
}

} // namespace fx

