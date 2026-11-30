// grenade_helper.cpp - standalone CS2 crosshair-ray / grenade-throw solver.
//
// P : cast a ray from the local player's eye along the view direction and keep
//     the world position it hits (the "cast_ray" point).
// O : take that point as the target and brute-force the throw angles (yaw,
//     pitch) so that the game's own grenade-trajectory prediction
//     (sv_grenade_trajectory_prac_pipreview) lands inside a sphere of
//     --radius units around it.
//
// Every call into the game process is a plain CreateRemoteThread.  A 0x1000
// RWX page inside cs2.exe holds a ~90-byte x64 thunk; the thread argument is a
// parameter block { fn, a1..a9, ret, xmm0 }.  Nothing is injected beyond that
// page, no APC, no driver, no handle games.
//
// Build: build.bat  (cl /O2, console subsystem)

#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>
#include <exception>

// The schema / module offsets come straight from the cs2-dumper headers in
// output/ instead of being copied into this file.  If a game update moves a
// field, re-dump and the compiler picks up the new value automatically.
#include "output/client_dll.hpp"
#include "output/server_dll.hpp"
#include "output/offsets.hpp"

namespace dumpc = cs2_dumper::schemas::client_dll;
namespace dumpo = cs2_dumper::offsets::client_dll;

// Everything the tool prints also goes to grenade_helper.log.  The console is
// useless once the process is gone (a double-clicked window closes with it), and
// "it quit by itself" is exactly the case where the last lines matter.
static FILE* g_log = nullptr;
static int Logf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vfprintf(stdout, fmt, ap);
    va_end(ap);
    if (g_log)
    {
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fflush(g_log);
    }
    return n;
}
#define printf Logf

// ---------------------------------------------------------------------------
// client.dll facts (md5 fe19deefe49e737e24281028a850fce3, base 0x180000000)
// ---------------------------------------------------------------------------
namespace coff          // RVAs inside client.dll
{
    constexpr uint64_t dwEntityList      = (uint64_t)dumpo::dwEntityList;
    constexpr uint64_t dwLocalPlayerPawn = (uint64_t)dumpo::dwLocalPlayerPawn;

    constexpr uint64_t fnAngleVectors    = 0x1741CF0;  // void(float* angles, float* fwd)
    constexpr uint64_t fnThrowCalc       = 0x07C5CE0;  // origin/velocity of a throw
constexpr uint64_t fnThrowParams     = 0x08CD610;  // eye / pawn center / velocity the throw uses
    constexpr uint64_t fnGrenadeSim      = 0x10CC840;  // tracer(tracer, origin*, vel*)
    constexpr uint64_t fnGetTracer       = 0x10CBA90;  // tracer(int type, int unused)
    constexpr uint64_t vtGrenadeTracer   = 0x1D0BB98;  // ??_7CGrenadeTracer@@6B@
    constexpr uint64_t offWorld          = 0x2221B10;  // off_182221B10 (physics query; not in the dump)
    // sub_1810CC840 tail:  test rax,rax / jz .hud  (5 bytes) -> replace with a jmp
    // straight to the epilogue, skipping the HUD update (sub_180C93A40) and the
    // landing-marker draw (sub_1810D2210).  Both touch UI/render state and are
    // not safe to run from a foreign thread.
    constexpr uint64_t simTailSkip       = 0x10CCC2F;
    constexpr uint64_t offPipreview      = 0x24C0138;  // qword -> cached convar value (+88); not in the dump
    constexpr uint64_t offCollisionMode  = 0x24C0148;  // qword -> grenade collision-mode convar (+88); not in the dump
    // sub_1810D9450 = the per-frame cl_sim callback that owns the preview: it
    // creates/reuses the tracer and runs the same sim on the game thread.
    constexpr uint64_t fnSimCallback     = 0x10D9450;
    // sub_1807DF300 = the per-frame preview update the weapon think calls while a
    // grenade is out.  This - not the console command above - is what actually
    // runs every frame, so it is the hijack site that matters.  Both callers
    // (sub_1807D5C60 @0x1807D5E14, sub_1807D5F30 @0x1807D60F1) ignore the return
    // value, so the atomic 0xC3 park used during publication is harmless.
    constexpr uint64_t fnPreviewUpdate   = 0x7DF300;
    constexpr uint64_t fnGetAbsOrigin    = 0x219560;   // V3* CBaseEntity::GetAbsOrigin()
}

// ---------------------------------------------------------------------------
// server.dll implementations behind the console commands.  The public command
// callbacks (cast_ray 0xD169B0 / setang 0xCDF7E0) sit behind engine2's
// sv_cheats gate.  The implementations below do not: cast_ray never checks it,
// and setang's argc<5 path calls a plain view-angle setter.
// ---------------------------------------------------------------------------
namespace srv
{
    constexpr uint64_t fnCastRay   = 0xD169B0;  // server cast_ray callback body
    constexpr uint64_t fnSetAng    = 0xD0A050;  // setang argc<5 path: (pawn, QAngle*)
    constexpr uint64_t fnCtxPawn   = 0xCB4510;  // (CCommandContext*) -> server player pawn
    constexpr uint64_t m_hController    = (uint64_t)dumpc::C_BasePlayerPawn::m_hController;
    constexpr uint64_t m_CommandContext = (uint64_t)dumpc::CBasePlayerController::m_CommandContext;
    constexpr uint64_t m_CommandContextSlot = 0x04; // player slot dword inside C_CommandContext (not in the dump)
}

namespace soff          // schema offsets, taken from output/*.hpp
{
    // C_BaseEntity
    constexpr uint64_t m_pGameSceneNode        = (uint64_t)dumpc::C_BaseEntity::m_pGameSceneNode;
    constexpr uint64_t m_vecAbsVelocity        = (uint64_t)dumpc::C_BaseEntity::m_vecAbsVelocity;
    constexpr uint64_t m_iHealth               = (uint64_t)dumpc::C_BaseEntity::m_iHealth;
    constexpr uint64_t m_lifeState             = (uint64_t)dumpc::C_BaseEntity::m_lifeState;
    constexpr uint64_t m_MoveCollide           = (uint64_t)dumpc::C_BaseEntity::m_MoveCollide;
    constexpr uint64_t m_MoveType              = (uint64_t)dumpc::C_BaseEntity::m_MoveType;
    constexpr uint64_t m_flFriction            = (uint64_t)dumpc::C_BaseEntity::m_flFriction;
    constexpr uint64_t m_flElasticity          = (uint64_t)dumpc::C_BaseEntity::m_flElasticity;
    constexpr uint64_t m_flGravityScale        = (uint64_t)dumpc::C_BaseEntity::m_flGravityScale;
    // the dump calls this m_flActualGravityScale; the engine code reads it as
    // the tracer's live gravity multiplier.
    constexpr uint64_t m_flGravity             = (uint64_t)dumpc::C_BaseEntity::m_flActualGravityScale;

    // CGameSceneNode
    constexpr uint64_t m_vecAbsOrigin          = (uint64_t)dumpc::CGameSceneNode::m_vecAbsOrigin;

    // C_BaseModelEntity
    constexpr uint64_t m_vecViewOffset         = (uint64_t)dumpc::C_BaseModelEntity::m_vecViewOffset;

    // C_CSPlayerPawn
    constexpr uint64_t m_angEyeAngles          = (uint64_t)dumpc::C_CSPlayerPawn::m_angEyeAngles;
    constexpr uint64_t m_grenadeParameterStashTime       = (uint64_t)dumpc::C_CSPlayerPawn::m_grenadeParameterStashTime;
    constexpr uint64_t m_bGrenadeParametersStashed       = (uint64_t)dumpc::C_CSPlayerPawn::m_bGrenadeParametersStashed;
    constexpr uint64_t m_vecStashedGrenadeThrowPosition  = (uint64_t)dumpc::C_CSPlayerPawn::m_vecStashedGrenadeThrowPosition;
    constexpr uint64_t m_vecStashedGrenadeThrowPawnCenter= (uint64_t)dumpc::C_CSPlayerPawn::m_vecStashedGrenadeThrowPawnCenter;
    constexpr uint64_t m_vecStashedVelocity              = (uint64_t)dumpc::C_CSPlayerPawn::m_vecStashedVelocity;

    // C_BasePlayerPawn / CPlayer_WeaponServices
    constexpr uint64_t m_pWeaponServices       = (uint64_t)dumpc::C_BasePlayerPawn::m_pWeaponServices;
    constexpr uint64_t m_hActiveWeapon         = (uint64_t)dumpc::CPlayer_WeaponServices::m_hActiveWeapon;

    // C_EconEntity -> C_AttributeContainer -> C_EconItemView
    constexpr uint64_t m_AttributeManager      = (uint64_t)dumpc::C_EconEntity::m_AttributeManager;
    constexpr uint64_t m_Item                  = (uint64_t)dumpc::C_AttributeContainer::m_Item;
    constexpr uint64_t m_iItemDefinitionIndex  = (uint64_t)dumpc::C_EconItemView::m_iItemDefinitionIndex;

    // C_BaseCSGrenade
    constexpr uint64_t m_flThrowStrength       = (uint64_t)dumpc::C_BaseCSGrenade::m_flThrowStrength;
    constexpr uint64_t m_bIsHeldByPlayer       = (uint64_t)dumpc::C_BaseCSGrenade::m_bIsHeldByPlayer;

    // not present in output/*.hpp: internal CGrenadeTracer fuse-type int.
    // Only the --simtest / --arcmatch diagnostics touch it; normal P/O/I do not.
    constexpr uint64_t m_TracerFuseType        = 0x10B4;   // CGrenadeTracer::m_iType
}

// CGameTrace is a native engine struct, not a schema class, so these field
// offsets are not in output/*.hpp either.
namespace trace
{
    constexpr uint64_t m_vecEndPos    = 0x84;
    constexpr uint64_t m_flFraction   = 0xAC;
    constexpr uint64_t m_bStartSolid  = 0xBB;
}

// ---------------------------------------------------------------------------
// remote scratch page layout
// ---------------------------------------------------------------------------
enum : uint32_t
{
    SC_THUNK  = 0x000,   // ~0x60 bytes of code
    SC_BLOCK  = 0x100,   // parameter block: fn, a1..a9, ret, xmm0
    SC_ANGLES = 0x200,   // V3  (throw angles, rewritten in place by the game)
    SC_ORIGIN = 0x210,   // V3  (eye / throw origin, rewritten in place)
    SC_PVEL   = 0x220,   // V3  (player velocity)
    SC_OUTO   = 0x230,   // V3  (traced throw origin)
    SC_OUTV   = 0x240,   // V3  (throw velocity)
    SC_START  = 0x250,   // V3
    SC_T_ANGLES = 0x600,  // V3  sub_1808CD610 out: view angles
    SC_T_EYE    = 0x610,  // V3  sub_1808CD610 out: eye / throw position
    SC_T_START  = 0x620,  // V3  sub_1808CD610 out: pawn center (trace start)
    SC_T_VEL    = 0x630,  // V3  sub_1808CD610 out: velocity for the 1.25x inherit
    SC_END    = 0x260,   // V3
    SC_FWD    = 0x270,   // V3
    SC_FILTER = 0x300,   // 0x200-byte CTraceFilter + its collision params sub-object
    SC_TRACE  = 0x500,   // 0x100-byte CGameTrace result
    SC_JOB    = 0x1000,   // job queue the game thread walks (header + 63 x 0x80)
    SC_CAND   = 0x3000,   // 32 candidate slots, 0x50 bytes each
    SC_BLOB   = 0x3C00,   // the blob the hijacked preview callback jumps into
    SC_CMDSTR = 0x700,   // command string handed to AddText
    SC_SRVCTX = 0x800,   // fake CCommandContext (player slot at +4)
    SC_QANGLE = 0x820,   // QAngle handed to the server setang setter
    SC_STACK      = 0x8000,   // private stack for the server cast_ray capture
    SC_STACKSTUB  = 0xF000,   // the little stack-switch trampoline
    SC_PAGESZ = 0x10000
};

static const uint8_t kThunk[] =
{
    0x55,                               // push rbp
    0x48, 0x89, 0xE5,                   // mov  rbp, rsp
    0x48, 0x83, 0xEC, 0x50,             // sub  rsp, 0x50
    0x49, 0x89, 0xCB,                   // mov  r11, rcx            ; block
    0x49, 0x8B, 0x03,                   // mov  rax, [r11]          ; fn
    0x49, 0x8B, 0x4B, 0x08,             // mov  rcx, [r11+0x08]
    0x49, 0x8B, 0x53, 0x10,             // mov  rdx, [r11+0x10]
    0x4D, 0x8B, 0x43, 0x18,             // mov  r8,  [r11+0x18]
    0x4D, 0x8B, 0x4B, 0x20,             // mov  r9,  [r11+0x20]
    0x4D, 0x8B, 0x53, 0x28,             // mov  r10, [r11+0x28]
    0x4C, 0x89, 0x54, 0x24, 0x20,       // mov  [rsp+0x20], r10
    0x4D, 0x8B, 0x53, 0x30,             // mov  r10, [r11+0x30]
    0x4C, 0x89, 0x54, 0x24, 0x28,       // mov  [rsp+0x28], r10
    0x4D, 0x8B, 0x53, 0x38,             // mov  r10, [r11+0x38]
    0x4C, 0x89, 0x54, 0x24, 0x30,       // mov  [rsp+0x30], r10
    0x4D, 0x8B, 0x53, 0x40,             // mov  r10, [r11+0x40]
    0x4C, 0x89, 0x54, 0x24, 0x38,       // mov  [rsp+0x38], r10
    0x4D, 0x8B, 0x53, 0x48,             // mov  r10, [r11+0x48]
    0x4C, 0x89, 0x54, 0x24, 0x40,       // mov  [rsp+0x40], r10
    0x4C, 0x89, 0x5C, 0x24, 0x48,       // mov  [rsp+0x48], r11
    0xFF, 0xD0,                         // call rax
    0x4C, 0x8B, 0x5C, 0x24, 0x48,       // mov  r11, [rsp+0x48]
    0x49, 0x89, 0x43, 0x50,             // mov  [r11+0x50], rax     ; integer return
    0xF2, 0x41, 0x0F, 0x11, 0x43, 0x58, // movsd [r11+0x58], xmm0  ; float return
    0xC9,                               // leave
    0xC3                                // ret
};

// Calls fn(rcx,rdx) on a private stack supplied as arg2, so the caller's own
// stack (and our scratch page) survive and we can read the callee's trace
// result afterwards.  Args: rcx=ctx, rdx=stackTop, r8=fn.
static const uint8_t kStackStub[] =
{
    0x53,                               // push rbx
    0x56,                               // push rsi
    0x41, 0x56,                         // push r14
    0x48, 0x89, 0xCB,                   // mov  rbx, rcx        ; ctx
    0x49, 0x89, 0xE6,                   // mov  r14, rsp        ; save our stack
    0x4C, 0x89, 0xC6,                   // mov  rsi, r8         ; fn
    0x48, 0x89, 0xD4,                   // mov  rsp, rdx        ; private stack
    0x48, 0x83, 0xEC, 0x20,             // sub  rsp, 0x20       ; shadow space
    0x48, 0x89, 0xD9,                   // mov  rcx, rbx
    0x31, 0xD2,                         // xor  edx, edx
    0xFF, 0xD6,                         // call rsi
    0x4C, 0x89, 0xF4,                   // mov  rsp, r14
    0x41, 0x5E,                         // pop  r14
    0x5E,                               // pop  rsi
    0x5B,                               // pop  rbx
    0xC3                                // ret
};

// ---------------------------------------------------------------------------
// small math helpers
// ---------------------------------------------------------------------------
struct V3 { float x, y, z; };

static inline V3  v3(float x, float y, float z) { V3 r{ x, y, z }; return r; }
static inline V3  operator+(const V3& a, const V3& b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline V3  operator-(const V3& a, const V3& b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline V3  operator*(const V3& a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline float dot(const V3& a, const V3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline float len(const V3& a) { return sqrtf(dot(a, a)); }
static inline float dist(const V3& a, const V3& b) { return len(a - b); }
// Horizontal (XY) distance: a grenade rests on the floor below a target that sits
// on a wall/ledge, so what matters is being on the target's column, not its height.
static inline float dist2d(const V3& a, const V3& b) { const float dx=a.x-b.x, dy=a.y-b.y; return sqrtf(dx*dx+dy*dy); }
// Vertical slack: a target on a wall/ledge can be tens of units above the floor the
// grenade lands on, so height differences up to this are ignored.  Beyond it the
// drop is a real miss (e.g. the grenade rolled off into a pit).
static float g_vtol = 40.0f;
static float g_restSlop = 8.0f;   // on-surface roll allowance added on top of --radius
static bool  g_noSeed = false;    // ignore the current aim and always solve target-anchored
// Score used by the solver: horizontal distance, but any drop deeper than the
// vertical slack is added back in, so a pit straight below the target is rejected.
static inline float scoreDist(const V3& land, const V3& target) {
    const float h  = dist2d(land, target);
    const float dz = fabsf(land.z - target.z);
    const float extra = dz > g_vtol ? dz - g_vtol : 0.0f;
    return sqrtf(h*h + extra*extra);
}
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static inline uint64_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float    bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// ---------------------------------------------------------------------------
// target process + remote-call engine
// ---------------------------------------------------------------------------
static bool g_verbose = false;
static bool g_spawnCreate = false;   // --spawn=create: call the game's Spawn (risky)
static bool g_keepDraw  = false;     // --keep-draw: leave the HUD/draw tail alone
static bool g_noMark    = false;     // --no-mark: quiet the marker note (server cast_ray always draws)
static bool g_noApply   = false;     // --no-apply: do not setang the game to verify the preview
static int  g_serverSlot = -1;       // --slot=N: server CCommandContext player slot (auto = controller context)
static bool g_rayOverride = false;
static V3   g_rayAngles{};
static V3   g_lastRing{};            // where the last O press painted the ring
static bool g_haveRing = false;
static float g_jumpVz = 0.0f;         // measured vertical speed at a jump-throw release
static bool  g_jumpVzSet = false;     // --jumpvz given; otherwise a jump throw is treated as an apex release (vz=0)

struct Target
{
    HANDLE   h      = nullptr;
    uint32_t pid    = 0;
    uint64_t base   = 0;   // client.dll
    uint64_t size   = 0;   // client.dll mapped size
    uint64_t scratch = 0;  // remote RWX page
    uint64_t world  = 0;
    uint64_t engine2 = 0, tier0 = 0;   // engine2.dll / tier0.dll bases (command buffer)
    uint64_t server = 0, serverSize = 0;  // server.dll base / size (cast_ray + setang implementations)
    int      calls  = 0;

    bool Rd(uint64_t va, void* buf, size_t n) const
    {
        SIZE_T got = 0;
        return ReadProcessMemory(h, (LPCVOID)va, buf, n, &got) && got == n;
    }
    bool Wr(uint64_t va, const void* buf, size_t n) const
    {
        SIZE_T put = 0;
        if (!WriteProcessMemory(h, (LPVOID)va, buf, n, &put) || put != n)
        {
            if (g_verbose) printf("    Wr 0x%llX %zu failed (%lu, put=%zu)\n",
                                  (unsigned long long)va, n, GetLastError(), (size_t)put);
            return false;
        }
        return true;
    }
    template <class T> T Read(uint64_t va, T def = T{}) const
    {
        T v = def;
        if (!Rd(va, &v, sizeof(T))) return def;
        return v;
    }
    template <class T> bool Write(uint64_t va, const T& v) const { return Wr(va, &v, sizeof(T)); }

    // write into a read-only/executable page (code patching)
    bool WriteCode(uint64_t va, const void* buf, size_t n) const
    {
        DWORD old = 0;
        if (!VirtualProtectEx(h, (LPVOID)va, n, PAGE_EXECUTE_READWRITE, &old)) return false;
        SIZE_T put = 0;
        const bool ok = WriteProcessMemory(h, (LPVOID)va, buf, n, &put) && put == n;
        DWORD tmp = 0;
        VirtualProtectEx(h, (LPVOID)va, n, old, &tmp);
        return ok;
    }

    // true while cs2.exe is still running
    bool Alive(DWORD* outCode = nullptr) const
    {
        DWORD code = 0;
        if (!GetExitCodeProcess(h, &code)) return false;
        if (outCode) *outCode = code;
        return code == STILL_ACTIVE;
    }

    bool Call(uint64_t fn, const uint64_t* args, int nargs, uint64_t* ret = nullptr, float* fret = nullptr)
    {
        uint8_t blk[0x60];
        memset(blk, 0, sizeof(blk));
        memcpy(blk + 0x00, &fn, 8);
        for (int i = 0; i < nargs && i < 9; ++i) memcpy(blk + 0x08 + 8 * i, &args[i], 8);
        if (!Wr(scratch + SC_BLOCK, blk, sizeof(blk))) return false;

        HANDLE th = CreateRemoteThread(h, nullptr, 0,
                                       (LPTHREAD_START_ROUTINE)(scratch + SC_THUNK),
                                       (LPVOID)(scratch + SC_BLOCK), 0, nullptr);
        if (!th)
        {
            DWORD ec = 0;
            if (!Alive(&ec))
                printf("[-] CreateRemoteThread failed (%lu) - cs2.exe has exited (0x%lX); it died during the previous call\n",
                       GetLastError(), ec);
            else
                printf("[-] CreateRemoteThread failed (%lu) - process still alive\n", GetLastError());
            return false;
        }

        const DWORD wr = WaitForSingleObject(th, 5000);
        DWORD code = 0;
        GetExitCodeThread(th, &code);
        CloseHandle(th);
        ++calls;
        if (wr != WAIT_OBJECT_0)
        {
            DWORD ec = 0;
            printf("[-] remote call 0x%llX did not finish (%lu)%s\n", (unsigned long long)fn, wr,
                   Alive(&ec) ? "" : " - cs2.exe exited meanwhile");
            return false;
        }
        uint8_t out[0x10];
        if (Rd(scratch + SC_BLOCK + 0x50, out, sizeof(out)))
        {
            if (ret)  memcpy(ret, out, 8);
            if (fret) memcpy(fret, out + 8, 4);
        }
        if (g_verbose)
        {
            uint64_t rv = 0; float fv = 0.0f;
            memcpy(&rv, out, 8); memcpy(&fv, out + 8, 4);
            printf("    call 0x%llX n=%d -> 0x%llX (%.3f)\n", (unsigned long long)fn, nargs,
                   (unsigned long long)rv, fv);
        }
        return true;
    }
};

static int FindPid(const char* name)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 pe{}; pe.dwSize = sizeof(pe);
    int pid = 0;
    if (Process32First(snap, &pe))
        do {
            if (_stricmp(pe.szExeFile, name) == 0) { pid = (int)pe.th32ProcessID; break; }
        } while (Process32Next(snap, &pe));
    CloseHandle(snap);
    return pid;
}

static uint64_t ModuleBase(uint32_t pid, const wchar_t* mod, uint64_t* sizeOut = nullptr)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W me{}; me.dwSize = sizeof(me);
    uint64_t base = 0;
    if (Module32FirstW(snap, &me))
        do {
            if (_wcsicmp(me.szModule, mod) == 0)
            {
                base = (uint64_t)me.modBaseAddr;
                if (sizeOut) *sizeOut = (uint64_t)me.modBaseSize;
                break;
            }
        } while (Module32NextW(snap, &me));
    CloseHandle(snap);
    return base;
}

// a remote function pointer is only worth calling when it really lives inside
// client.dll - calling past the end of a class vtable jumps into junk and takes
// the game down with it
static bool IsClientCode(const Target& t, uint64_t p)
{
    return p >= t.base && p < t.base + t.size;
}

static bool IsServerCode(const Target& t, uint64_t p)
{
    return t.server && p >= t.server && p < t.server + t.serverSize;
}

static bool WriteBlob(Target& t);   // the game-thread blob, defined below
static bool ForceHull(Target& t);       // switch the sim to the real model hull
static void RestoreHull(Target& t);
static bool ForceElast(Target& t, uint64_t tracer, uint64_t weapon);   // real grenade elasticity
static void RestoreElast(Target& t);
static void PrintTracerPhysics(Target& t, uint64_t tracer);
static void DumpTraj(Target& t, uint64_t tracer);
static bool g_dumpTraj = false;                       // --simtrace

static bool Attach(Target& t, const char* exe, uint32_t forcePid)
{
    t.pid = forcePid ? forcePid : (uint32_t)FindPid(exe);
    if (!t.pid) { printf("[-] %s is not running\n", exe); return false; }

    t.h = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                      PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, t.pid);
    if (!t.h)
    {
        printf("[-] OpenProcess(%u) failed (%lu) - run elevated\n", t.pid, GetLastError());
        return false;
    }
    t.base = ModuleBase(t.pid, L"client.dll", &t.size);
    if (!t.base) { printf("[-] client.dll not found in pid %u (in a match?)\n", t.pid); return false; }
    t.engine2 = ModuleBase(t.pid, L"engine2.dll");
    t.tier0   = ModuleBase(t.pid, L"tier0.dll");
    t.server  = ModuleBase(t.pid, L"server.dll", &t.serverSize);

    t.scratch = (uint64_t)VirtualAllocEx(t.h, nullptr, SC_PAGESZ, MEM_COMMIT | MEM_RESERVE,
                                         PAGE_EXECUTE_READWRITE);
    if (!t.scratch) { printf("[-] VirtualAllocEx failed (%lu)\n", GetLastError()); return false; }
    if (!t.Wr(t.scratch + SC_THUNK, kThunk, sizeof(kThunk))) { printf("[-] thunk write failed\n"); return false; }
    FlushInstructionCache(t.h, (LPCVOID)(t.scratch + SC_THUNK), sizeof(kThunk));
    if (!WriteBlob(t)) { printf("[-] blob write failed\n"); return false; }

    t.world = t.Read<uint64_t>(t.base + coff::offWorld);
    if (g_verbose)
        printf("    offWorld slot 0x%llX -> 0x%llX ; [0]=0x%llX ; [8]=0x%llX ; [+0x10]=0x%llX\n",
               (unsigned long long)(t.base + coff::offWorld), (unsigned long long)t.world,
               (unsigned long long)t.Read<uint64_t>(t.world),
               (unsigned long long)t.Read<uint64_t>(t.world + 8),
               (unsigned long long)t.Read<uint64_t>(t.world + 0x10));
    printf("[+] pid %u  client.dll 0x%llX (+0x%llX)  scratch 0x%llX  world 0x%llX\n",
           t.pid, (unsigned long long)t.base, (unsigned long long)t.size,
           (unsigned long long)t.scratch, (unsigned long long)t.world);
    return true;
}

// ---------------------------------------------------------------------------
// console-command injection: run the game's own "cast_ray"
//
// cast_ray is a server ConCommand, so the only faithful way to trigger it - and
// get the game to draw its own hit marker - is to feed the string into the
// engine's command buffer, exactly like typing it in the console.  engine2.dll
// keeps six CCommandBuffer objects back to back in its .data (base +0x971058,
// stride 0x86D8); tier0.dll exports CCommandBuffer::AddText (+0x5B3B0).  We push
// the line into every buffer and the engine's own per-frame pump dequeues and
// dispatches it with the right command context.
// ---------------------------------------------------------------------------
namespace cbuf
{
    constexpr uint64_t engine2Buffers = 0x971058;  // first CCommandBuffer in engine2 .data
    constexpr uint32_t bufferStride   = 0x86D8;    // sizeof(CCommandBuffer)
    constexpr int      bufferCount    = 6;
    constexpr uint64_t tier0AddText   = 0x5B3B0;   // CCommandBuffer::AddText
}

static bool ExecGameCommand(Target& t, const char* line)
{
    if (!t.engine2 || !t.tier0)
    { printf("[-] cmd: engine2.dll / tier0.dll not found\n"); return false; }
    const uint64_t addText = t.tier0 + cbuf::tier0AddText;
    const size_t n = strlen(line) + 1;
    if (n > 0x100) return false;
    const uint64_t strVa = t.scratch + SC_CMDSTR;
    if (!t.Wr(strVa, line, n)) return false;
    const uint64_t p5 = 0x7FF8000000000000ull;   // NaN, the sentinel the game passes
    int ok = 0;
    for (int i = 0; i < cbuf::bufferCount; ++i)
    {
        const uint64_t buf = t.engine2 + cbuf::engine2Buffers +
                             (uint64_t)i * cbuf::bufferStride;
        uint64_t a[7] = { buf, strVa, 0, 0, 0, p5, 0 };
        uint64_t rv = 0;
        if (t.Call(addText, a, 7, &rv)) ++ok;
    }
    if (g_verbose) printf("    cmd \"%s\" pushed into %d/%d command buffers\n",
                          line, ok, cbuf::bufferCount);
    return ok > 0;
}

// ---------------------------------------------------------------------------
// game accessors
// ---------------------------------------------------------------------------
static uint64_t LocalPawn(const Target& t)
{
    return t.Read<uint64_t>(t.base + coff::dwLocalPlayerPawn);
}

static uint64_t EntityByHandle(const Target& t, uint32_t handle)
{
    if (handle == 0xFFFFFFFFu || handle == 0) return 0;
    const uint64_t list = t.Read<uint64_t>(t.base + coff::dwEntityList);
    if (!list) return 0;
    const uint64_t chunk = t.Read<uint64_t>(list + 0x8ull * ((handle & 0x7FFF) >> 9) + 0x10);
    if (!chunk) return 0;
    return t.Read<uint64_t>(chunk + 0x70ull * (handle & 0x1FF));
}

static uint64_t ActiveWeapon(const Target& t, uint64_t pawn)
{
    const uint64_t svc = t.Read<uint64_t>(pawn + soff::m_pWeaponServices);
    if (!svc) return 0;
    const uint32_t h = t.Read<uint32_t>(svc + soff::m_hActiveWeapon);
    return EntityByHandle(t, h);
}

static int WeaponDefIndex(const Target& t, uint64_t weapon)
{
    return (int)t.Read<uint16_t>(weapon + soff::m_AttributeManager + soff::m_Item +
                                 soff::m_iItemDefinitionIndex);
}

// The throw speed is not a constant: sub_1807C5B10 asks the weapon for it
// (vtable + 0xBC8, a float return) and hands the result to the throw calc.  We
// used to hard-code 750, which silently produced a wrong arc for any grenade
// whose script uses a different value.
static float WeaponThrowVel(Target& t, uint64_t weapon, float fallback)
{
    const uint64_t vt = t.Read<uint64_t>(weapon);
    if (!vt) return fallback;
    const uint64_t fn = t.Read<uint64_t>(vt + 0xBC8);
    if (!IsClientCode(t, fn)) return fallback;
    float f = fallback;
    uint64_t aw[1] = { weapon };
    if (!t.Call(fn, aw, 1, nullptr, &f)) return fallback;
    if (!(f > 1.0f) || f > 5000.0f) return fallback;
    return f;
}

static V3 EntityOrigin(const Target& t, uint64_t ent)
{
    const uint64_t node = t.Read<uint64_t>(ent + soff::m_pGameSceneNode);
    if (!node) return v3(0, 0, 0);
    return t.Read<V3>(node + soff::m_vecAbsOrigin);
}

static bool AlivePawn(const Target& t, uint64_t pawn)
{
    if (!pawn) return false;
    const int32_t hp = t.Read<int32_t>(pawn + soff::m_iHealth);
    const uint8_t life = t.Read<uint8_t>(pawn + soff::m_lifeState);
    return hp > 0 && life == 0;
}

// ---------------------------------------------------------------------------
// J: measure a real jump.  Instead of assuming the 55.83 u apex and a zero
// horizontal carry, watch the live pawn climb and read off (a) how high its
// origin actually rises and (b) how fast it is moving horizontally at the
// apex.  Those two numbers are exactly the inputs a jump throw inherits, so
// feeding them back into I removes the guesswork.
// ---------------------------------------------------------------------------
struct JumpData
{
    float apex = 0.0f, hspeed = 0.0f, launchVz = 0.0f;   // peak of the jump
    float relRise = 0.0f, relVz = 0.0f, relHs = 0.0f;    // state at the throw release
    bool  jumped = false, released = false;
};

// Watch a real jump.  If the player is holding a grenade we keep sampling until
// the grenade leaves the hand (m_bIsHeldByPlayer 0x1F62 goes 1 -> 0) and record
// the exact launch state at that instant - that is the true input of a jump
// throw.  With no grenade we just report the jump apex.  Either way the numbers
// are what I needs, so the solve stops guessing 55.83 u and 1.25x a stashed 0.
// The game's own throw-parameter stash lives inside C_CSPlayerPawn.  The
// per-frame preview (sub_1807DF300 -> sub_1808CD610 with a6=1) reads exactly
// these fields, so they are the authoritative throw inputs (no derivative
// polling): m_grenadeParameterStashTime 0x1F50, m_bGrenadeParametersStashed
// 0x1F54, m_vecStashedGrenadeThrowPosition 0x1F64, m_vecStashedGrenadeThrow
// PawnCenter 0x1F70, m_vecStashedVelocity 0x1F7C.
namespace stash
{
    constexpr uint64_t time   = soff::m_grenadeParameterStashTime,
                       flag   = soff::m_bGrenadeParametersStashed,
                       eye    = soff::m_vecStashedGrenadeThrowPosition,
                       center = soff::m_vecStashedGrenadeThrowPawnCenter,
                       vel    = soff::m_vecStashedVelocity;
}

static bool MeasureJump(Target& t, uint64_t pawn, JumpData& out)
{
    if (!AlivePawn(t, pawn)) return false;
    const uint64_t node = t.Read<uint64_t>(pawn + soff::m_pGameSceneNode);
    if (!node) return false;
    const uint64_t weapon = ActiveWeapon(t, pawn);
    const int  def = weapon ? WeaponDefIndex(t, weapon) : 0;
    const bool grenade = (def >= 43 && def <= 48);
    const V3 start = t.Read<V3>(node + soff::m_vecAbsOrigin);
    const V3 viewOff = t.Read<V3>(pawn + soff::m_vecViewOffset);
    const float standEyeZ = start.z + viewOff.z;

    printf("[J] measuring - %s (up to 3 s)...\n",
           grenade ? "jump, hold LMB to prime, release at the apex"
                   : "jump straight up");
    fflush(stdout);

    const DWORD t0 = GetTickCount();
    float maxZ = start.z, prevZ = start.z, hs = 0.0f, runVz = 0.0f;
    bool risen = false, sawHeld = false, sawStash = false, released = false;
    V3   bestVel{}; float bestRise = 0.0f; bool haveBest = false;

    while (GetTickCount() - t0 < 3000)
    {
        const V3 o = t.Read<V3>(node + soff::m_vecAbsOrigin);
        const V3 v = t.Read<V3>(pawn + soff::m_vecAbsVelocity);
        hs = sqrtf(v.x * v.x + v.y * v.y);
        if (v.z > runVz) runVz = v.z;
        if (o.z > maxZ) maxZ = o.z;
        if (maxZ - start.z > 8.0f) risen = true;

        const uint8_t stashed = t.Read<uint8_t>(pawn + stash::flag);
        const uint8_t held    = weapon ? t.Read<uint8_t>(weapon + soff::m_bIsHeldByPlayer) : 0;

        // While a throw is primed the game freezes the exact inputs here; keep
        // the most recent airborne snapshot so it survives the release clear.
        if (stashed)
        {
            const V3 sv = t.Read<V3>(pawn + stash::vel);
            const V3 se = t.Read<V3>(pawn + stash::eye);
            sawStash = true;
            if (!haveBest || len(sv) > 1.0f)
            {
                bestVel  = sv;
                bestRise = (se.z != 0.0f) ? (se.z - standEyeZ) : (o.z - start.z);
                haveBest = true;
            }
        }
        if (held) sawHeld = true;

        // Release = the stash was just cleared, or the grenade left the hand.
        if (!released && ((sawStash && !stashed) || (sawHeld && weapon && !held)))
        {
            released = true;
            if (!haveBest) { bestVel = v; bestRise = o.z - start.z; haveBest = true; }
            break;
        }
        if (!grenade && risen && o.z < prevZ - 0.05f) break;  // pure jump: apex passed
        prevZ = o.z;
        Sleep(1);
    }

    out.jumped   = risen;
    out.apex     = maxZ - start.z;
    out.released = released;
    if (grenade && released && haveBest)
    {
        out.relHs   = sqrtf(bestVel.x * bestVel.x + bestVel.y * bestVel.y);
        out.relVz   = bestVel.z;
        out.relRise = bestRise;
        out.hspeed  = out.relHs;
        out.launchVz = out.relVz;
        out.apex    = bestRise;
        printf("[J] game stash: vel %.1f %.1f %.1f -> hspeed %.0f u/s, vz %.0f u/s, rise %.2f u%s\n",
               bestVel.x, bestVel.y, bestVel.z, out.relHs, out.relVz, out.relRise,
               sawStash ? "" : "  (no stash seen - used live velocity)");
    }
    else
    {
        out.hspeed   = hs;
        out.launchVz = runVz;
    }
    return true;
}

// ---------------------------------------------------------------------------
// P: crosshair ray
// ---------------------------------------------------------------------------
struct RayHit
{
    bool  hit = false;
    bool  startSolid = false;   // trace began inside a solid -> point is useless
    V3    point{};
    float fraction = 1.0f;
    float dist = 0.0f;
};

// ---------------------------------------------------------------------------
// locating the game's own CGrenadeTracer
//
// CEntitySpawner<CGrenadeTracer>::Spawn (sub_1810CBA90) allocates an entity out
// of the entity system, which is main-thread-only: calling it from the thread we
// create takes the game down within a frame.  So we never spawn - we look the
// tracer up in the entity list, which is read-only and thread-safe.
//
// entity list layout (same one the game uses):
//   list     = *(client.dll + dwEntityList)
//   chunk[g] = *(list + 8*g + 0x10)
//   entity   = *(chunk[g] + 0x70*(idx & 0x1FF))
// ---------------------------------------------------------------------------
static uint64_t g_tracerCache = 0;

static uint64_t FindTracer(Target& t, int* outIdx = nullptr)
{
    const uint64_t list = t.Read<uint64_t>(t.base + coff::dwEntityList);
    if (!list) return 0;
    const uint64_t want = t.base + coff::vtGrenadeTracer;

    // the tracer lives for the whole match - reuse the last hit if still valid
    if (g_tracerCache && t.Read<uint64_t>(g_tracerCache) == want)
    { if (outIdx) *outIdx = -1; return g_tracerCache; }
    g_tracerCache = 0;

    uint64_t chunks[512];
    if (!t.Rd(list + 0x10, chunks, sizeof(chunks))) return 0;

    std::vector<uint8_t> buf(0x70ull * 512);
    for (int g = 0; g < 512; ++g)
    {
        if (!chunks[g]) continue;
        SIZE_T got = 0;
        if (ReadProcessMemory(t.h, (LPCVOID)chunks[g], buf.data(), buf.size(), &got) && got >= 0x70)
        {
            const size_t slots = (size_t)got / 0x70;
            for (size_t s = 0; s < slots; ++s)
            {
                uint64_t ent = 0;
                memcpy(&ent, buf.data() + 0x70 * s, 8);
                if (!ent) continue;
                if (t.Read<uint64_t>(ent) == want)
                { if (outIdx) *outIdx = g * 512 + (int)s; g_tracerCache = ent; return ent; }
            }
        }
        else
        {
            for (int s = 0; s < 512; ++s)
            {
                const uint64_t ent = t.Read<uint64_t>(chunks[g] + 0x70ull * s);
                if (!ent) continue;
                if (t.Read<uint64_t>(ent) == want)
                { if (outIdx) *outIdx = g * 512 + s; g_tracerCache = ent; return ent; }
            }
        }
    }
    return 0;
}

// A pooled entity can be freed between two batches, and then its memory holds
// whatever the allocator handed out next.  SetAbsOrigin opens with
// `mov rax,[rcx] ; call [rax+0x290]`, so a stale tracer takes cs2 down inside
// client.dll (fault offset 0x22B163, called from sub_1810CC840) before any of
// our own bookkeeping can notice.  Checking the vtable alone is not enough -
// check the scene node too, because the very next instruction walks it.
static bool TracerHealthy(Target& t, uint64_t tracer)
{
    if (!tracer) return false;
    if (t.Read<uint64_t>(tracer) != t.base + coff::vtGrenadeTracer) return false;
    const uint64_t node = t.Read<uint64_t>(tracer + soff::m_pGameSceneNode);
    if (!node) return false;
    return IsClientCode(t, t.Read<uint64_t>(node));
}

// keep the sim from touching the HUD / the renderer
static uint8_t g_tailOrig[5];
static bool    g_tailPatched = false;

static bool DisableSimTail(Target& t)
{
    const uint64_t va = t.base + coff::simTailSkip;
    static const uint8_t jmpEpilogue[5] = { 0xE9, 0x72, 0x00, 0x00, 0x00 }; // -> 0x1810CCCAA6 epilogue
    if (!t.Rd(va, g_tailOrig, sizeof(g_tailOrig))) return false;
    if (!t.WriteCode(va, jmpEpilogue, sizeof(jmpEpilogue))) return false;
    g_tailPatched = true;
    if (g_verbose) printf("    sim tail patched (hud/draw skipped)\n");
    return true;
}

static void RestoreSimTail(Target& t)
{
    if (!g_tailPatched) return;
    t.WriteCode(t.base + coff::simTailSkip, g_tailOrig, sizeof(g_tailOrig));
    g_tailPatched = false;
    if (g_verbose) printf("    sim tail restored\n");
}


// ---------------------------------------------------------------------------
// running our calls on the game's own thread
//
// Everything the preview sim touches belongs to the game thread: the tracer
// entity and its scene node, the world's spatial partition, the preview
// polyline, the global frame clock.  Calling the sim from a thread we create
// races all of it, and the usual outcome is cs2 dying a few frames later on a
// null virtual call.  So the work is handed to the game thread instead:
//
//   * a 14-byte absolute jmp is installed at the entry of sub_1810D9450 - the
//     cl_sim_grenade_trajectory callback the game runs every frame while a
//     grenade is held and the preview convar is on - pointing at a blob in our
//     scratch page;
//   * the blob walks a queue of {fn, a1..a9, xmm0, xmm1} entries, calls each
//     one in order, samples the tracer's origin after entries that ask for it,
//     and returns without running the original body;
//   * our thread fills the queue, raises the run flag and waits for done.
//
// The jmp is published safely: park byte 0 with a one-byte 0xC3 (an atomic
// store), write bytes 1..13, then store byte 0 - the game thread sees either
// the park or the complete jmp, never a half-written instruction.
// ---------------------------------------------------------------------------
static bool    g_markerHold = false;
static bool    g_hijackOn   = false;
static size_t  g_blobLen    = 0;

// Every entry point we park.  Both are called on the game thread and both run
// the same preview logic, so the queue is drained by whichever fires first and
// the other one simply sees run == 0.
struct HijackSite
{
    uint64_t    rva;
    const char* name;
    uint8_t     orig[14];
    bool        on;
};
static HijackSite g_sites[] =
{
    { coff::fnPreviewUpdate, "per-frame preview", { 0 }, false },
    { coff::fnSimCallback,   "cl_sim command",    { 0 }, false },
};
static const int g_siteCount = (int)(sizeof(g_sites) / sizeof(g_sites[0]));

// ---------------------------------------------------------------------------
// Stale-patch repair.
//
// A previous run can leave a site patched: it was killed, its console was
// closed, or it exited while the preview was deliberately held (M / after O).
// The blob lives in a scratch page that belongs to cs2 and outlives our process,
// so client.dll keeps jumping into a queue nobody drains - the game then stops
// spawning the CGrenadeTracer, and every later O/L run reports "no tracer"
// until cs2 is restarted.  On startup, compare each site with the pristine bytes
// in client.dll on disk and put the original code back.
// ---------------------------------------------------------------------------
static bool ReadDiskBytesAtRva(const char* path, uint64_t rva, void* out, size_t n)
{
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    uint8_t hdr[0x400];
    const size_t got = fread(hdr, 1, sizeof(hdr), f);
    bool ok = false;
    if (got >= 0x40 && hdr[0] == 'M' && hdr[1] == 'Z')
    {
        const uint32_t lfanew = *(const uint32_t*)(hdr + 0x3C);
        if ((size_t)lfanew + 0x108 <= got &&
            *(const uint32_t*)(hdr + lfanew) == 0x00004550u)
        {
            const uint8_t* nt = hdr + lfanew;
            const int      nsec    = *(const uint16_t*)(nt + 6);
            const uint16_t optSize = *(const uint16_t*)(nt + 0x14);
            const uint8_t* sec     = nt + 0x18 + optSize;
            for (int i = 0; i < nsec; ++i, sec += 40)
            {
                const uint32_t vsz = *(const uint32_t*)(sec + 8);
                const uint32_t va  = *(const uint32_t*)(sec + 12);
                const uint32_t rsz = *(const uint32_t*)(sec + 16);
                const uint32_t rp  = *(const uint32_t*)(sec + 20);
                const uint32_t span = vsz ? vsz : rsz;
                if (rva >= va && rva < (uint64_t)va + span)
                {
                    if (fseek(f, (long)(rp + (rva - va)), SEEK_SET) == 0)
                        ok = fread(out, 1, n, f) == n;
                    break;
                }
            }
        }
    }
    fclose(f);
    return ok;
}

static bool ClientDllPathOnDisk(uint32_t pid, uint64_t base, char* out, size_t cap)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32 me{}; me.dwSize = sizeof(me);
    bool ok = false;
    if (Module32First(snap, &me))
        do {
            if ((uint64_t)me.modBaseAddr == base)
            {
                strncpy(out, me.szExePath, cap - 1);
                out[cap - 1] = 0;
                ok = out[0] != 0;
                break;
            }
        } while (Module32Next(snap, &me));
    CloseHandle(snap);
    return ok;
}

static int RepairStalePatch(Target& t, bool verbose)
{
    char path[MAX_PATH] = { 0 };
    if (!ClientDllPathOnDisk(t.pid, t.base, path, sizeof(path)))
    {
        if (verbose) printf("[!] patch check: cannot resolve client.dll on disk\n");
        return 0;
    }
    int fixed = 0;
    for (int i = 0; i < g_siteCount; ++i)
    {
        const uint64_t va = t.base + g_sites[i].rva;
        uint8_t mem[14] = { 0 }, disk[14] = { 0 };
        if (!t.Rd(va, mem, sizeof(mem))) continue;
        if (!ReadDiskBytesAtRva(path, g_sites[i].rva, disk, sizeof(disk))) continue;
        if (memcmp(mem, disk, sizeof(mem)) == 0)
        {
            if (verbose) printf("[check] %-16s stock\n", g_sites[i].name);
            continue;
        }
        // only undo what a previous run of this tool did
        if (!(mem[0] == 0xFF && mem[1] == 0x25 && mem[2] == 0 && mem[3] == 0 &&
              mem[4] == 0 && mem[5] == 0))
        {
            printf("[!] %-16s differs from disk but is not our jump (%02X %02X) - left alone\n",
                   g_sites[i].name, mem[0], mem[1]);
            continue;
        }
        uint64_t tgt = 0;
        memcpy(&tgt, mem + 6, 8);
        if (t.WriteCode(va, disk, sizeof(disk)))
        {
            ++fixed;
            printf("[+] %-16s was still parked by a previous run (jmp -> 0x%llX) - restored\n",
                   g_sites[i].name, (unsigned long long)tgt);
        }
    }
    // the 5-byte tail skip is a plain rel32 jmp, easy to recognise
    {
        const uint64_t va = t.base + coff::simTailSkip;
        uint8_t mem[5] = { 0 }, disk[5] = { 0 };
        if (t.Rd(va, mem, sizeof(mem)) &&
            ReadDiskBytesAtRva(path, coff::simTailSkip, disk, sizeof(disk)) &&
            memcmp(mem, disk, sizeof(mem)) != 0 && mem[0] == 0xE9)
        {
            if (t.WriteCode(va, disk, sizeof(disk)))
            {
                ++fixed;
                printf("[+] %-16s was still skipped by a previous run - restored\n", "sim tail");
            }
        }
    }
    if (fixed) printf("[+] repaired %d stale patch(es) - the game's own preview works again\n", fixed);
    return fixed;
}

enum : uint32_t
{
    JOB_RUN     = 0x00,   // u32 - we raise it, the game thread clears it
    JOB_COUNT   = 0x04,   // u32 - entries in the queue
    JOB_DONE    = 0x08,   // u32 - raised when the last entry has returned
    JOB_BAD     = 0x18,   // u32 - blob refused a sim whose tracer went stale
    JOB_TRACER  = 0x10,   // u64 - entity sampled after a flagged call
    JOB_HITS    = 0x30,   // u32 - how often the game thread entered the blob
    JOB_CALLS   = 0x34,   // u32 - calls the blob has issued so far
    JOB_FN      = 0x38,   // u64 - target of the call currently in flight
    JOB_ENTRIES = 0x40
};
constexpr int kEntrySize  = 0x80;
constexpr int kMaxEntries = 63;
constexpr int kMaxCand    = 31;      // two queue entries per candidate

// tiny x86-64 assembler: enough to emit the blob and patch its jumps
struct Asm
{
    std::vector<uint8_t> b;
    void db(std::initializer_list<uint8_t> v) { for (uint8_t x : v) b.push_back(x); }
    void dd(uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
    void dq(uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
    size_t here() const { return b.size(); }
    size_t jcc32(uint8_t op) { db({ 0x0F, op }); const size_t p = b.size(); dd(0); return p; }
    size_t jcc8(uint8_t op)  { db({ op }); const size_t p = b.size(); b.push_back(0); return p; }
    void fix32(size_t p, size_t target)
    {
        const int32_t rel = (int32_t)((int64_t)target - (int64_t)(p + 4));
        memcpy(&b[p], &rel, 4);
    }
    void fix8(size_t p, size_t target)
    {
        b[p] = (uint8_t)(int8_t)((int64_t)target - (int64_t)(p + 1));
    }
};

// The blob.  Entry rsp%16 == 8 on entry to the original function (the caller
// just did a call), so four pushes put us back at 8 and sub rsp,0x48 lands on
// 0 - aligned for the calls we make, with shadow space plus args 5..9 fitting
// exactly in the 0x48.
static std::vector<uint8_t> BuildBlob(uint64_t jobVa)
{
    Asm a;
    a.db({ 0x53 });                                        // push rbx
    a.db({ 0x41, 0x54 });                                  // push r12
    a.db({ 0x41, 0x55 });                                  // push r13
    a.db({ 0x41, 0x56 });                                  // push r14
    a.db({ 0x48, 0x83, 0xEC, 0x48 });                      // sub  rsp,0x48
    a.db({ 0x48, 0xBB }); a.dq(jobVa);                     // mov  rbx,job
    a.db({ 0xFF, 0x43, 0x30 });                            // inc  dword [rbx+JOB_HITS]
    a.db({ 0x8B, 0x03 });                                  // mov  eax,[rbx]
    a.db({ 0x85, 0xC0 });                                  // test eax,eax
    const size_t jzEpi = a.jcc32(0x84);                    // jz   epilogue
    a.db({ 0x44, 0x8B, 0x73, 0x04 });                      // mov  r14d,[rbx+JOB_COUNT]
    a.db({ 0x45, 0x85, 0xF6 });                            // test r14d,r14d
    const size_t jzFin = a.jcc32(0x84);                    // jz   finish
    a.db({ 0x4C, 0x8D, 0x63, 0x40 });                      // lea  r12,[rbx+JOB_ENTRIES]
    const size_t loop = a.here();
    // A flagged entry carries, at +0x70, the vtable its a1 must still have.
    // The tracer is a pooled entity the game can recycle between our health
    // check and this call; checking on the game thread microseconds before the
    // call is the only check that closes that window.
    a.db({ 0x41, 0x8B, 0x44, 0x24, 0x60 });                // mov  eax,[r12+0x60]
    a.db({ 0xA8, 0x02 });                                  // test al,2
    const size_t jzNoGuard = a.jcc8(0x74);                 // jz   loadfn
    a.db({ 0x49, 0x8B, 0x44, 0x24, 0x08 });                // mov  rax,[r12+8]
    a.db({ 0x48, 0x85, 0xC0 });                            // test rax,rax
    const size_t jzBad1 = a.jcc32(0x84);                   // jz   bad
    a.db({ 0x4D, 0x8B, 0x54, 0x24, 0x70 });                // mov  r10,[r12+0x70]
    a.db({ 0x4C, 0x39, 0x10 });                            // cmp  [rax],r10
    const size_t jnzBad2 = a.jcc32(0x85);                  // jne  bad
    const size_t loadfn = a.here();
    a.fix8(jzNoGuard, loadfn);
    a.db({ 0x49, 0x8B, 0x04, 0x24 });                      // mov  rax,[r12]
    a.db({ 0x49, 0x8B, 0x4C, 0x24, 0x08 });                // mov  rcx,[r12+8]
    a.db({ 0x49, 0x8B, 0x54, 0x24, 0x10 });                // mov  rdx,[r12+0x10]
    a.db({ 0x4D, 0x8B, 0x44, 0x24, 0x18 });                // mov  r8,[r12+0x18]
    a.db({ 0x4D, 0x8B, 0x4C, 0x24, 0x20 });                // mov  r9,[r12+0x20]
    a.db({ 0xF3, 0x41, 0x0F, 0x10, 0x44, 0x24, 0x50 });    // movss xmm0,[r12+0x50]
    a.db({ 0xF3, 0x41, 0x0F, 0x10, 0x4C, 0x24, 0x54 });    // movss xmm1,[r12+0x54]
    a.db({ 0x4D, 0x8B, 0x54, 0x24, 0x28 });                // mov  r10,[r12+0x28]
    a.db({ 0x4C, 0x89, 0x54, 0x24, 0x20 });                // mov  [rsp+0x20],r10
    a.db({ 0x4D, 0x8B, 0x54, 0x24, 0x30 });                // mov  r10,[r12+0x30]
    a.db({ 0x4C, 0x89, 0x54, 0x24, 0x28 });                // mov  [rsp+0x28],r10
    a.db({ 0x4D, 0x8B, 0x54, 0x24, 0x38 });                // mov  r10,[r12+0x38]
    a.db({ 0x4C, 0x89, 0x54, 0x24, 0x30 });                // mov  [rsp+0x30],r10
    a.db({ 0x4D, 0x8B, 0x54, 0x24, 0x40 });                // mov  r10,[r12+0x40]
    a.db({ 0x4C, 0x89, 0x54, 0x24, 0x38 });                // mov  [rsp+0x38],r10
    a.db({ 0x4D, 0x8B, 0x54, 0x24, 0x48 });                // mov  r10,[r12+0x48]
    a.db({ 0x4C, 0x89, 0x54, 0x24, 0x40 });                // mov  [rsp+0x40],r10
    a.db({ 0xFF, 0x43, 0x34 });                            // inc  dword [rbx+JOB_CALLS]
    a.db({ 0x48, 0x89, 0x43, 0x38 });                      // mov  [rbx+JOB_FN],rax
    a.db({ 0xFF, 0xD0 });                                  // call rax
    a.db({ 0x49, 0x89, 0x44, 0x24, 0x58 });                // mov  [r12+0x58],rax
    a.db({ 0x41, 0x8B, 0x44, 0x24, 0x60 });                // mov  eax,[r12+0x60]
    a.db({ 0xA8, 0x01 });                                  // test al,1
    const size_t jzN1 = a.jcc8(0x74);                      // jz   next
    a.db({ 0x48, 0x8B, 0x43, 0x10 });                      // mov  rax,[rbx+JOB_TRACER]
    a.db({ 0x48, 0x85, 0xC0 });                            // test rax,rax
    const size_t jzN2 = a.jcc8(0x74);                      // jz   next
    a.db({ 0x48, 0x8B, 0x80 }); a.dd((uint32_t)soff::m_pGameSceneNode); // mov rax,[rax+m_pGameSceneNode]
    a.db({ 0x48, 0x85, 0xC0 });                            // test rax,rax
    const size_t jzN3 = a.jcc8(0x74);                      // jz   next
    a.db({ 0x0F, 0x10, 0x90 }); a.dd((uint32_t)soff::m_vecAbsOrigin); // movups xmm2,[rax+m_vecAbsOrigin]
    a.db({ 0x41, 0x0F, 0x11, 0x54, 0x24, 0x68 });          // movups [r12+0x68],xmm2
    const size_t next = a.here();
    a.fix8(jzN1, next); a.fix8(jzN2, next); a.fix8(jzN3, next);
    a.db({ 0x49, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00 });    // add  r12,0x80
    a.db({ 0x41, 0xFF, 0xCE });                            // dec  r14d
    const size_t jnz = a.jcc32(0x85);                      // jnz  loop - rel32: the
    a.fix32(jnz, loop);                                    //  back edge is 150 bytes
    a.db({ 0xE9 }); const size_t jmpOver = a.here(); a.dd(0); // jmp finish (skip bad stub)
    const size_t bad = a.here();
    a.fix32(jzBad1, bad); a.fix32(jnzBad2, bad);
    a.db({ 0xC7, 0x43, 0x18, 0x01, 0x00, 0x00, 0x00 });    // mov  dword [rbx+JOB_BAD],1
    a.db({ 0xE9 }); const size_t jmpFin = a.here(); a.dd(0);
    const size_t finish = a.here();
    a.fix32(jmpOver, finish);
    a.fix32(jmpFin, finish);
    a.fix32(jzFin, finish);
    a.db({ 0x31, 0xC0 });                                  // xor  eax,eax - the
                                                           //  parked function must
                                                           //  return 0 to its caller
    a.db({ 0xC7, 0x43, 0x08, 0x01, 0x00, 0x00, 0x00 });    // mov  dword [rbx+JOB_DONE],1
    a.db({ 0xC7, 0x03, 0x00, 0x00, 0x00, 0x00 });          // mov  dword [rbx+JOB_RUN],0
    const size_t epi = a.here();
    a.fix32(jzEpi, epi);
    a.db({ 0x48, 0x83, 0xC4, 0x48 });                      // add  rsp,0x48
    a.db({ 0x41, 0x5E });                                  // pop  r14
    a.db({ 0x41, 0x5D });                                  // pop  r13
    a.db({ 0x41, 0x5C });                                  // pop  r12
    a.db({ 0x5B });                                        // pop  rbx
    a.db({ 0xC3 });                                        // ret
    return a.b;
}

static bool WriteBlob(Target& t)
{
    const std::vector<uint8_t> blob = BuildBlob(t.scratch + SC_JOB);
    if (!t.WriteCode(t.scratch + SC_BLOB, blob.data(), blob.size())) return false;
    FlushInstructionCache(t.h, (LPCVOID)(t.scratch + SC_BLOB), blob.size());
    g_blobLen = blob.size();
    if (g_verbose) printf("    blob %zu bytes at 0x%llX\n", g_blobLen,
                          (unsigned long long)(t.scratch + SC_BLOB));
    return true;
}

static bool InstallOne(Target& t, HijackSite& s, uint64_t target)
{
    const uint64_t va = t.base + s.rva;
    if (!t.Rd(va, s.orig, sizeof(s.orig))) return false;

    uint8_t jmp[14] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };   // jmp qword ptr [rip+0]
    memcpy(jmp + 6, &target, 8);

    const uint8_t park = 0xC3;
    if (!t.WriteCode(va, &park, 1)) return false;               // 1) park
    if (!t.WriteCode(va + 1, jmp + 1, 13))                      // 2) the rest
    {
        t.WriteCode(va, s.orig, 1);
        return false;
    }
    FlushInstructionCache(t.h, (LPCVOID)va, 14);
    if (!t.WriteCode(va, jmp, 1))                               // 3) publish
    {
        t.WriteCode(va + 1, s.orig + 1, 13);
        t.WriteCode(va, s.orig, 1);
        FlushInstructionCache(t.h, (LPCVOID)va, 14);
        return false;
    }
    FlushInstructionCache(t.h, (LPCVOID)va, 14);
    s.on = true;
    if (g_verbose) printf("    hijacked %-16s 0x%llX -> 0x%llX\n",
                          s.name, (unsigned long long)va, (unsigned long long)target);
    return true;
}

static bool InstallHijack(Target& t)
{
    if (g_hijackOn) return true;
    const uint64_t target = t.scratch + SC_BLOB;
    int n = 0;
    for (int i = 0; i < g_siteCount; ++i)
        if (InstallOne(t, g_sites[i], target)) ++n;
    g_hijackOn = (n > 0);
    if (!g_hijackOn) printf("[-] no preview entry point could be hijacked\n");
    return g_hijackOn;
}

static void RemoveHijack(Target& t)
{
    if (!g_hijackOn) return;
    const uint8_t park = 0xC3;
    for (int i = g_siteCount - 1; i >= 0; --i)
    {
        HijackSite& s = g_sites[i];
        if (!s.on) continue;
        const uint64_t va = t.base + s.rva;
        t.WriteCode(va, &park, 1);
        t.WriteCode(va + 1, s.orig + 1, 13);
        FlushInstructionCache(t.h, (LPCVOID)va, 14);
        t.WriteCode(va, s.orig, 1);
        FlushInstructionCache(t.h, (LPCVOID)va, 14);
        s.on = false;
        if (g_verbose) printf("    restored %s\n", s.name);
    }
    g_hijackOn = false;
}

// Holding the callback means keeping the hijack in place: the game's per-frame
// prediction never runs, so a marker we painted is not overwritten.  The solve
// uses the same hijack, so both owners share it.
static bool ParkPreviewCallback(Target& t) { return InstallHijack(t); }
static void ReleasePreviewCallback(Target& t) { RemoveHijack(t); }

// Hand a queue of entries to the game thread and wait for it to drain.  Returns
// false on timeout, on a dead process, or when the game never called back.
static bool RunQueue(Target& t, const uint8_t* entries, int n, uint64_t tracer, int timeoutMs,
                     V3* samples = nullptr, int maxSamples = 0, int* outSamples = nullptr)
{
    if (outSamples) *outSamples = 0;
    if (n <= 0 || n > kMaxEntries) return false;
    const uint32_t zero = 0, cnt = (uint32_t)n, one = 1;
    uint8_t hdr[JOB_ENTRIES];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr + JOB_RUN, &zero, 4);
    memcpy(hdr + JOB_COUNT, &cnt, 4);
    memcpy(hdr + JOB_DONE, &zero, 4);
    memcpy(hdr + JOB_TRACER, &tracer, 8);
    if (!t.Wr(t.scratch + SC_JOB, hdr, sizeof(hdr))) return false;
    if (!t.Wr(t.scratch + SC_JOB + JOB_ENTRIES, entries, (size_t)n * kEntrySize)) return false;
    if (!t.Wr(t.scratch + SC_JOB + JOB_RUN, &one, 4)) return false;
    t.calls += n;

    // The blob raises JOB_DONE and then clears JOB_RUN, so wait for both: if we
    // only watched JOB_DONE and immediately armed the next batch, the game thread
    // could still be between those two stores and wipe our fresh JOB_RUN.
    // While we wait, keep sampling the progress slots the blob maintains (hits,
    // call count, the target of the call in flight).  If cs2 dies we can then say
    // exactly which game function it died in.
    uint32_t lastCalls = 0;
    uint64_t lastFn = 0;
    auto progress = [&]()
    {
        uint32_t sc[4] = { 0, 0, 0, 0 };               // hits, calls, fn lo, fn hi
        if (t.Rd(t.scratch + SC_JOB + JOB_HITS, sc, sizeof(sc)) && sc[1])
        {
            lastCalls = sc[1];
            memcpy(&lastFn, &sc[2], 8);
        }
    };
    auto report = [&]()
    {
        progress();
        const char* name = "?";
        if (lastFn == t.base + coff::fnThrowCalc)      name = "throw calc";
        else if (lastFn == t.base + coff::fnGrenadeSim) name = "grenade sim";
        printf("[-] queue: %u call(s) issued, last target %s (0x%llX)\n",
               lastCalls, name, (unsigned long long)lastFn);
    };

    // Optional trajectory capture: the sim runs on the game thread, so while it
    // flies we sample the tracer's absolute origin from here.  One
    // ReadProcessMemory costs a few microseconds - roughly one physics substep -
    // which is exactly the resolution needed to score "does the arc pass through
    // the target" instead of only "where does it come to rest".
    uint64_t sampleNode = 0;
    if (samples && maxSamples > 0)
    {
        sampleNode = t.Read<uint64_t>(tracer + soff::m_pGameSceneNode);
        if (!sampleNode) samples = nullptr;
    }
    const bool samp = (samples != nullptr);
    int ns = 0, seen = 0, spin = 0;

    const DWORD t0 = GetTickCount();
    for (;;)
    {
        uint8_t st[0x40];                  // RUN..JOB_FN inclusive
        if (t.Rd(t.scratch + SC_JOB, st, sizeof(st)))
        {
            uint32_t run = 0, done = 0, calls = 0;
            memcpy(&run,   st + JOB_RUN,   4);
            memcpy(&done,  st + JOB_DONE,  4);
            memcpy(&calls, st + JOB_CALLS, 4);
            memcpy(&lastFn, st + JOB_FN, 8);
            lastCalls = calls;
            if (done && !run)
            {
                if (outSamples) *outSamples = ns;
                return true;
            }
            // calls >= 2 means the sim entry is already in flight (the throw calc
            // is call #1), so what we sample below is the arc and not the position
            // the previous candidate left the tracer at.
            if (samp && calls >= 2 && ns < maxSamples)
            {
                V3 p{};
                if (t.Rd(sampleNode + soff::m_vecAbsOrigin, &p, sizeof(V3)))
                {
                    if (seen >= 3) samples[ns++] = p;
                    ++seen;
                }
            }
        }
        if ((int)(GetTickCount() - t0) > timeoutMs) break;
        if ((++spin & 511) == 0)
        {
            DWORD ec = 0;
            if (!t.Alive(&ec))
            {
                if (outSamples) *outSamples = ns;
                printf("[-] cs2.exe exited (0x%lX)\n", ec); report(); return false;
            }
        }
        if (!samp) Sleep(1);
    }
    if (outSamples) *outSamples = ns;
    report();
    t.Wr(t.scratch + SC_JOB + JOB_RUN, &zero, 4);
    return false;
}

// Run one arbitrary function on the game thread through the same blob queue used
// by the grenade sim.  The server setter and cast_ray both touch engine/server
// globals owned by the game thread, so this is the safe path; Target::Call is
// only a last-resort fallback when the preview callback cannot be hijacked.
static bool CallOnGameThread(Target& t, uint64_t fn, const uint64_t* args, int nargs,
                             uint64_t* ret = nullptr)
{
    // The cast_ray capture stub lives in our own scratch page; it is the one
    // non-game address we let the game thread execute.
    if (fn != t.scratch + SC_STACKSTUB && !IsServerCode(t, fn) && !IsClientCode(t, fn)) return false;
    bool owned = false;
    if (!g_hijackOn)
    {
        owned = InstallHijack(t);
        if (!owned) return false;
    }
    uint8_t e[kEntrySize];
    memset(e, 0, sizeof(e));
    memcpy(e + 0x00, &fn, 8);
    for (int i = 0; i < nargs && i < 9; ++i) memcpy(e + 0x08 + 8 * i, &args[i], 8);
    bool ok = RunQueue(t, e, 1, 0, 2500);
    if (ok && ret)
    {
        uint8_t out[kEntrySize];
        memset(out, 0, sizeof(out));
        if (t.Rd(t.scratch + SC_JOB + JOB_ENTRIES, out, sizeof(out)))
            memcpy(ret, out + 0x58, 8);
        else
            ok = false;
    }
    if (owned) RemoveHijack(t);
    return ok;
}

// Build the CCommandContext the server resolver wants.  The real client
// controller keeps its CCommandContext at controller+0x608; its +4 dword is the
// local player slot (0 in a local/listen game).  --slot=N overrides it.
static bool ServerContext(const Target& t, uint64_t clientPawn, uint64_t& ctx)
{
    if (g_serverSlot >= 0)
    {
        uint8_t b[0x10];
        memset(b, 0, sizeof(b));
        memcpy(b + 4, &g_serverSlot, 4);
        if (!t.Wr(t.scratch + SC_SRVCTX, b, sizeof(b))) return false;
        ctx = t.scratch + SC_SRVCTX;
        return true;
    }
    const uint32_t h = t.Read<uint32_t>(clientPawn + srv::m_hController);
    const uint64_t ctrl = EntityByHandle(t, h);
    if (ctrl)
    {
        const int slot = t.Read<int32_t>(ctrl + srv::m_CommandContext + srv::m_CommandContextSlot, -999);
        if (slot >= -1 && slot < 256)
        {
            ctx = ctrl + srv::m_CommandContext;
            return true;
        }
    }
    uint8_t b[0x10];
    memset(b, 0, sizeof(b));
    const int slot = 0;
    memcpy(b + 4, &slot, 4);
    if (!t.Wr(t.scratch + SC_SRVCTX, b, sizeof(b))) return false;
    ctx = t.scratch + SC_SRVCTX;
    return true;
}

// True when the per-frame preview callback is likely running (grenade in hand
// and the preview convar cached on).  In that case both server calls can ride
// the game-thread blob queue; otherwise they go through a plain remote thread,
// which is also what keeps P usable while holding a rifle.
static bool PreviewQueueLikely(Target& t, uint64_t clientPawn)
{
    const uint64_t w = ActiveWeapon(t, clientPawn);
    if (!w) return false;
    const int def = WeaponDefIndex(t, w);
    if (def < 43 || def > 48) return false;
    const uint64_t pv = t.Read<uint64_t>(t.base + coff::offPipreview);
    if (pv && t.Read<int>(pv + 88) == 0) return false;
    int idx = -1;
    if (!FindTracer(t, &idx)) return false;   // no preview tracer = callback is not running
    return true;
}

// Same server cast_ray, but run it on a private stack so its CGameTrace result
// survives the return.  This is what lets P use one server.dll call for both
// jobs: the game marks its own hit AND we read the exact hit point out of the
// trace result instead of re-implementing the ray in client.dll.
//
// Stack geometry (see kStackStub): top = scratch+SC_STACKSTUB, stub does
// sub rsp,0x20 then call -> entry rsp = top-0x28; cast_ray does
// push rbp/push rbx then lea rbp,[rsp-0x218] -> rbp = top-0x250.  Its
// CGameTrace result is at rbp-0x80 = top-0x2D0, so:
//   hit point  result+0x84 -> top-0x24C
//   fraction   result+0xAC -> top-0x224
//   startSolid result+0xBB -> top-0x215
static bool ServerCastRayPoint(Target& t, uint64_t clientPawn, RayHit& out)
{
    if (!t.server)
    {
        printf("[-] server.dll not found - direct cast_ray unavailable\n");
        return false;
    }
    uint64_t ctx = 0;
    if (!ServerContext(t, clientPawn, ctx)) return false;

    // clear the private stack so a stale result can never look like a hit
    std::vector<uint8_t> zero((size_t)(SC_STACKSTUB - SC_STACK), 0);
    if (!t.Wr(t.scratch + SC_STACK, zero.data(), zero.size())) return false;
    if (!t.Wr(t.scratch + SC_STACKSTUB, kStackStub, sizeof(kStackStub))) return false;

    const uint64_t top = t.scratch + SC_STACKSTUB;
    uint64_t a[3] = { ctx, top, t.server + srv::fnCastRay };
    const bool queued = PreviewQueueLikely(t, clientPawn);
    bool ok = queued && CallOnGameThread(t, t.scratch + SC_STACKSTUB, a, 3);
    if (!ok) ok = t.Call(t.scratch + SC_STACKSTUB, a, 3);
    if (!ok) return false;

    const uint64_t rp = top - 0x2D0;
    const V3 hit = t.Read<V3>(rp + trace::m_vecEndPos);
    const float frac = t.Read<float>(rp + trace::m_flFraction, 1.0f);
    const uint8_t solid = t.Read<uint8_t>(rp + trace::m_bStartSolid, 0);

    out.point = hit;
    out.fraction = frac;
    out.startSolid = (solid != 0);
    out.hit = (frac < 1.0f);

    const uint64_t node = t.Read<uint64_t>(clientPawn + soff::m_pGameSceneNode);
    V3 eye = v3(0, 0, 0);
    if (node) eye = t.Read<V3>(node + soff::m_vecAbsOrigin) + t.Read<V3>(clientPawn + soff::m_vecViewOffset);
    out.dist = dist(eye, out.point);
    if (g_verbose)
        printf("    server cast_ray: point %.2f %.2f %.2f  frac %.3f  solid %u\n",
               out.point.x, out.point.y, out.point.z, out.fraction, (unsigned)solid);
    return true;
}

// server.dll setang implementation.  Resolve the server-side pawn from the
// command context, then call the plain QAngle setter (the same one setang uses
// for its argc<5 path).  Neither step reads sv_cheats.
static bool ServerSetAng(Target& t, uint64_t clientPawn, float pitch, float yaw, float roll)
{
    if (!t.server)
    {
        printf("[-] server.dll not found - direct setang unavailable\n");
        return false;
    }
    uint64_t ctx = 0;
    if (!ServerContext(t, clientPawn, ctx)) return false;
    const bool queued = PreviewQueueLikely(t, clientPawn);
    uint64_t sp = 0;
    uint64_t a1[1] = { ctx };
    bool ok = queued && CallOnGameThread(t, t.server + srv::fnCtxPawn, a1, 1, &sp) && sp != 0;
    if (!ok)
    {
        if (!t.Call(t.server + srv::fnCtxPawn, a1, 1, &sp) || !sp) return false;
        ok = true;
    }
    float q[3] = { pitch, yaw, roll };
    if (!t.Wr(t.scratch + SC_QANGLE, q, sizeof(q))) return false;
    uint64_t a2[2] = { sp, t.scratch + SC_QANGLE };
    if (queued && CallOnGameThread(t, t.server + srv::fnSetAng, a2, 2)) return true;
    if (queued && g_verbose) printf("    setang: game-thread setter failed, trying direct call\n");
    return t.Call(t.server + srv::fnSetAng, a2, 2);
}

// Ask the game for its own tracer instead of guessing from the entity list.
// vfunc 0xD58 on the weapon yields the entity index the preview hands to
// CEntitySpawner<CGrenadeTracer>::GetOrSpawn, and the spawn itself is
// main-thread-only, so it goes through the queue exactly like the game's own
// per-frame call in sub_1807DF300.  What comes back is the live tracer the
// preview would have simulated, which is the only pointer safe to hand to
// sub_1810CC840.
static uint64_t TracerFromGame(Target& t, uint64_t weapon)
{
    if (!weapon || !g_hijackOn) return 0;
    // Only grenades expose the "tracer type" virtual at +0xD58.  Calling that
    // slot on a rifle/knife jumps to an unrelated function with the wrong
    // signature and takes cs2 down, so refuse anything that is not a grenade.
    {
        const int d = WeaponDefIndex(t, weapon);
        if (d < 43 || d > 48) return 0;
    }
    const uint64_t vt = t.Read<uint64_t>(weapon);
    if (!IsClientCode(t, vt)) return 0;
    const uint64_t typeFn = t.Read<uint64_t>(vt + 0xD58);
    if (!IsClientCode(t, typeFn)) return 0;

    uint64_t idx = 0;
    const uint64_t aw[1] = { weapon };
    if (!t.Call(typeFn, aw, 1, &idx)) return 0;

    uint8_t e[kEntrySize];
    memset(e, 0, sizeof(e));
    const uint64_t a[3] = { t.base + coff::fnGetTracer, idx, 0 };
    for (int k = 0; k < 3; ++k) memcpy(e + 8 * k, &a[k], 8);
    if (!RunQueue(t, e, 1, 0, 1500)) return 0;

    uint8_t out[kEntrySize];
    memset(out, 0, sizeof(out));
    if (!t.Rd(t.scratch + SC_JOB + JOB_ENTRIES, out, sizeof(out))) return 0;
    uint64_t tr = 0;
    memcpy(&tr, out + 0x58, 8);
    return tr;
}

// ---------------------------------------------------------------------------
// O: grenade throw solver
// ---------------------------------------------------------------------------
// What the throw actually starts from.  sub_1808CD610 is the function the
// per-frame preview calls (with a6 = 1) to get these four vectors, so asking it
// is the only way to be sure we use the same eye position, trace start and
// inherited velocity as the game.  Reading them ourselves looked equivalent and
// was not: the preview takes the eye and the pawn centre from the stashed
// grenade parameters (m_vecStashedGrenadeThrowPosition 0x1F64,
// m_vecStashedGrenadeThrowPawnCenter 0x1F70, m_vecStashedVelocity 0x1F7C), not
// from the scene node and m_vecAbsVelocity.
struct ThrowParams
{
    V3   angles{}, eye{}, start{}, vel{};
    bool ok = false;
};

static bool GetThrowParams(Target& t, uint64_t pawn, ThrowParams& out)
{
    if (!pawn) return false;
    if (!t.Read<uint64_t>(pawn + soff::m_pWeaponServices)) return false;
    const uint64_t fn = t.base + coff::fnThrowParams;
    if (!IsClientCode(t, fn)) return false;
    const uint64_t pA = t.scratch + SC_T_ANGLES, pE = t.scratch + SC_T_EYE,
                   pS = t.scratch + SC_T_START, pV = t.scratch + SC_T_VEL;
    const uint64_t a[6] = { pawn, pA, pE, pS, pV, 1 };
    if (!t.Call(fn, a, 6)) return false;
    out.angles = t.Read<V3>(pA);
    out.eye    = t.Read<V3>(pE);
    out.start  = t.Read<V3>(pS);
    out.vel    = t.Read<V3>(pV);
    // The stashed fields are only filled while a throw is being prepared; a
    // zero or far-away eye means we are looking at garbage, so let the caller
    // fall back to the scene-node eye.
    const V3 org = EntityOrigin(t, pawn);
    out.ok = len(out.eye - org) < 300.0f && out.eye.x != 0.0f;
    return out.ok;
}

struct ThrowCtx
{
    Target*  t = nullptr;
    uint64_t pawn = 0, weapon = 0, tracer = 0;
    V3       eye{}, start{}, playerVel{};
    float    strength = 1.0f, throwVel = 750.0f, gravity = 320.0f;
    V3       target{};
    float    radius = 24.0f;
    int      evals = 0;
    bool     tracerGone = false;
    bool     upgraded = false;       // tracer already asked for via TracerFromGame
    bool     elastInit = false;      // bounce elasticity fixed on the adopted tracer
    int      retries = 0;            // in-blob guard re-resolve attempts
    bool     hasSeed = false;        // evaluate the current aim before searching
    float    seedYaw = 0.0f, seedPitch = 0.0f;  // the player's current view
    bool     scanAroundAim = false;  // second pass: sweep the whole circle around the view
    float    aimYaw = 0.0f;          // the direction the player is looking (yaw, deg)
    float    bestDist = 1e30f, bestYaw = 0.0f, bestPitch = 0.0f;  // best REST point
    float    bestLandDist = 1e30f;   // resting point distance (== bestDist, kept for prints)
    float    bestArcDist = 1e30f;    // closest the arc ever got (first impact / fly-by)
    int      bestBounce = 0;         // bounces the winning candidate's arc made
    V3       bestLand{}, bestNear{}; // resting point, and the closest arc sample
    struct Hit { float yaw, pitch, score; V3 land; };
    std::vector<Hit> hits;            // every candidate that scored under the print limit
};

struct Cand { float yaw, pitch; };

// Evaluate up to kMaxCand candidates in a single round trip through the game
// thread: each candidate becomes two queue entries (throw calc, then sim) and
// the blob samples the tracer's origin right after the sim returns, so the
// landing point is read at the only moment it is guaranteed to be ours.
static bool EvalBatch(ThrowCtx& c, const Cand* cs, int n, float* dists, V3* lands = nullptr, float* arcs = nullptr)
{
    Target& t = *c.t;
    // The tracer is a pooled entity: if the game recycled it mid-solve the next
    // call would simulate a freed object.  So re-check it before every batch and
    // adopt a fresh one instead of giving up.
    //
    // For the first batch of a solve, ask the game itself: its own preview gets
    // the tracer from CEntitySpawner::GetOrSpawn, and that is the pointer that is
    // guaranteed to still be alive.  Scanning the entity list only proves that
    // *some* entity carries the CGrenadeTracer vtable - a slot the game has
    // already released keeps the vtable for a while and then gets recycled,
    // which is how we used to crash inside SetAbsOrigin.
    if (!c.upgraded)
    {
        c.upgraded = true;
        const uint64_t gtr = TracerFromGame(t, c.weapon);
        if (TracerHealthy(t, gtr))
        {
            if (g_verbose && gtr != c.tracer)
                printf("    tracer from the game's spawner 0x%llX -> 0x%llX\n",
                       (unsigned long long)c.tracer, (unsigned long long)gtr);
            c.tracer = gtr;
        }
        else if (g_verbose)
            printf("    tracer from the game's spawner unavailable - keeping 0x%llX\n",
                   (unsigned long long)c.tracer);
    }
    if (!TracerHealthy(t, c.tracer))
    {
        int idx = -1;
        uint64_t fresh = TracerFromGame(t, c.weapon);
        if (!TracerHealthy(t, fresh)) fresh = FindTracer(t, &idx);
        if (!TracerHealthy(t, fresh))
        {
            c.tracerGone = true;
            return false;
        }
        if (g_verbose)
            printf("    tracer re-resolved 0x%llX -> 0x%llX\n",
                   (unsigned long long)c.tracer, (unsigned long long)fresh);
        c.tracer = fresh;
    }
    // The bounce elasticity has to be fixed on the tracer we are actually going
    // to simulate, not on whatever FindTracer saw before EvalBatch upgraded to the
    // game's own spawner.  Doing it here means the value always lands on the right
    // entity; RestoreElast() at the end of the solve puts it back.
    if (!c.elastInit)
    {
        c.elastInit = true;
        ForceElast(t, c.tracer, c.weapon);
    }
    if (n <= 0) return true;
    if (n > kMaxCand) n = kMaxCand;

    std::vector<uint8_t> ents((size_t)n * 2 * kEntrySize, 0);
    for (int i = 0; i < n; ++i)
    {
        const uint64_t slot = t.scratch + SC_CAND + (uint64_t)i * 0x50;
        t.Write<V3>(slot + 0x00, v3(cs[i].pitch, cs[i].yaw, 0.0f));  // QAngle (pitch,yaw,roll)
        t.Write<V3>(slot + 0x0C, c.eye);
        t.Write<V3>(slot + 0x18, len(c.start) > 0.01f ? c.start : c.eye);  // a4: trace start
        t.Write<V3>(slot + 0x24, c.playerVel);

        uint8_t* e0 = ents.data() + (size_t)(2 * i) * kEntrySize;
        uint8_t* e1 = e0 + kEntrySize;
        const uint64_t a[10] = {
            t.base + coff::fnThrowCalc,   // 0x00 fn
            c.pawn,                       // 0x08 a1 = the pawn (the game passes
                                          // the pawn, not the weapon: it is only
                                          // used for the collision group/attr of
                                          // the 16 u pull-back trace)
            slot + 0x00,                  // 0x10 a2 angles
            slot + 0x0C,                  // 0x18 a3 origin (in/out)
            slot + 0x18,                  // 0x20 a4 trace start (pawn centre)
            slot + 0x24,                  // 0x28 a5 player velocity
            fbits(c.throwVel),            // 0x30 a6 (xmm0 also set below)
            fbits(c.strength),            // 0x38 a7 (xmm1 also set below)
            slot + 0x30,                  // 0x40 a8 -> outOrigin
            slot + 0x3C                   // 0x48 a9 -> outVelocity
        };
        for (int k = 0; k < 10; ++k) memcpy(e0 + 8 * k, &a[k], 8);
        const uint32_t xv = (uint32_t)a[6], xs = (uint32_t)a[7];
        memcpy(e0 + 0x50, &xv, 4);            // xmm0 = throw speed
        memcpy(e0 + 0x54, &xs, 4);            // xmm1 = throw strength

        // sub_1810CC840(tracer, &origin, &velocity): all three arguments matter -
        // a3 is the velocity the sim starts from, and leaving it NULL made
        // SetAbsVelocity read through a null pointer (the 0xC0000005 in
        // sub_18022B240).  a2 = the throw origin we just computed, a3 = its
        // velocity, both produced by the throw-calc entry above.
        const uint64_t s[4] = { t.base + coff::fnGrenadeSim, c.tracer,
                                slot + 0x30, slot + 0x3C };
        for (int k = 0; k < 4; ++k) memcpy(e1 + 8 * k, &s[k], 8);
        const uint32_t flag = 1 | 2;          // bit0 sample origin, bit1 guard the tracer
        memcpy(e1 + 0x60, &flag, 4);
        const uint64_t wantVt = t.base + coff::vtGrenadeTracer;
        memcpy(e1 + 0x70, &wantVt, 8);        // the blob checks [a1] against this
    }

    // One candidate at a time can afford a trajectory capture: while the sim runs
    // we sample the tracer every few microseconds, which turns the score from
    // "where did it come to rest" into "how close did the arc get to the target".
    // That is the difference between "no solution" and a hit when the target sits
    // on a ledge, a crate or a wall face.
    static std::vector<V3> g_samples;
    const bool wantTraj = (n == 1);
    int nSamp = 0;
    if (wantTraj) g_samples.assign(8192, V3{});
    if (!RunQueue(t, ents.data(), n * 2, c.tracer, 4000,
                  wantTraj ? g_samples.data() : nullptr,
                  wantTraj ? (int)g_samples.size() : 0, &nSamp))
        return false;

    // The blob refuses to simulate a tracer whose vtable changed since we
    // checked it - the pooled tracer died in the few microseconds between our
    // health check and the game thread picking the queue up, which is exactly
    // the race that used to crash SetAbsOrigin.  Re-resolve and try again.
    {
        uint32_t bad = 0;
        t.Rd(t.scratch + SC_JOB + JOB_BAD, &bad, 4);
        if (bad)
        {
            const uint32_t z = 0;
            t.Wr(t.scratch + SC_JOB + JOB_BAD, &z, 4);
            if (++c.retries > 6) { c.tracerGone = true; return false; }
            int idx = -1;
            uint64_t fresh = TracerFromGame(t, c.weapon);
            if (!TracerHealthy(t, fresh)) fresh = FindTracer(t, &idx);
            if (!TracerHealthy(t, fresh)) { c.tracerGone = true; return false; }
            if (g_verbose)
                printf("    the tracer died between the check and the call - "
                       "re-resolved 0x%llX -> 0x%llX, retrying\n",
                       (unsigned long long)c.tracer, (unsigned long long)fresh);
            c.tracer = fresh;
            c.elastInit = false;   // re-fix elasticity on the adopted tracer
            return EvalBatch(c, cs, n, dists, lands, arcs);
        }
    }

    std::vector<uint8_t> out((size_t)n * 2 * kEntrySize, 0);
    if (!t.Rd(t.scratch + SC_JOB + JOB_ENTRIES, out.data(), out.size())) return false;
    for (int i = 0; i < n; ++i)
    {
        V3 land{};
        memcpy(&land, out.data() + (size_t)(2 * i + 1) * kEntrySize + 0x68, sizeof(V3));
        // The sim already ran the full bounce physics on the game thread, so
        // 'land' is where the grenade comes to REST after every bounce.  Score
        // against that - aiming the first impact at the target made the grenade
        // bounce away and miss.  The closest arc point is kept only as a
        // fallback for a target you cannot rest on (a wall or a ledge).
        const float landD = scoreDist(land, c.target);   // horizontal, penalised beyond the vertical slack
        float arcD = landD;
        V3    nearPt = land;
        if (wantTraj)
        {
            for (int s = 0; s < nSamp; ++s)
            {
                const float d = scoreDist(g_samples[(size_t)s], c.target);
                if (d < arcD) { arcD = d; nearPt = g_samples[(size_t)s]; }
            }
        }
        if (dists) dists[i] = landD;      // optimise the resting point (bounces included)
        if (lands) lands[i] = land;
        if (arcs)  arcs[i]  = arcD;
        if (landD < 50.0f && c.hits.size() < 400000)
            c.hits.push_back({ cs[i].yaw, cs[i].pitch, landD, land });
        ++c.evals;
        if (landD < c.bestDist)
        {
            c.bestDist = landD; c.bestLandDist = landD;
            c.bestYaw = cs[i].yaw; c.bestPitch = cs[i].pitch;
            c.bestLand = land;
            c.bestArcDist = arcD; c.bestNear = nearPt;   // arc of the chosen solution
            if (wantTraj)
            {
                int bc = 0;
                for (int s2 = 1; s2 + 1 < nSamp; ++s2)
                {
                    const float z0 = g_samples[(size_t)s2 - 1].z,
                                z1 = g_samples[(size_t)s2].z,
                                z2 = g_samples[(size_t)s2 + 1].z;
                    if (z1 < z0 && z1 <= z2) ++bc;
                }
                c.bestBounce = bc;
            }
        }
    }
    return true;
}

// analytic seed: elevation that puts a projectile of speed v at horizontal
// distance d and height h (h > 0 == target above the thrower)
static int BallisticSeeds(float v, float g, float d, float h, float* pitchOut)
{
    if (d < 1.0f || v < 1.0f) return 0;
    const float v2 = v * v;
    const float disc = v2 * v2 - g * (g * d * d + 2.0f * h * v2);
    if (disc < 0.0f) return 0;
    const float s = sqrtf(disc);
    const float t1 = atanf((v2 + s) / (g * d));   // high arc
    const float t2 = atanf((v2 - s) / (g * d));   // low arc
    const float k = 57.29577951308232f;
    pitchOut[0] = -t2 * k;   // CS: positive pitch looks down
    pitchOut[1] = -t1 * k;
    return 2;
}

static bool TrailFirstContact(Target& t, uint64_t tracer, V3& first, int& nSeg, int& bounces);

// Print every candidate that landed within 'lim' units (deduped by aim), best first.
static void PrintHits(ThrowCtx& c, const char* tag, float lim)
{
    std::sort(c.hits.begin(), c.hits.end(),
              [](const ThrowCtx::Hit& a, const ThrowCtx::Hit& b) { return a.score < b.score; });
    std::vector<ThrowCtx::Hit> used;
    for (const auto& h : c.hits)
    {
        bool dup = false;
        for (const auto& u : used)
            if (fabsf(u.yaw - h.yaw) <= 0.15f && fabsf(u.pitch - h.pitch) <= 0.15f) { dup = true; break; }
        if (dup) continue;
        used.push_back(h);
    }
    if (used.empty()) { printf("[%s] no candidate landed within %.0f u\n", tag, lim); return; }
    printf("[%s] %d distinct angle(s) within %.0f u, best first:\n", tag, (int)used.size(), lim);
    int shown = 0;
    for (const auto& h : used)
    {
        printf("[%s]   %5.1f u  setang %.2f %.2f  land %.1f %.1f %.1f\n",
               tag, h.score, h.pitch, h.yaw, h.land.x, h.land.y, h.land.z);
        if (++shown >= 40) { if ((int)used.size() > shown) printf("[%s]   ... %d more\n", tag, (int)used.size() - shown); break; }
    }
}

static bool SolveThrow(ThrowCtx& c, int maxEvals)
{
    Target& t = *c.t;
    const V3 to = c.target - c.eye;
    const float horiz = sqrtf(to.x * to.x + to.y * to.y);
    const float yaw0 = atan2f(to.y, to.x) * 57.29577951308232f;

    float seeds[2] = { 0, 0 };
    const int nseed = BallisticSeeds(c.throwVel * (0.7f * c.strength + 0.3f), c.gravity,
                                     horiz, to.z, seeds);

    // "inside the sphere" is not the goal - drive the RESTING point (after every
    // bounce) as close to the target as the discrete physics allows.
    const float tol = fminf(c.radius, 1.0f);

    // Evaluate a whole group of candidates in ONE round trip through the game
    // thread: EvalBatch fires throw-calc + sim for every candidate back to back,
    // and the blob lands each one's resting point into its own entry slot.  This
    // is what makes a dense search affordable - 30 candidates cost one frame,
    // not thirty.  Returns 1 (keep going), 0 (tolerance met) or -1 (failed).
    auto runGroup = [&](const Cand* cs, int n) -> int
    {
        int off = 0;
        while (off < n)
        {
            if (c.evals >= maxEvals) return 0;
            int m = n - off;
            if (m > kMaxCand) m = kMaxCand;
            if (!EvalBatch(c, cs + off, m, nullptr, nullptr)) return -1;
            off += m;
            if (c.bestDist <= tol) return 0;
        }
        return 1;
    };

    auto haveBest = [&]() -> bool { return c.bestDist < 1e29f; };

    // 0s) Crosshair-centred full-circle sweep (second pass only).
    //
    //     A bank shot - throw at a side wall and let it bounce onto the target -
    //     never lies anywhere near the bearing to the target, so the target-
    //     anchored sweeps above/below cannot see it.  The player, however, is
    //     usually looking at the wall.  Sweep the whole circle around the view
    //     direction (yaw +-180 deg) across a wide pitch band, keep the best
    //     resting point, then refine it locally; that is what lets the solver
    //     find bounce shots.
    if (c.scanAroundAim)
    {
        {
            std::vector<Cand> all; all.reserve(1200);
            static const float py[12] = { -60,-45,-35,-27,-20,-14,-8,0,10,22,38,55 };
            for (int iy = 0; iy < 90; ++iy)
            {
                const float dy = -180.0f + 4.0f * iy;
                for (int ip = 0; ip < 12; ++ip)
                    all.push_back({ c.aimYaw + dy, py[ip] });
            }
            const int r = runGroup(all.data(), (int)all.size());
            if (r < 0) return false;
            if (r == 0) goto solved;
        }
        if (g_verbose)
            printf("[solve] circle sweep: best %.1f u at yaw %.2f pitch %.2f - refining\n",
                   c.bestDist, c.bestYaw, c.bestPitch);
        // local pattern search 2 deg -> 0.05 deg around the circle winner
        for (float step = 2.0f; step >= 0.05f && c.evals < maxEvals; )
        {
            const float cy = c.bestYaw, cp = c.bestPitch, prev = c.bestDist;
            Cand cs[8]; int k = 0;
            for (int iy = -1; iy <= 1; ++iy)
                for (int ip = -1; ip <= 1; ++ip)
                {
                    if (!iy && !ip) continue;
                    cs[k++] = { cy + iy * step, clampf(cp + ip * step, -89.0f, 89.0f) };
                }
            const int r = runGroup(cs, k);
            if (r < 0) return false;
            if (r == 0) goto solved;
            if (c.bestDist >= prev - 1e-4f) step *= 0.5f;
        }
        // dense staircase pass around the winner (the landing point is discrete)
        {
            std::vector<Cand> all; all.reserve(3000);
            const float cy = c.bestYaw, cp = c.bestPitch;
            for (float dy = -0.5f; dy <= 0.5001f; dy += 0.02f)
                for (float dp = -0.5f; dp <= 0.5001f; dp += 0.02f)
                    all.push_back({ cy + dy, clampf(cp + dp, -89.0f, 89.0f) });
            const int r = runGroup(all.data(), (int)all.size());
            if (r < 0) return false;
            if (r == 0) goto solved;
        }
        goto solved;
    }

    // 0) the angle you are already aiming at.  The player usually presses the key
    //    with the crosshair roughly on a working shot (or right on the answer), so
    //    evaluate the current aim first and never lose it to the coarse sweep.
    if (c.hasSeed)
    {
        Cand csd[1] = { { c.seedYaw, clampf(c.seedPitch, -89.0f, 89.0f) } };
        const int r0 = runGroup(csd, 1);
        if (r0 < 0) return false;
        if (r0 == 0) goto solved;
    }

    // 1) analytic seeds (flat-ground ballistic solutions)
    if (nseed > 0)
    {
        Cand cs[2] = { { yaw0, clampf(seeds[0], -89.0f, 89.0f) },
                       { yaw0, clampf(seeds[1], -89.0f, 89.0f) } };
        const int r = runGroup(cs, nseed);
        if (r < 0) return false;
        if (r == 0) goto solved;
    }
    // 1b) No analytic seed exists when the throw inherits a large vertical speed
    //     (a jump throw) or the target sits beyond the flat-ground range.  In that
    //     case the pitch that actually drops the grenade on the target is nowhere
    //     near the naive +15 start, so sweep the whole legal pitch range at the
    //     line-of-sight yaw.  Without this the optimiser starts in the wrong basin
    //     and never tries the known-good jump-throw angle.
    if (nseed == 0)
    {
        const float yos[5] = { 0.0f, -3.0f, 3.0f, -6.0f, 6.0f };
        std::vector<Cand> all;
        all.reserve(5 * 46);
        for (int iy = 0; iy < 5; ++iy)
            for (float p = -89.0f; p <= 45.0f + 1e-3f; p += 3.0f)
                all.push_back({ yaw0 + yos[iy], clampf(p, -89.0f, 89.0f) });
        const int r = runGroup(all.data(), (int)all.size());
        if (r < 0) return false;
        if (r == 0) goto solved;
    }

    // 2) coarse grid around the best seed so far
    {
        const float dy[5] = { 0.0f, -2.0f, 2.0f, -4.0f, 4.0f };
        const float dp[5] = { 0.0f, -3.0f, 3.0f, -6.0f, 6.0f };
        const float gy = haveBest() ? c.bestYaw   : yaw0;
        const float gp = haveBest() ? c.bestPitch : 15.0f;
        Cand cs[25];
        int k = 0;
        for (float p : dp)
            for (float y : dy)
                cs[k++] = { gy + y, clampf(gp + p, -89.0f, 89.0f) };
        const int r = runGroup(cs, k);
        if (r < 0) return false;
        if (r == 0) goto solved;
    }
    // 2b) fine flat-band sweep.  A target on a thin ledge is only reachable with a
    //     low, near line-of-sight throw, and the resting point is a staircase in
    //     the aim angle, so the coarse/gradient steps leap straight over the narrow
    //     window.  Sweep a fine lattice of yaw (line-of-sight +-3 deg) x pitch
    //     (line-of-sight pitch -16..+6 deg) and keep the best resting point.
    if (c.bestDist > tol && c.evals < maxEvals)
    {
        const float losP = atan2f(to.z, (horiz > 0.01f ? horiz : 0.01f)) * 57.29577951308232f;
        std::vector<Cand> all;
        all.reserve(1600);
        for (float yd = -1.5f; yd <= 1.5f + 1e-4f; yd += 0.2f)
            for (float pd = -18.0f; pd <= 4.0f + 1e-4f; pd += 0.1f)
                all.push_back({ yaw0 + yd, clampf(losP + pd, -89.0f, 89.0f) });
        for (size_t off = 0; off < all.size(); off += (size_t)kMaxCand)
        {
            if (c.evals >= maxEvals) break;
            const size_t remain = all.size() - off;
            const int m = (int)(remain < (size_t)kMaxCand ? remain : (size_t)kMaxCand);
            if (!EvalBatch(c, all.data() + off, m, nullptr, nullptr)) return false;
            if (c.bestDist <= tol) break;
        }
        // 2b-2) refine that band finely.  The winning cell can sit inside a window
        //       narrower than the 0.3 deg lattice, so search +-0.45 deg at 0.02 deg
        //       around the best the coarse band found - this is the precision pass.
        if (c.bestDist > tol && c.evals < maxEvals)
        {
            const float cy = c.bestYaw, cp = c.bestPitch;
            std::vector<Cand> fin;
            fin.reserve(2300);
            for (float sy = -0.45f; sy <= 0.45f + 1e-4f; sy += 0.02f)
                for (float sp = -0.45f; sp <= 0.45f + 1e-4f; sp += 0.02f)
                    fin.push_back({ cy + sy, clampf(cp + sp, -89.0f, 89.0f) });
            for (size_t off = 0; off < fin.size(); off += (size_t)kMaxCand)
            {
                if (c.evals >= maxEvals) break;
                const size_t remain = fin.size() - off;
                const int m = (int)(remain < (size_t)kMaxCand ? remain : (size_t)kMaxCand);
                if (!EvalBatch(c, fin.data() + off, m, nullptr, nullptr)) return false;
                if (c.bestDist <= tol) break;
            }
        }
        if (c.bestDist <= tol) goto solved;
    }
    // 3) extreme-pitch sweep: a target at your feet needs a near-vertical throw
    {
        const float ex[9] = { -89.0f, -75.0f, -60.0f, -45.0f, -30.0f, 0.0f,
                              30.0f, 60.0f, 85.0f };
        Cand cs[9];
        for (int i = 0; i < 9; ++i) cs[i] = { c.bestYaw, ex[i] };
        const int r = runGroup(cs, 9);
        if (r < 0) return false;
        if (r == 0) goto solved;
    }
    // 4) 8-neighbour pattern search, step 1 deg -> 0.02 deg
    for (float step = 1.0f; step >= 0.02f && c.evals < maxEvals; )
    {
        const float prev = c.bestDist;
        const float cy = c.bestYaw, cp = c.bestPitch;
        Cand cs[8];
        int k = 0;
        for (int iy = -1; iy <= 1; ++iy)
            for (int ip = -1; ip <= 1; ++ip)
            {
                if (!iy && !ip) continue;
                cs[k++] = { cy + iy * step, clampf(cp + ip * step, -89.0f, 89.0f) };
            }
        const int r = runGroup(cs, k);
        if (r < 0) return false;
        if (r == 0) goto solved;
        if (c.bestDist >= prev - 1e-4f) step *= 0.5f;
    }
    // 5) dense local grid around the winner.  The landing point is a staircase in
    //    the aim angle (1/64 s integration + a bounce that stops at |v|<20 u/s),
    //    so a gradient-style search stalls a few units short no matter how fine
    //    the step gets.  Instead sample a fine lattice and take the minimum of the
    //    discrete resting distance directly - that is the real precision ceiling.
    if (c.bestDist > tol && c.evals < maxEvals)
    {
        const float cy = c.bestYaw, cp = c.bestPitch;
        const float half = 0.5f, stp = 0.02f;   // +-0.5 deg in 0.02 deg steps
        std::vector<Cand> all;
        all.reserve(2601);
        for (float sy = -half; sy <= half + 1e-4f; sy += stp)
            for (float sp = -half; sp <= half + 1e-4f; sp += stp)
                all.push_back({ cy + sy, clampf(cp + sp, -89.0f, 89.0f) });
        for (size_t off = 0; off < all.size(); off += (size_t)kMaxCand)
        {
            if (c.evals >= maxEvals) break;
            const size_t remain = all.size() - off;
            int m = (int)(remain < (size_t)kMaxCand ? remain : (size_t)kMaxCand);
            if (!EvalBatch(c, all.data() + off, m, nullptr, nullptr)) return false;
            if (c.bestDist <= tol) break;
        }
    }
    // 6) ultra-fine pass: a staircase cell can be narrower than 0.02 deg, so scan
    //    +-0.15 deg at 0.01 deg around the winner to try to get under 5 u.
    if (c.bestDist > tol && c.evals < maxEvals)
    {
        const float cy = c.bestYaw, cp = c.bestPitch;
        std::vector<Cand> all;
        all.reserve(1100);
        for (float sy = -0.15f; sy <= 0.15f + 1e-4f; sy += 0.01f)
            for (float sp = -0.15f; sp <= 0.15f + 1e-4f; sp += 0.01f)
                all.push_back({ cy + sy, clampf(cp + sp, -89.0f, 89.0f) });
        for (size_t off = 0; off < all.size(); off += (size_t)kMaxCand)
        {
            if (c.evals >= maxEvals) break;
            const size_t remain = all.size() - off;
            const int m = (int)(remain < (size_t)kMaxCand ? remain : (size_t)kMaxCand);
            if (!EvalBatch(c, all.data() + off, m, nullptr, nullptr)) return false;
            if (c.bestDist <= tol) break;
        }
    }
    // 6b) micro pass: even a 0.01 deg staircase cell can be narrower than the aim
    //     step you can see by hand - nudging the aim by a hair snapped the point
    //     onto the target.  Sweep +-0.02 deg at 0.004 deg around the winner to grab
    //     that neighbouring cell directly instead of making you nudge it.
    if (c.bestDist > tol && c.evals < maxEvals)
    {
        const float cy = c.bestYaw, cp = c.bestPitch;
        std::vector<Cand> all;
        all.reserve(200);
        for (float sy = -0.02f; sy <= 0.02f + 1e-5f; sy += 0.004f)
            for (float sp = -0.02f; sp <= 0.02f + 1e-5f; sp += 0.004f)
                all.push_back({ cy + sy, clampf(cp + sp, -89.0f, 89.0f) });
        for (size_t off = 0; off < all.size(); off += (size_t)kMaxCand)
        {
            if (c.evals >= maxEvals) break;
            const size_t remain = all.size() - off;
            const int m = (int)(remain < (size_t)kMaxCand ? remain : (size_t)kMaxCand);
            if (!EvalBatch(c, all.data() + off, m, nullptr, nullptr)) return false;
            if (c.bestDist <= tol) break;
        }
    }
    // 7) If the resting point cannot get close, first try to LAND ON the target
    //    (settle): on a thin ledge the grenade touches it then rolls off into the
    //    pit, so the final resting point is far even though the first contact is
    //    right on target.  Minimise (first-contact distance + 0.6 * roll) with a
    //    single-candidate pattern search; if the grenade can be made to touch the
    //    target and barely roll, its resting point ends up on it too.
    // The settle result is only a seed: touching the edge != resting on it.
    // Adoption is always decided by rest (bestDist).
    float settleYaw = 0.0f, settlePitch = 0.0f, settleFc = 1e29f;
    bool  settleOk  = false;
    if (c.bestDist > c.radius && c.evals < maxEvals)
    {
        auto probeSettle = [&](float yaw, float pitch, float& scoreOut, float& fcOut) -> bool {
            Cand cd = { yaw, clampf(pitch, -89.0f, 89.0f) };
            const float saved = c.bestDist;
            c.bestDist = -1.0f;
            float dd = 0.0f;
            const bool ok = EvalBatch(c, &cd, 1, &dd, nullptr, nullptr);
            c.bestDist = saved;
            if (!ok) return false;
            V3 first{}; int ns = 0, bc = 0;
            const V3 rest = EntityOrigin(t, c.tracer);
            float fc = dd;
            if (TrailFirstContact(t, c.tracer, first, ns, bc)) fc = dist(first, c.target);
            fcOut = fc;
            scoreOut = fc + 0.6f * dist(rest, first);
            return true;
        };
        float by = c.bestYaw, bp = c.bestPitch, bScore = 1e29f, bFc = 1e29f;
        if (!probeSettle(by, bp, bScore, bFc)) return false;
        static const int dx8[8] = { -1,0,1,-1,1,-1,0,1 };
        static const int dy8[8] = { -1,-1,-1,0,0,1,1,1 };
        for (float step = 1.0f; step >= 0.01f && c.evals < maxEvals; )
        {
            bool improved = false;
            for (int d = 0; d < 8 && c.evals < maxEvals; ++d)
            {
                const float ty = by + dx8[d] * step, tp2 = bp + dy8[d] * step;
                float sc = 1e29f, fc = 1e29f;
                if (!probeSettle(ty, tp2, sc, fc)) return false;
                if (sc < bScore - 1e-4f) { bScore = sc; bFc = fc; by = ty; bp = tp2; improved = true; }
            }
            if (!improved) step *= 0.5f;
        }
        if (bFc <= c.radius)
        {
            settleYaw  = by;
            settlePitch = bp;
            settleFc   = bFc;
            settleOk   = true;     // seed only: bestYaw/bestPitch untouched
        }
    }
    // 7b) dense rest search around the settle seed: the window in which a grenade
    //     actually RESTS on a thin edge is often < 0.05 deg wide, and it only sits
    //     near the angle that touches the edge with minimal roll. The seed score is
    //     navigation only - adoption stays on bestDist (rest), so a "touches but
    //     rolls off" angle can never be reported as a hit.
    if (settleOk && c.bestDist > tol && c.evals < maxEvals) {
        if (g_verbose)
            printf(" edge probe: aim %.2f %.2f touches within %.1f u, rest-min %.1f u -> dense search around the seed\n",
                   settleYaw, settlePitch, settleFc, c.bestDist);
        auto denseRest = [&](float cy, float cp) {
            const float half = 0.3f, stp = 0.01f;
            std::vector<Cand> all;
            all.reserve(61 * 61);
            for (float sy = -half; sy <= half + 1e-4f; sy += stp)
                for (float sp = -half; sp <= half + 1e-4f; sp += stp)
                    all.push_back({ cy + sy, clampf(cp + sp, -89.0f, 89.0f) });
            for (size_t off = 0; off < all.size(); off += (size_t)kMaxCand) {
                if (c.evals >= maxEvals) return;
                const size_t remain = all.size() - off;
                const int m = (int)(remain < (size_t)kMaxCand ? remain : (size_t)kMaxCand);
                if (!EvalBatch(c, all.data() + off, m, nullptr, nullptr)) return;
                if (c.bestDist <= tol) return;
            }
        };
        denseRest(settleYaw, settlePitch);
        if (c.bestDist > tol && c.evals < maxEvals)
            denseRest(c.bestYaw, c.bestPitch);   // also probe the rest basin's own best
        if (c.bestDist > c.radius)
            printf("[solve] the edge is touched (fc %.1f u) but no nearby aim rests within %.0f u"
                   " (best rest %.1f u) - likely physically unrestable\n",
                   settleFc, c.radius, c.bestDist);
    }
    // 9) Edge stability: on a ledge the resting point flips between the ledge
    //    surface and the pit for a ~0.1 deg change in yaw.  Prefer a nearby yaw
    //    that still lands within the radius but whose +-0.1 deg neighbours stay on
    //    the same surface (z within 25u), so a real throw does not tip over.
    if (haveBest() && c.bestDist <= c.radius)
    {
        const float by = c.bestYaw, bp = c.bestPitch;
        float zz[7] = {0}, dd[7] = {0}; bool okv[7] = {false};
        for (int i = 0; i < 7; ++i)
        {
            const float dy = (i - 3) * 0.1f;
            Cand cd = { by + dy, bp };
            const float sy = c.bestYaw, sp = c.bestPitch, sd = c.bestDist;
            c.bestDist = -1.0f;
            okv[i] = EvalBatch(c, &cd, 1, &dd[i], nullptr, nullptr);
            V3 rp = EntityOrigin(t, c.tracer);
            zz[i] = rp.z;
            c.bestYaw = sy; c.bestPitch = sp; c.bestDist = sd;
        }
        int pick = -1; float pickAbs = 1e9f;
        for (int i = 1; i < 6; ++i)
        {
            if (!okv[i] || dd[i] > c.radius) continue;
            if (!okv[i - 1] || !okv[i + 1]) continue;
            if (fabsf(zz[i - 1] - zz[i]) > 25.0f || fabsf(zz[i + 1] - zz[i]) > 25.0f) continue;
            const float a = fabsf((float)(i - 3));
            if (a < pickAbs - 1e-6f) { pickAbs = a; pick = i; }
        }
        if (pick >= 0) { c.bestYaw = by + (pick - 3) * 0.1f; c.bestPitch = bp; }
    }
solved:
    // Re-run the winner alone so EvalBatch samples its arc: that fills in the
    // closest-approach distance, the bounce count and the resting point used by
    // the O/I reports.  (Batched candidates score only the resting point.)
    {
        Cand fb = { c.bestYaw, c.bestPitch };
        float d = 0.0f; V3 land{};
        const float keep = c.bestDist;
        c.bestDist = 1e29f;                 // force adoption of this candidate
        if (!EvalBatch(c, &fb, 1, &d, &land)) c.bestDist = keep;
    }
    return true;
}

// Two-pass solve: run the normal search first; if it cannot put the resting
// point inside radius + rest-slop, run a second pass that ignores the current
// crosshair (no seed).  The wide sweeps are already anchored on the bearing to
// the target, so this pass makes the result independent of where the player
// happened to be aiming when the key was pressed.
static bool SolveThrowRobust(Target& t, ThrowCtx& c, int maxEvals)
{
    ForceHull(t);
    const bool ok = SolveThrow(c, maxEvals);
    RestoreHull(t);
    RestoreElast(t);
    if (!ok || c.tracerGone) return ok;
    const float acceptR = c.radius + g_restSlop;
    if (c.bestDist <= acceptR) return true;

    ThrowCtx c2 = c;
    c2.hasSeed     = false;
    c2.scanAroundAim = true;      // bank shots: sweep the circle around the view
    c2.bestDist    = 1e29f;
    c2.bestArcDist = 1e29f;
    c2.bestBounce  = 0;
    c2.bestYaw = c2.bestPitch = 0.0f;
    c2.bestLand = c2.bestNear = V3{};
    c2.evals = 0; c2.retries = 0; c2.upgraded = false; c2.elastInit = false;
    c2.tracerGone = false;
    c2.hits.clear();
    int budget2 = maxEvals * 2;
    if (budget2 < 20000) budget2 = 20000;
    if (budget2 > 40000) budget2 = 40000;
    if (g_verbose)
        printf("[solve] first pass stopped at %.1f u (> %.0f) - retrying with a full-circle sweep around the view (bank shots)\n",
               c.bestDist, acceptR);
    ForceHull(t);
    const bool ok2 = SolveThrow(c2, budget2);
    RestoreHull(t);
    RestoreElast(t);
    if (ok2 && !c2.tracerGone && c2.bestDist < c.bestDist)
    {
        const float before = c.bestDist;
        c = c2;
        printf("[solve] anchored retry improved the resting point %.1f -> %.1f u\n", before, c.bestDist);
    }
    return true;
}

// ---------------------------------------------------------------------------
// --simtest: exercise only the remote grenade simulation.  Works with any
// weapon in hand (no grenade needed): it grabs a CGrenadeTracer, throws from
// the eye with a synthetic velocity and prints where the game lands it.
// ---------------------------------------------------------------------------
static bool SimTest(Target& t, uint64_t pawn, float throwVel)
{
    const uint64_t weapon = ActiveWeapon(t, pawn);
    if (!weapon) { printf("[-] simtest: no active weapon\n"); return false; }
    const int def = WeaponDefIndex(t, weapon);
    int tracerIdx = -1;
    uint64_t tracer = FindTracer(t, &tracerIdx);
    const bool hij = InstallHijack(t);
    if (!tracer && hij && g_spawnCreate && def >= 43 && def <= 48)
    {
        // No tracer yet: the game only spawns one while its preview draws.  Ask
        // its own CEntitySpawner through the game thread instead of scanning.
        tracer = TracerFromGame(t, weapon);
        if (tracer)
        {
            int i2 = -1; const uint64_t f2 = FindTracer(t, &i2);
            if (f2) { tracer = f2; tracerIdx = i2; }
            printf("[sim] spawned a CGrenadeTracer through the game: 0x%llX\n",
                   (unsigned long long)tracer);
        }
    }
    if (!tracer)
    {
        printf("[-] simtest: no CGrenadeTracer could be obtained.\n"
               "    hold a grenade with sv_grenade_trajectory_prac_pipreview 1, then rerun.\n");
        RemoveHijack(t);
        return false;
    }
    printf("[sim] active def=%d  tracer 0x%llX (entity idx %d)\n",
           def, (unsigned long long)tracer, tracerIdx);

    t.Write<int32_t>(tracer + soff::m_TracerFuseType, 0);      // 1.5 s fuse
    t.Write<float>(tracer + soff::m_flGravity, 0.4f);

    const V3 origin = EntityOrigin(t, pawn);
    const V3 eye    = origin + t.Read<V3>(pawn + soff::m_vecViewOffset);
    V3 angles = t.Read<V3>(pawn + soff::m_angEyeAngles);
    if (g_rayOverride) angles = g_rayAngles;
    t.Write(t.scratch + SC_ANGLES, angles);
    uint64_t a2[2] = { t.scratch + SC_ANGLES, t.scratch + SC_FWD };
    if (!t.Call(t.base + coff::fnAngleVectors, a2, 2)) { printf("[-] simtest: AngleVectors failed\n"); RemoveHijack(t); return false; }
    const V3 fwd  = t.Read<V3>(t.scratch + SC_FWD);
    const V3 pvel = t.Read<V3>(pawn + soff::m_vecAbsVelocity);

    // the game's own speed formula from sub_1807C5CE0, at full throw strength
    const float base  = (throwVel * 0.9f >= 15.0f) ? fminf(750.0f, throwVel * 0.9f) : 15.0f;
    const float speed = (1.0f * 0.7f + 0.3f) * base;
    const V3 o = eye;
    const V3 v = fwd * speed + pvel * 1.25f;
    t.Write(t.scratch + SC_OUTO, o);
    t.Write(t.scratch + SC_OUTV, v);
    printf("[sim] eye %.1f %.1f %.1f  ang %.2f %.2f  vel %.1f %.1f %.1f (|v| %.1f)\n",
           o.x, o.y, o.z, angles.x, angles.y, v.x, v.y, v.z, len(v));

    uint8_t e[0x80];
    memset(e, 0, sizeof(e));
    const uint64_t fnSim = t.base + coff::fnGrenadeSim;
    const uint64_t pO = t.scratch + SC_OUTO, pV = t.scratch + SC_OUTV;
    memcpy(e + 0x00, &fnSim, 8);
    memcpy(e + 0x08, &tracer, 8);
    memcpy(e + 0x10, &pO, 8);
    memcpy(e + 0x18, &pV, 8);
    const uint32_t flagLand = 1;
    memcpy(e + 0x60, &flagLand, 4);
    static std::vector<V3> traj(2048);
    int nSamp = 0;
    if (hij) ForceHull(t);
    if (hij) ForceElast(t, tracer, weapon);
    const bool simOk = hij && RunQueue(t, e, 1, tracer, 4000,
                                       traj.data(), (int)traj.size(), &nSamp);
    RestoreHull(t);
    RestoreElast(t);
    RemoveHijack(t);
    if (!simOk) { printf("[-] simtest: sim call failed (hold a grenade, preview convar on)\n"); return false; }
    const V3 land = EntityOrigin(t, tracer);
    printf("[sim] landing %.1f %.1f %.1f  (range %.1f u)\n", land.x, land.y, land.z, dist(o, land));
    if (nSamp > 0)
    {
        float apex = traj[0].z;
        for (int i = 1; i < nSamp; ++i) if (traj[i].z > apex) apex = traj[i].z;
        printf("[sim] arc: %d samples, first %.1f %.1f %.1f, apex z %.1f\n",
               nSamp, traj[0].x, traj[0].y, traj[0].z, apex);
    }
    else printf("[sim] arc: no samples captured\n");
    PrintTracerPhysics(t, tracer);
    if (g_dumpTraj) DumpTraj(t, tracer);
    return true;
}

// ---------------------------------------------------------------------------
// Grenade collision fidelity.
//
// How the game's preview "fully takes the bounce into account, per grenade":
// sub_1807DF300 (the per-frame preview) never touches the tracer physics.  It
// only spawns/fetches a CGrenadeTracer whose entity key "grenade_type" is the
// value of weapon vfunc 3416 (sub_1810CBA90 writes it), and that key selects the
// tracer's model / collision hull for the grenade that is actually in hand.  It
// then calls sub_1810CC840, whose collision body is built one of two ways from
// the cached byte at qword_1824C0148+88:
//     byte != 0  -> the tracer's real collision model (sub_180203A80 + sub_180B96D30)
//     byte == 0  -> a flat +-2 unit AABB (sub_180B95EE0, mins -2 / maxs +2)
// The bounce itself is sub_1810D2AC0: reflect the velocity about the surface
// normal (sub_180BA75A0, e=2.0 -> mirror), multiply by m_flElasticity (0x53C),
// then keep going until |v| < 20 u/s or the fuse burns out.  So on the stock
// tracer (elasticity 0.45) it bounces many times for every grenade.
//
// The trap we fell into: we used to FORCE the byte to 1 so our sim used the
// model hull even when the game itself was on the AABB path.  That makes our
// simulation diverge from the preview (and the preview tracer's hull is not the
// projectile hull) - which is what showed up as "at most one bounce".
// The right thing is to follow the game's own byte exactly, so we mirror the
// preview by construction.  --hull / --aabb are kept only for experiments.
static bool     g_forceHull  = false;   // follow the game (AABB when the preview byte is 0)
static bool     g_forceAABB  = false;   // --aabb: force the flat +-2u box
static uint64_t g_hullPtr    = 0;
static uint8_t  g_hullOrig   = 0;
static bool     g_hullApplied = false;

static bool ForceHull(Target& t)
{
    if (!g_forceHull && !g_forceAABB) return false;   // follow the game
    g_hullPtr = t.Read<uint64_t>(t.base + coff::offCollisionMode);
    if (!g_hullPtr) return false;
    g_hullOrig = t.Read<unsigned char>(g_hullPtr + 88);
    const unsigned char want = g_forceHull ? 1 : 0;
    if (g_hullOrig != want)
    {
        if (!t.Write<unsigned char>(g_hullPtr + 88, want)) return false;
        g_hullApplied = true;
        printf("[i] grenade collision forced to %s (game was %s)\n",
               want ? "the model hull" : "the +-2u AABB", g_hullOrig ? "hull" : "AABB");
    }
    return true;
}

static void RestoreHull(Target& t)
{
    if (!g_hullApplied || !g_hullPtr) return;
    t.Write<unsigned char>(g_hullPtr + 88, g_hullOrig);
    g_hullApplied = false;
}

// ---------------------------------------------------------------------------
// Grenade bounce.  The first impact of the sim is right but the post-bounce
// path goes wrong because the CGrenadeTracer we drive carries m_flElasticity
// == 0: sub_1810D2AC0 multiplies the reflected velocity by that value, so zero
// means the grenade dies on the first contact instead of bouncing.  Real
// grenades use ~0.45, so unless the tracer already has a usable value we fill
// it in (force with --elast, disable with --no-elast).
// ---------------------------------------------------------------------------
static float    g_elastOv = -1.0f;      // --elast: force this value, <0 = auto
static bool     g_noElast = false;      // --no-elast
static float    g_elastOrig = 0.0f;
static float    g_elastWant = 0.45f;
static uint64_t g_elastTracer = 0;
static bool     g_elastApplied = false;
static float    g_fricOrig = 0.0f, g_gravOrig = 0.0f;
static bool     g_fricFilled = false, g_gravFilled = false;
// Physics measured from a live grenade and persisted in grenade_helper.cfg (m04584).
// < 0 means "not set"; --elast / --friction / --gravity still override.
static float    g_elastCfg = -1.0f;
static float    g_fricCfg  = -1.0f;
static float    g_gravCfg  = -1.0f;

static bool ForceElast(Target& t, uint64_t tracer, uint64_t weapon)
{
    if (g_noElast || !tracer) return false;
    g_elastTracer = tracer;
    g_elastOrig = t.Read<float>(tracer + soff::m_flElasticity);
    // Prefer the value the game itself put on the tracer (the preview copies it
    // from the projectile).  The in-hand weapon is only a hint: an item carries
    // m_flElasticity == 1.0 as an unused default, and copying that gives a
    // perfectly elastic ball that never settles - the opposite of a real throw.
    // So treat anything >= 0.99 or <= 0.02 as "no usable value" and fall back to
    // the classic Source grenade elasticity 0.45.  --elast overrides everything.
    const float wElast = weapon ? t.Read<float>(weapon + soff::m_flElasticity) : 0.0f;
    const bool tracerOk = (g_elastOrig > 0.02f && g_elastOrig < 0.99f);
    const bool weaponOk = (wElast      > 0.02f && wElast      < 0.99f);
    float want; const char* src;
    const bool cfgOk = (g_elastCfg > 0.02f && g_elastCfg < 0.99f);
    if (g_elastOv >= 0.0f)   { want = g_elastOv;    src = "--elast"; }
    else if (tracerOk)       { want = g_elastOrig;  src = "the tracer (preview)"; }
    else if (cfgOk)          { want = g_elastCfg;   src = "cfg (grenade_helper.cfg)"; }
    else if (weaponOk)       { want = wElast;       src = "the grenade in hand"; }
    else                     { want = 0.45f;        src = "fallback (0.45)"; }
    g_elastWant = want;
    // Fill friction / gravity from the measured cfg when the tracer left them unset.
    if (g_fricCfg > 0.0f) { float f0 = t.Read<float>(tracer + soff::m_flFriction);
                            if (!g_fricFilled) g_fricOrig = f0;
                            if (!(f0 > 0.001f) && t.Write<float>(tracer + soff::m_flFriction, g_fricCfg))
                                g_fricFilled = true; }
    if (g_gravCfg > 0.0f) { float g0 = t.Read<float>(tracer + soff::m_flGravity);
                            if (!g_gravFilled) g_gravOrig = g0;
                            if (!(g0 > 0.001f) && t.Write<float>(tracer + soff::m_flGravity, g_gravCfg))
                                g_gravFilled = true; }
    if (g_verbose)
        printf("    elasticity: tracer %.3f  in-hand %.3f -> %.3f (%s)\n",
               g_elastOrig, wElast, want, src);
    if (fabsf(g_elastOrig - want) < 0.001f)
    {
        if (g_verbose) printf("[i] grenade bounce: elasticity %.3f already in effect (%s)\n", want, src);
        return true;
    }
    if (!t.Write<float>(tracer + soff::m_flElasticity, want)) return false;
    g_elastApplied = true;
    printf("[i] grenade bounce: elasticity %.3f from %s (tracer had %.3f)\n",
           want, src, g_elastOrig);
    return true;
}

static void RestoreElast(Target& t)
{
    if (g_elastApplied && g_elastTracer)
    {
        // Never hand the shared tracer back with an unusable elasticity (0):
        // the game's own per-frame preview runs on this very entity, and with
        // elasticity 0 sub_1810D2AC0 kills the velocity on the first contact, so
        // the live preview would stop showing bounces until the throwable
        // respawns a tracer.  Keep a physically sane value instead.
        const bool origOk = (g_elastOrig > 0.02f && g_elastOrig < 0.99f);
        t.Write<float>(g_elastTracer + soff::m_flElasticity, origOk ? g_elastOrig : g_elastWant);
    }
    if (g_elastTracer)
    {
        if (g_fricFilled) { t.Write<float>(g_elastTracer + soff::m_flFriction, g_fricOrig); g_fricFilled = false; }
        if (g_gravFilled) { t.Write<float>(g_elastTracer + soff::m_flGravity,  g_gravOrig); g_gravFilled = false; }
    }
    g_elastApplied = false;
    g_elastTracer = 0;
}

static void PrintTracerPhysics(Target& t, uint64_t tracer)
{
    if (!tracer) return;
    printf("[i] tracer physics: elasticity %.3f  friction %.3f  gravityScale %.3f  gravity %.3f\n",
           t.Read<float>(tracer + soff::m_flElasticity),
           t.Read<float>(tracer + soff::m_flFriction),
           t.Read<float>(tracer + soff::m_flGravityScale),
           t.Read<float>(tracer + soff::m_flGravity));
}

// Dump the trajectory the sim recorded (tracer+4304 = number of polylines,
// tracer+4312 = array of {int count, qword point-ptr} records) so the number of
// bounces the engine actually produced can be counted frame by frame.
static void DumpTraj(Target& t, uint64_t tracer)
{
    if (!tracer) { printf("[-] simtrace: no tracer\n"); return; }
    const int nSeg = t.Read<int>(tracer + 4304);
    printf("[trace] polyline segments: %d\n", nSeg);
    if (nSeg <= 0 || nSeg > 64) return;
    const uint64_t arr = t.Read<uint64_t>(tracer + 4312);
    if (!arr) { printf("[trace] no point array\n"); return; }
    int totalPts = 0, bounces = 0;
    float prevZ = 0.0f, prevPrevZ = 0.0f; bool have2 = false;
    for (int s = 0; s < nSeg; ++s)
    {
        const uint64_t rec = arr + (uint64_t)s * 24;
        const int n = t.Read<int>(rec);
        const uint64_t p = t.Read<uint64_t>(rec + 8);
        if (n <= 0 || n > 500000 || !p) continue;
        printf("[trace] seg %d: %d points\n", s, n);
        const int step = n > 400 ? n / 400 : 1;
        for (int i = 0; i < n; i += step)
        {
            V3 q; if (!t.Rd(p + (uint64_t)i * 12, &q, 12)) break;
            if (have2 && (prevZ - prevPrevZ) < -0.01f && (q.z - prevZ) > 0.01f) ++bounces;
            prevPrevZ = prevZ; prevZ = q.z; have2 = true;
            ++totalPts;
            if (i < 12 || i + step >= n)
                printf("    p[%d] %.1f %.1f %.1f\n", i, q.x, q.y, q.z);
        }
        if (s == 2 && nSeg > 4) { printf("    ... (%d more segments)\n", nSeg - 3); break; }
    }
    const int segBounces = nSeg > 1 ? nSeg - 1 : 0;
    printf("[trace] %d points sampled, %d bounce(s) (segment breaks = %d, z-reversals = %d)\n",
           totalPts, segBounces, nSeg - 1, bounces);
}

// Read the polyline the sim leaves on the tracer (segments/points/last) so we
// can compare our own simulation against the arc the game's preview drew.
static bool TrailStats(Target& t, uint64_t tracer, int& nSeg, int& totalPts, V3& last)
{
    nSeg = t.Read<int>(tracer + 4304);
    totalPts = 0; last = V3{};
    if (nSeg <= 0 || nSeg > 64) return false;
    const uint64_t arr = t.Read<uint64_t>(tracer + 4312);
    if (!arr) return false;
    bool any = false;
    for (int s = 0; s < nSeg; ++s)
    {
        const uint64_t rec = arr + (uint64_t)s * 24;
        const int n = t.Read<int>(rec);
        const uint64_t p = t.Read<uint64_t>(rec + 8);
        if (n <= 0 || !p) continue;
        totalPts += n;
        V3 q; if (t.Rd(p + (uint64_t)(n - 1) * 12, &q, 12)) { last = q; any = true; }
    }
    return any;
}

// Last point of the first segment = the grenade's first ground contact in the
// polyline the sim/preview leaves on the tracer, plus the bounce count.
static bool TrailFirstContact(Target& t, uint64_t tracer, V3& first, int& nSeg, int& bounces)
{
    nSeg = t.Read<int>(tracer + 4304);
    bounces = nSeg > 1 ? nSeg - 1 : 0;
    first = V3{};
    if (nSeg <= 0 || nSeg > 64) return false;
    const uint64_t arr = t.Read<uint64_t>(tracer + 4312);
    if (!arr) return false;
    const int n = t.Read<int>(arr);
    const uint64_t p = t.Read<uint64_t>(arr + 8);
    if (n <= 0 || !p) return false;
    return t.Rd(p + (uint64_t)(n - 1) * 12, &first, 12);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
static void Usage()
{
    printf(
        "grenade_helper - P: crosshair ray + game cast_ray, O: solve throw, I: solve jump throw\n"
        "  --pid=N            attach to this pid instead of cs2.exe\n"
        "  --radius=N         landing sphere radius in units (default 24)\n"
        "  --throwvel=N       grenade throw velocity (default 750)\n"
        "  --gravity=N        gravity in units/s^2 (default 320)\n"
        "  --jumph=N          jump apex height above the eyes, units (default 55.83; overrides the cfg)\n"
        "  --jspeed=N         horizontal launch speed for I, units/s (default: read live pawn velocity; 0 = in-place jump; overrides the cfg)\n"
        "  --point=x,y,z      use this target instead of the P ray\n"
        "  --max-evals=N      simulation budget per O press (default 12000; batched,\n"
        "  --vtol=N           height a target may sit above the landing floor before it\n"
        "                     counts as a miss (default 40 u; raise for tall walls)\n"
        "  --exact            same as --vtol=0 - score by exact 3D distance\n"
        "  --rest-slop=N      let the resting point sit up to N u beyond --radius and\n"
        "                     still count as a hit (default 8; pits are still rejected)\n"
        "  --no-seed          ignore the current crosshair; solve only from the bearing to\n"
        "                     the target (use if a stray aim ever changes the result)\n"
    "                     so a few hundred candidates cost only a handful of frames)\n"
        "  --once             do one P and one O, then exit\n"
        "  --simtest          only run the remote grenade sim, then exit\n"
        "  --scan             list the game's CGrenadeTracer entity, then exit\n"
        "  --params           print the throw inputs the preview would use, then exit\n"
        "  --check            print patch/convar/tracer state, then exit\n"
        "  --gp               print the game tracer's physics and its own preview arc, then exit\n"
        "  --arcmatch         run our sim with the same inputs as the preview and diff the arcs\n"
        "  --follow           live-loop: diff our sim vs the preview landing while you aim/charge\n"
        "  --previewdiff      show whether the live preview suppresses bounces (tracer elasticity)\n"
        "  --evalang=P,Y      with --point: simulate at that exact setang (pitch,Y) and compare to the solver\n"
        "  --savephys         measure the held grenade's elasticity/friction/gravity and save them to the cfg\n"
        "  --patchtest        install/verify/restore the callback hijack, then exit\n"
        "  --jobtest          hand one call to the game thread, report the latency\n"
        "  --blobtest         run the blob against a local job (no game needed)\n"
        "  --keep-draw        keep the HUD/landing-marker code in the sim call\n"
        "  --no-mark          keep the P output quiet about the in-game marker\n"
        "  --no-apply         do not setang+poll the game preview after O (preview check off)\n"
        "  --slot=N           server player slot for the direct setang/cast_ray path (default: auto)\n"
        "  --hull             force the model-hull collision path (experimental; the default follows the game)\n"
        "  --aabb             force the flat +-2u box collision path (experimental)\n"
        "  --elast=N          force the tracer bounce elasticity (default: auto, 0.45 if zero)\n"
        "  --no-elast         do not touch the tracer elasticity\n"
        "  --simtrace         run one sim and dump the recorded arc + bounce count\n"
        "  --spawn=create     let the game's Spawn() make a tracer (can crash cs2)\n"
        "  P calls the server's own cast_ray on the crosshair, reads the hit point\n"
        "     out of its trace result and lets it draw the hit marker.  Both the\n"        "     target and the marker therefore come from server.dll.\n"
        "  O turns the last hit point into throw angles and prints a setang command.\n"
        "  I is the same solve for a jump throw: the throw starts at the jump apex\n"
        "     (+55.83 u, or --jumph) with no inherited vertical velocity (or --jspeed).\n"
        "  J measures a real jump throw: jump, hold LMB to prime, release at the apex.\n"
        "     It reads the game's own stashed throw velocity (the same vector the preview\n"
        "     uses) at the release frame and feeds horizontal speed + vertical speed +\n"
        "     rise into I, so you do not have to guess them.  The result is saved to\n"
        "     grenade_helper.cfg and reloaded automatically on the next run.\n"
        "  END quits (ESC is left alone: CS2 uses it for its own menu).\n"
        "  Every run also writes grenade_helper.log next to the exe.\n"
    );
}

// --blobtest: run the game-thread blob against a local job so its machine code
// is proven (argument placement, stack alignment, the land sample) before it is
// ever pointed at cs2.
static uint64_t __fastcall TestSum9(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                    uint64_t a6, uint64_t a7, uint64_t a8, uint64_t a9)
{
    return a1 + 2 * a2 + 3 * a3 + 4 * a4 + 5 * a5 + 6 * a6 + 7 * a7 + 8 * a8 + 9 * a9;
}

static int BlobTest()
{
    static uint8_t page[0x4000];
    memset(page, 0, sizeof(page));
    uint8_t*  code = page;
    uint8_t*  job  = page + 0x800;
    uint8_t*  ent  = page + 0x1000;      // fake tracer: [0]=vtable, [0x330]=node
    uint8_t*  node = page + 0x1500;      // fake scene node: origin at +0xC8

    const V3 origin = v3(11.0f, 22.0f, 33.0f);
    memcpy(node + soff::m_vecAbsOrigin, &origin, sizeof(V3));
    uint64_t* entQ = (uint64_t*)ent;
    entQ[0] = 0xDEADBEEF;                // vtable
    *(uint64_t*)(ent + soff::m_pGameSceneNode) = (uint64_t)node;

    const std::vector<uint8_t> blob = BuildBlob((uint64_t)job);
    memcpy(code, blob.data(), blob.size());

    uint32_t run = 1, count = 2, done = 0;
    memcpy(job + JOB_RUN, &run, 4);
    memcpy(job + JOB_COUNT, &count, 4);
    memcpy(job + JOB_DONE, &done, 4);
    const uint64_t tracer = (uint64_t)ent;
    memcpy(job + JOB_TRACER, &tracer, 8);

    uint8_t* e0 = job + JOB_ENTRIES;
    uint8_t* e1 = e0 + kEntrySize;
    const uint64_t fn = (uint64_t)&TestSum9;
    memcpy(e0 + 0x00, &fn, 8);
    for (int i = 0; i < 9; ++i) { const uint64_t v = (uint64_t)(i + 1); memcpy(e0 + 0x08 + 8 * i, &v, 8); }
    memcpy(e1 + 0x00, &fn, 8);
    for (int i = 0; i < 9; ++i) { const uint64_t v = 1; memcpy(e1 + 0x08 + 8 * i, &v, 8); }
    const uint32_t flag = 1;
    memcpy(e1 + 0x60, &flag, 4);

    DWORD old = 0;
    if (!VirtualProtect(page, sizeof(page), PAGE_EXECUTE_READWRITE, &old))
    { printf("[blob] VirtualProtect failed %lu\n", GetLastError()); return 1; }
    ((void(*)())(void*)code)();

    uint64_t r0 = 0, r1 = 0;
    memcpy(&r0, e0 + 0x58, 8);
    memcpy(&r1, e1 + 0x58, 8);
    V3 land{};
    memcpy(&land, e1 + 0x68, sizeof(V3));
    uint32_t d2 = 0, hits = 0;
    memcpy(&d2, job + JOB_DONE, 4);
    memcpy(&hits, job + JOB_HITS, 4);

    const bool okArg = (r0 == 285);                       // 1+2*2+...+9*9
    const bool okLand = (land.x == 11.0f && land.y == 22.0f && land.z == 33.0f);
    const bool okDone = (d2 == 1);
    printf("[blob] %zu bytes, args %llu %s, land %.0f %.0f %.0f %s, done %u %s, hits %u\n",
           blob.size(), (unsigned long long)r0, okArg ? "ok" : "WRONG",
           land.x, land.y, land.z, okLand ? "ok" : "WRONG",
           d2, okDone ? "ok" : "WRONG", hits);
    // Guard path: a flagged entry (bit1) must be called only when [a1] still
    // holds the expected vtable, and refused (JOB_BAD) otherwise.
    auto runGuard = [&](uint64_t expectVt, uint64_t* outRet, uint32_t* outCalls, uint32_t* outBad)
    {
        memset(job + JOB_ENTRIES, 0, 2 * kEntrySize);
        uint32_t rr = 1, cc = 1, dd = 0, zz = 0;
        memcpy(job + JOB_RUN, &rr, 4);
        memcpy(job + JOB_COUNT, &cc, 4);
        memcpy(job + JOB_DONE, &dd, 4);
        memcpy(job + JOB_BAD, &zz, 4);
        memcpy(job + JOB_CALLS, &zz, 4);
        uint8_t* eg = job + JOB_ENTRIES;
        const uint64_t gg = (uint64_t)&TestSum9;
        memcpy(eg + 0x00, &gg, 8);
        for (int i = 0; i < 9; ++i) { const uint64_t vv = 1; memcpy(eg + 0x08 + 8 * i, &vv, 8); }
        memcpy(eg + 0x08, &tracer, 8);           // a1 = fake tracer pointer
        const uint32_t fg = 1 | 2;
        memcpy(eg + 0x60, &fg, 4);
        memcpy(eg + 0x70, &expectVt, 8);
        ((void(*)())(void*)code)();
        memcpy(outRet, eg + 0x58, 8);
        memcpy(outCalls, job + JOB_CALLS, 4);
        memcpy(outBad, job + JOB_BAD, 4);
    };
    uint64_t gr1 = 0, gr2 = 0; uint32_t gc1 = 0, gb1 = 0, gc2 = 0, gb2 = 0;
    runGuard(0xDEADBEEF, &gr1, &gc1, &gb1);   // vtable matches -> call goes through
    runGuard(0x1234,     &gr2, &gc2, &gb2);   // vtable mismatch -> refused
    const bool okGuardGo   = (gc1 == 1 && gb1 == 0 && gr1 != 0);
    const bool okGuardStop = (gc2 == 0 && gb2 == 1 && gr2 == 0);
    printf("[blob] guard pass %s (calls %u, bad %u), guard block %s (calls %u, bad %u)\n",
           okGuardGo ? "ok" : "WRONG", gc1, gb1, okGuardStop ? "ok" : "WRONG", gc2, gb2);
    return (okArg && okLand && okDone && okGuardGo && okGuardStop) ? 0 : 1;
}

// If the helper itself faults we want to see it: a silent exit looks exactly
// like "the tool quit by itself" and hides which side died.
static Target* g_tgtForExit = nullptr;   // set once attached; restore patches on any exit
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep)
{
    const EXCEPTION_RECORD* er = ep ? ep->ExceptionRecord : nullptr;
    printf("\n[-] the helper crashed: code 0x%08lX at %p\n",
           er ? (unsigned long)er->ExceptionCode : 0ul,
           er ? (void*)er->ExceptionAddress : nullptr);
    if (er && er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        er->NumberParameters >= 2)
        printf("    %s address %p\n",
               er->ExceptionInformation[0] ? "write to" : "read from",
               (void*)er->ExceptionInformation[1]);
    printf("    (this is grenade_helper, not cs2 - send this line back)\n");
    fflush(stdout);
    if (g_tgtForExit) { RemoveHijack(*g_tgtForExit); RestoreSimTail(*g_tgtForExit); }
    return EXCEPTION_EXECUTE_HANDLER;
}

// Closing the console window (or Ctrl+C) used to kill the tool with client.dll
// still patched, which leaves cs2 jumping into a queue nobody drains.  Put the
// original bytes back on the way out.
static BOOL WINAPI OnConsoleCtrl(DWORD type)
{
    if (g_tgtForExit)
    {
        printf("[i] console event %lu - restoring client.dll patches\n", type);
        fflush(stdout);
        RemoveHijack(*g_tgtForExit);
        RestoreSimTail(*g_tgtForExit);
    }
    return FALSE;   // let the default handler end the process
}

static void OnTerminate()
{
    printf("[-] std::terminate: an uncaught C++ exception killed the helper\n");
    fflush(stdout);
    if (g_tgtForExit) { RemoveHijack(*g_tgtForExit); RestoreSimTail(*g_tgtForExit); }
    if (g_log) fflush(g_log);
    ExitProcess(3);
}

// --- jump calibration persistence -------------------------------------------
// J writes the measured apex / horizontal speed / release vz here so the next
// run starts from the last calibration instead of the 55.83 / live-velocity
// defaults.  --jumph / --jspeed still override, and a fresh J overwrites it.
static const char* kJumpCfgFile = "grenade_helper.cfg";

static bool LoadJumpCfg(float& h, float& sp, float& vz)
{
    FILE* f = fopen(kJumpCfgFile, "r");
    if (!f) return false;
    char line[256];
    float v = 0.0f;
    while (fgets(line, sizeof(line), f))
    {
        if (sscanf(line, "jumph=%f", &v) == 1)       h = v;
        else if (sscanf(line, "jspeed=%f", &v) == 1) sp = v;
        else if (sscanf(line, "jumpvz=%f", &v) == 1) vz = v;
        else if (sscanf(line, "elast=%f", &v) == 1)    g_elastCfg = v;
        else if (sscanf(line, "friction=%f", &v) == 1) g_fricCfg  = v;
        else if (sscanf(line, "gravity=%f", &v) == 1)  g_gravCfg  = v;
    }
    fclose(f);
    return true;
}

static void SaveJumpCfg(float h, float sp, float vz)
{
    FILE* f = fopen(kJumpCfgFile, "w");
    if (!f) { printf("[-] cannot write %s\n", kJumpCfgFile); return; }
    fprintf(f, "jumph=%.4f\njspeed=%.4f\njumpvz=%.4f\n", h, sp, vz);
    if (g_elastCfg > 0.0f) fprintf(f, "elast=%.4f\n",    g_elastCfg);
    if (g_fricCfg  > 0.0f) fprintf(f, "friction=%.4f\n", g_fricCfg);
    if (g_gravCfg  > 0.0f) fprintf(f, "gravity=%.4f\n",  g_gravCfg);
    fclose(f);
    printf("[J] saved calibration to %s\n", kJumpCfgFile);
}

int main(int argc, char** argv)
{
    // unbuffered: if the process dies mid-solve the last lines still reach the
    // console, which is what makes a crash readable at all
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter(CrashFilter);
    std::set_terminate(OnTerminate);

    // log next to the exe, so it exists no matter where we were started from
    {
        char logPath[MAX_PATH] = "grenade_helper.log";
        GetModuleFileNameA(nullptr, logPath, MAX_PATH);
        char* dot = strrchr(logPath, '.');
        if (dot) strcpy(dot, ".log"); else strcat(logPath, ".log");
        g_log = fopen(logPath, "w");
        if (g_log) printf("[i] log: %s\n", logPath);
    }

    uint32_t forcePid = 0;
        float radius = 24.0f, throwVel = 750.0f, gravity = 320.0f;
    float jumpH = 55.83f, jumpSpeed = -1.0f;
    bool  jumpHSet = false, jumpSpeedSet = false;
    if (LoadJumpCfg(jumpH, jumpSpeed, g_jumpVz))
    {
        printf("[i] jump calibration loaded from %s: apex %.2f u, hspeed %.0f u/s, vz %.0f u/s\n",
               kJumpCfgFile, jumpH, jumpSpeed, g_jumpVz);
        if (g_elastCfg > 0.0f)
            printf("[i] bounce physics loaded from %s: elasticity %.3f, friction %.3f, gravity %.3f\n",
                   kJumpCfgFile, g_elastCfg, g_fricCfg, g_gravCfg);
    }
    int  maxEvals = 12000;
    bool once = false, havePoint = false, simTest = false, scanOnly = false, paramsTest = false;
    bool checkOnly = false, gpTest = false, savePhys = false, arcMatch = false;
    bool patchTest = false, jobTest = false, blobTest = false, hullTest = false;
    bool followTest = false;
    bool previewDiff = false;
    bool srvTest = false, srvRay = false;
    bool evalAngTest = false;
    bool evalJump = false;
    float g_evalPitch = 0.0f, g_evalYaw = 0.0f;
    int g_waitTracer = 0;
    const char* sendCmd = nullptr;
    V3   fixedPoint{};

    for (int i = 1; i < argc; ++i)
    {
        const char* a = argv[i];
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) { Usage(); return 0; }
        else if (!strncmp(a, "--pid=", 6))       forcePid = (uint32_t)atoi(a + 6);
        else if (!strncmp(a, "--radius=", 9))    radius = (float)atof(a + 9);
        else if (!strncmp(a, "--throwvel=", 11)) throwVel = (float)atof(a + 11);
        else if (!strncmp(a, "--gravity=", 10))  gravity = (float)atof(a + 10);
        else if (!strncmp(a, "--jumph=", 8))     { jumpH = (float)atof(a + 8); jumpHSet = true; }
        else if (!strncmp(a, "--jspeed=", 9))    { jumpSpeed = (float)atof(a + 9); jumpSpeedSet = true; }
        else if (!strncmp(a, "--max-evals=", 12)) maxEvals = atoi(a + 12);
        else if (!strncmp(a, "--point=", 8))
        {
            float x = 0, y = 0, z = 0;
            if (sscanf(a + 8, "%f,%f,%f", &x, &y, &z) == 3) { fixedPoint = v3(x, y, z); havePoint = true; }
        }
        else if (!strcmp(a, "--once")) once = true;
        else if (!strcmp(a, "--simtest")) simTest = true;
        else if (!strcmp(a, "--keep-draw")) g_keepDraw = true;
        else if (!strcmp(a, "--no-mark")) g_noMark = true;
        else if (!strcmp(a, "--no-apply")) g_noApply = true;
        else if (!strncmp(a, "--slot=", 7)) g_serverSlot = atoi(a + 7);
        else if (!strcmp(a, "--hull")) { g_forceHull = true; g_forceAABB = false; }
        else if (!strcmp(a, "--aabb")) { g_forceHull = false; g_forceAABB = true; }
        else if (!strncmp(a, "--vtol=", 7)) g_vtol = (float)atof(a + 7);
    else if (!strcmp(a, "--exact")) g_vtol = 0.0f;
    else if (!strncmp(a, "--rest-slop=", 12)) g_restSlop = (float)atof(a + 12);
    else if (!strcmp(a, "--no-seed")) g_noSeed = true;
        else if (!strcmp(a, "--no-elast")) g_noElast = true;
        else if (!strncmp(a, "--elast=", 8)) g_elastOv = (float)atof(a + 8);
        else if (!strcmp(a, "--simtrace")) { simTest = true; g_dumpTraj = true; }
        else if (!strcmp(a, "--hulltest")) hullTest = true;
        else if (!strcmp(a, "--spawn=create")) g_spawnCreate = true;
        else if (!strcmp(a, "--scan")) scanOnly = true;
        else if (!strcmp(a, "--params")) paramsTest = true;
        else if (!strcmp(a, "--check")) checkOnly = true;
        else if (!strcmp(a, "--gp")) gpTest = true;
        else if (!strcmp(a, "--arcmatch")) arcMatch = true;
        else if (!strcmp(a, "--follow")) followTest = true;
        else if (!strcmp(a, "--previewdiff")) previewDiff = true;
        else if (!strncmp(a, "--evalang=", 10))
        {
            float p0 = 0, y0 = 0;
            if (sscanf(a + 10, "%f,%f", &p0, &y0) == 2) { g_evalPitch = p0; g_evalYaw = y0; evalAngTest = true; }
        }
        else if (!strncmp(a, "--waittracer=", 13)) g_waitTracer = atoi(a + 13);
        else if (!strcmp(a, "--jump")) evalJump = true;
        else if (!strncmp(a, "--jumpvz=", 9)) { g_jumpVz = (float)atof(a + 9); g_jumpVzSet = true; }
        else if (!strcmp(a, "--savephys")) savePhys = true;
        else if (!strcmp(a, "--patchtest")) patchTest = true;
        else if (!strcmp(a, "--jobtest")) jobTest = true;
        else if (!strcmp(a, "--blobtest")) blobTest = true;
        else if (!strncmp(a, "--sendcmd=", 10)) sendCmd = a + 10;
        else if (!strcmp(a, "--srvtest")) srvTest = true;
        else if (!strcmp(a, "--srvray")) srvRay = true;
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) g_verbose = true;
        else if (!strncmp(a, "--ray=", 6))
        {
            float yy = 0, pp = 0;
            if (sscanf(a + 6, "%f,%f", &yy, &pp) == 2)
            { g_rayAngles = v3(yy, pp, 0.0f); g_rayOverride = true; }
        }
        else { printf("[-] unknown option %s\n", a); Usage(); return 1; }
    }

    if (blobTest) return BlobTest();

    Target t;
    if (!Attach(t, "cs2.exe", forcePid)) return 1;
    g_tgtForExit = &t;
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);

    // if a previous run died with the preview parked, the game has been stuck
    // without a tracer ever since - put the original bytes back first
    RepairStalePatch(t, checkOnly);
    if (sendCmd)
{
        const bool okc = ExecGameCommand(t, sendCmd);
        printf("[cmd] %s -> %s\n", sendCmd, okc ? "pushed into the buffers" : "failed");
        return 0;
}


    if (srvTest || srvRay)
    {
        const uint64_t p = LocalPawn(t);
        if (!p) { printf("[-] srvtest: no local pawn\n"); return 1; }
        if (srvRay)
        {
            RayHit rh;
            const bool ok = ServerCastRayPoint(t, p, rh);
            printf("[srvtest] ServerCastRayPoint -> %s", ok ? "ok" : "failed");
            if (ok)
                printf("  point %.2f %.2f %.2f  frac %.3f  dist %.1f  solid %u",
                       rh.point.x, rh.point.y, rh.point.z, rh.fraction, rh.dist, rh.startSolid ? 1u : 0u);
            printf("\n");
        }
        else
        {
            const V3 ang = t.Read<V3>(p + soff::m_angEyeAngles);
            printf("[srvtest] server 0x%llX  client pawn 0x%llX  view %.3f %.3f\n",
                   (unsigned long long)t.server, (unsigned long long)p, ang.x, ang.y);
            const bool ok = ServerSetAng(t, p, ang.x, ang.y, 0.0f);
            const V3 now = t.Read<V3>(p + soff::m_angEyeAngles);
            printf("[srvtest] ServerSetAng -> %s; view now %.3f %.3f\n",
                   ok ? "ok" : "failed", now.x, now.y);
        }
        return 0;
    }

    if (checkOnly)
    {
        const uint64_t pv = t.Read<uint64_t>(t.base + coff::offPipreview);
        int on = -1;
        if (pv) on = t.Read<int>(pv + 88);
        const uint64_t gatePtr = t.Read<uint64_t>(t.base + coff::offPipreview);
        int gate = -1;
        if (gatePtr) gate = t.Read<unsigned char>(gatePtr + 88);
        printf("[check] preview gate qword_1824C0138 = %d (ptr=0x%llX)\n", gate, (unsigned long long)gatePtr);
        int idx = -1;
        const uint64_t tr = FindTracer(t, &idx);
        printf("[check] sv_grenade_trajectory_prac_pipreview = %d\n", on);
        // Collision path the grenade sim will use: model hull (1) or the
        // simplified +-2u AABB (0).  A point AABB bounces differently from the
        // real grenade hull, so this is the prime suspect when the first impact
        // matches but the post-bounce landing does not.
        const uint64_t cmPtr = t.Read<uint64_t>(t.base + coff::offCollisionMode);
        int cm = -1;
        if (cmPtr) cm = t.Read<unsigned char>(cmPtr + 88);
        printf("[check] grenade-sim collision: %s (byte=%d ptr=0x%llX)\n",
               cm < 0 ? "unknown" : (cm ? "model hull" : "+-2u AABB"),
               cm, (unsigned long long)cmPtr);
        printf("[check] CGrenadeTracer %s\n",
               tr ? "present" : "missing (hold a grenade with the convar on)");
        return 0;
    }

    if (hullTest)
    {
        const uint64_t p = t.Read<uint64_t>(t.base + coff::offCollisionMode);
        if (!p) { printf("[-] hulltest: no collision convar pointer\n"); return 1; }
        const int b0 = t.Read<unsigned char>(p + 88);
        const unsigned char one = 1;
        t.Write<unsigned char>(p + 88, one);
        const int b1 = t.Read<unsigned char>(p + 88);
        t.Write<unsigned char>(p + 88, (unsigned char)b0);
        const int b2 = t.Read<unsigned char>(p + 88);
        printf("[hull] ptr 0x%llX  before=%d  after-write=%d  restored=%d  (%s)\n",
               (unsigned long long)p, b0, b1, b2,
               (b1 == 1 && b2 == b0) ? "ok" : "MISMATCH");
        return 0;
    }

    if (scanOnly)
    {
        int idx = -1;
        const uint64_t tr = FindTracer(t, &idx);
        if (tr) printf("[scan] CGrenadeTracer 0x%llX (entity idx %d)\n", (unsigned long long)tr, idx);
        else    printf("[scan] no CGrenadeTracer in the entity list\n");
        return 0;
    }

    if (gpTest)
    {
        int idx = -1;
        const uint64_t tr = FindTracer(t, &idx);
        if (!tr)
        {
            printf("[gp] no CGrenadeTracer - hold a grenade with the preview convar on\n");
            return 0;
        }
        printf("[gp] tracer 0x%llX (entity idx %d)\n", (unsigned long long)tr, idx);
        printf("[gp] read-only probe: nothing is written to the tracer\n");
        printf("[gp] moveType %d  moveCollide %d\n",
               (int)t.Read<unsigned char>(tr + soff::m_MoveType),
               (int)t.Read<unsigned char>(tr + soff::m_MoveCollide));
        PrintTracerPhysics(t, tr);
        g_dumpTraj = true;
        DumpTraj(t, tr);
        printf("[gp] the arc above is the one the game's own preview drew on this tracer\n");
        return 0;
    }

    if (savePhys)
    {
        int idx = -1;
        const uint64_t tr = FindTracer(t, &idx);
        if (!tr)
        {
            printf("[savephys] no CGrenadeTracer - hold the grenade (preview convar on), prime it, then retry\n");
            return 0;
        }
        const float e  = t.Read<float>(tr + soff::m_flElasticity);
        const float fr = t.Read<float>(tr + soff::m_flFriction);
        const float gs = t.Read<float>(tr + soff::m_flGravityScale);
        const float g  = t.Read<float>(tr + soff::m_flGravity);
        printf("[savephys] tracer 0x%llX  elasticity %.4f  friction %.4f  gravityScale %.4f  gravity %.4f\n",
               (unsigned long long)tr, e, fr, gs, g);
        if (e > 0.0f && e < 1.0f) g_elastCfg = e;  else printf("[savephys] elasticity %.4f out of range - keeping %.4f\n", e, g_elastCfg);
        if (fr > 0.0f) g_fricCfg = fr;
        if (g  > 0.0f) g_gravCfg = g;
        SaveJumpCfg(jumpH, jumpSpeed, g_jumpVz);
        printf("[savephys] wrote %s: elast=%.4f friction=%.4f gravity=%.4f (jump: apex %.2f hspeed %.0f vz %.0f)\n",
               kJumpCfgFile, g_elastCfg, g_fricCfg, g_gravCfg, jumpH, jumpSpeed, g_jumpVz);
        return 0;
    }

    const uint64_t pawn = LocalPawn(t);
    if (!AlivePawn(t, pawn))
    {
        printf("[-] no live local player - join a match first\n");
        return 1;
    }
    printf("[+] local pawn 0x%llX\n", (unsigned long long)pawn);
    if (!once && !simTest && !scanOnly && !paramsTest && !checkOnly && !patchTest && !jobTest)
        printf("[i] resident mode: P = ray + cast_ray, O = solve, I = jump-throw solve, J = measure a real jump, END = quit\n");

    if (paramsTest)
    {
        // one remote call to the same getter the per-frame preview uses, so we
        // can see the eye / trace start / inherited velocity the game would use
        const uint64_t weapon = ActiveWeapon(t, pawn);
        ThrowParams tp;
        const bool ok = GetThrowParams(t, pawn, tp);
        const V3 org = EntityOrigin(t, pawn);
        const V3 nodeEye = org + t.Read<V3>(pawn + soff::m_vecViewOffset);
        printf("[params] %s\n", ok ? "from the game" : "unavailable");
        printf("[params] eye   %.2f %.2f %.2f   (scene-node eye %.2f %.2f %.2f)\n",
               tp.eye.x, tp.eye.y, tp.eye.z, nodeEye.x, nodeEye.y, nodeEye.z);
        printf("[params] start %.2f %.2f %.2f   vel %.2f %.2f %.2f   view %.2f %.2f\n",
               tp.start.x, tp.start.y, tp.start.z,
               tp.vel.x, tp.vel.y, tp.vel.z, tp.angles.x, tp.angles.y);
        printf("[params] weapon 0x%llX def %d  strength %.2f  throwvel %.0f\n",
               (unsigned long long)weapon, weapon ? WeaponDefIndex(t, weapon) : 0,
               weapon ? t.Read<float>(weapon + soff::m_flThrowStrength) : 0.0f,
               weapon ? WeaponThrowVel(t, weapon, -1.0f) : 0.0f);
        {
            const float wElast = weapon ? t.Read<float>(weapon + soff::m_flElasticity) : 0.0f;
            int tidx = -1;
            const uint64_t trc = FindTracer(t, &tidx);
            const float tElast = trc ? t.Read<float>(trc + soff::m_flElasticity) : -1.0f;
            printf("[params] elasticity: grenade-in-hand %.3f  tracer %.3f%s\n",
                   wElast, tElast, trc ? "" : "  (no tracer - hold the grenade)");
        }
        return ok ? 0 : 1;
    }

    if (arcMatch)
    {
        // Ground-truth comparison: capture the arc the game's own preview just
        // drew, then run OUR simulation with the exact same throw inputs on the
        // same tracer, and print both landings.  If the two arcs diverge here,
        // the sim invocation itself is wrong (not the solver, not the search).
        int idx = -1;
        const uint64_t tr0 = FindTracer(t, &idx);
        if (!tr0) { printf("[-] arcmatch: no CGrenadeTracer - hold a primed grenade\n"); return 0; }
        if (!InstallHijack(t)) { printf("[-] arcmatch: cannot park the preview\n"); return 0; }
        Sleep(30);
        int gSeg = 0, gPts = 0; V3 gLast{};
        TrailStats(t, tr0, gSeg, gPts, gLast);
        printf("[arc] game preview: %d segments, %d pts, rests %.2f %.2f %.2f\n",
               gSeg, gPts, gLast.x, gLast.y, gLast.z);

        const uint64_t weapon = ActiveWeapon(t, pawn);
        ThrowParams tp;
        if (!GetThrowParams(t, pawn, tp)) { printf("[-] arcmatch: no throw params (prime the grenade)\n"); RemoveHijack(t); return 0; }
        ThrowCtx c; c.t = &t; c.pawn = pawn; c.weapon = weapon; c.tracer = tr0;
        c.eye = tp.eye; c.start = tp.start; c.playerVel = tp.vel;
        float s = t.Read<float>(weapon + soff::m_flThrowStrength);
        if (fabsf(s - 0.5f) <= 0.1f) s = 0.5f;
        c.strength = s; c.throwVel = WeaponThrowVel(t, weapon, 750.0f);
        c.gravity = 320.0f; c.radius = 24.0f; c.target = gLast;
        Cand one{ tp.angles.y, tp.angles.x };
        float d = 0; V3 land{};
        const bool okc = EvalBatch(c, &one, 1, &d, &land);
        if (!okc) { printf("[-] arcmatch: sim failed\n"); RemoveHijack(t); return 0; }
        int oSeg = 0, oPts = 0; V3 oLast{};
        TrailStats(t, c.tracer, oSeg, oPts, oLast);
        printf("[arc] ours        : %d segments, %d pts, rests %.2f %.2f %.2f\n",
               oSeg, oPts, oLast.x, oLast.y, oLast.z);
        printf("[arc] tracer: preview 0x%llX fuse=%d grav=%.3f | sim 0x%llX fuse=%d grav=%.3f\n",
               (unsigned long long)tr0, t.Read<int>(tr0 + soff::m_TracerFuseType), t.Read<float>(tr0 + soff::m_flGravity),
               (unsigned long long)c.tracer, t.Read<int>(c.tracer + soff::m_TracerFuseType), t.Read<float>(c.tracer + soff::m_flGravity));
        printf("[arc] landing delta %.2f u\n", dist(gLast, oLast));
        // Quantify how far the preview's simplified +-2u AABB sits from the
        // per-grenade model hull that the real thrown projectile carries.
        {
            const bool sh = g_forceHull, sa = g_forceAABB;
            g_forceHull = true; g_forceAABB = false;
            if (ForceHull(t))
            {
                c.upgraded = false; c.elastInit = false;
                float d2 = 0; V3 land2{};
                if (EvalBatch(c, &one, 1, &d2, &land2))
                {
                    int s2 = 0, p2 = 0; V3 l2{};
                    TrailStats(t, c.tracer, s2, p2, l2);
                    printf("[arc] ours(hull)  : %d segments, %d pts, rests %.2f %.2f %.2f (delta %.2f u from AABB)\n",
                           s2, p2, l2.x, l2.y, l2.z, dist(l2, oLast));
                }
                RestoreHull(t);
            }
            g_forceHull = sh; g_forceAABB = sa;
        }
        printf("[arc] inputs: strength %.2f throwvel %.0f  eye %.1f %.1f %.1f  start %.1f %.1f %.1f  vel %.1f %.1f %.1f  view %.2f %.2f\n",
               c.strength, c.throwVel, c.eye.x, c.eye.y, c.eye.z,
               c.start.x, c.start.y, c.start.z, c.playerVel.x, c.playerVel.y, c.playerVel.z,
               tp.angles.x, tp.angles.y);
        RemoveHijack(t);
        return 0;
    }

    if (evalAngTest)
    {
        // Ground truth for "why can't the solver find the angle I know works?".
        // Evaluate OUR simulation at the exact aim angle found by hand, then run
        // the solver on the same target and print what it lands on.  If our sim
        // agrees the given angle hits but the solver misses, the search is at
        // fault; if our sim also misses, the inputs / physics differ.
        if (!havePoint) { printf("[-] evalang: also pass the target as --point=x,y,z\n"); return 0; }
        int idx = -1;
        uint64_t tr0 = FindTracer(t, &idx);
        if (!tr0 && g_waitTracer > 0)
        {
            printf("[eval] waiting up to %d s for a CGrenadeTracer - grab the HE grenade and hold the left mouse button to charge\n", g_waitTracer);
            for (int wi = 0; wi < g_waitTracer * 4 && !tr0; ++wi) { Sleep(250); tr0 = FindTracer(t, &idx); }
        }
        if (!tr0) { printf("[-] evalang: no CGrenadeTracer - hold a grenade with the preview on\n"); return 0; }
        const uint64_t weapon = ActiveWeapon(t, pawn);
        ThrowParams tp;
        if (!GetThrowParams(t, pawn, tp)) { printf("[-] evalang: no throw params (hold/prime the grenade)\n"); return 0; }
        if (!InstallHijack(t)) { printf("[-] evalang: cannot park the preview\n"); return 0; }
        Sleep(30);

        ThrowCtx c; c.t = &t; c.pawn = pawn; c.weapon = weapon; c.tracer = tr0;
        c.eye = tp.eye; c.start = tp.start; c.playerVel = tp.vel;
        float s = t.Read<float>(weapon + soff::m_flThrowStrength);
        if (fabsf(s - 0.5f) <= 0.1f) s = 0.5f;
        c.strength = s; c.throwVel = WeaponThrowVel(t, weapon, throwVel);
        c.gravity = gravity; c.radius = radius; c.target = fixedPoint;
        c.hasSeed = true; c.seedYaw = tp.angles.y; c.seedPitch = tp.angles.x;

        if (evalJump)
        {
            // Same transform the I (jump-throw) branch applies: the throw leaves
            // the apex of a jump, so the eye/start rise by the measured apex and
            // the inherited horizontal velocity is the live run speed (vertical
            // part replaced by the measured release vz).
            const float kh = jumpH;
            const V3 ne = EntityOrigin(t, pawn) + t.Read<V3>(pawn + soff::m_vecViewOffset);
            c.eye = ne; c.start = ne;
            c.eye.z += kh; c.start.z += kh;
            V3 pv = t.Read<V3>(pawn + soff::m_vecAbsVelocity);
            pv.z = 0.0f;
            if (jumpSpeed >= 0.0f)
            {
                const float sp = len(pv);
                if (sp > 1.0f) pv = pv * (jumpSpeed / sp);
                else { const float rad = tp.angles.y * 0.0174532925f; pv = v3(cosf(rad), sinf(rad), 0.0f) * jumpSpeed; }
            }
            pv.z = fabsf(tp.vel.z) > 1.0f ? tp.vel.z : g_jumpVz;
            c.playerVel = pv;
            printf("[eval] JUMP mode: apex +%.2f u  hspeed %.0f u/s  vz %.0f u/s\n",
                   kh, sqrtf(pv.x * pv.x + pv.y * pv.y), pv.z);
        }

        {
            const uint64_t hp = t.Read<uint64_t>(t.base + coff::offCollisionMode);
            const int hb = hp ? t.Read<unsigned char>(hp + 88) : -1;
            const char* mode = g_forceHull ? "model hull (forced)"
                             : g_forceAABB ? "+-2u AABB (forced)"
                             : hb > 0      ? "model hull (as the game)"
                             : hb == 0     ? "+-2u AABB (as the game)" : "unknown";
            printf("[eval] target %.2f %.2f %.2f\n", fixedPoint.x, fixedPoint.y, fixedPoint.z);
            printf("[eval] throw: eye %.2f %.2f %.2f  start %.2f %.2f %.2f  vel %.2f %.2f %.2f\n",
                   c.eye.x, c.eye.y, c.eye.z, c.start.x, c.start.y, c.start.z,
                   c.playerVel.x, c.playerVel.y, c.playerVel.z);
            printf("[eval] strength %.2f  throwvel %.0f  gravity %.0f  collision %s  elasticity %.3f\n",
                   c.strength, c.throwVel, c.gravity, mode,
                   t.Read<float>(tr0 + soff::m_flElasticity));
        }

        Cand given{ g_evalYaw, g_evalPitch };
        float d1 = 0; V3 land1{};
        const bool ok1 = EvalBatch(c, &given, 1, &d1, &land1);
        if (!ok1) { printf("[-] evalang: sim failed at the given angle\n"); RemoveHijack(t); return 0; }
        {
            int seg = 0, pts = 0; V3 last{};
            TrailStats(t, c.tracer, seg, pts, last);
            V3 first{}; int fs = 0, fb = 0;
            TrailFirstContact(t, c.tracer, first, fs, fb);
            printf("[eval] given setang pitch %.4f yaw %.4f -> OUR sim rests %.2f %.2f %.2f  (%.2f u from target, %d segs, %d bounce(s))\n",
                   g_evalPitch, g_evalYaw, land1.x, land1.y, land1.z, dist(land1, fixedPoint), seg, fb);
            printf("[eval]   first contact %.2f %.2f %.2f  ->  %.2f u past it\n",
                   first.x, first.y, first.z, dist(first, land1));
        }

        ThrowCtx c2 = c;
        c2.evals = 0; c2.bestDist = 1e30f; c2.bestLandDist = 1e30f; c2.bestArcDist = 1e30f;
        c2.bestBounce = 0; c2.upgraded = false; c2.elastInit = false; c2.retries = 0; c2.tracerGone = false;
        c2.tracer = tr0;
        if (SolveThrow(c2, maxEvals))
        {
            printf("[eval] solver best: yaw %.4f pitch %.4f -> rests %.2f %.2f %.2f  (%.2f u off, arc %.2f u, %d bounce(s), %d sims)\n",
                   c2.bestYaw, c2.bestPitch, c2.bestLand.x, c2.bestLand.y, c2.bestLand.z,
                   c2.bestDist, c2.bestArcDist, c2.bestBounce, c2.evals);
            printf("[eval] solver setang %.4f %.4f   |   you said %.4f %.4f\n",
                   c2.bestPitch, c2.bestYaw, g_evalPitch, g_evalYaw);
        }
        else printf("[-] evalang: solver run failed\n");
        RemoveHijack(t);
        return 0;
    }

    if (followTest)
    {
        // Live coupling check: while you hold/aim/charge the grenade, sample the
        // game own preview landing and OUR simulation landing for the SAME live
        // inputs, repeatedly, and print the delta.  If the delta stays ~0 the
        // physics chain matches the preview frame-for-frame, so any real throw
        // miss is an input/timing difference, not the bounce model.
        for (int it = 0; it < 25; ++it)
        {
            int idx = -1;
            const uint64_t tr = FindTracer(t, &idx);
            if (!tr) { printf("[follow] %2d: no CGrenadeTracer (hold a primed grenade)\n", it); Sleep(300); continue; }
            const uint64_t weapon = ActiveWeapon(t, pawn);
            if (!weapon) { printf("[follow] %2d: no active weapon\n", it); Sleep(300); continue; }
            ThrowParams tp;
            if (!GetThrowParams(t, pawn, tp)) { printf("[follow] %2d: no throw params\n", it); Sleep(300); continue; }
            int gSeg = 0, gPts = 0; V3 gLast{};
            TrailStats(t, tr, gSeg, gPts, gLast);
            if (!InstallHijack(t)) { printf("[follow] %2d: cannot park the preview\n", it); break; }
            Sleep(20);
            ThrowCtx c; c.t = &t; c.pawn = pawn; c.weapon = weapon; c.tracer = tr;
            c.eye = tp.eye; c.start = tp.start; c.playerVel = tp.vel;
            float s = t.Read<float>(weapon + soff::m_flThrowStrength);
            if (fabsf(s - 0.5f) <= 0.1f) s = 0.5f;
            c.strength = s; c.throwVel = WeaponThrowVel(t, weapon, 750.0f);
            c.gravity = 320.0f; c.radius = 24.0f; c.target = gLast;
            Cand one{ tp.angles.y, tp.angles.x };
            float d = 0; V3 land{};
            const bool okc = EvalBatch(c, &one, 1, &d, &land);
            RemoveHijack(t);
            if (!okc) { printf("[follow] %2d: sim failed\n", it); Sleep(300); continue; }
            printf("[follow] %2d: str %.2f view %.1f/%.1f | preview %.1f %.1f %.1f | ours %.1f %.1f %.1f | delta %.2f u\n",
                   it, s, tp.angles.x, tp.angles.y,
                   gLast.x, gLast.y, gLast.z, land.x, land.y, land.z, dist(gLast, land));
            Sleep(300);
        }
        return 0;
    }

    if (previewDiff)
    {
        // Does the game's live preview suppress bounces because the shared tracer
        // carries elasticity 0?  Print the preview landing and our sim landing,
        // then force a sane elasticity and see whether the game preview moves.
        int idx = -1;
        const uint64_t tr = FindTracer(t, &idx);
        if (!tr) { printf("[-] previewdiff: no CGrenadeTracer - hold a grenade with the preview on\n"); return 0; }
        PrintTracerPhysics(t, tr);
        int s0 = 0, p0 = 0; V3 p0v{};
        TrailStats(t, tr, s0, p0, p0v);
        printf("[pd] game preview now: %d segs %d pts  rests %.2f %.2f %.2f\n", s0, p0, p0v.x, p0v.y, p0v.z);
        const uint64_t weapon = ActiveWeapon(t, pawn);
        ThrowParams tp;
        const bool haveTp = GetThrowParams(t, pawn, tp);
        const float oElast = t.Read<float>(tr + soff::m_flElasticity);
        if (haveTp && weapon)
        {
            if (!InstallHijack(t)) { printf("[-] previewdiff: cannot park the preview\n"); return 0; }
            Sleep(30);
            ThrowCtx c; c.t = &t; c.pawn = pawn; c.weapon = weapon; c.tracer = tr;
            c.eye = tp.eye; c.start = tp.start; c.playerVel = tp.vel;
            float s = t.Read<float>(weapon + soff::m_flThrowStrength);
            if (fabsf(s - 0.5f) <= 0.1f) s = 0.5f;
            c.strength = s; c.throwVel = WeaponThrowVel(t, weapon, 750.0f);
            c.gravity = 320.0f; c.radius = 24.0f; c.target = p0v;
            Cand one{ tp.angles.y, tp.angles.x };
            float d = 0; V3 land{};
            const bool okc = EvalBatch(c, &one, 1, &d, &land);
            int os = 0, op = 0; V3 ol{};
            if (okc) TrailStats(t, c.tracer, os, op, ol);
            RemoveHijack(t);
            if (okc)
                printf("[pd] our sim       : %d segs %d pts  rests %.2f %.2f %.2f  (elasticity %.3f, view %.2f/%.2f)\n",
                       os, op, ol.x, ol.y, ol.z, t.Read<float>(c.tracer + soff::m_flElasticity), tp.angles.x, tp.angles.y);
        }
        t.Write<float>(tr + soff::m_flElasticity, 0.45f);
        Sleep(220);
        int s1 = 0, p1 = 0; V3 p1v{};
        if (TrailStats(t, tr, s1, p1, p1v))
            printf("[pd] preview e=.45 : %d segs %d pts  rests %.2f %.2f %.2f  (moved %.2f u from the game's own value)\n",
                   s1, p1, p1v.x, p1v.y, p1v.z, dist(p0v, p1v));
        else
            printf("[pd] preview e=.45 : no arc drawn\n");
        t.Write<float>(tr + soff::m_flElasticity, oElast);
        return 0;
    }

    if (patchTest)
    {
        // patch / verify / restore, no simulation: proves both code patches are
        // writable and land where we think they do
        printf("[patch] blob %zu bytes at 0x%llX\n", g_blobLen,
               (unsigned long long)(t.scratch + SC_BLOB));
        uint8_t before[2][14] = { { 0 } }, back[2][14] = { { 0 } };
        for (int i = 0; i < g_siteCount; ++i)
            t.Rd(t.base + g_sites[i].rva, before[i], 14);

        const bool ok = InstallHijack(t);
        bool good = ok;
        for (int i = 0; i < g_siteCount; ++i)
        {
            uint8_t after[14] = { 0 };
            const uint64_t va = t.base + g_sites[i].rva;
            t.Rd(va, after, 14);
            uint64_t tgt = 0;
            memcpy(&tgt, after + 6, 8);
            const bool one = after[0] == 0xFF && after[1] == 0x25 && after[2] == 0 &&
                             after[3] == 0 && after[4] == 0 && after[5] == 0 &&
                             tgt == t.scratch + SC_BLOB;
            good = good && one;
            printf("[patch] %-16s 0x%llX  %02X %02X %02X %02X %02X -> 0x%llX  %s\n",
                   g_sites[i].name, (unsigned long long)va,
                   after[0], after[1], after[2], after[3], after[4],
                   (unsigned long long)tgt, one ? "ok (jmp [rip+0] -> blob)" : "FAILED");
        }
        RemoveHijack(t);
        bool restored = true;
        for (int i = 0; i < g_siteCount; ++i)
        {
            const uint64_t va = t.base + g_sites[i].rva;
            t.Rd(va, back[i], 14);
            const bool one = memcmp(before[i], back[i], 14) == 0;
            restored = restored && one;
            printf("[patch] restored %-16s %02X %02X %02X %02X %02X  %s\n",
                   g_sites[i].name, back[i][0], back[i][1], back[i][2], back[i][3],
                   back[i][4], one ? "ok" : "MISMATCH");
        }
        return (good && restored) ? 0 : 1;
    }

    if (jobTest)
    {
        // hand a single call to the game thread and see whether it picks it up:
        // proves the preview callback really runs every frame with a grenade out
        const uint64_t fn = t.base + coff::fnGetAbsOrigin;
        uint8_t e[0x80];
        memset(e, 0, sizeof(e));
        memcpy(e + 0x00, &fn, 8);
        memcpy(e + 0x08, &pawn, 8);
        if (!InstallHijack(t)) { printf("[-] hijack failed\n"); return 1; }
        const DWORD t0 = GetTickCount();
        const bool ok = RunQueue(t, e, 1, pawn, 4000);
        const DWORD dt = GetTickCount() - t0;
        uint32_t hits = 0;
        t.Rd(t.scratch + SC_JOB + JOB_HITS, &hits, 4);
        uint8_t out[0x80] = { 0 };
        t.Rd(t.scratch + SC_JOB + JOB_ENTRIES, out, sizeof(out));
        uint64_t ret = 0;
        memcpy(&ret, out + 0x58, 8);
        RemoveHijack(t);
        printf("[job] %s in %lu ms, callback ran %u time(s)\n",
               ok ? "done" : "TIMED OUT", dt, hits);
        if (ret)
        {
            const V3 p = t.Read<V3>(ret);
            printf("[job] GetAbsOrigin(pawn) -> 0x%llX = %.1f %.1f %.1f\n",
                   (unsigned long long)ret, p.x, p.y, p.z);
        }
        if (!ok && hits == 0)
            printf("[!] the game never called the preview callback - hold a grenade and\n"
                   "    make sure sv_grenade_trajectory_prac_pipreview is 1\n");
        return ok ? 0 : 1;
    }

    if (simTest) { SimTest(t, pawn, throwVel); return 0; }

    V3   target = havePoint ? fixedPoint : v3(0, 0, 0);
    bool haveTarget = havePoint;
    int  prevP = 0, prevO = 0, prevI = 0, prevJ = 0;

    for (;;)
    {
        const int p = (GetAsyncKeyState('P') & 0x8000) != 0;
        const int o = (GetAsyncKeyState('O') & 0x8000) != 0;
        const int ik = (GetAsyncKeyState('I') & 0x8000) != 0;
        const int jk = (GetAsyncKeyState('J') & 0x8000) != 0;
        const bool pressP = p && !prevP;
        const bool pressO = o && !prevO;
        const bool pressI = ik && !prevI;
        const bool pressJ = jk && !prevJ;
        prevP = p; prevO = o; prevI = ik; prevJ = jk;

        // ESC used to quit - but CS2 itself uses ESC (menu, closing the buy menu),
        // so a single in-game ESC killed the tool mid-session.  Quit on END instead
        // and tell the user once if they press ESC.
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000)
        {
            static bool toldEsc = false;
            if (!toldEsc)
            {
                toldEsc = true;
                printf("[i] ESC is ignored (CS2 uses it) - press END to quit\n");
            }
        }
        if (GetAsyncKeyState(VK_END) & 0x8000)
        {
            printf("[i] exit: END\n");
            break;
        }


        const uint64_t curPawn = LocalPawn(t);
        if (!AlivePawn(t, curPawn))
        {
            if (once)
            {
                printf("[i] exit: --once and no live local player\n");
                break;
            }
            Sleep(50);
            continue;
        }

        // heartbeat: if the process disappears, the log shows how long it was
        // still polling keys before it went
        {
            static DWORD lastHb = GetTickCount();
            if (GetTickCount() - lastHb > 20000)
            {
                lastHb = GetTickCount();
                printf("[hb] polling keys, pawn 0x%llX, %d remote calls so far\n",
                       (unsigned long long)curPawn, t.calls);
            }
        }


        if (pressP) printf("[key] P\n");
        if (pressO) printf("[key] O\n");
        if (pressI) printf("[key] I\n");
        if (pressJ) printf("[key] J\n");

        if (pressP || (once && !haveTarget))
        {
            RayHit rh;
            if (ServerCastRayPoint(t, curPawn, rh))
            {
                if (!rh.hit || rh.dist < 4.0f || rh.startSolid)
                {
                    // a trace that starts inside a solid returns fraction 0 and
                    // endpos == start, i.e. the "target" is our own eye - solving
                    // for that produces a meaningless throw
                    printf("[P] no usable surface (frac %.3f, %.0f u)%s\n",
                           rh.fraction, rh.dist,
                           rh.startSolid ? " - trace started inside a solid" : "");
                    printf("    aim at a wall or the floor first; the sky gives no target\n");
                }
                else
                {
                    target = rh.point; haveTarget = true;
                    printf("[P] hit  point %.2f %.2f %.2f  (frac %.3f, %.0f u)\n",
                           target.x, target.y, target.z, rh.fraction, rh.dist);
                    if (!g_noMark)
                        printf("    cast_ray (server.dll direct) - the game marks the hit itself\n");
                }
            }
            else printf("[-] P: server cast_ray failed\n");
        }

        if (pressO || (once && haveTarget))
        {
            if (!haveTarget)
            {
                printf("[!] O: no target yet - press P first (or --point=)\n");
            }
            else
            {
                const uint64_t weapon = ActiveWeapon(t, curPawn);
                const int def = weapon ? WeaponDefIndex(t, weapon) : 0;
                if (!weapon || def < 43 || def > 48)
                {
                    printf("[!] O: hold a grenade (active def=%d)\n", def);
                }
                else
                {
                    int tracerIdx = -1;
                    uint64_t tracer = FindTracer(t, &tracerIdx);
                    if (!tracer && g_hijackOn)
                    {
                        // The preview entry point is parked, so the game cannot create
                        // its tracer right now.  Hand the callback back for a few frames,
                        // let it spawn one, then take it again.
                        RemoveHijack(t);
                        for (int k = 0; k < 8 && !tracer; ++k)
                        { Sleep(20); tracer = FindTracer(t, &tracerIdx); }
                        InstallHijack(t);
                    }
                    // while the preview cvar is on, the game respawns its tracer every
                    // frame - give it a few frames to show up before giving up
                    for (int k = 0; !tracer && !g_spawnCreate && k < 4; ++k)
                    { Sleep(15); tracer = FindTracer(t, &tracerIdx); }
                    if (!tracer && g_spawnCreate)
                    {
                        // fallback only: Spawn allocates an entity out of the
                        // entity system, which is main-thread-only
                        const uint64_t vtable = t.Read<uint64_t>(weapon);
                        const uint64_t typeFn = vtable ? t.Read<uint64_t>(vtable + 0xD58) : 0;
                        uint64_t type = 0, aw[1] = { weapon };
                        if (!IsClientCode(t, typeFn) || !t.Call(typeFn, aw, 1, &type))
                            printf("[-] O: --spawn=create: grenade type query failed\n");
                        else
                        {
                            uint64_t at[2] = { type, 0 };
                            if (!t.Call(t.base + coff::fnGetTracer, at, 2, &tracer) || !tracer)
                                printf("[-] O: --spawn=create: Spawn returned nothing\n");
                        }
                    }
                    if (!tracer)
                    {
                        printf("[-] O: no CGrenadeTracer in the entity list.\n"
                               "    hold the grenade with sv_grenade_trajectory_prac_pipreview 1 so the\n"
                               "    game spawns one, then press O again\n"
                               "    (--spawn=create calls Spawn from our thread; that tends to take cs2 down)\n");
                    }
                    else
                    {
                        if (g_verbose)
                            printf("    using CGrenadeTracer 0x%llX (entity idx %d)\n",
                                   (unsigned long long)tracer, tracerIdx);
                        {
                            // Do NOT override the tracer's fuse type.  The game's own
                            // per-frame preview uses whatever fuse the tracer spawner
                            // gave it; writing 2 (decoy) here made an HE tracer take the
                            // decoy "stick to the first surface" branch in sub_1810D2AC0
                            // (if m_iType==2 && normal.z>=thr -> SetAbsVelocity(0)), which
                            // cut the bounce run to <=1 hop on the very tracer the live
                            // preview draws with.  Our sim, driving that same tracer,
                            // degraded the same way - the two falsely "matched".  Leaving
                            // it untouched keeps our sim identical to the preview.

                            const V3 origin = EntityOrigin(t, curPawn);
                            const V3 nodeEye = origin + t.Read<V3>(curPawn + soff::m_vecViewOffset);

                            // Ask the game for the throw inputs instead of deriving
                            // them: eye, trace start and inherited velocity all come
                            // out of the stashed grenade parameters.
                            ThrowParams tp;
                            const bool haveTp = GetThrowParams(t, curPawn, tp);
                            const V3 eye = haveTp ? tp.eye : nodeEye;

                            ThrowCtx c;
                            c.t = &t; c.pawn = curPawn; c.weapon = weapon; c.tracer = tracer;
                            c.eye = eye;
                            c.start = haveTp ? tp.start : nodeEye;
                            c.playerVel = haveTp ? tp.vel
                                                 : t.Read<V3>(curPawn + soff::m_vecAbsVelocity);
                            if (g_verbose)
                                printf("    throw params: %s  eye %.1f %.1f %.1f (node eye %.1f %.1f %.1f)\n"
                                       "                  start %.1f %.1f %.1f  vel %.1f %.1f %.1f  view %.1f %.1f\n",
                                       haveTp ? "from the game" : "FALLBACK",
                                       eye.x, eye.y, eye.z, nodeEye.x, nodeEye.y, nodeEye.z,
                                       c.start.x, c.start.y, c.start.z,
                                       c.playerVel.x, c.playerVel.y, c.playerVel.z,
                                       tp.angles.x, tp.angles.y);
                            c.strength = clampf(t.Read<float>(weapon + soff::m_flThrowStrength), 0.0f, 1.0f);
                            if (fabsf(c.strength - 0.5f) <= 0.1f) c.strength = 0.5f;
                            c.throwVel = WeaponThrowVel(t, weapon, throwVel);
                            if (fabsf(c.throwVel - throwVel) > 0.5f)
                                printf("[O] this grenade throws at %.0f u/s (cli said %.0f)\n",
                                       c.throwVel, throwVel);
                            c.gravity = gravity;
                            c.target = target;
                            c.radius = radius;
                            c.aimYaw = haveTp ? tp.angles.y : 0.0f;
                            if (haveTp && !g_noSeed) { c.hasSeed = true; c.seedYaw = tp.angles.y; c.seedPitch = tp.angles.x; }

                            // Do not copy the weapon's gravity onto the tracer: the
                            // game's own preview never touches it, so whatever the
                            // tracer class sets is what the real projectile falls
                            // with.  Overwriting it was one way our prediction could
                            // disagree with the grenade that actually flies.  Only
                            // fill in a zero, which would simulate a straight line.
                            const float tg = t.Read<float>(tracer + soff::m_flGravity);
                            const float wg = t.Read<float>(weapon + soff::m_flGravity);
                            if (!(tg > 0.001f))
                            {
                                const float gv = (g_gravCfg > 0.0f ? g_gravCfg : 0.4f);
                                t.Write<float>(tracer + soff::m_flGravity, gv);
                                printf("[!] tracer gravity was %.3f - filled in %.3f\n", tg, gv);
                            }
                            if (g_verbose)
                                printf("    gravity: tracer %.3f  weapon %.3f\n", tg, wg);
                            {
                                const uint64_t hp = t.Read<uint64_t>(t.base + coff::offCollisionMode);
                                const int hb = hp ? t.Read<unsigned char>(hp + 88) : -1;
                                const char* mode = g_forceHull ? "model hull (forced)"
                                                 : g_forceAABB ? "+-2u AABB (forced)"
                                                 : hb > 0      ? "model hull (as the game)"
                                                 : hb == 0     ? "+-2u AABB (as the game)"
                                                               : "unknown";
                                printf("[O] collision: %s  elasticity %.3f\n", mode,
                                       t.Read<float>(tracer + soff::m_flElasticity));
                            }

                            printf("[O] def=%d strength=%.2f v=%.0f g=%.0f target %.1f %.1f %.1f\n",
                                   def, c.strength, c.throwVel, c.gravity,
                                   target.x, target.y, target.z);
                            const float pmove = len(c.playerVel);
                            if (pmove > 25.0f)
                                printf("[!] you are moving at %.0f u/s - the throw inherits 1.25x that; "
                                       "stand still (or expect a miss)\n", pmove);

                            // Snapshot what the game's own preview is drawing right
                            // now (the aim you were holding when you pressed O), so the
                            // output carries game-preview data and not only our model.
                            int pvSeg = 0, pvPts = 0; V3 pvNow{};
                            const bool havePvNow = TrailStats(t, tracer, pvSeg, pvPts, pvNow);
                            V3 pvFirst{}; int pvB = 0, pvS2 = 0;
                            const bool havePvFirst = TrailFirstContact(t, tracer, pvFirst, pvS2, pvB);

                            // Every sim runs on the game's own thread: the tracer,
                            // its scene node, the world partition and the global frame
                            // clock all belong to that thread, so calling in from ours
                            // is what used to take cs2 down a few frames later.
                            const int before = t.calls;
                            bool hijacked = g_hijackOn;
                            if (!hijacked)
                            {
                                hijacked = InstallHijack(t);
                                if (!hijacked)
                                    printf("[!] could not hook the preview callback - O cannot run\n");
                            }
                            bool solved = false;
                            if (hijacked)
                            {
                                solved = SolveThrowRobust(t, c, maxEvals);
                                PrintHits(c, "O", 50.0f);
                            }
                            // Hand the preview straight back.  We only skip its own
                            // marker write, so the ring stays ours even while the live
                            // preview keeps running - no need to freeze anything.
                            if (hijacked) RemoveHijack(t);
                            if (!solved && c.tracerGone)
                            {
                                printf("[-] O: the tracer entity was recycled mid-solve "
                                       "(%d sims done) - hold the grenade and press O again\n",
                                       c.evals);
                            }
                            else if (!solved && hijacked)
                            {
                                uint32_t hits = 0;
                                t.Rd(t.scratch + SC_JOB + JOB_HITS, &hits, 4);
                                printf("[-] O: the game thread did not run the queue (%u entries seen)\n",
                                       hits);
                                if (hits == 0)
                                    printf("[!] hold a grenade and keep "
                                           "sv_grenade_trajectory_prac_pipreview 1 - that callback is "
                                           "the only place this tool is allowed to run\n");
                            }
                            else if (solved)
                            {
                                printf("[O] yaw %.2f  pitch %.2f  -> grenade rests %.1f u (horizontal) "
                                       "from the target at %.1f %.1f %.1f  (arc passes %.1f u)  "
                                       "(%d sims, %d calls)\n",
                                       c.bestYaw, c.bestPitch, c.bestDist,
                                       c.bestLand.x, c.bestLand.y, c.bestLand.z,
                                       c.bestArcDist, c.evals, t.calls - before);
                                printf("[O] our sim: %d bounce(s), rest %.1f %.1f %.1f\n",
                                       c.bestBounce, c.bestLand.x, c.bestLand.y, c.bestLand.z);
                                const float acceptR = radius + g_restSlop;
                                if (c.bestDist <= 3.0f)
                                    printf("[O] the grenade bounces and comes to rest %.1f u from the target\n",
                                           c.bestDist);
                                else if (c.bestDist <= acceptR)
                                    printf("[O] inside %.0f u of the target (radius %.0f + %.0f roll allowance)\n",
                                           acceptR, radius, g_restSlop);
                                else if (c.bestArcDist + 8.0f < c.bestDist && c.bestArcDist <= acceptR)
                                    printf("[O] the target cannot be rested on (wall/ledge): the arc passes "
                                           "%.1f u but the grenade rolls to a stop %.1f u away\n",
                                           c.bestArcDist, c.bestDist);
                                else
                                    printf("[O] best resting point is %.1f u off (radius %.0f + %.0f) - no solution "
                                           "in budget\n", c.bestDist, radius, g_restSlop);
                                // A target on a wall or a ledge has no resting solution; only
                                // then fall back to the arc's closest approach for the marker.
                                const bool nearRing = c.bestDist > acceptR && c.bestArcDist + 8.0f < c.bestDist;
                                const V3   ringPt   = nearRing ? c.bestNear : c.bestLand;
                                if (nearRing)
                                    printf("[O] the target is not reachable as a resting point (it sits on "
                                           "a wall/ledge) - the marker shows the arc's closest approach\n");
                                // Only hand your aim over when a throw really
                                // lands inside the radius (rest, or wall/ledge arc fallback).
                                // Beyond that the angle is meaningless, so leave your aim alone
                                // instead of silently pointing you somewhere random - that
                                // inconsistency (setang sometimes, not other times) came from
                                // gating only on "solver returned", never on the distance.
                                const bool applyOk = (c.bestDist <= acceptR);
                                if (applyOk)
                                    printf("[O] setang %.2f %.2f\n", c.bestPitch, c.bestYaw);
                                else
                                    printf("[O] no throw lands within %.0f u of the target "
                                           "(best rest %.1f u, arc %.1f u) - closest attempt "
                                           "would be setang %.2f %.2f (not applied)\n",
                                           acceptR, c.bestDist, c.bestArcDist, c.bestPitch, c.bestYaw);
                                // Let the game's own preview report where it lands at
                                // this angle: push setang into the console buffers, give
                                // the preview a few frames to redraw, then read the arc
                                // it leaves on the tracer.  This is the game's number,
                                // not ours, so you can compare all three directly.
                                if (applyOk && !g_noApply)
                                {
                                    if (ServerSetAng(t, curPawn, c.bestPitch, c.bestYaw, 0.0f))
                                    {
                                        // Poll the game's own preview until its trail stops
                                        // growing, so the reported rest includes every bounce (a
                                        // single early read only caught the first segment).
                                        int gs = 0, gp = 0; V3 gPrev{};
                                        int prevSeg = -1, stable = 0; bool gotArc = false;
                                        for (int poll = 0; poll < 16; ++poll)
                                        {
                                            Sleep(140);
                                            int s2 = 0, p2 = 0; V3 pv{};
                                            if (!TrailStats(t, tracer, s2, p2, pv)) continue;
                                            gotArc = true; gs = s2; gp = p2; gPrev = pv;
                                            if (s2 == prevSeg) { if (++stable >= 2) break; }
                                            else { stable = 0; prevSeg = s2; }
                                        }
                                        if (gotArc)
                                        {
                                            const float d = len(gPrev - c.bestLand);
                                            V3 gFirst{}; int gB = 0, gS2 = 0;
                                            const bool gFirstOk = TrailFirstContact(t, tracer, gFirst, gS2, gB);
                                            printf("[O] game preview (after setang, settled): rests %.2f %.2f %.2f"
                                                   "  (%d segs, %d pts, %d bounce(s))  - %.2f u from our prediction\n",
                                                   gPrev.x, gPrev.y, gPrev.z, gs, gp, gB, d);
                                            if (gFirstOk)
                                                printf("[O]   first contact: %.2f %.2f %.2f  -> rest %.2f u past it  (target is %.2f u from first contact)\n",
                                                       gFirst.x, gFirst.y, gFirst.z,
                                                       len(gPrev - gFirst), len(target - gFirst));
                                        }
                                        else
                                            printf("[O] game preview: no arc drawn - keep "
                                                   "sv_grenade_trajectory_prac_pipreview 1 and hold the grenade\n");
                                    }
                                    else
                                        printf("[O] game preview: could not push setang to the game\n");
                                }
                                if (havePvNow)
                                {
                                    printf("[O] game preview (your aim at press): rests %.2f %.2f %.2f"
                                           "  (%d segs, %d pts, %d bounce(s))\n",
                                           pvNow.x, pvNow.y, pvNow.z, pvSeg, pvPts, pvB);
                                    if (havePvFirst)
                                        printf("[O]   first contact: %.2f %.2f %.2f  -> rest %.2f u past it\n",
                                               pvFirst.x, pvFirst.y, pvFirst.z, len(pvNow - pvFirst));
                                }
                                g_lastRing = ringPt; g_haveRing = true;
                                printf("[O] the model rests the grenade at %.2f %.2f %.2f\n",
                                       c.bestLand.x, c.bestLand.y, c.bestLand.z);
                                if (nearRing)
                                    printf("[O] (the marker instead shows the arc's closest approach at %.2f %.2f %.2f)\n",
                                           ringPt.x, ringPt.y, ringPt.z);
                            }
                            else printf("[-] O: solver aborted (remote call failed)\n");
                        }
                        }
                    }
                }
            }

        // I: jump-throw prediction.  A CS2 jump reaches about 55.83 units at its
        // apex, where the vertical velocity is ~0, so the throw simply starts
        // from the eye raised by that height with no inherited vertical speed.
        // Everything else (angle solve / landing point) is the same physics as O.
        if (pressI)
        {
            if (!haveTarget)
                printf("[!] I: no target yet - press P first (a jump throw still needs a landing spot)\n");
            else
            {
                const uint64_t weapon = ActiveWeapon(t, curPawn);
                const int def = weapon ? WeaponDefIndex(t, weapon) : 0;
                if (!weapon || def < 43 || def > 48)
                {
                    printf("[!] I: hold a grenade (active def=%d)\n", def);
                }
                else
                {
                    const float kJumpHeight = jumpH;
                    int tracerIdx = -1;
                    uint64_t tracer = FindTracer(t, &tracerIdx);
                    if (!tracer && g_hijackOn)
                    {
                        RemoveHijack(t);
                        for (int k = 0; k < 8 && !tracer; ++k)
                        { Sleep(20); tracer = FindTracer(t, &tracerIdx); }
                        InstallHijack(t);
                    }
                    for (int k = 0; !tracer && k < 4; ++k)
                    { Sleep(15); tracer = FindTracer(t, &tracerIdx); }
                    if (!tracer)
                    {
                        printf("[-] I: no CGrenadeTracer in the entity list.\n"
                               "    hold the grenade with sv_grenade_trajectory_prac_pipreview 1 so the\n"
                               "    game spawns one, then press I again\n");
                    }
                    else
                    {
                        // Fuse type left untouched - see the O branch: overriding it
                        // degrades the shared tracer's bounce to <=1 hop.

                        const V3 origin = EntityOrigin(t, curPawn);
                        const V3 nodeEye = origin + t.Read<V3>(curPawn + soff::m_vecViewOffset);
                        ThrowParams tp;
                        const bool haveTp = GetThrowParams(t, curPawn, tp);

                        ThrowCtx c;
                        c.t = &t; c.pawn = curPawn; c.weapon = weapon; c.tracer = tracer;
                        c.hasSeed = haveTp && !g_noSeed;
                        if (haveTp) { c.seedYaw = tp.angles.y; c.seedPitch = tp.angles.x; }
                        // "I" ALWAYS synthesises a jump throw.  Base the height on the standing eye
                        // (nodeEye) and add the calibrated apex exactly once; the vertical release
                        // speed is taken straight from the stash (vz = stash vz), so nothing is
                        // counted twice.
                        c.eye = nodeEye; c.start = nodeEye;
                        c.eye.z += kJumpHeight; c.start.z += kJumpHeight;
                        V3 pv = t.Read<V3>(curPawn + soff::m_vecAbsVelocity);
                        pv.z = 0.0f;
                        if (jumpSpeed >= 0.0f)
                        {
                            const float sp = len(pv);
                            if (sp > 1.0f) pv = pv * (jumpSpeed / sp);
                            else
                            {
                                const float rad = tp.angles.y * 0.0174532925f;
                                pv = v3(cosf(rad), sinf(rad), 0.0f) * jumpSpeed;
                            }
                        }
                        const bool stashVz = haveTp && fabsf(tp.vel.z) > 1.0f;
                        pv.z = stashVz ? tp.vel.z : g_jumpVz;
                        c.playerVel = pv;
                        printf("[I] synthesised jump: apex +%.2f u  hspeed %.0f u/s  vz %.0f u/s%s\n",
                               kJumpHeight, sqrtf(pv.x*pv.x+pv.y*pv.y), pv.z,
                               stashVz ? "  (vz from stash)" : "  (vz from cfg)");
                        c.strength = clampf(t.Read<float>(weapon + soff::m_flThrowStrength), 0.0f, 1.0f);
                        if (fabsf(c.strength - 0.5f) <= 0.1f) c.strength = 0.5f;
                        c.throwVel = WeaponThrowVel(t, weapon, throwVel);
                        c.gravity = gravity;
                        c.target = target;
                        c.radius = radius;
                        c.aimYaw = haveTp ? tp.angles.y : 0.0f;

                        const float tg = t.Read<float>(tracer + soff::m_flGravity);
                        if (!(tg > 0.001f)) t.Write<float>(tracer + soff::m_flGravity, 0.4f);

                        const float hspeed = sqrtf(c.playerVel.x * c.playerVel.x +
                                                   c.playerVel.y * c.playerVel.y);
                        printf("[I] jump throw apex +%.2f u  hspeed %.0f u/s  vz %.0f u/s  def=%d strength=%.2f v=%.0f g=%.0f "
                               "target %.1f %.1f %.1f\n",
                               kJumpHeight, hspeed, c.playerVel.z, def, c.strength, c.throwVel, c.gravity,
                               target.x, target.y, target.z);

                        const int before = t.calls;
                        bool hijacked = g_hijackOn;
                        if (!hijacked) hijacked = InstallHijack(t);
                        bool solved = false;
                        if (hijacked)
                        {
                            solved = SolveThrowRobust(t, c, maxEvals);
                            PrintHits(c, "I", 50.0f);
                        }
                        if (hijacked) RemoveHijack(t);
                        if (!solved && c.tracerGone)
                            printf("[-] I: the tracer entity was recycled mid-solve (%d sims done) "
                                   "- hold the grenade and press I again\n", c.evals);
                        else if (!solved)
                        {
                            uint32_t hits = 0;
                            t.Rd(t.scratch + SC_JOB + JOB_HITS, &hits, 4);
                            printf("[-] I: the game thread did not run the queue (%u entries seen)\n", hits);
                        }
                        else
                        {
                            printf("[I] yaw %.2f  pitch %.2f  -> grenade rests %.1f u (horizontal) from the "
                                   "target at %.1f %.1f %.1f  (arc passes %.1f u)  (%d sims, %d calls)\n",
                                   c.bestYaw, c.bestPitch, c.bestDist,
                                   c.bestLand.x, c.bestLand.y, c.bestLand.z,
                                   c.bestArcDist, c.evals, t.calls - before);
                            const float acceptR = radius + g_restSlop;
                            if (c.bestDist <= 3.0f)
                                printf("[I] the grenade bounces and comes to rest %.1f u from the target\n",
                                       c.bestDist);
                            else if (c.bestDist <= acceptR)
                                printf("[I] inside %.0f u of the target (radius %.0f + %.0f roll allowance)\n",
                                       acceptR, radius, g_restSlop);
                            else if (c.bestArcDist + 8.0f < c.bestDist && c.bestArcDist <= acceptR)
                                printf("[I] the target cannot be rested on (wall/ledge): the arc passes "
                                       "%.1f u but the grenade rolls to a stop %.1f u away\n",
                                       c.bestArcDist, c.bestDist);
                            else
                                printf("[I] best resting point is %.1f u off (radius %.0f + %.0f) - no solution "
                                       "in budget\n", c.bestDist, radius, g_restSlop);
                            const bool nearRing = c.bestDist > acceptR && c.bestArcDist + 8.0f < c.bestDist;
                            const V3   ringPt   = nearRing ? c.bestNear : c.bestLand;
                            if (nearRing)
                                printf("[I] no angle leaves the grenade resting near this spot "
                                       "(it sits above a pit/ledge) - see below\n");
                            const bool applyOk = (c.bestDist <= acceptR);
                            if (applyOk)
                                printf("[I] setang %.2f %.2f\n", c.bestPitch, c.bestYaw);
                            else
                                printf("[I] no throw lands within %.0f u of the target "
                                       "(best rest %.1f u, arc %.1f u) - closest attempt "
                                       "would be setang %.2f %.2f (not applied)\n",
                                       acceptR, c.bestDist, c.bestArcDist, c.bestPitch, c.bestYaw);
                            // I used to only PRINT the angle.  Push it into the game
                            // the same way O does, so the view actually snaps to it.
                            // (No standing-preview read-back here: the live preview
                            //  draws a standing throw, not the jump throw we solved.)
                            if (applyOk && !g_noApply)
                            {
                                if (ServerSetAng(t, curPawn, c.bestPitch, c.bestYaw, 0.0f))
                                    printf("[I] setang pushed to the game\n");
                                else
                                    printf("[I] could not push setang to the game\n");
                            }
                            g_lastRing = ringPt; g_haveRing = true;
                            printf("[I] the model rests the grenade at %.2f %.2f %.2f\n",
                                   c.bestLand.x, c.bestLand.y, c.bestLand.z);
                            if (nearRing)
                                printf("[I] (the marker instead shows the arc's closest approach at %.2f %.2f %.2f)\n",
                                       ringPt.x, ringPt.y, ringPt.z);
                        }
                    }
                }
            }
        }

        // J: measure a real jump so I stops guessing the apex / horizontal carry
        if (pressJ)
        {
            JumpData jd;
            if (!MeasureJump(t, curPawn, jd))
                printf("[-] J: no live local player\n");
            else if (!jd.jumped)
                printf("[-] J: no jump detected - press J, then jump within 3 s (hold LMB with a grenade to also capture the throw velocity)\n");
            else
            {
                if (jd.released)
                    printf("[J] real jump throw: release at %.2f u rise, hspeed %.0f u/s, vz %.0f u/s\n",
                           jd.relRise, jd.relHs, jd.relVz);
                else
                    printf("[J] real jump: apex %.2f u, hspeed %.0f u/s, launch vz %.0f u/s (no throw seen)\n",
                           jd.apex, jd.hspeed, jd.launchVz);
                const float useApex = jd.released ? jd.relRise : jd.apex;
                const float useHs   = jd.released ? jd.relHs   : jd.hspeed;
                const float useVz   = jd.released ? jd.relVz   : 0.0f;
                if (!jumpHSet)     jumpH = useApex;
                if (!jumpSpeedSet) jumpSpeed = useHs;
                g_jumpVz = useVz;
                printf("[J] I will use apex %.2f u, hspeed %.0f u/s, vz %.0f u/s%s\n",
                       jumpH, jumpSpeed, g_jumpVz,
                       (jumpHSet || jumpSpeedSet) ? " (CLI overrides win)" : "");
                SaveJumpCfg(jumpH, jumpSpeed, g_jumpVz);
                printf("[J] now hold a grenade and press I to solve with the measured jump\n");
            }
        }

        if (once)
        {
            printf("[i] exit: --once finished its single P/O pass.\n");
            break;
        }
        Sleep(10);
    }
    ReleasePreviewCallback(t);   // never leave client.dll patched on exit
    printf("[i] client.dll patches restored, tool exiting\n");
    // a double-clicked window closes with the process, taking the reason with it
    {
        DWORD pids[4] = { 0, 0, 0, 0 };
        if (GetConsoleProcessList(pids, 4) <= 1)
        {
            printf("[i] press Enter to close this window\n");
            fflush(stdout);
            (void)getchar();
        }
    }
    return 0;
}