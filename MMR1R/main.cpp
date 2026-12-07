#include <windows.h>
#include <iostream>
#include <vector>
#include <shlobj.h>
#include <string>
#include <algorithm>
#include <functional>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstdarg>
#include <share.h>
#include <io.h>
#include <Psapi.h>
#include <d3d9.h>

#include "MinHook.h"
#include "MovementRecorder.h"
#include "WalkKeys.h"

// ImGui Includes
#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"

// --- Globals ---
typedef bool(__fastcall* CreateMoveFn)(void*, float, CUserCmd*);
CreateMoveFn oCreateMove = nullptr;

typedef long(__stdcall* EndSceneFn)(IDirect3DDevice9*);
EndSceneFn oEndScene = nullptr;

HWND g_hWindow = NULL;
WNDPROC oWndProc;
bool g_bMenuOpen = false;
bool g_bImGuiInit = false;
HANDLE g_UnloadEvent = NULL;

// --- Engine Pointers ---
void* g_pEngineClient = nullptr;

// --- Mode / TAS state ---
const char* g_ModeNames[] = { "Normal", "Segmented", "TAS" };
int   g_ModeIdx = MODE_NORMAL;
int   g_Tickrate = 100;        // used only to display run time (frames -> mm:ss)

// HUD overlay (top-left status bar shown when the menu is closed).
bool g_bShowHud = true;

static const char* BUILD_NAME = "MMR1R";
static const char* BUILD_TAG  = "v1";
static const char* BUILD_NOTE = "Release build.";

// Hides everything drawn outside the menu (HUD + popups). For recording video.
// PushToast drops messages while muted so nothing piles up.
bool g_bHudMuted = false;

// Shows the buttons we send, not the ones held. With the optimizer on those differ.
bool g_bShowKeys = false;

// --- Optimization: input assists, applied before the recorder captures the tick ---
bool g_bNullBinds = false;

// Strafe optimizer. Aims wishdir 90 deg to velocity (best gain at any airaccel),
// only touches the command angle, never the view, and only in the air.
// Strength limits how hard/fast it corrects.
bool  g_bAutoStrafe = false;
int   g_StrafeStrength = 60;

// A take ends at the finish line. After a finish, !r / Stop / Play end the take there;
// before one, !r just drops the attempt and keeps the saved segments.
static const bool g_bTakeEndsAtFinish = true;

// Start circle, route trail and landing boxes.
bool   g_bStartMarker = true;
ImVec4 g_StartColor = ImVec4(0.40f, 0.85f, 0.50f, 0.90f);
bool   g_bRouteTrail = true;
int    g_TrailStyle = 0;             // 0 line, 1 dots, 2 dashes
ImVec4 g_TrailColor = ImVec4(0.30f, 0.62f, 1.00f, 0.85f);
float  g_TrailWidth = 2.0f;          // px
int    g_TrailSpacing = 24;          // u between dots, or one dash + gap
int    g_TrailRange = 4000;          // u around you that gets drawn, 0 = all
bool   g_bLandBoxes = true;
ImVec4 g_LandColor = ImVec4(1.00f, 0.62f, 0.20f, 0.90f);
int    g_LandSize = 32;              // u across, 32 = player footprint
static const char* g_TrailStyles[] = { "Line", "Dots", "Dashes" };

// Walk to start (servers without the plugin, see "Walk to start" below).
bool   g_bWalkToStart = true;
bool   g_bWalkUseShavit = true;      // !r first, then !ss + !r once on the spot
static float g_KeyFwd = 400.0f;      // what your W sends (cl_forwardspeed), learned from your input
int    g_WalkRadius = 300;           // u from the start a walk can begin
bool   g_bAlignCam = true;
float  g_AlignTime = 0.6f;           // s, 0 = instant
int    g_AlignStyle = 0;             // 0 smooth, 1 linear, 2 snappy
static const char* g_AlignStyles[] = { "Smooth", "Linear", "Snappy" };
static int  g_W2SState = 0;          // view matrix: 0 checking, 1 ok, -1 unusable
static char g_RouteMap[64] = "";     // map the loaded run is on
static std::vector<float> g_LandPts;
static int g_RouteFrames = 0, g_RouteKnown = 0;

float g_AutoStrafeLive = 0.0f;   // error before correction (diagnostic)
float g_StrafeCorrLive = 0.0f;   // correction applied (diagnostic)
float g_GainEfficiency = 0.0f;   // achieved gain / theoretical max
float g_GainPerTick = 0.0f;
float g_PeakSpeed = 0.0f;
float g_LastJumpPeak = 0.0f;
int   g_RescueTicks = 0;         // ticks the rescue took over
int   g_AirTicksSeen = 0;        // airborne strafing ticks, to put that in proportion

// What we actually send, for the key display. Written once per new command.
int   g_SentButtons = 0;
float g_SentSide = 0.0f;
float g_SentFwd = 0.0f;
int   g_SentPerfectSide = 0;

// Dead-tick rescue, always on. Mostly fires on strafe switches; at high speed it fires
// more because the gain window gets tiny.
const bool g_bRescue = true;

// Speed window:
//   activate above    - below this the optimizer leaves you alone (prestrafe, first hop)
//   deactivate above  - hard cut, off by default
//   lower gain above  - soft cut, gain eases off with speed
// The two ceilings are either/or. Defaults come from a bhop_bfur run (285-977 u/s)
// so they don't change anything on a normal run.
bool  g_bOptMinOn = true;
int   g_OptMin = 250;            // activate above this
bool  g_bOptMaxOn = false;
int   g_OptMax = 1000;           // deactivate above this
bool  g_bOptEngaged = false;     // current state of the latch

// Never optimize under walking speed, velocity has no real direction there.
static const float OPT_FLOOR = 60.0f;

// Deadband so it doesn't flicker on/off when speed hovers around a threshold.
static const float OPT_HYST = 10.0f;

// Gain falloff at high speed. The gain window shrinks with speed (atan(30/speed)),
// so the same strength feels way harsher up top. Loses `strength`% per FALLOFF_SPAN
// u/s above the start speed. Doesn't touch the slider value itself.
bool  g_bOptFalloff = true;
int   g_OptFalloffAt = 800;      // speed the reduction starts at
int   g_OptFalloffStr = 30;      // percent lost per FALLOFF_SPAN u/s over that
float g_OptEffStrength = 0.0f;   // what the optimizer actually used (diagnostic)
float g_OptEffMin = 100.0f;      // strongest reduction since the last counter reset
float g_OptEffMinSpeed = 0.0f;   // and the speed it happened at
static const float FALLOFF_SPAN = 300.0f;

// Whichever ceiling is on, or 0. Hard cut wins if an old config has both on.
int OptCeiling() {
    if (g_bOptMaxOn)   return g_OptMax;
    if (g_bOptFalloff) return g_OptFalloffAt;
    return 0;
}

// Keeps the three speed settings consistent. Runs every frame and after config load.
void ResolveOptSpeedRules() {
    if (g_bOptMaxOn && g_bOptFalloff) g_bOptFalloff = false;

    const int ceil = OptCeiling();
    if (g_bOptMinOn && ceil > 0 && g_OptMin >= ceil) g_OptMin = ceil - 1;
}

// Auto sync: holds your sync between x-1 and x+1. Below that it makes a tick gain,
// above it it makes one coast, inside it does nothing.
bool g_bSyncLimit = false;

// AutoSync (perfect): presses A/D for you based on which way you turn.
// Runs before the optimizer so the optimizer can fix the angle after.
bool g_bSyncPerfect = false;
int  g_SyncTarget = 96;
float g_SyncLive = 0.0f;

// Ground detection for the air check. Everything is looked up at runtime and every
// read is guarded; if anything fails the autostrafe just stays off.
static void* g_pEntityList = nullptr;
static void* g_pBaseClient = nullptr;
static int   g_FlagsOffset = -1;
static int   g_VelOffset = -1;      // m_vecVelocity[0]; [1] and [2] follow it
static int   g_OriginOffset = -1;   // m_vecOrigin, for the wall trace
static int   g_InterpOffset = -1;   // m_ubInterpolationFrame: changes on every server teleport
static int   g_LaggedOffset = -1;   // m_flLaggedMovementValue: the timer's timescale
static bool  g_bGroundAvail = false;
static const char* g_GroundStatus = "not initialised";

// Recursively search a recv table for a prop, accumulating nested offsets.
static int FindPropOffset(RecvTable* table, const char* name, int depth = 0) {
    if (!table || depth > 8) return -1;

    for (int i = 0; i < table->m_nProps; i++) {
        RecvProp* prop = &table->m_pProps[i];
        if (!prop || !prop->m_pVarName) continue;

        if (strcmp(prop->m_pVarName, name) == 0) return prop->m_Offset;

        if (prop->m_pDataTable) {
            int sub = FindPropOffset(prop->m_pDataTable, name, depth + 1);
            if (sub >= 0) return prop->m_Offset + sub;
        }
    }
    return -1;
}

static void InitGroundDetection(void* baseClient, void* entityList) {
    g_pBaseClient = baseClient;
    g_pEntityList = entityList;

    if (!baseClient) { g_GroundStatus = "IBaseClientDLL missing"; return; }
    if (!entityList) { g_GroundStatus = "VClientEntityList003 missing"; return; }

    __try {
        // Index 8 = GetAllClasses.
        typedef ClientClass* (__thiscall* GetAllClassesFn)(void*);
        ClientClass* cc = (*(GetAllClassesFn**)baseClient)[8](baseClient);

        for (int guard = 0; cc && guard < 1024; cc = cc->m_pNext, guard++) {
            if (!cc->m_pNetworkName || !cc->m_pRecvTable) continue;
            if (strcmp(cc->m_pNetworkName, "CCSPlayer") != 0) continue;

            int off = FindPropOffset(cc->m_pRecvTable, "m_fFlags");
            int vel = FindPropOffset(cc->m_pRecvTable, "m_vecVelocity[0]");
            int org = FindPropOffset(cc->m_pRecvTable, "m_vecOrigin");
            int itp = FindPropOffset(cc->m_pRecvTable, "m_ubInterpolationFrame");
            int lag = FindPropOffset(cc->m_pRecvTable, "m_flLaggedMovementValue");

            // A player class is a few KB; anything outside that is a bad walk.
            if (off > 0 && off < 0x4000) {
                g_FlagsOffset = off;
                g_bGroundAvail = true;
                g_GroundStatus = "ok";
            } else {
                g_GroundStatus = "m_fFlags not found in CCSPlayer";
            }

            if (vel > 0 && vel < 0x4000) g_VelOffset = vel;
            if (org > 0 && org < 0x4000) g_OriginOffset = org;
            if (itp > 0 && itp < 0x4000) g_InterpOffset = itp;
            if (lag > 0 && lag < 0x4000) g_LaggedOffset = lag;
            return;
        }
        g_GroundStatus = "CCSPlayer class not found";
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_FlagsOffset = -1;
        g_bGroundAvail = false;
        g_GroundStatus = "faulted while reading recv tables";
    }
}

// Local player's entity index, or 0. Guarded.
static int LocalPlayerIndex() {
    if (!g_pEngineClient) return 0;
    __try {
        typedef int (__thiscall* GetLocalPlayerFn)(void*);
        return (*(GetLocalPlayerFn**)g_pEngineClient)[12](g_pEngineClient);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// Local player entity, or null. Guarded; callers must treat null as "unknown".
static void* LocalPlayerEntity() {
    if (!g_pEntityList || !g_pEngineClient) return nullptr;
    __try {
        typedef int (__thiscall* GetLocalPlayerFn)(void*);
        int idx = (*(GetLocalPlayerFn**)g_pEngineClient)[12](g_pEngineClient);
        if (idx < 1 || idx > 64) return nullptr;

        typedef void* (__thiscall* GetClientEntityFn)(void*, int);
        return (*(GetClientEntityFn**)g_pEntityList)[3](g_pEntityList, idx);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// Player's timescale from shavit (m_flLaggedMovementValue), 1 if unknown.
static std::atomic<float> g_LiveTimescale{ 1.0f };

static float LocalTimescale() {
    if (g_LaggedOffset < 0) return 1.0f;
    void* ent = LocalPlayerEntity();
    if (!ent) return 1.0f;
    __try {
        const float v = *(const float*)((uintptr_t)ent + g_LaggedOffset);
        return (isfinite(v) && v > 0.0f && v <= 10.0f) ? v : 1.0f;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_LaggedOffset = -1;
        return 1.0f;
    }
}

// Horizontal velocity for the optimizer, offset from the recv table.
static bool LocalPlayerVelocity(float& vx, float& vy) {
    if (!g_bGroundAvail || g_VelOffset < 0) return false;
    void* ent = LocalPlayerEntity();
    if (!ent) return false;

    __try {
        const float* v = (const float*)((uintptr_t)ent + g_VelOffset);
        if (!isfinite(v[0]) || !isfinite(v[1])) return false;
        // Nothing in this game legitimately moves at 20000 u/s; that is a bad read.
        if (fabsf(v[0]) > 20000.0f || fabsf(v[1]) > 20000.0f) return false;
        vx = v[0];
        vy = v[1];
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_VelOffset = -1;
        return false;
    }
}

// Only true when we're sure. Any fault turns detection off for good.
static bool LocalPlayerOnGround(bool& known) {
    known = false;
    if (!g_bGroundAvail || g_FlagsOffset < 0 || !g_pEntityList || !g_pEngineClient) return false;

    __try {
        typedef int (__thiscall* GetLocalPlayerFn)(void*);
        int idx = (*(GetLocalPlayerFn**)g_pEngineClient)[12](g_pEngineClient);
        if (idx < 1 || idx > 64) return false;

        typedef void* (__thiscall* GetClientEntityFn)(void*, int);
        void* ent = (*(GetClientEntityFn**)g_pEntityList)[3](g_pEntityList, idx);
        if (!ent) return false;

        int flags = *(int*)((uintptr_t)ent + g_FlagsOffset);

        // Flags are a small bitmask, garbage here means a bad offset or stale pointer.
        if (flags < 0 || flags > 0x00FFFFFF) {
            g_bGroundAvail = false;
            g_GroundStatus = "implausible flags -- detection disabled";
            return false;
        }

        known = true;
        return (flags & FL_ONGROUND) != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_bGroundAvail = false;
        g_GroundStatus = "faulted while reading player flags";
        return false;
    }
}

// IVEngineClient::ClientCmd_Unrestricted, unverified. Nothing in this build uses it.
constexpr int ENGINE_CLIENTCMD_UNRESTRICTED_IDX = 114; // <-- VERIFY for your build

// Segment boundaries / run starts from the server plugin (mmr_segments.smx, or mmr.smx).
// Without it they're guessed from server updates, which is usually right but not always.
bool g_bSegmentPlugin = true;
static bool SegmentRelay() { return g_bSegmentPlugin; }
static std::atomic<unsigned long long> g_RelayWaitSince{ 0 };   // start marker sent, no reply yet
static std::atomic<bool> g_StartNotRestarted{ false };   // answered, but the timer did not restart

// When the last take was stopped. Not used in this build.
static FILETIME g_LastTakeStop = {};

// Lines from mmr.sp / mmr_segments.sp: "<client> <kind> <afterCmd> <index> <flag>".
// See MovementRecorder::ServerSave.
static const char* MMR_EVENT_FILE = "cstrike/addons/sourcemod/data/mmr/events.txt";

// Start/end markers sent in the usercmd impulse. The plugin restarts the run right
// before the marked command and zeroes the impulse, so frame 0 is always the start zone.
// End marker goes on the first command after a take/replay stops.
// Must match mmr.sp and mmr_segments.sp.
static const unsigned char MMR_IMPULSE_REC = 237;
static const unsigned char MMR_IMPULSE_PLAY = 238;
static const unsigned char MMR_IMPULSE_END = 239;
enum { START_NONE = 0, START_REC = 1, START_PLAY = 2 };
static std::atomic<int> g_PendingStart{ START_NONE };
static std::atomic<unsigned long long> g_PendingStartAtMs{ 0 };
static std::atomic<int> g_LocalIndex{ 0 };   // set on the game thread, read by the poller

static void ArmRunStart(int which) {
    g_PendingStartAtMs.store(GetTickCount64() + 150);
    g_PendingStart.store(which);
}

// Reads new lines from the plugin's events file by byte offset, so each line is used
// once. Lines that were already there on inject are skipped. If the file got recreated
// or shrank, start over from 0. Opened shared so the plugin can keep writing to it.
static void PollServerEvents() {
    static long offset = -1;
    static unsigned long long fileId = 0;
    if (!SegmentRelay()) return;

    FILE* f = _fsopen(MMR_EVENT_FILE, "rb", _SH_DENYNO);
    if (!f) {
        // Only a missing file means "nothing yet", anything else retries next poll.
        if (GetFileAttributesA(MMR_EVENT_FILE) == INVALID_FILE_ATTRIBUTES) { offset = 0; fileId = 0; }
        return;
    }

    // File id, since a recreated file can grow past the old offset between polls.
    unsigned long long id = 0;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle((HANDLE)_get_osfhandle(_fileno(f)), &info))
        id = ((unsigned long long)info.nFileIndexHigh << 32) | info.nFileIndexLow;

    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    if (size < 0) { fclose(f); return; }
    if (offset < 0) offset = size;
    else if (id && fileId && id != fileId) offset = 0;
    if (size < offset) offset = 0;
    fileId = id;
    fseek(f, offset, SEEK_SET);

    const int me = g_LocalIndex.load();
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        const size_t n = strlen(line);
        if (n == 0 || line[n - 1] != '\n') break;   // half-written: next poll
        offset += (long)n;

        int client = 0, after = 0, index = 0, flag = 0;
        char kind[16] = {};
        if (sscanf_s(line, "%d %15s %d %d %d", &client, kind, (unsigned)sizeof(kind),
                     &after, &index, &flag) != 5) continue;
        if (client != me) continue;

        if      (!strcmp(kind, "save"))    g_Recorder.ServerSave(after, index, flag != 0);
        else if (!strcmp(kind, "tele"))    g_Recorder.ServerTeleport(after, index);
        else if (!strcmp(kind, "del"))     g_Recorder.ServerDelete(index, flag != 0);
        else if (!strcmp(kind, "restart")) g_Recorder.ServerRestart(after);
        // "<client> frz <firstCmd> <mask> <span>": commands the timescale froze
        else if (!strcmp(kind, "frz"))     g_Recorder.ServerFrozen(after, (unsigned int)index, flag);
        // "<client> finish <afterCmd> <track> 0": the timer finished the run
        else if (!strcmp(kind, "finish"))  g_Recorder.ServerFinish(after);

        // Either one answers a start marker. "start" with flag 1 means the run didn't restart.
        if (!strcmp(kind, "start") || !strcmp(kind, "restart")) g_RelayWaitSince.store(0);
        if (!strcmp(kind, "start") && flag) g_StartNotRestarted.store(true);
    }
    fclose(f);
}

// Relay thread, polls the events file. Faster while recording.
static std::atomic<bool> g_bEventRun{ false };
static HANDLE g_hEventThread = NULL;

static DWORD WINAPI EventThreadMain(LPVOID) {
    unsigned long long fastUntil = 0;
    while (g_bEventRun.load()) {
        PollServerEvents();
        // Keep polling fast for a second after a take so the last lines get read.
        const unsigned long long now = GetTickCount64();
        if (g_Recorder.IsRecording()) fastUntil = now + 1000;
        Sleep(now < fastUntil ? 30 : 200);
    }
    return 0;
}

static std::atomic<bool> g_PlayWaitStart{ false };   // client-only: waiting for the recorded start
static std::atomic<bool> g_ObsDisabled{ false };     // server updates unusable on this build

// Walk to start: asked for by a key, carried out in CreateMove; the camera turn at the
// end runs per rendered frame.
enum WalkPhase { WALK_OFF, WALK_RESTART, WALK_KEYS, WALK_ALIGN };
static std::atomic<int>  g_WalkPhase{ WALK_OFF };
static std::atomic<bool> g_WalkRequest{ false };
static std::atomic<bool> g_WalkCancel{ false };
static std::atomic<bool> g_WalkOnly{ false };       // walk + camera only, the run doesn't start
static std::atomic<bool> g_AlignDone{ false };
static char g_WalkResult[192] = "";                  // what the last walk did

// --- Hotkeys ---
int keyToggleMenu = VK_HOME;
int keyToggleHud = VK_INSERT;
int keyRecord = VK_F1;
int keyStopRecOrPlay = VK_F2;
int keySaveNewToLibrary = VK_F3;
int keyPlay = VK_F4;
int keyQuickSave = VK_F5;        // overwrite the active file (no new number)
int keyLoadSelected = VK_F9;

// Toggle the autostrafe assist without opening the menu. Also unbound by default.
int keyAutoStrafe = 0;

// Walk onto the run's start and turn the camera, without playing. Unbound by default.
int keyWalkOnly = 0;

bool g_bWaitingForKey = false;
int* g_pKeyToBind = nullptr;

std::vector<std::string> g_RunFiles;
int g_SelectedFileIdx = 0;
std::string g_SelectedRunPath;   // the selected run's file, so a re-sort cannot move the selection
std::string g_CurrentActiveFile = "";   // empty = nothing saved yet
char g_MapName[64] = "map";             // used to build "[map] [n] [tickrate].bin"

// --- Theme colors (HUD + toasts) ---
// Not const so themes can change them.
static ImVec4 COL_ACCENT = ImVec4(0.30f, 0.62f, 1.00f, 1.00f);
static ImVec4 COL_GOOD = ImVec4(0.40f, 0.85f, 0.50f, 1.00f);
static ImVec4 COL_WARN = ImVec4(1.00f, 0.70f, 0.25f, 1.00f);
static ImVec4 COL_BAD = ImVec4(0.95f, 0.42f, 0.42f, 1.00f);
static ImVec4 COL_MUTE = ImVec4(0.62f, 0.62f, 0.68f, 1.00f);

// Themes: six colors + a background, every widget color is derived from those.
struct Theme {
    const char* name;
    ImVec4 accent, good, warn, bad, mute;
    ImVec4 bg;        // window background
    float  bgTint;    // 0 = neutral grey panels, 1 = fully tinted toward bg
};

static const Theme g_Themes[] = {
    { "Midnight",  {0.30f,0.62f,1.00f,1}, {0.40f,0.85f,0.50f,1}, {1.00f,0.70f,0.25f,1},
                   {0.95f,0.42f,0.42f,1}, {0.62f,0.62f,0.68f,1}, {0.085f,0.090f,0.105f,0.97f}, 0.00f },
    { "Slate",     {0.45f,0.72f,0.95f,1}, {0.45f,0.82f,0.62f,1}, {0.95f,0.75f,0.40f,1},
                   {0.90f,0.48f,0.50f,1}, {0.60f,0.64f,0.70f,1}, {0.130f,0.145f,0.165f,0.97f}, 0.55f },
    { "Nord",      {0.53f,0.75f,0.82f,1}, {0.64f,0.75f,0.55f,1}, {0.92f,0.80f,0.55f,1},
                   {0.75f,0.38f,0.42f,1}, {0.60f,0.65f,0.72f,1}, {0.106f,0.126f,0.157f,0.97f}, 0.70f },
    { "Crimson",   {0.90f,0.30f,0.35f,1}, {0.55f,0.80f,0.45f,1}, {0.95f,0.65f,0.30f,1},
                   {1.00f,0.45f,0.40f,1}, {0.70f,0.60f,0.62f,1}, {0.120f,0.075f,0.085f,0.97f}, 0.75f },
    { "Forest",    {0.35f,0.80f,0.55f,1}, {0.50f,0.90f,0.55f,1}, {0.95f,0.78f,0.35f,1},
                   {0.92f,0.45f,0.45f,1}, {0.60f,0.68f,0.62f,1}, {0.070f,0.105f,0.085f,0.97f}, 0.75f },
    { "Amber",     {1.00f,0.68f,0.20f,1}, {0.55f,0.82f,0.45f,1}, {1.00f,0.80f,0.35f,1},
                   {0.95f,0.45f,0.35f,1}, {0.68f,0.64f,0.56f,1}, {0.110f,0.095f,0.070f,0.97f}, 0.70f },
    { "Violet",    {0.66f,0.48f,0.98f,1}, {0.50f,0.85f,0.62f,1}, {0.95f,0.72f,0.35f,1},
                   {0.95f,0.45f,0.55f,1}, {0.66f,0.62f,0.74f,1}, {0.098f,0.082f,0.130f,0.97f}, 0.72f },
    { "Mono",      {0.85f,0.85f,0.88f,1}, {0.75f,0.78f,0.75f,1}, {0.88f,0.85f,0.72f,1},
                   {0.85f,0.70f,0.70f,1}, {0.58f,0.58f,0.60f,1}, {0.095f,0.095f,0.100f,0.97f}, 0.30f },
};
static const int  g_ThemeCount = (int)(sizeof(g_Themes) / sizeof(g_Themes[0]));
static int        g_ThemeIdx = 0;
static float      g_ThemeOpacity = 0.97f;
static float      g_ThemeRounding = 6.0f;
static const ImVec4 COL_REC_BTN = ImVec4(0.44f, 0.16f, 0.16f, 1.00f);  // record = red
static const ImVec4 COL_PLAY_BTN = ImVec4(0.15f, 0.36f, 0.20f, 1.00f); // play   = green

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// --- Toast notifications ---
struct Toast { std::string text; ImVec4 color; double t0; double dur; };
std::vector<Toast> g_Toasts;
std::mutex g_ToastMtx;

void PushToast(const std::string& text, const ImVec4& color) {
    if (!g_bImGuiInit || g_bHudMuted) return;
    std::lock_guard<std::mutex> lk(g_ToastMtx);
    g_Toasts.push_back({ text, color, ImGui::GetTime(), 2.6 });
    if (g_Toasts.size() > 6) g_Toasts.erase(g_Toasts.begin());
}

void ClearToasts() {
    std::lock_guard<std::mutex> lk(g_ToastMtx);
    g_Toasts.clear();
}

// Small key readout: A / W / S / D plus jump, lit from the command we send.
void RenderKeys() {
    if (!g_bShowKeys || g_bHudMuted || !g_bImGuiInit) return;

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImGuiIO& io = ImGui::GetIO();

    const float box = 34.0f, gap = 4.0f;
    const float totalW = box * 3 + gap * 2;
    float ox = (io.DisplaySize.x - totalW) * 0.5f;
    float oy = io.DisplaySize.y - 150.0f;

    struct Key { const char* label; int bit; int col; int row; };
    const Key keys[] = {
        { "W", IN_FORWARD,   1, 0 },
        { "A", IN_MOVELEFT,  0, 1 },
        { "S", IN_BACK,      1, 1 },
        { "D", IN_MOVERIGHT, 2, 1 },
    };

    for (const Key& k : keys) {
        const bool down = (g_SentButtons & k.bit) != 0;
        ImVec2 p(ox + k.col * (box + gap), oy + k.row * (box + gap));
        ImVec2 q(p.x + box, p.y + box);

        dl->AddRectFilled(p, q, down ? IM_COL32(80, 170, 255, 220)
                                     : IM_COL32(25, 25, 30, 150), 4.0f);
        dl->AddRect(p, q, IM_COL32(0, 0, 0, 180), 4.0f);

        ImVec2 ts = ImGui::CalcTextSize(k.label);
        dl->AddText(ImVec2(p.x + (box - ts.x) * 0.5f, p.y + (box - ts.y) * 0.5f),
                    down ? IM_COL32(10, 10, 15, 255) : IM_COL32(190, 190, 200, 255), k.label);
    }

    // Jump bar under the cluster.
    {
        const bool down = (g_SentButtons & IN_JUMP) != 0;
        ImVec2 p(ox, oy + 2 * (box + gap));
        ImVec2 q(p.x + totalW, p.y + 14.0f);
        dl->AddRectFilled(p, q, down ? IM_COL32(80, 170, 255, 220)
                                     : IM_COL32(25, 25, 30, 150), 3.0f);
        dl->AddRect(p, q, IM_COL32(0, 0, 0, 180), 3.0f);
    }

    // The numbers behind the lights: sidemove is what shavit's sync test reads.
    char buf[96];
    sprintf_s(buf, "side %+.0f   fwd %+.0f%s", g_SentSide, g_SentFwd,
              g_SentPerfectSide > 0 ? "   [perfect: A]" :
              (g_SentPerfectSide < 0 ? "   [perfect: D]" : ""));
    ImVec2 ts = ImGui::CalcTextSize(buf);
    dl->AddText(ImVec2(ox + (totalW - ts.x) * 0.5f, oy + 2 * (box + gap) + 20.0f),
                IM_COL32(200, 200, 210, 230), buf);
}

void RenderToasts() {
    if (g_bHudMuted) return;
    std::lock_guard<std::mutex> lk(g_ToastMtx);
    if (g_Toasts.empty()) return;
    double now = ImGui::GetTime();
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    float y = 64.0f;
    for (size_t i = 0; i < g_Toasts.size(); ) {
        Toast& t = g_Toasts[i];
        double age = now - t.t0;
        if (age >= t.dur) { g_Toasts.erase(g_Toasts.begin() + i); continue; }
        float a = 1.0f;
        if (age < 0.15) a = (float)(age / 0.15);
        else if (age > t.dur - 0.4) a = (float)((t.dur - age) / 0.4);
        if (a < 0.0f) a = 0.0f; if (a > 1.0f) a = 1.0f;

        ImVec2 sz = ImGui::CalcTextSize(t.text.c_str());
        float padx = 14.0f, pady = 8.0f;
        float w = sz.x + padx * 2 + 6.0f, h = sz.y + pady * 2;
        float x = (io.DisplaySize.x - w) * 0.5f;
        int ia = (int)(a * 255);
        ImU32 bg = IM_COL32(18, 19, 24, (int)(0.92f * a * 255));
        ImU32 bar = IM_COL32((int)(t.color.x * 255), (int)(t.color.y * 255), (int)(t.color.z * 255), ia);
        ImU32 tx = IM_COL32(240, 240, 245, ia);
        dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), bg, 7.0f);
        dl->AddRectFilled(ImVec2(x, y), ImVec2(x + 4, y + h), bar, 7.0f, ImDrawFlags_RoundCornersLeft);
        dl->AddText(ImVec2(x + padx + 4, y + pady), tx, t.text.c_str());
        y += h + 8.0f;
        ++i;
    }
}

std::string FramesToTime(size_t frames) {
    int tr = g_Tickrate > 0 ? g_Tickrate : 100;
    double secs = (double)frames / tr;
    int m = (int)(secs / 60.0);
    double s = secs - m * 60.0;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d:%05.2f", m, s);
    return buf;
}

// --- Forward decls ---
void RefreshLibrary();
void ApplyModernStyle();

struct RunEntry;
extern std::vector<RunEntry> g_Runs;
std::string RunPath(const RunEntry& e);
static bool SaveRunAs(const std::string& wanted, std::string* savedAs);
static std::string AutoRunName();
static void WriteRunMeta(const std::string& full, const std::string& name);
static std::string RunNameOf(const std::string& full);
std::string SanitizeForFile(std::string s);

// Run name without folder/extension, so the username never shows up on screen.
static std::string RunLabel(const std::string& full) {
    const size_t slash = full.find_last_of("\\/");
    const std::string file = (slash == std::string::npos) ? full : full.substr(slash + 1);
    const size_t dot = file.rfind('.');
    return (dot == std::string::npos) ? file : file.substr(0, dot);
}

// --- Actions (hotkeys + buttons, game thread) ---
// Force view angles during playback so the camera follows the recording.
// Done per rendered frame in EndScene, see ApplyPlaybackCamera().
bool g_bForceViewAngles = true;

// When the last recorded frame was applied and how long a command takes (measured).
static double g_LastCmdApplySec = 0.0;
static double g_CmdIntervalSec = 1.0 / 66.0;

static double NowSeconds() {
    static LARGE_INTEGER freq = {};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / double(freq.QuadPart);
}

// Shortest-path angle lerp: yaw wraps, so a naive lerp spins the long way round.
static float LerpAngle(float a, float b, float t) {
    float d = b - a;
    while (d > 180.0f)  d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    return a + d * t;
}
static float AngleDiff(float a, float b) { return LerpAngle(a, b, 1.0f) - a; }

// Replay camera, once per rendered frame. Recorded angles are per tick, so we
// interpolate between frames, otherwise it looks like 66hz on a high refresh monitor.

static void ApplyPlaybackCamera() {
    if (!g_bForceViewAngles || !g_pEngineClient) return;
    if (!g_Recorder.IsPlaying()) return;

    QAngle cur{}, next{};
    if (!g_Recorder.GetPlaybackViewAngles(cur, next)) return;

    float alpha = 0.0f;
    if (g_CmdIntervalSec > 0.0) {
        alpha = static_cast<float>((NowSeconds() - g_LastCmdApplySec) / g_CmdIntervalSec);
        if (alpha < 0.0f) alpha = 0.0f;
        if (alpha > 1.0f) alpha = 1.0f;   // next command is late; hold, do not overshoot
    }

    QAngle out{};
    out.x = LerpAngle(cur.x, next.x, alpha);
    out.y = LerpAngle(cur.y, next.y, alpha);
    out.z = cur.z;

    typedef void(__thiscall* SetViewAnglesFn)(void*, QAngle&);
    (*(SetViewAnglesFn**)g_pEngineClient)[20](g_pEngineClient, out);
}

void DoStartRecording() {
    // Timescale is handled by the plugin per command (see ServerFrozen).
    g_Recorder.SetMode(static_cast<RecordMode>(g_ModeIdx));
    strncpy_s(g_RouteMap, g_MapName, _TRUNCATE);

    if (SegmentRelay()) {
        // Starts on a marked command, right after a restart.
        ArmRunStart(START_REC);
        PushToast("Recording -- from the start", COL_BAD);
        return;
    }

    g_Recorder.StartRecording();
    g_CurrentActiveFile.clear();   // a new take is not the run that was active
    PushToast("Recording started", COL_BAD);
}

void DoStop();

void DoStartPlayback() {
    // Play during a take stops it first, same as Stop.
    if (g_bTakeEndsAtFinish && g_Recorder.IsRecording()) DoStop();

    // Walk to start: Play walks you onto the start, and the run begins there. Play
    // again on the way calls the walk off. Only without the plugin: with it, the
    // restart already puts you exactly on the start.
    if (g_WalkPhase.load() != WALK_OFF || g_WalkRequest.load()) {
        g_WalkRequest.store(false);
        g_WalkCancel.store(true);
        return;
    }
    if (g_bWalkToStart && !SegmentRelay() && g_Recorder.GetStatus().activeFrames > 0) {
        RunStart rs{};
        if (g_Recorder.GetRunStart(rs) && rs.ground) {
            if (g_Recorder.IsPlaying()) DoStop();
            g_WalkOnly.store(false);
            g_WalkRequest.store(true);
            return;
        }
    }

    // With the plugin: starts on a marked command, from a restart.
    if (SegmentRelay()) {
        if (g_Recorder.GetStatus().activeFrames == 0) { PushToast("Nothing to play", COL_WARN); return; }
        g_LastCmdApplySec = NowSeconds();
        ArmRunStart(START_PLAY);
        PushToast("Playing -- from the start", COL_GOOD);
        return;
    }

    // Without the plugin: if the recording started standing still, wait until the player
    // is standing there again (!r) and start on that command.
    if (g_Recorder.GetStatus().activeFrames == 0) { PushToast("Nothing to play", COL_WARN); return; }
    if (g_LiveTimescale.load() < 0.999f)
        PushToast("Your timescale is below 1x -- set it back to 1, nothing else will without the plugin", COL_WARN);
    ReplayState start{};
    bool startGround = false, startStill = false;
    if (g_Recorder.GetRecordStart(start, startGround, startStill) && startStill) {
        g_PlayWaitStart.store(true);
        PushToast("Armed -- !r to the start; playback begins once you're standing there", COL_ACCENT);
        return;
    }

    g_LastCmdApplySec = NowSeconds();
    g_Recorder.StartPlayback();
    if (g_Recorder.IsPlaying()) PushToast("Playing -- start position unknown, it may not line up", COL_WARN);
    else PushToast("Nothing to play", COL_WARN);
}

// Walk onto the start and turn the camera, then stop there. Again on the way calls it off.
void DoWalkOnly() {
    if (g_WalkPhase.load() != WALK_OFF || g_WalkRequest.load()) {
        g_WalkRequest.store(false);
        g_WalkCancel.store(true);
        return;
    }
    if (g_Recorder.IsRecording()) { PushToast("Stop the recording first", COL_WARN); return; }
    if (g_Recorder.GetStatus().activeFrames == 0) { PushToast("Load or record a run first", COL_WARN); return; }
    if (g_Recorder.IsPlaying()) DoStop();
    g_WalkOnly.store(true);
    g_WalkRequest.store(true);
}

void DoStop() {
    // Stop during a walk to the start only ends the walk.
    if (g_WalkPhase.load() != WALK_OFF) { g_WalkCancel.store(true); return; }
    // A Record or Play pressed in the last 150 ms is still armed; Stop cancels it too.
    const bool armed = g_PendingStart.exchange(START_NONE) != START_NONE;
    if (g_PlayWaitStart.exchange(false)) { PushToast("Replay cancelled", COL_MUTE); return; }
    if (g_Recorder.IsPlaying()) {
        g_Recorder.StopPlayback();
        PushToast("Stopped playback", COL_MUTE);
    }
    else if (g_Recorder.IsRecording()) {
        // persist the server's authoritative copy (v6: includes per-tick state)
        g_Recorder.StopRecording();
        GetSystemTimeAsFileTime(&g_LastTakeStop);
        // Never saved here. A take only gets saved with F3/Library or F5/Overwrite.
        PushToast("Recorded -- F3 saves it as a new run", COL_WARN);
    }
    else if (armed) {
        PushToast("Cancelled", COL_MUTE);
    }
}

// F3: always a NEW run, named "[map] n" with the first free n.
void DoSaveNew() {
    std::string saved;
    if (SaveRunAs(AutoRunName(), &saved)) PushToast("Saved as \"" + saved + "\"", COL_GOOD);
    else PushToast("Nothing to save", COL_WARN);
}

void DoQuickSave() {
    // Overwrite the active file in place: the one run that was saved or loaded last.
    if (g_CurrentActiveFile.empty()) { PushToast("Nothing to overwrite -- F3 saves it as a new run", COL_WARN); return; }
    if (g_Recorder.SaveToFile(g_CurrentActiveFile)) {
        // Same name; the facts are the new take's (the sidecar kept the old length and date).
        WriteRunMeta(g_CurrentActiveFile, RunNameOf(g_CurrentActiveFile));
        RefreshLibrary();
        PushToast("Quick-saved", COL_GOOD);
    }
    else PushToast("Nothing to save", COL_WARN);
}

static std::string RunMapOf(int idx);

void DoLoadSelected() {
    if (g_SelectedFileIdx < 0 || g_SelectedFileIdx >= (int)g_Runs.size()) { PushToast("No run selected", COL_WARN); return; }

    // Only a load that worked makes the file active.
    const std::string path = RunPath(g_Runs[g_SelectedFileIdx]);
    if (g_Recorder.LoadFromFile(path)) {
        g_CurrentActiveFile = path;
        g_ModeIdx = g_Recorder.GetMode();
        strncpy_s(g_RouteMap, RunMapOf(g_SelectedFileIdx).c_str(), _TRUNCATE);
        PushToast("Loaded " + RunLabel(path), COL_GOOD);
    }
    else PushToast("Load failed (old / incompatible file)", COL_BAD);
}

// No checkpoint hotkeys. They'd clash with shavit's 1-4 keys. Boundaries come from
// the plugin, or from server updates without it.
static void DrawSegmentStatus() {
    ImGui::TextWrapped("Use your timer's checkpoint menu as normal -- segment boundaries "
                       "are picked up automatically.");
    ImGui::Checkbox("Server has mmr_segments.smx", &g_bSegmentPlugin);
    if (g_bSegmentPlugin) return;
    if (g_ObsDisabled.load()) { ImGui::TextColored(COL_BAD, "Detection unavailable on this build."); return; }
    const DetectStats d = g_Recorder.GetDetectStats();
    if (d.teleports == 0) return;
    ImGui::TextDisabled("Teleports %zu   joined %zu   uncertain %zu   not a checkpoint %zu",
                        d.teleports, d.joined, d.ambiguous, d.unmatched);
}

void HandleHotkey(int vk) {
    if (vk == keyRecord) DoStartRecording();
    else if (vk == keyPlay) DoStartPlayback();
    else if (keyWalkOnly != 0 && vk == keyWalkOnly) DoWalkOnly();
    else if (vk == keyStopRecOrPlay) DoStop();
    else if (vk == keySaveNewToLibrary) DoSaveNew();
    else if (vk == keyQuickSave) DoQuickSave();
    else if (vk == keyLoadSelected) DoLoadSelected();
    // Guarded on != 0 so the unbound default cannot match a real key.
    else if (keyAutoStrafe != 0 && vk == keyAutoStrafe) {
        if (!g_bGroundAvail) PushToast("Autostrafe unavailable (no ground detection)", COL_WARN);
        else { g_bAutoStrafe = !g_bAutoStrafe; PushToast(g_bAutoStrafe ? "Autostrafe ON" : "Autostrafe off", g_bAutoStrafe ? COL_ACCENT : COL_MUTE); }
    }
}

// --- UI helpers ---
std::string GetKeyName(int vk) {
    if (vk == 0) return "NONE";
    char name[128];
    UINT scanCode = MapVirtualKey(vk, MAPVK_VK_TO_VSC);
    switch (vk) {
    case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN:
    case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME:
    case VK_INSERT: case VK_DELETE: case VK_DIVIDE: case VK_NUMLOCK:
        scanCode |= 0x100; break;
    }
    if (GetKeyNameTextA(scanCode << 16, name, sizeof(name)) == 0) {
        return "KEY_" + std::to_string(vk);
    }
    return std::string(name);
}

void DrawBindButton(const char* label, int* keyVar) {
    ImGui::Text("%s", label);
    ImGui::SameLine(ImGui::GetWindowWidth() - 170);
    std::string btnText = (g_bWaitingForKey && g_pKeyToBind == keyVar) ? "[ PRESS KEY ]" : "[ " + GetKeyName(*keyVar) + " ]";
    ImGui::PushID(keyVar);
    if (ImGui::Button(btnText.c_str(), ImVec2(140, 0))) {
        g_bWaitingForKey = true;
        g_pKeyToBind = keyVar;
    }
    ImGui::PopID();
}

// A small filled rounded badge with centered text, used for the HUD status pill.
void Badge(const char* text, ImU32 bg) {
    ImVec2 sz = ImGui::CalcTextSize(text);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float padx = 9.0f, pady = 3.0f;
    ImVec2 box(sz.x + padx * 2, sz.y + pady * 2);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + box.x, p.y + box.y), bg, 5.0f);
    dl->AddText(ImVec2(p.x + padx, p.y + pady), IM_COL32(255, 255, 255, 255), text);
    ImGui::Dummy(box);
}

// Filled action button tinted by a base color (auto hover/active shades).
bool AccentButton(const char* label, ImVec2 size, ImVec4 base) {
    auto scale = [](ImVec4 c, float k) { return ImVec4(c.x * k, c.y * k, c.z * k, 1.0f); };
    ImGui::PushStyleColor(ImGuiCol_Button, base);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, scale(base, 1.35f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, scale(base, 1.6f));
    bool r = ImGui::Button(label, size);
    ImGui::PopStyleColor(3);
    return r;
}

// Section heading: a subtle uppercase label with a thin rule under it.
void Section(const char* title) {
    ImGui::Spacing();
    ImGui::TextColored(COL_ACCENT, "%s", title);
    ImGui::Separator();
    ImGui::Spacing();
}

// Slider + input box on the same int, clamped after both. Returns true when it changed.
bool SliderWithInput(const char* label, int* v, int lo, int hi) {
    const float boxW = 76.0f;
    const float gap = ImGui::GetStyle().ItemInnerSpacing.x;

    // Anything after "##" is there to make the ID unique, not to be read.
    const char* visEnd = strstr(label, "##");
    if (!visEnd) visEnd = label + strlen(label);

    ImGui::PushID(label);

    float sliderW = ImGui::GetContentRegionAvail().x
        - boxW - gap - ImGui::CalcTextSize(label, visEnd).x - gap * 2.0f;
    if (sliderW < 80.0f) sliderW = 80.0f;

    ImGui::SetNextItemWidth(sliderW);
    bool changed = ImGui::SliderInt("##slider", v, lo, hi);

    ImGui::SameLine(0.0f, gap);
    ImGui::SetNextItemWidth(boxW);
    if (ImGui::InputInt("##input", v, 0, 0)) changed = true;

    ImGui::SameLine(0.0f, gap);
    ImGui::TextUnformatted(label, visEnd);
    ImGui::PopID();

    if (*v < lo) { *v = lo; changed = true; }
    if (*v > hi) { *v = hi; changed = true; }
    return changed;
}

// --- Storage ---
// In %LOCALAPPDATA%\MMR1 so a Steam verify/update can't wipe runs and configs.
static std::string g_StoreRoot, g_LibDir, g_CfgDir;

static void EnsureDir(const std::string& d) { CreateDirectoryA(d.c_str(), nullptr); }

// Shown in the UI instead of the real path, which has the Windows username in it.
static std::string g_StoreLabel = "%LOCALAPPDATA%\\MMR1";

static void InitStorage() {
    char base[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, base)))
        g_StoreRoot = std::string(base) + "\\MMR1";
    else
        g_StoreRoot = "MMR1";                      // last resort: beside the exe

    g_LibDir = g_StoreRoot + "\\library";
    g_CfgDir = g_StoreRoot + "\\configs";
    EnsureDir(g_StoreRoot); EnsureDir(g_LibDir); EnsureDir(g_CfgDir);
}

// --- Map name and tickrate ---
static bool  g_MapAuto = true;
static bool  g_TickAuto = true;
static float g_MeasuredTick = 0.0f;

// Tickrate from tick_count, works on whatever the server runs.
static void MeasureTickrate(int tickCount) {
    static int    baseTick = 0;
    static double baseTime = 0.0;
    static bool   have = false;

    const double now = NowSeconds();
    if (!have || tickCount < baseTick) { baseTick = tickCount; baseTime = now; have = true; return; }

    const double dt = now - baseTime;
    if (dt < 1.0) return;

    const double rate = (tickCount - baseTick) / dt;
    baseTick = tickCount; baseTime = now;

    if (rate < 10.0 || rate > 1000.0) return;
    g_MeasuredTick = (float)rate;

    if (!g_TickAuto) return;

    // Snap to a standard rate when close; a measured 99.4 is a 100-tick server.
    static const int common[] = { 64, 66, 100, 102, 128 };
    int best = (int)(rate + 0.5);
    for (int c : common) if (fabs(rate - c) < 2.5) { best = c; break; }
    g_Tickrate = best;
}

// Map name from IVEngineClient. The index isn't known for this build so we try a few
// and only accept something that looks like "maps/<name>.bsp".
static int  g_LevelNameIdx = -1;
static bool g_LevelProbed = false;

static const char* CallLevelName(int idx) {
    __try {
        typedef const char* (__thiscall* Fn)(void*);
        const char* r = (*(Fn**)g_pEngineClient)[idx](g_pEngineClient);
        if (!r) return nullptr;
        for (int i = 0; i < 128; i++) {           // must be a short printable string
            char ch = r[i];
            if (ch == '\0') return (i > 4) ? r : nullptr;
            if (ch < 32 || (unsigned char)ch > 126) return nullptr;
        }
        return nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

static bool LooksLikeLevel(const char* s) {
    if (!s) return false;
    const char* dot = strrchr(s, '.');
    return (strstr(s, "maps") != nullptr) && dot && _stricmp(dot, ".bsp") == 0;
}

static void UpdateMapName() {
    if (!g_pEngineClient || !g_MapAuto) return;

    if (!g_LevelProbed) {
        g_LevelProbed = true;
        for (int i = 50; i <= 56; i++) {
            const char* r = CallLevelName(i);
            if (LooksLikeLevel(r)) { g_LevelNameIdx = i; break; }
        }
    }
    if (g_LevelNameIdx < 0) return;

    const char* lv = CallLevelName(g_LevelNameIdx);
    if (!LooksLikeLevel(lv)) return;

    // "maps/bhop_flat.bsp" -> "bhop_flat"
    const char* slash = strrchr(lv, '/');
    const char* back = strrchr(lv, '\\');
    if (back > slash) slash = back;
    std::string name = slash ? slash + 1 : lv;
    size_t dot = name.rfind('.');
    if (dot != std::string::npos) name = name.substr(0, dot);

    if (!name.empty() && name != g_MapName) {
        strncpy_s(g_MapName, name.c_str(), _TRUNCATE);
    }
}

// --- Config profiles ---
// One table for save, load and defaults.
enum CfgType { CFG_BOOL, CFG_INT, CFG_FLOAT };
struct CfgEntry { const char* key; CfgType type; void* ptr; };

static CfgEntry g_Cfg[] = {
    { "theme",            CFG_INT,   &g_ThemeIdx },
    { "theme_opacity",    CFG_FLOAT, &g_ThemeOpacity },
    { "start_marker",     CFG_BOOL,  &g_bStartMarker },
    { "start_col_r",      CFG_FLOAT, &g_StartColor.x },
    { "start_col_g",      CFG_FLOAT, &g_StartColor.y },
    { "start_col_b",      CFG_FLOAT, &g_StartColor.z },
    { "start_col_a",      CFG_FLOAT, &g_StartColor.w },
    { "trail",            CFG_BOOL,  &g_bRouteTrail },
    { "trail_style",      CFG_INT,   &g_TrailStyle },
    { "trail_col_r",      CFG_FLOAT, &g_TrailColor.x },
    { "trail_col_g",      CFG_FLOAT, &g_TrailColor.y },
    { "trail_col_b",      CFG_FLOAT, &g_TrailColor.z },
    { "trail_col_a",      CFG_FLOAT, &g_TrailColor.w },
    { "trail_width",      CFG_FLOAT, &g_TrailWidth },
    { "trail_spacing",    CFG_INT,   &g_TrailSpacing },
    { "trail_range",      CFG_INT,   &g_TrailRange },
    { "land_boxes",       CFG_BOOL,  &g_bLandBoxes },
    { "land_size",        CFG_INT,   &g_LandSize },
    { "land_col_r",       CFG_FLOAT, &g_LandColor.x },
    { "land_col_g",       CFG_FLOAT, &g_LandColor.y },
    { "land_col_b",       CFG_FLOAT, &g_LandColor.z },
    { "land_col_a",       CFG_FLOAT, &g_LandColor.w },
    { "theme_rounding",   CFG_FLOAT, &g_ThemeRounding },

    { "hud_show",         CFG_BOOL,  &g_bShowHud },
    { "hud_muted",        CFG_BOOL,  &g_bHudMuted },
    { "hud_keys",         CFG_BOOL,  &g_bShowKeys },
    { "force_view",       CFG_BOOL,  &g_bForceViewAngles },
    { "segment_plugin",   CFG_BOOL,  &g_bSegmentPlugin },

    { "nulls",            CFG_BOOL,  &g_bNullBinds },
    { "optimizer",        CFG_BOOL,  &g_bAutoStrafe },
    { "opt_strength",     CFG_INT,   &g_StrafeStrength },
    { "opt_min_on",       CFG_BOOL,  &g_bOptMinOn },
    { "opt_min",          CFG_INT,   &g_OptMin },
    { "opt_max_on",       CFG_BOOL,  &g_bOptMaxOn },
    { "opt_max",          CFG_INT,   &g_OptMax },
    { "opt_falloff",      CFG_BOOL,  &g_bOptFalloff },
    { "opt_falloff_at",   CFG_INT,   &g_OptFalloffAt },
    { "opt_falloff_str",  CFG_INT,   &g_OptFalloffStr },

    { "sync_band",        CFG_BOOL,  &g_bSyncLimit },
    { "sync_target",      CFG_INT,   &g_SyncTarget },
    { "sync_perfect",     CFG_BOOL,  &g_bSyncPerfect },

    { "mode",             CFG_INT,   &g_ModeIdx },
    { "tickrate",         CFG_INT,   &g_Tickrate },
    { "tick_auto",        CFG_BOOL,  &g_TickAuto },
    { "map_auto",         CFG_BOOL,  &g_MapAuto },

    { "key_menu",         CFG_INT,   &keyToggleMenu },
    { "key_hud",          CFG_INT,   &keyToggleHud },
    { "key_record",       CFG_INT,   &keyRecord },
    { "key_stop",         CFG_INT,   &keyStopRecOrPlay },
    { "key_savenew",      CFG_INT,   &keySaveNewToLibrary },
    { "key_play",         CFG_INT,   &keyPlay },
    { "key_quicksave",    CFG_INT,   &keyQuickSave },
    { "key_load",         CFG_INT,   &keyLoadSelected },
    { "key_autostrafe",   CFG_INT,   &keyAutoStrafe },
    { "key_walkonly",     CFG_INT,   &keyWalkOnly },
    { "walk_start",       CFG_BOOL,  &g_bWalkToStart },
    { "walk_shavit",      CFG_BOOL,  &g_bWalkUseShavit },
    { "walk_radius",      CFG_INT,   &g_WalkRadius },
    { "align_cam",        CFG_BOOL,  &g_bAlignCam },
    { "align_time",       CFG_FLOAT, &g_AlignTime },
    { "align_style",      CFG_INT,   &g_AlignStyle },
};
static const int g_CfgCount = (int)(sizeof(g_Cfg) / sizeof(g_Cfg[0]));

static std::vector<std::string> g_CfgFiles;
static int  g_CfgSel = 0;
static char g_CfgName[64] = "";

static void RefreshConfigs() {
    g_CfgFiles.clear();
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((g_CfgDir + "\\*.cfg").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::string n = fd.cFileName;
            size_t dot = n.rfind('.');
            if (dot != std::string::npos) n = n.substr(0, dot);
            g_CfgFiles.push_back(n);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    std::sort(g_CfgFiles.begin(), g_CfgFiles.end());
    if (g_CfgSel >= (int)g_CfgFiles.size()) g_CfgSel = 0;
}

static bool SaveConfig(const std::string& name) {
    if (name.empty()) return false;
    FILE* f = nullptr;
    // Sanitized like a run name: a "..\" in the profile name would write outside configs.
    if (fopen_s(&f, (g_CfgDir + "\\" + SanitizeForFile(name) + ".cfg").c_str(), "w") != 0 || !f) return false;

    for (int i = 0; i < g_CfgCount; i++) {
        const CfgEntry& e = g_Cfg[i];
        switch (e.type) {
        case CFG_BOOL:  fprintf(f, "%s=%d\n", e.key, *(bool*)e.ptr ? 1 : 0); break;
        case CFG_INT:   fprintf(f, "%s=%d\n", e.key, *(int*)e.ptr); break;
        case CFG_FLOAT: fprintf(f, "%s=%.4f\n", e.key, *(float*)e.ptr); break;
        }
    }
    fclose(f);
    return true;
}

static bool LoadConfig(const std::string& name) {
    FILE* f = nullptr;
    if (fopen_s(&f, (g_CfgDir + "\\" + name + ".cfg").c_str(), "r") != 0 || !f) return false;

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char* key = line;
        const char* val = eq + 1;

        for (int i = 0; i < g_CfgCount; i++) {
            if (strcmp(g_Cfg[i].key, key) != 0) continue;
            switch (g_Cfg[i].type) {
            case CFG_BOOL:  *(bool*)g_Cfg[i].ptr = (atoi(val) != 0); break;
            case CFG_INT:   *(int*)g_Cfg[i].ptr = atoi(val); break;
            case CFG_FLOAT: *(float*)g_Cfg[i].ptr = (float)atof(val); break;
            }
            break;
        }
    }
    fclose(f);
    ApplyModernStyle();        // theme values may have changed
    ResolveOptSpeedRules();    // a hand-edited or older profile may contradict itself
    if (g_ModeIdx < MODE_NORMAL || g_ModeIdx > MODE_TAS) g_ModeIdx = MODE_NORMAL;   // indexes g_ModeNames
    if (g_TrailStyle < 0 || g_TrailStyle > 2) g_TrailStyle = 0;
    if (g_AlignStyle < 0 || g_AlignStyle > 2) g_AlignStyle = 0;
    if (g_WalkRadius < 16 || g_WalkRadius > 2000) g_WalkRadius = 300;
    if (g_LandSize < 4 || g_LandSize > 128) g_LandSize = 32;
    return true;
}

// --- Library ---
// Each run has a .meta file next to it with map, tickrate, length and date.
struct RunEntry {
    std::string file;      // "name.bin", relative to the library dir
    std::string name;
    std::string map;
    int    tickrate = 0;
    int    frames = 0;
    double seconds = 0.0;
    std::string date;
    bool   legacy = false; // found in the old game-folder location
};

std::vector<RunEntry> g_Runs;
static bool g_LibFilterMap = false;

static std::string MetaPathFor(const std::string& binPath) {
    size_t dot = binPath.rfind('.');
    return (dot == std::string::npos ? binPath : binPath.substr(0, dot)) + ".meta";
}

static void WriteMeta(const std::string& binPath, const RunEntry& e) {
    FILE* f = nullptr;
    if (fopen_s(&f, MetaPathFor(binPath).c_str(), "w") != 0 || !f) return;
    fprintf(f, "name=%s\nmap=%s\ntickrate=%d\nframes=%d\nseconds=%.3f\ndate=%s\n",
            e.name.c_str(), e.map.c_str(), e.tickrate, e.frames, e.seconds, e.date.c_str());
    fclose(f);
}

static void ReadMeta(const std::string& binPath, RunEntry& e) {
    FILE* f = nullptr;
    if (fopen_s(&f, MetaPathFor(binPath).c_str(), "r") != 0 || !f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '='); if (!eq) continue;
        *eq = '\0';
        std::string k = line, v = eq + 1;
        while (!v.empty() && (v.back() == '\n' || v.back() == '\r')) v.pop_back();
        if (k == "name") e.name = v;
        else if (k == "map") e.map = v;
        else if (k == "tickrate") e.tickrate = atoi(v.c_str());
        else if (k == "frames") e.frames = atoi(v.c_str());
        else if (k == "seconds") e.seconds = atof(v.c_str());
        else if (k == "date") e.date = v;
    }
    fclose(f);
}

static std::string NowStamp() {
    SYSTEMTIME t; GetLocalTime(&t);
    char buf[32];
    sprintf_s(buf, "%04d-%02d-%02d %02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    return buf;
}

static std::string RunMapOf(int idx) {
    return (idx >= 0 && idx < (int)g_Runs.size()) ? g_Runs[idx].map : std::string();
}

static void ScanRuns(const std::string& dir, bool legacy) {
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir + "\\*.bin").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        RunEntry e;
        e.file = fd.cFileName;
        e.legacy = legacy;
        std::string full = dir + "\\" + e.file;

        size_t dot = e.file.rfind('.');
        e.name = (dot == std::string::npos) ? e.file : e.file.substr(0, dot);
        ReadMeta(full, e);

        if (e.date.empty()) {
            SYSTEMTIME st;
            if (FileTimeToSystemTime(&fd.ftLastWriteTime, &st)) {
                char buf[32];
                sprintf_s(buf, "%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
                e.date = buf;
            }
        }
        g_Runs.push_back(e);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

std::string RunPath(const RunEntry& e) {
    return e.legacy ? e.file : (g_LibDir + "\\" + e.file);
}

void RefreshLibrary() {
    g_Runs.clear();
    ScanRuns(g_LibDir, false);
    ScanRuns(".", true);            // anything saved before the move is still listed

    std::sort(g_Runs.begin(), g_Runs.end(), [](const RunEntry& a, const RunEntry& b) {
        return a.date > b.date;     // newest first
    });

    g_RunFiles.clear();
    for (const auto& r : g_Runs) g_RunFiles.push_back(r.file);

    // Refresh re-sorts the list, so follow the selected file instead of the row number.
    int sel = 0;
    for (int i = 0; i < (int)g_Runs.size(); ++i)
        if (RunPath(g_Runs[i]) == g_SelectedRunPath) { sel = i; break; }
    g_SelectedFileIdx = sel;
}

std::string SanitizeForFile(std::string s);

static bool RunFileExists(const std::string& file) {
    return GetFileAttributesA((g_LibDir + "\\" + file).c_str()) != INVALID_FILE_ATTRIBUTES;
}

// "name", or "name 2", "name 3"..., whichever is free.
static std::string FreeRunName(const std::string& name) {
    std::string pick = name;
    for (int n = 2; RunFileExists(SanitizeForFile(pick) + ".bin") && n < 10000; ++n)
        pick = name + " " + std::to_string(n);
    return pick;
}

// F3's name: "[map] 1", "[map] 2"... the first free one.
static std::string AutoRunName() {
    const std::string base = g_MapName[0] ? g_MapName : "run";
    std::string pick;
    for (int n = 1; n < 10000; ++n) {
        pick = base + " " + std::to_string(n);
        if (!RunFileExists(SanitizeForFile(pick) + ".bin")) break;
    }
    return pick;
}

// A run's display name: its sidecar's, else the file name.
static std::string RunNameOf(const std::string& full) {
    RunEntry e;
    const size_t slash = full.find_last_of('\\');
    const std::string file = (slash == std::string::npos) ? full : full.substr(slash + 1);
    const size_t dot = file.rfind('.');
    e.name = (dot == std::string::npos) ? file : file.substr(0, dot);
    ReadMeta(full, e);
    return e.name;
}

// Meta for a run just written. Length = what a replay plays (frozen ticks excluded).
static void WriteRunMeta(const std::string& full, const std::string& name) {
    RunEntry e;
    size_t slash = full.find_last_of('\\');
    e.file = (slash == std::string::npos) ? full : full.substr(slash + 1);
    e.name = name;
    e.map = g_MapName;
    e.tickrate = g_Tickrate > 0 ? g_Tickrate : 100;
    e.frames = (int)g_Recorder.GetStatus().activeFrames;
    e.seconds = e.tickrate ? (double)e.frames / e.tickrate : 0.0;
    e.date = NowStamp();
    WriteMeta(full, e);
}

// Strip characters Windows won't allow in a filename.
std::string SanitizeForFile(std::string s) {
    for (char& ch : s) {
        if (ch == '\\' || ch == '/' || ch == ':' || ch == '*' || ch == '?' ||
            ch == '"' || ch == '<' || ch == '>' || ch == '|') ch = '_';
    }
    // trim trailing spaces/dots (illegal at end of a Windows name)
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();
    if (s.empty()) s = "map";
    return s;
}

// The Library tab's name field.
static char g_SaveName[64] = "";

// Always saves as a NEW run. Taken names get a number. Overwrite is a separate thing.
static bool SaveRunAs(const std::string& wanted, std::string* savedAs) {
    if (wanted.empty()) return false;

    const std::string name = FreeRunName(wanted);
    std::string full = g_LibDir + "\\" + SanitizeForFile(name) + ".bin";
    if (!g_Recorder.SaveToFile(full)) return false;
    WriteRunMeta(full, name);

    g_CurrentActiveFile = full;
    g_SelectedRunPath = full;
    RefreshLibrary();
    if (savedAs) *savedAs = name;
    return true;
}

static ImVec4 Mix(const ImVec4& a, const ImVec4& b, float t) {
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}
static ImVec4 Shade(const ImVec4& c, float k, float alpha = 1.0f) {
    return ImVec4(c.x * k, c.y * k, c.z * k, alpha);
}

void ApplyModernStyle() {
    ImGuiStyle& s = ImGui::GetStyle();
    const float r = g_ThemeRounding;
    s.WindowRounding = r + 2.0f;
    s.ChildRounding = r;
    s.FrameRounding = r;
    s.PopupRounding = r;
    s.ScrollbarRounding = r + 2.0f;
    s.GrabRounding = r;
    s.TabRounding = r;
    s.WindowBorderSize = 1.0f;
    s.FrameBorderSize = 0.0f;
    s.PopupBorderSize = 1.0f;
    s.WindowPadding = ImVec2(14, 12);
    s.FramePadding = ImVec2(10, 6);
    s.ItemSpacing = ImVec2(10, 8);
    s.ItemInnerSpacing = ImVec2(8, 6);
    s.ScrollbarSize = 12.0f;
    s.GrabMinSize = 10.0f;
    s.WindowTitleAlign = ImVec2(0.0f, 0.5f);

    const Theme& t = g_Themes[(g_ThemeIdx >= 0 && g_ThemeIdx < g_ThemeCount) ? g_ThemeIdx : 0];

    COL_ACCENT = t.accent;
    COL_GOOD = t.good;
    COL_WARN = t.warn;
    COL_BAD = t.bad;
    COL_MUTE = t.mute;

    // Panels are grey tinted toward the background hue.
    const ImVec4 neutral = ImVec4(0.16f, 0.17f, 0.20f, 1.00f);
    const ImVec4 panel = Mix(neutral, Shade(t.bg, 1.9f), t.bgTint);

    ImVec4 bg = t.bg;
    bg.w = g_ThemeOpacity;

    ImVec4* c = s.Colors;
    const ImVec4 accent = t.accent;
    const ImVec4 accentDim = ImVec4(accent.x, accent.y, accent.z, 0.42f);
    const ImVec4 accentSoft = ImVec4(accent.x, accent.y, accent.z, 0.55f);

    c[ImGuiCol_Text] = ImVec4(0.92f, 0.93f, 0.95f, 1.00f);
    c[ImGuiCol_TextDisabled] = t.mute;
    c[ImGuiCol_WindowBg] = bg;
    c[ImGuiCol_ChildBg] = ImVec4(panel.x, panel.y, panel.z, 0.55f);
    c[ImGuiCol_PopupBg] = ImVec4(bg.x, bg.y, bg.z, 0.98f);
    c[ImGuiCol_Border] = ImVec4(1.00f, 1.00f, 1.00f, 0.07f);
    c[ImGuiCol_FrameBg] = panel;
    c[ImGuiCol_FrameBgHovered] = Shade(panel, 1.25f);
    c[ImGuiCol_FrameBgActive] = Shade(panel, 1.5f);
    c[ImGuiCol_TitleBg] = Shade(t.bg, 1.0f);
    c[ImGuiCol_TitleBgActive] = Shade(t.bg, 1.35f);
    c[ImGuiCol_TitleBgCollapsed] = Shade(t.bg, 1.0f, 0.75f);
    c[ImGuiCol_MenuBarBg] = Shade(t.bg, 1.2f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0.15f);
    c[ImGuiCol_ScrollbarGrab] = Shade(panel, 1.4f);
    c[ImGuiCol_ScrollbarGrabHovered] = Shade(panel, 1.7f);
    c[ImGuiCol_ScrollbarGrabActive] = accentSoft;
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = Shade(accent, 1.2f);
    c[ImGuiCol_Button] = Shade(panel, 1.15f);
    c[ImGuiCol_ButtonHovered] = accentDim;
    c[ImGuiCol_ButtonActive] = accentSoft;
    c[ImGuiCol_Header] = accentDim;
    c[ImGuiCol_HeaderHovered] = accentSoft;
    c[ImGuiCol_HeaderActive] = accent;
    c[ImGuiCol_Separator] = ImVec4(1.00f, 1.00f, 1.00f, 0.08f);
    c[ImGuiCol_SeparatorHovered] = accentSoft;
    c[ImGuiCol_SeparatorActive] = accent;
    c[ImGuiCol_ResizeGrip] = ImVec4(1.00f, 1.00f, 1.00f, 0.06f);
    c[ImGuiCol_ResizeGripHovered] = accentDim;
    c[ImGuiCol_ResizeGripActive] = accentSoft;
    c[ImGuiCol_Tab] = Shade(panel, 0.9f);
    c[ImGuiCol_TabHovered] = accentSoft;
    c[ImGuiCol_TabActive] = accentDim;
    c[ImGuiCol_TabUnfocused] = Shade(panel, 0.8f);
    c[ImGuiCol_TabUnfocusedActive] = Shade(panel, 1.1f);
    c[ImGuiCol_PlotLines] = accent;
    c[ImGuiCol_PlotLinesHovered] = t.warn;
    c[ImGuiCol_PlotHistogram] = accent;
    c[ImGuiCol_PlotHistogramHovered] = t.warn;
    c[ImGuiCol_TextSelectedBg] = accentDim;
    c[ImGuiCol_DragDropTarget] = t.warn;
    c[ImGuiCol_NavHighlight] = accent;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.55f);
}

// --- Branch graph (node view). Click a node or row to make it active ---
void DrawBranchGraph() {
    static std::vector<GraphNodeView> nodes;
    int currentIdx = 0;
    g_Recorder.GetGraph(nodes, currentIdx);

    if (nodes.empty()) { ImGui::TextDisabled("No run yet."); return; }

    // active path readout
    std::string pathStr;
    size_t pathFrames = 0;
    {
        std::vector<int> chain;
        for (int n = currentIdx; n >= 0 && n < (int)nodes.size(); n = nodes[n].parent)
            chain.push_back(n);
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            if (!pathStr.empty()) pathStr += " -> ";
            pathStr += (nodes[*it].id == 0) ? "S" : ("#" + std::to_string(nodes[*it].id));
            pathFrames += nodes[*it].chunkFrames;
        }
    }
    ImGui::TextColored(COL_GOOD, "Active run: %s", pathStr.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("(%zu f / %s)", pathFrames, FramesToTime(pathFrames).c_str());

    int select = -1;
    ImGui::BeginChild("cplist", ImVec2(0, 108), true); // width 0 = fill available
    for (int i = 0; i < (int)nodes.size(); ++i) {
        std::string ids = (nodes[i].id == 0) ? "S" : ("#" + std::to_string(nodes[i].id));
        std::string par = (nodes[i].parent < 0) ? "-"
            : ((nodes[nodes[i].parent].id == 0) ? "S" : ("#" + std::to_string(nodes[nodes[i].parent].id)));
        char rowtxt[96];
        snprintf(rowtxt, sizeof(rowtxt), "%-4s  from parent %-4s  %6zuf%s",
            ids.c_str(), par.c_str(), nodes[i].chunkFrames, nodes[i].isCurrent ? "   <-- ACTIVE" : "");
        ImGui::PushID(i);
        if (ImGui::Selectable(rowtxt, nodes[i].isCurrent)) select = i;
        ImGui::PopID();
    }
    ImGui::EndChild();
    // Picking a branch is for playback only, not mid-take.
    if (select >= 0) {
        if (g_Recorder.IsRecording()) PushToast("Stop recording to pick a branch", COL_WARN);
        else g_Recorder.SelectNode(select);
    }

    std::vector<std::vector<int>> children(nodes.size());
    int rootIdx = 0;
    for (int i = 0; i < (int)nodes.size(); ++i) {
        if (nodes[i].parent >= 0 && nodes[i].parent < (int)nodes.size())
            children[nodes[i].parent].push_back(i);
        else rootIdx = i;
    }
    std::vector<int> rrow(nodes.size(), 0);
    int counter = 0, maxDepth = 0;
    std::function<void(int)> dfs = [&](int i) {
        rrow[i] = counter++;
        if (nodes[i].depth > maxDepth) maxDepth = nodes[i].depth;
        for (int c : children[i]) dfs(c);
    };
    dfs(rootIdx);

    const float X = 120.0f, Y = 48.0f, PAD = 28.0f, R = 16.0f;
    std::vector<ImVec2> pos(nodes.size());
    for (int i = 0; i < (int)nodes.size(); ++i)
        pos[i] = ImVec2(PAD + nodes[i].depth * X, PAD + rrow[i] * Y);
    float canvasW = PAD + maxDepth * X + 150.0f;
    float canvasH = PAD + counter * Y + 30.0f;

    // Fill the rest of the tab, leave a line for the legend.
    float graphH = ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing();
    if (graphH < 150.0f) graphH = 150.0f;
    ImGui::BeginChild("branchgraph", ImVec2(0, graphH), true, ImGuiWindowFlags_HorizontalScrollbar);
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const ImU32 colEdge = IM_COL32(120, 120, 130, 255);
    const ImU32 colEdgeActive = IM_COL32(80, 220, 120, 255);
    const ImU32 colNode = IM_COL32(70, 70, 80, 255);
    const ImU32 colNodeActive = IM_COL32(40, 160, 90, 255);
    const ImU32 colHover = IM_COL32(90, 120, 200, 255);
    const ImU32 colRing = IM_COL32(255, 215, 60, 255);
    const ImU32 colText = IM_COL32(235, 235, 235, 255);

    for (int i = 0; i < (int)nodes.size(); ++i) {
        int p = nodes[i].parent;
        if (p < 0) continue;
        ImVec2 a = ImVec2(origin.x + pos[p].x, origin.y + pos[p].y);
        ImVec2 b = ImVec2(origin.x + pos[i].x, origin.y + pos[i].y);
        bool act = nodes[i].onActivePath && nodes[p].onActivePath;
        dl->AddBezierCubic(a, ImVec2((a.x + b.x) * 0.5f, a.y), ImVec2((a.x + b.x) * 0.5f, b.y), b,
            act ? colEdgeActive : colEdge, act ? 3.0f : 1.5f);
    }

    int clicked = -1;
    for (int i = 0; i < (int)nodes.size(); ++i) {
        ImVec2 c = ImVec2(origin.x + pos[i].x, origin.y + pos[i].y);
        ImGui::SetCursorScreenPos(ImVec2(c.x - R, c.y - R));
        ImGui::PushID(10000 + i);
        ImGui::InvisibleButton("nodebtn", ImVec2(R * 2, R * 2));
        bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) clicked = i;
        ImGui::PopID();

        ImU32 fill = nodes[i].onActivePath ? colNodeActive : colNode;
        if (hovered) fill = colHover;
        dl->AddCircleFilled(c, R, fill, 28);
        if (nodes[i].isCurrent) dl->AddCircle(c, R + 3.0f, colRing, 32, 3.0f);

        char lbl[16];
        if (nodes[i].id == 0) snprintf(lbl, sizeof(lbl), "S");
        else snprintf(lbl, sizeof(lbl), "%d", nodes[i].id);
        ImVec2 tsz = ImGui::CalcTextSize(lbl);
        dl->AddText(ImVec2(c.x - tsz.x * 0.5f, c.y - tsz.y * 0.5f), colText, lbl);

        char sub[24];
        snprintf(sub, sizeof(sub), "%zuf", nodes[i].chunkFrames);
        dl->AddText(ImVec2(c.x + R + 4.0f, c.y - 7.0f), colText, sub);
    }

    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(ImVec2(canvasW, canvasH));
    ImGui::EndChild();

    if (clicked >= 0) {
        if (g_Recorder.IsRecording()) PushToast("Stop recording to pick a branch", COL_WARN);
        else g_Recorder.SelectNode(clicked);
    }
}

// --- HUD overlay ---
void DrawHud(const RecorderStatus& st) {
    if (!g_bShowHud || g_bHudMuted) return;

    ImGui::SetNextWindowPos(ImVec2(12, 12), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(0.85f);
    ImGuiWindowFlags f = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    ImGui::Begin("##mmr_hud", nullptr, f);

    if (st.state == STATE_RECORDING)      Badge(" REC ", IM_COL32(214, 64, 64, 255));
    else if (st.state == STATE_PLAYING)   Badge(" PLAY ", IM_COL32(60, 180, 96, 255));
    else                                  Badge(" IDLE ", IM_COL32(92, 96, 108, 255));
    ImGui::SameLine();
    ImGui::TextColored(COL_ACCENT, "MMR");
    ImGui::SameLine();
    ImGui::TextDisabled("%s", g_ModeNames[g_ModeIdx]);
    if (const float ts = g_LiveTimescale.load(); ts < 0.999f) { ImGui::SameLine(); ImGui::TextColored(COL_WARN, "%.2fx", ts); }

    ImGui::Separator();

    if (st.state == STATE_PLAYING) {
        ImGui::Text("Replay %zu / %zu", st.playbackTick, st.playbackLen);
        float frac = st.playbackLen ? (float)st.playbackTick / (float)st.playbackLen : 0.0f;
        ImGui::ProgressBar(frac, ImVec2(190, 6), "");
    }
    else {
        ImGui::Text("Run: %zu f  (%s)", st.activeFrames, FramesToTime(st.activeFrames).c_str());
        if (st.state == STATE_RECORDING) {
            ImGui::SameLine();
            if (st.recordUnfilled > 0) ImGui::TextColored(COL_BAD, "* %zu-tick hole (redo)!", st.recordUnfilled);
            else if (st.recordAnomalies == 0) ImGui::TextColored(COL_GOOD, "* clean");
            else ImGui::TextColored(COL_WARN, "* %zu ticks repaired", st.recordAnomalies);
        }
    }

    ImGui::Text("Checkpoints: %zu", st.checkpointCount);
    ImGui::SameLine();
    if (st.currentId == 0) ImGui::TextDisabled("| at START");
    else ImGui::TextColored(COL_ACCENT, "| at #%d", st.currentId);

    if (st.totalFrames > st.activeFrames)
        ImGui::TextDisabled("off-path: %zu f", st.totalFrames - st.activeFrames);

    ImGui::TextDisabled("%s", g_CurrentActiveFile.empty() ? "(unsaved)" : RunLabel(g_CurrentActiveFile).c_str());
    ImGui::End();
}

// --- WndProc hook: all input handled here ---
// Don't fire hotkeys while typing in console or chat (Home/End still work).
// Console: IVEngineClient::Con_IsVisible [11]. Chat/menus: vgui IInput::GetFocus [4].
// The focus seen on the first command with the console closed counts as "not typing".
static void* g_pVguiInput = nullptr;
static uintptr_t g_IdleFocus = 0;
static bool g_IdleFocusKnown = false;

static bool ConsoleVisible() {
    if (!g_pEngineClient) return false;
    __try {
        typedef bool(__thiscall* ConIsVisibleFn)(void*);
        return (*(ConIsVisibleFn**)g_pEngineClient)[11](g_pEngineClient);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool VguiFocus(uintptr_t& focus) {
    if (!g_pVguiInput) return false;
    __try {
        typedef uintptr_t(__thiscall* GetFocusFn)(void*);
        focus = (*(GetFocusFn**)g_pVguiInput)[4](g_pVguiInput);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_pVguiInput = nullptr;
        return false;
    }
}

// Game thread, once per command: learn what "nobody typing" looks like.
static void LearnIdleFocus() {
    uintptr_t focus = 0;
    if (!g_IdleFocusKnown && !ConsoleVisible() && VguiFocus(focus)) {
        g_IdleFocus = focus;
        g_IdleFocusKnown = true;
    }
}

// No focus = not typing.
static bool GameTextFocused() {
    if (ConsoleVisible()) return true;
    uintptr_t focus = 0;
    return g_IdleFocusKnown && VguiFocus(focus) && focus != 0 && focus != g_IdleFocus;
}

LRESULT __stdcall WndProcHook(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (uMsg == WM_KEYDOWN) {
        // Rebind capture takes priority and is consumed.
        if (g_bWaitingForKey && g_pKeyToBind != nullptr) {
            if (wParam == VK_ESCAPE) { g_bWaitingForKey = false; g_pKeyToBind = nullptr; }
            else { *g_pKeyToBind = (int)wParam; g_bWaitingForKey = false; g_pKeyToBind = nullptr; }
            return true;
        }

        // Edge-trigger: ignore auto-repeat (lParam bit 30 = previous key state).
        bool isRepeat = (lParam & (1 << 30)) != 0;
        if (!isRepeat) {
            int vk = (int)wParam;
            bool typing = g_bImGuiInit && ImGui::GetIO().WantTextInput;
            if (vk == keyToggleMenu) g_bMenuOpen = !g_bMenuOpen;
            else if (vk == keyToggleHud) g_bShowHud = !g_bShowHud;
            else if (vk == VK_END) { if (g_UnloadEvent) SetEvent(g_UnloadEvent); }
            else if (!typing && !GameTextFocused()) HandleHotkey(vk);
        }
    }

    // Feed ImGui when the menu is open and eat mouse input. Keys still go to the game.
    if (g_bImGuiInit && g_bMenuOpen) {
        ImGui_ImplWin32_WndProcHandler(hWnd, uMsg, wParam, lParam);
        if (uMsg == WM_MOUSEMOVE || uMsg == WM_LBUTTONDOWN || uMsg == WM_LBUTTONUP ||
            uMsg == WM_RBUTTONDOWN || uMsg == WM_RBUTTONUP || uMsg == WM_MOUSEWHEEL)
            return true;
    }
    return CallWindowProc(oWndProc, hWnd, uMsg, wParam, lParam);
}

static void DrawWorldOverlay();
static void ApplyAlignCamera();

// Settings tab: start circle, route trail, landing boxes, walk to start.
static void DrawRouteUi() {
    RunStart rs{};
    if (g_Recorder.GetRunStart(rs))
        ImGui::TextDisabled("Start %.0f %.0f %.0f, facing %.0f", rs.pos[0], rs.pos[1], rs.pos[2], rs.ang[1]);
    else
        ImGui::TextDisabled("No start point for this run. Record it again, or replay it once with the plugin.");
    if (g_Recorder.RouteUnsaved())
        ImGui::TextColored(COL_WARN, "Route picked up from the replay -- overwrite (%s) to keep it", GetKeyName(keyQuickSave).c_str());

    ImGui::Checkbox("Start circle", &g_bStartMarker);
    if (g_bStartMarker) {
        ImGui::Indent();
        ImGui::ColorEdit4("Circle color", &g_StartColor.x, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_AlphaBar);
        ImGui::Unindent();
    }

    ImGui::Checkbox("Route trail", &g_bRouteTrail);
    if (g_bRouteTrail) {
        ImGui::Indent();
        ImGui::SetNextItemWidth(180);
        ImGui::Combo("Style##trail", &g_TrailStyle, g_TrailStyles, IM_ARRAYSIZE(g_TrailStyles));
        ImGui::ColorEdit4("Color##trail", &g_TrailColor.x, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_AlphaBar);
        ImGui::SetNextItemWidth(180);
        ImGui::SliderFloat("Thickness (px)", &g_TrailWidth, 1.0f, 8.0f, "%.1f");
        if (g_TrailStyle != 0) SliderWithInput("Spacing (u)##trail", &g_TrailSpacing, 4, 256);
        SliderWithInput("Draw distance (u, 0 = all)##trail", &g_TrailRange, 0, 20000);
        ImGui::Checkbox("Boxes where you land", &g_bLandBoxes);
        if (g_bLandBoxes) {
            ImGui::Indent();
            ImGui::ColorEdit4("Color##land", &g_LandColor.x, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_AlphaBar);
            SliderWithInput("Size (u)##land", &g_LandSize, 4, 128);
            ImGui::TextDisabled("Trail: %d frames, %d with a position, %d landings",
                                g_RouteFrames, g_RouteKnown, (int)(g_LandPts.size() / 3));
            ImGui::Unindent();
        }
        ImGui::Unindent();
    }

    if (g_W2SState < 0)
        ImGui::TextColored(COL_BAD, "Circle and trail unavailable: the view matrix didn't check out on this build");

    ImGui::Spacing();
    ImGui::Checkbox("Walk to start before playing (servers without the plugin)", &g_bWalkToStart);
    if (g_bWalkToStart) {
        ImGui::Indent();
        ImGui::TextDisabled("Play walks you onto the run's exact start with W taps, then the run begins.");
        ImGui::Checkbox("Use shavit's !r and !ss", &g_bWalkUseShavit);
        ImGui::TextDisabled(g_bWalkUseShavit
            ? "!r first; once on the spot, !ss there and !r, so later attempts are just !r."
            : "Walks from where you stand.");
        SliderWithInput("Radius (u)##walk", &g_WalkRadius, 16, 2000);
        if (g_WalkResult[0]) ImGui::TextDisabled("Last walk: %s", g_WalkResult);
        ImGui::Unindent();
    }
    ImGui::Checkbox("Turn the camera to the run's start angle", &g_bAlignCam);
    if (g_bAlignCam) {
        ImGui::Indent();
        ImGui::SetNextItemWidth(180);
        ImGui::SliderFloat("Turn time (s)", &g_AlignTime, 0.0f, 3.0f, "%.2f");
        ImGui::SetNextItemWidth(180);
        ImGui::Combo("Turn style", &g_AlignStyle, g_AlignStyles, IM_ARRAYSIZE(g_AlignStyles));
        ImGui::Unindent();
    }
}

long __stdcall Hooked_EndScene(IDirect3DDevice9* pDevice) {
    if (!g_bImGuiInit) {
        ImGui::CreateContext();
        ImGui_ImplWin32_Init(g_hWindow);
        ImGui_ImplDX9_Init(pDevice);
        ImGui::StyleColorsDark();
        InitStorage();
        ApplyModernStyle();
        RefreshLibrary();
        RefreshConfigs();
        g_bImGuiInit = true;
    }

    // Replay camera, once per rendered frame.
    UpdateMapName();
    ApplyPlaybackCamera();
    ApplyAlignCamera();

    ImGui_ImplDX9_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    RecorderStatus st = g_Recorder.GetStatus();

    DrawWorldOverlay();
    DrawHud(st);

    if (g_bMenuOpen) {
        ImGui::SetNextWindowSize(ImVec2(660, 580), ImGuiCond_FirstUseEver);
        ImGui::Begin((std::string(BUILD_NAME) + "###mmr_menu").c_str(), &g_bMenuOpen, ImGuiWindowFlags_NoCollapse);

        ImGui::TextColored(COL_GOOD, "%s  --  %s", BUILD_NAME, BUILD_TAG);
        if (ImGui::IsItemHovered())        ImGui::Separator();

        // status strip: current state + run at a glance, always visible above tabs
        if (st.state == STATE_RECORDING)    Badge(" REC ", IM_COL32(214, 64, 64, 255));
        else if (st.state == STATE_PLAYING) Badge(" PLAY ", IM_COL32(60, 180, 96, 255));
        else                                Badge(" IDLE ", IM_COL32(92, 96, 108, 255));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", g_ModeNames[g_ModeIdx]);
        if (const float ts = g_LiveTimescale.load(); ts < 0.999f) { ImGui::SameLine(); ImGui::TextColored(COL_WARN, "%.2fx", ts); }
        ImGui::SameLine();
        if (st.state == STATE_PLAYING) ImGui::Text("   Replay %zu / %zu", st.playbackTick, st.playbackLen);
        else                           ImGui::Text("   Run %zu f  (%s)", st.activeFrames, FramesToTime(st.activeFrames).c_str());
        if (st.state != STATE_PLAYING && st.frozenFrames) { ImGui::SameLine(); ImGui::TextDisabled("+%zu frozen", st.frozenFrames); }
        ImGui::SameLine();
        ImGui::TextDisabled("| %s", g_CurrentActiveFile.empty() ? "(unsaved)" : RunLabel(g_CurrentActiveFile).c_str());
        ImGui::Separator();

        if (ImGui::BeginTabBar("MenuTabs")) {

            if (ImGui::BeginTabItem("Controls")) {
                Section("MODE");
                ImGui::SetNextItemWidth(220);
                if (ImGui::Combo("##mode", &g_ModeIdx, g_ModeNames, IM_ARRAYSIZE(g_ModeNames)))
                    g_Recorder.SetMode(static_cast<RecordMode>(g_ModeIdx));

                // Nothing to set: the timescale is the timer's, changed whenever, in any mode.
                ImGui::TextDisabled("Timescale %.2fx -- set it in your timer (!ts); runs replay at 1x.",
                                    g_LiveTimescale.load());

                Section("RECORD  /  PLAY");
                float full = ImGui::GetContentRegionAvail().x;
                float half = (full - ImGui::GetStyle().ItemSpacing.x) * 0.5f;

                if (AccentButton("Start / New Recording", ImVec2(half, 34), COL_REC_BTN)) DoStartRecording();
                ImGui::SameLine();
                if (AccentButton("Play Active Path", ImVec2(half, 34), COL_PLAY_BTN)) DoStartPlayback();

                if (ImGui::Button("Stop", ImVec2(half, 28))) DoStop();
                ImGui::SameLine();
                if (ImGui::Button("Clear Memory", ImVec2(half, 28))) {
                    g_Recorder.ClearRecording();
                    PushToast("Cleared recording memory", COL_MUTE);
                }

                Section("CHECKPOINTS");
                DrawSegmentStatus();

                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Branches")) {
                ImGui::Spacing();
                ImGui::Text("Run tree");
                ImGui::SameLine();
                ImGui::TextDisabled("(%zu nodes)", st.nodeCount);
                DrawBranchGraph();
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Library")) {
                Section("CURRENT");
                ImGui::Text("Map:  %s", g_MapName[0] ? g_MapName : "(unknown)");
                ImGui::SameLine();
                ImGui::Checkbox("auto##map", &g_MapAuto);
                if (!g_MapAuto) {
                    ImGui::SetNextItemWidth(200);
                    ImGui::InputText("##mapname", g_MapName, sizeof(g_MapName));
                }
                if (g_MapAuto && g_LevelNameIdx < 0)
                    ImGui::TextColored(COL_WARN, "Map not detected -- untick auto to type it");

                ImGui::Text("Tick: %d", g_Tickrate);
                ImGui::SameLine();
                ImGui::Checkbox("auto##tick", &g_TickAuto);
                if (g_MeasuredTick > 0.0f) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("(measured %.1f)", g_MeasuredTick);
                }
                if (!g_TickAuto) {
                    ImGui::SetNextItemWidth(200);
                    if (ImGui::InputInt("##tickrate", &g_Tickrate)) {
                        if (g_Tickrate < 1) g_Tickrate = 1;
                        if (g_Tickrate > 1000) g_Tickrate = 1000;
                    }
                }

                ImGui::Spacing();
                Section("SAVE RUN");
                ImGui::SetNextItemWidth(260);
                ImGui::InputTextWithHint("##savename", "name this run", g_SaveName, sizeof(g_SaveName));
                ImGui::SameLine();
                const bool canSave = g_SaveName[0] != '\0';
                if (!canSave) ImGui::BeginDisabled();
                if (ImGui::Button("Save", ImVec2(90, 0))) {
                    std::string saved;
                    if (SaveRunAs(g_SaveName, &saved)) {
                        PushToast("Saved \"" + saved + "\"", COL_GOOD);
                        g_SaveName[0] = '\0';
                    } else PushToast("Nothing to save", COL_WARN);
                }
                if (!canSave) ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button("Overwrite", ImVec2(110, 0))) DoQuickSave();

                ImGui::Spacing();
                Section("RUNS");
                if (ImGui::Button("Refresh", ImVec2(90, 0))) RefreshLibrary();
                ImGui::SameLine();
                ImGui::Checkbox("This map only", &g_LibFilterMap);
                ImGui::SameLine();
                ImGui::TextDisabled("%d saved", (int)g_Runs.size());

                if (ImGui::BeginTable("runs", 5,
                        ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
                        ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                        ImVec2(0, 220))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.40f);
                    ImGui::TableSetupColumn("Map", ImGuiTableColumnFlags_WidthStretch, 0.26f);
                    ImGui::TableSetupColumn("Tick", ImGuiTableColumnFlags_WidthStretch, 0.10f);
                    ImGui::TableSetupColumn("Length", ImGuiTableColumnFlags_WidthStretch, 0.12f);
                    ImGui::TableSetupColumn("Saved", ImGuiTableColumnFlags_WidthStretch, 0.22f);
                    ImGui::TableHeadersRow();

                    for (int i = 0; i < (int)g_Runs.size(); i++) {
                        const RunEntry& r = g_Runs[i];
                        if (g_LibFilterMap && g_MapName[0] && r.map != g_MapName) continue;

                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::PushID(i);
                        if (ImGui::Selectable(r.name.c_str(), g_SelectedFileIdx == i,
                                              ImGuiSelectableFlags_SpanAllColumns)) {
                            g_SelectedFileIdx = i;
                            g_SelectedRunPath = RunPath(r);
                        }
                        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
                            g_SelectedFileIdx = i;
                            g_SelectedRunPath = RunPath(r);
                            DoLoadSelected();
                        }
                        ImGui::PopID();

                        ImGui::TableSetColumnIndex(1);
                        if (r.map.empty()) ImGui::TextDisabled("-");
                        else ImGui::TextUnformatted(r.map.c_str());

                        ImGui::TableSetColumnIndex(2);
                        if (r.tickrate) ImGui::Text("%d", r.tickrate); else ImGui::TextDisabled("-");

                        ImGui::TableSetColumnIndex(3);
                        if (r.seconds > 0.0) ImGui::Text("%.2fs", r.seconds); else ImGui::TextDisabled("-");

                        ImGui::TableSetColumnIndex(4);
                        ImGui::TextDisabled("%s%s", r.date.c_str(), r.legacy ? "  (old)" : "");
                    }
                    ImGui::EndTable();
                }

                const bool haveSel = g_SelectedFileIdx >= 0 && g_SelectedFileIdx < (int)g_Runs.size();
                if (!haveSel) ImGui::BeginDisabled();
                if (ImGui::Button("Load", ImVec2(110, 0))) DoLoadSelected();
                ImGui::SameLine();
                if (ImGui::Button("Delete", ImVec2(110, 0))) ImGui::OpenPopup("Delete run?");
                if (!haveSel) ImGui::EndDisabled();

                ImGui::SameLine();
                ImGui::TextDisabled("%s\\library", g_StoreLabel.c_str());

                if (ImGui::BeginPopupModal("Delete run?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                    if (haveSel) {
                        const RunEntry& r = g_Runs[g_SelectedFileIdx];
                        ImGui::Text("Delete this run from disk?");
                        ImGui::TextColored(COL_WARN, "%s", r.name.c_str());
                        ImGui::Spacing();
                        if (ImGui::Button("Delete", ImVec2(120, 0))) {
                            std::string full = RunPath(r);
                            if (DeleteFileA(full.c_str())) PushToast("Deleted " + r.name, COL_MUTE);
                            else PushToast("Delete failed", COL_BAD);
                            DeleteFileA(MetaPathFor(full).c_str());
                            if (g_CurrentActiveFile == full) g_CurrentActiveFile.clear();
                            RefreshLibrary();
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        if (ImGui::Button("Cancel", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
                    }
                    else ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Config")) {
                Section("THEME");

                // Applies on change so you see the theme live.
                for (int i = 0; i < g_ThemeCount; i++) {
                    const Theme& t = g_Themes[i];

                    ImGui::PushID(i);
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    ImVec2 p = ImGui::GetCursorScreenPos();
                    const float sw = 13.0f, h = ImGui::GetFrameHeight();

                    // background + accent swatch, so the row shows what it does
                    dl->AddRectFilled(p, ImVec2(p.x + sw, p.y + h),
                        ImGui::ColorConvertFloat4ToU32(ImVec4(t.bg.x, t.bg.y, t.bg.z, 1.0f)), 3.0f);
                    dl->AddRectFilled(ImVec2(p.x + sw + 3, p.y), ImVec2(p.x + sw * 2 + 3, p.y + h),
                        ImGui::ColorConvertFloat4ToU32(t.accent), 3.0f);
                    ImGui::Dummy(ImVec2(sw * 2 + 8, h));
                    ImGui::SameLine();

                    if (ImGui::RadioButton(t.name, &g_ThemeIdx, i))
                        ApplyModernStyle();
                    ImGui::PopID();
                }

                ImGui::Spacing();
                Section("SURFACE");

                ImGui::SetNextItemWidth(200);
                if (ImGui::SliderFloat("Opacity", &g_ThemeOpacity, 0.40f, 1.00f, "%.2f"))
                    ApplyModernStyle();

                ImGui::SetNextItemWidth(200);
                if (ImGui::SliderFloat("Rounding", &g_ThemeRounding, 0.0f, 14.0f, "%.0f"))
                    ApplyModernStyle();

                ImGui::Spacing();
                if (ImGui::Button("Reset", ImVec2(120, 0))) {
                    g_ThemeIdx = 0;
                    g_ThemeOpacity = 0.97f;
                    g_ThemeRounding = 6.0f;
                    ApplyModernStyle();
                }

                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Settings")) {
                Section("CONFIG PROFILES");
                ImGui::SetNextItemWidth(240);
                ImGui::InputTextWithHint("##cfgname", "profile name", g_CfgName, sizeof(g_CfgName));
                ImGui::SameLine();
                {
                    const bool can = g_CfgName[0] != '\0';
                    if (!can) ImGui::BeginDisabled();
                    if (ImGui::Button("Save", ImVec2(90, 0))) {
                        if (SaveConfig(g_CfgName)) {
                            PushToast(std::string("Saved profile \"") + g_CfgName + "\"", COL_GOOD);
                            RefreshConfigs();
                        } else PushToast("Could not save profile", COL_BAD);
                    }
                    if (!can) ImGui::EndDisabled();
                }

                if (g_CfgFiles.empty()) {
                    ImGui::TextDisabled("No saved profiles yet.");
                } else {
                    std::vector<const char*> items;
                    for (const auto& n : g_CfgFiles) items.push_back(n.c_str());
                    ImGui::SetNextItemWidth(240);
                    ImGui::Combo("##cfgsel", &g_CfgSel, items.data(), (int)items.size());
                    ImGui::SameLine();
                    if (ImGui::Button("Load", ImVec2(90, 0))) {
                        if (LoadConfig(g_CfgFiles[g_CfgSel]))
                            PushToast("Loaded " + g_CfgFiles[g_CfgSel], COL_GOOD);
                        else PushToast("Load failed", COL_BAD);
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Delete", ImVec2(90, 0))) {
                        std::string f = g_CfgDir + "\\" + g_CfgFiles[g_CfgSel] + ".cfg";
                        if (DeleteFileA(f.c_str())) PushToast("Deleted profile", COL_MUTE);
                        RefreshConfigs();
                    }
                }
                ImGui::TextDisabled("%s\\configs", g_StoreLabel.c_str());
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                Section("OVERLAY");

                if (ImGui::Checkbox("Hide all HUD", &g_bHudMuted))
                    if (g_bHudMuted) ClearToasts();   // drop anything already on screen

                if (g_bHudMuted) ImGui::BeginDisabled();
                ImGui::Checkbox("Show HUD overlay", &g_bShowHud);
                ImGui::Checkbox("Show keys", &g_bShowKeys);
                if (g_bHudMuted) ImGui::EndDisabled();

                ImGui::SetNextItemWidth(160);
                if (ImGui::InputInt("Tickrate (time display)", &g_Tickrate)) {
                    if (g_Tickrate < 1) g_Tickrate = 1;
                    if (g_Tickrate > 1000) g_Tickrate = 1000;
                }

                Section("ROUTE");
                DrawRouteUi();

                Section("BINDS");
                DrawBindButton("Toggle Menu", &keyToggleMenu);
                DrawBindButton("Toggle HUD", &keyToggleHud);
                ImGui::Separator();
                DrawBindButton("Start / New Recording", &keyRecord);
                DrawBindButton("Stop (Rec/Play) & Save", &keyStopRecOrPlay);
                DrawBindButton("Play Active Path", &keyPlay);
                DrawBindButton("Walk To Start + Align Only", &keyWalkOnly);
                ImGui::Separator();
                DrawBindButton("Save As New File", &keySaveNewToLibrary);
                DrawBindButton("Quick-overwrite Current", &keyQuickSave);
                DrawBindButton("Load Selected File", &keyLoadSelected);
                ImGui::Separator();
                ImGui::Spacing();
                Section("MOVEMENT");
                DrawBindButton("Toggle Autostrafe", &keyAutoStrafe);
                ImGui::Spacing();

                Section("ADVANCED");
                // Local only, sets this client's view angles. Makes replays look smooth.
                ImGui::Checkbox("Force camera during playback", &g_bForceViewAngles);

                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Optimization")) {
                Section("INPUT ASSISTS");
                ImGui::TextWrapped(
                    "Applied to your input before it is sent, and before mmr records it -- "
                    "so a recording contains what actually went out and replays identically. "
                    "Both are off while replaying.");
                ImGui::Spacing();

                ImGui::Checkbox("Null binds", &g_bNullBinds);

                ImGui::Spacing();

                if (!g_bGroundAvail) ImGui::BeginDisabled();
                if (ImGui::Checkbox("Strafe optimizer", &g_bAutoStrafe) && g_bAutoStrafe)
                    g_bSyncPerfect = false;
                if (!g_bGroundAvail) ImGui::EndDisabled();

                ImGui::Indent();
                ImGui::SetNextItemWidth(180);
                ImGui::SliderInt("Strength %", &g_StrafeStrength, 0, 100);

                if (g_GainEfficiency > 0.0f) {
                    ImGui::TextColored(COL_ACCENT, "Gain: %.0f%% of perfect", g_GainEfficiency);
                    const float share = g_AirTicksSeen ? (100.0f * g_RescueTicks / g_AirTicksSeen) : 0.0f;
                    ImGui::TextDisabled("Rescue active on %.0f%% of air ticks (%d)", share, g_RescueTicks);
                    if (share > 40.0f)
                        ImGui::TextColored(COL_WARN, "Rescue is running most of the time --");
                    if (share > 40.0f)
                        ImGui::TextColored(COL_WARN, "it is meant for transitions only.");
                }
                if (ImGui::SmallButton("Reset counters")) {
                    g_RescueTicks = 0; g_AirTicksSeen = 0;
                    g_OptEffMin = 100.0f; g_OptEffMinSpeed = 0.0f;
                }

                ImGui::Spacing();
                ImGui::TextColored(COL_ACCENT, "Speed window");

                ImGui::Checkbox("Activate above", &g_bOptMinOn);
                if (g_bOptMinOn) {
                    ImGui::Indent();
                    SliderWithInput("u/s##min", &g_OptMin, 0, 1200);
                    ImGui::Unindent();
                }

                // The two ceilings turn each other off.
                if (ImGui::Checkbox("Deactivate above", &g_bOptMaxOn) && g_bOptMaxOn)
                    g_bOptFalloff = false;
                if (g_bOptMaxOn) {
                    ImGui::Indent();
                    SliderWithInput("u/s##max", &g_OptMax, 100, 4000);
                    ImGui::Unindent();
                }

                if (ImGui::Checkbox("Lower gain above", &g_bOptFalloff) && g_bOptFalloff)
                    g_bOptMaxOn = false;
                if (g_bOptFalloff) {
                    ImGui::Indent();
                    SliderWithInput("u/s##falloff", &g_OptFalloffAt, 500, 4000);
                    SliderWithInput("Falloff strength", &g_OptFalloffStr, 0, 100);
                    // Last engaged value, not live.
                    ImGui::TextDisabled("Last engaged: %.0f%%  (slider %d%%)",
                        g_OptEffStrength, g_StrafeStrength);
                    if (g_OptEffMinSpeed > 0.0f)
                        ImGui::TextColored(COL_ACCENT, "Strongest: %.0f%% at %.0f u/s",
                            g_OptEffMin, g_OptEffMinSpeed);
                    else
                        ImGui::TextDisabled("Not reached %d u/s yet.", g_OptFalloffAt);
                    ImGui::Unindent();
                }

                // After the widgets so typed values get fixed the same frame.
                ResolveOptSpeedRules();
                if (g_bOptMinOn && OptCeiling() > 0 && g_OptMin == OptCeiling() - 1)
                    ImGui::TextColored(COL_WARN, "Floor limited by the ceiling above.");

                if (g_bAutoStrafe)
                    ImGui::TextDisabled(g_bOptEngaged ? "Engaged" : "Idle");

                if (!g_bGroundAvail)
                    ImGui::TextColored(COL_BAD, "Unavailable: %s", g_GroundStatus);
                else if (g_VelOffset < 0)
                    ImGui::TextColored(COL_BAD, "Unavailable: velocity offset not found");
                ImGui::Unindent();

                ImGui::Spacing();
                if (ImGui::Checkbox("Auto sync (perfect)", &g_bSyncPerfect) && g_bSyncPerfect) {
                    g_bSyncLimit = false;
                    g_bAutoStrafe = false;   // see TT_SYNCPERFECT: they fight
                }

                if (ImGui::Checkbox("Auto sync", &g_bSyncLimit) && g_bSyncLimit)
                    g_bSyncPerfect = false;
                ImGui::Indent();
                if (!g_bSyncLimit) ImGui::BeginDisabled();
                ImGui::SetNextItemWidth(180);
                ImGui::SliderInt("Target sync %", &g_SyncTarget, 70, 100);
                if (g_SyncLive > 0.0f)
                    ImGui::TextDisabled("Sync now: %.1f%% (band %d-%d)", g_SyncLive, g_SyncTarget - 1, g_SyncTarget + 1);
                else
                    ImGui::TextDisabled("(no air strafing measured yet)");
                if (!g_bSyncLimit) ImGui::EndDisabled();
                ImGui::Unindent();

                ImGui::Indent();
                if (!g_bAutoStrafe) ImGui::BeginDisabled();
                ImGui::SetNextItemWidth(180);
                // (strength slider and readout now live directly under the checkbox)

                if (!g_bAutoStrafe) ImGui::EndDisabled();
                ImGui::Unindent();

                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }
        ImGui::End();
    }

    RenderKeys();
    RenderToasts();

    ImGui::EndFrame();
    ImGui::Render();
    ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());

    return oEndScene(pDevice);
}

// Input assists (Optimization tab). Applied before the recorder sees the command,
// so recordings replay the same.
static const float STRAFE_MOVE = 450.0f;

static void ApplyInputAssists(CUserCmd* cmd) {
    static int   lastCmdNum = -1;
    static bool  wasLeft = false, wasRight = false;
    static int   lastPressed = 0;      // 1 = left, 2 = right
    static int   lastSide = 0;         // optimizer: +1 = left of velocity, -1 = right
    static int   turnHold = 0;         // ticks of grace after the last mouse movement
    static int   perfectSide = 0;      // AutoSync(perfect): +1 = A, -1 = D
    static int   perfectHold = 0;      // ticks of grace on that choice
    static float lastRawYaw = 0.0f;    // player's own yaw, before our edits
    static bool  haveRawYaw = false;
    static float lastSentYaw = 0.0f;   // yaw of the previous command we sent
    static bool  haveSentYaw = false;
    static float lastCorr = 0.0f;      // previous tick's correction, for the slew limit
    static int   prevSide = 0;         // to spot the left/right flip
    static int   switchTicks = 0;      // ticks remaining in a transition
    static bool  rescuing = false;     // holding the movement vector through a switch
    static int   rescueSide = 0;       // latched on entry so a polling gap cannot flip it
    static float prevYaw = 0.0f;
    static bool  havePrevYaw = false;
    static int   winTicks = 0, winSynced = 0;   // sliding window of turning ticks
    static int   winTarget = 96;

    // CreateMove re-runs for every prediction re-run; only step state on new input.
    const bool newCmd = (cmd->command_number != lastCmdNum);
    if (newCmd) lastCmdNum = cmd->command_number;

    const bool left  = (cmd->buttons & IN_MOVELEFT)  != 0;
    const bool right = (cmd->buttons & IN_MOVERIGHT) != 0;

    if (newCmd) {
        if (left  && !wasLeft)  lastPressed = 1;
        if (right && !wasRight) lastPressed = 2;
        wasLeft = left; wasRight = right;
    }

    // NULLS: last key pressed wins, like a null bind.
    if (g_bNullBinds && left && right) {
        if (lastPressed == 1) {
            cmd->buttons &= ~IN_MOVERIGHT;
            cmd->sidemove = -STRAFE_MOVE;
        } else {
            cmd->buttons &= ~IN_MOVELEFT;
            cmd->sidemove = +STRAFE_MOVE;
        }
    }

    // AUTOSTRAFE: makes the strafe key match your turn. You still steer.
    // Air only. Skips a few ticks per hundred so it lands around 95-97%.
    // Air check. If ground state can't be read the assist stays off.
    bool groundKnown = false;
    // Only do the entity lookup when something needs it.
    const bool onGround = (g_bAutoStrafe || g_bSyncLimit || g_bSyncPerfect) ? LocalPlayerOnGround(groundKnown) : false;
    const bool airborne = groundKnown && !onGround;

    // The player's own turn this tick, before we change anything. Use this, not the
    // corrected angle, or perfect sync ends up steering itself.
    float rawYawDelta = 0.0f;
    if (newCmd) {
        if (haveRawYaw) {
            rawYawDelta = cmd->viewangles.y - lastRawYaw;
            while (rawYawDelta > 180.0f)  rawYawDelta -= 360.0f;
            while (rawYawDelta < -180.0f) rawYawDelta += 360.0f;
        }
        lastRawYaw = cmd->viewangles.y;
        haveRawYaw = true;
    }

    bool optimized = false;

    // AutoSync (perfect): presses the strafe key from your turn.
    if (!g_bSyncPerfect) g_SentPerfectSide = 0;

    if (g_bSyncPerfect && airborne) {
        // Latch on a real turn so mouse noise can't pick a side.
        if (newCmd) {
            if (rawYawDelta > 0.02f)       { perfectSide = +1; perfectHold = 12; }
            else if (rawYawDelta < -0.02f) { perfectSide = -1; perfectHold = 12; }
            else if (perfectHold > 0)      { perfectHold--; }
        }

        g_SentPerfectSide = (perfectHold > 0) ? perfectSide : 0;

        if (perfectSide != 0 && perfectHold > 0) {
            cmd->buttons &= ~(IN_MOVELEFT | IN_MOVERIGHT | IN_FORWARD | IN_BACK);
            cmd->forwardmove = 0.0f;
            if (perfectSide > 0) { cmd->sidemove = -STRAFE_MOVE; cmd->buttons |= IN_MOVELEFT;  }
            else                 { cmd->sidemove = +STRAFE_MOVE; cmd->buttons |= IN_MOVERIGHT; }
        }
    }

    // Strafe optimizer. Doesn't touch your aim, it fixes the direction the acceleration
    // goes. Best angle is 90 deg to velocity whenever airaccel*wishspeed*dt > 30
    // (always true here), so no constants needed. Side follows what the player picks.
    float vx = 0.0f, vy = 0.0f;
    static float prevSpeed = 0.0f;
    static bool  wasAir = false;
    const bool haveVel = airborne && LocalPlayerVelocity(vx, vy);
    const float speed = haveVel ? sqrtf(vx * vx + vy * vy) : 0.0f;

    // Hard floor + the user's own speed gate.
    // Speed window with a latch, so engage/release can use different deadbands.
    // Losing ground or velocity info drops the latch.
    float optLo = OPT_FLOOR;
    if (g_bOptMinOn && (float)g_OptMin > optLo) optLo = (float)g_OptMin;

    const bool haveHi = g_bOptMaxOn;
    const float optHi = (float)g_OptMax;

    // Engage needs to be inside by the deadband, release just needs to be outside.
    float onLo = optLo + OPT_HYST;
    float onHi = optHi - OPT_HYST;
    if (haveHi && onHi < onLo) { onLo = optLo; onHi = optHi; }

    if (!airborne || !haveVel) {
        g_bOptEngaged = false;
    }
    else if (!g_bOptEngaged) {
        if (speed >= onLo && (!haveHi || speed <= onHi)) g_bOptEngaged = true;
    }
    else if (speed < optLo || (haveHi && speed > optHi)) {
        g_bOptEngaged = false;
    }

    const bool optWindow = g_bAutoStrafe && airborne && haveVel && g_bOptEngaged;

    // Speed stats, tracked whether the optimizer is on or off so you can compare.
    if (newCmd && haveVel) {
        if (airborne) {
            if (wasAir && prevSpeed > 60.0f) {
                const float d = speed - prevSpeed;
                // Only count acceleration; landings and collisions are not strafing.
                if (d > -5.0f && d < 60.0f) {
                    g_GainPerTick = g_GainPerTick * 0.97f + d * 0.03f;

                    // Best possible speed gain at this speed (perfect play adds 900 to speed^2 per tick):
                    const float best = sqrtf(prevSpeed * prevSpeed + 900.0f) - prevSpeed;
                    if (best > 0.0001f) {
                        float eff = (d / best) * 100.0f;
                        if (eff < 0.0f) eff = 0.0f;
                        if (eff > 150.0f) eff = 150.0f;
                        g_GainEfficiency = g_GainEfficiency * 0.97f + eff * 0.03f;
                    }
                }
            }
            if (speed > g_PeakSpeed) g_PeakSpeed = speed;
        }
        else if (wasAir) {
            g_LastJumpPeak = g_PeakSpeed;   // freeze it so it is readable after landing
            g_PeakSpeed = 0.0f;
        }
        prevSpeed = speed;
        wasAir = airborne;
    }

    // Wall check removed, its trace was never verified on this build.
    // The speed gate only tightens the original floor.
    // Optimizer: rotates the command yaw, not your keys, so it works on any style.
    // Target is perpendicular to velocity. Side comes from where wishdir already is.
    if (!optWindow) {
        // Bleed the correction back to 0 between strafes so the next one doesn't lurch.
        if (newCmd) { lastCorr *= 0.7f; rescuing = false; }
        // Don't reset the strength readout here, or it always shows the slider value.
    }

    if (optWindow) {
        const float RAD = 3.14159265358979f / 180.0f;

        const float f0 = cmd->forwardmove, s0 = cmd->sidemove;

        // No movement keys = nothing to correct.
        if (fabsf(f0) > 1.0f || fabsf(s0) > 1.0f) {
            const float playerW = cmd->viewangles.y + atan2f(-s0, f0) / RAD;
            float velW = atan2f(vy, vx) / RAD;

            float cur = playerW - velW;                 // signed offset from velocity
            while (cur > 180.0f)  cur -= 360.0f;
            while (cur < -180.0f) cur += 360.0f;

            // Side = which side of velocity wishdir is on, held through the crossing.
            if (cur > 5.0f)         lastSide = +1;
            else if (cur < -5.0f)   lastSide = -1;
            else if (lastSide == 0) lastSide = (cur >= 0.0f) ? +1 : -1;

            if (newCmd) {
                if (lastSide != prevSide && prevSide != 0) switchTicks = 3;
                else if (switchTicks > 0) switchTicks--;
                prevSide = lastSide;
            }

            // Optimal offset. airaccel*wishspeed*dt is above 30 on any sane setting, so it's
            // basically always 90 deg.
            // Target angle from velocity. 90 is max gain but also max turn; backing off a bit
            // (like 89.5 at 1000 u/s) keeps most of the gain with less zigzag. Absolute offset,
            // a percentage doesn't work here.
            const float optMag = 90.0f;

            float err = (optMag * (float)lastSide) - cur;
            while (err > 180.0f)  err -= 360.0f;
            while (err < -180.0f) err += 360.0f;

            if (newCmd) {
                g_AutoStrafeLive = g_AutoStrafeLive * 0.9f + fabsf(err) * 0.1f;
                g_AirTicksSeen++;
            }

            // Only on a new command (CreateMove re-runs during prediction) and only while the
            // player is actually turning. Otherwise it would strafe for you.
            // Turning = mouse moved in the last few ticks. mousedx is 0 on some ticks mid-swipe,
            // so checking it directly made the assist stutter.
            if (newCmd) {
                if (cmd->mousedx != 0) turnHold = 12;
                else if (turnHold > 0) turnHold--;
            }
            const bool turning = (turnHold > 0);

            // DEAD-TICK RESCUE. Around a left/right switch, ticks can gain nothing (over the
            // 30 u/s air cap). Turning the view can't fix that, but setting the move vector can,
            // so we do it only on those ticks. Side comes from the mouse here.
            // Decide once, using the angle we'll actually send. Checking raw input here made the
            // rescue fight the view correction at high strength.
            // Strength after falloff. g_StrafeStrength itself stays as set.
            float effStrength = (float)g_StrafeStrength;
            if (g_bOptFalloff && speed > (float)g_OptFalloffAt) {
                const float over = speed - (float)g_OptFalloffAt;
                float scale = 1.0f - ((float)g_OptFalloffStr / 100.0f) * (over / FALLOFF_SPAN);
                if (scale < 0.0f) scale = 0.0f;
                effStrength *= scale;
            }
            g_OptEffStrength = effStrength;
            if (effStrength < g_OptEffMin) {
                g_OptEffMin = effStrength;
                g_OptEffMinSpeed = speed;
            }

            const float t = effStrength / 100.0f;

            // A genuine left/right switch may change fast; ordinary drift may not.
            const bool transition = (switchTicks > 0) && speed > 150.0f;

            float corr = err * t;

            const float capDeg = 45.0f;
            if (corr > capDeg)  corr = capDeg;
            if (corr < -capDeg) corr = -capDeg;

            if (!transition) {
                const float slewDeg = 8.0f;
                if (corr > lastCorr + slewDeg) corr = lastCorr + slewDeg;
                if (corr < lastCorr - slewDeg) corr = lastCorr - slewDeg;
            }

            // No turn clamp, the cap and slew limit above are enough.

            // Where wishdir ends up after the correction, and whether it still gains nothing.
            const float xAfter = speed * cosf((cur + corr) * RAD);

            if (newCmd) {
                if (!rescuing && g_bRescue && xAfter >= 30.0f) {
                    rescuing = true;
                    rescueSide = lastSide;
                    if (cmd->mousedx < -1)     rescueSide = +1;
                    else if (cmd->mousedx > 1) rescueSide = -1;
                }
                else if (rescuing && xAfter <= 15.0f) {
                    rescuing = false;
                }
            }

            if (newCmd && turning && rescuing && g_bRescue) {
                // Tick gains nothing anyway, so take the vector and aim it perpendicular.
                const float wantW = velW + 90.0f * (float)rescueSide;
                const float d = (wantW - cmd->viewangles.y) * RAD;

                cmd->forwardmove = cosf(d) * STRAFE_MOVE;
                cmd->sidemove = -sinf(d) * STRAFE_MOVE;

                cmd->buttons &= ~(IN_MOVELEFT | IN_MOVERIGHT | IN_FORWARD | IN_BACK);
                if (cmd->sidemove > 1.0f)     cmd->buttons |= IN_MOVERIGHT;
                if (cmd->sidemove < -1.0f)    cmd->buttons |= IN_MOVELEFT;
                if (cmd->forwardmove > 1.0f)  cmd->buttons |= IN_FORWARD;
                if (cmd->forwardmove < -1.0f) cmd->buttons |= IN_BACK;

                lastCorr = 0.0f;   // the view path is not driving this tick
                g_RescueTicks++;
                optimized = true;
            }
            else if (newCmd && turning) {
                lastCorr = corr;

                cmd->viewangles.y += corr;
                while (cmd->viewangles.y > 180.0f)  cmd->viewangles.y -= 360.0f;
                while (cmd->viewangles.y < -180.0f) cmd->viewangles.y += 360.0f;

                g_StrafeCorrLive = g_StrafeCorrLive * 0.9f + fabsf(corr) * 0.1f;
                optimized = true;
            }
        }
    }

    // The turn the server sees (after the optimizer). Sync is judged on this since
    // that's what shavit uses.
    float sentYawDelta = 0.0f;
    if (newCmd) {
        if (haveSentYaw) {
            sentYawDelta = cmd->viewangles.y - lastSentYaw;
            while (sentYawDelta > 180.0f)  sentYawDelta -= 360.0f;
            while (sentYawDelta < -180.0f) sentYawDelta += 360.0f;
        }
        lastSentYaw = cmd->viewangles.y;
        haveSentYaw = true;
    }

    // SYNC LIMITER, runs after the optimizer. A tick only counts against sync if it
    // doesn't accelerate. Sliding window, target wobbles +/-1 off the command number
    // (no rand() so runs stay the same).
    if (g_bSyncLimit && airborne) {
        if (havePrevYaw) {
            float dyaw = cmd->viewangles.y - prevYaw;
            while (dyaw > 180.0f)  dyaw -= 360.0f;
            while (dyaw < -180.0f) dyaw += 360.0f;

            if (fabsf(dyaw) > 0.01f) {
                if (newCmd) {
                    winTicks++;
                    if (winTicks >= 180) {          // halve, keeping the ratio
                        winTicks /= 2;
                        winSynced /= 2;
                        unsigned h = (unsigned)cmd->command_number * 2654435761u;
                        h ^= h >> 13; h ^= h << 7; h ^= h >> 17;
                        winTarget = g_SyncTarget + ((int)(h % 3) - 1);
                    }
                }

                const float cur = winTicks ? (100.0f * winSynced / winTicks) : 100.0f;
                const float lo = (float)winTarget - 1.0f;
                const float hi = (float)winTarget + 1.0f;

                // Keep sync in [target-1, target+1], leave the player alone inside it.
                if (cur < lo) {
                    // Under: make this tick gain. Skip if the optimizer already aimed it.
                    if (!optimized) {
                        if (dyaw > 0.0f) {           // yaw rising = turning left
                            cmd->buttons |=  IN_MOVELEFT;
                            cmd->buttons &= ~IN_MOVERIGHT;
                            cmd->sidemove = -STRAFE_MOVE;
                        } else {
                            cmd->buttons |=  IN_MOVERIGHT;
                            cmd->buttons &= ~IN_MOVELEFT;
                            cmd->sidemove = +STRAFE_MOVE;
                        }
                    }
                    if (newCmd) winSynced++;
                }
                else if (cur > hi && haveVel && speed > 60.0f) {
                    // Over: point wishdir along velocity so the tick coasts but you keep control.
                    const float RAD2 = 3.14159265358979f / 180.0f;
                    const float velW = atan2f(vy, vx) / RAD2;
                    const float d = (velW - cmd->viewangles.y) * RAD2;
                    cmd->forwardmove = cosf(d) * STRAFE_MOVE;
                    cmd->sidemove = -sinf(d) * STRAFE_MOVE;

                    cmd->buttons &= ~(IN_MOVELEFT | IN_MOVERIGHT | IN_FORWARD | IN_BACK);
                    if (cmd->sidemove > 1.0f)  cmd->buttons |= IN_MOVERIGHT;
                    if (cmd->sidemove < -1.0f) cmd->buttons |= IN_MOVELEFT;
                    if (cmd->forwardmove > 1.0f)  cmd->buttons |= IN_FORWARD;
                    if (cmd->forwardmove < -1.0f) cmd->buttons |= IN_BACK;
                }
                else if (newCmd) {
                    // Count sync the way shavit does.
                    // shavit TestAngles():
                    //   synced = (yawdelta > 0 && sidemove <= -100) || (yawdelta < 0 && sidemove >= 100)
                    // yawdelta is from the angles we send, so it includes the optimizer's correction.
                    if ((sentYawDelta > 0.0f && cmd->sidemove <= -100.0f) ||
                        (sentYawDelta < 0.0f && cmd->sidemove >= 100.0f))
                        winSynced++;
                }

                g_SyncLive = cur;
            }
        }
        if (newCmd) { prevYaw = cmd->viewangles.y; havePrevYaw = true; }
    } else {
        havePrevYaw = false;   // do not carry a stale yaw across a toggle or landing
    }
}

// --- Server updates, for boundaries without the plugin ---
// IPrediction Pre/PostEntityPacketReceived tell us which commands the server finished
// and the real state after them.
typedef uintptr_t(__fastcall* RawFn)(void*, uintptr_t, uintptr_t, uintptr_t);
static RawFn oPreEntityPacket = nullptr;
static RawFn oPostEntityPacket = nullptr;
typedef uintptr_t(__fastcall* RawFn4)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
static RawFn4 oPredUpdate = nullptr;
static int g_AckBase = 0;   // cl.last_command_ack; 0 until IPrediction::Update has run
static int g_PktAck = 0, g_PktTick = 0, g_LastPktTick = 0;
static std::atomic<int> g_LastBuiltCmd{ 0 };
static unsigned char g_LastInterp = 0;
static bool g_HaveInterp = false;
static int g_ObsChecked = 0, g_ObsBad = 0;

// Local player as last received: origin, velocity, flags, teleport counter.
static bool ReadLocalState(ReplayState& s, int& flags, unsigned char& interp) {
    if (g_OriginOffset < 0 || g_VelOffset < 0 || g_FlagsOffset < 0) return false;
    void* ent = LocalPlayerEntity();
    if (!ent) return false;
    __try {
        const uintptr_t b = (uintptr_t)ent;
        for (int i = 0; i < 3; ++i) {
            s.pos[i] = *(float*)(b + g_OriginOffset + 4 * i);
            s.vel[i] = *(float*)(b + g_VelOffset + 4 * i);
        }
        flags = *(int*)(b + g_FlagsOffset);
        interp = (g_InterpOffset >= 0) ? *(unsigned char*)(b + g_InterpOffset) : 0;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// One line per teleport seen while recording, saved next to the library.
static void AppendBoundaryLog(const char* line) {
    if (g_StoreRoot.empty()) return;
    FILE* f = nullptr;
    if (fopen_s(&f, (g_StoreRoot + "\\boundaries.log").c_str(), "a") != 0 || !f) return;
    fprintf(f, "%s\n", line);
    fclose(f);
}

// The last server update, for the walk to the start: the command it acknowledged and
// the state after it. Game thread only.
struct WalkObs { bool valid; int ack; float pos[3]; float vel[3]; bool ground; };
static WalkObs g_WalkObs{};

static void ObserveServerUpdate() {
    if (g_ObsDisabled.load()) return;
    const int ack = g_PktAck, tick = g_PktTick;

    // An ack is always one of our recent commands. If not, the layout is wrong and
    // detection turns itself off.
    const int built = g_LastBuiltCmd.load();
    if (built <= 0 || g_AckBase <= 0) return;   // nothing to compare with yet
    if (g_ObsChecked < 256) {
        ++g_ObsChecked;
        if (ack <= 0 || ack > built || ack < built - 256) ++g_ObsBad;
        if (g_ObsChecked >= 64 && g_ObsBad * 4 > g_ObsChecked) {
            g_ObsDisabled.store(true);
            char why[160];
            snprintf(why, sizeof(why), "detection disabled: server acknowledgements are implausible "
                     "on this build (ack %d, last built %d, %d of %d bad)", ack, built, g_ObsBad, g_ObsChecked);
            AppendBoundaryLog(why);
            return;
        }
    }

    ReplayState st{};
    int flags = 0;
    unsigned char interp = 0;
    if (!ReadLocalState(st, flags, interp)) return;

    g_WalkObs.valid = true;
    g_WalkObs.ack = ack;
    for (int k = 0; k < 3; ++k) { g_WalkObs.pos[k] = st.pos[k]; g_WalkObs.vel[k] = st.vel[k]; }
    g_WalkObs.ground = (flags & FL_ONGROUND) != 0;

    bool teleported = false;
    if (g_InterpOffset >= 0) {
        teleported = g_HaveInterp && interp != g_LastInterp;
        g_LastInterp = interp;
        g_HaveInterp = true;
    }
    const bool gap = g_LastPktTick != 0 && tick != g_LastPktTick + 1;
    g_LastPktTick = tick;

    const float dt = g_MeasuredTick > 1.0f ? 1.0f / g_MeasuredTick : 0.01f;
    char line[192];
    if (g_Recorder.ObserveServerState(ack, st, (flags & FL_ONGROUND) != 0, teleported, gap, dt, line, sizeof(line)))
        AppendBoundaryLog(line);
}

// PreEntityPacketReceived gets a COUNT of acked commands. The absolute number comes
// from IPrediction::Update(startframe, valid, last_command_ack, outgoing).
static uintptr_t __fastcall Hooked_PreEntityPacket(void* self, uintptr_t a, uintptr_t b, uintptr_t c) {
    const int count = (int)a;
    if (g_AckBase > 0 && count >= 0 && count < 1024) g_AckBase += count;
    g_PktAck = g_AckBase;
    g_PktTick = (int)b;   // the packet's sequence number: consecutive unless one was lost
    return oPreEntityPacket(self, a, b, c);
}

static uintptr_t __fastcall Hooked_PredUpdate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    const int acked = (int)c;
    if (acked > 0) g_AckBase = acked;
    return oPredUpdate(self, a, b, c, d);
}

static uintptr_t __fastcall Hooked_PostEntityPacket(void* self, uintptr_t a, uintptr_t b, uintptr_t c) {
    const uintptr_t r = oPostEntityPacket(self, a, b, c);
    ObserveServerUpdate();
    return r;
}

// ---------------------------------------------------------------------------
//  Walk to start (servers without the plugin)
//
//  Puts you on the run's recorded start, on its exact x and y, with nothing but W
//  taps (WalkKeys.h), then lets shavit's !ss and !r make that start repeatable:
//
//   1. !r first. If an earlier !ss already holds the start, that lands right on it.
//   2. Otherwise W taps, steered by turning the view: one to work out the server's
//      movement settings, longer ones to get close, then three single taps that the
//      simulation says land exactly. It checks the result and plans again if not.
//   3. If the recording started 1u above the floor (shavit's restart height), it runs
//      !ss on the spot, then !r, and you land on exactly that x and y. Every later
//      attempt is then just !r.
//   4. The camera turns to the run's first angles and the run starts.
//
//  Servers often throw away any forward/side value a real key can't send, so the
//  walk sends exactly what your W sends, with the W button held.
// ---------------------------------------------------------------------------
#ifndef IN_SPEED
#define IN_SPEED (1 << 17)
#endif
#ifndef IN_WALK
#define IN_WALK (1 << 18)
#endif

static float TickInterval() { return g_MeasuredTick > 1.0f ? 1.0f / g_MeasuredTick : 0.01f; }

static RunStart g_WalkGoal{};
static unsigned long long g_WalkT0 = 0;
static int    g_WalkLastCmd = 0;
static int    g_WalkRouteVer = 0;
static bool   g_WalkGo = false;          // start the run once the camera is turned
static QAngle g_AlignFrom{}, g_AlignTo{};
static double g_AlignT0 = 0.0;

// The !r / !ss part.
static bool   g_WalkAfterSs = false;     // this restart is the one right after !ss
static int    g_WalkStill = 0;           // server updates in a row standing still in one spot
static int    g_WalkStillAck = -1;
static float  g_WalkStillPos[3] = {};

// The W taps.
static KpParams g_Kp;
static std::vector<KpSeg> g_KpSegs;      // finished taps with what the server reported, for the fit
static KpSeg    g_KpCur;                 // the taps being sent now
static std::vector<KpCmd> g_KpQueue;
static size_t   g_KpQi = 0;
static int      g_KpSeg0 = 0;            // command number of g_KpQueue[0]
static bool     g_KpProbed = false;
static int      g_KpAttempts = 0;
static bool     g_WalkKpCmd = false;     // this command is the walk's: W or nothing, view at g_KpYaw
static bool     g_KpPress = false;
static float    g_KpYaw = 0.0f, g_KpPitch = 0.0f;

// IVEngineClient::ServerCmd (slot 6): sends a command line to the server, like typing
// it in the console.
static void SendServerCmd(const char* line) {
    if (!g_pEngineClient) return;
    typedef void(__thiscall* ServerCmdFn)(void*, const char*, bool);
    __try { (*(ServerCmdFn**)g_pEngineClient)[6](g_pEngineClient, line, true); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// What the last walk did, a line per command: %LOCALAPPDATA%\MMR1\walk.log, started
// fresh by each walk. Useful when a server does something the walk doesn't expect.
static FILE* g_WalkLog = nullptr;
static void WalkLog(const char* fmt, ...) {
    if (!g_WalkLog) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_WalkLog, fmt, ap);
    va_end(ap);
    fputc('\n', g_WalkLog);
    fflush(g_WalkLog);
}
static void WalkLogClose() {
    if (g_WalkLog) { fclose(g_WalkLog); g_WalkLog = nullptr; }
}
static void WalkLogOpen() {
    WalkLogClose();
    if (!g_StoreRoot.empty()) fopen_s(&g_WalkLog, (g_StoreRoot + "\\walk.log").c_str(), "w");
}

static void WalkEnd(const char* msg, const ImVec4& col) {
    WalkLog("END %s", msg ? msg : "(on the start)");
    WalkLogClose();
    g_WalkPhase.store(WALK_OFF);
    g_WalkKpCmd = false;
    g_WalkGo = false;
    if (msg) {
        PushToast(msg, col);
        strncpy_s(g_WalkResult, msg, _TRUNCATE);
    }
}

static void WalkRestart(int cmdnum, bool afterSs) {
    WalkLog("RESTART at cmd %d afterSs %d", cmdnum, afterSs ? 1 : 0);
    g_WalkAfterSs = afterSs;
    g_WalkStill = 0;
    g_WalkStillAck = cmdnum;
    g_WalkKpCmd = false;
    g_WalkPhase.store(WALK_RESTART);
}

// On the spot and stopped: the run starts (or, from the walk-only key, nothing does).
static void StartRunAfterWalk() {
    if (g_WalkOnly.exchange(false)) {
        PushToast(g_WalkResult[0] ? g_WalkResult : "On the start", COL_GOOD);
        return;
    }
    g_LastCmdApplySec = NowSeconds();
    if (g_LiveTimescale.load() < 0.999f)
        PushToast("Your timescale is below 1x -- set it back to 1, nothing else will without the plugin", COL_WARN);
    g_Recorder.StartPlayback();
    if (g_Recorder.IsPlaying()) PushToast(g_WalkResult, COL_GOOD);
    else PushToast("Nothing to play", COL_WARN);
}

static void WalkBegin(int cmdnum) {
    if (g_WalkPhase.load() != WALK_OFF) { WalkEnd("Walk cancelled", COL_MUTE); return; }
    if (!g_Recorder.IsIdle()) { PushToast("Stop the recording or replay first", COL_WARN); return; }

    RunStart rs{};
    if (!g_Recorder.GetRunStart(rs)) {
        PushToast("No start point for this run -- record it again, or replay it once with the plugin", COL_WARN);
        return;
    }
    if (!rs.ground) { PushToast("This run started in the air -- walking can't line that up", COL_WARN); return; }

    ReplayState me{};
    int flags = 0;
    unsigned char interp = 0;
    if (!ReadLocalState(me, flags, interp)) { PushToast("Can't read your position", COL_BAD); return; }

    g_WalkGoal = rs;
    g_WalkT0 = GetTickCount64();
    g_WalkGo = false;
    g_WalkResult[0] = 0;
    g_AlignDone.store(false);
    g_WalkRouteVer = g_Recorder.RouteVersion();
    WalkLogOpen();
    WalkLog("BEGIN cmd %d tick %.3f shavit %d align %d walkonly %d", cmdnum, g_MeasuredTick,
            g_bWalkUseShavit ? 1 : 0, g_bAlignCam ? 1 : 0, g_WalkOnly.load() ? 1 : 0);
    WalkLog("GOAL %.6f %.6f %.6f ang %.4f %.4f", rs.pos[0], rs.pos[1], rs.pos[2], rs.ang[0], rs.ang[1]);
    WalkLog("ME   %.6f %.6f %.6f", me.pos[0], me.pos[1], me.pos[2]);
    WalkLog("cmd phase ack | server pos | server vel | ground | W yaw");

    // !r first: back to the start zone the way the recording began, and straight onto
    // the start if an earlier !ss holds it.
    if (g_bWalkUseShavit) {
        SendServerCmd("sm_r");
        WalkRestart(cmdnum, false);
        PushToast("!r -- then walking onto the start if needed", COL_ACCENT);
        return;
    }

    if (!(flags & FL_ONGROUND)) { WalkEnd("Get on the ground first", COL_WARN); return; }
    const float dx = rs.pos[0] - me.pos[0], dy = rs.pos[1] - me.pos[1], dz = rs.pos[2] - me.pos[2];
    const float d = sqrtf(dx * dx + dy * dy);
    if (d > (float)g_WalkRadius || fabsf(dz) > 64.0f) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Too far from the start (%.0fu, limit %du) -- get closer or !r", d, g_WalkRadius);
        WalkEnd(buf, COL_WARN);
        return;
    }
    WalkRestart(cmdnum, false);   // no !r: just wait until the server shows you standing still
    PushToast("Walking to the start", COL_ACCENT);
}

// Standing on the start: turn the camera if asked to, then the run starts.
static void WalkArrived(const QAngle& view) {
    WalkLog("ARRIVED %s", g_WalkResult);
    g_WalkKpCmd = false;
    const bool lined = fabsf(AngleDiff(view.x, g_WalkGoal.ang[0])) < 0.001f && fabsf(AngleDiff(view.y, g_WalkGoal.ang[1])) < 0.001f;
    if (!g_bAlignCam || lined) { WalkEnd(nullptr, COL_GOOD); StartRunAfterWalk(); return; }
    g_WalkGo = true;
    g_AlignFrom = view;
    g_AlignTo.x = g_WalkGoal.ang[0];
    g_AlignTo.y = g_WalkGoal.ang[1];
    g_AlignTo.z = 0.0f;
    g_AlignT0 = NowSeconds();
    g_WalkPhase.store(WALK_ALIGN, std::memory_order_release);
}

// On the recorded x and y exactly.
static void WalkOnSpot(int cmdnum, const QAngle& view, const WalkObs& ob) {
    const float dz = g_WalkGoal.pos[2] - ob.pos[2];
    // The recording started 1u up, where shavit's restart puts you: !ss here, then !r.
    // Both go out reliably and in order, so !ss stores this exact spot first.
    if (g_bWalkUseShavit && dz > 0.5f && dz < 1.5f) {
        WalkLog("SS+R dz %.6f", dz);
        SendServerCmd("sm_ss");
        SendServerCmd("sm_r");
        WalkRestart(cmdnum, true);
        return;
    }
    snprintf(g_WalkResult, sizeof(g_WalkResult), "On the start: x/y exact, height %+.5fu -- playing", -dz);
    WalkArrived(view);
}

static void KpStart(const QAngle& view) {
    g_Kp = KpParams{};
    // The server's interval is 1/tickrate as a float: snap the measured rate onto the usual ones.
    g_Kp.dt = TickInterval();
    {
        const float rate = g_MeasuredTick > 1.0f ? g_MeasuredTick : 100.0f;
        static const float known[] = { 100.0f, 66.666667f, 128.0f, 64.0f, 85.333336f, 33.333332f, 102.4f };
        float bestRate = rate, bestD = 1e9f;
        for (float k : known) { const float d = fabsf(k - rate); if (d < bestD) { bestD = d; bestRate = k; } }
        if (bestD < 2.0f) g_Kp.dt = (fabsf(bestRate - 66.666667f) < 0.01f) ? 0.015f : 1.0f / bestRate;
    }
    g_Kp.key = g_KeyFwd;
    g_Kp.pitch = view.x;
    g_KpPitch = view.x;
    g_KpYaw = view.y;
    g_KpSegs.clear();
    g_KpQueue.clear();
    g_KpQi = 0;
    g_KpProbed = false;
    g_KpAttempts = 0;
    WalkLog("KEYS start dt %.7f key %.3f pitch %.4f", g_Kp.dt, g_Kp.key, g_Kp.pitch);
}

static void KpEmit(const KpCmd& c) {
    g_WalkKpCmd = true;
    g_KpYaw = c.yaw;
    g_KpPress = c.press;
}

// One command of the taps: send the planned ones, keep what the server reports about
// them, and once you've stopped, fit the server's settings and plan the next taps from
// where you really are.
static void KpStep(int cmdnum, const QAngle& view, const WalkObs& ob, bool fresh) {
    g_WalkPhase.store(WALK_KEYS);
    const int len = (int)g_KpQueue.size();

    if (fresh && len > 0 && ob.ack >= g_KpSeg0 && ob.ack < g_KpSeg0 + len) {
        const int idx = ob.ack - g_KpSeg0;
        if (g_KpCur.obs.empty() || g_KpCur.obs.back().idx < idx)
            g_KpCur.obs.push_back(KpObs{ idx, ob.pos[0], ob.pos[1], ob.vel[0], ob.vel[1] });
    }

    if ((int)g_KpQi < len) { KpEmit(g_KpQueue[g_KpQi++]); return; }

    // Everything sent: wait for the server to have run it all and stopped you.
    const bool settled = fresh && ob.ground && ob.vel[0] == 0.0f && ob.vel[1] == 0.0f && ob.vel[2] == 0.0f
                      && (len == 0 || ob.ack >= g_KpSeg0 + len - 1);
    if (!settled) { KpEmit(KpCmd{ false, g_KpYaw }); return; }

    const float gx = g_WalkGoal.pos[0], gy = g_WalkGoal.pos[1];
    if (len > 0) {
        bool pressed = false;
        for (const KpCmd& c : g_KpQueue) pressed |= c.press;
        if (pressed && ob.pos[0] == g_KpCur.start.x && ob.pos[1] == g_KpCur.start.y) {
            WalkEnd("Walk stopped -- this server doesn't move you for these key presses", COL_WARN);
            return;
        }
        g_KpSegs.push_back(g_KpCur);
        if (g_KpSegs.size() > 6) g_KpSegs.erase(g_KpSegs.begin());
        const int wrong = KpFit(g_Kp, g_KpSegs);
        WalkLog("KEYS fit: accel %.2f friction %.2f stopspeed %.1f maxspeed %.1f -- %d reports unexplained",
                g_Kp.accel, g_Kp.fric, g_Kp.stop, g_Kp.maxspeed, wrong);
        g_KpQueue.clear();
    }

    if (ob.pos[0] == gx && ob.pos[1] == gy) {
        g_WalkKpCmd = false;
        WalkOnSpot(cmdnum, view, ob);
        return;
    }
    const float ex = gx - ob.pos[0], ey = gy - ob.pos[1];
    if (sqrtf(ex * ex + ey * ey) > (float)g_WalkRadius + 64.0f) {
        WalkEnd("Walk stopped -- ended up far from the start (blocked?)", COL_WARN);
        return;
    }
    if (++g_KpAttempts > 80) {
        char buf[160];
        snprintf(buf, sizeof(buf), "Couldn't land exactly on the start (x %+.6f, y %+.6f) -- gave up", -ex, -ey);
        WalkEnd(buf, COL_WARN);
        return;
    }

    const KpBody at{ ob.pos[0], ob.pos[1], 0.0f, 0.0f };
    const char* what;
    double ulps = -1.0;
    bool exact = false;
    if (!g_KpProbed) {
        // One tap towards the start first: what it does gives away the server's settings.
        const float toward = (float)(atan2((double)gy - at.y, (double)gx - at.x) * 180.0 / 3.14159265358979323846);
        KpShot(at, g_Kp, toward, 1, &g_KpQueue, toward);
        g_KpProbed = true;
        what = "probe";
    }
    else {
        KpPlanKind kind;
        exact = KpPlan(g_Kp, at, gx, gy, (unsigned)g_KpAttempts * 7919u, g_KpQueue, kind, ulps);
        what = kind == KP_PLAN_EXACT ? "exact" : "approach";
    }
    WalkLog("KEYS plan %d %s: from %.6f %.6f, %d commands, sim says %s (%.1f floats off)",
            g_KpAttempts, what, at.x, at.y, (int)g_KpQueue.size(), exact ? "exact" : "not exact", ulps);
    g_KpSeg0 = cmdnum;
    g_KpQi = 0;
    g_KpCur = KpSeg{ at, g_KpQueue, {} };
    if (g_KpQueue.empty()) { KpEmit(KpCmd{ false, g_KpYaw }); return; }
    KpEmit(g_KpQueue[g_KpQi++]);
}

// One new command of the walk.
static void WalkStep(int cmdnum, const QAngle& view) {
    const WalkObs ob = g_WalkObs;
    const bool fresh = ob.valid && ob.ack < cmdnum && cmdnum - ob.ack <= 64;
    if (!fresh && g_ObsDisabled.load()) {
        WalkEnd("Walk stopped -- no server updates to measure against on this build", COL_BAD);
        return;
    }
    int phase = g_WalkPhase.load();
    const float gx = g_WalkGoal.pos[0], gy = g_WalkGoal.pos[1], gz = g_WalkGoal.pos[2];

    if (phase == WALK_RESTART) {
        // Hold still until the server has run the restart and shows you standing in one
        // spot. The restart goes out before any command built after it, so only updates
        // acknowledging those count.
        g_WalkKpCmd = false;
        if (fresh && ob.ack > g_WalkStillAck) {
            const bool stopped = ob.ground && ob.vel[0] == 0.0f && ob.vel[1] == 0.0f && ob.vel[2] == 0.0f;
            const bool same = g_WalkStill > 0 && ob.pos[0] == g_WalkStillPos[0] && ob.pos[1] == g_WalkStillPos[1] && ob.pos[2] == g_WalkStillPos[2];
            g_WalkStill = !stopped ? 0 : (same ? g_WalkStill + 1 : 1);
            for (int k = 0; k < 3; ++k) g_WalkStillPos[k] = ob.pos[k];
            g_WalkStillAck = ob.ack;
        }
        if (g_WalkStill < 4) return;
        const float ex = gx - ob.pos[0], ey = gy - ob.pos[1], dz = gz - ob.pos[2];
        if (ex == 0.0f && ey == 0.0f && fabsf(dz) <= 0.05f) {
            snprintf(g_WalkResult, sizeof(g_WalkResult), "%s: x/y exact, height %+.5fu -- playing",
                     g_WalkAfterSs ? "!ss set on the start" : "!r put you on the start", -dz);
            WalkArrived(view);
            return;
        }
        if (g_WalkAfterSs) {
            char buf[160];
            snprintf(buf, sizeof(buf), "!r after !ss missed the start (x %+.5f, y %+.5f, z %+.5f) -- does this server allow !ss?", -ex, -ey, -dz);
            WalkEnd(buf, COL_WARN);
            return;
        }
        const float d = sqrtf(ex * ex + ey * ey);
        if (d > (float)g_WalkRadius || fabsf(dz) > 64.0f) {
            char buf[128];
            snprintf(buf, sizeof(buf), "The start is %.0fu from where !r puts you (limit %du) -- walk closer and press Play", d, g_WalkRadius);
            WalkEnd(buf, COL_WARN);
            return;
        }
        PushToast("Walking to the start", COL_ACCENT);
        KpStart(view);
        phase = WALK_KEYS;
    }

    if (phase == WALK_KEYS) KpStep(cmdnum, view, ob, fresh);
}

// Game thread, every command. Returns true while the walk has the controls.
static bool WalkToStartTick(CUserCmd* cmd) {
    if (g_WalkRequest.exchange(false)) WalkBegin(cmd->command_number);
    const bool cancel = g_WalkCancel.exchange(false);

    // Camera turned: start, unless the walk was called off or something began meanwhile.
    if (g_AlignDone.exchange(false) && g_WalkGo) {
        g_WalkGo = false;
        if (!cancel && g_Recorder.IsIdle() && g_Recorder.RouteVersion() == g_WalkRouteVer) StartRunAfterWalk();
        else if (cancel) PushToast("Walk cancelled", COL_MUTE);
        return false;
    }

    const int phase = g_WalkPhase.load();
    if (phase == WALK_OFF) return false;
    if (cancel) { WalkEnd("Walk cancelled", COL_MUTE); return false; }
    if (!g_Recorder.IsIdle()) { WalkEnd(nullptr, COL_MUTE); return false; }   // a take or replay began
    if (g_Recorder.RouteVersion() != g_WalkRouteVer) { WalkEnd("Walk cancelled -- the run changed", COL_MUTE); return false; }

    if (cmd->command_number != g_WalkLastCmd) {
        // Any movement key of your own takes the controls back.
        if (cmd->forwardmove != 0.0f || cmd->sidemove != 0.0f || (cmd->buttons & (IN_JUMP | IN_DUCK))) {
            WalkEnd("Walk cancelled -- you moved", COL_MUTE);
            return false;
        }
        if (phase != WALK_ALIGN && GetTickCount64() > g_WalkT0 + 30000) {
            WalkEnd("Couldn't reach the start -- gave up", COL_WARN);
            return false;
        }
        g_WalkLastCmd = cmd->command_number;
        if (phase == WALK_ALIGN) g_WalkKpCmd = false;
        else WalkStep(cmd->command_number, cmd->viewangles);
    }
    if (g_WalkPhase.load() == WALK_OFF && !g_WalkGo) return false;   // ended on this command

    const bool press = g_WalkKpCmd && g_KpPress;
    cmd->forwardmove = press ? g_KeyFwd : 0.0f;
    cmd->sidemove = 0.0f;
    cmd->upmove = 0.0f;
    cmd->buttons &= ~(IN_FORWARD | IN_BACK | IN_MOVELEFT | IN_MOVERIGHT | IN_JUMP | IN_DUCK | IN_SPEED | IN_WALK);
    if (press) cmd->buttons |= IN_FORWARD;   // exactly what holding W sends
    // The taps steer with the view itself, so the camera turns with each one.
    if (g_WalkKpCmd) {
        cmd->viewangles.x = g_KpPitch;
        cmd->viewangles.y = g_KpYaw;
        cmd->viewangles.z = 0.0f;
    }
    if (g_WalkLog) {
        const WalkObs& o = g_WalkObs;
        WalkLog("%d %d %d | %.6f %.6f %.6f | %.4f %.4f %.4f | %d | %d %.6f",
                cmd->command_number, g_WalkPhase.load(), o.ack, o.pos[0], o.pos[1], o.pos[2],
                o.vel[0], o.vel[1], o.vel[2], o.ground ? 1 : 0, press ? 1 : 0, cmd->viewangles.y);
    }
    return true;
}

// Render thread: turn the camera to the run's first angles over g_AlignTime.
static void ApplyAlignCamera() {
    if (g_WalkPhase.load(std::memory_order_acquire) != WALK_ALIGN || !g_pEngineClient) return;

    float t = g_AlignTime > 0.001f ? (float)((NowSeconds() - g_AlignT0) / g_AlignTime) : 1.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float e;
    switch (g_AlignStyle) {
    case 1:  e = t; break;                                          // linear
    case 2:  e = 1.0f - powf(1.0f - t, 4.0f); break;                // snappy: most of it up front
    default: e = t * t * (3.0f - 2.0f * t); break;                  // smooth in and out
    }

    QAngle out{};
    out.x = LerpAngle(g_AlignFrom.x, g_AlignTo.x, e);
    out.y = LerpAngle(g_AlignFrom.y, g_AlignTo.y, e);
    out.z = 0.0f;
    typedef void(__thiscall* SetViewAnglesFn)(void*, QAngle&);
    (*(SetViewAnglesFn**)g_pEngineClient)[20](g_pEngineClient, out);

    if (t >= 1.0f) {
        g_WalkPhase.store(WALK_OFF);
        g_AlignDone.store(true);
    }
}

// ---------------------------------------------------------------------------
//  World overlay: start circle, route trail, landing boxes.
//  Uses WorldToScreenMatrix [36], only once it checks out.
// ---------------------------------------------------------------------------
static float g_W2S[4][4];
static float g_LastViewPitch = 0.0f, g_LastViewYaw = 0.0f;   // last command's view, for the check
static int   g_W2SGood = 0, g_W2SChecks = 0;

static bool ReadViewMatrix() {
    if (!g_pEngineClient || g_W2SState < 0) return false;
    __try {
        typedef const float* (__thiscall* MatFn)(void*);
        const float* m = (*(MatFn**)g_pEngineClient)[36](g_pEngineClient);
        if (!m) return false;
        for (int i = 0; i < 16; ++i) {
            if (!isfinite(m[i])) return false;
            (&g_W2S[0][0])[i] = m[i];
        }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_W2SState = -1;
        return false;
    }
}

struct ClipPt { float x, y, w; };
static const float NEAR_W = 2.0f;

static ClipPt ToClip(const float p[3]) {
    ClipPt c;
    c.x = g_W2S[0][0] * p[0] + g_W2S[0][1] * p[1] + g_W2S[0][2] * p[2] + g_W2S[0][3];
    c.y = g_W2S[1][0] * p[0] + g_W2S[1][1] * p[1] + g_W2S[1][2] * p[2] + g_W2S[1][3];
    c.w = g_W2S[3][0] * p[0] + g_W2S[3][1] * p[1] + g_W2S[3][2] * p[2] + g_W2S[3][3];
    return c;
}

static ImVec2 ClipToScreen(const ClipPt& c) {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    return ImVec2(ds.x * 0.5f * (1.0f + c.x / c.w), ds.y * 0.5f * (1.0f - c.y / c.w));
}

// Cut a segment at the near plane; false if it is entirely behind the camera.
static bool ClipSegment(ClipPt& a, ClipPt& b) {
    if (a.w < NEAR_W && b.w < NEAR_W) return false;
    auto lerp = [](const ClipPt& p, const ClipPt& q, float t) {
        return ClipPt{ p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.w + (q.w - p.w) * t };
    };
    if (a.w < NEAR_W) a = lerp(a, b, (NEAR_W - a.w) / (b.w - a.w));
    else if (b.w < NEAR_W) b = lerp(b, a, (NEAR_W - b.w) / (a.w - b.w));
    return true;
}

static void WorldLine(ImDrawList* dl, const float a[3], const float b[3], ImU32 col, float w) {
    ClipPt ca = ToClip(a), cb = ToClip(b);
    if (ClipSegment(ca, cb)) dl->AddLine(ClipToScreen(ca), ClipToScreen(cb), col, w);
}

static void WorldDot(ImDrawList* dl, const float p[3], ImU32 col, float r) {
    const ClipPt c = ToClip(p);
    if (c.w >= NEAR_W) dl->AddCircleFilled(ClipToScreen(c), r, col, 10);
}

// A point 2000u ahead has to land mid-screen a few frames in a row.
static void CheckViewMatrix() {
    ReplayState me{};
    int fl = 0;
    unsigned char ip = 0;
    if (!ReadLocalState(me, fl, ip)) return;
    const float pr = g_LastViewPitch * 3.14159265f / 180.0f, yr = g_LastViewYaw * 3.14159265f / 180.0f;
    const float p[3] = { me.pos[0] + cosf(pr) * cosf(yr) * 2000.0f,
                         me.pos[1] + cosf(pr) * sinf(yr) * 2000.0f,
                         me.pos[2] + 64.0f - sinf(pr) * 2000.0f };
    const ClipPt c = ToClip(p);
    const bool ok = c.w > 100.0f && fabsf(c.x / c.w) < 0.15f && fabsf(c.y / c.w) < 0.15f;
    g_W2SGood = ok ? g_W2SGood + 1 : 0;
    if (g_W2SGood >= 10) g_W2SState = 1;
    else if (++g_W2SChecks > 1200) g_W2SState = -1;
}

// Render-side copy of the start and a thinned route (NaN where the line breaks).
static std::vector<float> g_TrailPts;
static int      g_TrailVer = -1;
static bool     g_HaveStartCache = false;
static RunStart g_StartCache{};

// Landings from the heights: the end of a fall that bends with gravity, not followed
// by more falling. Slopes and stairs don't bend like that. Skips missing frames.

static void FindLandings(const std::vector<float>& raw) {
    g_LandPts.clear();
    const float dt = TickInterval();
    const float bend = 0.4f * 800.0f * dt * dt;
    struct Pt { int i; const float* p; };
    std::vector<Pt> S;
    for (size_t i = 0; i + 2 < raw.size(); i += 3)
        if (!std::isnan(raw[i])) S.push_back(Pt{ (int)(i / 3), &raw[i] });
    g_RouteFrames = (int)(raw.size() / 3);
    g_RouteKnown = (int)S.size();

    // per-tick height change from S[a] to S[b], or "broken" across a long gap or teleport
    auto slope = [&](size_t a, size_t b, float& out) {
        const int di = S[b].i - S[a].i;
        if (di <= 0) return false;
        const float* p = S[a].p;
        const float* q = S[b].p;
        const float dx = q[0] - p[0], dy = q[1] - p[1], dz = q[2] - p[2];
        if (dx * dx + dy * dy + dz * dz > 128.0f * 128.0f * di * di) return false;
        out = dz / di;
        return true;
    };

    for (size_t k = 1; k + 1 < S.size(); ++k) {
        if (S[k].i - S[k - 1].i > 4 || S[k + 1].i - S[k].i > 4) continue;
        float in = 0.0f, out = 0.0f;
        if (!slope(k - 1, k, in) || !slope(k, k + 1, out)) continue;
        if (!(in < -0.05f) || out < -0.05f) continue;   // fell into k, stopped falling after

        // The fall leading up to k (k itself left out: that step hits the floor).
        size_t j = k - 1;
        while (j > 0 && S[j].i - S[j - 1].i <= 4 && S[k - 1].i - S[j - 1].i <= 12) {
            float sl = 0.0f;
            if (!slope(j - 1, j, sl) || !(sl < -0.05f)) break;
            --j;
        }
        const int ia = S[j].i, ib = S[k - 1].i;
        if (ib - ia < 4) continue;
        size_t m = j;
        const float mid = 0.5f * (ia + ib);
        for (size_t t = j; t < k; ++t)
            if (fabsf(S[t].i - mid) < fabsf(S[m].i - mid)) m = t;
        if (S[m].i - ia < 1 || ib - S[m].i < 1) continue;
        float s1 = 0.0f, s2 = 0.0f;
        if (!slope(j, m, s1) || !slope(m, k - 1, s2)) continue;
        if ((s2 - s1) / (0.5f * (ib - ia)) < -bend)
            g_LandPts.insert(g_LandPts.end(), S[k].p, S[k].p + 3);
    }
}

static void RefreshRouteCache() {
    const int v = g_Recorder.RouteVersion();
    if (v == g_TrailVer) return;
    g_TrailVer = v;
    g_HaveStartCache = g_Recorder.GetRunStart(g_StartCache);

    std::vector<float> raw;
    g_Recorder.GetRoute(raw);
    FindLandings(raw);
    g_TrailPts.clear();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    bool open = false, lastKept = true;
    float last[3] = {};
    const float* tail = nullptr;
    for (size_t i = 0; i + 2 < raw.size(); i += 3) {
        const float* p = &raw[i];
        if (std::isnan(p[0])) continue;   // unknown frames are skipped
        if (open) {
            const float dx = p[0] - last[0], dy = p[1] - last[1], dz = p[2] - last[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > 128.0f * 128.0f) {   // a teleport: break the line
                if (!lastKept && tail) g_TrailPts.insert(g_TrailPts.end(), tail, tail + 3);
                g_TrailPts.insert(g_TrailPts.end(), { nan, nan, nan });
                open = false;
            }
            else if (d2 < 16.0f) { tail = p; lastKept = false; continue; }
        }
        g_TrailPts.insert(g_TrailPts.end(), p, p + 3);
        last[0] = p[0]; last[1] = p[1]; last[2] = p[2];
        open = true;
        lastKept = true;
    }
    if (!lastKept && tail) g_TrailPts.insert(g_TrailPts.end(), tail, tail + 3);
}

// Only draw a run on its own map. Unknown on either side counts as a match.
static bool RouteMapMatches() {
    if (!g_RouteMap[0] || !g_MapName[0]) return true;
    if (g_MapAuto && g_LevelNameIdx < 0) return true;   // map not detected, can't tell
    return _stricmp(g_RouteMap, g_MapName) == 0;
}

static void DrawTrail(ImDrawList* dl, const float* me) {
    const ImU32 col = ImGui::ColorConvertFloat4ToU32(g_TrailColor);
    const float range2 = (float)g_TrailRange * (float)g_TrailRange;
    auto inRange = [&](const float* p) {
        if (!me || g_TrailRange <= 0) return true;
        const float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2];
        return dx * dx + dy * dy + dz * dz <= range2;
    };
    const float spacing = (float)(std::max)(4, g_TrailSpacing);
    float along = 0.0f;   // route length covered so far, so dots and dashes don't crawl

    for (size_t i = 0; i + 5 < g_TrailPts.size(); i += 3) {
        const float* a = &g_TrailPts[i];
        const float* b = &g_TrailPts[i + 3];
        if (std::isnan(a[0]) || std::isnan(b[0])) continue;
        const float dx = b[0] - a[0], dy = b[1] - a[1], dz = b[2] - a[2];
        const float len = sqrtf(dx * dx + dy * dy + dz * dz);
        const float s0 = along;
        along += len;
        if (len <= 0.0f || (!inRange(a) && !inRange(b))) continue;

        if (g_TrailStyle == 0) { WorldLine(dl, a, b, col, g_TrailWidth); continue; }

        if (g_TrailStyle == 1) {   // a dot every `spacing` units along the route
            for (float s = ceilf(s0 / spacing) * spacing; s <= along; s += spacing) {
                const float t = (s - s0) / len;
                const float p[3] = { a[0] + dx * t, a[1] + dy * t, a[2] + dz * t };
                WorldDot(dl, p, col, g_TrailWidth);
            }
            continue;
        }

        // dashes: on for the first half of every `spacing`
        const float half = spacing * 0.5f;
        for (float s = floorf(s0 / spacing) * spacing; s < along; s += spacing) {
            const float on0 = (std::max)(s, s0), on1 = (std::min)(s + half, along);
            if (on1 <= on0) continue;
            const float t0 = (on0 - s0) / len, t1 = (on1 - s0) / len;
            const float p0[3] = { a[0] + dx * t0, a[1] + dy * t0, a[2] + dz * t0 };
            const float p1[3] = { a[0] + dx * t1, a[1] + dy * t1, a[2] + dz * t1 };
            WorldLine(dl, p0, p1, col, g_TrailWidth);
        }
    }
}

// Wire box on each landing spot, player footprint size by default.
static void DrawLandBoxes(ImDrawList* dl, const float* me) {
    const ImU32 col = ImGui::ColorConvertFloat4ToU32(g_LandColor);
    const float h = 0.5f * (float)g_LandSize, top = 0.25f * (float)g_LandSize;
    const float range2 = (float)g_TrailRange * (float)g_TrailRange;
    for (size_t i = 0; i + 2 < g_LandPts.size(); i += 3) {
        const float* p = &g_LandPts[i];
        if (me && g_TrailRange > 0) {
            const float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2];
            if (dx * dx + dy * dy + dz * dz > range2) continue;
        }
        float c[8][3];
        for (int k = 0; k < 8; ++k) {
            c[k][0] = p[0] + ((k & 1) ? h : -h);
            c[k][1] = p[1] + ((k & 2) ? h : -h);
            c[k][2] = p[2] + ((k & 4) ? top : 0.5f);
        }
        static const int e[12][2] = { {0,1},{1,3},{3,2},{2,0}, {4,5},{5,7},{7,6},{6,4}, {0,4},{1,5},{2,6},{3,7} };
        for (const auto& ed : e) WorldLine(dl, c[ed[0]], c[ed[1]], col, 1.5f);
    }
}

static void GroundCircle(ImDrawList* dl, const float c[3], float r, ImU32 col, float w, bool dashed) {
    const int n = r > 100.0f ? 96 : 40;
    for (int i = 0; i < n; ++i) {
        if (dashed && (i & 1)) continue;
        const float a0 = i * 6.2831853f / n, a1 = (i + 1) * 6.2831853f / n;
        const float p0[3] = { c[0] + r * cosf(a0), c[1] + r * sinf(a0), c[2] };
        const float p1[3] = { c[0] + r * cosf(a1), c[1] + r * sinf(a1), c[2] };
        WorldLine(dl, p0, p1, col, w);
    }
}

// The start spot: player-sized ring with an arrow for the start's facing.
static void DrawStartMarker(ImDrawList* dl) {
    if (!g_HaveStartCache) return;
    const float c[3] = { g_StartCache.pos[0], g_StartCache.pos[1], g_StartCache.pos[2] + 1.0f };
    const ImU32 col = ImGui::ColorConvertFloat4ToU32(g_StartColor);

    GroundCircle(dl, c, 16.0f, col, 2.0f, false);
    const float yr = g_StartCache.ang[1] * 3.14159265f / 180.0f;
    const float tip[3] = { c[0] + cosf(yr) * 30.0f, c[1] + sinf(yr) * 30.0f, c[2] };
    const float l[3] = { c[0] + cosf(yr + 2.6f) * 10.0f + cosf(yr) * 22.0f, c[1] + sinf(yr + 2.6f) * 10.0f + sinf(yr) * 22.0f, c[2] };
    const float rgt[3] = { c[0] + cosf(yr - 2.6f) * 10.0f + cosf(yr) * 22.0f, c[1] + sinf(yr - 2.6f) * 10.0f + sinf(yr) * 22.0f, c[2] };
    WorldLine(dl, c, tip, col, 2.0f);
    WorldLine(dl, tip, l, col, 2.0f);
    WorldLine(dl, tip, rgt, col, 2.0f);
}

static void DrawWorldOverlay() {
    if (g_bHudMuted || (!g_bStartMarker && !g_bRouteTrail)) return;
    if (!LocalPlayerEntity() || !ReadViewMatrix()) return;
    if (g_W2SState == 0) { CheckViewMatrix(); return; }
    if (g_W2SState < 0 || !RouteMapMatches()) return;

    RefreshRouteCache();
    ReplayState me{};
    int fl = 0;
    unsigned char ip = 0;
    const bool haveMe = ReadLocalState(me, fl, ip);
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    if (g_bRouteTrail) DrawTrail(dl, haveMe ? me.pos : nullptr);
    if (g_bRouteTrail && g_bLandBoxes) DrawLandBoxes(dl, haveMe ? me.pos : nullptr);
    if (g_bStartMarker) DrawStartMarker(dl);
}

bool __fastcall Hooked_CreateMove(void* thisptr, float flInputSampleTime, CUserCmd* cmd) {
    bool result = oCreateMove(thisptr, flInputSampleTime, cmd);
    if (!cmd || !cmd->command_number) return result;

    MeasureTickrate(cmd->tick_count);
    LearnIdleFocus();
    g_LastViewPitch = cmd->viewangles.x;
    g_LastViewYaw = cmd->viewangles.y;
    // What your own W sends (cl_forwardspeed): the walk to the start sends exactly that.
    if (g_WalkPhase.load() == WALK_OFF && !g_Recorder.IsPlaying() && (cmd->buttons & IN_FORWARD) && cmd->forwardmove > 1.0f)
        g_KeyFwd = cmd->forwardmove;
    g_LastBuiltCmd.store(cmd->command_number);
    g_Recorder.SetClientBoundaries(!SegmentRelay());
    g_Recorder.SetEndAtFinish(g_bTakeEndsAtFinish);
    g_LiveTimescale.store(LocalTimescale());

    // Start marker sent but no answer: the plugin isn't on this server.
    if (const unsigned long long t = g_RelayWaitSince.load(); t && GetTickCount64() > t + 2000) {
        g_RelayWaitSince.store(0);
        PushToast("No reply from mmr_segments.smx -- untick it in Controls if this server doesn't run it", COL_BAD);
    }
    if (g_Recorder.TakeEndedAtFinish())
        PushToast("Run finished -- the take ends at the finish line. F3 saves it", COL_GOOD);
    if (g_StartNotRestarted.exchange(false))
        PushToast("The timer didn't restart (dead, spectating, or blocked) -- this won't line up", COL_WARN);

    // Teleport to a checkpoint from before this take, a replay can't follow that.
    {
        static size_t seenUnknown = 0;
        const size_t unknown = g_Recorder.IsRecording() ? g_Recorder.UnknownTeleports() : 0;
        if (unknown > seenUnknown)
            PushToast("Teleported to a checkpoint from before this recording -- the replay won't follow it", COL_BAD);
        seenUnknown = unknown;
    }

    // A replay just ended: report how closely it followed the recording.
    {
        static bool wasPlaying = false;
        const bool playing = g_Recorder.IsPlaying();
        if (wasPlaying && !playing) {
            bool valid = false;
            const float drift = g_Recorder.PlaybackMaxDrift(valid);
            if (valid) {
                char buf[96];
                snprintf(buf, sizeof(buf), "Replay finished -- max drift %.2fu", drift);
                PushToast(buf, drift < 1.0f ? COL_GOOD : COL_WARN);
            }
        }
        wasPlaying = playing;
    }

    if (const int idx = LocalPlayerIndex(); idx > 0) g_LocalIndex.store(idx);

    // First command after a take/replay stops gets the end marker. Tracked by command
    // number so a repeated command keeps it.
    static RecordState s_lastState = STATE_IDLE;
    static int s_endCmd = 0;
    if (s_lastState != STATE_IDLE && g_Recorder.IsIdle() && SegmentRelay()) s_endCmd = cmd->command_number;

    // A start armed from the UI begins on this command for both the recorder and the plugin.
    int startNow = START_NONE;
    if (g_PendingStart.load() != START_NONE && GetTickCount64() >= g_PendingStartAtMs.load())
        startNow = g_PendingStart.exchange(START_NONE);
    // A new take is unsaved, it is not the active run.
    if (startNow == START_REC)  { g_Recorder.StartRecording(); g_CurrentActiveFile.clear(); }
    if (startNow == START_PLAY) g_Recorder.StartPlayback();

    // Before PlaybackTick, which can end the replay on this command.
    s_lastState = g_Recorder.GetState();

    // No plugin = no frozen-tick info, so a slowed take can't replay at 1x. Warn once.
    {
        static bool warned = false;
        if (!g_Recorder.IsRecording()) warned = false;
        else if (!warned && !SegmentRelay() && g_LiveTimescale.load() < 0.999f) {
            warned = true;
            PushToast("Timescale below 1x needs mmr_segments.smx -- this take won't replay right", COL_BAD);
        }
    }

    // Client-only: where this take began, so a replay can start from the same state.
    if (!SegmentRelay() && g_Recorder.IsRecording() && g_Recorder.NeedsRecordStart()) {
        ReplayState live{};
        int flags = 0;
        unsigned char interp = 0;
        if (ReadLocalState(live, flags, interp)) {
            const bool ground = (flags & FL_ONGROUND) != 0;
            g_Recorder.SetRecordStart(live, ground);
            const float sp = sqrtf(live.vel[0] * live.vel[0] + live.vel[1] * live.vel[1] + live.vel[2] * live.vel[2]);
            if (!ground || sp >= 1.0f)
                PushToast("Started while moving -- !r and stand still first, or the replay can't line up", COL_WARN);
        }
    }

    // Without the plugin: start on the first command where the player stands exactly
    // where the recording started.
    if (g_PlayWaitStart.load()) {
        ReplayState want{}, live{};
        bool wantGround = false, still = false;
        int flags = 0;
        unsigned char interp = 0;
        if (!g_Recorder.GetRecordStart(want, wantGround, still)) {
            g_PlayWaitStart.store(false);
        }
        else if (ReadLocalState(live, flags, interp)) {
            const float dx = live.pos[0] - want.pos[0], dy = live.pos[1] - want.pos[1], dz = live.pos[2] - want.pos[2];
            const float sp = sqrtf(live.vel[0] * live.vel[0] + live.vel[1] * live.vel[1] + live.vel[2] * live.vel[2]);
            if (sqrtf(dx * dx + dy * dy + dz * dz) < 0.1f && sp < 1.0f && ((flags & FL_ONGROUND) != 0) == wantGround) {
                g_PlayWaitStart.store(false);
                g_LastCmdApplySec = NowSeconds();
                g_Recorder.StartPlayback();
            }
        }
    }

    // Walk to start, then the assists: before recording, never during a replay or a walk.
    const bool walking = WalkToStartTick(cmd);
    if (!walking && !g_Recorder.IsPlaying() && (g_bNullBinds || g_bAutoStrafe || g_bSyncLimit || g_bSyncPerfect))
        ApplyInputAssists(cmd);

    // Key display capture, works with or without assists.
    {
        static int lastKeyCmd = -1;
        if (cmd->command_number != lastKeyCmd) {
            lastKeyCmd = cmd->command_number;
            g_SentButtons = cmd->buttons;
            g_SentSide = cmd->sidemove;
            g_SentFwd = cmd->forwardmove;
        }
    }

    if (g_Recorder.IsRecording()) {
        g_Recorder.RecordTick(cmd);
        if (startNow == START_REC) { cmd->impulse = MMR_IMPULSE_REC; g_RelayWaitSince.store(GetTickCount64()); }
    }
    else if (g_Recorder.IsPlaying()) {
        g_Recorder.PlaybackTick(cmd);
        if (startNow == START_PLAY) { cmd->impulse = MMR_IMPULSE_PLAY; g_RelayWaitSince.store(GetTickCount64()); }

        // Forcing view angles might be what causes the leftover playback jitter (index 20
        // isn't verified). Untick g_bForceViewAngles to test without it.
        // Timestamp each new command and measure the interval. The camera is set in EndScene now.
        static int lastCmdNum = -1;

        if (cmd->command_number != lastCmdNum) {
            lastCmdNum = cmd->command_number;

            double now = NowSeconds();
            double dt = now - g_LastCmdApplySec;

            // Smooth it and ignore junk (first command, alt-tab, map load).
            if (dt > 0.0005 && dt < 0.2)
                g_CmdIntervalSec = g_CmdIntervalSec * 0.9 + dt * 0.1;

            g_LastCmdApplySec = now;
        }
        return false;
    }
    else if (cmd->command_number == s_endCmd) {
        cmd->impulse = MMR_IMPULSE_END;
    }

    return result;
}

bool GetD3D9Device(void** pTable, size_t size) {
    if (!pTable) return false;
    HMODULE hD3D9 = GetModuleHandleA("d3d9.dll");
    if (!hD3D9) return false;
    typedef IDirect3D9* (WINAPI* Direct3DCreate9Fn)(UINT);
    Direct3DCreate9Fn pDirect3DCreate9 = (Direct3DCreate9Fn)GetProcAddress(hD3D9, "Direct3DCreate9");
    if (!pDirect3DCreate9) return false;
    IDirect3D9* pD3D = pDirect3DCreate9(D3D_SDK_VERSION);
    if (!pD3D) return false;
    IDirect3DDevice9* pDummyDevice = nullptr;
    D3DPRESENT_PARAMETERS d3dpp = {};
    d3dpp.Windowed = false;
    d3dpp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    d3dpp.hDeviceWindow = GetForegroundWindow();
    HRESULT dummyDeviceCreated = pD3D->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, d3dpp.hDeviceWindow, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &d3dpp, &pDummyDevice);
    if (dummyDeviceCreated != S_OK) {
        d3dpp.Windowed = !d3dpp.Windowed;
        dummyDeviceCreated = pD3D->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, d3dpp.hDeviceWindow, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &d3dpp, &pDummyDevice);
    }
    if (dummyDeviceCreated == S_OK) {
        memcpy(pTable, *reinterpret_cast<void***>(pDummyDevice), size);
        pDummyDevice->Release();
        pD3D->Release();
        return true;
    }
    pD3D->Release();
    return false;
}

DWORD WINAPI MainThread(LPVOID lpReserved) {
    if (MH_Initialize() != MH_OK) return FALSE;

    g_UnloadEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    while (!GetModuleHandleA("client.dll")) { Sleep(500); }
    while (!GetModuleHandleA("shaderapidx9.dll")) { Sleep(500); }
    while (!GetModuleHandleA("d3d9.dll")) { Sleep(500); }

    typedef void* (*CreateInterfaceFn)(const char* pName, int* pReturnCode);
    CreateInterfaceFn EngineFactory = (CreateInterfaceFn)GetProcAddress(GetModuleHandleA("engine.dll"), "CreateInterface");
    if (EngineFactory) {
        g_pEngineClient = EngineFactory("VEngineClient014", nullptr);
        if (!g_pEngineClient) g_pEngineClient = EngineFactory("VEngineClient013", nullptr);
    }

    // Keyboard focus, so hotkeys don't fire in chat. Optional.
    if (HMODULE vgui = GetModuleHandleA("vgui2.dll"))
        if (auto VguiFactory = (CreateInterfaceFn)GetProcAddress(vgui, "CreateInterface"))
            g_pVguiInput = VguiFactory("VGUI_Input005", nullptr);

    void* d3d9Device[119];
    if (GetD3D9Device(d3d9Device, sizeof(d3d9Device))) {
        MH_CreateHook(d3d9Device[42], &Hooked_EndScene, reinterpret_cast<void**>(&oEndScene));
    }

    CreateInterfaceFn ClientFactory = (CreateInterfaceFn)GetProcAddress(GetModuleHandleA("client.dll"), "CreateInterface");

    void* baseClient = nullptr;
    while (!baseClient) {
        baseClient = ClientFactory("VClient017", nullptr);
        if (!baseClient) Sleep(100);
    }

    // Entity list for the air check. Optional, the assist just stays off without it.
    InitGroundDetection(baseClient, ClientFactory("VClientEntityList003", nullptr));

    void** clientVTable = *(void***)baseClient;
    uint8_t* hudProcessInput = (uint8_t*)clientVTable[10];
    uint8_t* clientModeInst = nullptr;
    for (int i = 0; i < 50; i++) {
        if (hudProcessInput[i] == 0x48 && hudProcessInput[i + 1] == 0x8B && hudProcessInput[i + 2] == 0x0D) {
            clientModeInst = &hudProcessInput[i]; break;
        }
    }

    if (clientModeInst) {
        uint32_t relativeOffset = *(uint32_t*)(clientModeInst + 3);
        uintptr_t pClientModeGlobal = ((uintptr_t)clientModeInst + 7 + relativeOffset);
        void* pClientModeInstance = nullptr;
        while (!pClientModeInstance) {
            pClientModeInstance = *(void**)pClientModeGlobal;
            if (!pClientModeInstance) Sleep(100);
        }
        void** pClientModeVTable = *(void***)pClientModeInstance;
        MH_CreateHook(pClientModeVTable[21], &Hooked_CreateMove, reinterpret_cast<LPVOID*>(&oCreateMove));

        // No OverrideView hook: index 18 never got called and probing for the real one crashed.
    }

    // IPrediction [3] Update, [4] PreEntityPacketReceived, [5] PostEntityPacketReceived.
    // Detours pass args through untouched; ObserveServerUpdate bails if the data looks wrong.
    if (void* pred = ClientFactory("VClientPrediction001", nullptr)) {
        void** predVT = *(void***)pred;
        MH_CreateHook(predVT[3], &Hooked_PredUpdate, reinterpret_cast<LPVOID*>(&oPredUpdate));
        MH_CreateHook(predVT[4], &Hooked_PreEntityPacket, reinterpret_cast<LPVOID*>(&oPreEntityPacket));
        MH_CreateHook(predVT[5], &Hooked_PostEntityPacket, reinterpret_cast<LPVOID*>(&oPostEntityPacket));
    }

    MH_EnableHook(MH_ALL_HOOKS);

    // Event thread: reads the plugin's events file, never on the render thread.
    g_bEventRun.store(true);
    g_hEventThread = CreateThread(nullptr, 0, EventThreadMain, nullptr, 0, nullptr);

    g_hWindow = FindWindowA("Valve001", NULL);
    oWndProc = (WNDPROC)SetWindowLongPtr(g_hWindow, GWLP_WNDPROC, (LONG_PTR)WndProcHook);

    Beep(500, 200);
    Beep(700, 200);

    // Input is handled in WndProcHook now; just wait until the user unloads (END).
    WaitForSingleObject(g_UnloadEvent, INFINITE);

    g_bEventRun.store(false);
    if (g_hEventThread) {
        WaitForSingleObject(g_hEventThread, 2000);
        CloseHandle(g_hEventThread);
        g_hEventThread = NULL;
    }

    MH_DisableHook(MH_ALL_HOOKS);
    if (g_hWindow) SetWindowLongPtr(g_hWindow, GWLP_WNDPROC, (LONG_PTR)oWndProc);
    Sleep(200);

    if (g_bImGuiInit) {
        ImGui_ImplDX9_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }

    MH_Uninitialize();
    if (g_UnloadEvent) CloseHandle(g_UnloadEvent);
    FreeLibraryAndExitThread((HMODULE)lpReserved, 0);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, hModule, 0, nullptr);
    }
    return TRUE;
}
