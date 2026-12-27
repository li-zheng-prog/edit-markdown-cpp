// ============================================================================
// @file    src/spring_value.h
// @module  core.spring_value
// @layer   Core
// @brief   Pure-C++ damped harmonic spring integrator shared across UI animations.
// @deps    STL only (<algorithm>, <cmath>)
// @exports SpringValue, stepSpringScalar
// @invariants
//   - All dt/pos/target/vel inputs are guarded with std::isfinite so non-finite values snap safely.
//   - Uses 2-substep semi-implicit Euler integration matching existing UI spring feel and stability.
// ============================================================================

#pragma once

#include <algorithm>
#include <cmath>

namespace moying {

// Advances scalar spring state (pos, vel) toward target over dt seconds (2 substeps).
// Returns true if settled (and snaps pos = target, vel = 0.0).
inline bool stepSpringScalar(
    double& pos,
    double& vel,
    double target,
    double dtSec,
    double stiffness = 420.0,
    double damping = 39.0,
    double posEps = 0.002,
    double velEps = 0.01) noexcept {
    if (!std::isfinite(target)) {
        vel = 0.0;
        return true;
    }
    if (!std::isfinite(pos) || !std::isfinite(vel) || !std::isfinite(dtSec)) {
        pos = target;
        vel = 0.0;
        return true;
    }
    const double dt = std::clamp(dtSec, 0.001, 0.05);
    const double subDt = dt * 0.5;
    for (int s = 0; s < 2; ++s) {
        const double force = (target - pos) * stiffness - vel * damping;
        vel += force * subDt;
        pos += vel * subDt;
    }
    if (!std::isfinite(pos) || !std::isfinite(vel) ||
        (std::abs(target - pos) < posEps && std::abs(vel) < velEps)) {
        pos = target;
        vel = 0.0;
        return true;
    }
    return false;
}

// Reusable 1D damped spring animation value with settle detection and snap helpers.
struct SpringValue {
    double pos = 0.0;
    double target = 0.0;
    double vel = 0.0;
    bool active = false;

    void snap(double value) noexcept {
        const double safe = std::isfinite(value) ? value : 0.0;
        pos = safe;
        target = safe;
        vel = 0.0;
        active = false;
    }

    bool isSettled(double posEps = 0.002, double velEps = 0.01) const noexcept {
        return std::abs(target - pos) < posEps && std::abs(vel) < velEps;
    }

    // Sets a new target and activates if not already settled; returns true if animation is active.
    bool setTarget(double nextTarget, double posEps = 0.002, double velEps = 0.01) noexcept {
        target = std::isfinite(nextTarget) ? nextTarget : pos;
        if (isSettled(posEps, velEps)) {
            pos = target;
            vel = 0.0;
            active = false;
            return false;
        }
        active = true;
        return true;
    }

    // Advances the spring by dtSec; returns true if still active, false once settled.
    bool step(
        double dtSec,
        double stiffness = 420.0,
        double damping = 39.0,
        double posEps = 0.002,
        double velEps = 0.01) noexcept {
        if (!active) return false;
        if (stepSpringScalar(pos, vel, target, dtSec, stiffness, damping, posEps, velEps)) {
            active = false;
            return false;
        }
        return true;
    }
};

} // namespace moying
