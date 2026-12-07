#pragma once
#include "sdk.h"
#include <vector>
#include <string>
#include <atomic>
#include <mutex>
#include <cstddef>
#include <unordered_map>

// One recorded tick: the part of CUserCmd needed to re-simulate it.
// POD so chunks can be read/written in one go.
struct ReplayFrame {
    QAngle viewangles;
    float forwardmove;
    float sidemove;
    float upmove;
    int buttons;

    unsigned char impulse;
    unsigned char flags;   // FRAME_*; lives in what used to be padding (v7+)
    int weaponselect;
    int weaponsubtype;
    short mousedx;
    short mousedy;

    // random_seed is used by the server, without it the replay slowly drifts.
    int random_seed;

    // Captured at record time. command_number = one frame per command (skips prediction
    // re-runs), tick_count = real duration. Not written back on playback.
    int command_number;
    int tick_count;
};

// A command shavit's timescale froze (relayed by mmr.sp / mmr_segments.sp).
// Kept in the recording, skipped on replay so it plays at normal speed. See ServerFrozen.
enum : unsigned char {
    FRAME_SKIP = 1,
};

// Normal    : record straight through
// Segmented : checkpoint/branch workflow
// TAS       : same thing, just a label. Every mode replays at 1x.
enum RecordMode : unsigned char {
    MODE_NORMAL = 0,
    MODE_SEGMENTED = 1,
    MODE_TAS = 2
};

enum RecordState {
    STATE_IDLE,
    STATE_RECORDING,
    STATE_PLAYING
};

// A node in the branch tree. "chunk" = frames between the parent checkpoint and this
// one. Root (index 0, id 0) is the run start with an empty chunk.
// Re-recording from an older checkpoint makes a new branch, the old one is kept.
struct BranchNode {
    int id;                          // 0 = start; checkpoints are 1..N in save order
    int parent;                      // index into the node vector, -1 for root
    std::vector<ReplayFrame> chunk;  // frames from parent checkpoint to this one
};

// Per-node snapshot for the graph UI (taken under lock).
struct GraphNodeView {
    int    id;
    int    parent;       // index into the snapshot vector
    size_t chunkFrames;
    int    depth;        // distance from root, for x layout
    bool   onActivePath; // part of root..current chain
    bool   isCurrent;
};

// One-shot status snapshot for the HUD (also taken under lock).
struct RecorderStatus {
    RecordState state;
    size_t activeFrames;     // length of the active path (the "run")
    size_t totalFrames;      // every frame held across all branches
    size_t checkpointCount;  // saved checkpoints, excludes the start node
    int    currentId;        // id of the current checkpoint (0 = start)
    size_t nodeCount;        // total nodes incl. start
    size_t playbackTick;
    size_t playbackLen;
    size_t recordAnomalies;  // dropped commands seen (backfilled to stay tick-exact)
    size_t recordUnfilled;   // subset too large to backfill = a genuine hole (redo)
    size_t frozenFrames;     // on the active path, frozen by a timescale below 1 (not played)
};

#pragma pack(push, 1)
struct ReplayFileHeader {
    char     magic[4];        // "MMR1"
    unsigned int version;     // REPLAY_FILE_VERSION
    unsigned int nodeCount;   // BranchNode records that follow (incl. start)
    int          current;     // index of current node at save time
    int          nextId;      // next checkpoint id to hand out
    unsigned char mode;       // RecordMode
    float    recordTimescale; // informational; written as 1.0 since v7 (a run can vary it)
    unsigned int tailCount;   // frames in the in-progress chunk (m_RecordBuf)
    unsigned char reserved[3];
};
#pragma pack(pop)

static const char         REPLAY_FILE_MAGIC[4] = { 'M', 'M', 'R', '1' };

// v6: optional state block after the frames:
//   u32 stateCount,     stateCount * { float pos[3]; float vel[3]; }
//   u32 nodeStateCount, nodeStateCount * { float pos[3]; float vel[3]; float ang[2]; }
// At the end so v5 readers still work; v5 files load without it.
// v7: ReplayFrame::flags is used now. Older files had junk there, so it's cleared on load.
static const unsigned int REPLAY_FILE_VERSION = 7;
static const unsigned int REPLAY_FILE_VERSION_MIN = 5;

// The plugin writes these byte for byte, so the layout is part of the file format.
// Fail the build if padding ever changes. (`flags` + 2 padding bytes after `impulse`.)
static_assert(sizeof(ReplayFrame) == 56, "ReplayFrame layout changed -- old recordings will not load");
static_assert(offsetof(ReplayFrame, weaponselect) == 32, "padding after impulse changed");
static_assert(offsetof(ReplayFrame, flags) == 29, "flags must sit in the old padding");
static_assert(offsetof(ReplayFrame, mousedx) == 40, "ReplayFrame layout changed");
static_assert(offsetof(ReplayFrame, random_seed) == 44, "ReplayFrame layout changed");
static_assert(sizeof(ReplayFileHeader) == 32, "ReplayFileHeader layout changed");

// Per-tick authoritative state from the server (v6 state block).
struct ReplayState {
    float pos[3];
    float vel[3];
};

// Client-only boundary detection counters (see MovementRecorder::ObserveServerState).
struct DetectStats {
    size_t teleports;   // teleports seen while recording
    size_t joined;      // matched to a recorded checkpoint and spliced in
    size_t unmatched;   // no recorded state fits, counted as part of the run
    size_t ambiguous;   // matched, but another state was nearly as close
};

// Per-node end state, so checkpoint teleports survive a save/reload.
struct NodeState {
    float pos[3];
    float vel[3];
    float ang[2];
};

// Where a run starts and its first frame's angles.
struct RunStart {
    float pos[3];
    float vel[3];
    float ang[2];   // pitch, yaw
    bool  ground;
};

// Route block after the empty v6 state block; older builds just stop before it.
//   "ROUT", u32 ver, u8 hasStart, u8 ground, u8 pad[2], float pos[3], vel[3], ang[2],
//   u32 count, count * float[3] (NaN = unknown)
static const char         ROUTE_TAG[4] = { 'R', 'O', 'U', 'T' };
static const unsigned int ROUTE_VERSION = 1;

class MovementRecorder {
private:
    // Branch tree. m_Nodes[0] is the start node. m_RecordBuf is the chunk being recorded
    // after m_Current; saving a checkpoint turns it into a new child node.
    std::vector<BranchNode> m_Nodes;
    std::vector<ReplayFrame> m_RecordBuf;
    int m_Current; // index into m_Nodes the player is currently recording from
    int m_NextId;  // next checkpoint id

    // Built when playback starts. Read under m_Mtx since Play/Clear can rebuild it mid-replay.
    std::vector<ReplayFrame> m_PlaybackFrames;
    std::atomic<size_t>      m_PlaybackTick;

    std::atomic<RecordState> m_State;

    // Guards m_Nodes / m_RecordBuf / m_Current / m_NextId.
    std::mutex m_Mtx;

    // Timing state (not saved):
    //  - m_LastRecCmdNum skips prediction re-runs
    //  - m_LastRecTick / m_HaveLastTick: dropped ticks are filled with the last input,
    //    extra commands in one tick collapse to the latest
    //  - m_TickReliable: set once tick_count advances, until then one frame per command
    //  - m_RecordAnomalies: filled ticks in this take
    //  - m_LastPlayCmdNum / m_PlayStarted: one playback frame per command
    int    m_LastRecCmdNum;
    int    m_LastRecTick;
    bool   m_HaveLastTick;
    bool   m_TickReliable;
    size_t m_RecordAnomalies;
    size_t m_RecordUnfilled;

    // Mirror of shavit's checkpoint list: slot (index - 1) -> node index, or -1.
    std::vector<int> m_CpNodes;
    size_t m_UnknownTeleports;

    size_t SplitPoint_locked(int afterCmd) const;
    void   ResumeAfterSplit_locked();

    // Client-only boundaries (see ObserveServerState).
    std::atomic<bool> m_ClientBoundaries{ false };
    std::unordered_map<int, ReplayState> m_CmdState;   // authoritative post-state, by command
    int         m_FirstRecCmd;
    bool        m_HaveObs;
    int         m_ObsAck;
    ReplayState m_ObsState;
    DetectStats m_Detect;
    bool        m_RecStartValid, m_RecStartGround;
    ReplayState m_RecStart;

    // Replay drift, against the recorded state of each frame.
    std::vector<ReplayState>   m_PlaybackStates;
    std::vector<unsigned char> m_PlaybackStateValid;
    std::atomic<int> m_PlayStartCmd{ -1 };
    float m_PlayMaxDrift;
    bool  m_PlayDriftValid;

    bool FindCmd_locked(int cmd, int& node, size_t& off) const;
    int  SplitNodeAfter_locked(int node, size_t off);
    bool Splice_locked(int firstNewCmd, int checkpointCmd);
    void ResetClientState_locked();
    int    m_LastPlayCmdNum;
    int    m_LastPlayTick;
    bool   m_PlayStarted;

    RecordMode m_Mode;

    // Tree holds a take recorded this session (not loaded), so late frozen-command relays
    // still belong to it.
    bool m_LiveTake;

    // Timer finished on m_FinishCmd. A save or teleport after it clears this.
    bool m_Finished;
    int  m_FinishCmd;
    std::atomic<bool> m_EndAtFinish{ true };      // always on in this build, see ServerFinish
    std::atomic<bool> m_EndedAtFinish{ false };   // a restart just ended the take there

    void TrimAfterFinish_locked();

    // Tick-absolute mode: frames are indexed by tick_count instead of command count, so
    // replay doesn't depend on fps/cl_cmdrate matching the recording. Two commands in one
    // tick collapse, skipped ticks land in the right slot, prediction re-runs dedupe for free.
    // Falls back to command counting if tick_count isn't reliable.
    bool m_TickAbsolute;
    int  m_RecBaseTick;
    bool m_HaveRecBase;
    int  m_PlayBaseTick;
    bool m_HavePlayBase;

    // v6 state block from the file. Empty for v5 files or client-side recordings.
    std::vector<ReplayState> m_FrameStates;
    std::vector<NodeState>   m_NodeStates;

    // Start point and route of the active path, 3 floats per played frame.
    bool               m_RunStartValid = false;
    RunStart           m_RunStart{};
    std::vector<float> m_Route;
    bool               m_RouteUnsaved = false;   // learned from a replay, not saved yet
    std::atomic<int>   m_RouteVer{ 0 };
    void BuildRoute_locked();
    void ClearRoute_locked();

    // Picking up the route while replaying a run that has none.
    bool               m_Learn = false;
    std::vector<float> m_LearnPts;
    size_t             m_LearnPlayed = 0;
    void FinishLearn_locked();

    void ApplyFrame(CUserCmd* cmd, const ReplayFrame& frame);
    int  FindNodeById_locked(int id) const;
    void AssemblePath_locked(std::vector<ReplayFrame>& out) const;
    size_t ActiveFrames_locked(size_t* frozen = nullptr) const;

public:
    MovementRecorder();

    RecordState GetState() { return m_State.load(std::memory_order_relaxed); }
    bool IsRecording() { return m_State.load(std::memory_order_relaxed) == STATE_RECORDING; }
    bool IsPlaying() { return m_State.load(std::memory_order_relaxed) == STATE_PLAYING; }
    bool IsIdle() { return m_State.load(std::memory_order_relaxed) == STATE_IDLE; }

    RecordMode GetMode() { return m_Mode; }
    void       SetMode(RecordMode mode) { m_Mode = mode; }

    // Tick-absolute addressing (see m_TickAbsolute). Cannot be changed mid-take.
    bool GetTickAbsolute() { return m_TickAbsolute; }
    void SetTickAbsolute(bool b) { if (IsIdle()) m_TickAbsolute = b; }

    RecorderStatus GetStatus();
    void           GetGraph(std::vector<GraphNodeView>& out, int& currentIdx);

    // --- record / play ---------------------------------------------------
    void StartRecording();
    void StopRecording();
    void ClearRecording();
    void RecordTick(CUserCmd* cmd);

    void StartPlayback();
    void StopPlayback();
    void PlaybackTick(CUserCmd* cmd);

    // Angles of this playback frame and the next, so the camera can interpolate per
    // rendered frame. Locked, called from the render thread.
    bool GetPlaybackViewAngles(QAngle& cur, QAngle& next);

    // --- checkpoints / branches (Shavit-style binds) ---------------------
    size_t SaveCheckpoint();   // [1] freeze chunk into a new child, become current
    bool   TeleportCurrent();  // [2] retry: drop the in-progress chunk, stay at current
    bool   NextCheckpoint();   // [3] go to checkpoint id+1, record a fresh branch there
    bool   PrevCheckpoint();   // [4] go to checkpoint id-1 (floor = start)
    bool   SelectNode(int idx);// menu/graph click: make a node current (drops in-progress)

    // --- server boundaries (plugin) ---
    // The plugin relays every save/teleport/restart with the last command the server ran.
    // The split goes between afterCmd and afterCmd + 1, and can be done whenever the event
    // arrives since every frame has its command_number.
    void   ServerSave(int afterCmd, int shavitIndex, bool overflow);
    void   ServerTeleport(int afterCmd, int shavitIndex);
    void   ServerDelete(int shavitIndex, bool cleared);
    void   ServerRestart(int afterCmd);
    // Commands firstCmd + i (bit i of mask, i < count) were frozen by the timescale.
    // Kept in the recording, dropped on replay.
    void   ServerFrozen(int firstCmd, unsigned int mask, int count);
    // Timer finished on the command after afterCmd. A restart, Stop or Play after that
    // ends the take at the finish.
    void   ServerFinish(int afterCmd);
    void   SetEndAtFinish(bool on) { m_EndAtFinish.store(on); }
    // True once, after a restart ended the take at its finish.
    bool   TakeEndedAtFinish() { return m_EndedAtFinish.exchange(false); }
    // Teleports to a checkpoint not in this recording. Non-zero = can't replay past it.
    size_t UnknownTeleports() { std::lock_guard<std::mutex> lk(m_Mtx); return m_UnknownTeleports; }

    // --- client-only boundaries (no plugin) ---
    // The client never sees a save, but every server update has the last finished command,
    // the real state after it and a teleport flag. A teleport's chunk starts right after
    // the previous update's command; the restored checkpoint is worked out from the first
    // state after the teleport and matched against the recorded states.
    void SetClientBoundaries(bool on) { m_ClientBoundaries.store(on); }
    // Returns true and fills `log` when the update was a teleport worth recording.
    bool ObserveServerState(int ackCmd, const ReplayState& s, bool onGround, bool teleported,
                            bool gap, float dt, char* log, size_t logLen);
    DetectStats GetDetectStats() { std::lock_guard<std::mutex> lk(m_Mtx); return m_Detect; }

    // Where the recording started, so a replay can begin from the same state.
    void SetRecordStart(const ReplayState& s, bool onGround);
    bool NeedsRecordStart();
    bool GetRecordStart(ReplayState& s, bool& onGround, bool& still);

    // Biggest distance between replay and recording on the same frame (known states only).
    float PlaybackMaxDrift(bool& valid) {
        std::lock_guard<std::mutex> lk(m_Mtx);
        valid = m_PlayDriftValid;
        return m_PlayMaxDrift;
    }

    // --- start point / route ---------------------------------------------
    bool GetRunStart(RunStart& out);
    int  RouteVersion() { return m_RouteVer.load(); }   // changes when start or route does
    void GetRoute(std::vector<float>& out);             // empty unless it fits the active path
    bool RouteUnsaved() { std::lock_guard<std::mutex> lk(m_Mtx); return m_RouteUnsaved; }

    // --- persistence -----------------------------------------------------
    bool SaveToFile(const std::string& filename);
    bool LoadFromFile(const std::string& filename);
};

extern MovementRecorder g_Recorder;
