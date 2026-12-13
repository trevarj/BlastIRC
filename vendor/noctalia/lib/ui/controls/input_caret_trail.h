#pragma once

#include "render/core/color.h"
#include "ui/controls/input.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

// Private to input.cpp. Positions are viewport-local logical pixels; colors are premultiplied.
namespace input_caret_trail {
  using Style = Input::CaretTrailStyle;
  using Clock = std::chrono::steady_clock;
  using input_caret::Corners;

  inline Vec2 operator+(Vec2 a, Vec2 b) { return {a.x + b.x, a.y + b.y}; }
  inline Vec2 operator-(Vec2 a, Vec2 b) { return {a.x - b.x, a.y - b.y}; }
  inline Vec2 operator*(Vec2 v, float s) { return {v.x * s, v.y * s}; }
  inline Vec2 normal(Vec2 v) { return {-v.y, v.x}; }
  inline float dot(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }
  inline float length(Vec2 v) { return std::sqrt(dot(v, v)); }
  inline Vec2 center(LayoutRect r) { return {r.x + 0.5F * r.width, r.y + 0.5F * r.height}; }

  inline void retarget(Corners& current, LayoutRect old, LayoutRect target, float em) {
    const auto start = input_caret::corners(old);
    const auto end = input_caret::corners(target);
    const auto move = center(target) - center(old);
    for (std::size_t i = 0; i < current.size(); ++i) {
      const auto lag = current[i] - start[i];
      current[i] = dot(move, lag) < 0.0F ? start[i] + lag * 0.35F : start[i];
      const auto gap = current[i] - end[i];
      const float cap = 24.0F * em;
      if (dot(gap, gap) > cap * cap)
        current[i] = end[i] + gap * (cap / length(gap));
    }
  }

  inline float noise(std::uint32_t seed) {
    seed ^= seed >> 16;
    seed *= 0x7feb352dU;
    seed ^= seed >> 15;
    seed *= 0x846ca68bU;
    seed ^= seed >> 16;
    return static_cast<float>(seed >> 8) * (1.0F / 16777216.0F);
  }

  struct Vertex {
    std::array<float, 4> xyUv;
    std::array<float, 4> color;
  };

  class Mesh {
  public:
    std::vector<Vertex> vertices;

    static std::array<Vertex, 4> classic(const Corners& current, LayoutRect target, Color color, float em) {
      const auto mid = (current[0] + current[1] + current[2] + current[3]) * 0.25F;
      const auto delta = center(target) - mid;
      const float gap = length(delta);
      if (gap == 0.0F)
        return {};
      const auto direction = delta * (1.0F / gap);
      const auto side = normal(direction);
      float extent = 0.0F;
      for (const auto& p : current)
        extent = std::max(extent, std::abs(dot(p - mid, direction)));
      color.a *= std::min(1.0F, gap / (0.55F * em));
      std::array<Vertex, 4> strip;
      for (std::size_t i = 0; i < current.size(); ++i) {
        const auto d = current[i] - mid;
        const float t = 0.5F + 0.5F * dot(d, direction) / std::max(extent, 0.01F);
        const auto p = current[i] - side * (dot(d, side) * 0.58F * (1.0F - t));
        strip[i] = vertex(p, withAlpha(color, color.a * std::lerp(0.09F, 0.82F, t)));
      }
      return strip;
    }

    void blur(const Corners& previous, const Corners& current, Color color, float em, float pixel, float elapsedMs) {
      // A short shutter sampled between successive animated corners, not a halo around the idle caret.
      float travel = 0.0F;
      for (std::size_t i = 0; i < current.size(); ++i)
        travel = std::max(travel, length(previous[i] - current[i]));
      if (!(travel > 0.0F))
        return;
      const float shutter = 16.0F / std::max(elapsedMs, 1.0F);
      const float exposure = std::min({1.0F, shutter, 0.82F * em / std::max(travel, pixel)});
      color.a *= std::min(1.0F, travel * shutter / (0.44F * em));
      const int taps = static_cast<int>(std::clamp(1.0F + travel * exposure / pixel, 2.0F, 8.0F));
      vertices.reserve(8 * 30);
      for (int i = taps - 1; i >= 0; --i) {
        const float t = static_cast<float>(i) / static_cast<float>(taps - 1);
        Corners sample;
        Corners outer;
        for (std::size_t j = 0; j < sample.size(); ++j) {
          sample[j] = current[j] + (previous[j] - current[j]) * (exposure * t);
          const float feather = pixel * (0.6F + 0.65F * t);
          outer[j] = sample[j] + Vec2{(j % 2 ? 1.0F : -1.0F) * feather, (j > 1 ? 1.0F : -1.0F) * feather};
        }
        Color tint = color;
        tint.a *= (i == 0 ? 0.73F : 0.69F * (1.0F - 0.78F * t) / static_cast<float>(taps - 1));
        const auto a = vertex(sample[0], tint), b = vertex(sample[1], tint);
        const auto c = vertex(sample[2], tint), d = vertex(sample[3], tint);
        const auto oa = vertex(outer[0]), ob = vertex(outer[1]), oc = vertex(outer[2]), od = vertex(outer[3]);
        quad(a, b, c, d);
        quad(oa, ob, a, b);
        quad(oc, od, c, d);
        quad(oa, oc, a, c);
        quad(ob, od, b, d);
      }
    }

    void ribbon(Vec2 a, Vec2 b, Vec2 ra, Vec2 rb, Color ca, Color cb) {
      const auto head = vertex(a, ca), tail = vertex(b, cb);
      quad(vertex(a - ra), vertex(b - rb), head, tail);
      quad(head, tail, vertex(a + ra), vertex(b + rb));
    }

    void spark(Vec2 p, Vec2 x, Vec2 y, Color color) {
      quad(
          vertex(p - x - y, color, {-1, -1}), vertex(p + x - y, color, {1, -1}), vertex(p - x + y, color, {-1, 1}),
          vertex(p + x + y, color, {1, 1})
      );
    }

  private:
    static Vertex vertex(Vec2 p, Color c = {0, 0, 0, 0}, Vec2 uv = {}) {
      return {{p.x, p.y, uv.x, uv.y}, {c.r * c.a, c.g * c.a, c.b * c.a, c.a}};
    }

    void quad(const Vertex& a, const Vertex& b, const Vertex& c, const Vertex& d) {
      vertices.push_back(a);
      vertices.push_back(b);
      vertices.push_back(c);
      vertices.push_back(c);
      vertices.push_back(b);
      vertices.push_back(d);
    }
  };

  struct Burst {
    Vec2 head, direction, side;
    float distance = 0.0F, rearExtent = 0.0F, em = 0.0F, energy = 0.0F, opacity = 0.0F;
    Clock::time_point born;
    std::uint32_t seed = 0;

    float spread() const { return em * std::lerp(0.28F, 1.0F, energy); }

    Vec2 at(float t, float lateral = 0.0F, float drift = 0.0F) const {
      return head - direction * (distance * t + drift) + side * lateral;
    }
  };

  inline void blaze(Mesh& mesh, const Burst& b, float age, float pixel) {
    const float fade = b.opacity * (1.0F - age) * (1.0F - age);
    const float phase = 6.0F * noise(b.seed) - 7.0F * age;
    const float spread = b.spread();
    const int steps = 4 + static_cast<int>(5.0F * b.energy);
    Vec2 previous, priorRim;
    Color priorHeat;
    for (int i = 0; i <= steps; ++i) {
      const float t = static_cast<float>(i) / static_cast<float>(steps);
      const float curl = std::sin(11.0F * t + phase);
      const auto p =
          b.at(t, spread * 0.19F * curl * t, spread * age * 0.31F) + Vec2{0, -spread * (0.20F + age * 0.72F) * t};
      const float width = spread * (0.22F + curl * 0.075F) * std::sin(std::numbers::pi_v<float> * t) + pixel;
      const auto rim = b.side * width;
      const Color heat{1.0F - 0.27F * t, std::lerp(0.49F, 0.16F, t), 0.035F, fade * (1.0F - t) * 0.95F};
      if (i > 0) {
        mesh.ribbon(previous, p, priorRim, rim, priorHeat, heat);
        const auto core = [](Color c) { return lerpColor(c, {1.0F, 0.96F, 0.35F, c.a}, 0.62F); };
        mesh.ribbon(previous, p, priorRim * 0.45F, rim * 0.45F, core(priorHeat), core(heat));
      }
      previous = p;
      priorRim = rim;
      priorHeat = heat;
    }
    const auto count = 2U + static_cast<std::uint32_t>(7.0F * b.energy);
    for (std::uint32_t i = 0; i < count; ++i) {
      const auto seed = b.seed + 7U * i;
      const float t = noise(seed);
      const auto p = b.at(t, spread * (noise(seed + 1) - 0.5F) * (0.35F + age), spread * age * 0.7F)
          + Vec2{0, -spread * (0.08F + age) * (0.25F + noise(seed + 2))};
      const float r = std::max(0.8F * pixel, b.em * 0.085F * (1.0F - 0.5F * t));
      mesh.spark(p, {r, 0}, {0, r * (1.3F + age)}, {1.0F, 0.39F + 0.41F * t, 0.07F, fade});
    }
  }

  inline void lightning(Mesh& mesh, const Burst& b, float age, float pixel) {
    const int steps = std::clamp(static_cast<int>(b.distance / (0.34F * b.em)), 4, 13);
    const auto epoch = static_cast<std::uint32_t>(age * 6.0F);
    const float flash = b.opacity * (1.0F - age) * (0.80F + 0.20F * noise(b.seed + 37U * epoch));
    const float core = std::max(0.85F * pixel, 0.061F * b.em);
    const auto arc = [&](Vec2 a, Vec2 z, Vec2 side, float wa, float wz) {
      mesh.ribbon(
          a, z, side * (wa * core * 3.4F), side * (wz * core * 3.4F), {0.10F, 0.46F, 1.0F, wa * flash * 0.88F},
          {0.10F, 0.46F, 1.0F, wz * flash * 0.88F}
      );
      mesh.ribbon(
          a, z, side * (wa * core), side * (wz * core), {0.83F, 0.96F, 1.0F, wa * flash},
          {0.83F, 0.96F, 1.0F, wz * flash}
      );
    };
    Vec2 previous = b.head;
    float priorWidth = 1.0F;
    for (int i = 1; i <= steps; ++i) {
      const float t = static_cast<float>(i) / static_cast<float>(steps);
      const auto segment = b.seed + static_cast<std::uint32_t>(i);
      const float jag = i == steps ? 0.0F : (i % 2 ? -1.0F : 1.0F) * (0.25F + noise(segment));
      const auto p = b.at(t, jag * b.spread() * 0.18F);
      const float width = 1.0F - 0.77F * t;
      arc(previous, p, b.side, priorWidth, width);
      if (steps >= 6 && (i == steps / 3 || i == 2 * steps / 3)) {
        const float reach = (i == steps / 3 ? 1.0F : -1.0F) * b.em * (0.32F + 0.22F * noise(segment + 19U));
        const Vec2 elbow = p + b.side * reach * 0.56F - b.direction * b.em * 0.20F;
        const Vec2 tip = p + b.side * reach - b.direction * b.em * (0.38F + 0.32F * noise(segment + 37U));
        const auto fork = tip - p;
        const auto side = normal(fork) * (1.0F / length(fork));
        arc(p, elbow, side, width * 0.74F, width * 0.53F);
        arc(elbow, tip, side, width * 0.53F, 0.0F);
      }
      previous = p;
      priorWidth = width;
    }
  }

  inline void railgun(Mesh& mesh, const Burst& b, float age, float pixel) {
    constexpr float tau = 2.0F * std::numbers::pi_v<float>;
    const float turns = std::clamp(b.distance / (2.3F * b.em), 0.34F, 3.0F);
    const int count = std::clamp(static_cast<int>(b.distance / (0.19F * b.em)), 5, 25);
    const float spread = b.spread();
    const float phase = tau * (noise(b.seed) + age * 0.9F);
    for (int i = 0; i < count; ++i) {
      const float t = static_cast<float>(i) / static_cast<float>(count - 1);
      const float angle = phase + tau * turns * t;
      const float sine = std::sin(angle), cosine = std::cos(angle);
      for (float side : {-1.0F, 1.0F}) {
        const float depth = 0.5F + 0.5F * side * cosine;
        const auto p = b.at(
            t, side * sine * spread * (0.14F + 0.30F * t) * (1.0F + 0.42F * age), spread * (0.16F + age * 0.87F) * t
        );
        const float r = std::max(pixel, b.em * std::lerp(0.074F, 0.16F, depth)) * (1.0F - age * 0.36F);
        const float a = b.opacity * (1.0F - age) * std::lerp(0.37F, 0.96F, depth) * (1.0F - 0.44F * t);
        const auto dye = side > 0.0F ? Color{0.23F, 0.86F, 1.0F, a} : Color{0.86F, 0.42F, 1.0F, a};
        mesh.spark(p, {r, 0}, {0, r}, dye);
      }
    }
  }

  inline void torpedo(Mesh& mesh, const Burst& b, float age, float pixel) {
    const float fade = b.opacity * (1.0F - age) * (1.0F - age);
    const float spread = b.spread();
    const float drift = spread * age * 0.48F;
    const float shoulder = std::max(0.15F * b.distance, b.rearExtent + std::max(pixel, 0.28F * b.em));
    const float length = std::max(b.distance, shoulder + 0.60F * b.em);
    const float keel = std::max(0.60F * length, shoulder + 0.28F * b.em);
    const auto at = [&](float offset) { return b.at(0.0F, 0.0F, offset + drift); };
    const auto broad = b.side * std::max(1.4F * pixel, spread * (0.24F + age * 0.12F));
    const Color aqua{0.10F, 0.91F, 0.97F, fade * 0.94F};
    const Color blue{0.07F, 0.39F, 0.96F, fade * 0.53F};
    mesh.ribbon(at(0.0F), at(shoulder), {}, broad, {0.56F, 1.0F, 0.92F, fade}, aqua);
    mesh.ribbon(at(shoulder), at(keel), broad, broad * 0.45F, aqua, blue);
    mesh.ribbon(at(keel), at(length), broad * 0.45F, {}, blue, {0, 0, 0, 0});
    const auto count = 2U + static_cast<std::uint32_t>(14.0F * b.energy);
    for (std::uint32_t i = 0; i < count; ++i) {
      const auto seed = b.seed + 5U * i;
      const float t = (static_cast<float>(i) + noise(seed)) / static_cast<float>(count);
      const float taper = 1.0F - t;
      const auto p =
          b.at(t, (noise(seed + 1) - 0.5F) * spread * taper * (0.49F + age * 0.32F), drift * (1.0F + noise(seed + 2)));
      const float r = std::max(pixel, b.em * (0.058F + 0.052F * taper));
      mesh.spark(
          p, b.direction * (r * (1.0F + taper + b.energy * age)), b.side * (r * 0.7F),
          {0.25F, 0.97F, 0.93F, fade * taper}
      );
    }
  }

  inline void pixiedust(Mesh& mesh, const Burst& b, float age, float pixel) {
    const float spread = b.spread();
    const auto count = 3U + static_cast<std::uint32_t>(12.0F * b.energy);
    for (std::uint32_t i = 0; i < count; ++i) {
      const auto seed = b.seed + 11U * i;
      const float life = 0.47F + 0.53F * noise(seed + 1);
      if (age >= life)
        continue;
      const float t = (static_cast<float>(i) + noise(seed)) / static_cast<float>(count);
      const auto p = b.at(
                         t, (noise(seed + 2) - 0.5F) * spread * (0.65F + age * 1.06F),
                         (noise(seed + 3) - 0.24F) * spread * (0.30F + age * 0.78F)
                     )
          + Vec2{0, -spread * age * 0.32F};
      const float twinkle = 0.5F + 0.5F * std::sin(age * (23.0F + noise(seed + 4) * 21.0F) + 6.28F * noise(seed + 5));
      const float a = b.opacity * (1.0F - age / life) * (0.34F + 0.66F * twinkle * twinkle);
      const float r = std::max(pixel, b.em * (0.055F + noise(seed + 6) * 0.10F));
      const auto dye = lerpColor({1.0F, 0.63F, 0.82F, a}, {1.0F, 0.88F, 0.64F, a}, noise(seed + 7));
      mesh.spark(p, {r, 0}, {0, r}, dye);
      if (i % 4 == 0) {
        const float arm = r * (1.0F + 1.6F * twinkle);
        const Color white{1.0F, 0.96F, 0.81F, a * 0.74F * twinkle * twinkle};
        mesh.spark(p, {arm, 0}, {0, pixel}, white);
        mesh.spark(p, {pixel, 0}, {0, arm}, white);
      }
    }
  }

  class Effects {
  public:
    void reset() {
      m_count = 0;
      mesh.vertices.clear();
    }

    void emit(LayoutRect old, LayoutRect target, float em, float pixel, Clock::time_point now) {
      const Vec2 head = center(target);
      const Vec2 delta = head - center(old);
      const float distance = length(delta);
      if (!std::isfinite(distance) || distance < 0.75F * pixel)
        return;
      const auto direction = delta * (1.0F / distance);
      if (m_count && dot(direction, m_bursts[m_count - 1].direction) > 0.0F) {
        m_bursts[0] = m_bursts[m_count - 1];
        m_bursts[0].opacity *= 0.35F;
        m_count = 1;
      } else {
        m_count = 0;
      }
      const float energy = std::min(1.0F, distance / (3.0F * em));
      m_bursts[m_count++] = {
          head,
          direction,
          normal(direction),
          std::min(distance, em * 24.0F),
          0.5F * (std::abs(direction.x) * target.width + std::abs(direction.y) * target.height),
          em,
          energy,
          std::lerp(0.68F, 1.0F, energy),
          now,
          ++m_seed * 0x9e3779b9U
      };
    }

    void sample(Style style, Clock::time_point now, float pixel) {
      using Draw = void (*)(Mesh&, const Burst&, float, float);
      Draw draw;
      float lifetimeMs;
      std::size_t vertexBudget;
      switch (style) {
      case Style::Blaze:
        draw = blaze;
        lifetimeMs = 310.0F;
        vertexBudget = 270;
        break;
      case Style::Lightning:
        draw = lightning;
        lifetimeMs = 155.0F;
        vertexBudget = 408;
        break;
      case Style::Railgun:
        draw = railgun;
        lifetimeMs = 365.0F;
        vertexBudget = 300;
        break;
      case Style::Torpedo:
        draw = torpedo;
        lifetimeMs = 315.0F;
        vertexBudget = 132;
        break;
      case Style::Pixiedust:
        draw = pixiedust;
        lifetimeMs = 520.0F;
        vertexBudget = 138;
        break;
      default:
        return;
      }
      mesh.vertices.clear();
      if (m_count != 0)
        mesh.vertices.reserve(m_bursts.size() * vertexBudget);
      std::size_t alive = 0;
      for (std::size_t i = 0; i < m_count; ++i) {
        const auto& burst = m_bursts[i];
        const float duration = lifetimeMs * std::lerp(0.68F, 1.0F, burst.energy);
        const float age = std::chrono::duration<float, std::milli>(now - burst.born).count() / duration;
        if (age >= 1.0F)
          continue;
        draw(mesh, burst, age, pixel);
        if (alive != i)
          m_bursts[alive] = burst;
        ++alive;
      }
      m_count = alive;
    }

    Mesh mesh;

  private:
    std::array<Burst, 2> m_bursts{};
    std::size_t m_count = 0;
    std::uint32_t m_seed = 0;
  };
} // namespace input_caret_trail
