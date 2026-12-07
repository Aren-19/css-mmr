#include "MovementRecorder.h"
#include <fstream>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>

MovementRecorder g_Recorder;

// Biggest command gap we fill with the last input. Small gaps are fps hitches; bigger
// ones are real breaks (pause, alt-tab, map change) and get flagged, not filled.
static const int MAX_TICK_FILL = 128;   // ticks (~1.3s at 100 tick)

MovementRecorder::MovementRecorder() {
    m_State.store(STATE_IDLE, std::memory_order_relaxed);
    m_PlaybackTick.store(0, std::memory_order_relaxed);
    m_Current = 0;
    m_NextId = 1;
    m_Mode = MODE_NORMAL;
    m_LiveTake = false;
    m_Finished = false;
    m_FinishCmd = 0;
    m_LastRecCmdNum = -1;
    m_LastRecTick = 0;
    m_HaveLastTick = false;
    m_TickReliable = false;
    m_RecordAnomalies = 0;
    m_RecordUnfilled = 0;
    m_UnknownTeleports = 0;
    m_HaveObs = false;
    m_ObsAck = 0;
    m_ObsState = ReplayState{};
    m_PlayMaxDrift = 0.0f;
    m_PlayDriftValid = false;
    ResetClientState_locked();   // nothing else can hold a reference yet
    m_LastPlayCmdNum = 0;
    m_LastPlayTick = 0;
    m_PlayStarted = false;
    m_TickAbsolute = true;   // see header
    m_RecBaseTick = 0;
    m_HaveRecBase = false;
    m_PlayBaseTick = 0;
    m_HavePlayBase = false;

    // Always keep a start node so the tree is never empty.
    m_Nodes.push_back(BranchNode{ 0, -1, {} });
}

// --- Internal helpers (caller holds m_Mtx) ---
int MovementRecorder::FindNodeById_locked(int id) const {
    for (int i = 0; i < (int)m_Nodes.size(); ++i)
        if (m_Nodes[i].id == id) return i;
    return -1;
}

void MovementRecorder::AssemblePath_locked(std::vector<ReplayFrame>& out) const {
    out.clear();
    // Walk current -> root, then concatenate root -> current.
    std::vector<int> chain;
    int n = m_Current;
    while (n >= 0) { chain.push_back(n); n = m_Nodes[n].parent; }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const auto& node = m_Nodes[*it];
        out.insert(out.end(), node.chunk.begin(), node.chunk.end());
    }
    // Append whatever is being recorded after the current checkpoint.
    out.insert(out.end(), m_RecordBuf.begin(), m_RecordBuf.end());
}

// Frames a replay plays on the active path; frozen ones are counted separately.
size_t MovementRecorder::ActiveFrames_locked(size_t* frozen) const {
    size_t total = 0, skip = 0;
    auto count = [&](const std::vector<ReplayFrame>& v) {
        for (const auto& f : v) (f.flags & FRAME_SKIP) ? ++skip : ++total;
    };
    for (int n = m_Current; n >= 0; n = m_Nodes[n].parent) count(m_Nodes[n].chunk);
    count(m_RecordBuf);
    if (frozen) *frozen = skip;
    return total;
}

// --- Status / graph snapshots ---
RecorderStatus MovementRecorder::GetStatus() {
    std::lock_guard<std::mutex> lk(m_Mtx);
    RecorderStatus s{};
    s.state = m_State.load(std::memory_order_relaxed);
    s.activeFrames = ActiveFrames_locked(&s.frozenFrames);
    size_t total = 0;
    for (const auto& node : m_Nodes) total += node.chunk.size();
    s.totalFrames = total + m_RecordBuf.size();
    s.checkpointCount = m_Nodes.size() - 1; // exclude start
    s.currentId = m_Nodes[m_Current].id;
    s.nodeCount = m_Nodes.size();
    s.playbackTick = m_PlaybackTick.load(std::memory_order_relaxed);
    s.playbackLen = m_PlaybackFrames.size();
    s.recordAnomalies = m_RecordAnomalies;
    s.recordUnfilled = m_RecordUnfilled;
    return s;
}

void MovementRecorder::GetGraph(std::vector<GraphNodeView>& out, int& currentIdx) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    out.clear();
    out.reserve(m_Nodes.size());

    // Mark the active path (current -> root).
    std::vector<char> active(m_Nodes.size(), 0);
    int n = m_Current;
    while (n >= 0) { active[n] = 1; n = m_Nodes[n].parent; }

    for (int i = 0; i < (int)m_Nodes.size(); ++i) {
        int depth = 0;
        int p = m_Nodes[i].parent;
        while (p >= 0) { depth++; p = m_Nodes[p].parent; }

        GraphNodeView v{};
        v.id = m_Nodes[i].id;
        v.parent = m_Nodes[i].parent;
        v.chunkFrames = m_Nodes[i].chunk.size();
        v.depth = depth;
        v.onActivePath = active[i] != 0;
        v.isCurrent = (i == m_Current);
        out.push_back(v);
    }
    currentIdx = m_Current;
}

// --- Record / play ---
void MovementRecorder::StartRecording() {
    {
        std::lock_guard<std::mutex> lk(m_Mtx);
        m_Nodes.clear();
        m_Nodes.push_back(BranchNode{ 0, -1, {} }); // fresh start node
        m_RecordBuf.clear();
        // Reserve room up front so the buffer doesn't reallocate mid-run (that stall can
        // drop a command). ~22 min at 100 tick, grows if needed.
        m_RecordBuf.reserve(1u << 17);
        m_Current = 0;
        m_NextId = 1;
        m_LastRecCmdNum = -1;
        m_HaveLastTick = false;
        m_HaveRecBase = false;   // new chunk -> new tick base
        m_TickReliable = false;
        m_RecordAnomalies = 0;
        m_RecordUnfilled = 0;
        m_CpNodes.clear();        // indices from an earlier recording mean nothing
        m_UnknownTeleports = 0;
        m_LiveTake = true;
        m_Finished = false;
        ResetClientState_locked();
        ClearRoute_locked();
    }
    m_PlaybackTick.store(0, std::memory_order_relaxed);
    m_State.store(STATE_RECORDING, std::memory_order_release);
}

void MovementRecorder::StopRecording() {
    {
        std::lock_guard<std::mutex> lk(m_Mtx);
        if (m_State.load(std::memory_order_acquire) == STATE_RECORDING) {
            TrimAfterFinish_locked();   // a finished run ends at the finish line
            BuildRoute_locked();
        }
    }
    m_State.store(STATE_IDLE, std::memory_order_release);
}

void MovementRecorder::ClearRecording() {
    m_State.store(STATE_IDLE, std::memory_order_release);
    std::lock_guard<std::mutex> lk(m_Mtx);
    m_Nodes.clear();
    m_Nodes.push_back(BranchNode{ 0, -1, {} });
    m_RecordBuf.clear();
    m_PlaybackFrames.clear();
    m_Current = 0;
    m_NextId = 1;
    m_LastRecCmdNum = -1;
    m_HaveLastTick = false;
    m_HaveRecBase = false;   // new chunk -> new tick base
    m_TickReliable = false;
    m_RecordAnomalies = 0;
    m_RecordUnfilled = 0;
    m_CpNodes.clear();
    m_UnknownTeleports = 0;
    m_LiveTake = false;
    m_Finished = false;
    ResetClientState_locked();
    ClearRoute_locked();
    m_PlaybackTick.store(0, std::memory_order_relaxed);
}

void MovementRecorder::RecordTick(CUserCmd* cmd) {
    if (m_State.load(std::memory_order_acquire) != STATE_RECORDING || !cmd) return;

    ReplayFrame frame{};   // zeroed: flags, and padding that reaches the file
    frame.viewangles = cmd->viewangles;
    frame.forwardmove = cmd->forwardmove;
    frame.sidemove = cmd->sidemove;
    frame.upmove = cmd->upmove;
    frame.buttons = cmd->buttons;
    frame.impulse = cmd->impulse;
    frame.weaponselect = cmd->weaponselect;
    frame.weaponsubtype = cmd->weaponsubtype;
    frame.mousedx = cmd->mousedx;
    frame.mousedy = cmd->mousedy;
    frame.random_seed = cmd->random_seed;
    frame.command_number = cmd->command_number;
    frame.tick_count = cmd->tick_count;

    std::lock_guard<std::mutex> lk(m_Mtx);
    // A restart can end the take from the event thread between the check and the lock.
    if (m_State.load(std::memory_order_acquire) != STATE_RECORDING) return;

    if (m_FirstRecCmd < 0) m_FirstRecCmd = cmd->command_number;

    // tick_count is trusted once it has been seen advancing.
    if (m_HaveLastTick && cmd->tick_count > m_LastRecTick) m_TickReliable = true;

    // Tick-absolute path (see header): put the frame at its tick offset.
    if (m_TickAbsolute && m_TickReliable) {
        if (!m_HaveRecBase) {
            m_RecBaseTick = cmd->tick_count;
            m_HaveRecBase = true;
        }

        long long off = (long long)cmd->tick_count - (long long)m_RecBaseTick;

        // Tick before our base or a crazy jump = tick_count is off, use the command-count path.
        if (off >= 0 && off < 2000000) {
            size_t idx = (size_t)off;

            if (idx < m_RecordBuf.size()) {
                // Same tick again (prediction re-run or two commands in one tick): keep the latest.
                m_RecordBuf[idx] = frame;
            }
            else {
                // Fill skipped ticks with the last input, like the server does for choked ticks.
                if (!m_RecordBuf.empty()) {
                    size_t gap = idx - m_RecordBuf.size();
                    if (gap > 0) {
                        m_RecordAnomalies += gap;
                        if (gap <= MAX_TICK_FILL) {
                            const ReplayFrame hold = m_RecordBuf.back();
                            m_RecordBuf.resize(idx, hold);
                        }
                        else {
                            m_RecordUnfilled += gap;
                            m_RecordBuf.resize(idx, m_RecordBuf.back());
                        }
                    }
                }
                m_RecordBuf.push_back(frame);
            }

            m_LastRecCmdNum = cmd->command_number;
            m_LastRecTick = cmd->tick_count;
            m_HaveLastTick = true;
            return;
        }
    }

    // ---- command-count path (fallback) ----
    // One frame per command, prediction re-runs recorded once.
    if (cmd->command_number == m_LastRecCmdNum) return;

    // A jump in command_number means CreateMove missed commands (fps hitch). Left as a
    // hole, every later input plays one tick early and the run desyncs. So fill the gap
    // with the last input, same as the server does. Branch changes reset m_LastRecCmdNum
    // to -1 so a jump across a teleport isn't filled.
    if (m_LastRecCmdNum >= 0 && !m_RecordBuf.empty()) {
        int gap = cmd->command_number - m_LastRecCmdNum;   // 1 when nothing missed
        if (gap > 1) {
            int fill = gap - 1;
            m_RecordAnomalies += (size_t)fill;
            if (fill <= MAX_TICK_FILL) {
                // copy first: push_back may reallocate and invalidate .back()
                const ReplayFrame hold = m_RecordBuf.back();
                for (int i = 0; i < fill; ++i) m_RecordBuf.push_back(hold);
            }
            else {
                // Real break (pause/map change): flag it, don't fill it, keep recording.
                m_RecordUnfilled += (size_t)fill;
            }
        }
    }

    m_LastRecCmdNum = cmd->command_number;
    m_LastRecTick = cmd->tick_count;
    m_HaveLastTick = true;
    m_RecordBuf.push_back(frame);
}

void MovementRecorder::StartPlayback() {
    {
        std::lock_guard<std::mutex> lk(m_Mtx);
        AssemblePath_locked(m_PlaybackFrames);

        // Skip commands the timescale froze, so the run plays at normal speed.
        m_PlaybackFrames.erase(std::remove_if(m_PlaybackFrames.begin(), m_PlaybackFrames.end(),
            [](const ReplayFrame& f) { return (f.flags & FRAME_SKIP) != 0; }), m_PlaybackFrames.end());

        const size_t n = m_PlaybackFrames.size();
        m_PlaybackStates.assign(n, ReplayState{});
        m_PlaybackStateValid.assign(n, 0);
        for (size_t i = 0; i < n; ++i) {
            auto it = m_CmdState.find(m_PlaybackFrames[i].command_number);
            if (it != m_CmdState.end()) { m_PlaybackStates[i] = it->second; m_PlaybackStateValid[i] = 1; }
        }
        m_PlayMaxDrift = 0.0f;
        m_PlayDriftValid = false;

        m_Learn = n > 0 && m_Route.size() != 3 * n;
        m_LearnPts.assign(m_Learn ? 3 * n : 0, std::numeric_limits<float>::quiet_NaN());
        m_LearnPlayed = 0;
    }
    m_PlayStartCmd.store(-1);
    if (m_PlaybackFrames.empty()) return;
    m_PlaybackTick.store(0, std::memory_order_relaxed);
    m_PlayStarted = false;
    m_HavePlayBase = false;
    m_LastPlayCmdNum = 0;
    m_LastPlayTick = 0;
    m_State.store(STATE_PLAYING, std::memory_order_release);
}

void MovementRecorder::StopPlayback() {
    m_State.store(STATE_IDLE, std::memory_order_release);
    m_PlaybackTick.store(0, std::memory_order_relaxed);
}

void MovementRecorder::PlaybackTick(CUserCmd* cmd) {
    if (m_State.load(std::memory_order_acquire) != STATE_PLAYING || !cmd) return;
    std::lock_guard<std::mutex> lk(m_Mtx);   // see GetPlaybackViewAngles

    // One recorded frame per new live command (prediction re-runs reuse it).
    // Keep fps_max / cl_cmdrate / cl_updaterate the same as when recording.
    size_t tick = m_PlaybackTick.load(std::memory_order_relaxed);

    // Tick-absolute path (see header): frame index = ticks since playback started.
    if (m_TickAbsolute && m_TickReliable) {
        if (!m_HavePlayBase) {
            m_PlayBaseTick = cmd->tick_count;
            m_HavePlayBase = true;
        }

        long long off = (long long)cmd->tick_count - (long long)m_PlayBaseTick;

        if (off >= 0 && off < 2000000) {
            tick = (size_t)off;
            m_PlaybackTick.store(tick, std::memory_order_relaxed);
            m_PlayStarted = true;
            m_LastPlayCmdNum = cmd->command_number;

            if (tick >= m_PlaybackFrames.size()) {
                StopPlayback();
                return;
            }

            if (m_PlayStartCmd.load() < 0) m_PlayStartCmd.store(cmd->command_number - (int)tick);
            ApplyFrame(cmd, m_PlaybackFrames[tick]);
            if (tick + 1 > m_LearnPlayed) m_LearnPlayed = tick + 1;
            return;
        }
        // tick_count is off, fall back to command counting.
    }

    // ---- original command-count path (fallback) ----
    if (m_PlayStarted && cmd->command_number != m_LastPlayCmdNum) {
        tick += 1;
        m_PlaybackTick.store(tick, std::memory_order_relaxed);
    }
    m_PlayStarted = true;
    m_LastPlayCmdNum = cmd->command_number;

    if (tick >= m_PlaybackFrames.size()) {
        StopPlayback();
        return;
    }

    if (m_PlayStartCmd.load() < 0) m_PlayStartCmd.store(cmd->command_number - (int)tick);
    ApplyFrame(cmd, m_PlaybackFrames[tick]);
    if (tick + 1 > m_LearnPlayed) m_LearnPlayed = tick + 1;
}

// Only input fields are restored. command_number / tick_count belong to the engine.
void MovementRecorder::ApplyFrame(CUserCmd* cmd, const ReplayFrame& frame) {
    cmd->viewangles = frame.viewangles;
    cmd->forwardmove = frame.forwardmove;
    cmd->sidemove = frame.sidemove;
    cmd->upmove = frame.upmove;
    cmd->buttons = frame.buttons;
    // 237-239 are mmr's start/end markers (see mmr_segments.sp). Never recorded, and a
    // replay can't send one even from an edited file.
    cmd->impulse = (frame.impulse >= 237 && frame.impulse <= 239) ? 0 : frame.impulse;
    cmd->weaponselect = frame.weaponselect;
    cmd->weaponsubtype = frame.weaponsubtype;
    cmd->mousedx = frame.mousedx;
    cmd->mousedy = frame.mousedy;
    cmd->random_seed = frame.random_seed;
}

bool MovementRecorder::GetPlaybackViewAngles(QAngle& cur, QAngle& next) {
    if (m_State.load(std::memory_order_acquire) != STATE_PLAYING) return false;

    // Render thread. Play or Clear Memory can rebuild/empty m_PlaybackFrames meanwhile.
    std::lock_guard<std::mutex> lk(m_Mtx);
    size_t t = m_PlaybackTick.load(std::memory_order_relaxed);
    if (t >= m_PlaybackFrames.size()) return false;

    cur = m_PlaybackFrames[t].viewangles;
    next = (t + 1 < m_PlaybackFrames.size()) ? m_PlaybackFrames[t + 1].viewangles : cur;
    return true;
}

// --- Checkpoints / branches ---
// [1] Save    : current chunk becomes a new child node. Saving after going back
//               makes a new branch, the old one stays.
// [2] Teleport: drop the current chunk, stay on the current node (retry).
// [3] Next    : go to checkpoint id+1 and record a new branch from there.
// [4] Prev    : go to checkpoint id-1 (start node id 0 is the floor).
size_t MovementRecorder::SaveCheckpoint() {
    std::lock_guard<std::mutex> lk(m_Mtx);
    BranchNode node;
    node.id = m_NextId++;
    node.parent = m_Current;
    node.chunk = std::move(m_RecordBuf);
    m_RecordBuf.clear();
    m_LastRecCmdNum = -1;
    m_HaveLastTick = false;
    m_HaveRecBase = false;   // new chunk -> new tick base
    m_Nodes.push_back(std::move(node));
    m_Current = (int)m_Nodes.size() - 1;
    return (size_t)m_Nodes[m_Current].id;
}

bool MovementRecorder::TeleportCurrent() {
    std::lock_guard<std::mutex> lk(m_Mtx);
    m_RecordBuf.clear();
    m_LastRecCmdNum = -1;
    m_HaveLastTick = false;
    m_HaveRecBase = false;   // new chunk -> new tick base
    return true;
}

bool MovementRecorder::NextCheckpoint() {
    std::lock_guard<std::mutex> lk(m_Mtx);
    int target = FindNodeById_locked(m_Nodes[m_Current].id + 1);
    if (target < 0) return false;
    m_Current = target;
    m_RecordBuf.clear();
    m_LastRecCmdNum = -1;
    m_HaveLastTick = false;
    m_HaveRecBase = false;   // new chunk -> new tick base
    ++m_RouteVer;
    return true;
}

bool MovementRecorder::PrevCheckpoint() {
    std::lock_guard<std::mutex> lk(m_Mtx);
    // Don't go below checkpoint 1. If already there, just drop the current take so the
    // revert lands on that checkpoint's frame.
    int targetId = m_Nodes[m_Current].id - 1;
    if (targetId < 1) targetId = 1;
    int target = FindNodeById_locked(targetId);
    if (target < 0) return false; // no checkpoints saved yet
    m_Current = target;
    m_RecordBuf.clear();
    m_LastRecCmdNum = -1;
    m_HaveLastTick = false;
    m_HaveRecBase = false;   // new chunk -> new tick base
    ++m_RouteVer;
    return true;
}

bool MovementRecorder::SelectNode(int idx) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (idx < 0 || idx >= (int)m_Nodes.size()) return false;
    m_Current = idx;
    m_RecordBuf.clear();
    m_LastRecCmdNum = -1;
    m_HaveLastTick = false;
    m_HaveRecBase = false;   // new chunk -> new tick base
    ++m_RouteVer;
    return true;
}

// --- Saving / loading (whole tree) ---
bool MovementRecorder::SaveToFile(const std::string& filename) {
    std::lock_guard<std::mutex> lk(m_Mtx);

    // Nothing recorded yet (only the empty start node) -> don't write a file.
    if (m_Nodes.size() <= 1 && m_RecordBuf.empty()) return false;

    std::ofstream file(filename, std::ios::binary);
    if (!file.is_open()) return false;

    ReplayFileHeader hdr{};
    hdr.magic[0] = REPLAY_FILE_MAGIC[0];
    hdr.magic[1] = REPLAY_FILE_MAGIC[1];
    hdr.magic[2] = REPLAY_FILE_MAGIC[2];
    hdr.magic[3] = REPLAY_FILE_MAGIC[3];
    hdr.version = REPLAY_FILE_VERSION;
    hdr.nodeCount = (unsigned int)m_Nodes.size();
    hdr.current = m_Current;
    hdr.nextId = m_NextId;
    hdr.mode = (unsigned char)m_Mode;
    hdr.recordTimescale = 1.0f;
    hdr.tailCount = (unsigned int)m_RecordBuf.size();
    file.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));

    for (const auto& node : m_Nodes) {
        int id = node.id;
        int parent = node.parent;
        unsigned int count = (unsigned int)node.chunk.size();
        file.write(reinterpret_cast<const char*>(&id), sizeof(id));
        file.write(reinterpret_cast<const char*>(&parent), sizeof(parent));
        file.write(reinterpret_cast<const char*>(&count), sizeof(count));
        if (count)
            file.write(reinterpret_cast<const char*>(node.chunk.data()),
                (std::streamsize)count * sizeof(ReplayFrame));
    }

    // Save the in-progress chunk too, so everything after the last checkpoint survives.
    if (!m_RecordBuf.empty())
        file.write(reinterpret_cast<const char*>(m_RecordBuf.data()),
            (std::streamsize)m_RecordBuf.size() * sizeof(ReplayFrame));

    // Empty v6 state block, then the start point and route (see ROUTE_TAG).
    if (m_LiveTake) BuildRoute_locked();   // late server states may have come in since Stop
    const unsigned int zero = 0;
    file.write(reinterpret_cast<const char*>(&zero), sizeof(zero));
    file.write(reinterpret_cast<const char*>(&zero), sizeof(zero));

    const bool routeOk = !m_Route.empty() && m_Route.size() == 3 * ActiveFrames_locked();
    const unsigned int ver = ROUTE_VERSION;
    const unsigned char fl[4] = { (unsigned char)(m_RunStartValid ? 1 : 0), (unsigned char)(m_RunStart.ground ? 1 : 0), 0, 0 };
    const float st[8] = { m_RunStart.pos[0], m_RunStart.pos[1], m_RunStart.pos[2],
                          m_RunStart.vel[0], m_RunStart.vel[1], m_RunStart.vel[2],
                          m_RunStart.ang[0], m_RunStart.ang[1] };
    const unsigned int count = routeOk ? (unsigned int)(m_Route.size() / 3) : 0;
    file.write(ROUTE_TAG, 4);
    file.write(reinterpret_cast<const char*>(&ver), sizeof(ver));
    file.write(reinterpret_cast<const char*>(fl), sizeof(fl));
    file.write(reinterpret_cast<const char*>(st), sizeof(st));
    file.write(reinterpret_cast<const char*>(&count), sizeof(count));
    if (count)
        file.write(reinterpret_cast<const char*>(m_Route.data()), (std::streamsize)count * 3 * sizeof(float));

    const bool ok = file.good();
    if (ok && routeOk) m_RouteUnsaved = false;
    return ok;
}

bool MovementRecorder::LoadFromFile(const std::string& filename) {
    std::ifstream file(filename, std::ios::binary);
    if (!file.is_open()) return false;

    ReplayFileHeader hdr{};
    file.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!file.good()) return false;

    if (hdr.magic[0] != REPLAY_FILE_MAGIC[0] || hdr.magic[1] != REPLAY_FILE_MAGIC[1] ||
        hdr.magic[2] != REPLAY_FILE_MAGIC[2] || hdr.magic[3] != REPLAY_FILE_MAGIC[3])
        return false;
    // Current version and older ones. v5 has no state block.
    if (hdr.version < REPLAY_FILE_VERSION_MIN || hdr.version > REPLAY_FILE_VERSION ||
        hdr.nodeCount == 0)
        return false;

    // Every count is checked against what's left in the file, so a broken file gets
    // rejected instead of asking for gigabytes.
    const std::streamoff here = file.tellg();
    file.seekg(0, std::ios::end);
    const std::streamoff fileEnd = file.tellg();
    file.seekg(here, std::ios::beg);
    auto fits = [&](unsigned long long bytes) {
        const std::streamoff pos = file.tellg();
        return pos >= 0 && (unsigned long long)(fileEnd - pos) >= bytes;
    };
    if (!fits((unsigned long long)hdr.nodeCount * 12ull)) return false;   // id, parent, count each

    std::vector<BranchNode> nodes;
    nodes.reserve(hdr.nodeCount);
    for (unsigned int i = 0; i < hdr.nodeCount; ++i) {
        int id = 0, parent = 0;
        unsigned int count = 0;
        file.read(reinterpret_cast<char*>(&id), sizeof(id));
        file.read(reinterpret_cast<char*>(&parent), sizeof(parent));
        file.read(reinterpret_cast<char*>(&count), sizeof(count));
        if (!file.good()) return false;
        if (!fits((unsigned long long)count * sizeof(ReplayFrame))) return false;

        BranchNode node;
        node.id = id;
        node.parent = parent;
        node.chunk.resize(count);
        if (count) {
            file.read(reinterpret_cast<char*>(node.chunk.data()),
                (std::streamsize)count * sizeof(ReplayFrame));
            if (!file.good()) return false;
        }
        nodes.push_back(std::move(node));
    }

    // Every parent must exist and lead back to the root, no loops or bad indexes.
    const int n = (int)nodes.size();
    for (int i = 0; i < n; ++i) {
        int steps = 0;
        for (int p = nodes[i].parent; p >= 0; p = nodes[p].parent)
            if (p >= n || ++steps > n) return false;
    }

    // In-progress tail (frames recorded after the current node) follows the tree.
    if (!fits((unsigned long long)hdr.tailCount * sizeof(ReplayFrame))) return false;
    std::vector<ReplayFrame> tail(hdr.tailCount);
    if (hdr.tailCount) {
        file.read(reinterpret_cast<char*>(tail.data()),
            (std::streamsize)hdr.tailCount * sizeof(ReplayFrame));
        if (!file.good()) return false;
    }

    // v6: per-tick server state, then per-node end states. Both optional, a missing or
    // broken block just means plain input replay.
    std::vector<ReplayState> frameStates;
    std::vector<NodeState>   nodeStates;

    if (hdr.version >= 6) {
        unsigned int stateCount = 0;
        if (file.read(reinterpret_cast<char*>(&stateCount), sizeof(stateCount)) && stateCount &&
            fits((unsigned long long)stateCount * sizeof(ReplayState))) {
            frameStates.resize(stateCount);
            if (!file.read(reinterpret_cast<char*>(frameStates.data()),
                (std::streamsize)stateCount * sizeof(ReplayState)))
                frameStates.clear();
        }

        unsigned int nodeStateCount = 0;
        if (file.read(reinterpret_cast<char*>(&nodeStateCount), sizeof(nodeStateCount)) && nodeStateCount &&
            fits((unsigned long long)nodeStateCount * sizeof(NodeState))) {
            nodeStates.resize(nodeStateCount);
            if (!file.read(reinterpret_cast<char*>(nodeStates.data()),
                (std::streamsize)nodeStateCount * sizeof(NodeState)))
                nodeStates.clear();
        }
    }

    // Before v7 the flags byte was padding, holding whatever the writer left there.
    // Start point and route, if the file has them.
    bool haveStart = false;
    RunStart start{};
    std::vector<float> route;
    {
        char tag[4] = {};
        unsigned int ver = 0, count = 0;
        unsigned char fl[4] = {};
        float st[8] = {};
        if (file.read(tag, 4) && memcmp(tag, ROUTE_TAG, 4) == 0 &&
            file.read(reinterpret_cast<char*>(&ver), sizeof(ver)) && ver == ROUTE_VERSION &&
            file.read(reinterpret_cast<char*>(fl), sizeof(fl)) &&
            file.read(reinterpret_cast<char*>(st), sizeof(st))) {
            haveStart = fl[0] != 0;
            start.ground = fl[1] != 0;
            for (int k = 0; k < 3; ++k) { start.pos[k] = st[k]; start.vel[k] = st[3 + k]; }
            start.ang[0] = st[6];
            start.ang[1] = st[7];
            for (float v : st) if (!std::isfinite(v)) haveStart = false;
            if (file.read(reinterpret_cast<char*>(&count), sizeof(count)) && count &&
                fits((unsigned long long)count * 12ull)) {
                route.resize((size_t)count * 3);
                if (!file.read(reinterpret_cast<char*>(route.data()), (std::streamsize)count * 12))
                    route.clear();
            }
        }
    }

    if (hdr.version < 7) {
        for (auto& node : nodes) for (auto& f : node.chunk) f.flags = 0;
        for (auto& f : tail) f.flags = 0;
    }

    std::lock_guard<std::mutex> lk(m_Mtx);
    m_Nodes = std::move(nodes);
    m_RecordBuf = std::move(tail);
    m_FrameStates = std::move(frameStates);
    ResetClientState_locked();
    m_NodeStates = std::move(nodeStates);
    m_Current = (hdr.current >= 0 && hdr.current < (int)m_Nodes.size()) ? hdr.current : 0;
    m_NextId = hdr.nextId > 0 ? hdr.nextId : (int)m_Nodes.size();
    m_Mode = (hdr.mode <= MODE_TAS) ? (RecordMode)hdr.mode : MODE_NORMAL;   // the UI indexes names with it
    m_LiveTake = false;
    m_Finished = false;
    m_RunStartValid = haveStart;
    m_RunStart = start;
    m_Route = std::move(route);
    m_RouteUnsaved = false;
    m_Learn = false;
    ++m_RouteVer;

    m_PlaybackTick.store(0, std::memory_order_relaxed);
    m_State.store(STATE_IDLE, std::memory_order_release);
    return true;
}

// --- Server boundaries (see header) ---

// First frame in the current chunk the server ran after afterCmd.
size_t MovementRecorder::SplitPoint_locked(int afterCmd) const {
    size_t i = 0;
    while (i < m_RecordBuf.size() && m_RecordBuf[i].command_number <= afterCmd) ++i;
    return i;
}

// Frames were removed from the front of the chunk, so move the tick base too.
void MovementRecorder::ResumeAfterSplit_locked() {
    if (m_RecordBuf.empty()) {
        m_HaveRecBase = false;   // the next frame becomes the base
    }
    else {
        m_RecBaseTick = m_RecordBuf.front().tick_count;
        m_HaveRecBase = true;
    }
}

void MovementRecorder::ServerSave(int afterCmd, int shavitIndex, bool overflow) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (m_State.load(std::memory_order_acquire) != STATE_RECORDING) return;
    m_Finished = false;   // saving after a finish is still working on the run

    const size_t k = SplitPoint_locked(afterCmd);

    BranchNode node;
    node.id = m_NextId++;
    node.parent = m_Current;
    node.chunk.assign(m_RecordBuf.begin(), m_RecordBuf.begin() + (std::ptrdiff_t)k);
    m_RecordBuf.erase(m_RecordBuf.begin(), m_RecordBuf.begin() + (std::ptrdiff_t)k);
    m_Nodes.push_back(std::move(node));
    m_Current = (int)m_Nodes.size() - 1;
    ResumeAfterSplit_locked();

    // shavit adds saves at count + 1. On overflow it drops #1 with force set, which
    // sends no delete event, so the flag is all we get.
    if (overflow && !m_CpNodes.empty()) m_CpNodes.erase(m_CpNodes.begin());
    const size_t want = shavitIndex > 1 ? (size_t)(shavitIndex - 1) : 0;
    m_CpNodes.resize(want, -1);
    m_CpNodes.push_back(m_Current);
}

void MovementRecorder::ServerTeleport(int afterCmd, int shavitIndex) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (m_State.load(std::memory_order_acquire) != STATE_RECORDING) return;
    m_Finished = false;   // back to a checkpoint after a finish: redoing the ending

    // Up to afterCmd was the abandoned attempt; afterCmd + 1 starts the new chunk.
    const size_t k = SplitPoint_locked(afterCmd);
    m_RecordBuf.erase(m_RecordBuf.begin(), m_RecordBuf.begin() + (std::ptrdiff_t)k);
    ResumeAfterSplit_locked();

    const int slot = shavitIndex - 1;
    if (slot >= 0 && slot < (int)m_CpNodes.size() && m_CpNodes[slot] >= 0)
        m_Current = m_CpNodes[slot];
    else
        ++m_UnknownTeleports;   // a checkpoint from before this recording
}

void MovementRecorder::ServerDelete(int shavitIndex, bool cleared) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (cleared) { m_CpNodes.clear(); return; }
    const int slot = shavitIndex - 1;
    if (slot >= 0 && slot < (int)m_CpNodes.size()) m_CpNodes.erase(m_CpNodes.begin() + slot);
}

// Frozen commands arrive a bit late, usually still at the end of the current chunk,
// but a save in between can move some into a node, so search the tree too.
// Still applies right after Stop, never to a take loaded from a file.
void MovementRecorder::ServerFrozen(int firstCmd, unsigned int mask, int count) {
    if (count <= 0 || count > 32) return;
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (!m_LiveTake) return;

    const int last = firstCmd + count - 1;
    auto mark = [&](ReplayFrame& f) {
        const int i = f.command_number - firstCmd;
        if (i >= 0 && i < count && ((mask >> i) & 1u)) f.flags |= FRAME_SKIP;
    };

    // Command order, give or take a tick-absolute overwrite, hence the margin.
    for (size_t k = m_RecordBuf.size(); k-- > 0; ) {
        if (m_RecordBuf[k].command_number < firstCmd - 64) break;
        mark(m_RecordBuf[k]);
    }
    for (auto& node : m_Nodes) {
        if (node.chunk.empty() || node.chunk.front().command_number > last ||
            node.chunk.back().command_number < firstCmd) continue;
        for (auto& f : node.chunk) mark(f);
    }
}

// The timer finishes inside a command, so the finish line is the command after afterCmd.
void MovementRecorder::ServerFinish(int afterCmd) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (m_State.load(std::memory_order_acquire) != STATE_RECORDING || !m_EndAtFinish.load()) return;
    m_Finished = true;
    m_FinishCmd = afterCmd + 1;
}

// Frames after the finish are end zone stuff, all at the end. Cut them.
void MovementRecorder::TrimAfterFinish_locked() {
    if (!m_Finished || !m_EndAtFinish.load()) return;
    while (!m_RecordBuf.empty() && m_RecordBuf.back().command_number > m_FinishCmd)
        m_RecordBuf.pop_back();
    m_Finished = false;
}

// Restart mid-recording: everything up to afterCmd was the abandoned attempt.
// If the recording started with the start marker this removes nothing.
// With m_EndAtFinish (always on): after a finish a restart ends the take there;
// before one, only the attempt is dropped and the saved segments stay.
void MovementRecorder::ServerRestart(int afterCmd) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (m_State.load(std::memory_order_acquire) != STATE_RECORDING) return;

    if (m_EndAtFinish.load()) {
        if (m_Finished) {
            TrimAfterFinish_locked();
            m_State.store(STATE_IDLE, std::memory_order_release);
            m_EndedAtFinish.store(true);
            return;
        }
        const size_t k = SplitPoint_locked(afterCmd);
        m_RecordBuf.erase(m_RecordBuf.begin(), m_RecordBuf.begin() + (std::ptrdiff_t)k);
        ResumeAfterSplit_locked();
        m_Current = 0;
        return;
    }

    const size_t k = SplitPoint_locked(afterCmd);
    m_RecordBuf.erase(m_RecordBuf.begin(), m_RecordBuf.begin() + (std::ptrdiff_t)k);
    ResumeAfterSplit_locked();

    m_Nodes.clear();
    m_Nodes.push_back(BranchNode{ 0, -1, {} });
    m_Current = 0;
    m_NextId = 1;
    m_CpNodes.clear();
    m_UnknownTeleports = 0;
}

// --- Client-only boundaries (see header) ---

static float Dist3(const float a[3], const float b[3]) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return sqrtf(x * x + y * y + z * z);
}

static float Len3(const float a[3]) { return sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); }
static float Len2(const float a[3]) { return sqrtf(a[0] * a[0] + a[1] * a[1]); }

void MovementRecorder::ResetClientState_locked() {
    m_CmdState.clear();
    m_FirstRecCmd = -1;
    m_Detect = DetectStats{};
    m_RecStartValid = false;
    m_RecStartGround = false;
    m_RecStart = ReplayState{};
}

void MovementRecorder::SetRecordStart(const ReplayState& s, bool onGround) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    m_RecStart = s;
    m_RecStartGround = onGround;
    m_RecStartValid = true;
}

bool MovementRecorder::NeedsRecordStart() {
    std::lock_guard<std::mutex> lk(m_Mtx);
    return m_State.load(std::memory_order_acquire) == STATE_RECORDING && !m_RecStartValid;
}

// `still` (on the ground, not moving) is the only start a replay can match without
// a teleport.
bool MovementRecorder::GetRecordStart(ReplayState& s, bool& onGround, bool& still) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (!m_RecStartValid) return false;
    s = m_RecStart;
    onGround = m_RecStartGround;
    still = onGround && Len3(m_RecStart.vel) < 1.0f;
    return true;
}

bool MovementRecorder::FindCmd_locked(int cmd, int& node, size_t& off) const {
    for (int n = (int)m_Nodes.size() - 1; n >= 0; --n) {
        const auto& ch = m_Nodes[n].chunk;
        for (size_t i = ch.size(); i-- > 0; ) {
            if (ch[i].command_number == cmd) { node = n; off = i; return true; }
        }
    }
    return false;
}

// Split node n after `off`: n keeps [0..off], a new child gets the rest and n's children.
int MovementRecorder::SplitNodeAfter_locked(int n, size_t off) {
    if (off + 1 >= m_Nodes[n].chunk.size()) return n;   // already ends there

    BranchNode tail;
    tail.id = m_NextId++;
    tail.parent = n;
    tail.chunk.assign(m_Nodes[n].chunk.begin() + (std::ptrdiff_t)(off + 1), m_Nodes[n].chunk.end());
    m_Nodes[n].chunk.resize(off + 1);

    const int t = (int)m_Nodes.size();
    for (auto& nd : m_Nodes)
        if (nd.parent == n) nd.parent = t;
    if (m_Current == n) m_Current = t;   // the take in progress followed n's old end

    m_Nodes.push_back(std::move(tail));
    return n;
}

// Server teleported us before firstNewCmd, to the state after checkpointCmd. The
// abandoned attempt is kept as a dead branch since a later teleport might target a
// checkpoint saved inside it.
bool MovementRecorder::Splice_locked(int firstNewCmd, int checkpointCmd) {
    // Make sure the checkpoint exists before changing anything.
    if (checkpointCmd >= m_FirstRecCmd) {
        bool found = false;
        for (size_t i = 0; i < m_RecordBuf.size() && m_RecordBuf[i].command_number < firstNewCmd; ++i)
            if (m_RecordBuf[i].command_number == checkpointCmd) { found = true; break; }
        int n; size_t off;
        if (!found && !FindCmd_locked(checkpointCmd, n, off)) return false;
    }

    const size_t k = SplitPoint_locked(firstNewCmd - 1);
    if (k > 0) {
        BranchNode dead;
        dead.id = m_NextId++;
        dead.parent = m_Current;
        dead.chunk.assign(m_RecordBuf.begin(), m_RecordBuf.begin() + (std::ptrdiff_t)k);
        m_RecordBuf.erase(m_RecordBuf.begin(), m_RecordBuf.begin() + (std::ptrdiff_t)k);
        m_Nodes.push_back(std::move(dead));
    }

    int target = 0;   // a state from before the take began: the start
    if (checkpointCmd >= m_FirstRecCmd) {
        int n = 0; size_t off = 0;
        if (!FindCmd_locked(checkpointCmd, n, off)) return false;
        target = SplitNodeAfter_locked(n, off);
    }

    m_Current = target;
    ResumeAfterSplit_locked();
    return true;
}

bool MovementRecorder::ObserveServerState(int ack, const ReplayState& s, bool onGround, bool teleported,
                                          bool gap, float dt, char* log, size_t logLen) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (m_HaveObs && ack < m_ObsAck) return false;   // stale update; nothing to learn

    const int st = m_State.load(std::memory_order_acquire);
    bool logged = false;

    // Replaying: how far this frame is from where the recording was on the same frame.
    const int start = m_PlayStartCmd.load();
    if (st == STATE_PLAYING && start >= 0) {
        const long long idx = (long long)ack - start;
        if (idx >= 0 && idx < (long long)m_PlaybackStates.size() && m_PlaybackStateValid[(size_t)idx]) {
            const float d = Dist3(s.pos, m_PlaybackStates[(size_t)idx].pos);
            if (d > m_PlayMaxDrift) m_PlayMaxDrift = d;
            m_PlayDriftValid = true;
        }
    }

    // Replaying a run with no route: note where each frame went.
    if (m_Learn && start >= 0) {
        const long long idx = (long long)ack - start;
        if (idx >= 0 && idx < (long long)m_LearnPlayed && (size_t)idx * 3 + 2 < m_LearnPts.size())
            for (int k = 0; k < 3; ++k) m_LearnPts[(size_t)idx * 3 + k] = s.pos[k];
        if (st != STATE_PLAYING && idx + 1 >= (long long)m_LearnPlayed) FinishLearn_locked();
    }

    // Only an update acking a NEW command describes that command. A teleport with the
    // same ack must not overwrite the previous command's state.
    const bool fresh = !m_HaveObs || ack > m_ObsAck;
    // States are always kept, replay drift is measured against them.
    const bool rec = st == STATE_RECORDING && m_FirstRecCmd >= 0;
    if (rec && fresh && ack >= m_FirstRecCmd - 1) m_CmdState[ack] = s;

    if (rec && m_HaveObs && m_ClientBoundaries.load()) {
        const int k = ack - m_ObsAck;   // commands the server ran since the last update
        bool jump = teleported;
        if (!jump && k >= 1) {
            const float span = std::max(Len3(s.vel), Len3(m_ObsState.vel)) * dt * (float)k;
            jump = Dist3(s.pos, m_ObsState.pos) > span + 8.0f;
        }

        if (jump) {
            m_Detect.teleports++;

            // shavit acts before the commands of that server frame, so everything after the
            // previous update ran from the restored state.
            const int ct = m_ObsAck + 1;

            // Undo the k commands run after the teleport. Horizontal is exact for k == 1 in the
            // air; vertical gravity is split half before, half after.
            const float kk = (float)k;
            float est[3] = { s.pos[0] - s.vel[0] * dt * kk,
                             s.pos[1] - s.vel[1] * dt * kk,
                             s.pos[2] - s.vel[2] * dt * kk };
            if (!onGround) est[2] -= 0.5f * 800.0f * dt * dt * kk * kk;

            // Air acceleration changes horizontal speed by at most ~30 u/s per tick.
            const float vtol = 30.0f * (float)std::max(k, 1) + 6.0f;
            auto plausible = [&](const ReplayState& c) {
                const float dx = c.vel[0] - s.vel[0], dy = c.vel[1] - s.vel[1];
                return sqrtf(dx * dx + dy * dy) <= vtol;
            };

            float rMin = 1e30f;
            for (const auto& kv : m_CmdState)
                if (kv.first < ct && plausible(kv.second))
                    rMin = std::min(rMin, Dist3(kv.second.pos, est));

            // Identical states (standing still) pick the earliest one.
            int best = 0;
            bool any = false;
            for (const auto& kv : m_CmdState)
                if (kv.first < ct && plausible(kv.second) && Dist3(kv.second.pos, est) <= rMin + 0.02f)
                    if (!any || kv.first < best) { best = kv.first; any = true; }

            // Runner-up among genuinely different states, to flag a guess.
            float second = 1e30f;
            if (any) {
                const ReplayState& b = m_CmdState[best];
                for (const auto& kv : m_CmdState)
                    if (kv.first < ct && plausible(kv.second) && Dist3(kv.second.pos, b.pos) > 0.1f)
                        second = std::min(second, Dist3(kv.second.pos, est));
            }

            const float tol = (k <= 1) ? 0.25f : 0.4f * kk;
            const char* verdict = "unmatched";
            if (any && rMin <= tol && Splice_locked(ct, best)) {
                m_Detect.joined++;
                if (second < rMin + 0.15f || gap) { m_Detect.ambiguous++; verdict = "joined-uncertain"; }
                else verdict = "joined";
            }
            else {
                m_Detect.unmatched++;   // no recorded state fits: a map teleport, part of the run
            }

            if (log && logLen) {
                snprintf(log, logLen, "tele ct=%d cs=%d k=%d res=%.3f second=%.3f spd=%.0f gap=%d %s",
                         ct, any ? best : -1, k, any ? rMin : -1.0f,
                         second < 1e29f ? second : -1.0f, Len2(s.vel), gap ? 1 : 0, verdict);
                logged = true;
            }
        }
    }

    if (fresh) m_ObsAck = ack;
    m_ObsState = s;
    m_HaveObs = true;
    return logged;
}

// ---------------------------------------------------------------------------
//  Start point and route
// ---------------------------------------------------------------------------
void MovementRecorder::ClearRoute_locked() {
    m_RunStartValid = false;
    m_RunStart = RunStart{};
    m_Route.clear();
    m_RouteUnsaved = false;
    m_Learn = false;
    m_LearnPts.clear();
    ++m_RouteVer;
}

// From the live take: the server's state after each played frame. The start is
// where the take began (client-only) or the state after frame 0 (plugin).
void MovementRecorder::BuildRoute_locked() {
    std::vector<ReplayFrame> path;
    AssemblePath_locked(path);
    path.erase(std::remove_if(path.begin(), path.end(),
        [](const ReplayFrame& f) { return (f.flags & FRAME_SKIP) != 0; }), path.end());

    const size_t n = path.size();
    m_Route.assign(3 * n, std::numeric_limits<float>::quiet_NaN());
    for (size_t i = 0; i < n; ++i) {
        auto it = m_CmdState.find(path[i].command_number);
        if (it == m_CmdState.end()) continue;
        for (int k = 0; k < 3; ++k) m_Route[3 * i + k] = it->second.pos[k];
    }
    m_RouteUnsaved = false;

    m_RunStartValid = false;
    if (n) {
        auto first = m_CmdState.find(path[0].command_number);
        if (m_RecStartValid) {
            for (int k = 0; k < 3; ++k) { m_RunStart.pos[k] = m_RecStart.pos[k]; m_RunStart.vel[k] = m_RecStart.vel[k]; }
            m_RunStart.ground = m_RecStartGround;
            m_RunStartValid = true;
        }
        else if (first != m_CmdState.end()) {
            for (int k = 0; k < 3; ++k) { m_RunStart.pos[k] = first->second.pos[k]; m_RunStart.vel[k] = first->second.vel[k]; }
            m_RunStart.ground = fabsf(first->second.vel[2]) < 1.0f;
            m_RunStartValid = true;
        }
        m_RunStart.ang[0] = path[0].viewangles.x;
        m_RunStart.ang[1] = path[0].viewangles.y;
    }
    ++m_RouteVer;
}

// Replay done and acked: keep the route if it played to the end and most of it came in.
void MovementRecorder::FinishLearn_locked() {
    m_Learn = false;
    const size_t n = m_LearnPts.size() / 3;
    size_t known = 0;
    for (size_t i = 0; i < n; ++i) if (!std::isnan(m_LearnPts[3 * i])) ++known;
    if (n == 0 || m_LearnPlayed < n || known * 2 < n) { m_LearnPts.clear(); return; }

    m_Route = std::move(m_LearnPts);
    m_LearnPts.clear();
    m_RouteUnsaved = true;

    // With the plugin a replay starts from the restart, so frame 0 is the start.
    if (!m_RunStartValid && !m_ClientBoundaries.load() && !m_PlaybackFrames.empty()) {
        for (size_t i = 0; i < 2 && i < n; ++i) {
            if (std::isnan(m_Route[3 * i])) continue;
            for (int k = 0; k < 3; ++k) { m_RunStart.pos[k] = m_Route[3 * i + k]; m_RunStart.vel[k] = 0.0f; }
            m_RunStart.ground = true;
            m_RunStart.ang[0] = m_PlaybackFrames[0].viewangles.x;
            m_RunStart.ang[1] = m_PlaybackFrames[0].viewangles.y;
            m_RunStartValid = true;
            break;
        }
    }
    ++m_RouteVer;
}

bool MovementRecorder::GetRunStart(RunStart& out) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    if (!m_RunStartValid) return false;
    out = m_RunStart;
    return true;
}

void MovementRecorder::GetRoute(std::vector<float>& out) {
    std::lock_guard<std::mutex> lk(m_Mtx);
    out.clear();
    if (!m_Route.empty() && m_Route.size() == 3 * ActiveFrames_locked()) out = m_Route;
}
