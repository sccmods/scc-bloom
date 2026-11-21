// ConvictionBloom - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, 32-bit).
// Tunes bloom only: strength, threshold and the mix of the three blur sizes. Nothing else in the
// post-process chain (tonemapping, levels, DOF, colour) is touched.
//
// Builds: retail 1.04 and Ubisoft Connect 2015. The LeadD3DRender RVAs below are the same in both
// renderer builds (0x4C097A39, 0x55DB6413); exe addresses are retail, with the Ubisoft one in the code.
//
// How the game drives bloom (LeadD3DRender.dll timestamp 0x4C097A39):
//   The level's blended l3d::PostOptions (Lead3DEngine reflection group "Bloom") holds
//     +0x7C Small Factor (1.0)  +0x80 Medium Factor (0.3)  +0x84 Large Factor (0.2)
//     +0x88 Luminance Start (1.5)  +0x8C Luminance End (1.6)  +0xC0 Bloom Factor (1.0, hidden)
//   The bloom pass (around LeadD3DRender+0x27200, PostOptions* at this+0xB8) uploads:
//     c2  cExtractTerms  = (LumStart*e, LumEnd*e, 0.25|3.0, view+0x6370)  bright-pass threshold
//         SetPixelShaderConstantF at +0x273F1
//     c11 cBloomWeights  = (S, M, L) * BloomFactor / (S+M+L)  (x also * e), w = 1
//         SetPixelShaderConstantF at +0x274AF
//   Both calls are "call dword ptr [ecx+1B4h]" (6 bytes). They are redirected to a stub with the
//   same stdcall signature that scales the float4 and forwards to the real device method.
//
// [Post]. RVA 0x177B7 = cdecl SetPixelShaderByIndex(pass, index, 0).
//   +0x24E5F binds PS 0x47 (DOF mask) in 0x24CDD; DisableDOF skips that bind.
//   +0x24ABB binds PS 0x3C (bloom bright-pass + DOF CoC extract) in 0x247C1; GlowCue skips it while
//   the B&W filter is on (1) or off (2), so the plain copy PS 0x53 bound just before feeds the raw
//   scene into the bloom/DOF chain: the picture glows.
//   Exe 0x8333E0 = cdecl(float target, float fade, obj): B&W ("in shadow") filter blend, target 1 =
//   on, obj = the player's viewport. Its four calls 0x518AFB, 0x56B25C, 0x56B34F, 0x833437 are
//   redirected: the target is recorded per viewport when the call applies (obj && obj+0x164), and
//   DisableBWFilter passes 0 instead. GlowCue matches the drawn view to its viewport by PostOptions*
//   (post pass +0xB8 = [[obj+0x164]+4], exe 0x7896B1). A live DisableBWFilter change re-sends each
//   viewport's state (ConvictionReload, game thread).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <share.h>
#define SCC_LOG_LOCK  // Log() serialises on g_logLock (watcher thread + game thread)
#include "scc.h"

using scc::g_log;
using scc::g_logLock;
using scc::g_ini;
using scc::OpenLog;
using scc::Log;
using scc::ReadFloat;
using scc::IniTime;
using scc::WaitModuleReady;
using scc::WriteCodeAtomic;

namespace {

char g_dir[MAX_PATH];

// ---------------------------------------------------------------------------------------------
// Settings (read by the render thread; plain floats, a torn read between two values is harmless)
// ---------------------------------------------------------------------------------------------
struct Settings {
    float intensity = 1.0f;  // overall bloom strength multiplier, 0 = no bloom
    float threshold = 1.0f;  // multiplier on Luminance Start/End; > 1 = fewer things bloom
    float small = 1.0f;      // per-size weight multipliers (tight glow ... wide haze)
    float medium = 1.0f;
    float large = 1.0f;
    bool noDof = false;  // [Post]
    bool noBw = false;
    int glowCue = 0;     // 0 off, 1 while the B&W filter is on, 2 while it is off
};
volatile Settings g_s;
FILETIME g_iniTime{};

float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

void LoadSettings(bool log) {
    Settings s;
    if (GetPrivateProfileIntA("Bloom", "Enable", 1, g_ini) != 0) {
        s.intensity = Clamp(ReadFloat("Bloom", "Intensity", 1.0f), 0.0f, 100.0f);
        s.threshold = Clamp(ReadFloat("Bloom", "Threshold", 1.0f), 0.0f, 100.0f);
        s.small = Clamp(ReadFloat("Bloom", "SmallWeight", 1.0f), 0.0f, 100.0f);
        s.medium = Clamp(ReadFloat("Bloom", "MediumWeight", 1.0f), 0.0f, 100.0f);
        s.large = Clamp(ReadFloat("Bloom", "LargeWeight", 1.0f), 0.0f, 100.0f);
        s.noDof = GetPrivateProfileIntA("Post", "DisableDOF", 0, g_ini) != 0;
        s.noBw = GetPrivateProfileIntA("Post", "DisableBWFilter", 0, g_ini) != 0;
        UINT cue = GetPrivateProfileIntA("Post", "GlowCue", 0, g_ini);
        s.glowCue = cue <= 2 ? (int)cue : 0;
    }  // Enable = 0: all multipliers stay 1.0 = vanilla
    g_s.intensity = s.intensity;
    g_s.threshold = s.threshold;
    g_s.small = s.small;
    g_s.medium = s.medium;
    g_s.large = s.large;
    g_s.noDof = s.noDof;
    g_s.noBw = s.noBw;
    g_s.glowCue = s.glowCue;
    if (log)
        Log("Settings: Intensity=%.3f Threshold=%.3f Small=%.3f Medium=%.3f Large=%.3f DisableDOF=%d "
            "DisableBWFilter=%d GlowCue=%d",
            s.intensity, s.threshold, s.small, s.medium, s.large, s.noDof, s.noBw, s.glowCue);
}

// The watcher thread and Conviction.Sync's ConvictionReload (game thread) both reload: one at a
// time, and again while the file changed during the read, so the last save always wins.
CRITICAL_SECTION g_loadLock;

void Reload(bool log) {
    EnterCriticalSection(&g_loadLock);
    for (int i = 0; i < 4; ++i) {
        FILETIME before{}, after{};
        IniTime(&before);
        LoadSettings(log);
        IniTime(&after);
        g_iniTime = after;
        if (CompareFileTime(&before, &after) == 0) break;
    }
    LeaveCriticalSection(&g_loadLock);
}

// One watcher poll: reloads once the INI time differs and has stayed the same for one poll.
void WatchIni() {
    static FILETIME s_seen{};
    FILETIME t;
    if (!IniTime(&t)) return;
    EnterCriticalSection(&g_loadLock);
    bool changed = CompareFileTime(&t, &g_iniTime) != 0;
    LeaveCriticalSection(&g_loadLock);
    if (!changed) return;
    if (CompareFileTime(&t, &s_seen) != 0) {
        s_seen = t;  // still being written, perhaps
        return;
    }
    Reload(true);
}

// ---------------------------------------------------------------------------------------------
// Device stubs
// ---------------------------------------------------------------------------------------------
constexpr DWORD kVfSetPixelShaderConstantF = 0x1B4;
using SetPSConstF = HRESULT(__stdcall*)(void* dev, UINT reg, const float* data, UINT count);

inline SetPSConstF RealSet(void* dev) {
    return *reinterpret_cast<SetPSConstF*>(*reinterpret_cast<BYTE**>(dev) + kVfSetPixelShaderConstantF);
}

// Per site: a stub another mod already put at the call (scc::ChainCall6), or null for the real
// device method. Set before the patch.
SetPSConstF g_next[2] = {};

inline SetPSConstF Next(int site, void* dev) {
    SetPSConstF n = g_next[site];
    return n ? n : RealSet(dev);
}

// c2 cExtractTerms: x = threshold start, y = threshold end.
HRESULT __stdcall Stub_ExtractTerms(void* dev, UINT reg, const float* data, UINT count) {
    float v[4];
    if (count == 1 && data) {
        memcpy(v, data, sizeof(v));
        float t = g_s.threshold;
        v[0] *= t;
        v[1] *= t;
        data = v;
    }
    return Next(0, dev)(dev, reg, data, count);
}

// c11 cBloomWeights: x/y/z = small/medium/large weight (already normalised * BloomFactor).
HRESULT __stdcall Stub_BloomWeights(void* dev, UINT reg, const float* data, UINT count) {
    float v[4];
    if (count == 1 && data) {
        memcpy(v, data, sizeof(v));
        float k = g_s.intensity;
        v[0] *= k * g_s.small;
        v[1] *= k * g_s.medium;
        v[2] *= k * g_s.large;
        data = v;
    }
    return Next(1, dev)(dev, reg, data, count);
}

struct Site {
    DWORD rva;           // address of the 6-byte "call dword ptr [ecx+1B4h]"
    unsigned char reg;   // register pushed just before (push imm8 ; push eax)
    void* stub;
    const char* what;
};
const Site kSites[] = {
    {0x273F1, 0x02, reinterpret_cast<void*>(&Stub_ExtractTerms), "c2 cExtractTerms (threshold)"},
    {0x274AF, 0x0B, reinterpret_cast<void*>(&Stub_BloomWeights), "c11 cBloomWeights (strength)"},
};

// 8B 07 mov eax,[edi] ; 8B 08 mov ecx,[eax] ; 6A rr push reg ; 50 push eax ; FF 91 B4 01 00 00
bool PrefixMatches(const BYTE* base, const Site& s) {
    const unsigned char exp[] = {0x8B, 0x07, 0x8B, 0x08, 0x6A, s.reg, 0x50};
    return memcmp(base + s.rva - 7, exp, sizeof(exp)) == 0;
}

bool SiteMatches(const BYTE* base, const Site& s) {
    const unsigned char call[] = {0xFF, 0x91, 0xB4, 0x01, 0x00, 0x00};
    return PrefixMatches(base, s) && memcmp(base + s.rva, call, sizeof(call)) == 0;
}

// Target of the "E8 <rel32> 90" another mod (or this one) put at the site, or 0.
DWORD CallAt(const BYTE* base, const Site& s) {
    const BYTE* p = base + s.rva;
    if (!PrefixMatches(base, s) || p[0] != 0xE8 || p[5] != 0x90) return 0;
    return reinterpret_cast<DWORD>(p) + 5 + *reinterpret_cast<const int*>(p + 1);
}


bool InstallHooks(HMODULE render) {
    BYTE* base = reinterpret_cast<BYTE*>(render);
    // A site holds the original device call, our own stub, or another mod's "E8 <rel32> 90" stub
    // with the same signature, which we then call instead of the device.
    for (const Site& s : kSites) {
        if (!CallAt(base, s) && !SiteMatches(base, s)) {
            Log("Unexpected bytes at LeadD3DRender+0x%lX (%s); nothing patched", s.rva, s.what);
            return false;
        }
    }
    static const BYTE kCall[6] = {0xFF, 0x91, 0xB4, 0x01, 0x00, 0x00};
    for (int i = 0; i < 2; ++i) {
        const Site& s = kSites[i];
        int r = scc::ChainCall6(base + s.rva, kCall, s.stub, reinterpret_cast<void**>(&g_next[i]));
        if (r == 2) continue;
        if (r <= 0) {
            Log("%s at LeadD3DRender+0x%lX", r ? "VirtualProtect failed" : "Unexpected bytes", s.rva);
            return false;
        }
        Log("Hooked LeadD3DRender+0x%lX %s%s", s.rva, s.what, g_next[i] ? ", chained to an earlier hook" : "");
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// [Post]
// ---------------------------------------------------------------------------------------------
DWORD RelTarget(const BYTE* p) { return reinterpret_cast<DWORD>(p) + 5 + *reinterpret_cast<const int*>(p + 1); }

bool WriteRelCall(BYTE* p, void* to) {
    BYTE code[5] = {0xE8};
    *reinterpret_cast<DWORD*>(code + 1) = reinterpret_cast<DWORD>(to) - (reinterpret_cast<DWORD>(p) + 5);
    return WriteCodeAtomic(reinterpret_cast<DWORD>(p), code, sizeof(code));
}

using PsByIndexFn = int(__cdecl*)(void* pass, int index, int flags);
PsByIndexFn g_psByIndex = nullptr;

// The B&W filter belongs to a viewport (0x8333E0's obj = [pawn+0xA24]+0x430), one per split-screen
// player. The view being drawn is matched by its PostOptions*: the viewport's blend output
// [[obj+0x164]+4], copied into the view at exe 0x7896B1 and read by the post pass at +0xB8.
// Written on the game thread, read on the render thread (a torn read costs one frame).
struct BwState {
    void* obj;
    const void* post;
    float target;  // what the game asked for (1 = in shadow)
    float fade;
    int applied;   // DisableBWFilter the filter last got (-1 none)
    bool p1;
};
constexpr int kBw = 4;
BwState g_bw[kBw] = {};
volatile LONG g_bwCount = 0;
volatile bool g_bwLinked = false;  // a drawn view matched a viewport's PostOptions*
bool g_bwHooked = false;

const DWORD kVaGetEngine = scc::VA(0x792C63, 0x792ECC);  // UGameEngine* __cdecl()

// obj's index in the engine's viewports (client +0x44, TArray +0x2C; 0 = player 1), or -1.
int ViewportIndex(void* obj) {
    __try {
        BYTE* eng = reinterpret_cast<BYTE*(__cdecl*)()>(kVaGetEngine)();
        BYTE* client = eng ? *reinterpret_cast<BYTE**>(eng + 0x44) : nullptr;
        if (!client) return -1;
        void** vps = *reinterpret_cast<void***>(client + 0x2C);
        int n = *reinterpret_cast<int*>(client + 0x30);
        for (int i = 0; vps && i < n && i < 8; ++i)
            if (vps[i] == obj) return i;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return -1;
}

const void* PostOf(void* obj) {
    BYTE* st = *reinterpret_cast<BYTE**>(static_cast<BYTE*>(obj) + 0x164);
    return st ? *reinterpret_cast<const void**>(st + 4) : nullptr;
}

// Game thread.
BwState* RecordBw(void* obj, float target, float fade) {
    BwState* e = nullptr;
    for (LONG i = 0; i < g_bwCount && !e; ++i)
        if (g_bw[i].obj == obj) e = &g_bw[i];
    if (!e) {
        if (g_bwCount < kBw) {
            e = &g_bw[g_bwCount];
            *e = {obj, nullptr, 0.0f, 0.0f, -1, false};
            InterlockedIncrement(&g_bwCount);
        } else {
            e = &g_bw[0];  // full: reuse one whose viewport is gone
            for (LONG i = 0; i < kBw; ++i)
                if (ViewportIndex(g_bw[i].obj) < 0) e = &g_bw[i];
            e->obj = obj;
            e->applied = -1;
        }
    }
    __try {
        e->post = PostOf(obj);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        e->post = nullptr;
    }
    e->target = target;
    e->fade = fade;
    e->p1 = ViewportIndex(obj) == 0;
    return e;
}

// Render thread: the game's B&W target for the view whose PostOptions* is post. Until a view has
// matched once, every view follows player 1.
float BwTargetFor(const void* post) {
    const BwState* p1 = nullptr;
    for (LONG i = 0; i < g_bwCount; ++i) {
        const BwState& e = g_bw[i];
        if (post && e.post == post) {
            g_bwLinked = true;
            return e.target;
        }
        if (e.p1) p1 = &e;
    }
    return !g_bwLinked && p1 ? p1->target : 0.0f;
}

int __cdecl Stub_DofPs(void* pass, int index, int flags) {
    if (g_s.noDof) return 0;
    return g_psByIndex(pass, index, flags);
}

// ebx at the +0x24ABB call = the post pass (this of +0x247C1); its +0xB8 is the view's PostOptions*.
const BYTE* volatile g_extractPass = nullptr;

int __cdecl Stub_ExtractPs(void* pass, int index, int flags) {
    int cue = g_s.glowCue;
    if (cue) {
        const void* post = nullptr;
        __try {
            if (const BYTE* pp = g_extractPass) post = *reinterpret_cast<const void* const*>(pp + 0xB8);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        if ((cue == 1) == (BwTargetFor(post) >= 0.5f)) return 0;
    }
    return g_psByIndex(pass, index, flags);
}

void* g_extractImpl = reinterpret_cast<void*>(&Stub_ExtractPs);

__declspec(naked) void Thunk_ExtractPs() {
    __asm {
        mov dword ptr [g_extractPass], ebx
        jmp dword ptr [g_extractImpl]
    }
}

const DWORD kVaBwFilter = scc::VA(0x8333E0, 0x8336FB);
using BwFilterFn = void(__cdecl*)(float target, float fade, void* obj);

void __cdecl Stub_BwFilter(float target, float fade, void* obj) {
    bool no = g_s.noBw;
    __try {
        if (obj && *reinterpret_cast<const DWORD*>(static_cast<BYTE*>(obj) + 0x164))
            RecordBw(obj, target, fade)->applied = no ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    reinterpret_cast<BwFilterFn>(kVaBwFilter)(no ? 0.0f : target, fade, obj);
}

// DisableBWFilter changed live (game thread): the game only calls the filter on a light / shadow
// change, so hand each live viewport its current state again.
void ApplyBwNow() {
    if (!g_bwHooked) return;
    bool no = g_s.noBw;
    for (LONG i = 0; i < g_bwCount; ++i) {
        BwState& e = g_bw[i];
        if (e.applied == (no ? 1 : 0) || ViewportIndex(e.obj) < 0) continue;
        __try {
            if (!*reinterpret_cast<const DWORD*>(static_cast<BYTE*>(e.obj) + 0x164)) continue;
            reinterpret_cast<BwFilterFn>(kVaBwFilter)(no ? 0.0f : e.target, e.fade, e.obj);
            e.applied = no ? 1 : 0;
            Log("B&W filter %s for viewport %p (game target %.0f)", no ? "off" : "back", e.obj, e.target);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}

struct ExeCall {
    DWORD retail, ubi;
    const char* anchor;  // starts at the call
};
const ExeCall kBwCalls[] = {
    {0x518AFB, 0x5191C8, "E8 ?? ?? ?? ?? D9 05 ?? ?? ?? ?? 83 C4 0C 33 F6 56 51"},
    {0x56B25C, 0x56B783, "E8 ?? ?? ?? ?? 83 C4 0C 83 3D ?? ?? ?? ?? ?? 0F 8C"},
    {0x56B34F, 0x56B876, "E8 ?? ?? ?? ?? 83 C4 0C 83 3D ?? ?? ?? ?? ?? 7C 77 7F 09"},
    {0x833437, 0x833752, "E8 ?? ?? ?? ?? 83 C4 0C C3"},
};

// All four or none: a partly redirected set would record a stale target.
void InstallBwHooks() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Not Conviction_game.exe at 0x400000; DisableBWFilter / GlowCue not installed");
        return;
    }
    if (!kVaGetEngine) {
        Log("DisableBWFilter / GlowCue not available on %s", scc::BuildName(scc::GameBuild()));
        return;
    }
    void* stub = reinterpret_cast<void*>(&Stub_BwFilter);
    // cmp dword [g],0 ; jne ; mov eax,[g2]: the two globals differ per build
    const char* getEngine = scc::GameBuild() == scc::BUILD_RETAIL ? "83 3D 78 21 3A 01 00 75 09 A1 70 23"
                                                                  : "83 3D 38 32 3A 01 00 75 09 A1 2C 34";
    if (!scc::CheckBytes(kVaGetEngine, getEngine)) {
        Log("Unexpected bytes at %08lX (GetEngine); DisableBWFilter / GlowCue not installed", kVaGetEngine);
        return;
    }
    for (const ExeCall& c : kBwCalls) {
        DWORD va = scc::VA(c.retail, c.ubi);
        const BYTE* p = reinterpret_cast<const BYTE*>(va);
        DWORD t = scc::CheckBytes(va, c.anchor) ? RelTarget(p) : 0;
        if (t != kVaBwFilter && t != reinterpret_cast<DWORD>(stub)) {
            Log("Unexpected bytes at %08lX (B&W filter call); DisableBWFilter / GlowCue not installed", va);
            return;
        }
    }
    for (const ExeCall& c : kBwCalls) {
        DWORD va = scc::VA(c.retail, c.ubi);
        BYTE* p = reinterpret_cast<BYTE*>(va);
        if (RelTarget(p) == reinterpret_cast<DWORD>(stub)) continue;
        if (WriteRelCall(p, stub)) Log("Hooked %08lX B&W filter call", va);
        else Log("VirtualProtect failed at %08lX", va);
    }
    g_bwHooked = true;
}

struct PsSite {
    DWORD rva;           // the 5-byte call to +0x177B7
    unsigned char index; // push imm8 before it (6A 00 6A ii 56)
    const char* tail;    // bytes after the call
    void* stub;
    const char* what;
};
PsSite kPsSites[] = {
    {0x24E5F, 0x47, "8B 06 8B 08 83 C4 18 6A 00 68", reinterpret_cast<void*>(&Stub_DofPs), "PS 0x47 (DOF)"},
    {0x24ABB, 0x3C, "8B 06 8B 08 83 C4 34", reinterpret_cast<void*>(&Thunk_ExtractPs), "PS 0x3C (bloom/CoC extract)"},
};
constexpr DWORD kRvaPsByIndex = 0x177B7;

void InstallPsHooks(BYTE* base) {
    g_psByIndex = reinterpret_cast<PsByIndexFn>(base + kRvaPsByIndex);
    // 0x177B7: push [esp+0Ch] ; push [esp+0Ch] ; call (shader lookup)
    if (!scc::CheckBytes(reinterpret_cast<DWORD>(g_psByIndex), "FF 74 24 0C FF 74 24 0C E8")) {
        Log("Unexpected bytes at LeadD3DRender+0x%lX; [Post] DOF / GlowCue not installed", kRvaPsByIndex);
        return;
    }
    // +0x247C9: mov ebx,ecx ; mov eax,[ebx] ; mov esi,[eax+4] (ebx = the post pass up to the call)
    if (!scc::CheckBytes(reinterpret_cast<DWORD>(base + 0x247C9), "8B D9 8B 03 8B 70 04")) {
        Log("Unexpected bytes at LeadD3DRender+0x247C9; GlowCue follows player 1 in split screen");
        kPsSites[1].stub = reinterpret_cast<void*>(&Stub_ExtractPs);
    }
    for (const PsSite& s : kPsSites) {
        BYTE* p = base + s.rva;
        const unsigned char pre[] = {0x6A, 0x00, 0x6A, s.index, 0x56};
        DWORD t = memcmp(p - 5, pre, sizeof(pre)) == 0 && p[0] == 0xE8 &&
                          scc::CheckBytes(reinterpret_cast<DWORD>(p + 5), s.tail)
                      ? RelTarget(p)
                      : 0;
        if (t == reinterpret_cast<DWORD>(s.stub)) continue;
        if (t != reinterpret_cast<DWORD>(g_psByIndex)) {
            Log("Unexpected bytes at LeadD3DRender+0x%lX (%s); not patched", s.rva, s.what);
            continue;
        }
        if (WriteRelCall(p, s.stub)) Log("Hooked LeadD3DRender+0x%lX %s", s.rva, s.what);
        else Log("VirtualProtect failed at LeadD3DRender+0x%lX", s.rva);
    }
}

DWORD WINAPI Worker(LPVOID) {
    const char* other = scc::DoneByOther(scc::Job::PostFx);
    bool post = !other;
    if (other) Log("%s does [Post]: left to it", other);
    else InstallBwHooks();
    HMODULE render = nullptr;
    for (int i = 0; i < 60000 && !(render = GetModuleHandleA("LeadD3DRender.dll")); ++i) Sleep(5);
    if (!render) {
        Log("LeadD3DRender.dll never loaded");
        return 0;
    }
    WaitModuleReady(render);  // not while the loader is still relocating it
    int rb = scc::RenderBuild(render);
    if (!rb) {
        Log("LeadD3DRender.dll is an unknown build; nothing patched there");
        return 0;
    }
    Log("LeadD3DRender.dll: %s", scc::BuildName(rb));
    if (post) InstallPsHooks(reinterpret_cast<BYTE*>(render));
    if (!InstallHooks(render)) return 0;

    // Live reload without Conviction.Sync: a change applies within a second (DisableBWFilter from
    // the next light / shadow change; through Sync it applies at once).
    bool live = GetPrivateProfileIntA("MAIN", "LiveReload", 1, g_ini) != 0;
    while (live) {
        Sleep(500);
        WatchIni();
    }
    return 0;
}

}  // namespace

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread whenever the INI changes. Returns 1.
// The stubs read g_s on every upload (Enable included); a changed DisableBWFilter is handed to each
// viewport's filter at once. Reload() records the INI time, so the LiveReload watcher does not
// reload again.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    Reload(false);
    ApplyBwNow();
    Log("Settings reloaded (Conviction.Sync): Intensity=%.3f Threshold=%.3f Small=%.3f Medium=%.3f Large=%.3f "
        "DisableDOF=%d DisableBWFilter=%d GlowCue=%d",
        g_s.intensity, g_s.threshold, g_s.small, g_s.medium, g_s.large, g_s.noDof, g_s.noBw, g_s.glowCue);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_loadLock);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionBloom.ini", g_dir);
    if (GetPrivateProfileIntA("MAIN", "Log", 1, g_ini) != 0) {
        g_log = OpenLog(g_dir, "ConvictionBloom");
    }
    Log("ConvictionBloom loaded (game build: %s)", scc::BuildName(scc::GameBuild()));
    IniTime(&g_iniTime);
    LoadSettings(true);
    if (HANDLE h = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(h);
    return TRUE;
}
