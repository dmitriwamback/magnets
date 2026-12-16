//
// Created by Dmitri on 2026-11-16.
//

#include "DipoleModel.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "../../util/collision/EPA.h"
#include "../../util/collision/GJK.h"

namespace {

constexpr int    kSubsteps           = 4;
constexpr int    kVelocityIterations = 8;
constexpr int    kPositionIterations = 1;
constexpr double kFriction           = 0.4;
constexpr double kSlopFraction       = 0.01; // allowed overlap, relative to magnet size
constexpr double kCorrection         = 0.4;  // share of the overlap removed per pass

using Polygon = std::vector<glm::dvec2>;

double cross(const glm::dvec2 &a, const glm::dvec2 &b) { return a.x * b.y - a.y * b.x; }
glm::dvec2 cross(double w, const glm::dvec2 &r) { return {-w * r.y, w * r.x}; }

// Counter-clockwise convex hull, so vertex order and duplicates don't matter.
template <typename Vertices>
Polygon hull(const Vertices &vertices) {
    Polygon p;
    for (const auto &v : vertices) p.emplace_back(v.position.x, v.position.y);
    std::sort(p.begin(), p.end(), [](const glm::dvec2 &a, const glm::dvec2 &b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });
    if (p.size() < 3) return p;

    Polygon h(2 * p.size());
    size_t k = 0;
    for (size_t i = 0; i < p.size(); i++) {
        while (k >= 2 && cross(h[k - 1] - h[k - 2], p[i] - h[k - 2]) <= 0) k--;
        h[k++] = p[i];
    }
    for (size_t i = p.size() - 1, lower = k + 1; i > 0; i--) {
        while (k >= lower && cross(h[k - 1] - h[k - 2], p[i - 1] - h[k - 2]) <= 0) k--;
        h[k++] = p[i - 1];
    }
    h.resize(k - 1);
    return h;
}

struct Edge {
    glm::dvec2 a, b, normal; // outward normal
};

// The edge whose outward normal best matches dir.
Edge bestEdge(const Polygon &p, const glm::dvec2 &dir) {
    Edge best{};
    double bestDot = -2.0;
    for (size_t i = 0; i < p.size(); i++) {
        const glm::dvec2 a = p[i], b = p[(i + 1) % p.size()];
        const glm::dvec2 n = glm::normalize(glm::dvec2(b.y - a.y, a.x - b.x));
        const double d = glm::dot(n, dir);
        if (d > bestDot) {
            bestDot = d;
            best = {a, b, n};
        }
    }
    return best;
}

// Keeps the part of the segment where dot(p, n) >= offset.
Polygon clip(const Polygon &seg, const glm::dvec2 &n, double offset) {
    Polygon out;
    if (seg.size() < 2) return seg;
    const double d0 = glm::dot(seg[0], n) - offset;
    const double d1 = glm::dot(seg[1], n) - offset;
    if (d0 >= 0) out.push_back(seg[0]);
    if (d1 >= 0) out.push_back(seg[1]);
    if (d0 * d1 < 0) out.push_back(seg[0] + (seg[1] - seg[0]) * (d0 / (d0 - d1)));
    return out;
}

Polygon contactPoints(const Polygon &A, const Polygon &B, const glm::dvec2 &normal, double tolerance) {
    const Edge eA = bestEdge(A, normal);
    const Edge eB = bestEdge(B, -normal);

    const bool aIsReference = glm::dot(eA.normal, normal) >= glm::dot(eB.normal, -normal);
    const Edge &ref = aIsReference ? eA : eB;
    const Edge &inc = aIsReference ? eB : eA;

    const glm::dvec2 tangent = glm::normalize(ref.b - ref.a);
    Polygon seg = {inc.a, inc.b};
    seg = clip(seg, tangent, glm::dot(ref.a, tangent));
    seg = clip(seg, -tangent, -glm::dot(ref.b, tangent));

    Polygon points;
    for (const auto &p : seg)
        if (glm::dot(p - ref.a, ref.normal) <= tolerance) points.push_back(p);
    return points;
}

struct Contact {
    size_t i, j;
    glm::dvec2 normal, rI, rJ;
    double normalMass, tangentMass;
    double normalImpulse = 0.0, tangentImpulse = 0.0;
};

// World-space geometry, built once and then reused.
struct Shape {
    std::vector<Vertex> world;
    Polygon hull;
    double radius = 0.0; // bounding circle around the magnet's position
};

Shape makeShape(const Magnet &m) {
    Shape s;
    s.world = m.GetTransformedVertices();
    s.hull = hull(s.world);
    for (const auto &p : s.hull) s.radius = std::max(s.radius, glm::length(p - glm::dvec2(m.position)));
    return s;
}

void translate(Shape &s, const glm::dvec2 &offset) {
    for (auto &v : s.world) v.position += glm::vec2(offset);
    for (auto &p : s.hull) p += offset;
}

// GJK/EPA wrapper. Returns false if there is no usable collision.
bool detect(const Shape &a, const Shape &b, const glm::dvec2 &centreDelta, glm::dvec2 &normal, double &depth) {

    const double reach = a.radius + b.radius;
    if (glm::dot(centreDelta, centreDelta) > reach * reach) return false;
    if (a.hull.size() < 3 || b.hull.size() < 3) return false;

    Collision c = GJK::PerformGJK(a.world, b.world);
    if (!c.collided) return false;

    normal = glm::dvec2(c.normal.x, c.normal.y);
    depth = std::abs(static_cast<double>(c.depth));
    const double length = glm::length(normal);
    if (!(length > 1e-9) || !std::isfinite(depth)) return false;

    normal /= length;
    if (glm::dot(normal, centreDelta) < 0.0) normal = -normal;
    return true;
}

}

void DipoleModel::Populate(Magnet &magnet, glm::dvec2 dipole, double strength) {
    auto d = Dipole(dipole, strength);
    dipoles.emplace_back(d);
    magnets.push_back(magnet);
}

void DipoleModel::Step(float deltaTime) {
    const size_t n = magnets.size();
    const double dt = static_cast<double>(deltaTime) / kSubsteps;

    std::vector<double> invMass(n), invInertia(n);
    for (size_t i = 0; i < n; i++) {
        const double w_ = magnets[i].scale.x, h_ = magnets[i].scale.y;
        invMass[i] = 1.0 / magnets[i].mass;
        invInertia[i] = 12.0 / (magnets[i].mass * (w_ * w_ + h_ * h_));
    }

    auto slopFor = [&](size_t i, size_t j) {
        return kSlopFraction * std::min({std::abs((double) magnets[i].scale.x), std::abs((double) magnets[i].scale.y),
                                         std::abs((double) magnets[j].scale.x), std::abs((double) magnets[j].scale.y)});
    };

    auto applyImpulse = [&](const Contact &c, const glm::dvec2 &P) {
        magnets[c.i].velocity -= P * invMass[c.i];
        magnets[c.i].angularVelocity -= cross(c.rI, P) * invInertia[c.i];
        magnets[c.j].velocity += P * invMass[c.j];
        magnets[c.j].angularVelocity += cross(c.rJ, P) * invInertia[c.j];
    };

    auto relativeVelocity = [&](const Contact &c) {
        const glm::dvec2 vI = glm::dvec2(magnets[c.i].velocity) + cross((double) magnets[c.i].angularVelocity, c.rI);
        const glm::dvec2 vJ = glm::dvec2(magnets[c.j].velocity) + cross((double) magnets[c.j].angularVelocity, c.rJ);
        return vJ - vI;
    };

    for (int step = 0; step < kSubsteps; step++) {
        // 1. Magnetic forces and torques -> velocities
        std::vector<glm::dvec2> forces(n, glm::dvec2(0));
        std::vector<double> torques(n, 0.0);

        for (size_t i = 0; i < n; i++) {
            const glm::dvec2 mI = dipoles[i].GetDipole() * dipoles[i].Strength();
            glm::dvec2 netField(0);

            for (size_t j = 0; j < n; j++) {
                if (i == j) continue;

                const glm::dvec2 mJ = dipoles[j].GetDipole() * dipoles[j].Strength();
                const glm::dvec2 r = magnets[i].position - magnets[j].position;

                if (glm::length(r) >= R) continue;

                double d;
                const glm::dvec2 r_hat = soften(r, d);

                netField  += w(r) * B(r_hat, mJ, d);
                forces[i] += calculateForce(mJ, mI, r_hat, r, d);
            }
            torques[i] = torque(netField, mI);
        }

        for (size_t i = 0; i < n; i++) {
            magnets[i].velocity += forces[i] * invMass[i] * dt;
            magnets[i].velocity *= 1.0 - linearDrag * dt;
            magnets[i].angularVelocity += torques[i] * invInertia[i] * dt;
            magnets[i].angularVelocity *= 1.0 - angularDrag * dt;
        }

        // 2. Find contacts
        std::vector<Shape> shapes(n);
        for (size_t i = 0; i < n; i++) shapes[i] = makeShape(magnets[i]);

        std::vector<Contact> contacts;
        for (size_t i = 0; i < n; i++) {
            for (size_t j = i + 1; j < n; j++) {
                glm::dvec2 normal;
                double depth;
                const glm::dvec2 delta = magnets[j].position - magnets[i].position;
                if (!detect(shapes[i], shapes[j], delta, normal, depth)) continue;

                const glm::dvec2 tangent(-normal.y, normal.x);
                for (const auto &p : contactPoints(shapes[i].hull, shapes[j].hull, normal, slopFor(i, j))) {
                    Contact c{};
                    c.i = i;
                    c.j = j;
                    c.normal = normal;
                    c.rI = p - glm::dvec2(magnets[i].position);
                    c.rJ = p - glm::dvec2(magnets[j].position);

                    auto effectiveMass = [&](const glm::dvec2 &axis) {
                        const double a = cross(c.rI, axis), b = cross(c.rJ, axis);
                        return 1.0 / (invMass[i] + invMass[j] + a * a * invInertia[i] + b * b * invInertia[j]);
                    };
                    c.normalMass = effectiveMass(normal);
                    c.tangentMass = effectiveMass(tangent);
                    contacts.push_back(c);
                }
            }
        }

        // 3. Sequential impulses: no bounce, Coulomb friction
        for (int it = 0; it < kVelocityIterations; it++) {
            for (auto &c : contacts) {
                const double vn = glm::dot(relativeVelocity(c), c.normal);
                const double oldN = c.normalImpulse;
                c.normalImpulse = std::max(oldN - vn * c.normalMass, 0.0);
                applyImpulse(c, c.normal * (c.normalImpulse - oldN));

                const glm::dvec2 tangent(-c.normal.y, c.normal.x);
                const double vt = glm::dot(relativeVelocity(c), tangent);
                const double limit = kFriction * c.normalImpulse;
                const double oldT = c.tangentImpulse;
                c.tangentImpulse = std::clamp(oldT - vt * c.tangentMass, -limit, limit);
                applyImpulse(c, tangent * (c.tangentImpulse - oldT));
            }
        }

        // 4. Integrate positions
        for (size_t i = 0; i < n; i++) {
            const double dTheta = magnets[i].angularVelocity * dt;
            magnets[i].rotation += dTheta;
            dipoles[i].Rotate(dTheta);
            magnets[i].position += magnets[i].velocity * dt;
        }

        // 5. Remove remaining overlap gently
        // Rebuild once, since the magnets have just moved and rotated.
        for (size_t i = 0; i < n; i++) shapes[i] = makeShape(magnets[i]);

        for (int it = 0; it < kPositionIterations; it++) {
            for (size_t i = 0; i < n; i++) {
                for (size_t j = i + 1; j < n; j++) {
                    glm::dvec2 normal;
                    double depth;
                    const glm::dvec2 delta = magnets[j].position - magnets[i].position;
                    if (!detect(shapes[i], shapes[j], delta, normal, depth)) continue;

                    const double amount = std::max(depth - slopFor(i, j), 0.0) * kCorrection;
                    const glm::dvec2 correction = normal * (amount / (invMass[i] + invMass[j]));
                    magnets[i].position -= correction * invMass[i];
                    magnets[j].position += correction * invMass[j];
                    translate(shapes[i], -correction * invMass[i]);
                    translate(shapes[j], correction * invMass[j]);
                }
            }
        }
    }
}

void DipoleModel::Render(Shader& shader, float deltaTime) {
    for (int i = 0; i < magnets.size(); i++) {
        Magnet& magnet = magnets[i];
        Dipole dipole = dipoles[i];

        glm::mat4 model = ComputeModelMatrix(glm::vec3(magnet.position, 0.0f), glm::vec3(0.0f, 0.0f, magnet.rotation), glm::vec3(magnet.scale, 1.0f));
        shader.SetMatrix4("model", model);
        shader.SetVector2("magnetCenter", magnet.position);
        shader.SetFloat("momentAngle", (float)dipole.TotalAngle());
        magnet.Render(deltaTime);
    }
}

void DipoleModel::Empty() {
    magnets.clear();
    dipoles.clear();
}