#include "aquarium.hpp"
#include "../games/aquarium.hpp"
#include "gl_state.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <core/files/resource_paths.h>
#include <cstring>
#include <render/backend/render_backend.h>
#include <render/codecs/codecs.h>
#include <render/core/shader_program.h>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace blast {
namespace {
// Grid is a nearest-sampled simulation, never a picture. Art is either the repeating
// material atlas (rows in Material order) or one transparent, linearly sampled subject.
constexpr const char *lagoonShader = R"glsl(
precision highp float;
varying vec2 uv;
uniform sampler2D Grid, Art;
uniform vec2 Extent, Origin;
uniform vec4 Field; // logical extent, grid extent
uniform vec4 Style; // time in seconds, opacity, motion, lagoon
uniform vec4 Pose;  // articulation, phase, horizontal flip, selected

vec3 tile(float type, vec2 st) {
    // One texel of wrapped gutter around every 128px tile keeps linear filtering seamless.
    vec2 cell = vec2(mod(type - 1., 5.), floor((type - 1.) / 5.));
    return texture2D(Art, (cell * 130. + 1. + fract(st) * 128.) / vec2(650., 260.)).rgb;
}
float same(float x, float y) { return 1. - step(.002, abs(x - y)); }
vec4 material() {
    vec2 grid = uv * Field.zw;
    vec2 i = min(floor(grid), Field.zw - 1.);
    vec2 texel = 1. / Field.zw;
    vec2 at = (i + .5) * texel;
    vec4 cell = texture2D(Grid, at);
    if (cell.a == 0.) discard;

    // Reconstruct local coverage rather than bilinearly interpolating material IDs.
    // A compact drop rounds off, adjacent like cells join without an internal bevel.
    vec2 f = grid - i, delta = f - .5;
    vec2 stepUV = sign(delta) * texel;
    vec4 x = texture2D(Grid, at + vec2(stepUV.x, 0.));
    vec4 y = texture2D(Grid, at + vec2(0., stepUV.y));
    vec4 xy = texture2D(Grid, at + stepUV);
    vec2 d = abs(delta);
    float cover = mix(mix(1., x.a, d.x), mix(y.a, xy.a, d.x), d.y);
    float alpha = smoothstep(.44, .64, cover);
    float height = mix(mix(1., same(x.r,cell.r), d.x),
                       mix(same(y.r,cell.r), same(xy.r,cell.r), d.x), d.y);
    vec4 above = texture2D(Grid, at - vec2(0., texel.y));
    float exposed = 1. - step(.5, i.y) * same(above.r, cell.r);
    float rim = exposed * (1. - smoothstep(.05, .49, f.y));
    float type = floor(cell.r * 255. + .5);
    vec2 p = uv * Field.xy;
    float t = Style.x;
    vec3 rgb;
    if (type == 2.) {
        // Only refract the tank's own light map. The scene and native ink are not inputs.
        float ripple = sin(p.x*.071 + t*1.6) + .52*sin(p.x*.16 - t*1.9);
        vec2 drift = vec2(sin(p.y*.058+t), ripple) * 1.7 + vec2(3.*t, -1.2*t);
        vec3 sun = tile(2., (p + drift) / vec2(219., 131.));
        float depth = smoothstep(.04, 1., uv.y);
        vec3 shallow = mix(vec3(.10,.52,.86), vec3(.16,.83,.80), Style.w);
        vec3 deep = mix(vec3(.05,.19,.53), vec3(.02,.23,.33), Style.w);
        float shaft = max(0., sin(p.x*.046 + p.y*.02 + t*.21 + .18*ripple));
        rgb = mix(shallow, deep, depth) + .65*(sun - vec3(.10,.64,.68)) +
              vec3(.08,.14,.12)*shaft*shaft*(1. - .6*depth);
        float lip = exposed * (1. - smoothstep(.04, .36, abs(f.y - .20 - .086*ripple)));
        rgb = mix(rgb, vec3(.79,1.,.98), lip*.88);
        alpha *= .60 + .20*Style.w + .18*lip;
    } else {
        vec2 st = p / 90.;
        if (type == 3. || type == 8.) st.y += cell.g * 1.75;
        if (type == 10.) st = p / 48.;
        rgb = tile(type, st);
        if (type == 1. || type == 4. || type == 5.) {
            float wet = same(above.r, 2./255.);
            rgb *= 1. - .14*wet;
            rgb += wet * vec3(.03,.10,.11) * rim;
        } else if (type == 3.) {
            rgb *= 1.16 - .40*cell.g*5.;
            alpha *= .87;
        } else if (type == 6.) {
            alpha *= .83;
        } else if (type == 7.) {
            alpha *= .86;
        } else if (type == 8.) {
            alpha *= .58 * (1. - min(.60, cell.g*1.85));
        } else if (type == 10. && cell.g > 0.) {
            rgb = mix(rgb, vec3(1.,.94,.53), .64);
        }
        rgb *= .60 + .4*height;
        rgb += rim * vec3(.20,.17,.13);
    }
    return vec4(clamp(rgb,0.,1.), alpha);
}

float bubble(vec2 p, float radius) {
    return 1. - smoothstep(.35, 1.12, abs(length(p) - radius));
}
vec4 subject() {
    float phase = Pose.y;
    vec2 q = uv;
    if (Pose.z > .5) q.x = 1. - q.x;
    if (Pose.x > 5.5) {
        // A disappearing schoolmate leaves only a brief, non-graphic plume.
        vec2 p = (uv - .5)*Extent;
        float age = phase;
        float rise = Style.z * age;
        float rings = bubble(p + vec2(0., 12.*rise), 3. + 2.*rise);
        if (Pose.x > 6.5) {
            rings += bubble(p + vec2(8., 7.*rise-3.), 2.4);
            rings += bubble(p + vec2(-7., 13.*rise+1.), 1.7);
        }
        return vec4(.85,1.,.97, min(1., rings) * (1. - smoothstep(.35, .8, age)));
    }
    vec2 world = Origin + uv * Extent;
    float wet = same(texture2D(Grid, world / Field.xy).r, 2./255.);
    float motion = Style.z * (1. - Pose.w);
    if (Pose.x == 1.) {
        float tail = 1. - smoothstep(.02,.68,q.x);
        q.y += motion * .055 * tail * sin(phase*3. + 5.*q.x);
        q.x += motion * .026 * tail * sin(phase*3.);
    } else if (Pose.x == 2.) {
        float paddle = smoothstep(.44, .94, q.y);
        q.x += motion * .066 * paddle * sin(phase*2.);
        q.y += motion * .04 * paddle * cos(phase*2.);
    } else if (Pose.x == 3.) {
        q.y += motion * .037 * sin(phase*3. + 17.*q.x) * smoothstep(.48,.85,q.y);
        q.x += motion * .016 * sin(phase*2.) * (1. - q.y);
    } else if (Pose.x == 4.) {
        q.x += motion * wet * .052 * sin(Style.x*1.16 + phase + q.y*2.) * (1. - q.y);
    }
    if (min(q.x,q.y) < 0. || max(q.x,q.y) > 1.) discard;
    vec4 color = texture2D(Art, q);
    float caustic = max(0., sin(world.x*.13 + world.y*.23 + Style.x*1.4));
    color.rgb += vec3(.025,.069,.069) * wet * caustic*caustic;
    color.rgb = mix(color.rgb, vec3(1.,.94,.65), .36*Pose.w);
    return color;
}
void main() {
    vec4 color;
    if (Pose.x < .5) color = material();
    else color = subject();
    gl_FragColor = vec4(color.rgb,1.) * (color.a * Style.y);
}
)glsl";

enum class Part { Field, Fin, Paddle, Legs, Leaf, Still, Feed, Bubbles };
struct Subject {
    const char *file;
    Part part;
};
// Species first, followed by SceneryKind, the food pellet and two alternate fish skins.
constexpr std::array subjects{
    Subject{"fish.svg", Part::Fin},       Subject{"predator.svg", Part::Fin},
    Subject{"crab.svg", Part::Legs},      Subject{"hermit.svg", Part::Legs},
    Subject{"turtle.svg", Part::Paddle},  Subject{"plant.svg", Part::Leaf},
    Subject{"coral.svg", Part::Leaf},     Subject{"wood.svg", Part::Still},
    Subject{"rock.svg", Part::Still},     Subject{"food.svg", Part::Still},
    Subject{"calico-koi.svg", Part::Fin}, Subject{"lantern-tetra.svg", Part::Fin},
};
constexpr auto firstOrnament = std::to_underlying(games::Species::Turtle) + 1;
constexpr auto pellet = firstOrnament + std::to_underlying(games::SceneryKind::Rock) + 1;
static_assert(pellet + 3 == subjects.size());

void newTexture(GLuint &id, GLint filter) {
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
void bindArt(GLuint &texture, const char *file) {
    if (texture) {
        glBindTexture(GL_TEXTURE_2D, texture);
        return;
    }
    const auto path = paths::assetPath(std::string("games/aquarium/") + file);
    const auto image = codecs::loadImageFile(path.string());
    if (!image)
        throw std::runtime_error("Cannot decode " + path.string() + ": " + image.error());
    newTexture(texture, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, image->width, image->height, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, image->rgba.data());
}

class AquariumGpu final : public RenderExtension {
  public:
    ShaderProgram shader;
    GLint transform{}, surface{}, extent{}, field{}, style{}, pose{}, origin{};
    GLuint quad = 0, grid = 0, materials = 0;
    std::array<GLuint, subjects.size()> images{};
    int columns = 0, rows = 0;
    std::uint64_t owner = 0;
    std::vector<std::uint8_t> upload;

    void initialize() {
        if (quad)
            return;
        shader.create(render_detail::vertex, lagoonShader);
        if (glGetAttribLocation(shader.id(), "a_position") != 0)
            throw std::runtime_error("Aquarium position attribute must be index zero");
        const auto location = [&](const char *name) {
            return glGetUniformLocation(shader.id(), name);
        };
        transform = location("Transform");
        surface = location("Surface");
        extent = location("Extent");
        field = location("Field");
        style = location("Style");
        pose = location("Pose");
        origin = location("Origin");
        glUseProgram(shader.id());
        glUniform1i(location("Grid"), 0);
        glUniform1i(location("Art"), 1);
        constexpr float vertices[] = {0, 0, 1, 0, 0, 1, 1, 1};
        glGenBuffers(1, &quad);
        glBindBuffer(GL_ARRAY_BUFFER, quad);
        glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
        newTexture(grid, GL_NEAREST);
    }
    void update(std::uint64_t id, const std::uint8_t *pixels, int w, int h, LayoutRect dirty) {
        glBindTexture(GL_TEXTURE_2D, grid);
        if (owner != id || columns != w || rows != h) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            owner = id;
            columns = w;
            rows = h;
        } else if (dirty.width > 0 && dirty.height > 0) {
            const int x = int(dirty.x), y = int(dirty.y), width = int(dirty.width),
                      height = int(dirty.height);
            const auto *data = pixels + (y * w + x) * 4;
            if (width != w && height > 1) {
                // GLES2 doesn't expose UNPACK_ROW_LENGTH. Pack only the changed rows.
                const auto stride = std::size_t(width) * 4;
                upload.resize(stride * height);
                for (int row = 0; row < height; ++row)
                    std::memcpy(upload.data() + row * stride, data + row * w * 4, stride);
                data = upload.data();
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, data);
        }
    }
    void destroy() override {
        glDeleteTextures(1, &grid);
        glDeleteTextures(1, &materials);
        glDeleteTextures(GLsizei(images.size()), images.data());
        glDeleteBuffers(1, &quad);
        shader.destroy();
        abandon();
    }
    void abandon() noexcept override {
        shader.abandon();
        quad = grid = materials = 0;
        images = {};
        columns = rows = 0;
        owner = 0;
    }
};
} // namespace

void AquariumNode::setGrid(const std::uint8_t *rgba, int columns, int rows, LayoutRect dirty) {
    tank_ = nullptr;
    time_ = 0;
    if (pixels_ != rgba || columns_ != columns || rows_ != rows) {
        dirty_ = {0, 0, float(columns), float(rows)};
    } else if (dirty.width > 0 && dirty.height > 0) {
        if (dirty_.width <= 0)
            dirty_ = dirty;
        else {
            const float x = std::min(dirty_.x, dirty.x), y = std::min(dirty_.y, dirty.y);
            dirty_ = {x, y, std::max(dirty_.x + dirty_.width, dirty.x + dirty.width) - x,
                      std::max(dirty_.y + dirty_.height, dirty.y + dirty.height) - y};
        }
    } else
        return;
    pixels_ = rgba;
    columns_ = columns;
    rows_ = rows;
    markPaintDirty();
}

void AquariumNode::setScene(games::Aquarium *tank, float visualTime, bool reducedMotion) {
    if (!tank) {
        setGrid(nullptr, 0, 0, {});
        return;
    }
    auto &grid = tank->materials();
    const auto dirty = grid.takeDirty();
    setGrid(reinterpret_cast<const std::uint8_t *>(grid.pixels().data()), grid.columns(),
            grid.rows(), {dirty.x, dirty.y, dirty.width, dirty.height});
    tank_ = tank;
    reduced_ = reducedMotion;
    time_ = reducedMotion ? 0 : visualTime;
    markPaintDirty(); // Fish and props can change without disturbing a single water cell.
}

void AquariumNode::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    if (!pixels_ || columns_ <= 0 || rows_ <= 0 || context.opacity <= 0)
        return;
    render_detail::GlState saved(true);
    auto &gpu = backend.extension<AquariumGpu>();
    glActiveTexture(GL_TEXTURE0);
    gpu.initialize();
    gpu.update(renderIdentity(), pixels_, columns_, rows_, dirty_);
    dirty_ = {};
    glUseProgram(gpu.shader.id());
    glUniform2f(gpu.surface, context.surfaceWidth, context.surfaceHeight);
    glUniform4f(gpu.field, context.width, context.height, float(columns_), float(rows_));
    glUniform4f(gpu.style, time_, context.opacity, reduced_ ? 0.f : 1.f, tank_ ? 1.f : 0.f);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBindBuffer(GL_ARRAY_BUFFER, gpu.quad);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glActiveTexture(GL_TEXTURE1);
    bindArt(gpu.materials, "materials.png");
    glUniformMatrix3fv(gpu.transform, 1, GL_FALSE, context.transform.m.data());
    glUniform2f(gpu.extent, context.width, context.height);
    glUniform4f(gpu.pose, float(Part::Field), 0, 0, 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    if (!tank_)
        return;

    const auto scene = tank_->scene();
    const auto draw = [&](games::Rect b, Part part, float phase, bool flip, bool selected) {
        const auto transform = context.transform * Mat3::translation(b.x, b.y);
        glUniformMatrix3fv(gpu.transform, 1, GL_FALSE, transform.m.data());
        glUniform2f(gpu.origin, b.x, b.y);
        glUniform2f(gpu.extent, b.width, b.height);
        glUniform4f(gpu.pose, float(part), phase, float(flip), float(selected));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    };
    const auto sprite = [&](std::size_t index, const auto &piece, float phase, bool flip) {
        const auto &art = subjects[index];
        bindArt(gpu.images[index], art.file);
        draw(piece.bounds, art.part, phase, flip, scene.dragging == piece.id);
    };
    for (const auto &prop : scene.scenery)
        sprite(firstOrnament + std::to_underlying(prop.kind), prop, float(prop.id % 17), false);
    for (const auto &food : scene.food)
        sprite(pellet, food, 0, false);
    for (const auto &animal : scene.animals) {
        auto skin = std::to_underlying(animal.species);
        if (animal.species == games::Species::Fish) {
            constexpr std::array school{0, 0, pellet + 1, pellet + 2};
            skin = school[animal.id % school.size()];
        }
        sprite(skin, animal, animal.phase, !animal.facingRight);
    }
    for (const auto &event : scene.events) {
        const auto kind =
            event.kind == games::AquariumEventKind::Predation ? Part::Bubbles : Part::Feed;
        draw({event.position.x - 16, event.position.y - 16, 32, 32}, kind, event.age, false, false);
    }
}
} // namespace blast
