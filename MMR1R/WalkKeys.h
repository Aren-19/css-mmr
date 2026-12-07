#pragma once
// The walk to the start, done with nothing but whole key presses.
//
// Some servers throw away any forward/side value a real key can't send, so every
// walking command here is either W held (the player's own cl_forwardspeed) or no key,
// and the direction comes from the view's yaw. A "shot" is W held for k commands at one
// yaw, then no keys until friction has stopped you. Shots from a standstill are
// simulated with the same float maths as CS:S ground movement, so a plan can be
// checked to land on the start's exact x and y before it is sent, and the server's
// settings (sv_accelerate, sv_friction, sv_stopspeed, the max speed) are worked out
// from what the server reports back.
#include <cmath>
#include <cfloat>
#include <vector>
#include <algorithm>

struct KpParams {
    float dt = 0.01f;         // the server's tick interval
    float accel = 10.0f;      // sv_accelerate
    float fric = 4.0f;        // sv_friction
    float stop = 75.0f;       // sv_stopspeed
    float maxspeed = 260.0f;  // the player's max speed (shavit's runspeed)
    float surf = 1.0f;        // surface friction
    float key = 400.0f;       // what W sends (cl_forwardspeed)
    float pitch = 0.0f;       // the view pitch the commands carry
};
struct KpBody { float x, y, vx, vy; };
struct KpCmd { bool press; float yaw; };

// DEG2RAD as the SDK has it: float maths with a float constant.
static inline float KpDeg2Rad(float d) { return d * (3.14159265358979323846f / 180.f); }

// One command on flat ground (gamemovement.cpp: Friction, then WalkMove's wish
// vector, Accelerate, the 1 u/s floor and the move).
static inline void KpTick(KpBody& b, const KpParams& p, const KpCmd& c) {
    float speed = sqrtf(b.vx * b.vx + b.vy * b.vy);
    if (speed >= 0.1f) {
        const float friction = p.fric * p.surf;
        const float control = speed < p.stop ? p.stop : speed;
        const float drop = control * friction * p.dt;
        float ns = speed - drop;
        if (ns < 0.0f) ns = 0.0f;
        if (ns != speed) { ns /= speed; b.vx *= ns; b.vy *= ns; }
    }
    if (c.press) {
        // CheckParameters scales the key down to the max speed.
        float fmove = p.key;
        const float spd = fmove * fmove;
        if (spd != 0.0f && spd > p.maxspeed * p.maxspeed) fmove *= p.maxspeed / sqrtf(spd);
        // AngleVectors, z dropped, normalised (VectorNormalize adds FLT_EPSILON).
        const float yr = KpDeg2Rad(c.yaw), pr = KpDeg2Rad(p.pitch);
        const float sy = sinf(yr), cy = cosf(yr), cp = cosf(pr);
        float fx = cp * cy, fy = cp * sy;
        {
            const float r = sqrtf(fx * fx + fy * fy);
            const float ir = 1.f / (r + FLT_EPSILON);
            fx *= ir; fy *= ir;
        }
        const float wx = fx * fmove, wy = fy * fmove;
        float ws = sqrtf(wx * wx + wy * wy);
        const float iw = 1.f / (ws + FLT_EPSILON);
        const float dx = wx * iw, dy = wy * iw;
        if (ws != 0.0f && ws > p.maxspeed) ws = p.maxspeed;
        const float cur = b.vx * dx + b.vy * dy;
        const float add = ws - cur;
        if (add > 0.0f) {
            float as = p.accel * p.dt * ws * p.surf;
            if (as > add) as = add;
            b.vx += as * dx;
            b.vy += as * dy;
        }
    }
    const float spd = sqrtf(b.vx * b.vx + b.vy * b.vy);
    if (spd < 1.0f) { b.vx = b.vy = 0.0f; return; }
    const float destx = b.x + b.vx * p.dt, desty = b.y + b.vy * p.dt;
    b.x = b.x + (destx - b.x);   // the trace's end: start + (end - start)
    b.y = b.y + (desty - b.y);
}

// One shot from a standstill: k commands with W at yaw, then no keys until stopped.
// The no-key commands carry nextYaw, so the view can already turn for what follows.
static inline KpBody KpShot(KpBody b, const KpParams& p, float yaw, int k, std::vector<KpCmd>* out, float nextYaw) {
    for (int i = 0; i < k; ++i) {
        const KpCmd c{ true, yaw };
        KpTick(b, p, c);
        if (out) out->push_back(c);
    }
    for (int guard = 0; (b.vx != 0.0f || b.vy != 0.0f) && guard < 4000; ++guard) {
        const KpCmd c{ false, nextYaw };
        KpTick(b, p, c);
        if (out) out->push_back(c);
    }
    return b;
}

static inline double KpShotLength(const KpParams& p, int k) {
    const KpBody e = KpShot(KpBody{ 0.0f, 0.0f, 0.0f, 0.0f }, p, 0.0f, k, nullptr, 0.0f);
    return sqrt((double)e.x * e.x + (double)e.y * e.y);
}

static inline float KpUlp(float v) { v = fabsf(v); return nextafterf(v, INFINITY) - v; }

// ---- Working out the server's settings ----

struct KpObs { int idx; float x, y, vx, vy; };    // the state after command idx of a segment
struct KpSeg { KpBody start; std::vector<KpCmd> cmds; std::vector<KpObs> obs; };

// How badly a set of settings explains what the server reported: the number of
// reports it gets wrong, then by how much (in floats).
static inline void KpScore(const KpParams& p, const std::vector<KpSeg>& segs, int& wrong, double& err, int maxWrong = 1 << 30) {
    wrong = 0; err = 0.0;
    for (const KpSeg& s : segs) {
        KpBody b = s.start;
        size_t oi = 0;
        for (int i = 0; i < (int)s.cmds.size() && oi < s.obs.size(); ++i) {
            KpTick(b, p, s.cmds[i]);
            while (oi < s.obs.size() && s.obs[oi].idx == i) {
                const KpObs& o = s.obs[oi++];
                if (b.x != o.x || b.y != o.y || b.vx != o.vx || b.vy != o.vy) {
                    if (++wrong > maxWrong) return;   // already worse than the best so far
                    err += fabs((double)b.x - o.x) / KpUlp(o.x) + fabs((double)b.y - o.y) / KpUlp(o.y)
                         + fabs((double)b.vx - o.vx) + fabs((double)b.vy - o.vy);
                }
            }
        }
    }
}

// Tries the usual values of each setting and keeps the set that explains the reports
// best. Returns how many reports the winner still gets wrong (0 = all exact).
static inline int KpFit(KpParams& p, const std::vector<KpSeg>& segs) {
    static const float accels[] = { 5.0f, 10.0f, 6.0f, 6.5f, 7.0f, 7.5f, 8.0f, 9.0f, 12.0f, 15.0f, 20.0f, 50.0f, 100.0f, 150.0f };
    static const float speeds[] = { 260.0f, 250.0f, 245.0f, 240.0f, 235.0f, 230.0f, 221.0f, 220.0f, 210.0f, 270.0f, 275.0f, 280.0f, 300.0f, 320.0f };
    static const float frics[]  = { 4.0f, 5.0f, 6.0f, 8.0f, 3.0f, 2.0f, 4.8f, 5.2f, 10.0f, 1.0f };
    static const float stops[]  = { 75.0f, 100.0f, 80.0f, 60.0f, 50.0f, 90.0f, 25.0f, 150.0f };
    KpParams best = p;
    int bestWrong;
    double bestErr;
    KpScore(p, segs, bestWrong, bestErr);   // the current guess first: usually still right
    if (bestWrong == 0) return 0;
    KpParams t = p;
    for (float a : accels) for (float s : speeds) for (float f : frics) for (float st : stops) {
        t.accel = a; t.maxspeed = s; t.fric = f; t.stop = st;
        int w; double e;
        KpScore(t, segs, w, e, bestWrong);
        if (w < bestWrong || (w == bestWrong && e < bestErr)) {
            bestWrong = w; bestErr = e; best = t;
            if (w == 0) { p = best; return 0; }
        }
    }
    p = best;
    return bestWrong;
}

// ---- Planning ----

enum KpPlanKind { KP_PLAN_PROBE, KP_PLAN_APPROACH, KP_PLAN_EXACT };

// From a standstill at b, the commands that should end exactly on (gx, gy).
// Far away: one longer shot towards the start that stops short of it. Close: three
// single-press shots, searched until the simulation lands on the exact floats.
// Returns true when the simulation says the plan lands exactly.
static inline bool KpPlan(const KpParams& p, const KpBody& b, float gx, float gy, unsigned salt,
                          std::vector<KpCmd>& out, KpPlanKind& kind, double& bestUlps) {
    out.clear();
    bestUlps = 1e300;
    const double dx = (double)gx - b.x, dy = (double)gy - b.y;
    const double dist = sqrt(dx * dx + dy * dy);
    const double L1 = KpShotLength(p, 1);
    const float toward = (float)(atan2(dy, dx) * 180.0 / 3.14159265358979323846);
    if (L1 <= 1e-6) { kind = KP_PLAN_PROBE; KpShot(b, p, toward, 1, &out, toward); return false; }

    if (dist > 2.6 * L1) {
        // Longest shot that still stops at least 1.5 single shots short.
        int k = 1;
        const double want = dist - 1.5 * L1;
        for (int t = 2; t <= 1200; t = t < 32 ? t + 1 : t + t / 8) {
            if (KpShotLength(p, t) > want) break;
            k = t;
        }
        kind = KP_PLAN_APPROACH;
        KpShot(b, p, toward, k, &out, toward);
        return false;
    }

    kind = KP_PLAN_EXACT;
    const double R2D = 180.0 / 3.14159265358979323846;
    // A yaw nudge that moves a shot's end by about half a float at the start's position.
    const double ulpPos = (std::max)((double)KpUlp(gx), (double)KpUlp(gy));
    const double dPsi = 0.5 * ulpPos / L1 * R2D;
    const int N = 256;
    const double base = (salt % 997) * (360.0 / N / 997.0);
    float best1 = 0, best2 = 0, best3 = 0;
    bool found = false;
    for (int i = 0; i < N && !found; ++i) {
        const float psi1 = (float)(base + i * (360.0 / N));
        const KpBody b1 = KpShot(b, p, psi1, 1, nullptr, 0.0f);
        const double rx = (double)gx - b1.x, ry = (double)gy - b1.y;
        const double rho = sqrt(rx * rx + ry * ry);
        if (rho > 2.0 * L1 * 0.9995) continue;
        const double ang = atan2(ry, rx), off = acos(rho / (2.0 * L1));
        for (int sgn = -1; sgn <= 1 && !found; sgn += 2) {
            const double psi2c = (ang + sgn * off) * R2D;
            for (int m = -4; m <= 4 && !found; ++m) {
                const float psi2 = (float)(psi2c + m * dPsi);
                const KpBody b2 = KpShot(b1, p, psi2, 1, nullptr, 0.0f);
                const double psi3c = atan2((double)gy - b2.y, (double)gx - b2.x) * R2D;
                for (int j = -4; j <= 4; ++j) {
                    const float psi3 = (float)(psi3c + j * dPsi);
                    const KpBody b3 = KpShot(b2, p, psi3, 1, nullptr, 0.0f);
                    const double e = (std::max)(fabs((double)gx - b3.x) / KpUlp(gx), fabs((double)gy - b3.y) / KpUlp(gy));
                    if (e < bestUlps) {
                        bestUlps = e; best1 = psi1; best2 = psi2; best3 = psi3;
                        if (e == 0.0) { found = true; break; }
                    }
                }
            }
        }
    }
    if (bestUlps >= 1e300) {   // nothing feasible (shouldn't happen this close): step towards it
        kind = KP_PLAN_APPROACH;
        KpShot(b, p, toward, 1, &out, toward);
        return false;
    }
    const KpBody b1 = KpShot(b, p, best1, 1, &out, best2);
    const KpBody b2 = KpShot(b1, p, best2, 1, &out, best3);
    KpShot(b2, p, best3, 1, &out, best3);
    return found;
}
