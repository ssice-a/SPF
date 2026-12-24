#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

namespace spf {

struct Vec2f {
    float x = 0.0f;
    float y = 0.0f;
};

struct Vec3f {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    Vec3f operator+(const Vec3f& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3f operator-(const Vec3f& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3f operator*(float s) const { return {x * s, y * s, z * s}; }
};

inline float Dot3(const Vec3f& a, const Vec3f& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3f Cross3(const Vec3f& a, const Vec3f& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float LengthSq3(const Vec3f& v) { return Dot3(v, v); }
inline float Length3(const Vec3f& v) { return std::sqrt(std::max(0.0f, LengthSq3(v))); }
inline Vec3f Normalize3(const Vec3f& v) {
    const float len = Length3(v);
    return (len > 1e-6f) ? (v * (1.0f / len)) : Vec3f{0.0f, 0.0f, 1.0f};
}

// Unconditionally L-stable implicit coupled 2nd-order spring integrator (EFF v2.0.35 math).
// Never diverges regardless of stiffness, damping, or frame-rate spikes!
// Equation: x'' + c * x' + k * (x - target) = 0
struct ImplicitSpring1D {
    double value = 0.0;
    double velocity = 0.0;
    double last_target = 0.0;

    double Step(double target, double stiffness, double damping, double dt,
                bool has_min = false, double min_v = 0.0,
                bool has_max = false, double max_v = 1.0) {
        // A clamped spring must be able to settle at the reachable target.
        if (!std::isfinite(target)) target = value;
        if (has_min) target = std::max(min_v, target);
        if (has_max) target = std::min(max_v, target);
        if (stiffness <= 0.0) target = value;
        last_target = target;
        const double h = std::clamp(dt, 0.0, 0.05);
        if (h <= 1e-7) return value;
        const double k = std::max(0.0, stiffness);
        // Enforce tiny minimum damping when stiffness > 0 so an undamped spring cannot oscillate at 60Hz forever!
        const double c = (k > 0.0 && damping <= 0.0) ? 1e-3 : std::max(0.0, damping);
        const double denom = 1.0 + h * c + h * h * k;
        if (denom > 1e-12) {
            const double next_v = (velocity - h * k * (value - target)) / denom;
            const double next_x = value + h * next_v;
            if (std::isfinite(next_x) && std::isfinite(next_v)) {
                value = next_x;
                velocity = next_v;
            }
        }
        if (has_min && value < min_v) {
            value = min_v;
            if (velocity < 0.0) velocity = 0.0;
        }
        if (has_max && value > max_v) {
            value = max_v;
            if (velocity > 0.0) velocity = 0.0;
        }
        // Rest-snap deadband matching AnyActiveSpringOrInteract() so settled springs cleanly reach 0Hz idle!
        if (std::fabs(value - target) <= 1e-4 && std::fabs(velocity) <= 1e-4) {
            value = target;
            velocity = 0.0;
        }
        return value;
    }

    void Reset(double initial = 0.0) {
        value = initial;
        velocity = 0.0;
        last_target = initial;
    }
};

struct ImplicitSpring3D {
    ImplicitSpring1D sx, sy, sz;

    Vec3f Step(const Vec3f& target, double stiffness, double damping, double dt) {
        return {
            static_cast<float>(sx.Step(target.x, stiffness, damping, dt)),
            static_cast<float>(sy.Step(target.y, stiffness, damping, dt)),
            static_cast<float>(sz.Step(target.z, stiffness, damping, dt)),
        };
    }

    Vec3f Value() const {
        return {static_cast<float>(sx.value), static_cast<float>(sy.value), static_cast<float>(sz.value)};
    }
    Vec3f Velocity() const {
        return {static_cast<float>(sx.velocity), static_cast<float>(sy.velocity), static_cast<float>(sz.velocity)};
    }
    void Reset() {
        sx.Reset(0.0);
        sy.Reset(0.0);
        sz.Reset(0.0);
    }
};

// Analytical Ray vs Sphere intersection (returns true and nearest positive ray t).
inline bool RayIntersectsSphere(
    const Vec3f& ray_origin,
    const Vec3f& ray_dir_norm,
    const Vec3f& center,
    float radius,
    float& out_ray_t) {
    if (radius <= 0.0f) return false;
    const Vec3f oc = ray_origin - center;
    const float b = Dot3(oc, ray_dir_norm);
    const float c = Dot3(oc, oc) - radius * radius;
    const float disc = b * b - c;
    if (disc < 0.0f) return false;
    const float sq = std::sqrt(disc);
    float t = -b - sq;
    if (t < 0.0f) t = -b + sq;
    if (t < 0.0f) return false;
    out_ray_t = t;
    return true;
}

// Analytical Ray vs Capsule intersection (segment A->B with radius).
// Outputs nearest ray t and axial parameter hit_t in [0, 1].
inline bool RayIntersectsCapsule(
    const Vec3f& ray_origin,
    const Vec3f& ray_dir_norm,
    const Vec3f& seg_a,
    const Vec3f& seg_b,
    float radius,
    float& out_ray_t,
    float& out_hit_t) {
    const Vec3f ab = seg_b - seg_a;
    const float ab_len_sq = LengthSq3(ab);
    if (ab_len_sq < 1e-8f) {
        out_hit_t = 0.5f;
        return RayIntersectsSphere(ray_origin, ray_dir_norm, seg_a, radius, out_ray_t);
    }
    // Closest point between infinite ray and finite segment AB
    const Vec3f w0 = ray_origin - seg_a;
    const float b = Dot3(ray_dir_norm, ab);
    const float c = ab_len_sq;
    const float d = Dot3(ray_dir_norm, w0);
    const float e = Dot3(ab, w0);
    const float denom = c - b * b;

    float s_t = 0.0f;
    float r_t = 0.0f;
    if (std::fabs(denom) < 1e-6f) {
        s_t = std::clamp(e / c, 0.0f, 1.0f);
        r_t = std::max(0.0f, Dot3(seg_a + ab * s_t - ray_origin, ray_dir_norm));
    } else {
        s_t = std::clamp((e - b * d) / denom, 0.0f, 1.0f);
        r_t = std::max(0.0f, (b * s_t - d));
    }
    const Vec3f p_ray = ray_origin + ray_dir_norm * r_t;
    const Vec3f p_seg = seg_a + ab * s_t;
    if (LengthSq3(p_ray - p_seg) > radius * radius) return false;
    out_ray_t = r_t;
    out_hit_t = s_t;
    return true;
}

// Compute the nearest front-facing surface point on a 3D sphere (exact ray entry if hit,
// or closest surface point facing the ray when picked via 2D screen slack).
inline void RayHitSphereSurface(
    const Vec3f& ray_origin,
    const Vec3f& ray_dir_norm,
    const Vec3f& center,
    float radius,
    Vec3f& out_hit_world) {
    const float r = std::max(0.0f, radius);
    if (r <= 1e-5f) {
        out_hit_world = center;
        return;
    }
    float ray_t = 0.0f;
    if (RayIntersectsSphere(ray_origin, ray_dir_norm, center, r, ray_t)) {
        out_hit_world = ray_origin + ray_dir_norm * ray_t;
        return;
    }
    const float proj = std::max(0.0f, Dot3(center - ray_origin, ray_dir_norm));
    const Vec3f p_ray = ray_origin + ray_dir_norm * proj;
    const Vec3f radial = p_ray - center;
    const float rlen = Length3(radial);
    if (rlen > 1e-5f) {
        out_hit_world = center + radial * (r / rlen);
    } else {
        out_hit_world = center - ray_dir_norm * r;
    }
}

// Compute the nearest front-facing surface point on a 3D capsule (seg_a -> seg_b, radius).
// Returns the exact front entry hit when the ray pierces the capsule, or cleanly snaps onto
// the closest surface point facing the camera ray when picked via 2D screen slack.
inline void RayHitCapsuleSurface(
    const Vec3f& ray_origin,
    const Vec3f& ray_dir_norm,
    const Vec3f& seg_a,
    const Vec3f& seg_b,
    float radius,
    float& io_hit_t,
    Vec3f& out_hit_world) {
    const float r = std::max(0.0f, radius);
    const Vec3f ab = seg_b - seg_a;
    const float ab_len_sq = LengthSq3(ab);
    if (ab_len_sq < 1e-8f) {
        io_hit_t = 0.5f;
        RayHitSphereSurface(ray_origin, ray_dir_norm, seg_a, r, out_hit_world);
        return;
    }
    const float ab_len = std::sqrt(ab_len_sq);
    const Vec3f axis = ab * (1.0f / ab_len);

    // 1) Try exact analytic ray vs finite cylinder body + hemispherical endcaps.
    bool has_exact = false;
    float best_ray_t = 1e30f;
    float best_s_t = io_hit_t;

    const Vec3f oc = ray_origin - seg_a;
    const float d_dot_a = Dot3(ray_dir_norm, axis);
    const float oc_dot_a = Dot3(oc, axis);
    const Vec3f d_perp = ray_dir_norm - axis * d_dot_a;
    const Vec3f oc_perp = oc - axis * oc_dot_a;
    const float qa = Dot3(d_perp, d_perp);
    const float qb = Dot3(oc_perp, d_perp);
    const float qc = Dot3(oc_perp, oc_perp) - r * r;
    if (qa > 1e-8f) {
        const float disc = qb * qb - qa * qc;
        if (disc >= 0.0f) {
            const float sq = std::sqrt(disc);
            const float t0 = (-qb - sq) / qa;
            const float t1 = (-qb + sq) / qa;
            for (float cand_t : {t0, t1}) {
                if (cand_t >= 0.0f && cand_t < best_ray_t) {
                    const float h = oc_dot_a + cand_t * d_dot_a;
                    if (h >= 0.0f && h <= ab_len) {
                        best_ray_t = cand_t;
                        best_s_t = std::clamp(h / ab_len, 0.0f, 1.0f);
                        has_exact = true;
                    }
                }
            }
        }
    }
    float cap_t = 0.0f;
    if (RayIntersectsSphere(ray_origin, ray_dir_norm, seg_a, r, cap_t) && cap_t < best_ray_t) {
        best_ray_t = cap_t;
        best_s_t = 0.0f;
        has_exact = true;
    }
    if (RayIntersectsSphere(ray_origin, ray_dir_norm, seg_b, r, cap_t) && cap_t < best_ray_t) {
        best_ray_t = cap_t;
        best_s_t = 1.0f;
        has_exact = true;
    }
    if (has_exact) {
        io_hit_t = best_s_t;
        out_hit_world = ray_origin + ray_dir_norm * best_ray_t;
        return;
    }

    // 2) Graceful fallback when cursor fell inside 2D pixel slack outside tight 3D radius:
    //    closest point between ray and segment, then project radially onto the capsule surface.
    const float b = Dot3(ray_dir_norm, ab);
    const float d = Dot3(ray_dir_norm, oc);
    const float e = Dot3(ab, oc);
    const float denom = ab_len_sq - b * b;
    float s_t = io_hit_t;
    float r_t = 0.0f;
    if (std::fabs(denom) < 1e-6f) {
        s_t = std::clamp(e / ab_len_sq, 0.0f, 1.0f);
        r_t = std::max(0.0f, Dot3(seg_a + ab * s_t - ray_origin, ray_dir_norm));
    } else {
        s_t = std::clamp((e - b * d) / denom, 0.0f, 1.0f);
        r_t = std::max(0.0f, b * s_t - d);
    }
    io_hit_t = s_t;
    const Vec3f p_seg = seg_a + ab * s_t;
    const Vec3f p_ray = ray_origin + ray_dir_norm * r_t;
    const Vec3f radial = p_ray - p_seg;
    const float rlen = Length3(radial);
    if (rlen > 1e-5f) {
        out_hit_world = p_seg + radial * (r / rlen);
    } else {
        out_hit_world = p_seg - ray_dir_norm * r;
    }
}

// Project ray onto drag plane passing through plane_origin with plane_normal.
inline bool RayIntersectsPlane(
    const Vec3f& ray_origin,
    const Vec3f& ray_dir_norm,
    const Vec3f& plane_origin,
    const Vec3f& plane_normal,
    Vec3f& out_hit) {
    const float denom = Dot3(ray_dir_norm, plane_normal);
    if (std::fabs(denom) < 1e-5f) return false;
    const float t = Dot3(plane_origin - ray_origin, plane_normal) / denom;
    if (t < 0.0f) return false;
    out_hit = ray_origin + ray_dir_norm * t;
    return true;
}

enum class MouseFieldId : uint8_t {
    U = 0, V, X, Y, Dx, Dy, Wheel, Lmb, Rmb, Mmb, CursorVisible, OverViewport, Count
};

enum class InteractFieldId : uint8_t {
    Hovered = 0, Dragging,
    X, Y, Z,
    RawX, RawY, RawZ,
    VelX, VelY, VelZ,
    Distance, Ratio, Speed, Stroke, HitT,
    WorldX, WorldY, WorldZ,
    DeltaX, DeltaY, DeltaZ,
    Along, Perp, DeltaAlong, DeltaPerp,
    HitAngle, HitU,
    LocalX, LocalY, LocalZ,
    BoneX, BoneY, BoneZ,
    Count
};

struct MouseInputSnapshot {
    double u = 0.0, v = 0.0;
    double x = 0.0, y = 0.0;
    double dx = 0.0, dy = 0.0;
    double wheel = 0.0;
    bool lmb = false, rmb = false, mmb = false;
    bool cursor_visible = false;
    bool over_viewport = false;
    bool has_ray = false;
    Vec3f ray_origin{};
    Vec3f ray_dir{0.0f, 0.0f, 1.0f};
    Vec3f cam_forward{0.0f, 0.0f, 1.0f};

    double ReadField(MouseFieldId f) const {
        switch (f) {
            case MouseFieldId::U: return u;
            case MouseFieldId::V: return v;
            case MouseFieldId::X: return x;
            case MouseFieldId::Y: return y;
            case MouseFieldId::Dx: return dx;
            case MouseFieldId::Dy: return dy;
            case MouseFieldId::Wheel: return wheel;
            case MouseFieldId::Lmb: return lmb ? 1.0 : 0.0;
            case MouseFieldId::Rmb: return rmb ? 1.0 : 0.0;
            case MouseFieldId::Mmb: return mmb ? 1.0 : 0.0;
            case MouseFieldId::CursorVisible: return cursor_visible ? 1.0 : 0.0;
            case MouseFieldId::OverViewport: return over_viewport ? 1.0 : 0.0;
            default: return 0.0;
        }
    }
};

struct InteractRuntimeState {
    // Runtime uses static source names. This keeps target.source consistent
    // while the mouse spring is returning to rest after button release.
    const char* source = nullptr;
    bool state_changed = false;
    bool hovered = false;
    bool dragging = false;
    Vec3f raw_offset{};
    Vec3f delta_offset{};
    Vec3f smooth_offset{};
    Vec3f velocity{};
    Vec3f world_pos{};
    Vec3f local_pos{};
    Vec3f bone_pos{};
    float distance = 0.0f;
    float ratio = 0.0f;
    float speed = 0.0f;
    float stroke = 0.0f;
    float hit_t = 0.5f;
    float hit_angle = 0.0f; // Cylindrical wrap angle [-pi, pi] around limb axis (pose-invariant!)
    float hit_u = 0.5f;     // Normalized cylindrical U [0, 1] around limb axis (pose-invariant!)
    float along = 0.0f;     // Signed cm drag projected onto bone->bone_b axis (+ = slide toward bone_b)
    float perp = 0.0f;      // Perpendicular cm drag away from limb axis (pull-out / tear tension)
    float delta_along = 0.0f;
    float delta_perp = 0.0f;
    ImplicitSpring3D spring;

    void StepSpring(double stiffness, double damping, float max_distance, double stroke_decay, double dt) {
        const Vec3f target = dragging ? raw_offset : Vec3f{0.0f, 0.0f, 0.0f};
        smooth_offset = spring.Step(target, stiffness, damping, dt);
        velocity = spring.Velocity();
        distance = Length3(smooth_offset);
        ratio = (max_distance > 1e-5f) ? std::clamp(distance / max_distance, 0.0f, 1.0f) : 0.0f;
        speed = Length3(velocity);
        if (!dragging && stroke > 0.0f) {
            stroke = std::max(0.0f, stroke - static_cast<float>(stroke_decay * std::max(0.0, dt)));
        }
    }

    double ReadField(InteractFieldId f) const {
        switch (f) {
            case InteractFieldId::Hovered: return hovered ? 1.0 : 0.0;
            case InteractFieldId::Dragging: return dragging ? 1.0 : 0.0;
            case InteractFieldId::X: return smooth_offset.x;
            case InteractFieldId::Y: return smooth_offset.y;
            case InteractFieldId::Z: return smooth_offset.z;
            case InteractFieldId::RawX: return raw_offset.x;
            case InteractFieldId::RawY: return raw_offset.y;
            case InteractFieldId::RawZ: return raw_offset.z;
            case InteractFieldId::VelX: return velocity.x;
            case InteractFieldId::VelY: return velocity.y;
            case InteractFieldId::VelZ: return velocity.z;
            case InteractFieldId::Distance: return distance;
            case InteractFieldId::Ratio: return ratio;
            case InteractFieldId::Speed: return speed;
            case InteractFieldId::Stroke: return stroke;
            case InteractFieldId::HitT: return hit_t;
            case InteractFieldId::WorldX: return world_pos.x;
            case InteractFieldId::WorldY: return world_pos.y;
            case InteractFieldId::WorldZ: return world_pos.z;
            case InteractFieldId::DeltaX: return delta_offset.x;
            case InteractFieldId::DeltaY: return delta_offset.y;
            case InteractFieldId::DeltaZ: return delta_offset.z;
            case InteractFieldId::Along: return along;
            case InteractFieldId::Perp: return perp;
            case InteractFieldId::DeltaAlong: return delta_along;
            case InteractFieldId::DeltaPerp: return delta_perp;
            case InteractFieldId::HitAngle: return hit_angle;
            case InteractFieldId::HitU: return hit_u;
            case InteractFieldId::LocalX: return local_pos.x;
            case InteractFieldId::LocalY: return local_pos.y;
            case InteractFieldId::LocalZ: return local_pos.z;
            case InteractFieldId::BoneX: return bone_pos.x;
            case InteractFieldId::BoneY: return bone_pos.y;
            case InteractFieldId::BoneZ: return bone_pos.z;
            default: return 0.0;
        }
    }
};

} // namespace spf
