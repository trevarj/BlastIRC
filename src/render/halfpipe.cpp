#include "halfpipe.hpp"
#include "gl_state.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <cmath>
#include <core/files/resource_paths.h>
#include <render/backend/render_backend.h>
#include <render/codecs/codecs.h>
#include <render/core/shader_program.h>
#include <stdexcept>

namespace blast {
namespace {
using Atlas = games::HalfpipeAtlas;
using Phase = games::HalfpipePhase;

constexpr char vertex[] = R"glsl(
precision highp float;
attribute vec2 a_position;
uniform mat3 Transform;
uniform vec2 Surface;
uniform vec4 Box, Source, Rotation;
varying vec2 uv, local, quad;
void main() {
    vec2 p = (a_position - Rotation.zw) * Box.zw;
    local = Box.xy + vec2(dot(p, Rotation.xy), dot(p, vec2(-Rotation.y, Rotation.x)));
    uv = Source.xy + a_position * Source.zw;
    quad = a_position;
    vec3 screen = Transform * vec3(local, 1.);
    gl_Position = vec4(screen.x * 2. / Surface.x - 1., 1. - screen.y * 2. / Surface.y, 0., 1.);
}
)glsl";
constexpr char fragment[] = R"glsl(
precision highp float;
uniform vec4 Clip;
uniform sampler2D Art;
uniform float Effect;
varying vec2 uv, local, quad;
void main() {
    if (local.x < 0. || local.x > Clip.x || local.y < Clip.y || local.y > Clip.z) discard;
    if (Effect > 0.) {
        float across = abs(quad.x - .5);
        float taper = 1. - quad.y;
        float core = 1. - smoothstep(.06 * taper, .18 * taper + .02, across);
        float glow = 1. - smoothstep(.13 * taper, .36 * taper + .04, across);
        float alpha = (core * .67 + glow * .33) * taper * Effect * Clip.w;
        vec3 color = mix(vec3(1., .30, .12), vec3(1., .95, .65), core);
        gl_FragColor = vec4(color * alpha, alpha);
    } else if (Effect < 0.) {
        vec2 delta = vec2((quad.x - .5) * 2., quad.y);
        float flare = 1. - smoothstep(.08, 1., length(delta));
        float alpha = min(flare * -Effect, 1.) * Clip.w;
        gl_FragColor = vec4(mix(vec3(1., .48, .16), vec3(1., .95, .75), flare) * alpha, alpha);
    } else {
        gl_FragColor = texture2D(Art, uv) * Clip.w;
    }
}
)glsl";

struct HalfpipeGpu final : RenderExtension {
    ShaderProgram shader;
    GLuint vertices = 0, atlas = 0;
    GLint transform{}, surface{}, box{}, source{}, rotation{}, clip{}, effect{};

    void initialize() {
        if (vertices)
            return;
        const auto path = paths::assetPath("games/halfpipe/night-shift.png");
        auto image = codecs::loadImageFile(path.string());
        if (!image)
            throw std::runtime_error("Cannot decode " + path.string() + ": " + image.error());
        if (image->width != Atlas::atlasWidth || image->height != Atlas::atlasHeight)
            throw std::runtime_error("Mismatched Night Shift atlas dimensions");
        auto &pixels = image->rgba;
        for (size_t i = 4 * Atlas::panorama * Atlas::atlasWidth; i < pixels.size(); i += 4) {
            const unsigned alpha = pixels[i + 3];
            if (alpha != 255)
                for (int c = 0; c < 3; ++c)
                    pixels[i + c] = (pixels[i + c] * alpha + 127) / 255;
        }
        shader.create(vertex, fragment);
        transform = glGetUniformLocation(shader.id(), "Transform");
        surface = glGetUniformLocation(shader.id(), "Surface");
        box = glGetUniformLocation(shader.id(), "Box");
        source = glGetUniformLocation(shader.id(), "Source");
        rotation = glGetUniformLocation(shader.id(), "Rotation");
        clip = glGetUniformLocation(shader.id(), "Clip");
        effect = glGetUniformLocation(shader.id(), "Effect");
        glUseProgram(shader.id());
        glUniform1i(glGetUniformLocation(shader.id(), "Art"), 0);
        constexpr float quad[] = {0, 0, 1, 0, 0, 1, 1, 1};
        glGenBuffers(1, &vertices);
        glBindBuffer(GL_ARRAY_BUFFER, vertices);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glGenTextures(1, &atlas);
        glBindTexture(GL_TEXTURE_2D, atlas);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, image->width, image->height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, pixels.data());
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
};
} // namespace

void HalfpipePaint::setScene(const games::Halfpipe *game, bool reducedMotion) {
    game_ = game;
    reduced_ = reducedMotion;
    markPaintDirty();
}

void HalfpipePaint::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    if (!game_ || projection_.scale <= 0 || context.width <= 0 || context.opacity <= 0)
        return;
    render_detail::GlState saved;
    auto &gpu = backend.extension<HalfpipeGpu>();
    gpu.initialize();
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(gpu.shader.id());
    glBindTexture(GL_TEXTURE_2D, gpu.atlas);
    glBindBuffer(GL_ARRAY_BUFFER, gpu.vertices);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glUniformMatrix3fv(gpu.transform, 1, GL_FALSE, context.transform.m.data());
    glUniform2f(gpu.surface, context.surfaceWidth, context.surfaceHeight);

    const auto &s = game_->scene();
    const float w = context.width, h = context.height, top = projection_.transcriptReach;
    const float scale = projection_.scale, floor = projection_.floor;
    const float parkHeight = Atlas::panorama * scale;
    const float parkTop = floor - Atlas::floorY * scale;
    const float visible = w / (scale * Atlas::atlasWidth);
    glUniform4f(gpu.box, 0, parkTop, w, parkHeight);
    glUniform4f(gpu.source, (.5f - .5f * visible), 0, visible, float(Atlas::panorama) / Atlas::atlasHeight);
    glUniform4f(gpu.rotation, 1, 0, 0, 0);
    glUniform4f(gpu.clip, w, top, h, context.opacity);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    const float unit = projection_.unit();
    const auto sprite = [&](int row, int column, float x, float y, float angle, float size,
                            int facing, float opacity, bool overflight) {
        const float side = Atlas::cell * scale * size;
        const float u = float(column + (facing < 0)) * Atlas::cell / Atlas::atlasWidth;
        const float v = float(Atlas::firstRow + row * Atlas::cell) / Atlas::atlasHeight;
        glUniform4f(gpu.box, x, y, side, side);
        glUniform4f(gpu.source, u, v, float(facing * Atlas::cell) / Atlas::atlasWidth,
                    float(Atlas::cell) / Atlas::atlasHeight);
        glUniform4f(gpu.rotation, std::cos(angle), std::sin(angle), .5f, float(Atlas::contact) / Atlas::cell);
        glUniform4f(gpu.clip, w, overflight ? 0.f : top, h, opacity * context.opacity);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    };
    const float x = w * .5f + s.x * unit, y = floor - s.y * unit;
    const bool air = s.phase == Phase::Air;
    if (air) {
        if (!s.guiding)
            sprite(4, s.landingReady ? 2 : 3, w * .5f + s.landingX * unit, floor - s.landingY * unit,
                   s.landingAngle, .75f, 1, .95f, false);
        if (s.rocketFlight && s.airTime < 1.45f) {
            const float plume = 1 - s.airTime / 1.45f;
            glUniform4f(gpu.box, x, y, .95f * unit,
                        (.5f + plume * (reduced_ ? .8f : 2.3f)) * unit);
            glUniform4f(gpu.rotation, 1, 0, .5f, 0);
            glUniform4f(gpu.clip, w, 0, h, context.opacity);
            glUniform1f(gpu.effect, plume);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glUniform1f(gpu.effect, 0);
        }
    } else if (!reduced_ && s.phase == Phase::Carve && s.speed > 5) {
        const float spread = .55f + .12f * std::sin(s.elapsed * 16);
        sprite(4, 1, x - std::cos(s.angle) * s.direction * 1.2f * unit,
               y + std::sin(s.angle) * s.direction * 1.2f * unit, s.angle, spread, s.direction,
               std::min(.82f, s.speed / 18), false);
    }
    const auto rider = games::halfpipeRider(s);
    const bool impact = s.phase == Phase::Ceiling;
    const float riderX = x + rider.dx * scale;
    const float riderY = (impact ? rider.topReach(s.angle) * scale : y) + rider.dy * scale;
    sprite(rider.row, rider.column, riderX, riderY, s.angle, games::HalfpipeRider::scale,
           s.direction, 1, true);
    if (impact) {
        const float glow = s.resultTime / games::Halfpipe::ceilingResetDelay;
        glUniform4f(gpu.box, riderX, 0, 3.8f * unit, 1.5f * unit);
        glUniform4f(gpu.rotation, 1, 0, .5f, 0);
        glUniform4f(gpu.clip, w, 0, h, context.opacity);
        glUniform1f(gpu.effect, reduced_ ? -.65f : -1.5f * glow);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glUniform1f(gpu.effect, 0);
    }
}
} // namespace blast
