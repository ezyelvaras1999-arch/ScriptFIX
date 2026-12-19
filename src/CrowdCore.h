// CrowdCore.h — Pure C++17 policy & math helpers backported from Crowd Engine 2.3.6 (core/).
// Zero CommonLib dependency; compiled directly as part of ScriptLatencyFixLE (x86, /std:c++17).
// Original Crowd Engine Copyright (C) 2026 uniwars - GPL-3.0-or-later.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

namespace ce::core {

// ---- FaceBudget (from core/FaceBudget.h/.cpp) -------------------------------------------------------------------
inline constexpr uint32_t kFaceLimitMin = 1;
inline constexpr uint32_t kFaceLimitMax = 1024;

inline bool PlausibleFaceLimit(uint32_t v) {
    return v >= kFaceLimitMin && v <= kFaceLimitMax;
}

inline uint32_t AnimatedFaces(bool mass, uint32_t normalVal, uint32_t massVal, uint32_t found) {
    if (normalVal == 0 || !PlausibleFaceLimit(found)) return 0;
    const uint32_t normal = (std::max)(normalVal, found);
    if (!mass) return normal;
    return std::clamp(massVal, kFaceLimitMin, normal);
}

// ---- FarBand (from core/FarBand.h, adapted to C++17) ------------------------------------------------------------
inline bool FarBand(bool wasFar, float d2, float dist, float back = 0.85f) {
    if (!(dist > 0.0f)) return false;
    const float limit = wasFar ? dist * back : dist;
    return d2 > limit * limit;
}

inline float MassFarDist(float engineDist, float massDist) {
    return (massDist > 0.0f && massDist < engineDist) ? massDist : engineDist;
}

class GroupSet {
public:
    void set(uint32_t group) { _w[(group & 0xFFFF) >> 6].fetch_or(Bit(group), std::memory_order_relaxed); }
    void clear(uint32_t group) { _w[(group & 0xFFFF) >> 6].fetch_and(~Bit(group), std::memory_order_relaxed); }
    bool test(uint32_t group) const {
        return (_w[(group & 0xFFFF) >> 6].load(std::memory_order_relaxed) & Bit(group)) != 0;
    }
    void clearAll() {
        for (auto& w : _w) w.store(0, std::memory_order_relaxed);
    }
    uint32_t count() const {
        uint32_t n = 0;
        for (const auto& w : _w) {
            for (uint64_t v = w.load(std::memory_order_relaxed); v; v &= v - 1) ++n;
        }
        return n;
    }
private:
    static uint64_t Bit(uint32_t group) { return uint64_t{1} << (group & 63); }
    std::atomic<uint64_t> _w[1024]{};
};

inline constexpr uint32_t kCharLayer = 30;

inline bool FarCharPair(uint32_t infoA, uint32_t infoB, const GroupSet& farSet) {
    if ((infoA & 0x7F) != kCharLayer || (infoB & 0x7F) != kCharLayer) return false;
    const uint32_t ga = infoA >> 16, gb = infoB >> 16;
    return ga != gb && ga != 0 && gb != 0 && farSet.test(ga) && farSet.test(gb);
}

class FarSet {
public:
    enum Action { kNone, kRecheck };

    void begin() { ++_pass; }

    Action see(uint32_t id, uint32_t group, bool wantFar, int& farBudget) {
        group &= 0xFFFF;
        const auto it = _members.find(id);
        if (it == _members.end()) {
            if (!wantFar || group == 0 || farBudget <= 0) return kNone;
            --farBudget;
            _groups.set(group);
            _members.emplace(id, Entry{group, _pass});
            return kRecheck;
        }
        auto& e = it->second;
        if (!wantFar || group == 0) {
            _groups.clear(e.group);
            _members.erase(it);
            return kRecheck;
        }
        e.pass = _pass;
        if (e.group != group) {
            _groups.clear(e.group);
            e.group = group;
            _groups.set(group);
            return kRecheck;
        }
        if (!_groups.test(group)) {
            _groups.set(group);
            return kRecheck;
        }
        return kNone;
    }

    uint32_t end() {
        uint32_t n = 0;
        for (auto it = _members.begin(); it != _members.end();) {
            if (it->second.pass != _pass) {
                _groups.clear(it->second.group);
                it = _members.erase(it);
                ++n;
            } else {
                ++it;
            }
        }
        return n;
    }

    void clearAll() {
        _groups.clearAll();
        _members.clear();
    }

    bool contains(uint32_t id) const { return _members.find(id) != _members.end(); }
    size_t size() const { return _members.size(); }
    const GroupSet& groups() const { return _groups; }

private:
    struct Entry { uint32_t group; uint32_t pass; };
    std::unordered_map<uint32_t, Entry> _members;
    GroupSet _groups;
    uint32_t _pass = 0;
};

// ---- SpawnGovernor (from core/SpawnGovernor.h/.cpp) -------------------------------------------------------------
struct GovernorConfig {
    int burstThreshold = 8;
    int enablePerFrame = 4;
    uint32_t handleGuard = 950000;
};

inline constexpr uint32_t kHandleSlots = 1048576;
inline constexpr uint32_t kHandleReserve = 2048;

enum class Decision { Allow, Defer, Refuse };
enum class QueueStep { Enable, Wait, Drop };

inline constexpr QueueStep NextStep(bool disabled, int tries, int maxTries = 300) {
    return disabled ? QueueStep::Enable : (tries < maxTries ? QueueStep::Wait : QueueStep::Drop);
}

class SpawnGovernor {
public:
    explicit SpawnGovernor(GovernorConfig cfg = {}) : _cfg(cfg) {}
    void setConfig(GovernorConfig cfg) { _cfg = cfg; }
    void beginFrame() { _createdThisFrame = 0; }

    Decision decide(bool staggerOn, bool guardOn, uint32_t handlesInUse) {
        if (guardOn) {
            const bool full = handlesInUse >= kHandleSlots - kHandleReserve;
            const bool burst = _createdThisFrame >= _cfg.burstThreshold;
            if (full || (burst && handlesInUse >= _cfg.handleGuard)) {
                ++_guardTrips;
                return Decision::Refuse;
            }
        }
        ++_createdThisFrame;
        if (staggerOn && _createdThisFrame > _cfg.burstThreshold) {
            ++_deferredTotal;
            return Decision::Defer;
        }
        return Decision::Allow;
    }

    void enqueue(uint32_t handle) { _queue.push_back(handle); }

    std::vector<uint32_t> drain(int maxCount) {
        std::vector<uint32_t> out;
        const int limit = maxCount < _cfg.enablePerFrame ? maxCount : _cfg.enablePerFrame;
        while (!_queue.empty() && static_cast<int>(out.size()) < limit) {
            out.push_back(_queue.front());
            _queue.pop_front();
        }
        return out;
    }

    std::vector<uint32_t> drain() { return drain(_cfg.enablePerFrame); }

    bool cancel(uint32_t handle) {
        const auto it = std::find(_queue.begin(), _queue.end(), handle);
        if (it == _queue.end()) return false;
        _queue.erase(it);
        return true;
    }

    void clear() { _queue.clear(); }
    size_t pending() const { return _queue.size(); }
    uint64_t guardTrips() const { return _guardTrips; }
    uint64_t deferredTotal() const { return _deferredTotal; }

private:
    GovernorConfig _cfg;
    int _createdThisFrame = 0;
    std::deque<uint32_t> _queue;
    uint64_t _guardTrips = 0;
    uint64_t _deferredTotal = 0;
};

// ---- CostBudget / Adaptive Rate helper --------------------------------------------------------------------------
class RateLimiter {
public:
    explicit RateLimiter(uint32_t capPerFrame = 64) : _cap(capPerFrame) {}
    void setCap(uint32_t cap) { _cap = cap; }
    void beginFrame() { _used = 0; }
    bool allow(uint32_t cost = 1) {
        if (_used + cost > _cap) return false;
        _used += cost;
        return true;
    }
    uint32_t used() const { return _used; }
    uint32_t cap() const { return _cap; }
private:
    uint32_t _cap;
    uint32_t _used = 0;
};

class UpdateRate {
public:
    static uint32_t DividerForCrowd(uint32_t actorCount, uint32_t massThreshold) {
        if (actorCount < massThreshold) return 1;
        if (actorCount < massThreshold * 2) return 2;
        if (actorCount < massThreshold * 4) return 3;
        return 4;
    }
};

}  // namespace ce::core
