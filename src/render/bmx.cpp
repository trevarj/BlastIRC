#include "bmx.hpp"
#include "gl_state.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/files/resource_paths.h>
#include <render/backend/render_backend.h>
#include <render/codecs/codecs.h>
#include <render/core/shader_program.h>
#include <stdexcept>

namespace blast {
namespace {
using games::Bmx;
using games::BmxPhase;

constexpr int finishU = 1216, finishV = 602, finishWidth = 34, finishHeight = 42;

constexpr char vertex[] = R"glsl(
precision highp float;
attribute vec4 Corner;
uniform mat3 Transform;
uniform vec2 Surface;
varying vec2 uv, local;
void main() {
    local = Corner.xy;
    uv = Corner.zw / vec2(2048., 1024.);
    vec3 screen = Transform * vec3(local, 1.);
    gl_Position = vec4(screen.x * 2. / Surface.x - 1., 1. - screen.y * 2. / Surface.y, 0., 1.);
}
)glsl";
constexpr char fragment[] = R"glsl(
precision highp float;
uniform vec3 Bounds;
uniform sampler2D Art;
varying vec2 uv, local;
void main() {
    if (local.x < 0. || local.x > Bounds.x || local.y < 0. || local.y > Bounds.y) discard;
    gl_FragColor = texture2D(Art, uv) * Bounds.z;
}
)glsl";

struct Vertex { float x, y, u, v; };
struct BmxGpu final : RenderExtension {
    ShaderProgram shader;
    GLint transform{}, surface{}, bounds{};
    GLuint vertices = 0, atlas = 0;
    std::array<Vertex, 6 * 192> data;
    unsigned n = 0;

    void initialize() {
        if (vertices)
            return;
        const auto path = paths::assetPath("games/bmx/ridge.png");
        auto image = codecs::loadImageFile(path.string());
        if (!image)
            throw std::runtime_error("Cannot decode " + path.string() + ": " + image.error());
        if (image->width != 2048 || image->height != 1024)
            throw std::runtime_error("Mismatched Signal Ridge atlas dimensions");
        auto &pixels = image->rgba;
        for (size_t i = 4 * 270 * 2048; i < pixels.size(); i += 4) {
            const unsigned alpha = pixels[i + 3];
            if (alpha != 255)
                for (int c = 0; c < 3; ++c)
                    pixels[i + c] = (pixels[i + c] * alpha + 127) / 255;
        }
        for (int y = 0; y < finishHeight; ++y)
            for (int x = 0; x < finishWidth; ++x) {
                std::array<unsigned char, 4> color{};
                const int stripe = y - 3 - (x - 6) / 10;
                if (x >= 4 && x <= 6 && y >= 1 && y <= 40)
                    color = x == 4 ? std::array<unsigned char, 4>{242, 207, 142, 255}
                                   : std::array<unsigned char, 4>{127, 79, 45, 255};
                if (x >= 7 && x <= 31 && stripe >= 0 && stripe <= 16) {
                    const bool contrasting = stripe == 0 || stripe == 16 || x == 31 ||
                                             ((x - 7) / 4 + (stripe - 1) / 4) % 2;
                    color = contrasting ? std::array<unsigned char, 4>{36, 36, 41, 255}
                                        : std::array<unsigned char, 4>{253, 247, 224, 255};
                }
                std::copy(color.begin(), color.end(), pixels.begin() +
                          4 * ((finishV + y) * 2048 + finishU + x));
            }
        shader.create(vertex, fragment);
        transform = glGetUniformLocation(shader.id(), "Transform");
        surface = glGetUniformLocation(shader.id(), "Surface");
        bounds = glGetUniformLocation(shader.id(), "Bounds");
        glUseProgram(shader.id());
        glUniform1i(glGetUniformLocation(shader.id(), "Art"), 0);
        glGenBuffers(1, &vertices);
        glGenTextures(1, &atlas);
        glBindTexture(GL_TEXTURE_2D, atlas);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2048, 1024, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glGenerateMipmap(GL_TEXTURE_2D);
    }

    void destroy() override {
        glDeleteTextures(1, &atlas);
        glDeleteBuffers(1, &vertices);
        shader.destroy();
        abandon();
    }
    void abandon() noexcept override {
        shader.abandon();
        vertices = atlas = 0;
    }
    void flush() {
        if (n) {
            glBufferData(GL_ARRAY_BUFFER, n * sizeof(Vertex), data.data(), GL_STREAM_DRAW);
            glDrawArrays(GL_TRIANGLES, 0, n);
            n = 0;
        }
    }
    void quad(Vertex a, Vertex b, Vertex c, Vertex d) {
        data[n++] = a;
        data[n++] = b;
        data[n++] = c;
        data[n++] = a;
        data[n++] = c;
        data[n++] = d;
        if (n == data.size())
            flush();
    }
    void sprite(float x, float y, float angle, float scale, float u, float v,
                float w, float h, float pivotX, float pivotY) {
        const float cosine = std::cos(angle) * scale, sine = std::sin(angle) * scale;
        const auto corner = [&](float a, float b) {
            const float dx = a - pivotX, dy = b - pivotY;
            return Vertex{x + dx * cosine + dy * sine, y - dx * sine + dy * cosine, u + a, v + b};
        };
        quad(corner(0, 0), corner(w, 0), corner(w, h), corner(0, h));
    }
    void rider(float x, float y, float angle, float scale, int frame, float weight) {
        const float u = frame * 256.f;
        if (weight == 0 || frame == 7) {
            sprite(x, y, angle, scale, u, 768, 256, 256, 128, 182);
            return;
        }
        static constexpr std::array columns{0.f, 68.f, 105.f, 141.f, 173.f, 211.f, 256.f};
        static constexpr std::array rows{0.f, 44.f, 65.f, 84.f, 95.f, 113.f, 139.f, 160.f, 182.f, 256.f};
        static constexpr auto weights = [] {
            const auto smooth = [](float t) { return t * t * (3 - 2 * t); };
            std::array<std::array<float, columns.size()>, rows.size()> grid{};
            for (std::size_t j = 0; j < rows.size(); ++j) {
                const float body = smooth(std::clamp((160 - rows[j]) / 76, 0.f, 1.f));
                const float handY = (rows[j] - 95) / 22;
                for (std::size_t i = 0; i < columns.size(); ++i) {
                    const float handX = (columns[i] - 173) / 56;
                    grid[j][i] = body * smooth(std::min(1.f, handX * handX + handY * handY));
                }
            }
            return grid;
        }();
        const float cosine = std::cos(angle) * scale, sine = std::sin(angle) * scale;
        const float reach = weight * Bmx::leanReach * 132;
        const float drop = std::max(0.f, weight) * Bmx::leanDrop * 132;
        const auto row = [&](auto &points, std::size_t j) {
            const float b = rows[j];
            for (std::size_t i = 0; i < columns.size(); ++i) {
                const float a = columns[i], blend = weights[j][i];
                const float dx = a - 128 + reach * blend, dy = b - 182 + drop * blend;
                points[i] = {x + dx * cosine + dy * sine, y - dx * sine + dy * cosine, u + a, 768 + b};
            }
        };
        std::array<Vertex, columns.size()> points[2];
        row(points[0], 0);
        for (std::size_t j = 1; j < rows.size(); ++j) {
            auto &top = points[(j - 1) & 1];
            auto &bottom = points[j & 1];
            row(bottom, j);
            for (std::size_t i = 1; i < columns.size(); ++i)
                quad(top[i - 1], top[i], bottom[i], bottom[i - 1]);
        }
    }
};
} // namespace

void BmxPaint::setScene(const games::Bmx *game, float dockHeight, bool reducedMotion) {
    game_ = game;
    dockHeight_ = dockHeight;
    reduced_ = reducedMotion;
    markPaintDirty();
}

void BmxPaint::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    if (!game_ || dockHeight_ <= 0 || context.width <= 0 || context.opacity <= 0)
        return;
    render_detail::GlState saved;
    auto &gpu = backend.extension<BmxGpu>();
    gpu.initialize();
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(gpu.shader.id());
    glBindTexture(GL_TEXTURE_2D, gpu.atlas);
    glBindBuffer(GL_ARRAY_BUFFER, gpu.vertices);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), nullptr);
    glUniformMatrix3fv(gpu.transform, 1, GL_FALSE, context.transform.m.data());
    glUniform2f(gpu.surface, context.surfaceWidth, context.surfaceHeight);
    const auto &s = game_->scene();
    const float w = context.width, h = context.height, top = h - dockHeight_;
    glUniform3f(gpu.bounds, w, h, context.opacity);
    const double datum = .67 * Bmx::ground(s.x).y + .23 * Bmx::ground(s.x + 3.5).y +
                         .10 * Bmx::ground(s.x - 2).y;
    const float reach = std::max(2.4f, float(s.y - datum) + 2.4f);
    const float unit = std::min({dockHeight_ / 5.2f, w / 18.f, h / reach});
    const float x = w * .5f, baseline = h + unit * float(datum - 1.05);
    const double left = s.x - x / unit;
    const auto layer = [&](float start, float end, float rate) {
        const float u = reduced_ ? 0.f : float(std::fmod(s.x * rate, 2048.));
        const float right = u + w * (end - start) / dockHeight_;
        gpu.quad({0, top, u, start}, {w, top, right, start}, {w, h, right, end}, {0, h, u, end});
    };
    layer(2, 270, 3.5f);
    layer(300, 545, 11.f);

    constexpr int samples = 4, period = 12 * samples;
    auto index = static_cast<long long>(std::floor(left * samples));
    double world = double(index) / samples;
    float a = float(world - left) * unit;
    auto surface = Bmx::ground(world);
    float ay = baseline - float(surface.y) * unit;
    while (a < w) {
        const float u = 4 + float((index % period + period) % period) * (1016.f / period);
        const float next = u + 1016.f / period;
        world = double(++index) / samples;
        const float b = float(world - left) * unit;
        const auto point = Bmx::ground(world);
        const float by = baseline - float(point.y) * unit;
        if (surface.slope > 0 && point.slope <= 0 && surface.y > 1.1)
            gpu.sprite(a, ay, 0, unit / 96, 1100, 592, 80, 96, 11, 94);
        if (ay < h || by < h) {
            const float bottomA = std::max(h, ay), bottomB = std::max(h, by);
            const float texA = std::min(750.f, 554 + (bottomA - ay) * 55 / unit);
            const float texB = std::min(750.f, 554 + (bottomB - by) * 55 / unit);
            gpu.quad({a, ay, u, 554}, {b, by, next, 554},
                     {b, bottomB, next, texB}, {a, bottomA, u, texA});
        }
        a = b;
        ay = by;
        surface = point;
    }

    const float flag = float(Bmx::finishX - left) * unit;
    if (flag >= -2.f * unit && flag <= w + unit * .25f)
        gpu.sprite(flag, baseline - float(Bmx::ground(Bmx::finishX).y) * unit, 0, unit / 16,
                   finishU, finishV, finishWidth, finishHeight, 5, 40);
    const float y = baseline - float(s.y) * unit;
    const float dx = float(Bmx::wheelBase * .5) * unit * std::cos(s.angle);
    const float dy = float(Bmx::wheelBase * .5) * unit * std::sin(s.angle);
    if (!reduced_ && s.phase == BmxPhase::Ride && s.rearContact && s.speed > 5) {
        const float spray = unit / 120 * (1 + .13f * s.flow + .16f * std::sin(s.elapsed * 18));
        gpu.sprite(x - dx, y + dy + float(Bmx::wheelRadius) * unit, s.angle, spray,
                   1300, 593, 184, 74, 184, 66);
    }
    for (int sign : {-1, 1})
        gpu.sprite(x + sign * dx, y - sign * dy, -s.wheelAngle, unit / 300,
                   1824, 552, 192, 192, 96, 96);
    const int frame = s.phase == BmxPhase::Bail ? 7 : s.trick ? 6
                      : s.pedaling && !reduced_ ? int(s.elapsed * 8) % 4 : 0;
    gpu.sprite(x, y, s.angle, unit / 132, frame == 7 ? 1656.f : 1496.f, 572, 160, 176, 80, 120);
    gpu.rider(x, y, s.angle, unit / 132, frame, s.weight);
    gpu.flush();
}
} // namespace blast
