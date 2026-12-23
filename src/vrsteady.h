// vrsteady.h - packaged mod: "straight ahead" is taken by itself once, when the headset is on and the head keeps still (pure logic, tested by vrselftest)
#pragma once
#include "vrxr_math.h"
#include <cmath>
struct SteadyHead {
    double minWornSec = 1.5, stillSec = 1.0, giveUpSec = 20, maxMove = 0.03, maxDeg = 4;
    bool armed = false;
    void Arm() { armed = true; worn_ = still_ = -1; }
    bool Update(bool worn, const vrm::Pose& h, double now) {   // true once: recentre now
        if (!armed) return false;
        if (!worn) { worn_ = still_ = -1; return false; }
        if (worn_ < 0) worn_ = now;
        if (now - worn_ > giveUpSec) { armed = false; return false; }   // never still: the first position stays
        vrm::Vec3 d = vrm::VSub(h.p, at_.p);
        double c = std::fabs(h.q.x * at_.q.x + h.q.y * at_.q.y + h.q.z * at_.q.z + h.q.w * at_.q.w);
        double deg = 2 * std::acos(c > 1 ? 1 : c) * 57.29577951;
        if (still_ < 0 || !(std::sqrt(vrm::VDot(d, d)) <= maxMove) || !(deg <= maxDeg)) { still_ = now; at_ = h; return false; }
        if (now - still_ < stillSec || now - worn_ < minWornSec) return false;
        armed = false; return true;
    }
private:
    double worn_ = -1, still_ = -1; vrm::Pose at_{{0, 0, 0, 1}, {0, 0, 0}};
};
