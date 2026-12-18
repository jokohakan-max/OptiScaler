#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>

namespace GTXLabCamera
{
struct Projection
{
    float scale;
    float offset;
};

// Limit of the left-handed D3D projection for normal and reversed depth.
// The conventional finite formula can produce inf/inf or 0*inf.
inline std::uint32_t Bits(float x)
{
    std::uint32_t bits;
    std::memcpy(&bits, &x, sizeof(bits));
    return bits;
}

inline bool Infinite(float nearPlane, float farPlane, Projection& p)
{
    // MSVC Release uses /fp:fast. Classify the plane bits explicitly.
    const auto n = Bits(nearPlane);
    const auto f = Bits(farPlane);
    constexpr std::uint32_t inf = 0x7f800000u;
    if (n == 0 || f == 0 || n > inf || f > inf)
        return false;
    if (f == inf && n < inf)
    {
        p = { 1.f, -nearPlane };
        return true;
    }
    if (n == inf && f < inf)
    {
        p = { 0.f, farPlane };
        return true;
    }
    return false;
}

struct Direction
{
    float x, y, z;
    float Dot(const Direction& d) const { return x * d.x + y * d.y + z * d.z; }
    bool Unit() const { return std::abs(Dot(*this) - 1.f) < 0.01f; }
    bool Cut(const Direction& previous) const { return previous.Unit() && Unit() && Dot(previous) < 0.50f; }
};

inline bool Basis(Direction r, Direction u, Direction f)
{
    return r.Unit() && u.Unit() && f.Unit() && std::abs(r.Dot(u)) < 0.01f &&
           std::abs(r.Dot(f)) < 0.01f && std::abs(u.Dot(f)) < 0.01f;
}

// The shortcut is local to a fixed 4x session. A menu change takes priority.
struct Switch
{
    bool held = false;
    bool reduced = false;
    bool Update(bool eligible, bool pressed, bool foreground)
    {
        if (!eligible)
            reduced = false;
        const bool edge = eligible && foreground && pressed && !held;
        held = pressed;
        if (edge)
            reduced = !reduced;
        return edge;
    }
};
}
