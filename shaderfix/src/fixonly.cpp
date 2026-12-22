// PrlFixer.dll, delivery build: only the Parallels D3D11 fixes for Genshin Impact, nothing else
// (no logging, no files written). Next layer:
//   GenshinImpact.exe / YuanShen.exe   runtime -> this (fixes)  -> prl_umdd10x64.dll
//   Genshin Impact Cloud.exe           runtime -> this          -> PrlFixerDecoder.dll -> prl_umdd10x64.dll
//   any other program                  runtime -> this          -> prl_umdd10x64.dll
// D3D9 (DXVA2 for the China client): see d3d9route.h.
//
// Fixes, all on. A line "-<name>" in C:\ProgramData\PrlFixer\fix.txt (admin-only, read once at startup) turns one off:
//   f16clamp  f32tof16 on Parallels turns values beyond the half range into +-INF; D3D clamps to +-65504.
//             Clamp the source first (fixshader.h).
//   cbfix     Parallels returns 0 when a shader dynamically indexes a constant buffer past its declared size
//             (D3D returns the buffer data) -> foliage instances vanish / turn blue. Declarations of dynamically
//             indexed cbs are raised to 4096.
//   cbwin     With cbfix, a VS cb bound with a window (VSSetConstantBuffers1 first/num) costs time in proportion to
//             the declared size on Parallels (stutter). For windowed binds the VS is swapped at draw time for a
//             variant declared at max(window, original declaration), rounded up to a power of two.
//   twinprobe The smallest mips of the reflection-probe cube array (BC6H cube array) read back wrong on Parallels
//             (red/green glow, red rock streaks). While such an array is bound, the process's first sampler
//             (trilinear clamp, used to sample it) is replaced by a copy limited to MaxLOD 6.
//   bufwrap   Destroying DEFAULT buffers that had SRV/UAV views periodically stalls Parallels' GPU queue for
//             150-470 ms. Such buffers are kept in a pool and reused (zero-filled / initial data) (bufwrap.h).
#include <windows.h>
#include <winternl.h>
#include <d3d10umddi.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include "fixshader.h"
#include <malloc.h>
#include "bufwrap.h"

enum { ST_VS, ST_PS, ST_CS, NST };

static bool g_fixF16, g_fixCb, g_cbWin, g_twinProbe;

// ---------------------------------------------------------------- per-device state
struct DevState {
    void* key;
    void* samp[NST][16]; void* sampDrv[NST][16];   // sampler bound by the app / in the driver
    UINT probeMask[NST];                            // SRV slots < 32 holding a probe cube array
    UINT vsWin[32];                                 // VS cb window size in constants (4096 = whole buffer, 0 = unbound)
    void* appVS; void* drvVS;                       // VS bound by the app / in the driver
};
static DevState g_dev[16];
static volatile LONG g_devCount;
static DevState* Dev(D3D10DDI_HDEVICE h) {
    LONG n = g_devCount;
    for (LONG i = 0; i < n; ++i) if (g_dev[i].key == h.pDrvPrivate) return &g_dev[i];
    return nullptr;
}

// ---------------------------------------------------------------- original entry points
static PFND3D10DDI_CREATEDEVICE g_origCreateDevice;
static PFND3D11_1DDI_SETCONSTANTBUFFERS g_oVsSetCB;
static PFND3D10DDI_SETSHADERRESOURCES g_oSetSRV[NST];
static PFND3D10DDI_SETSAMPLERS g_oSetSamp[NST];
static PFND3D10DDI_DRAW g_oDraw;
static PFND3D10DDI_DRAWINDEXED g_oDrawIndexed;
static PFND3D10DDI_DRAWINSTANCED g_oDrawInstanced;
static PFND3D10DDI_DRAWINDEXEDINSTANCED g_oDrawIndexedInstanced;
static PFND3D10DDI_DRAWAUTO g_oDrawAuto;
static PFND3D11DDI_DRAWINSTANCEDINDIRECT g_oDrawInstancedIndirect;
static PFND3D11DDI_DRAWINDEXEDINSTANCEDINDIRECT g_oDrawIndexedInstancedIndirect;
static PFND3D11DDI_DISPATCH g_oDispatch;
static PFND3D11DDI_DISPATCHINDIRECT g_oDispatchIndirect;
static PFND3D11_1DDI_CREATEVERTEXSHADER g_oCreateVS;
static PFND3D11_1DDI_CREATEPIXELSHADER g_oCreatePS;
static PFND3D11_1DDI_CREATEGEOMETRYSHADER g_oCreateGS;
static PFND3D11_1DDI_CREATEHULLSHADER g_oCreateHS;
static PFND3D11_1DDI_CREATEDOMAINSHADER g_oCreateDS;
static PFND3D11DDI_CREATECOMPUTESHADER g_oCreateCS;
static PFND3D11_1DDI_CALCPRIVATESHADERSIZE g_oCalcShader;
static PFND3D11_1DDI_CALCPRIVATETESSELLATIONSHADERSIZE g_oCalcTess;
static PFND3D10DDI_SETSHADER g_oVsSet;
static PFND3D10DDI_DESTROYSHADER g_oDestroyShader;
static PFND3D10DDI_CREATESAMPLER g_oCreateSampler;
static PFND3D10DDI_CALCPRIVATESAMPLERSIZE g_oCalcSampler;
static PFND3D10DDI_DESTROYSHADERRESOURCEVIEW g_oDestroySRV;

// ---------------------------------------------------------------- shader patching (f16clamp, cbfix)
static const UINT* Fixed(const UINT* code, std::vector<UINT>& buf) {
    if (!code) return code;
    std::vector<UINT> cbuf; const UINT* src = code;
    if (g_fixCb && fx::PatchCbDynSize(code, cbuf)) src = cbuf.data();
    if (g_fixF16) { std::vector<UINT> b2; if (fx::PatchF32toF16(src, b2)) { buf.swap(b2); return buf.data(); } }
    if (src == cbuf.data()) { buf.swap(cbuf); return buf.data(); }
    return code;
}
static SIZE_T APIENTRY My_CalcShader(D3D10DDI_HDEVICE h, const UINT* code, const D3D11_1DDIARG_STAGE_IO_SIGNATURES* g) { std::vector<UINT> b; return g_oCalcShader(h, Fixed(code, b), g); }
static SIZE_T APIENTRY My_CalcTess(D3D10DDI_HDEVICE h, const UINT* code, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES* g) { std::vector<UINT> b; return g_oCalcTess(h, Fixed(code, b), g); }
static void VsRegister(D3D10DDI_HDEVICE h, const UINT* code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER r, const D3D11_1DDIARG_STAGE_IO_SIGNATURES* g);
static VOID APIENTRY My_CreateVS(D3D10DDI_HDEVICE h, const UINT* code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER r, const D3D11_1DDIARG_STAGE_IO_SIGNATURES* g) { std::vector<UINT> b; g_oCreateVS(h, Fixed(code, b), s, r, g); VsRegister(h, code, s, r, g); }
static VOID APIENTRY My_CreatePS(D3D10DDI_HDEVICE h, const UINT* code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER r, const D3D11_1DDIARG_STAGE_IO_SIGNATURES* g) { std::vector<UINT> b; g_oCreatePS(h, Fixed(code, b), s, r, g); }
static VOID APIENTRY My_CreateGS(D3D10DDI_HDEVICE h, const UINT* code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER r, const D3D11_1DDIARG_STAGE_IO_SIGNATURES* g) { std::vector<UINT> b; g_oCreateGS(h, Fixed(code, b), s, r, g); }
static VOID APIENTRY My_CreateHS(D3D10DDI_HDEVICE h, const UINT* code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER r, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES* g) { std::vector<UINT> b; g_oCreateHS(h, Fixed(code, b), s, r, g); }
static VOID APIENTRY My_CreateDS(D3D10DDI_HDEVICE h, const UINT* code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER r, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES* g) { std::vector<UINT> b; g_oCreateDS(h, Fixed(code, b), s, r, g); }
static VOID APIENTRY My_CreateCS(D3D10DDI_HDEVICE h, const UINT* code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER r) { std::vector<UINT> b; g_oCreateCS(h, Fixed(code, b), s, r); }

// ---------------------------------------------------------------- cbwin: VS variants for windowed cb binds
struct VsVar {
    std::vector<UINT> code; D3D10DDI_HRTSHADER rt; D3D11_1DDIARG_STAGE_IO_SIGNATURES sig;
    std::vector<D3D11_1DDIARG_SIGNATURE_ENTRY2> in, out; UINT slots, origMax; std::vector<std::pair<UINT, void*>> vars;
};
static std::unordered_map<void*, VsVar*>* g_vsVars; static SRWLOCK g_vsVarLock = SRWLOCK_INIT;
static void VsRegister(D3D10DDI_HDEVICE, const UINT* code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER r, const D3D11_1DDIARG_STAGE_IO_SIGNATURES* g) {
    if (!g_cbWin || !g_fixCb || !code) return;
    std::vector<UINT> tmp; UINT slots = 0, om = 0;
    if (!fx::PatchCbDynSize(code, tmp, nullptr, 4096, &slots, &om) || !slots) return;
    VsVar* v = new VsVar(); v->code.assign(code, code + code[1]); v->rt = r; v->slots = slots; v->origMax = om; v->sig = {};
    if (g) {
        if (g->pInputSignature) v->in.assign(g->pInputSignature, g->pInputSignature + g->NumInputSignatureEntries);
        if (g->pOutputSignature) v->out.assign(g->pOutputSignature, g->pOutputSignature + g->NumOutputSignatureEntries);
        v->sig.NumInputSignatureEntries = (UINT)v->in.size(); v->sig.pInputSignature = v->in.empty() ? nullptr : v->in.data();
        v->sig.NumOutputSignatureEntries = (UINT)v->out.size(); v->sig.pOutputSignature = v->out.empty() ? nullptr : v->out.data();
    }
    AcquireSRWLockExclusive(&g_vsVarLock); if (!g_vsVars) g_vsVars = new std::unordered_map<void*, VsVar*>(); (*g_vsVars)[s.pDrvPrivate] = v; ReleaseSRWLockExclusive(&g_vsVarLock);
}
static void VsPrepare(D3D10DDI_HDEVICE h, DevState* d) {
    if (!g_vsVars || !d->appVS) return;
    AcquireSRWLockShared(&g_vsVarLock); auto it = g_vsVars->find(d->appVS); VsVar* v = it == g_vsVars->end() ? nullptr : it->second; ReleaseSRWLockShared(&g_vsVarLock);
    if (!v) return;
    UINT need = v->origMax;
    for (UINT k = 0; k < 32; ++k) if ((v->slots >> k) & 1) { UINT w = d->vsWin[k]; if (w > need) need = w; }
    { UINT q = 32; while (q < need) q <<= 1; need = q; }   // power-of-two buckets: few variants per shader
    void* want = d->appVS;
    if (need < 4096) {
        want = nullptr;
        for (auto& pr : v->vars) if (pr.first == need) { want = pr.second; break; }
        if (!want) {
            std::vector<UINT> cbuf, b2; long n = 0;
            fx::PatchCbDynSize(v->code.data(), cbuf, &n, need);
            const UINT* use = cbuf.data();
            if (g_fixF16 && fx::PatchF32toF16(use, b2)) use = b2.data();
            SIZE_T sz = g_oCalcShader(h, use, &v->sig); if (sz < 64) sz = 64;
            void* mem = _aligned_malloc(sz, 64); if (!mem) return;
            memset(mem, 0, sz);
            D3D10DDI_HSHADER hs; hs.pDrvPrivate = mem;
            g_oCreateVS(h, use, hs, v->rt, &v->sig);
            v->vars.push_back({ need, mem }); want = mem;
        }
    }
    if (want != d->drvVS) { D3D10DDI_HSHADER hs; hs.pDrvPrivate = want; g_oVsSet(h, hs); d->drvVS = want; }
}
static VOID APIENTRY My_VsSet(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s) { if (DevState* d = Dev(h)) { d->appVS = s.pDrvPrivate; d->drvVS = s.pDrvPrivate; } g_oVsSet(h, s); }
static VOID APIENTRY My_DestroyShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s) {
    VsVar* v = nullptr;
    if (g_vsVars) { AcquireSRWLockExclusive(&g_vsVarLock); auto it = g_vsVars->find(s.pDrvPrivate); if (it != g_vsVars->end()) { v = it->second; g_vsVars->erase(it); } ReleaseSRWLockExclusive(&g_vsVarLock); }
    if (v) {
        DevState* d = Dev(h);
        for (auto& pr : v->vars) {
            if (d && d->drvVS == pr.second) { D3D10DDI_HSHADER z; z.pDrvPrivate = nullptr; g_oVsSet(h, z); d->drvVS = nullptr; }
            D3D10DDI_HSHADER hs; hs.pDrvPrivate = pr.second; g_oDestroyShader(h, hs); _aligned_free(pr.second);
        }
        delete v;
    }
    g_oDestroyShader(h, s);
}
static VOID APIENTRY My_VsSetCB(D3D10DDI_HDEVICE h, UINT start, UINT n, const D3D10DDI_HRESOURCE* r, const UINT* f, const UINT* c) {
    if (DevState* d = Dev(h))
        for (UINT i = 0; i < n && start + i < 32; ++i) d->vsWin[start + i] = !(r && r[i].pDrvPrivate) ? 0 : (f && c) ? c[i] : 4096;
    g_oVsSetCB(h, start, n, r, f, c);
}

// ---------------------------------------------------------------- twinprobe
static std::unordered_set<void*>* g_probeSrv; static SRWLOCK g_probeLock = SRWLOCK_INIT;
static void* g_samp0; static void* g_samp0Twin;
template <class A, class Fn> struct SrvHook {
    static Fn orig;
    static VOID APIENTRY Create(D3D10DDI_HDEVICE h, const A* a, D3D10DDI_HSHADERRESOURCEVIEW v, D3D10DDI_HRTSHADERRESOURCEVIEW rt) {
        orig(h, a, v, rt);
        // BC6H cube array with the full mip chain: the reflection-probe array
        if (a && a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE && (a->Format == DXGI_FORMAT_BC6H_UF16 || a->Format == DXGI_FORMAT_BC6H_SF16)
            && a->TexCube.NumCubes >= 2 && (a->TexCube.MipLevels >= 8 || a->TexCube.MipLevels == (UINT)-1)) {
            AcquireSRWLockExclusive(&g_probeLock); if (!g_probeSrv) g_probeSrv = new std::unordered_set<void*>(); g_probeSrv->insert(v.pDrvPrivate); ReleaseSRWLockExclusive(&g_probeLock);
        }
    }
};
template <class A, class Fn> Fn SrvHook<A, Fn>::orig;
static VOID APIENTRY My_DestroySRV(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW v) {
    if (g_probeSrv) { AcquireSRWLockExclusive(&g_probeLock); g_probeSrv->erase(v.pDrvPrivate); ReleaseSRWLockExclusive(&g_probeLock); }
    g_oDestroySRV(h, v);
}
template <int ST> static VOID APIENTRY My_SetSRV(D3D10DDI_HDEVICE h, UINT start, UINT n, const D3D10DDI_HSHADERRESOURCEVIEW* v) {
    DevState* d = g_probeSrv ? Dev(h) : nullptr;
    if (d) {
        AcquireSRWLockShared(&g_probeLock);
        for (UINT i = 0; i < n && start + i < 32; ++i) {
            void* p = v ? v[i].pDrvPrivate : nullptr; UINT bit = 1u << (start + i);
            if (p && g_probeSrv->count(p)) d->probeMask[ST] |= bit; else d->probeMask[ST] &= ~bit;
        }
        ReleaseSRWLockShared(&g_probeLock);
    }
    g_oSetSRV[ST](h, start, n, v);
}
template <int ST> static VOID APIENTRY My_SetSamp(D3D10DDI_HDEVICE h, UINT start, UINT n, const D3D10DDI_HSAMPLER* s) {
    if (DevState* d = Dev(h))
        for (UINT i = 0; i < n && start + i < 16; ++i) { d->samp[ST][start + i] = s ? s[i].pDrvPrivate : nullptr; d->sampDrv[ST][start + i] = d->samp[ST][start + i]; }
    g_oSetSamp[ST](h, start, n, s);
}
static volatile LONG g_sampCount;
static VOID APIENTRY My_CreateSampler(D3D10DDI_HDEVICE h, const D3D10_DDI_SAMPLER_DESC* d, D3D10DDI_HSAMPLER s, D3D10DDI_HRTSAMPLER r) {
    g_oCreateSampler(h, d, s, r);
    if (InterlockedIncrement(&g_sampCount) == 1 && g_twinProbe && g_oCalcSampler && d) {
        g_samp0 = s.pDrvPrivate;
        D3D10_DDI_SAMPLER_DESC t = *d; t.MipLODBias = 0; t.MinLOD = 0; t.MaxLOD = 6;
        SIZE_T sz = g_oCalcSampler(h, &t); if (sz < 64) sz = 64;
        void* mem = _aligned_malloc(sz, 64);   // lives for the process
        if (mem) { memset(mem, 0, sz); D3D10DDI_HSAMPLER th; th.pDrvPrivate = mem; g_oCreateSampler(h, &t, th, r); g_samp0Twin = mem; }
    }
}
static void ProbeSamplers(D3D10DDI_HDEVICE h, DevState* d, int st) {
    void* want0 = d->probeMask[st] ? g_samp0Twin : g_samp0;
    for (int slot = 0; slot < 16; ++slot) {
        if (d->samp[st][slot] != g_samp0) continue;
        if (d->sampDrv[st][slot] != want0) { D3D10DDI_HSAMPLER hs; hs.pDrvPrivate = want0; g_oSetSamp[st](h, slot, 1, &hs); d->sampDrv[st][slot] = want0; }
    }
}

// ---------------------------------------------------------------- draws
static inline void PreDraw(D3D10DDI_HDEVICE h) {
    DevState* d = Dev(h); if (!d) return;
    if (g_samp0Twin) { ProbeSamplers(h, d, ST_VS); ProbeSamplers(h, d, ST_PS); }
    if (g_cbWin) VsPrepare(h, d);
}
static inline void PreDispatch(D3D10DDI_HDEVICE h) { if (g_samp0Twin) if (DevState* d = Dev(h)) ProbeSamplers(h, d, ST_CS); }
static VOID APIENTRY My_Draw(D3D10DDI_HDEVICE h, UINT a, UINT b) { PreDraw(h); g_oDraw(h, a, b); }
static VOID APIENTRY My_DrawIndexed(D3D10DDI_HDEVICE h, UINT a, UINT b, INT c) { PreDraw(h); g_oDrawIndexed(h, a, b, c); }
static VOID APIENTRY My_DrawInstanced(D3D10DDI_HDEVICE h, UINT a, UINT b, UINT c, UINT d) { PreDraw(h); g_oDrawInstanced(h, a, b, c, d); }
static VOID APIENTRY My_DrawIndexedInstanced(D3D10DDI_HDEVICE h, UINT a, UINT b, UINT c, INT d, UINT e) { PreDraw(h); g_oDrawIndexedInstanced(h, a, b, c, d, e); }
static VOID APIENTRY My_DrawAuto(D3D10DDI_HDEVICE h) { PreDraw(h); g_oDrawAuto(h); }
static VOID APIENTRY My_DrawInstancedIndirect(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT o) { PreDraw(h); g_oDrawInstancedIndirect(h, r, o); }
static VOID APIENTRY My_DrawIndexedInstancedIndirect(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT o) { PreDraw(h); g_oDrawIndexedInstancedIndirect(h, r, o); }
static VOID APIENTRY My_Dispatch(D3D10DDI_HDEVICE h, UINT x, UINT y, UINT z) { PreDispatch(h); g_oDispatch(h, x, y, z); }
static VOID APIENTRY My_DispatchIndirect(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT o) { PreDispatch(h); g_oDispatchIndirect(h, r, o); }

// ---------------------------------------------------------------- device creation
template <class T> static void Swap(T& slot, T& orig, T mine) { if (!slot || slot == mine) return; orig = slot; slot = mine; }
template <class F, class A> static void HookDeviceFuncs(F* f) {
    if (g_fixF16 || g_fixCb) {
        Swap(f->pfnCalcPrivateShaderSize, g_oCalcShader, &My_CalcShader);
        Swap(f->pfnCalcPrivateTessellationShaderSize, g_oCalcTess, &My_CalcTess);
        Swap(f->pfnCreateVertexShader, g_oCreateVS, &My_CreateVS);
        Swap(f->pfnCreatePixelShader, g_oCreatePS, &My_CreatePS);
        Swap(f->pfnCreateGeometryShader, g_oCreateGS, &My_CreateGS);
        Swap(f->pfnCreateHullShader, g_oCreateHS, &My_CreateHS);
        Swap(f->pfnCreateDomainShader, g_oCreateDS, &My_CreateDS);
        Swap(f->pfnCreateComputeShader, g_oCreateCS, &My_CreateCS);
    }
    bool draws = false;
    if (g_cbWin && g_fixCb) {
        Swap(f->pfnVsSetConstantBuffers, g_oVsSetCB, &My_VsSetCB);
        Swap(f->pfnVsSetShader, g_oVsSet, &My_VsSet);
        Swap(f->pfnDestroyShader, g_oDestroyShader, &My_DestroyShader);
        draws = true;
    }
    if (g_twinProbe) {
        if (!g_oCalcSampler) g_oCalcSampler = f->pfnCalcPrivateSamplerSize;
        Swap(f->pfnCreateSampler, g_oCreateSampler, &My_CreateSampler);
        Swap(f->pfnVsSetSamplers, g_oSetSamp[ST_VS], &My_SetSamp<ST_VS>);
        Swap(f->pfnPsSetSamplers, g_oSetSamp[ST_PS], &My_SetSamp<ST_PS>);
        Swap(f->pfnCsSetSamplers, g_oSetSamp[ST_CS], &My_SetSamp<ST_CS>);
        Swap(f->pfnVsSetShaderResources, g_oSetSRV[ST_VS], &My_SetSRV<ST_VS>);
        Swap(f->pfnPsSetShaderResources, g_oSetSRV[ST_PS], &My_SetSRV<ST_PS>);
        Swap(f->pfnCsSetShaderResources, g_oSetSRV[ST_CS], &My_SetSRV<ST_CS>);
        Swap(f->pfnDestroyShaderResourceView, g_oDestroySRV, &My_DestroySRV);
        using Fn = decltype(f->pfnCreateShaderResourceView);
        Swap(f->pfnCreateShaderResourceView, SrvHook<A, Fn>::orig, (Fn)&SrvHook<A, Fn>::Create);
        Swap(f->pfnDispatch, g_oDispatch, &My_Dispatch);
        Swap(f->pfnDispatchIndirect, g_oDispatchIndirect, &My_DispatchIndirect);
        draws = true;
    }
    if (draws) {
        Swap(f->pfnDraw, g_oDraw, &My_Draw);
        Swap(f->pfnDrawIndexed, g_oDrawIndexed, &My_DrawIndexed);
        Swap(f->pfnDrawInstanced, g_oDrawInstanced, &My_DrawInstanced);
        Swap(f->pfnDrawIndexedInstanced, g_oDrawIndexedInstanced, &My_DrawIndexedInstanced);
        Swap(f->pfnDrawAuto, g_oDrawAuto, &My_DrawAuto);
        Swap(f->pfnDrawInstancedIndirect, g_oDrawInstancedIndirect, &My_DrawInstancedIndirect);
        Swap(f->pfnDrawIndexedInstancedIndirect, g_oDrawIndexedInstancedIndirect, &My_DrawIndexedInstancedIndirect);
    }
    if (bw::g_on) bw::Install(f);   // outermost layer: must come after every other hook
}
static bool HookByInterface(D3D10DDIARG_CREATEDEVICE* a) {
    switch (a->Interface) {
    case D3D11_1_DDI_INTERFACE_VERSION:    HookDeviceFuncs<D3D11_1DDI_DEVICEFUNCS, D3D11DDIARG_CREATESHADERRESOURCEVIEW>(a->p11_1DeviceFuncs); return true;
    case D3DWDDM1_3_DDI_INTERFACE_VERSION: HookDeviceFuncs<D3DWDDM1_3DDI_DEVICEFUNCS, D3D11DDIARG_CREATESHADERRESOURCEVIEW>(a->pWDDM1_3DeviceFuncs); return true;
    case D3DWDDM2_0_DDI_INTERFACE_VERSION: HookDeviceFuncs<D3DWDDM2_0DDI_DEVICEFUNCS, D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW>(a->pWDDM2_0DeviceFuncs); return true;
    case D3DWDDM2_1_DDI_INTERFACE_VERSION: HookDeviceFuncs<D3DWDDM2_1DDI_DEVICEFUNCS, D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW>(a->pWDDM2_1DeviceFuncs); return true;
    case D3DWDDM2_2_DDI_INTERFACE_VERSION:
    case D3DWDDM2_3_DDI_INTERFACE_VERSION:
    case D3DWDDM2_4_DDI_INTERFACE_VERSION:
    case D3DWDDM2_5_DDI_INTERFACE_VERSION: HookDeviceFuncs<D3DWDDM2_2DDI_DEVICEFUNCS, D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW>(a->pWDDM2_2DeviceFuncs); return true;
    default:
        if ((a->Interface >> 16) == D3D11_DDI_MAJOR_VERSION && a->Interface > D3DWDDM2_5_DDI_INTERFACE_VERSION) {
            HookDeviceFuncs<D3DWDDM2_6DDI_DEVICEFUNCS, D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW>(a->pWDDM2_6DeviceFuncs); return true;
        }
        return false;
    }
}
static HRESULT APIENTRY My_CreateDevice(D3D10DDI_HADAPTER hAd, D3D10DDIARG_CREATEDEVICE* a) {
    HRESULT hr = g_origCreateDevice(hAd, a);
    if (FAILED(hr)) return hr;
    if (HookByInterface(a)) { LONG i = g_devCount; if (i < 16) { memset(&g_dev[i], 0, sizeof(DevState)); g_dev[i].key = a->hDrvDevice.pDrvPrivate; InterlockedIncrement(&g_devCount); } }
    return hr;
}

// ---------------------------------------------------------------- next driver in the chain
static HMODULE g_next;
static PFND3D10DDI_OPENADAPTER g_nextOpen10, g_nextOpen10_2;
static INIT_ONCE g_loadOnce = INIT_ONCE_STATIC_INIT;
static bool g_enabled;
static BOOL CALLBACK Init(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    const wchar_t* base = wcsrchr(exe, L'\\'); base = base ? base + 1 : exe;
    g_enabled = !_wcsicmp(base, L"GenshinImpact.exe") || !_wcsicmp(base, L"YuanShen.exe");
    // Next layer: the cloud game goes through PrlFixerDecoder.dll (its decoder); every other program,
    // the local game included, goes straight to Parallels' driver.
    const bool cloud = !_wcsicmp(base, L"Genshin Impact Cloud.exe");
    wchar_t sys[MAX_PATH], path[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    swprintf_s(path, L"%s\\PrlFixerDecoder.dll", sys);
    if (!cloud || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) swprintf_s(path, L"%s\\prl_umdd10x64.dll", sys);
    g_next = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (g_next) {
        g_nextOpen10 = (PFND3D10DDI_OPENADAPTER)GetProcAddress(g_next, "OpenAdapter10");
        g_nextOpen10_2 = (PFND3D10DDI_OPENADAPTER)GetProcAddress(g_next, "OpenAdapter10_2");
    }
    if (g_enabled) {
        // All five fixes are on. C:\ProgramData\PrlFixer\fix.txt (created by the installer, writable by
        // administrators only) may switch one off with a line "-<name>", e.g. "-bufwrap". No file = all on.
        char buf[4096] = {}; DWORD n = 0;
        HANDLE f = CreateFileW(L"C:\\ProgramData\\PrlFixer\\fix.txt", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) { ReadFile(f, buf, sizeof(buf) - 1, &n, NULL); CloseHandle(f); }
        auto off = [&](const char* name) {
            size_t len = strlen(name);
            for (const char* p = buf; (p = strstr(p, name)) != nullptr; p += len) {
                char after = p[len];
                bool lineStart = p - buf >= 1 && p[-1] == '-' && (p - buf == 1 || p[-2] == '\n' || p[-2] == '\r' || p[-2] == ' ' || p[-2] == '\t');
                if (lineStart && !((after >= 'a' && after <= 'z') || (after >= '0' && after <= '9') || after == '_')) return true;
            }
            return false;
        };
        g_fixF16 = !off("f16clamp");
        g_fixCb = !off("cbfix");
        g_cbWin = !off("cbwin");
        g_twinProbe = !off("twinprobe");
        bw::g_on = !off("bufwrap");
    }
    return TRUE;
}
static HRESULT Open(D3D10DDIARG_OPENADAPTER* a, PFND3D10DDI_OPENADAPTER next) {
    if (!next) return E_FAIL;
    HRESULT hr = next(a);
    if (FAILED(hr) || !g_enabled) return hr;
    PFND3D10DDI_CREATEDEVICE* slot = &a->pAdapterFuncs_2->pfnCreateDevice;   // 2nd member in both adapter-func structs
    if (*slot != &My_CreateDevice) { g_origCreateDevice = *slot; *slot = &My_CreateDevice; }
    return hr;
}
extern "C" HRESULT APIENTRY OpenAdapter10(D3D10DDIARG_OPENADAPTER* a) { InitOnceExecuteOnce(&g_loadOnce, Init, NULL, NULL); return Open(a, g_nextOpen10); }
extern "C" HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER* a) { InitOnceExecuteOnce(&g_loadOnce, Init, NULL, NULL); return Open(a, g_nextOpen10_2); }
#include "d3d9route.h"   // D3D9 entry point: forwards only
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) { if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
