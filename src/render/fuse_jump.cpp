#include "fuse_jump.hpp"
#include "../theme/theme.hpp"
#include "gl_state.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <render/backend/render_backend.h>
#include <render/core/shader_program.h>

namespace blast {
namespace {
using namespace games;
constexpr auto count = 32;
constexpr char vert[] = R"glsl(
precision highp float;
attribute vec3 Corner;
uniform vec4 Marks[64];
uniform vec2 Surface;
uniform mat3 Transform;
varying vec4 Box, Data;
void main() {
    int i = int(Corner.z) * 2;
    vec4 r = Marks[i];
    Box = vec4((Corner.xy - .5) * r.zw, r.zw * .5);
    Data = Marks[i + 1];
    vec3 p = Transform * vec3(r.xy + Corner.xy * r.zw, 1.);
    gl_Position = vec4(p.x * 2. / Surface.x - 1., 1. - p.y * 2. / Surface.y, 0., 1.);
}
)glsl";
constexpr char frag[] = R"glsl(
precision highp float;
varying vec4 Box, Data;
uniform vec3 Accent, Paper;
uniform vec4 Frame;
const vec3 gold = vec3(1., .76, .31), ice = vec3(.34, .87, .93),
           heat = vec3(1., .38, .32), lilac = vec3(.76, .65, .99),
           alarm = vec3(1., .21, .13), coal = vec3(.045, .023, .04),
           dark = vec3(.063, .095, .14), white = vec3(1., .98, .86);
float fill(float d) { return 1. - smoothstep(-.48, .48, d); }
float line(float d, float r) { return fill(abs(d) - r); }
float roundbox(vec2 p, vec2 h, float r) {
    vec2 d = abs(p) - h + r;
    return min(max(d.x, d.y), 0.) + length(max(d, 0.)) - r;
}
float diamond(vec2 p) { return (abs(p.x) + abs(p.y)) * .707; }
vec3 warm(float tier) { return tier < .5 ? ice : tier < 1.5 ? lilac : gold; }
vec4 sky(vec2 p) {
    vec2 pos = p + Box.zw;
    vec2 grid = vec2(pos.x - Box.z, pos.y + Frame.y);
    float lattice = line(mod(grid.x + 17., 34.) - 17., .35)
                  + line(mod(grid.y + 17., 34.) - 17., .35);
    float rivet = fill(length(mod(grid + 17., 34.) - 17.) - 1.1);
    float stripe = line(mod(grid.y + 68., 136.) - 68., .55);
    float edge = 1. - smoothstep(0., 32., Box.z - abs(p.x));
    float below = smoothstep(.83, 1., pos.y / (2. * Box.w));
    vec3 band = mix(Accent, ice, smoothstep(0., 1., Data.y) * .70);
    band = mix(band, lilac, smoothstep(1., 2., Data.y) * .89);
    band = mix(band, gold, smoothstep(2., 3., Data.y) * .85);
    vec3 rgb = mix(Paper, band, min(.85, .12 * Data.y + .26 * edge + .18 * stripe
                                        + .09 * lattice + .38 * rivet));
    rgb = mix(rgb, heat, below * .40);
    return vec4(rgb, .17 + min(.34, .08 * lattice + .16 * rivet + .05 * stripe + .1 * edge) + below * .18);
}
vec4 ledge(vec2 p) {
    float kind = Data.y, intact = Data.z, tape = Data.w;
    float halfWidth = Box.z - 1.;
    float k = p.y + Box.w;
    float badge = roundbox(vec2(p.x, k - 16.), vec2(halfWidth - 1., 13.), 4.);
    vec3 color = kind < .5 ? Accent : kind < 1.5 ? ice : kind < 2.5 ? gold
               : kind < 3.5 ? lilac : kind < 4.5 ? vec3(.48, .97, .68) : alarm;
    float plate = fill(badge) * tape * .93;
    vec3 panel = mix(Paper, color, .10);
    panel = mix(panel, color, line(badge + .65, .46) * .34);
    if (kind > 4.5) {
        float tooth = abs(mod(p.x + 5., 10.) - 5.) - .76 * k;
        float edge = max(abs(p.x) - halfWidth, min(tooth, 5.6 - k));
        float tread = fill(max(edge, k - 10.));
        float stripe = line(mod(p.x + k + Frame.w * 10., 10.) - 5., 2.45);
        vec3 teeth = mix(white, alarm, smoothstep(2.5, 5., k));
        vec3 rail = mix(coal, alarm, stripe * fill(k - 9.));
        vec3 face = mix(teeth, rail, smoothstep(5., 5.8, k));
        return vec4(mix(panel, face, tread), max(plate, tread) * intact);
    }
    float rim = roundbox(vec2(p.x, k - 6.), vec2(halfWidth, 4.), 2.);
    float shine = line(rim + .85, .55) * step(p.y, 5. - Box.w);
    float seam = line(p.y - 7. + Box.w, .45) * step(6., abs(p.x));
    float rivets = fill(length(vec2(abs(p.x) - halfWidth + 4., p.y + Box.w - 6.)) - .79);
    vec3 face = mix(color * .60, color, max(seam, shine));
    face = mix(face, white, rivets * .9);
    float tread = fill(rim);
    if (kind > 3.5) {
        float coil = line(k - 7. + 2.1 * sin(p.x * .91), .76) * step(abs(p.x), halfWidth - 8.);
        face = mix(face, dark, coil);
    } else if (kind > 2.5) {
        float dash = fill(max(abs(mod(p.x + 6., 12.) - 6.) - 3.5, abs(k - 5.5) - 1.));
        face = mix(face, lilac, dash);
    } else if (kind > 1.5) {
        float crack = abs(p.x + k * .8 - 1.8 * sin(k * .77));
        face = mix(face, dark, fill(crack - .92));
        if (intact < .999)
            tread *= 1. - fill(crack - (1. - intact) * 2.7);
    }
    return vec4(mix(panel, face, tread), max(plate, tread) * intact);
}
vec4 boots(vec2 p) {
    vec2 q = vec2(abs(p.x), p.y);
    float cuff = roundbox(q + vec2(-5.1, 5.6), vec2(4.5, 1.9), .9);
    float shaft = roundbox(q + vec2(-5.1, .6), vec2(3.9, 5.), 1.);
    float toe = roundbox(q - vec2(7.2, 3.6), vec2(6.5, 3.9), 2.4);
    float d = min(cuff, min(shaft, toe));
    float laces = line(abs(q.y + 1.8) - 1.1, .52) * fill(abs(q.x - 5.1) - 2.);
    float tread = fill(q.y - 4.5) + .55 * line(q.y - 6., .6) * step(1.6, mod(q.x, 3.));
    vec3 face = mix(dark, ice, fill(cuff + .85));
    face = mix(face, gold, fill(toe + .85) * tread);
    face = mix(face, white, max(laces, line(toe + 1.4, .48) * step(9., q.x) * step(q.y, 3.)));
    return vec4(face, fill(d));
}
vec4 prize(vec2 p) {
    float kind = Data.y;
    if (kind > 7.5) {
        vec4 pair = boots(p * vec2(1.2, .92));
        float ticks = fill(max(abs(abs(p.x) - 5.8) - 3.5, abs(p.y - 9.4) - .78));
        return vec4(mix(pair.rgb, ice, ticks), max(pair.a, ticks));
    }
    vec3 c = kind < 1.5 ? gold : kind < 2.5 ? ice : kind < 3.5 ? lilac
           : kind < 5.5 ? ice : kind < 6.5 ? vec3(.54, .99, .65) : gold;
    float d = kind < .5 ? diamond(p) - 4.9 : roundbox(p, vec2(7.5), 3.5);
    float mark;
    if (kind < 1.5) {
        mark = line(d + 2., .45) + fill(diamond(p + vec2(1., 1.5)) - 1.35);
    } else if (kind < 2.5) {
        mark = line(max(abs(p.x) - 3.1, abs(p.y + .75) - 3.8 + max(0., p.y) * .5), .64);
    } else if (kind < 3.5) {
        mark = line(length(p + vec2(0., 1.)) - 3.2, .78) * step(-.6, p.y);
    } else if (kind < 4.5) {
        mark = fill(length(p + vec2(0., 1.2)) - 2.8) + line(abs(p.x + p.y * .14), .48) * step(0., p.y) * step(p.y, 5.5);
    } else if (kind < 5.5) {
        mark = fill(diamond(vec2(p.x * 1.45, p.y + .4)) - 3.4) + fill(diamond(p - vec2(0., 4.4)) - 1.4);
    } else if (kind < 6.5) {
        mark = line(length(vec2(abs(p.x) - 2.2, p.y)) - 2.45, .73);
    } else {
        mark = 0.;
    }
    vec3 face = mix(dark, c, fill(d + 1.25) * (kind < .5 ? .80 : .18));
    face = mix(face, c, max(line(d + .72, .62), mark * .90));
    return vec4(mix(face, white, step(1., mark) * .7), max(fill(d), .19 * fill(d - 2.2)));
}
vec4 hazard(vec2 p) {
    if (Data.y > .5) {
        vec2 q = abs(p) * vec2(.85, 1.);
        float r = length(q);
        float saw = min(max(q.x, q.y), (q.x + q.y) * .707) - 7.45;
        float pull = line(r - 10. + 4.5 * Frame.w, .72);
        vec3 face = mix(alarm, white, max(smoothstep(8.2, 10., r), .8 * pull));
        face = mix(face, coal, fill(r - 6.55));
        float crossbar = fill(max(abs(abs(p.x) - abs(p.y)) * .707 - 1.1, r - 5.));
        face = mix(face, white, crossbar);
        return vec4(mix(coal, face, fill(saw)), fill(saw - .88));
    }
    float x = abs(p.x);
    float hull = max(max(x - 8.8, abs(p.y + .5) - 7.), x + abs(p.y + .5) - 12.1);
    float wing = max(max(6. - x, x - 11.7),
                     max(-p.y - 4. - 1.25 * (x - 7.), p.y - 4. + 2.35 * (x - 7.)));
    float fang = max(abs(x - 5.) + .48 * (p.y - 5.) - 2.2, abs(p.y - 6.4) - 3.4);
    float d = min(hull, min(wing, fang));
    float mask = max(x - 7.2, abs(p.y + .7) - 4. + .45 * max(0., x - 5.));
    float eyes = max(abs(x - 3.8) - 2.35, abs(p.y - .35 + (x - 2.) * .5) - 1.18);
    float scan = line(x - 15. + Frame.w * 16., .8) * step(7., x);
    vec3 face = mix(white, alarm, fill(d + 1.05) * (1. - .7 * scan));
    face = mix(face, coal, fill(mask));
    face = mix(face, white, fill(eyes));
    return vec4(mix(coal, face, fill(d)), fill(d - 1.));
}
vec4 courier(vec2 p) {
    float tilt = Data.y;
    vec2 q = vec2(p.x - .17 * tilt * p.y, p.y);
    float shell = roundbox(q + vec2(0., 1.), vec2(9., 9.5), 4.8);
    float antenna = max(abs(q.x + 5.8) - .82, abs(q.y + 10.) - 3.7);
    float tip = length(q + vec2(5.8, 13.2)) - 1.5;
    float foot = roundbox(vec2(abs(q.x) - 5.15, q.y - 9.), vec2(3.2, 2.6), 1.35);
    float visor = roundbox(q - vec2(tilt * 1.7, -3.1), vec2(6.7, 3.95), 2.8);
    float eye = length(q - vec2(tilt * 2.8 + 1.65, -3.2)) - 1.32;
    float latch = roundbox(q - vec2(0., 4.5), vec2(3., 1.2), .75);
    float d = min(min(shell, tip), min(foot, antenna));
    vec3 face = mix(dark, gold * (.85 - .011 * q.y), fill(shell + 1.12));
    face = mix(face, ice, fill(foot + .8) * .76);
    face = mix(face, dark, fill(visor));
    face = mix(face, ice, fill(eye) + .75 * fill(tip));
    face = mix(face, white, .76 * fill(latch) + .47 * line(shell + 1.5, .47) * step(q.y, -5.));
    if (Data.w < 0.)
        face = mix(face, heat * .6, .56);
    float rim = Data.z > .1 ? line(length(p) - 15.1, .83) : 0.;
    vec4 body = vec4(mix(ice, face, fill(d)), max(fill(d), rim * min(1., Data.z)));
    if (Data.w > 0.) {
        vec4 pair = boots(vec2(p.x, (p.y - 8.7) * 1.12));
        body = vec4(mix(body.rgb, pair.rgb, pair.a), max(body.a, pair.a));
    }
    return body;
}
vec4 exhaust(vec2 p) {
    float tier = Data.y, t = Data.z;
    vec3 c = warm(tier);
    if (tier < .5) {
        float arc = line(length(vec2(p.x, p.y * 1.3)) - 10.1, 1.2) * step(0., p.y);
        return vec4(c, arc * min(1., t * 7.));
    }
    if (tier < 1.5) {
        float spiral = line(p.x - 8. * sin(p.y * .37 - t * 29. + 1.7), 1.13);
        float span = fill(abs(p.y) - Box.w + 1.) * (1. - smoothstep(0., Box.w, p.y));
        return vec4(c, spiral * span * min(1., t * 7.));
    }
    float y = (p.y + Box.w) / (2. * Box.w);
    if (tier > 2.5) {
        float x = abs(p.x) - 6.5 - y * 1.8;
        float jet = fill(abs(x) - (2.5 - 1.9 * y));
        float speed = line(mod(p.y + t * 96. * Frame.z, 13.) - 6.5, 1.) * fill(abs(x) - 4.);
        vec3 face = mix(ice, gold, line(x, .92) * (1. - y));
        return vec4(face, max(jet, speed) * (1. - y) * min(1., t * 7.));
    }
    float taper = pow(1. - y, 1.28) * 6.5;
    float sway = sin(y * 8. + t * 22.) * y * Frame.z;
    float f = abs(p.x + sway);
    vec3 face = mix(heat, gold, fill(f - taper * .66));
    face = mix(face, white, fill(f - taper * .33) * (1. - y));
    float ions = fill(abs(mod(p.x + p.y * .51, 6.) - 3.) - .75);
    float alpha = max(fill(f - taper), .42 * ions * fill(f - taper - 3.5) * (1. - y));
    return vec4(face, alpha * min(1., t * 5.) * (1. - .84 * y));
}
vec4 pulse(vec2 p) {
    float kind = Data.y, life = Data.z;
    if (kind > 9.5) {
        float reach = 9. + (1. - life) * 11. * Frame.z;
        float shock = line(length(vec2(p.x, p.y * 3.)) - reach, 1.55);
        float kick = line(abs(p.x) + p.y - reach + 6., .95) * fill(abs(p.y + 4.) - 3.6);
        return vec4(mix(ice, gold, kick), max(shock, kick) * life);
    }
    vec3 c = kind == 2. || kind >= 8. ? gold
           : kind == 7. ? heat : kind == 3. || kind == 6. ? lilac : ice;
    float outwards = mix(8., 4. + (1. - life) * 13., Frame.z);
    float r = kind == 0. || kind == 1. ? length(vec2(p.x, p.y * 2.)) : diamond(p);
    float shape = line(r - outwards, .85) * life;
    if (kind > 1.)
        shape = max(shape, line(abs(p.x) - abs(p.y), .54) * line(r - outwards - 2., 2.1) * life);
    if (kind >= 8.)
        shape = max(shape, line(r - outwards * .70, .62) * life * .84);
    return vec4(c, shape);
}
void main() {
    vec2 p = Box.xy;
    vec4 color;
    if (Data.x < .5) color = sky(p);
    else if (Data.x < 1.5) color = ledge(p);
    else if (Data.x < 2.5) color = prize(p);
    else if (Data.x < 3.5) color = hazard(p);
    else if (Data.x < 4.5) color = vec4(ice, fill(roundbox(p, vec2(1.5, 5.5), 1.2)));
    else if (Data.x < 5.5) color = exhaust(p);
    else if (Data.x < 6.5) color = courier(p);
    else if (Data.x < 7.5) color = pulse(p);
    else {
        float dash = fill(abs(mod(p.x + 7., 14.) - 7.) - 4.2);
        float rail = line(p.y, .6) * dash;
        color = vec4(gold, rail * .69);
    }
    float alpha = clamp(color.a * Frame.x, 0., 1.);
    gl_FragColor = vec4(color.rgb * alpha, alpha);
}
)glsl";

struct JumpGpu final : RenderExtension {
    ShaderProgram shader;
    GLuint vertices = 0;
    GLint marks{}, surface{}, transform{}, accent{}, paper{}, frame{};
    void initialize() {
        if (vertices)
            return;
        shader.create(vert, frag);
        marks = glGetUniformLocation(shader.id(), "Marks[0]");
        surface = glGetUniformLocation(shader.id(), "Surface");
        transform = glGetUniformLocation(shader.id(), "Transform");
        accent = glGetUniformLocation(shader.id(), "Accent");
        paper = glGetUniformLocation(shader.id(), "Paper");
        frame = glGetUniformLocation(shader.id(), "Frame");
        constexpr auto corners = [] {
            std::array<float, count * 18> data{};
            auto *out = data.data();
            for (int i = 0; i < count; ++i)
                for (auto corner : {0, 1, 2, 2, 1, 3}) {
                    *out++ = float(corner & 1);
                    *out++ = float(corner >> 1);
                    *out++ = float(i);
                }
            return data;
        }();
        glGenBuffers(1, &vertices);
        glBindBuffer(GL_ARRAY_BUFFER, vertices);
        glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners.data(), GL_STATIC_DRAW);
    }
    void destroy() override {
        glDeleteBuffers(1, &vertices);
        vertices = 0;
        shader.destroy();
    }
    void abandon() noexcept override {
        vertices = 0;
        shader.abandon();
    }
};
enum class Shape { Sky, Ledge, Prize, Hazard, Shot, Exhaust, Courier, Pulse, Record };
struct Batch {
    GLint marks;
    std::array<float, count * 8> data;
    int n = 0;
    void flush() {
        if (n) {
            glUniform4fv(marks, n * 2, data.data());
            glDrawArrays(GL_TRIANGLES, 0, n * 6);
            n = 0;
        }
    }
    void add(Rect r, Shape shape, float a = 0, float b = 0, float c = 0) {
        auto *d = data.data() + n * 8;
        *d++ = r.x;
        *d++ = r.y;
        *d++ = r.width;
        *d++ = r.height;
        *d++ = float(shape);
        *d++ = a;
        *d++ = b;
        *d = c;
        if (++n == count)
            flush();
    }
};
Rect expanded(Rect r, float by) {
    return {r.x - by, r.y - by, r.width + 2 * by, r.height + 2 * by};
}
} // namespace

void FuseJumpPaint::setScene(const games::FuseJump *game, bool reducedMotion) {
    game_ = game;
    reduced_ = reducedMotion;
    markPaintDirty();
}

void FuseJumpPaint::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    if (!game_ || context.opacity <= 0)
        return;
    const auto scene = game_->scene();
    render_detail::GlState saved;
    auto &gpu = backend.extension<JumpGpu>();
    gpu.initialize();
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(gpu.shader.id());
    glBindBuffer(GL_ARRAY_BUFFER, gpu.vertices);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glUniformMatrix3fv(gpu.transform, 1, GL_FALSE, context.transform.m.data());
    glUniform2f(gpu.surface, context.surfaceWidth, context.surfaceHeight);
    glUniform4f(gpu.frame, context.opacity, reduced_ ? 0 : std::fmod(scene.climbOffset * .28f, 136.f),
                reduced_ ? 0.f : 1.f, reduced_ ? 0.f : std::fmod(scene.elapsed, 1.2f) / 1.2f);
    const auto color = [](GLint location, Color value) {
        glUniform3f(location, value.r, value.g, value.b);
    };
    color(gpu.accent, themeForegroundColor("primary"));
    color(gpu.paper, themeForegroundColor("surface_container_high"));
    Batch batch{.marks = gpu.marks, .data = {}};
    const auto visible = [&](Rect r) { return r.y < context.height && r.y + r.height > 0; };
    const auto projected = [&](Rect r) {
        r.y -= scene.camera;
        return r;
    };
    if (!foreground_) {
        batch.add({0, 0, context.width, context.height}, Shape::Sky,
                  std::clamp(scene.altitude / 440.f, 0.f, 3.f));
        if (scene.previousBestLine) {
            const auto marker = projected({0, *scene.previousBestLine - 5, context.width, 10});
            if (visible(marker))
                batch.add(marker, Shape::Record);
        }
        for (const auto &p : scene.platforms) {
            auto bounds = projected(p.bounds);
            bounds.y -= 2;
            bounds.height = p.source ? 31 : 12;
            if (visible(bounds) && p.integrity > 0)
                batch.add(bounds, Shape::Ledge, float(p.kind), p.integrity, p.source ? 1.f : 0.f);
        }
    } else {
        const auto wrapped = [&](Rect r, Shape kind, float a = 0, float b = 0, float c = 0) {
            if (!visible(r))
                return;
            batch.add(r, kind, a, b, c);
            if (r.x < 0) {
                r.x += context.width;
                batch.add(r, kind, a, b, c);
            } else if (r.x + r.width > context.width) {
                r.x -= context.width;
                batch.add(r, kind, a, b, c);
            }
        };
        for (const auto &pickup : scene.pickups)
            wrapped(projected(expanded(pickup.bounds, 4)), Shape::Prize, float(pickup.kind));
        for (const auto &h : scene.hazards)
            wrapped(projected(expanded(h.bounds, 5)), Shape::Hazard, float(h.kind));
        for (const auto &s : scene.shots)
            wrapped(projected({s.position.x - 3, s.position.y - 7, 6, 14}), Shape::Shot);
        for (const auto &e : scene.feedback)
            if (!reduced_ || e.kind >= JumpFeedbackKind::Spark)
                wrapped(projected({e.position.x - 22, e.position.y - 22, 44, 44}), Shape::Pulse,
                        float(e.kind), e.life);
        const auto body = projected(expanded(scene.player, 7));
        if (scene.bootsThrust > 0) {
            wrapped({body.x + body.width * .5f - 13, body.y + body.height - 4, 26,
                     reduced_ ? 14.f : 58.f}, Shape::Exhaust, 3, scene.bootsThrust);
        } else if (scene.thrust > 0) {
            const float length = scene.thrustKind == JumpBoostKind::Rocket ? 44.f
                               : scene.thrustKind == JumpBoostKind::Propeller ? 25.f : 14.f;
            wrapped({body.x + body.width * .5f - 12, body.y + body.height - 11, 24,
                     reduced_ ? length * .65f : length}, Shape::Exhaust, float(scene.thrustKind),
                    scene.thrust);
        }
        wrapped(body, Shape::Courier, std::clamp(scene.velocity.x / 165, -1.f, 1.f),
                scene.shields ? 1.5f : scene.protection * 1.65f,
                scene.state == RunState::Dead ? -1.f : scene.bootsThrust);
    }
    batch.flush();
}
} // namespace blast
