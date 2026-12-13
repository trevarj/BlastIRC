#include "graphics.hpp"
#include "../theme/theme.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <render/backend/render_backend.h>
#include <render/core/renderer.h>
#include <render/core/shader_program.h>
#include <stdexcept>
#include <ui/controls/image.h>

namespace blast {
namespace {
constexpr const char *vertex = R"glsl(
precision highp float;
attribute vec2 a_position;
uniform mat3 Transform;
uniform vec2 Surface, Extent;
varying vec2 uv;
void main() {
    uv = a_position;
    vec3 p = Transform * vec3(a_position * Extent, 1.0);
    gl_Position = vec4(p.x / Surface.x * 2.0 - 1.0, 1.0 - p.y / Surface.y * 2.0, 0.0, 1.0);
}
)glsl";
constexpr const char *postShader = R"glsl(
precision highp float;
varying vec2 uv;
uniform sampler2D Image;
uniform vec2 Logical;
uniform vec3 Background;
uniform float Split, Desaturate, SplitAge, BackgroundOpacity;
void main() {
    vec2 st = vec2(uv.x, 1.0 - uv.y);
    float side = uv.x < 0.5 ? -1.0 : 1.0;
    st.x -= side * Split / Logical.x;
    if (st.x < 0.0 || st.x > 1.0 || (side < 0.0 && st.x > 0.5) || (side > 0.0 && st.x < 0.5)) {
        gl_FragColor = vec4(Background, BackgroundOpacity);
        return;
    }
    vec4 core = texture2D(Image, st);
    vec3 c = core.rgb;
    float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = mix(c, vec3(l), Desaturate);
    float local = SplitAge - min(floor(uv.y * Logical.y / 24.0) * 0.03, 0.3);
    float fade = Split > 0.0 && local >= 0.0 ? 1.0 - 0.35 * sin(clamp(local / 0.85, 0.0, 1.0) * 3.14159265) : 1.0;
    c = mix(Background, c, fade);
    gl_FragColor = vec4(clamp(c, 0.0, 1.0), core.a);
}
)glsl";

constexpr const char *ionBreachShader = R"glsl(
precision highp float;
varying vec2 uv;
uniform vec2 Extent;
uniform vec4 Mask;   // surface center, half extent
uniform vec4 Wave;   // source, corner radius, UI scale
uniform vec3 Phase;  // progress, full, opacity
void main() {
    vec2 p = uv * Extent;
    vec2 q = abs(p - Mask.xy) - Mask.zw + Wave.z;
    float edge = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - Wave.z;
    float clip = 1.0 - smoothstep(-1.0, 0.0, edge);
    vec2 d = (p - Wave.xy) / Wave.w;
    float t = Phase.x;
    float full = Phase.y;
    float reach = min(mix(70.0, 140.0, full), (Extent.x - Wave.x) / Wave.w);
    float travel = smoothstep(0.04, 1.0, t);
    float radius = reach * (1.0 - (1.0 - travel) * (1.0 - travel));
    // Flatten the fronts into the line in a tight IRC gutter.
    vec2 v = vec2(d.x, d.y * clamp(reach * Wave.w / Extent.y, 1.7, 5.0));
    float r = length(v);
    float arc = v.y / max(1.0, r);
    float ripple = sin(arc * 13.0 + 5.0 * t) + 0.55 * sin(arc * 27.0 - 8.0 * t);
    float front = r - radius + full * ripple * smoothstep(0.0, 0.3, t) * 2.2;
    float echo = front + min(radius * 0.36, 20.0) - 1.7 * ripple;
    float breakup = smoothstep(0.62, 0.96, t) * full;
    float arcs = 1.0 - breakup * smoothstep(-0.7, 0.4, sin(35.0 * arc + ripple * 2.0));
    float rim = (1.0 - smoothstep(0.55, 1.65, abs(front))) * arcs;
    float wake = (1.0 - smoothstep(0.0, 11.0, abs(front + 3.0))) * arcs;
    float inner = full * smoothstep(0.08, 0.28, t) * arcs *
                  (1.0 - smoothstep(0.45, 2.1, abs(echo)));
    float core = (1.0 - smoothstep(0.0, 5.0, length(d))) * (1.0 - smoothstep(0.09, 0.26, t));
    float halo = (1.0 - smoothstep(0.0, 14.0, length(d))) * (1.0 - smoothstep(0.0, 0.4, t));
    float fade = 1.0 - smoothstep(0.58, 1.0, t);
    // Concentrate the hot core in the clear leading inset; keep ink contrast over the wake.
    float gain = mix(0.18, 0.38, full) + 0.42 * (1.0 - smoothstep(0.0, 4.0, d.x));
    float blue = (rim + 0.32 * wake + 0.45 * halo) * gain;
    float violet = inner * gain * 0.85;
    float white = core * mix(0.35, 0.95, full);
    float sum = blue + violet + white;
    vec3 rgb = vec3(0.08, 0.89, 1.0) * blue + vec3(0.62, 0.32, 1.0) * violet +
               vec3(0.87, 0.99, 1.0) * white;
    gl_FragColor = vec4(rgb, sum) * (clip * fade * Phase.z / max(1.0, sum));
}
)glsl";

struct VisualState {
    std::uint64_t revision = 1;
    float split = 0, desaturate = 0, splitAge = 0;
} visuals;

// Custom draws share a GLES context with the native renderer. Restore every state we change.
struct GlState {
    GLint program{}, framebuffer{}, viewport[4]{}, scissor[4]{}, buffer{}, activeTexture{},
        texture{};
    GLint srcRgb{}, dstRgb{}, srcAlpha{}, dstAlpha{}, eqRgb{}, eqAlpha{};
    GLint attribute{}, attributeSize{}, attributeType{}, attributeNormalized{}, attributeStride{},
        attributeBuffer{};
    void *attributePointer = nullptr;
    GLboolean blend{}, scissorEnabled{};
    GlState() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_SCISSOR_BOX, scissor);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        glGetIntegerv(GL_BLEND_SRC_RGB, &srcRgb);
        glGetIntegerv(GL_BLEND_DST_RGB, &dstRgb);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcAlpha);
        glGetIntegerv(GL_BLEND_DST_ALPHA, &dstAlpha);
        glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqRgb);
        glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqAlpha);
        blend = glIsEnabled(GL_BLEND);
        scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &attribute);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &attributeSize);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &attributeType);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &attributeNormalized);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &attributeStride);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &attributeBuffer);
        glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &attributePointer);
    }
    ~GlState() {
        restoreTarget();
        glUseProgram(program);
        glBindBuffer(GL_ARRAY_BUFFER, attributeBuffer);
        glVertexAttribPointer(0, attributeSize, attributeType, attributeNormalized, attributeStride,
                              attributePointer);
        if (attribute)
            glEnableVertexAttribArray(0);
        else
            glDisableVertexAttribArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        glActiveTexture(activeTexture);
        glBlendFuncSeparate(srcRgb, dstRgb, srcAlpha, dstAlpha);
        glBlendEquationSeparate(eqRgb, eqAlpha);
        if (blend)
            glEnable(GL_BLEND);
        else
            glDisable(GL_BLEND);
    }
    void restoreTarget() const {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
        if (scissorEnabled)
            glEnable(GL_SCISSOR_TEST);
        else
            glDisable(GL_SCISSOR_TEST);
    }
};

struct Program {
    ShaderProgram shader;
    GLint transform{}, surface{}, extent{};
    void create(const char *fragment) {
        shader.create(vertex, fragment);
        // All programs contain exactly one attribute; the linker assigns index zero.
        if (glGetAttribLocation(shader.id(), "a_position") != 0)
            throw std::runtime_error("native postprocess position attribute must be index zero");
        transform = location("Transform");
        surface = location("Surface");
        extent = location("Extent");
    }
    GLint location(const char *name) const { return glGetUniformLocation(shader.id(), name); }
    void use(const CustomDrawContext &context) const {
        glUseProgram(shader.id());
        glUniformMatrix3fv(transform, 1, GL_FALSE, context.transform.m.data());
        glUniform2f(surface, context.surfaceWidth, context.surfaceHeight);
        glUniform2f(extent, context.width, context.height);
    }
};
class VisualPostprocess final : public RenderExtension {
  public:
    Program postProgram, breachProgram;
    GLint breachMask{}, breachWave{}, breachPhase{};
    GLuint buffer = 0;
    GLuint snapshot = 0;
    int snapshotWidth = 0, snapshotHeight = 0;
    GLint postImage{}, postLogical{}, postBackground{}, postBackgroundOpacity{}, postSplit{},
        postDesaturate{}, postAge{};
    void initializeQuad() {
        if (buffer)
            return;
        constexpr float quad[] = {0, 0, 1, 0, 0, 1, 1, 1};
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    }
    void initializeBreach() {
        if (breachProgram.shader.isValid())
            return;
        initializeQuad();
        breachProgram.create(ionBreachShader);
        breachMask = breachProgram.location("Mask");
        breachWave = breachProgram.location("Wave");
        breachPhase = breachProgram.location("Phase");
    }
    void initialize() {
        if (postProgram.shader.isValid())
            return;
        initializeQuad();
        postProgram.create(postShader);
        postImage = postProgram.location("Image");
        postLogical = postProgram.location("Logical");
        postBackground = postProgram.location("Background");
        postBackgroundOpacity = postProgram.location("BackgroundOpacity");
        postSplit = postProgram.location("Split");
        postDesaturate = postProgram.location("Desaturate");
        postAge = postProgram.location("SplitAge");
    }
    void destroy() override {
        if (buffer)
            glDeleteBuffers(1, &buffer);
        if (snapshot)
            glDeleteTextures(1, &snapshot);
        buffer = snapshot = 0;
        snapshotWidth = snapshotHeight = 0;
        postProgram.shader.destroy();
        breachProgram.shader.destroy();
    }
    void abandon() noexcept override {
        buffer = snapshot = 0;
        snapshotWidth = snapshotHeight = 0;
        postProgram.shader.abandon();
        breachProgram.shader.abandon();
    }
    void quad() const {
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    static void texture(GLuint value) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, value);
    }
};

Color alpha(Color color, float amount) {
    color.a *= amount;
    return color;
}
void rect(RenderBackend &backend, const CustomDrawContext &context, Color fill, Color border,
          float rounding, float borderWidth) {
    RoundedRectStyle style;
    style.fill = alpha(fill, context.opacity);
    style.border = alpha(border, context.opacity);
    style.radius = rounding;
    style.borderWidth = borderWidth;
    backend.drawRect(context.surfaceWidth, context.surfaceHeight, context.width, context.height,
                     style, context.transform);
}
} // namespace

struct MaterialNode::Impl {
    MaterialKind kind;
    Color fill{};
    bool hovered = false;
    float radius = -1;
    std::uint64_t theme = 0;
    explicit Impl(MaterialKind value) : kind(value) {}
};
MaterialNode::MaterialNode(MaterialKind kind) : impl(std::make_unique<Impl>(kind)) {}
MaterialNode::~MaterialNode() = default;
void MaterialNode::setMessage(Color fill, bool hovered) {
    auto &p = *impl;
    if (p.fill == fill && p.hovered == hovered)
        return;
    p.fill = fill;
    p.hovered = hovered;
    markPaintDirty();
}
void MaterialNode::sync() {
    const float radius =
        impl->kind == MaterialKind::Message ? themeBubbleRadius() * .75f : themeCornerRadius();
    if (impl->theme != themeRevision() || impl->radius != radius) {
        impl->theme = themeRevision();
        impl->radius = radius;
        markPaintDirty();
    }
}
LayoutSize MaterialNode::doMeasure(Renderer &renderer, const LayoutConstraints &constraints) {
    LayoutSize result{};
    for (const auto &child : children())
        if (child->visible() && child->participatesInLayout()) {
            const auto size = child->measure(renderer, constraints);
            result.width = std::max(result.width, size.width);
            result.height = std::max(result.height, size.height);
        }
    return constraints.constrain(result);
}
void MaterialNode::doLayout(Renderer &renderer) {
    for (const auto &child : children())
        if (child->visible()) {
            if (child->participatesInLayout())
                child->arrange(renderer, {0, 0, width(), height()});
            else
                child->layout(renderer);
        }
}
void MaterialNode::doArrange(Renderer &renderer, const LayoutRect &bounds) {
    setPosition(bounds.x, bounds.y);
    setSize(bounds.width, bounds.height);
    doLayout(renderer);
}
void MaterialNode::draw(RenderBackend &backend, const CustomDrawContext &incoming) const {
    const auto &p = *impl;
    const auto &context = incoming;
    if (context.width <= 0 || context.height <= 0 || context.opacity <= 0)
        return;
    const float scale = themeScale();
    const float radius =
        p.kind == MaterialKind::Message
            ? std::min({themeBubbleRadius() * .75f, context.width * .5f, context.height * .5f})
            : themeCornerRadius();
    const auto panelBorder = [&p] {
        const bool conversation = p.kind == MaterialKind::Conversation;
        return withAlpha(themeForegroundColor(conversation ? "primary" : "outline_variant"),
                         conversation ? .7f : .6f);
    };
    if (p.kind == MaterialKind::Backdrop) {
        rect(backend, context, themeSurfaceColor("background"), rgba(0, 0, 0, 0), 0, 0);
    } else if (p.kind == MaterialKind::Panel || p.kind == MaterialKind::Conversation) {
        rect(backend, context, themeSurfaceColor("surface_container_low"), panelBorder(), radius,
             scale);
    } else {
        rect(backend, context, p.fill,
             withAlpha(themeColor(p.hovered ? "tertiary" : "outline_variant"),
                       p.hovered ? .35f : .3f),
             radius, scale);
    }
}

void IonBreachNode::setWave(LayoutRect surface, float radius, float originX, float originY,
                            float scale, float progress, bool full) {
    surface_ = surface;
    radius_ = radius;
    originX_ = originX;
    originY_ = originY;
    scale_ = scale;
    progress_ = progress;
    full_ = full;
    markPaintDirty();
}
void IonBreachNode::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    GlState saved;
    auto &gpu = backend.extension<VisualPostprocess>();
    gpu.initializeBreach();
    gpu.breachProgram.use(context);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    const float w = surface_.width * .5f, h = surface_.height * .5f;
    glUniform4f(gpu.breachMask, surface_.x + w, surface_.y + h, w, h);
    glUniform4f(gpu.breachWave, originX_, originY_, std::min({radius_, w, h}), scale_);
    glUniform3f(gpu.breachPhase, progress_, full_ ? 1.f : 0.f, context.opacity);
    gpu.quad();
}

void setVisualImpulse(float distance, float desaturate, float age) {
    auto &v = visuals;
    if (distance <= 0)
        age = 0;
    if (v.split != distance || v.desaturate != desaturate || v.splitAge != age)
        ++v.revision;
    v.split = distance;
    v.desaturate = desaturate;
    v.splitAge = age;
}
std::uint64_t visualRevision() { return visuals.revision; }
void drawVisualPostprocess(RenderBackend &backend, const CustomDrawContext &context) {
    auto &v = visuals;
    if (v.split == 0 && v.desaturate == 0)
        return;
    GlState saved;
    auto &gpu = backend.extension<VisualPostprocess>();
    gpu.initialize();
    const int width = saved.viewport[2], height = saved.viewport[3];
    if (width <= 0 || height <= 0)
        return;
    if (!gpu.snapshot)
        glGenTextures(1, &gpu.snapshot);
    VisualPostprocess::texture(gpu.snapshot);
    if (gpu.snapshotWidth != width || gpu.snapshotHeight != height) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     nullptr);
        gpu.snapshotWidth = width;
        gpu.snapshotHeight = height;
    }
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, saved.viewport[0], saved.viewport[1], width,
                        height);
    auto full = context;
    full.transform = Mat3::identity();
    full.width = full.surfaceWidth;
    full.height = full.surfaceHeight;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    gpu.postProgram.use(full);
    glUniform1i(gpu.postImage, 0);
    glUniform2f(gpu.postLogical, std::max(context.surfaceWidth, 1.f),
                std::max(context.surfaceHeight, 1.f));
    const auto background = themeColor("background");
    glUniform3f(gpu.postBackground, background.r, background.g, background.b);
    glUniform1f(gpu.postBackgroundOpacity, themeSurfaceAlpha());
    glUniform1f(gpu.postSplit, v.split);
    glUniform1f(gpu.postDesaturate, v.desaturate);
    glUniform1f(gpu.postAge, v.splitAge);
    gpu.quad();
}

struct LucideIcon::Impl {
    std::string name, path;
    Image *image = nullptr;
    int rasterSize = 0;
    explicit Impl(std::string_view value) : name(value) {}
};
LucideIcon::LucideIcon(std::string_view name, float size) : impl(std::make_unique<Impl>(name)) {
    auto image = std::make_unique<Image>();
    impl->image = image.get();
    image->setFit(ImageFit::Contain);
    image->setForegroundTint(colorSpecFromRole(ColorRole::OnSurface));
    image->setHitTestVisible(false);
    addChild(std::move(image));
    setSize(size, size);
    setHitTestVisible(false);
}
LucideIcon::~LucideIcon() = default;
void LucideIcon::setName(std::string_view name) {
    if (impl->name == name)
        return;
    impl->name = name;
    impl->path.clear();
    impl->rasterSize = 0;
    markLayoutDirty();
}
void LucideIcon::setColor(Color color) { impl->image->setForegroundTint(fixedColorSpec(color)); }
void LucideIcon::doLayout(Renderer &renderer) {
    auto &p = *impl;
    // Names come from application actions, never from IRC text or filesystem paths.
    if (p.name.empty() ||
        p.name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos)
        throw std::runtime_error("invalid Lucide icon name");
    if (p.path.empty()) {
        std::array<std::filesystem::path, 3> roots;
#ifdef BLASTIRC_ASSET_DIR
        roots[0] = BLASTIRC_ASSET_DIR;
#endif
        roots[1] = "assets";
        std::error_code error;
        const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
        if (!error)
            roots[2] = executable.parent_path() / "../share/blastirc/assets";
        for (const auto &root : roots) {
            if (root.empty())
                continue;
            auto path = root / "lucide" / (p.name + ".svg");
            if (std::filesystem::is_regular_file(path, error)) {
                p.path = path.string();
                break;
            }
        }
        if (p.path.empty())
            throw std::runtime_error("missing Lucide SVG: " + p.name);
    }
    const int rasterSize = std::max(
        1, static_cast<int>(std::ceil(std::max(width(), height()) * renderer.renderScale())));
    if (!p.image->hasImage() || p.rasterSize != rasterSize) {
        const int logicalSize =
            std::max(1, static_cast<int>(std::ceil(std::max(width(), height()))));
        if (!p.image->setSourceFile(renderer, p.path, logicalSize))
            throw std::runtime_error("cannot decode Lucide SVG: " + p.path);
        p.rasterSize = rasterSize;
    }
    p.image->setSize(width(), height());
    Node::doLayout(renderer);
}
LayoutSize LucideIcon::doMeasure(Renderer &, const LayoutConstraints &constraints) {
    return constraints.constrain({width(), height()});
}
void LucideIcon::doArrange(Renderer &renderer, const LayoutRect &bounds) {
    setPosition(bounds.x, bounds.y);
    setSize(bounds.width, bounds.height);
    impl->image->arrange(renderer, {0, 0, bounds.width, bounds.height});
    doLayout(renderer);
}
} // namespace blast
