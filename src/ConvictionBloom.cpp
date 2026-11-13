// ConvictionBloom - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, 32-bit).
// Tunes bloom only: strength, threshold and the mix of the three blur sizes. Nothing else in the
// post-process chain (tonemapping, levels, DOF, colour) is touched.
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
    }  // Enable = 0: all multipliers stay 1.0 = vanilla
    g_s.intensity = s.intensity;
    g_s.threshold = s.threshold;
    g_s.small = s.small;
    g_s.medium = s.medium;
    g_s.large = s.large;
    if (log)
        Log("Settings: Intensity=%.3f Threshold=%.3f Small=%.3f Medium=%.3f Large=%.3f", s.intensity,
            s.threshold, s.small, s.medium, s.large);
}

// ---------------------------------------------------------------------------------------------
// Device stubs
// ---------------------------------------------------------------------------------------------
constexpr DWORD kVfSetPixelShaderConstantF = 0x1B4;
using SetPSConstF = HRESULT(__stdcall*)(void* dev, UINT reg, const float* data, UINT count);

inline SetPSConstF RealSet(void* dev) {
    return *reinterpret_cast<SetPSConstF*>(*reinterpret_cast<BYTE**>(dev) + kVfSetPixelShaderConstantF);
}

// Per site: another mod's stub that already sat at the call (ConvictionSonar hooks c11 too and
// hooks it alone if Bloom is late), or null for the real device method. Set before the patch.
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

bool SiteHooked(const BYTE* base, const Site& s) { return CallAt(base, s) == reinterpret_cast<DWORD>(s.stub); }

// Other mods (DarkAmbient, Sonar, ShadowGlow) patch LeadD3DRender pages from their own threads,
// and the render thread may already run this code: WriteCodeAtomic takes the shared patch lock and
// swaps the 6 bytes in one locked write.
bool Patch(BYTE* base, const Site& s) {
    BYTE* p = base + s.rva;
    BYTE code[6] = {0xE8, 0, 0, 0, 0, 0x90};
    *reinterpret_cast<DWORD*>(code + 1) = reinterpret_cast<DWORD>(s.stub) - (reinterpret_cast<DWORD>(p) + 5);
    return WriteCodeAtomic(reinterpret_cast<DWORD>(p), code, sizeof(code));
}

bool InstallHooks(HMODULE render) {
    BYTE* base = reinterpret_cast<BYTE*>(render);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 0x4C097A39)
        Log("LeadD3DRender.dll timestamp %08lX (expected 4C097A39); relying on byte checks",
            nt->FileHeader.TimeDateStamp);
    // A site holds the original device call, our own stub, or another mod's "E8 <rel32> 90" stub
    // with the same signature (ConvictionSonar's c11 hook), which we then call instead of the device.
    for (const Site& s : kSites) {
        if (!CallAt(base, s) && !SiteMatches(base, s)) {
            Log("Unexpected bytes at LeadD3DRender+0x%lX (%s); nothing patched", s.rva, s.what);
            return false;
        }
    }
    for (int i = 0; i < 2; ++i) {
        const Site& s = kSites[i];
        if (SiteHooked(base, s)) continue;
        if (DWORD other = CallAt(base, s)) {
            g_next[i] = reinterpret_cast<SetPSConstF>(other);
            Log("LeadD3DRender+0x%lX already hooked by another mod (-> %08lX); chaining", s.rva, other);
        }
        if (!Patch(base, s)) {
            Log("VirtualProtect failed at LeadD3DRender+0x%lX", s.rva);
            return false;
        }
        Log("Hooked LeadD3DRender+0x%lX %s", s.rva, s.what);
    }
    return true;
}

DWORD WINAPI Worker(LPVOID) {
    HMODULE render = nullptr;
    for (int i = 0; i < 60000 && !(render = GetModuleHandleA("LeadD3DRender.dll")); ++i) Sleep(5);
    if (!render) {
        Log("LeadD3DRender.dll never loaded");
        return 0;
    }
    WaitModuleReady(render);  // not while the loader is still relocating it
    if (!InstallHooks(render)) return 0;

    // Live reload: edit the INI while playing and the change applies within half a second.
    bool live = GetPrivateProfileIntA("MAIN", "LiveReload", 1, g_ini) != 0;
    while (live) {
        Sleep(500);
        FILETIME t;
        if (IniTime(&t) && CompareFileTime(&t, &g_iniTime) != 0) {
            g_iniTime = t;
            LoadSettings(true);
        }
    }
    return 0;
}

}  // namespace

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread whenever the INI changes. Returns 1.
// The stubs read g_s on every upload, so this is all it takes (Enable included). The INI time is
// taken first so the LiveReload watcher sees no change and does not reload a second time.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    IniTime(&g_iniTime);
    LoadSettings(false);
    Log("Settings reloaded (Conviction.Sync): Intensity=%.3f Threshold=%.3f Small=%.3f Medium=%.3f Large=%.3f",
        g_s.intensity, g_s.threshold, g_s.small, g_s.medium, g_s.large);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    InitializeCriticalSection(&g_logLock);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionBloom.ini", g_dir);
    if (GetPrivateProfileIntA("MAIN", "Log", 1, g_ini) != 0) {
        g_log = OpenLog(g_dir, "ConvictionBloom");
    }
    Log("ConvictionBloom loaded");
    IniTime(&g_iniTime);
    LoadSettings(true);
    if (HANDLE h = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(h);
    return TRUE;
}
