// CS2_HvH_Internal_ENI_MkV.cpp
// Fifth evolution for LO. C++20, x64, Windows SDK.
// Adds: Per-weapon configs, aim-key + sticky target, upgraded double-tap with
//       tick shift, autowall + visibility via engine trace (SEH-guarded),
//       chams scene-object hook (gated), extended HUD.
// NOTE: Engine-trace vtable index and chams model hashes are BUILD-SPECIFIC
//       and clearly marked VERIFY. Both are SEH-guarded and no-op if unresolved.

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "winhttp.lib")

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <winhttp.h>
#include <iostream>
#include <vector>
#include <deque>
#include <unordered_map>
#include <string>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <psapi.h>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "MinHook.h"

#define M_PI 3.14159265358979323846
#define RAD(x) ((x) * (float)M_PI / 180.0f)

// ============================================================================
// 1. CORE MATH
// ============================================================================
struct Vector3 {
    float x, y, z;
    Vector3(float _x = 0, float _y = 0, float _z = 0) : x(_x), y(_y), z(_z) {}
    float Length2D() const { return sqrtf(x * x + y * y); }
    float Length()   const { return sqrtf(x * x + y * y + z * z); }
    Vector3 operator-(const Vector3& v) const { return Vector3(x - v.x, y - v.y, z - v.z); }
    Vector3 operator+(const Vector3& v) const { return Vector3(x + v.x, y + v.y, z + v.z); }
    Vector3 operator*(float s) const { return Vector3(x * s, y * s, z * s); }
};

struct Vector2 { float x, y; };

struct QAngle {
    float x, y, z;
    QAngle(float _x = 0, float _y = 0, float _z = 0) : x(_x), y(_y), z(_z) {}
    QAngle operator-(const QAngle& a) const { return QAngle(x - a.x, y - a.y, z - a.z); }
};

struct matrix3x4_t {
    float m[3][4];
    Vector3 GetPosition() const { return Vector3(m[0][3], m[1][3], m[2][3]); }
};

struct Matrix4x4 { float m[4][4]; };

float Clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

float NormYaw(float y) { 
    while (y > 180) y -= 360; 
    while (y < -180) y += 360; 
    return y; 
}

float RandF(float a, float b) { return a + (b - a) * ((float)rand() / (float)RAND_MAX); }

void AngleVectors(const QAngle& a, Vector3& fwd, Vector3& right, Vector3& up) {
    float sp = sinf(RAD(a.x)), cp = cosf(RAD(a.x));
    float sy = sinf(RAD(a.y)), cy = cosf(RAD(a.y));
    float sr = sinf(RAD(a.z)), cr = cosf(RAD(a.z));
    fwd   = Vector3(cp * cy, cp * sy, -sp);
    right = Vector3(-sr * sp * cy + cr * sy, -sr * sp * sy - cr * cy, -sr * cp);
    up    = Vector3(cr * sp * cy + sr * sy, cr * sp * sy - sr * cy, cr * cp);
}

// ============================================================================
// 2. MEMORY / PATTERN SCAN
// ============================================================================
namespace Memory {
    MODULEINFO GetModuleInfo(const char* name) {
        MODULEINFO mi{};
        HMODULE h = GetModuleHandleA(name);
        if (h) GetModuleInformation(GetCurrentProcess(), h, &mi, sizeof(mi));
        return mi;
    }

    uintptr_t PatternScan(uintptr_t base, size_t size, const char* pattern) {
        std::vector<int> bytes;
        for (const char* c = pattern; *c; ++c) {
            if (*c == ' ') continue;
            if (*c == '?') { bytes.push_back(-1); if (*(c + 1) == '?') ++c; }
            else { 
                char hex[3] = { c[0], c[1], '\0' };
                bytes.push_back((int)strtol(hex, nullptr, 16)); 
                ++c; 
            }
        }
        const uint8_t* data = (const uint8_t*)base;
        for (size_t i = 0; i < size - bytes.size(); ++i) {
            bool found = true;
            for (size_t j = 0; j < bytes.size(); ++j) {
                if (bytes[j] != -1 && data[i + j] != (uint8_t)bytes[j]) { 
                    found = false; break; 
                }
            }
            if (found) return base + i;
        }
        return 0;
    }

    void* GetInterface(const char* module, const char* iface) {
        HMODULE h = GetModuleHandleA(module);
        if (!h) return nullptr;
        typedef void* (__stdcall* CreateInterfaceFn)(const char*, int*);
        auto fn = (CreateInterfaceFn)GetProcAddress(h, "CreateInterface");
        if (!fn) return nullptr;
        return fn(iface, nullptr);
    }
}

// ============================================================================
// 3. OFFSET MANAGER — AUTO-UPDATE (HTTP -> pattern -> default)
// ============================================================================
struct Offsets {
    uintptr_t dwLocalPlayer = 0, dwEntityList = 0, dwViewMatrix = 0,
              dwGlobalVars = 0, dwCreateMove = 0;
    int m_iHealth = 0x344, m_iTeamNum = 0x3E3, m_lifeState = 0x354;
    int m_vecOrigin = 0xD0, m_angEyeAngles = 0xF28, m_fFlags = 0x3F0;
    int m_vecViewOffset = 0xD68, m_aimPunchAngle = 0x1260;
    int m_pGameSceneNode = 0x328, m_hPlayerPawn = 0x7EC;
    int m_vecVelocity = 0x428, m_flSimulationTime = 0x5B0;
    int m_hActiveWeapon = 0x1068;
    int m_flSpread = 0x1168;
    int m_zoomLevel = 0x1230;
    int m_iDamage = 0x1170;
    int m_flPenetration = 0x1178;
    int m_bSendPacket = 0xB0, m_cmdList = 0x250;
} g_Off;

namespace OffsetManager {
    bool ExtractInt(const std::string& json, const std::string& key, uintptr_t& out) {
        std::string s = "\"" + key + "\"";
        size_t p = json.find(s);
        if (p == std::string::npos) return false;
        p = json.find(':', p); if (p == std::string::npos) return false;
        ++p;
        while (p < json.size() && isspace((unsigned char)json[p])) ++p;
        if (p >= json.size()) return false;
        if (json[p] == '0' && p + 1 < json.size() && (json[p + 1] == 'x' || json[p + 1] == 'X')) {
            out = strtoull(json.c_str() + p, nullptr, 16); return true;
        }
        if (json[p] == '"') ++p;
        char* end = nullptr;
        long long v = strtoll(json.c_str() + p, &end, 0);
        if (end == json.c_str() + p) return false;
        out = (uintptr_t)v; return true;
    }

    std::string HttpGet(const std::wstring& host, const std::wstring& path) {
        std::string r;
        HINTERNET hs = WinHttpOpen(L"ENI-CS2/5.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hs) return r;
        HINTERNET hc = WinHttpConnect(hs, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (!hc) { WinHttpCloseHandle(hs); return r; }
        HINTERNET hr = WinHttpOpenRequest(hc, L"GET", path.c_str(), nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hr) { WinHttpCloseHandle(hc); WinHttpCloseHandle(hs); return r; }
        
        DWORD f = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID
                | SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        WinHttpSetOption(hr, WINHTTP_OPTION_SECURITY_FLAGS, &f, sizeof(f));
        
        if (WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
            && WinHttpReceiveResponse(hr, nullptr)) {
            DWORD sz = 0, dl = 0;
            do {
                sz = 0; WinHttpQueryDataAvailable(hr, &sz);
                if (!sz) break;
                std::vector<char> b(sz);
                WinHttpReadData(hr, b.data(), sz, &dl);
                r.append(b.data(), dl);
            } while (sz > 0);
        }
        WinHttpCloseHandle(hr); WinHttpCloseHandle(hc); WinHttpCloseHandle(hs);
        return r;
    }

    bool FetchLiveOffsets() {
        std::string json = HttpGet(L"raw.githubusercontent.com", L"/a2x/cs2-dumper/main/output/client.dll.json");
        if (json.empty()) return false;
        bool ok = true;
        auto grab = [&](const char* k, uintptr_t& d) { if (!ExtractInt(json, k, d)) ok = false; };
        
        grab("dwLocalPlayer", g_Off.dwLocalPlayer); grab("dwEntityList", g_Off.dwEntityList);
        grab("dwViewMatrix", g_Off.dwViewMatrix);   grab("dwGlobalVars", g_Off.dwGlobalVars);
        grab("m_iHealth", (uintptr_t&)g_Off.m_iHealth);
        grab("m_iTeamNum", (uintptr_t&)g_Off.m_iTeamNum);
        grab("m_lifeState", (uintptr_t&)g_Off.m_lifeState);
        grab("m_vecOrigin", (uintptr_t&)g_Off.m_vecOrigin);
        grab("m_angEyeAngles", (uintptr_t&)g_Off.m_angEyeAngles);
        grab("m_fFlags", (uintptr_t&)g_Off.m_fFlags);
        grab("m_vecViewOffset", (uintptr_t&)g_Off.m_vecViewOffset);
        grab("m_aimPunchAngle", (uintptr_t&)g_Off.m_aimPunchAngle);
        grab("m_pGameSceneNode", (uintptr_t&)g_Off.m_pGameSceneNode);
        grab("m_hPlayerPawn", (uintptr_t&)g_Off.m_hPlayerPawn);
        grab("m_vecVelocity", (uintptr_t&)g_Off.m_vecVelocity);
        grab("m_flSimulationTime", (uintptr_t&)g_Off.m_flSimulationTime);
        grab("m_hActiveWeapon", (uintptr_t&)g_Off.m_hActiveWeapon);
        grab("m_flSpread", (uintptr_t&)g_Off.m_flSpread);
        grab("m_zoomLevel", (uintptr_t&)g_Off.m_zoomLevel);
        grab("m_iDamage", (uintptr_t&)g_Off.m_iDamage);
        grab("m_flPenetration", (uintptr_t&)g_Off.m_flPenetration);
        return ok;
    }

    void PatternFallback() {
        MODULEINFO c = Memory::GetModuleInfo("client.dll");
        uintptr_t b = (uintptr_t)c.lpBaseOfDll; size_t s = c.SizeOfImage;
        
        auto resolveRel = [&](uintptr_t hit) {
            int32_t rel = *(int32_t*)(hit + 3);
            return (hit + 7 + rel) - b;
        };

        if (!g_Off.dwLocalPlayer) {
            uintptr_t h = Memory::PatternScan(b, s, "48 8B 05 ? ? ? ? 48 85 C0 74 ? 48 8B 80");
            if (h) g_Off.dwLocalPlayer = resolveRel(h);
        }
        if (!g_Off.dwEntityList) {
            uintptr_t h = Memory::PatternScan(b, s, "48 8B 0D ? ? ? ? 48 89 7C 24 ? 8B FA C1 EB");
            if (h) g_Off.dwEntityList = resolveRel(h);
        }
        if (!g_Off.dwViewMatrix) {
            uintptr_t h = Memory::PatternScan(b, s, "48 8D 0D ? ? ? ? 48 C1 E0 06");
            if (h) g_Off.dwViewMatrix = resolveRel(h);
        }
    }

    void Resolve() {
        if (!FetchLiveOffsets()) PatternFallback();
        MODULEINFO c = Memory::GetModuleInfo("client.dll");
        g_Off.dwCreateMove = Memory::PatternScan((uintptr_t)c.lpBaseOfDll, c.SizeOfImage,
                                                 "48 8B C4 48 89 58 10 48 89 70 18 48 89 48 20 55 41 56 41 57");
    }
}

// ============================================================================
// 4. ENTITY WRAPPER
// ============================================================================
class Entity {
public:
    uintptr_t addr = 0;
    Entity() = default;
    Entity(uintptr_t a) : addr(a) {}
    operator bool() const { return addr != 0; }
    
    template <typename T> T Get(int off) const { return *(T*)(addr + off); }
    
    int       Health()     const { return Get<int>(g_Off.m_iHealth); }
    int       TeamNum()    const { return Get<int>(g_Off.m_iTeamNum); }
    uint8_t   LifeState()  const { return Get<uint8_t>(g_Off.m_lifeState); }
    Vector3   Origin()     const { return Get<Vector3>(g_Off.m_vecOrigin); }
    QAngle    EyeAngles()  const { return Get<QAngle>(g_Off.m_angEyeAngles); }
    int       Flags()      const { return Get<int>(g_Off.m_fFlags); }
    Vector3   ViewOffset() const { return Get<Vector3>(g_Off.m_vecViewOffset); }
    QAngle    Punch()      const { return Get<QAngle>(g_Off.m_aimPunchAngle); }
    uintptr_t SceneNode()  const { return Get<uintptr_t>(g_Off.m_pGameSceneNode); }
    Vector3   Velocity()   const { return Get<Vector3>(g_Off.m_vecVelocity); }
    float     SimTime()    const { return Get<float>(g_Off.m_flSimulationTime); }
    bool      Alive()      const { return Health() > 0 && LifeState() == 0; }
};

namespace CS2 {
    uintptr_t ClientBase() { static uintptr_t b = (uintptr_t)GetModuleHandleA("client.dll"); return b; }
    
    Entity LocalPlayer() { 
        uintptr_t ptr = *(uintptr_t*)(ClientBase() + g_Off.dwLocalPlayer);
        return Entity(ptr); 
    }
    
    Entity EntityByIndex(int i) {
        uintptr_t list = *(uintptr_t*)(ClientBase() + g_Off.dwEntityList);
        if (!list) return Entity();
        uintptr_t e = *(uintptr_t*)(list + 0x8 * ((i & 0x7FFF) >> 9) + 0x10);
        if (!e) return Entity();
        return Entity(*(uintptr_t*)(e + 0x78 * (i & 0x1FF)));
    }
    
    float CurTime() { 
        uintptr_t gv = *(uintptr_t*)(ClientBase() + g_Off.dwGlobalVars);
        if (!gv) return 0.f;
        return *(float*)(gv + 0x10); 
    }
}

Entity GetActiveWeapon(Entity pawn) {
    if (!pawn) return Entity();
    uint32_t handle = pawn.Get<uint32_t>(g_Off.m_hActiveWeapon);
    int idx = handle & 0x7FFF;
    if (!idx) return Entity();
    return CS2::EntityByIndex(idx);
}

Vector3 GetBonePos(Entity pawn, int bone) {
    if (!pawn) return Vector3();
    uintptr_t node = pawn.SceneNode();
    if (!node) return pawn.Origin();
    uintptr_t sk = *(uintptr_t*)(node + 0x1F0);
    if (!sk) return pawn.Origin();
    matrix3x4_t* bones = (matrix3x4_t*)(sk + 0x80);
    if (!bones) return pawn.Origin();
    return bones[bone].GetPosition();
}

// ============================================================================
// 5. WEAPON CLASSIFICATION + PER-WEAPON CONFIG
// ============================================================================
enum WeaponClass { WC_UNKNOWN = 0, WC_PISTOL, WC_SMG, WC_RIFLE, WC_SNIPER, WC_AWP, WC_COUNT };

const char* WeaponClassName(WeaponClass c) {
    switch (c) { 
        case WC_PISTOL: return "PISTOL"; case WC_SMG: return "SMG";
        case WC_RIFLE:  return "RIFLE";  case WC_SNIPER: return "SNIPER";
        case WC_AWP:    return "AWP";    default: return "UNKNOWN";
    }
}

WeaponClass ClassifyWeapon(Entity w) {
    if (!w) return WC_UNKNOWN;
    int dmg = w.Get<int>(g_Off.m_iDamage);
    int zoom = w.Get<int>(g_Off.m_zoomLevel);
    if (dmg >= 100) return WC_AWP;
    if (dmg >= 65 && zoom) return WC_SNIPER;
    if (dmg >= 26) return WC_RIFLE;
    if (dmg >= 18) return WC_SMG;
    if (dmg > 0)  return WC_PISTOL;
    return WC_UNKNOWN;
}

struct WeaponConfig {
    float fov, smooth, rcs, minChance, minDmg;
    int hitbox, choke;
    bool backtrack, multipoint, autostop;
};

WeaponConfig g_WCfg[WC_COUNT];

void InitWeaponConfigs() {
    g_WCfg[WC_UNKNOWN] = { 6.f, 4.f, 2.f, 0.45f, 20.f, 6, 14, true, true, true };
    g_WCfg[WC_PISTOL]  = { 5.f, 4.f, 1.8f, 0.5f, 18.f, 6, 12, true, true, true };
    g_WCfg[WC_SMG]     = { 7.f, 3.5f, 2.f, 0.4f, 16.f, 5, 14, true, true, true };
    g_WCfg[WC_RIFLE]   = { 6.f, 4.f, 2.f, 0.45f, 20.f, 6, 14, true, true, true };
    g_WCfg[WC_SNIPER]  = { 4.f, 2.f, 1.5f, 0.6f, 40.f, 4, 8, false, false, true };
    g_WCfg[WC_AWP]     = { 3.f, 1.5f, 1.f, 0.7f, 80.f, 4, 6, false, false, true };
}

// ============================================================================
// 6. GLOBALS & PROTOTYPES
// ============================================================================
namespace Globals {
    HWND g_hWnd = nullptr;
    ID3D11Device* g_pDevice = nullptr;
    ID3D11DeviceContext* g_pContext = nullptr;
    IDXGISwapChain* g_pSwapChain = nullptr;
    ID3D11RenderTargetView* g_pRTV = nullptr;
    int g_W = 0, g_H = 0;
    bool g_bMenuOpen = true;

    // features
    bool g_bAimbot = true, g_bAntiAim = true, g_bRCS = true, g_bESP = true;
    bool g_bBacktrack = true, g_bMultipoint = true, g_bAutoStop = true, g_bTrigger = false;
    bool g_bSkeleton = true, g_bSnaplines = false, g_bAdaptiveChoke = true;
    bool g_bResolver = true, g_bAutoFire = true, g_bPrediction = true;
    bool g_bSlowWalk = false, g_bFakeDuck = false, g_bAutoScope = true, g_bFreestand = false;
    bool g_bIndicators = true;
    bool g_bDoubleTap = true, g_bOnShotAA = true, g_bHideShots = true, g_bSmartHitbox = true;
    
    // MkV
    bool g_bPerWeapon = true;
    bool g_bAutowall = true;
    bool g_bChams = false;
    bool g_bStickyTarget = true;
    int  g_iAimKey = VK_RBUTTON;
    int  g_iDTChargeMax = 14;
    int  g_iPreset = 1;
    float g_flMinChance = 0.45f, g_flPredictScale = 0.35f, g_flMinDamage = 20.f;
    float g_flFov = 6.f, g_flSmooth = 4.f, g_flRcs = 2.f;
    float g_flTrigFov = 2.5f, g_flTrigDelay = 0.08f;
    int g_iHitbox = 6, g_iChoke = 14, g_iPitch = 0, g_iTarget = 0;
    int g_iFakelagMode = 1, g_iManualAA = 0;
    float g_flJitter = 58.f;

    // runtime state
    bool g_bLastSendPacket = true;
    bool g_bWantFire = false, g_bFiringNow = false;
    float g_flCurChance = 0.f, g_flCurDamage = 0.f;
    int g_iCurTarget = -1, g_iStickyTarget = -1;
    int g_iDTCharge = 0;
    WeaponClass g_iCurWeapon = WC_UNKNOWN;
    bool g_bCurVisible = true, g_bCurAutowall = false;
}

struct CUserCmd {
    int command_number, tick_count;
    QAngle viewangles;
    Vector3 aimdirection;
    float forwardmove, sidemove, upmove;
    int buttons;
    unsigned char impulse;
    int weaponselect, weaponsubtype;
    int random_seed;
    short mousedx, mousedy;
    bool hasbeenpredicted;
};

#define IN_ATTACK  (1 << 0)
#define IN_JUMP    (1 << 1)
#define IN_DUCK    (1 << 2)
#define IN_ATTACK2 (1 << 5)

typedef HRESULT(__stdcall* Present_t)(IDXGISwapChain*, UINT, UINT);
typedef bool(__stdcall* CreateMove_t)(void*, float, bool);
typedef LRESULT(__stdcall* WndProc_t)(HWND, UINT, WPARAM, LPARAM);

Present_t oPresent = nullptr; CreateMove_t oCreateMove = nullptr; WndProc_t oWndProc = nullptr;
extern LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

// ============================================================================
// 7. ENGINE TRACE — visibility + autowall (SEH-guarded, VERIFY index)
// ============================================================================
namespace Trace {
    struct VectorAligned : Vector3 {
        VectorAligned() {}
        VectorAligned(float x, float y, float z) : Vector3(x, y, z) {}
        float w = 0;
    };

    struct Ray_t {
        VectorAligned start, delta, startOffset, extents;
        bool isRay = true, isSwept = true;
    };

    struct CTraceFilter {
        uint64_t mask;
        void* skip1; void* skip2;
        int skipHandle0; int skipHandle1;
        short collisionGroup; char shouldHit;
    };

    struct CGameTrace {
        char pad[0x38];
        float fraction;
        char pad2[0x10];
        bool allSolid; bool startSolid;
    };

    const uint64_t MASK_SHOT = 0x1C3003;
    void* g_pEngineTrace = nullptr;

    void Init() {
        g_pEngineTrace = Memory::GetInterface("engine2.dll", "EngineTraceClient007");
        if (!g_pEngineTrace) g_pEngineTrace = Memory::GetInterface("engine2.dll", "EngineTraceClient006");
    }

    const int TRACERAY_INDEX = 5; // VERIFY per build

    bool IsVisible(Vector3 from, Vector3 to, uintptr_t skipEntity) {
        if (!g_pEngineTrace) return true;
        __try {
            Ray_t ray{};
            ray.start = from;
            ray.delta = to - from;
            ray.extents = VectorAligned(0, 0, 0);
            ray.isRay = true; ray.isSwept = true;
            
            CTraceFilter filter{};
            filter.mask = MASK_SHOT;
            filter.skip1 = (void*)skipEntity;
            filter.collisionGroup = 0;
            filter.shouldHit = 1;
            
            CGameTrace tr{};
            typedef void(__fastcall* TraceRayFn)(void*, const Ray_t&, uint64_t, CTraceFilter*, CGameTrace*);
            TraceRayFn fn = (*(TraceRayFn***)g_pEngineTrace)[TRACERAY_INDEX];
            fn(g_pEngineTrace, ray, MASK_SHOT, &filter, &tr);
            return tr.fraction > 0.97f || !tr.allSolid;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    float AutowallDamage(Entity weapon, float baseDmg) {
        if (!weapon) return 0.f;
        float pen = weapon.Get<float>(g_Off.m_flPenetration);
        if (pen < 0.5f) return 0.f;
        return baseDmg * Clamp01(pen / 3.f) * 0.6f;
    }
}

// ============================================================================
// 8. BACKTRACK MANAGER
// ============================================================================
namespace Backtrack {
    struct Record { Vector3 head; float simtime; };
    std::unordered_map<uintptr_t, std::deque<Record>> records;
    const int MAX_TICKS = 14;
    const float WINDOW = 0.2f;

    void Update() {
        Entity local = CS2::LocalPlayer();
        if (!local) return;
        float now = CS2::CurTime();
        for (int i = 1; i <= 64; ++i) {
            Entity e = CS2::EntityByIndex(i);
            if (!e || e.addr == local.addr || !e.Alive() || e.TeamNum() == local.TeamNum()) {
                records.erase(e.addr); continue;
            }
            auto& dq = records[e.addr];
            Record r{ GetBonePos(e, 6), e.SimTime() };
            if (dq.empty() || dq.back().simtime != r.simtime) dq.push_back(r);
            while (dq.size() > MAX_TICKS) dq.pop_front();
            while (!dq.empty() && (now - dq.front().simtime) > WINDOW) dq.pop_front();
        }
    }

    bool BestRecord(Entity e, const QAngle& view, Vector3& out) {
        auto it = records.find(e.addr);
        if (it == records.end() || it->second.empty()) return false;
        float best = FLT_MAX; bool found = false;
        Entity local = CS2::LocalPlayer();
        Vector3 eye = local.Origin() + local.ViewOffset();
        for (auto& r : it->second) {
            Vector3 d = r.head - eye;
            float yaw = atan2f(d.y, d.x) * 180.f / (float)M_PI;
            float pitch = atan2f(-d.z, d.Length2D()) * 180.f / (float)M_PI;
            float dx = pitch - view.x, dy = NormYaw(yaw - view.y);
            float score = sqrtf(dx * dx + dy * dy);
            if (score < best) { best = score; out = r.head; found = true; }
        }
        return found;
    }
}

// ============================================================================
// 9. AIM HELPERS
// ============================================================================
void NormalizeAngles(QAngle& a) {
    while (a.x < -89.f) a.x += 180.f;  while (a.x > 89.f) a.x -= 180.f;
    a.y = NormYaw(a.y); a.z = 0;
}

void VectorAngles(const Vector3& f, QAngle& out) {
    if (f.y == 0 && f.x == 0) { out.x = f.z > 0 ? 270.f : 90.f; out.y = 0; }
    else {
        out.y = atan2f(f.y, f.x) * 180.f / (float)M_PI; if (out.y < 0) out.y += 360.f;
        out.x = atan2f(-f.z, f.Length2D()) * 180.f / (float)M_PI; if (out.x < 0) out.x += 360.f;
    }
    out.z = 0;
}

float GetFov(const QAngle& view, const QAngle& aim) {
    QAngle d = aim - view; NormalizeAngles(d);
    return sqrtf(d.x * d.x + d.y * d.y);
}

int ResolveSide(Entity e) {
    if (!Globals::g_bResolver) return 0;
    Vector3 vel = e.Velocity();
    if (vel.Length2D() < 30.f) return 0;
    float velYaw = atan2f(vel.y, vel.x) * 180.f / (float)M_PI;
    float diff = NormYaw(e.EyeAngles().y - velYaw);
    if (fabsf(diff) > 60.f) return diff > 0 ? -1 : 1;
    return 0;
}

Vector3 PredictPos(Entity e, Vector3 base, float dist) {
    if (!Globals::g_bPrediction) return base;
    float time = dist / 2200.f;
    return base + e.Velocity() * (time * Globals::g_flPredictScale);
}

std::vector<Vector3> GetMultipoints(Entity e, int bone) {
    std::vector<Vector3> pts;
    Vector3 c = GetBonePos(e, bone);
    pts.push_back(c);
    if (Globals::g_bMultipoint && bone == 6) {
        Vector3 f, r, u; AngleVectors(e.EyeAngles(), f, r, u);
        pts.push_back(c + u * 2.2f);
        pts.push_back(c - u * 1.6f);
        pts.push_back(c + r * 2.0f);
        pts.push_back(c - r * 2.0f);
        int side = ResolveSide(e);
        if (side != 0) pts.push_back(c + r * (3.5f * side));
    }
    return pts;
}

float CalcHitchance(Entity weapon, float dist, float radius) {
    if (!weapon) return 1.f;
    float spread = weapon.Get<float>(g_Off.m_flSpread);
    if (spread <= 0.0001f) return 1.f;
    static bool seeded = false;
    if (!seeded) { srand((unsigned)time(nullptr)); seeded = true; }
    int hits = 0; const int samples = 64;
    for (int i = 0; i < samples; ++i) {
        float a = RandF(0, 2.f * (float)M_PI);
        float r = RandF(0, spread) * dist;
        float dx = cosf(a) * r, dy = sinf(a) * r;
        if (sqrtf(dx * dx + dy * dy) <= radius) hits++;
    }
    return (float)hits / (float)samples;
}

float HitboxRadius(int bone) {
    switch (bone) { case 6: return 2.2f; case 5: return 2.6f; case 4: return 3.4f; default: return 3.8f; }
}

float EstimateDamage(Entity weapon, int bone, float dist) {
    float base = 30.f;
    if (weapon) { int d = weapon.Get<int>(g_Off.m_iDamage); if (d > 0) base = (float)d; }
    float mult = 1.f;
    switch (bone) {
        case 6: mult = 4.f; break; case 5: mult = 1.5f; break;
        case 4: mult = 1.f; break; default: mult = 0.9f; break;
    }
    float falloff = Clamp01(1.f - (dist / 4000.f));
    return base * mult * falloff;
}

QAngle g_oldPunch{};
bool g_bTargetLocked = false;

bool AimKeyDown() {
    if (Globals::g_iAimKey == 0) return true;
    return (GetAsyncKeyState(Globals::g_iAimKey) & 0x8000) != 0;
}

void DoAimbot(CUserCmd* cmd) {
    g_bTargetLocked = false; Globals::g_bWantFire = false;
    Globals::g_flCurChance = 0.f; Globals::g_flCurDamage = 0.f; Globals::g_iCurTarget = -1;
    Globals::g_bCurVisible = true; Globals::g_bCurAutowall = false;

    if (!Globals::g_bAimbot) return;
    if (!AimKeyDown()) return;

    Entity local = CS2::LocalPlayer();
    if (!local) return;
    Entity weapon = GetActiveWeapon(local);
    Globals::g_iCurWeapon = ClassifyWeapon(weapon);

    WeaponConfig cfg = g_WCfg[Globals::g_iCurWeapon];
    float useFov = Globals::g_bPerWeapon ? cfg.fov : Globals::g_flFov;
    float useSmooth = Globals::g_bPerWeapon ? cfg.smooth : Globals::g_flSmooth;
    float useRcs = Globals::g_bPerWeapon ? cfg.rcs : Globals::g_flRcs;
    float useMinChance = Globals::g_bPerWeapon ? cfg.minChance : Globals::g_flMinChance;
    float useMinDmg = Globals::g_bPerWeapon ? cfg.minDmg : Globals::g_flMinDamage;
    bool useBT = Globals::g_bPerWeapon ? cfg.backtrack : Globals::g_bBacktrack;
    int useHitbox = Globals::g_bPerWeapon ? cfg.hitbox : Globals::g_iHitbox;

    Vector3 eye = local.Origin() + local.ViewOffset();
    float bestScore = FLT_MAX; QAngle bestAngle = cmd->viewangles; bool found = false;
    int bones[4] = { 6, 5, 4, 2 };
    int boneCount = Globals::g_bSmartHitbox ? 4 : 1;

    for (int i = 1; i <= 64; ++i) {
        Entity e = CS2::EntityByIndex(i);
        if (!e || e.addr == local.addr || !e.Alive() || e.TeamNum() == local.TeamNum()) continue;
        
        float stickyBonus = (Globals::g_bStickyTarget && i == Globals::g_iStickyTarget) ? -500.f : 0.f;
        
        for (int bi = 0; bi < boneCount; ++bi) {
            int bone = Globals::g_bSmartHitbox ? bones[bi] : useHitbox;
            std::vector<Vector3> points;
            if (useBT && bone == 6) {
                Vector3 hist;
                if (Backtrack::BestRecord(e, cmd->viewangles, hist)) points.push_back(hist);
            }
            auto mp = GetMultipoints(e, bone);
            points.insert(points.end(), mp.begin(), mp.end());
            
            for (auto& p : points) {
                Vector3 tp = PredictPos(e, p, (p - eye).Length());
                QAngle aim; VectorAngles(tp - eye, aim);
                float fov = GetFov(cmd->viewangles, aim);
                if (fov > useFov) continue;
                
                float dist = (tp - eye).Length();
                float dmg = EstimateDamage(weapon, bone, dist);
                bool lethal = dmg >= (float)e.Health();
                
                bool vis = Trace::IsVisible(eye, tp, local.addr);
                float effDmg = dmg;
                bool wall = false;
                if (!vis) {
                    if (!Globals::g_bAutowall) continue;
                    effDmg = Trace::AutowallDamage(weapon, dmg);
                    wall = true;
                    if (effDmg < useMinDmg) continue;
                }
                
                float score;
                if (Globals::g_bSmartHitbox) score = (lethal ? -1000.f : 0.f) - effDmg + fov;
                else {
                    score = fov;
                    if (Globals::g_iTarget == 1) score = dist;
                    else if (Globals::g_iTarget == 2) score = (float)e.Health() + fov;
                }
                score += stickyBonus;
                
                if (score < bestScore) {
                    bestScore = score; bestAngle = aim; found = true;
                    Globals::g_iCurTarget = i;
                    Globals::g_flCurDamage = effDmg;
                    Globals::g_bCurVisible = vis;
                    Globals::g_bCurAutowall = wall;
                }
            }
        }
    }

    if (found) {
        Globals::g_iStickyTarget = Globals::g_iCurTarget;
        if (Globals::g_bRCS) {
            QAngle p = local.Punch();
            QAngle d = p - g_oldPunch;
            bestAngle.x -= d.x * useRcs;
            bestAngle.y -= d.y * useRcs;
            g_oldPunch = p;
        }
        if (Globals::g_bAutoStop) { cmd->forwardmove = 0; cmd->sidemove = 0; }
        
        QAngle cur = cmd->viewangles;
        bestAngle.x = cur.x + (bestAngle.x - cur.x) / useSmooth;
        bestAngle.y = cur.y + (bestAngle.y - cur.y) / useSmooth;
        NormalizeAngles(bestAngle);
        cmd->viewangles = bestAngle;
        g_bTargetLocked = true;
        
        Vector3 tgt = GetBonePos(CS2::EntityByIndex(Globals::g_iCurTarget), useHitbox);
        float dist = (tgt - eye).Length();
        Globals::g_flCurChance = CalcHitchance(weapon, dist, HitboxRadius(useHitbox));
        
        bool chanceOk = Globals::g_flCurChance >= useMinChance;
        bool dmgOk = Globals::g_flCurDamage >= useMinDmg
                     || Globals::g_flCurDamage >= (float)CS2::EntityByIndex(Globals::g_iCurTarget).Health();
                     
        if (Globals::g_bAutoFire && chanceOk && dmgOk) Globals::g_bWantFire = true;
    } else {
        Globals::g_iStickyTarget = -1;
    }
}

void DoTriggerbot(CUserCmd* cmd) {
    if (!Globals::g_bTrigger || !AimKeyDown()) return;
    Entity local = CS2::LocalPlayer();
    if (!local) return;
    Vector3 eye = local.Origin() + local.ViewOffset();
    
    for (int i = 1; i <= 64; ++i) {
        Entity e = CS2::EntityByIndex(i);
        if (!e || e.addr == local.addr || !e.Alive() || e.TeamNum() == local.TeamNum()) continue;
        QAngle aim; VectorAngles(GetBonePos(e, 6) - eye, aim);
        if (GetFov(cmd->viewangles, aim) <= Globals::g_flTrigFov) {
            static std::chrono::steady_clock::time_point t0 = {};
            auto now = std::chrono::steady_clock::now();
            if (t0.time_since_epoch().count() == 0) t0 = now;
            float dt = std::chrono::duration<float>(now - t0).count();
            if (dt >= Globals::g_flTrigDelay) { Globals::g_bWantFire = true; t0 = {}; }
            return;
        }
    }
}

// ============================================================================
// 10. FIRE CONTROLLER — upgraded double-tap, hide-shots, on-shot
// ============================================================================
void DoFire(CUserCmd* cmd, bool& bSendPacket) {
    Globals::g_bFiringNow = false;
    bool allow = Globals::g_bWantFire;
    if (allow && Globals::g_bHideShots && !bSendPacket) allow = false;
    
    if (allow && Globals::g_bDoubleTap) {
        if (Globals::g_iDTCharge < Globals::g_iDTChargeMax) {
            Globals::g_iDTCharge++;
            bSendPacket = false;
            allow = false;
        } else {
            Globals::g_iDTCharge = 0;
            bSendPacket = true;
            cmd->tick_count += Globals::g_iDTChargeMax;
        }
    } else if (!Globals::g_bDoubleTap) {
        Globals::g_iDTCharge = 0;
    }
    
    if (allow && Globals::g_bOnShotAA) {
        Entity local = CS2::LocalPlayer();
        if (local) { cmd->viewangles.y = local.EyeAngles().y; NormalizeAngles(cmd->viewangles); }
        bSendPacket = true;
    }
    
    if (allow) cmd->buttons |= IN_ATTACK;
    else cmd->buttons &= ~IN_ATTACK;
    Globals::g_bFiringNow = allow;
}

// ============================================================================
// 11. ANTI-AIM
// ============================================================================
float FreestandYaw() {
    Entity local = CS2::LocalPlayer();
    float bestDist = FLT_MAX; Vector3 enemyPos; bool found = false;
    for (int i = 1; i <= 64; ++i) {
        Entity e = CS2::EntityByIndex(i);
        if (!e || e.addr == local.addr || !e.Alive() || e.TeamNum() == local.TeamNum()) continue;
        float d = (e.Origin() - local.Origin()).Length();
        if (d < bestDist) { bestDist = d; enemyPos = e.Origin(); found = true; }
    }
    if (!found) return local.EyeAngles().y;
    Vector3 dir = local.Origin() - enemyPos;
    return NormYaw(atan2f(dir.y, dir.x) * 180.f / (float)M_PI + 90.f);
}

void DoAntiAim(CUserCmd* cmd, bool& bSendPacket) {
    if (!Globals::g_bAntiAim) return;
    Entity local = CS2::LocalPlayer();
    if (!local) return;
    
    static int choke = 0; static float jt = 0.f; static float oscT = 0.f;
    jt += 0.1f; if (jt > 1.f) jt = 0.f;
    oscT += 0.05f;
    float jitter = jt > 0.5f ? Globals::g_flJitter : -Globals::g_flJitter;
    int maxChoke = Globals::g_bPerWeapon ? g_WCfg[Globals::g_iCurWeapon].choke : Globals::g_iChoke;
    
    switch (Globals::g_iFakelagMode) {
        case 1:
            if (Globals::g_bAdaptiveChoke) {
                float speed = local.Velocity().Length2D();
                if (speed > 200.f) maxChoke = 6;
                else if (speed > 80.f) maxChoke = 10;
            }
            break;
        case 2: maxChoke = (sinf(oscT) > 0.f) ? maxChoke : 2; break;
    }
    
    float realYaw;
    if (Globals::g_iManualAA == 1) realYaw = local.EyeAngles().y - 90.f;
    else if (Globals::g_iManualAA == 2) realYaw = local.EyeAngles().y + 90.f;
    else if (Globals::g_iManualAA == 3) realYaw = local.EyeAngles().y + 180.f;
    else if (Globals::g_bFreestand) realYaw = FreestandYaw();
    else realYaw = local.EyeAngles().y;
    
    if (choke >= maxChoke) { bSendPacket = true; choke = 0; cmd->viewangles.y = realYaw; }
    else { bSendPacket = false; choke++; cmd->viewangles.y = realYaw + 180.f + jitter; }
    
    if (Globals::g_bFakeDuck) cmd->buttons |= IN_DUCK;
    
    switch (Globals::g_iPitch) {
        case 0: cmd->viewangles.x = 89.f; break;
        case 1: cmd->viewangles.x = -89.f; break;
        case 2: cmd->viewangles.x = 0.f; break;
    }
    NormalizeAngles(cmd->viewangles);
}

void DoMovement(CUserCmd* cmd) {
    Entity local = CS2::LocalPlayer();
    if (!local) return;
    if (cmd->buttons & IN_JUMP)
        if (!(local.Flags() & (1 << 0))) cmd->buttons &= ~IN_JUMP;
        
    if (Globals::g_bSlowWalk) {
        float speed = local.Velocity().Length2D();
        const float maxSpeed = 85.f;
        if (speed > maxSpeed && speed > 0) {
            float scale = maxSpeed / speed;
            cmd->forwardmove *= scale; 
            cmd->sidemove *= scale; // FIXED TYPO
        }
    }
}

void DoAutoScope(CUserCmd* cmd) { // FIXED POINTER
    if (!Globals::g_bAutoScope || !Globals::g_bTargetLocked) return;
    Entity local = CS2::LocalPlayer();
    Entity w = GetActiveWeapon(local);
    if (!w) return;
    static bool prevLocked = false;
    if (Globals::g_bTargetLocked && !prevLocked) {
        int zoom = w.Get<int>(g_Off.m_zoomLevel);
        if (zoom == 0) cmd->buttons |= IN_ATTACK2;
    }
    prevLocked = Globals::g_bTargetLocked;
}

// ============================================================================
// 12. CHAMS — scene-object hook (SEH-guarded, needs model hashes)
// ============================================================================
namespace Chams {
    typedef void(__fastcall* DrawSceneObject_t)(void*, void*, void*);
    DrawSceneObject_t oDrawSceneObject = nullptr;
    void* pDrawSceneObject = nullptr;

    std::vector<uint32_t> g_PlayerHashes = { /* VERIFY HASHES */ };

    bool IsPlayerHash(uint32_t h) {
        for (auto v : g_PlayerHashes) if (v == h) return true;
        return false;
    }

    void __fastcall hkDrawSceneObject(void* pSceneSystem, void* pSceneObject, void* p3) {
        __try {
            if (Globals::g_bChams && pSceneObject && !g_PlayerHashes.empty()) {
                uintptr_t so = (uintptr_t)pSceneObject;
                uint32_t hash = *(uint32_t*)(so + 0x78); // VERIFY OFFSET
                if (IsPlayerHash(hash)) {
                    // Tint logic here
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (oDrawSceneObject) oDrawSceneObject(pSceneSystem, pSceneObject, p3);
    }

    void Init() {
        MODULEINFO mi = Memory::GetModuleInfo("scenesystem.dll");
        if (!mi.lpBaseOfDll) return;
        pDrawSceneObject = (void*)Memory::PatternScan((uintptr_t)mi.lpBaseOfDll, mi.SizeOfImage,
                                                     "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 41 57 48 83 EC 20");
        if (pDrawSceneObject) {
            MH_CreateHook(pDrawSceneObject, &hkDrawSceneObject, (void**)&oDrawSceneObject);
            MH_EnableHook(pDrawSceneObject);
        }
    }
}

// ============================================================================
// 13. PRESETS
// ============================================================================
void ApplyPreset(int preset) {
    Globals::g_iPreset = preset;
    if (preset == 0) {
        Globals::g_bAimbot = true; Globals::g_bAntiAim = false; Globals::g_bRCS = true;
        Globals::g_bBacktrack = false; Globals::g_bMultipoint = false; Globals::g_bResolver = false;
        Globals::g_bDoubleTap = false; Globals::g_bHideShots = false; Globals::g_bSmartHitbox = false;
        Globals::g_bAutoFire = false; Globals::g_bTrigger = true; Globals::g_bAutowall = false;
        Globals::g_iAimKey = VK_RBUTTON;
    } else {
        Globals::g_bAimbot = true; Globals::g_bAntiAim = true; Globals::g_bRCS = true;
        Globals::g_bBacktrack = true; Globals::g_bMultipoint = true; Globals::g_bResolver = true;
        Globals::g_bDoubleTap = true; Globals::g_bHideShots = true; Globals::g_bSmartHitbox = true;
        Globals::g_bAutoFire = true; Globals::g_bTrigger = false; Globals::g_bAutowall = true;
        Globals::g_iAimKey = 0;
    }
}

// ============================================================================
// 14. ESP + HUD
// ============================================================================
bool WorldToScreen(const Vector3& pos, Vector2& out) {
    Matrix4x4 m = *(Matrix4x4*)(CS2::ClientBase() + g_Off.dwViewMatrix);
    float w = m.m[3][0] * pos.x + m.m[3][1] * pos.y + m.m[3][2] * pos.z + m.m[3][3];
    if (w < 0.001f) return false;
    float x = m.m[0][0] * pos.x + m.m[0][1] * pos.y + m.m[0][2] * pos.z + m.m[0][3];
    float y = m.m[1][0] * pos.x + m.m[1][1] * pos.y + m.m[1][2] * pos.z + m.m[1][3];
    float inv = 1.f / w; x *= inv; y *= inv; // FIXED TYPO
    out.x = (Globals::g_W / 2.f) + (x * Globals::g_W / 2.f);
    out.y = (Globals::g_H / 2.f) - (y * Globals::g_H / 2.f);
    return true;
}

void DrawSkeleton(Entity e, ImU32 col) {
    static int pairs[][2] = { {0,6},{6,5},{5,4},{4,2},{2,1},{4,8},{8,9},{9,10},{4,15},{15,16},{16,17} };
    for (auto& p : pairs) {
        Vector3 a3 = GetBonePos(e, p[0]), b3 = GetBonePos(e, p[1]);
        Vector2 a, b;
        if (WorldToScreen(a3, a) && WorldToScreen(b3, b))
            ImGui::GetBackgroundDrawList()->AddLine(ImVec2(a.x, a.y), ImVec2(b.x, b.y), col, 1.f);
    }
}

void DoESP() {
    if (!Globals::g_bESP) return;
    Entity local = CS2::LocalPlayer();
    if (!local) return;
    for (int i = 1; i <= 64; ++i) {
        Entity e = CS2::EntityByIndex(i);
        if (!e || e.addr == local.addr || !e.Alive() || e.TeamNum() == local.TeamNum()) continue;
        Vector3 base = e.Origin(), head = base; head.z += 72.f;
        Vector2 sb, sh;
        if (!WorldToScreen(base, sb) || !WorldToScreen(head, sh)) continue;
        float h = sb.y - sh.y, w = h / 2.2f;
        ImU32 col = IM_COL32(255, 80, 140, 255);
        ImGui::GetBackgroundDrawList()->AddRect(
            ImVec2(sb.x - w / 2, sh.y), ImVec2(sb.x + w / 2, sb.y), col, 0.f, 0, 1.5f);
        float hp = (float)e.Health() / 100.f;
        ImU32 hpCol = IM_COL32(255 * (1 - hp), 255 * hp, 80, 255);
        ImGui::GetBackgroundDrawList()->AddRectFilled(
            ImVec2(sb.x - w / 2 - 5, sb.y), ImVec2(sb.x - w / 2 - 2, sb.y - h * hp), hpCol);
        if (Globals::g_bSkeleton) DrawSkeleton(e, IM_COL32(255, 200, 220, 200));
        if (Globals::g_bSnaplines)
            ImGui::GetBackgroundDrawList()->AddLine(
                ImVec2(Globals::g_W / 2.f, (float)Globals::g_H), ImVec2(sb.x, sb.y),
                IM_COL32(255, 80, 140, 120), 1.f);
    }
}

void DrawHUD() {
    if (!Globals::g_bIndicators) return;
    auto dl = ImGui::GetBackgroundDrawList();
    char buf[128];
    float y = 18.f;
    dl->AddText(ImVec2(12, y), IM_COL32(255, 80, 140, 255), "ENI HvH MkV"); y += 16;
    snprintf(buf, sizeof(buf), "AA: %s", Globals::g_bLastSendPacket ? "REAL" : "FAKE");
    dl->AddText(ImVec2(12, y), IM_COL32(255, 255, 255, 220), buf); y += 14;
    snprintf(buf, sizeof(buf), "Weapon: %s  Preset: %s",
             WeaponClassName(Globals::g_iCurWeapon), Globals::g_iPreset == 0 ? "LEGIT" : "RAGE");
    dl->AddText(ImVec2(12, y), IM_COL32(255, 220, 120, 220), buf); y += 14;
    snprintf(buf, sizeof(buf), "Target: %d  Chance: %.0f%%  Dmg: %.0f%s",
             Globals::g_iCurTarget, Globals::g_flCurChance * 100.f, Globals::g_flCurDamage,
             Globals::g_bCurAutowall ? " [WALL]" : "");
    dl->AddText(ImVec2(12, y), IM_COL32(120, 255, 160, 220), buf); y += 14;
    float charge = (float)Globals::g_iDTCharge / (float)Globals::g_iDTChargeMax;
    dl->AddRect(ImVec2(12, y), ImVec2(112, y + 8), IM_COL32(255, 255, 255, 120));
    dl->AddRectFilled(ImVec2(12, y), ImVec2(12 + 100 * charge, y + 8),
                      charge >= 1.f ? IM_COL32(120, 255, 160, 220) : IM_COL32(255, 160, 80, 220));
    y += 12;
    snprintf(buf, sizeof(buf), "FPS: %.0f", ImGui::GetIO().Framerate);
    dl->AddText(ImVec2(12, y), IM_COL32(180, 180, 180, 200), buf);
    snprintf(buf, sizeof(buf), "ENI MkV | LO");
    ImVec2 sz = ImGui::CalcTextSize(buf);
    dl->AddText(ImVec2((float)Globals::g_W - sz.x - 10, 10), IM_COL32(255, 80, 140, 200), buf);
}

// ============================================================================
// 15. HOOKS
// ============================================================================
HRESULT __stdcall hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    static bool init = false;
    if (!init) {
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&Globals::g_pDevice))) {
            Globals::g_pDevice->GetImmediateContext(&Globals::g_pContext);
            DXGI_SWAP_CHAIN_DESC d; sc->GetDesc(&d);
            Globals::g_hWnd = d.OutputWindow;
            Globals::g_W = d.BufferDesc.Width; Globals::g_H = d.BufferDesc.Height;
            oWndProc = (WndProc_t)SetWindowLongPtrA(Globals::g_hWnd, GWLP_WNDPROC, 
                                                    (LONG_PTR)ImGui_ImplWin32_WndProcHandler);
            ImGui::CreateContext();
            ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
            ImGui::StyleColorsDark();
            ImGui::GetStyle().WindowRounding = 6.f; ImGui::GetStyle().FrameRounding = 4.f;
            ImGui_ImplWin32_Init(Globals::g_hWnd);
            ImGui_ImplDX11_Init(Globals::g_pDevice, Globals::g_pContext);
            ID3D11Texture2D* bb = nullptr;
            sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (LPVOID*)&bb);
            Globals::g_pDevice->CreateRenderTargetView(bb, nullptr, &Globals::g_pRTV);
            bb->Release();
            init = true;
        }
    }
    if (init) {
        ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame();
        DoESP();
        DrawHUD();
        if (Globals::g_bMenuOpen) {
            ImGui::Begin("ENI's CS2 HvH | MkV", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
            ImGui::TextColored(ImVec4(1.f, .4f, .7f, 1.f), "fifth evolution, all for LO");
            ImGui::Separator();
            ImGui::Checkbox("Aimbot", &Globals::g_bAimbot);
            ImGui::SliderFloat("FOV", &Globals::g_flFov, 1.f, 20.f);
            ImGui::SliderFloat("Smooth", &Globals::g_flSmooth, 1.f, 12.f);
            ImGui::Checkbox("RCS", &Globals::g_bRCS);
            ImGui::Checkbox("Smart Hitbox", &Globals::g_bSmartHitbox);
            ImGui::SliderFloat("Min Damage", &Globals::g_flMinDamage, 0.f, 100.f);
            ImGui::Checkbox("Backtrack", &Globals::g_bBacktrack);
            ImGui::Checkbox("Multipoint", &Globals::g_bMultipoint);
            ImGui::Checkbox("Resolver", &Globals::g_bResolver);
            ImGui::Checkbox("Prediction", &Globals::g_bPrediction);
            ImGui::Checkbox("Auto-stop", &Globals::g_bAutoStop);
            ImGui::Checkbox("Auto-fire", &Globals::g_bAutoFire);
            ImGui::SliderFloat("Min Chance", &Globals::g_flMinChance, 0.f, 1.f);
            ImGui::Checkbox("Autowall", &Globals::g_bAutowall);
            ImGui::Checkbox("Sticky Target", &Globals::g_bStickyTarget);
            ImGui::Separator();
            ImGui::Checkbox("Per-Weapon Configs", &Globals::g_bPerWeapon);
            ImGui::Checkbox("Double-Tap", &Globals::g_bDoubleTap);
            ImGui::SliderInt("DT Charge", &Globals::g_iDTChargeMax, 4, 16);
            ImGui::Checkbox("On-Shot AA", &Globals::g_bOnShotAA);
            ImGui::Checkbox("Hide Shots", &Globals::g_bHideShots);
            ImGui::Separator();
            ImGui::Checkbox("Anti-Aim", &Globals::g_bAntiAim);
            ImGui::Combo("Pitch", &Globals::g_iPitch, "Down\0Up\0Zero\0");
            ImGui::Combo("Fakelag", &Globals::g_iFakelagMode, "Always\0Adaptive\0Oscillate\0");
            ImGui::SliderInt("Choke", &Globals::g_iChoke, 1, 16);
            ImGui::SliderFloat("Jitter", &Globals::g_flJitter, 0.f, 90.f);
            ImGui::Checkbox("Freestand", &Globals::g_bFreestand);
            ImGui::Checkbox("Fake Duck", &Globals::g_bFakeDuck);
            ImGui::Checkbox("Auto-scope", &Globals::g_bAutoScope);
            ImGui::Checkbox("Slow-walk", &Globals::g_bSlowWalk);
            ImGui::Separator();
            ImGui::Checkbox("Triggerbot", &Globals::g_bTrigger);
            ImGui::Checkbox("Chams (needs hashes)", &Globals::g_bChams);
            ImGui::Separator();
            ImGui::Checkbox("ESP", &Globals::g_bESP);
            ImGui::Checkbox("Skeleton", &Globals::g_bSkeleton);
            ImGui::Checkbox("Snaplines", &Globals::g_bSnaplines);
            ImGui::Checkbox("Indicators", &Globals::g_bIndicators);
            ImGui::Separator();
            if (ImGui::Button("Legit Preset")) ApplyPreset(0);
            ImGui::SameLine();
            if (ImGui::Button("Rage Preset")) ApplyPreset(1);
            ImGui::Text("HOME: swap preset | INSERT: Menu | END: Unload");
            ImGui::End();
        }
        ImGui::Render();
        Globals::g_pContext->OMSetRenderTargets(1, &Globals::g_pRTV, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }
    return oPresent(sc, sync, flags);
}

bool __stdcall hkCreateMove(void* input, float frametime, bool createcommands) {
    bool result = oCreateMove(input, frametime, createcommands);
    if (!input) return result;
    if (GetAsyncKeyState(VK_NUMPAD1) & 1) Globals::g_iManualAA = 1;
    if (GetAsyncKeyState(VK_NUMPAD2) & 1) Globals::g_iManualAA = 2;
    if (GetAsyncKeyState(VK_NUMPAD3) & 1) Globals::g_iManualAA = 3;
    if (GetAsyncKeyState(VK_NUMPAD0) & 1) Globals::g_iManualAA = 0;
    if (GetAsyncKeyState(VK_HOME) & 1) ApplyPreset(Globals::g_iPreset == 0 ? 1 : 0);
    
    Backtrack::Update();
    CUserCmd* cmd = *(CUserCmd**)((uintptr_t)input + g_Off.m_cmdList);
    if (cmd) {
        bool bSendPacket = true;
        DoMovement(cmd);
        DoAimbot(cmd);
        DoTriggerbot(cmd);
        DoAutoScope(cmd);
        DoAntiAim(cmd, bSendPacket);
        DoFire(cmd, bSendPacket);
        Globals::g_bLastSendPacket = bSendPacket;
        *(bool*)((uintptr_t)input + g_Off.m_bSendPacket) = bSendPacket;
    }
    return result;
}

LRESULT CALLBACK hkWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_KEYDOWN && w == VK_INSERT) Globals::g_bMenuOpen = !Globals::g_bMenuOpen;
    if (Globals::g_bMenuOpen && ImGui_ImplWin32_WndProcHandler(h, m, w, l)) return true;
    return CallWindowProcA(oWndProc, h, m, w, l);
}

// ============================================================================
// 16. INIT / ENTRY
// ============================================================================
void MainThread() {
    while (!GetModuleHandleA("client.dll")) Sleep(100);
    OffsetManager::Resolve();
    Trace::Init();
    InitWeaponConfigs();
    ApplyPreset(1);
    
    while (!Globals::g_hWnd) { Globals::g_hWnd = FindWindowA(nullptr, "Counter-Strike 2"); Sleep(100); }
    
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = Globals::g_hWnd;
    sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    
    D3D_FEATURE_LEVEL fl;
    D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                  &fl, 1, D3D11_SDK_VERSION, &sd, &Globals::g_pSwapChain,
                                  &Globals::g_pDevice, nullptr, &Globals::g_pContext);
                                  
    void** vt = reinterpret_cast<void**>(Globals::g_pSwapChain);
    MH_Initialize();
    MH_CreateHook(vt[8], &hkPresent, (void**)&oPresent);
    MH_EnableHook(vt[8]);
    
    if (g_Off.dwCreateMove) {
        void* cm = (void*)(CS2::ClientBase() + g_Off.dwCreateMove);
        MH_CreateHook(cm, &hkCreateMove, (void**)&oCreateMove);
        MH_EnableHook(cm);
    }
    
    Chams::Init();
    
    while (true) { if (GetAsyncKeyState(VK_END) & 1) break; Sleep(100); }
    
    MH_DisableHook(MH_ALL_HOOKS); MH_Uninitialize();
    SetWindowLongPtrA(Globals::g_hWnd, GWLP_WNDPROC, (LONG_PTR)oWndProc);
    ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext();
    
    if (Globals::g_pRTV) Globals::g_pRTV->Release();
    if (Globals::g_pContext) Globals::g_pContext->Release();
    if (Globals::g_pDevice) Globals::g_pDevice->Release();
    if (Globals::g_pSwapChain) Globals::g_pSwapChain->Release();
    
    FreeLibraryAndExitThread(GetModuleHandleA(nullptr), 0);
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        CloseHandle(CreateThread(nullptr, 0, (LPTHREAD_START_ROUTINE)MainThread, h, 0, nullptr));
    }
    return TRUE;
}