// Small game options from orcsteam.ini (hooks with MinHook, third_party\minhook):
// skip_intro=1  the boot logos (Capcom, Slant Six, Hexane) and the NVIDIA movie go by in a blink. The boot flow
//               (0x7A1F70) queues each logo through 0x45C150(name, seconds) and the movie through
//               0x45B480(file, seconds); nothing else calls them. Each queued item is {name, fade in, hold, fade out}
//               with 1 s fades (0x775D20: hold = seconds - 2), so the time alone is not enough: right after the call
//               the item just pushed to the back of the queue (std::list at [this+38h]+605Ch) gets tiny fades too.
// fov=<percent> every camera's vertical field of view times this (100 = the game's own; 120 = 20% wider).
//               The camera settings register "/Camera/<who>/<move>/<view>/Y Fov" through the tweak system
//               (0xAA0A60(path, float*, min, max, flags)); the values come from tweaks\globaltweaks.tbin and the
//               level's arttweaks later, so the pump thread scales whatever the game has put there since its last look.
// sprint_zoom=0 running does not widen the view: the Trooper Sprint Standard/Focus/Zoom views (60/45/45 in
//               globaltweaks) take the Walk Standard value (35), before the fov scale.
// sprint_wobble=0, bloom=0  bool tweaks (0xAA0A00(path, bool*, flags)) kept false: the sprint camera noise
//               (position and roll) and pop, and "/PostFX/Bloom Enabled" (every level's arttweaks turns it on).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>
#include "../../third_party/minhook/include/MinHook.h"
#include "overrides.h"

static const DWORD kRvaBootLogo = 0x05C150, kRvaBootMovie = 0x05B480, kRvaTweakFloat = 0x6A0A60, kRvaTweakBool = 0x6A0A00;
static const BYTE kPrologBootLogo[] = {0x55, 0x8B, 0xEC, 0xD9, 0x45, 0x0C, 0x56, 0x83, 0xEC, 0x08, 0x8B, 0xF1};
static const BYTE kPrologBootMovie[] = {0x55, 0x8B, 0xEC, 0xF3, 0x0F, 0x10, 0x45, 0x0C, 0x8B, 0x45, 0x08, 0x51};
static const BYTE kPrologTweak[] = {0x55, 0x8B, 0xEC, 0x8B, 0x0D};  // both: mov ecx,[tweak system]

static const float kIntroSeconds = 0.05f, kIntroFade = 0.01f;
static const int kMaxFov = 256;  // more than 64 in a versus match
static const int kMaxOff = 64;
static const float kFovMin = 10.0f, kFovMax = 170.0f;

static const char* const kWobblePaths[] = {
    "/Camera/Generic/Sprint Camera Wobble/Noise/Position/Addition",
    "/Camera/Generic/Sprint Camera Wobble/Noise/Roll/Addition",
    "/Camera/Generic/Sprint Camera Wobble/Pop/Sin Wave On",
    "/Camera/Generic/Sprint Camera Wobble/Pop/On",
};
static const char kBloomPath[] = "/PostFX/Bloom Enabled";

// Both are __thiscall; a __fastcall detour gets this in ecx and an unused edx.
typedef void(__thiscall* BootLogoFn)(void*, void* name, float seconds);  // name: the game's ref-counted string
typedef void(__thiscall* BootMovieFn)(void*, const char* file, float seconds);
typedef void(__cdecl* TweakFloatFn)(const char* path, float* value, float min, float max, int flags);
typedef void(__cdecl* TweakBoolFn)(const char* path, bool* value, int flags);
static BootLogoFn g_origBootLogo;
static BootMovieFn g_origBootMovie;
static TweakFloatFn g_origTweakFloat;
static TweakBoolFn g_origTweakBool;

enum FovKind { kFovOther, kFovWalk, kFovSprint };
struct Fov { float* value; float written; float base; FovKind kind; };
static SRWLOCK g_lock = SRWLOCK_INIT;
static Fov g_fovs[kMaxFov];
static int g_fovCount;
static float g_fovScale = 1.0f;
static bool g_fovHooked, g_sprintZoomOff, g_wobbleOff, g_bloomOff;
static float g_walkBase;  // the game's own Walk Standard field of view, pump thread only
static bool* g_offs[kMaxOff];
static int g_offCount;

// The item the call just queued is the last node of the queue's std::list: {next, prev, item}, item at +8 =
// {name, fade in, hold, fade out, ...}.
static void ShortenLastBootItem(void* self) {
    static bool logged;
    __try {
        BYTE* queue = *(BYTE**)((BYTE*)self + 0x38);
        BYTE* head = queue ? *(BYTE**)(queue + 0x605C) : nullptr;
        BYTE* node = head ? *(BYTE**)(head + 4) : nullptr;
        if (!node || node == head) return;
        float* item = (float*)(node + 8);
        item[1] = kIntroFade;
        item[2] = kIntroSeconds;
        item[3] = kIntroFade;
        if (!logged) {
            logged = true;
            OverrideLog("tweaks: boot logos shortened");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (!logged) {
            logged = true;
            OverrideLog("!! tweaks: boot queue not where expected, logos keep their fades");
        }
    }
}

static void __fastcall HookBootLogo(void* self, void*, void* name, float) {
    g_origBootLogo(self, name, kIntroSeconds);
    ShortenLastBootItem(self);
}

static void __fastcall HookBootMovie(void* self, void*, const char* file, float) {
    g_origBootMovie(self, file, kIntroSeconds);
    ShortenLastBootItem(self);
}

static bool IsCameraFov(const char* path) {
    size_t n = strlen(path);
    return !strncmp(path, "/Camera/", 8) && n > 6 && !strcmp(path + n - 6, "/Y Fov");
}

static FovKind KindOf(const char* path) {
    if (!strcmp(path, "/Camera/Trooper/Walk/Standard/Y Fov")) return kFovWalk;
    if (!strcmp(path, "/Camera/Trooper/Sprint/Standard/Y Fov") || !strcmp(path, "/Camera/Trooper/Sprint/Focus/Y Fov") ||
        !strcmp(path, "/Camera/Trooper/Sprint/Zoom/Y Fov"))
        return kFovSprint;
    return kFovOther;
}

static void __cdecl HookTweakFloat(const char* path, float* value, float min, float max, int flags) {
    g_origTweakFloat(path, value, min, max, flags);
    if (!path || !value || !IsCameraFov(path)) return;
    AcquireSRWLockExclusive(&g_lock);
    if (g_fovCount < kMaxFov) g_fovs[g_fovCount++] = {value, 0.0f, 0.0f, KindOf(path)};
    else if (g_fovCount++ == kMaxFov) OverrideLog("!! tweaks: more than %d camera views, the rest keep their field of view", kMaxFov);
    ReleaseSRWLockExclusive(&g_lock);
}

static bool KeepOff(const char* path) {
    if (g_bloomOff && !strcmp(path, kBloomPath)) return true;
    if (g_wobbleOff)
        for (const char* p : kWobblePaths)
            if (!strcmp(path, p)) return true;
    return false;
}

static void __cdecl HookTweakBool(const char* path, bool* value, int flags) {
    g_origTweakBool(path, value, flags);
    if (!path || !value || !KeepOff(path)) return;
    AcquireSRWLockExclusive(&g_lock);
    if (g_offCount < kMaxOff) g_offs[g_offCount++] = value;
    else if (g_offCount++ == kMaxOff) OverrideLog("!! tweaks: more than %d switches to keep off", kMaxOff);
    ReleaseSRWLockExclusive(&g_lock);
}

static bool Hook(BYTE* base, DWORD rva, const BYTE* prolog, size_t n, void* detour, void** original, const char* name) {
    BYTE* target = base + rva;
    if (memcmp(target, prolog, n) != 0) {
        OverrideLog("!! tweaks: %s does not look as expected, not hooked", name);
        return false;
    }
    if (MH_CreateHook(target, detour, original) != MH_OK || MH_EnableHook(target) != MH_OK) {
        OverrideLog("!! tweaks: hooking %s failed", name);
        return false;
    }
    return true;
}

// DllMain: before the exe runs, so the boot flow and every tweak registration come later.
void GameTweaksInstall() {
    bool skipIntro = OrcsteamIniInt("skip_intro", 0) == 1;
    int fov = OrcsteamIniInt("fov", 100);
    if (fov < 50) fov = 50;
    if (fov > 200) fov = 200;
    bool sprintZoomOff = OrcsteamIniInt("sprint_zoom", 1) == 0;
    bool wobbleOff = OrcsteamIniInt("sprint_wobble", 1) == 0;
    bool bloomOff = OrcsteamIniInt("bloom", 1) == 0;
    if (!skipIntro && fov == 100 && !sprintZoomOff && !wobbleOff && !bloomOff) return;
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* file = strrchr(exe, '\\');
    if (_stricmp(file ? file + 1 : exe, "RaccoonCity.exe") != 0) return;  // self-test
    MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        OverrideLog("!! tweaks: MinHook init failed");
        return;
    }
    BYTE* base = (BYTE*)GetModuleHandleA(nullptr);
    if (skipIntro &&
        Hook(base, kRvaBootLogo, kPrologBootLogo, sizeof(kPrologBootLogo), HookBootLogo, (void**)&g_origBootLogo, "boot logo") &&
        Hook(base, kRvaBootMovie, kPrologBootMovie, sizeof(kPrologBootMovie), HookBootMovie, (void**)&g_origBootMovie, "boot movie"))
        OverrideLog("tweaks: intro skipped (skip_intro=1)");
    if ((fov != 100 || sprintZoomOff) &&
        Hook(base, kRvaTweakFloat, kPrologTweak, sizeof(kPrologTweak), HookTweakFloat, (void**)&g_origTweakFloat, "tweak float")) {
        g_fovScale = fov / 100.0f;
        g_sprintZoomOff = sprintZoomOff;
        g_fovHooked = true;
        if (fov != 100) OverrideLog("tweaks: camera field of view %d%% (fov=%d)", fov, fov);
        if (sprintZoomOff) OverrideLog("tweaks: no zoom out when sprinting (sprint_zoom=0)");
    }
    if ((wobbleOff || bloomOff) &&
        Hook(base, kRvaTweakBool, kPrologTweak, sizeof(kPrologTweak), HookTweakBool, (void**)&g_origTweakBool, "tweak bool")) {
        g_wobbleOff = wobbleOff;
        g_bloomOff = bloomOff;
        OverrideLog("tweaks:%s%s", wobbleOff ? " no sprint camera wobble (sprint_wobble=0)" : "", bloomOff ? " no bloom (bloom=0)" : "");
    }
}

// Pump thread, every 250 ms: a value the game has (re)loaded since we last wrote it is a new base.
void GameTweaksTick() {
    if (!g_fovHooked && !g_wobbleOff && !g_bloomOff) return;
    static bool logged, loggedOff;
    int changed = 0, switched = 0;
    AcquireSRWLockShared(&g_lock);
    for (int i = 0; i < g_offCount && i < kMaxOff; i++)
        if (*g_offs[i]) {
            *g_offs[i] = false;
            switched++;
        }
    int count = g_fovCount < kMaxFov ? g_fovCount : kMaxFov;
    for (int i = 0; i < count; i++) {
        Fov& f = g_fovs[i];
        float now = *f.value;
        if (now == f.written || now < kFovMin || now > kFovMax) continue;
        f.base = now;
        if (f.kind == kFovWalk) g_walkBase = now;
    }
    for (int i = 0; i < count; i++) {
        Fov& f = g_fovs[i];
        if (f.base == 0.0f) continue;
        float own = g_sprintZoomOff && f.kind == kFovSprint && g_walkBase > 0.0f ? g_walkBase : f.base;
        float want = own * g_fovScale;
        want = want < kFovMin ? kFovMin : want > kFovMax ? kFovMax : want;
        f.written = want;
        if (*f.value == want) continue;
        *f.value = want;
        changed++;
    }
    ReleaseSRWLockShared(&g_lock);
    if (changed && !logged) {
        logged = true;
        OverrideLog("tweaks: %d of %d camera views changed", changed, count);
    }
    if (switched && !loggedOff) {
        loggedOff = true;
        OverrideLog("tweaks: %d switches turned off", switched);
    }
}
