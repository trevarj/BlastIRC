#include "breakout.hpp"
#include "../theme/theme.hpp"
#include "gl_state.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <render/backend/render_backend.h>
#include <render/core/shader_program.h>
#include <stdexcept>

namespace blast {
namespace {
using namespace games;

// A single position stream indexes 32 local quads. Three vec4s per mark fit even
// the GLES2 minimum of 128 vertex uniform vectors. No textures or scene copies.
constexpr int batchSize = 32;
constexpr const char *vertexShader = R"glsl(
precision highp float;
attribute vec3 Corner;
uniform vec4 Marks[96];
uniform mat3 Transform;
uniform vec2 Surface;
varying vec4 Box, Shape, Detail;
void main() {
    int i = int(Corner.z) * 3;
    vec4 r = Marks[i];
    Box = vec4((Corner.xy-.5)*r.zw, r.zw*.5);
    Shape = Marks[i+1];
    Detail = Marks[i+2];
    vec3 point = Transform * vec3(r.xy + Corner.xy*r.zw, 1.);
    gl_Position = vec4(point.x*2./Surface.x-1., 1.-point.y*2./Surface.y, 0., 1.);
}
)glsl";

constexpr const char *fragmentShader = R"glsl(
precision highp float;
varying vec4 Box, Shape, Detail;
uniform vec3 Frame; // visual seconds, native opacity, decorative motion
uniform vec3 Accent;
const vec3 ink = vec3(.047,.064,.125);
const vec3 white = vec3(1.,.992,.895);
const vec3 gold = vec3(1.,.765,.204);
const vec3 ember = vec3(1.,.315,.105);
const vec3 mint = vec3(.45,1.,.62);
float fill(float dist) { return 1.-smoothstep(-.55,.55,dist); }
float stroke(float dist, float r) { return fill(abs(dist)-r); }
float capsule(vec2 p, vec2 h, float radius) {
    vec2 d = abs(p) - h + radius;
    return min(max(d.x,d.y),0.) + length(max(d,0.)) - radius;
}
float hex(vec2 p) {
    p = abs(p);
    return max(.866*p.x + .5*p.y, p.y);
}
vec3 ballInk(float kind) {
    return kind < .5 ? vec3(.14,.94,1.) : kind < 1.5 ? vec3(.77,.60,1.) : ember;
}
vec3 tokenInk(float kind) {
    return kind < .5 ? gold : kind < 1.5 ? vec3(1.,.37,.31) : mint;
}
vec4 paddle(vec2 p) {
    vec2 halfSize = Box.zw - 1.;
    float r = min(halfSize.x,halfSize.y);
    float d = capsule(p,halfSize,r);
    vec3 color = ballInk(Shape.y);
    float fromEnd = halfSize.x-abs(p.x);
    float cap = 1.-smoothstep(6.,9.,fromEnd);
    vec3 face = mix(mix(ink,Accent,.66),color,cap);
    face *= .85-.28*p.y/r;
    face = mix(face,ink,stroke(fromEnd-8.,.65));
    face = mix(face,white,stroke(d+1.85,.62)*step(p.y,0.));
    float chevron = stroke(abs(p.x) + abs(p.y)*.86 - 5.,.85)*fill(abs(p.y)-2.4);
    face = mix(face,white,chevron);
    return vec4(mix(ink,face,fill(d+1.1)),fill(d));
}
vec4 ball(vec2 p) {
    float kind = Shape.y, radius = Shape.z, boost = Shape.w;
    vec2 heading = Detail.xy;
    bool hot = Detail.z > .5;
    vec3 hue = ballInk(kind);
    float r = length(p);
    float d = r - radius;
    vec2 q = p/radius;
    float light = clamp(.53 - .45*q.y - .26*q.x,0.,1.);
    vec3 body = hue * (.62 + .46*light);
    if (kind < .5) {
        // Lightning cutout on the fast, blue-white globe.
        float bolt = abs(p.x + p.y*.68 - (p.y < 0. ? -.76 : .76));
        body = mix(body,ink,stroke(bolt,.83)*fill(abs(p.y)-.62*radius));
    } else if (kind < 1.5) {
        // A heavy amethyst bearing has a dark hex socket and a polished core.
        float bevel = hex(p.yx);
        body = mix(body,vec3(.21,.12,.43),fill(bevel-.55*radius));
        body = mix(body,white,fill(bevel-.31*radius));
    } else {
        body = mix(body,gold,fill(length(p-vec2(0.,.6))-.57*radius));
        body = mix(body,white,fill(length(p-vec2(-.3,1.))-.28*radius));
    }
    float rim = stroke(d+1.35,.48)*smoothstep(-.3,.85,light);
    vec3 face = mix(ink,mix(body,white,rim),fill(d+.85));
    float tail = dot(-p,heading);
    float side = abs(dot(p,vec2(-heading.y,heading.x)));
    float span = kind < .5 ? 19. : kind < 1.5 ? 9. : 15.;
    float tip = clamp((tail - .5*radius)/span,0.,1.);
    float taper = radius*(1.-tip)*.72;
    float trail = Frame.z*Detail.w*step(0.,tail)*fill(side-taper)*(1.-tip)*.78;
    float arc = stroke(d-1.6,.67)*step(.30,abs(q.x));
    float damage = step(.5,boost)*stroke(d-1.9,.75)*step(.4,abs(q.y));
    damage = max(damage,step(1.5,boost)*stroke(d-3.7,.73)*step(.65,abs(q.y)));
    vec3 outline = hot ? ember : hue;
    float edge = max(hot ? arc : 0., damage);
    vec3 glow = mix(outline,gold,damage);
    float aura = .22*(1.-smoothstep(0.,4.,d));
    return vec4(mix(glow,face,fill(d)),max(fill(d),max(edge,max(trail,aura))));
}
vec4 prize(vec2 p) {
    float kind = Shape.y, radius = Shape.z, arm = Shape.w;
    vec3 hue = tokenInk(kind);
    // Pickups are large, enclosed medallions. Impacts never draw filled badges.
    float d;
    float icon;
    if (kind < .5) {
        d = hex(p.yx) - radius*.91;
        icon = min(abs(p.x),abs(p.y));
        icon = stroke(icon,1.12)*fill(max(abs(p.x),abs(p.y))-.54*radius);
    } else if (kind < 1.5) {
        vec2 diamond = vec2(p.x+p.y,p.x-p.y)*.7071;
        d = capsule(diamond,vec2(.82*radius),2.15);
        float tip = clamp((1.-p.y)/(.64*radius),0.,1.);
        float fire = fill(length(p-vec2(0.,1.3))-.40*radius);
        float taper = fill(abs(p.x+tip*(1.-2.*tip))-.37*radius*(1.-tip));
        icon = max(fire,taper*step(p.y,1.)*step(-.65*radius,p.y));
        icon *= 1.-fill(length(p-vec2(.5,2.1))-1.22);
    } else {
        d = capsule(p,vec2(1.05,.86)*radius,.40*radius);
        vec2 pair = vec2(abs(p.x)-.36*radius,p.y);
        icon = fill(length(pair)-.25*radius);
    }
    float pulse = Frame.z*(.5+.5*sin(Frame.x*4. + Detail.y));
    float ready = smoothstep(.72,1.,arm);
    vec3 face = mix(ink,hue,.34 + .66*ready);
    face *= 1. - .12*p.y/radius;
    face = mix(face,mix(white,ink,ready),icon);
    vec3 casing = mix(ink,hue,stroke(d+1.42,.51));
    vec3 rgb = mix(casing,face,fill(d+2.35));
    float shine = stroke(d+1.4,.58)*fill(p.y+radius*.53);
    rgb = mix(rgb,white,shine);
    float glow = (1.-smoothstep(0.,3.8,d))*(.19+.23*pulse)*ready;
    return vec4(mix(hue,rgb,fill(d)),max(fill(d),glow)*Detail.x);
}
vec4 scorch(vec2 p) {
    float damage = Shape.y, burn = Shape.z, hit = Shape.w;
    vec2 size = 2.*Box.zw;
    vec2 pt = p + Box.zw;
    float along = pt.x + Detail.x;
    float grain = sin(along*1.7 + pt.y*.35)*.45 + sin(along*.79 - pt.y*.56)*.55;
    float foot = size.y-pt.y;
    float chip = fill(foot - min(size.y*.25, 1.+damage*2.) - grain);
    float crack = stroke(p.x + sin(p.y*1.21 + Detail.x)*1.3 - p.y*.31,.58);
    float damageMark = damage * max(chip*.95, crack*.75*fill(foot-8.));
    vec3 rgb = mix(vec3(.18,.085,.12),gold,chip*.74);
    float alpha = damageMark;
    if (burn > .0) {
        // Burn advances with the simulation. Only the small flame tongues use visual time.
        float t = Frame.x*6.;
        float curl = .46*sin(along*.47+t) + .37*sin(along*.81-t*1.2) + .17*grain;
        float rise = (.12 + .72*(1.-burn))*size.y;
        float front = foot - rise - curl*min(4.5,size.y*.24);
        float ash = fill(front+.65);
        float flame = 1.-smoothstep(0., min(8.,size.y*.6),abs(front));
        float coal = stroke(front,.74);
        vec3 fire = mix(vec3(.23,.047,.046),ember,flame);
        fire = mix(fire,vec3(1.,.88,.41),coal);
        rgb = mix(rgb,fire,max(ash,flame));
        alpha = max(alpha,max(ash*(.36+.13*grain),flame*.87));
    }
    rgb = mix(rgb,white,hit*.87);
    return vec4(rgb,max(alpha,hit*.36));
}
vec4 feedback(vec2 p) {
    float event = Shape.y, t = Shape.z;
    float r = length(p);
    float moving = mix(.38,t,Frame.z);
    float alpha = 1.-smoothstep(.17,1.,t);
    if (event > 5.5) {
        // Losing a ball points back up from the drain, rather than flashing the chat.
        float up = stroke(abs(p.x)*.68 - p.y - 6.*moving,.93)*fill(abs(p.x)-5.);
        return vec4(gold,up*alpha);
    }
    if (event > 3.5) {
        float ring = stroke(r-6.-11.*moving,1.04);
        float tips = stroke(min(abs(p.x),abs(p.y)),.91)*stroke(r-10.-11.*moving,2.);
        return vec4(tokenInk(Shape.w),max(ring,tips)*alpha);
    }
    if (event < .5) return vec4(Accent,stroke(r-4.-10.*moving,.85)*alpha);
    float ray = min(min(abs(p.x),abs(p.y)),abs(abs(p.x)-abs(p.y))*.7071);
    float travel = event < 1.5 ? 8. : 15.;
    float fleck = stroke(ray,.79)*stroke(r-2.5-travel*moving,1.7-.85*t);
    return vec4(event > 2.5 ? ember : mix(white,gold,t),fleck*alpha);
}
void main() {
    vec2 p = Box.xy;
    vec4 outColor;
    if (Shape.x < .5) outColor = paddle(p);
    else if (Shape.x < 1.5) outColor = ball(p);
    else if (Shape.x < 2.5) outColor = prize(p);
    else if (Shape.x < 3.5) outColor = scorch(p);
    else if (Shape.x < 4.5) outColor = feedback(p);
    else {
        float d = length(p);
        outColor = vec4(mix(ink,ballInk(Shape.y),fill(d-1.25)),fill(d-2.15)*Shape.z);
    }
    gl_FragColor = vec4(outColor.rgb,1.) * (outColor.a * Frame.y);
}
)glsl";

enum class Layer { Paddle, Ball, Token, Damage, Event, Guide };
using Vec4 = std::array<float, 4>;

class BreakoutGpu final : public RenderExtension {
  public:
    ShaderProgram shader;
    GLuint vertices = 0;
    GLint marks{}, transform{}, surface{}, frame{}, accent{};

    void initialize() {
        if (vertices)
            return;
        shader.create(vertexShader, fragmentShader);
        if (glGetAttribLocation(shader.id(), "Corner") != 0)
            throw std::runtime_error("Blast Breakout position attribute must be index zero");
        marks = glGetUniformLocation(shader.id(), "Marks[0]");
        transform = glGetUniformLocation(shader.id(), "Transform");
        surface = glGetUniformLocation(shader.id(), "Surface");
        frame = glGetUniformLocation(shader.id(), "Frame");
        accent = glGetUniformLocation(shader.id(), "Accent");
        constexpr auto corners = [] {
            std::array<float, batchSize * 18> data{};
            std::size_t n = 0;
            for (int i = 0; i < batchSize; ++i)
                for (auto corner : {0, 1, 2, 2, 1, 3}) {
                    data[n++] = float(corner & 1);
                    data[n++] = float(corner >> 1);
                    data[n++] = float(i);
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

struct Batch {
    GLint marks;
    int count = 0;
    std::array<float, 12 * batchSize> data;

    explicit Batch(GLint location) : marks(location) {}
    void flush() {
        if (count) {
            glUniform4fv(marks, count * 3, data.data());
            glDrawArrays(GL_TRIANGLES, 0, count * 6);
            count = 0;
        }
    }
    void add(Rect box, Layer layer, float a, float b = 0, float c = 0, Vec4 detail = {}) {
        auto *out = data.data() + count * 12;
        out[0] = box.x;
        out[1] = box.y;
        out[2] = box.width;
        out[3] = box.height;
        out[4] = float(layer);
        out[5] = a;
        out[6] = b;
        out[7] = c;
        std::copy(detail.begin(), detail.end(), out + 8);
        if (++count == batchSize)
            flush();
    }
};
Rect around(Point p, float radius) { return {p.x - radius, p.y - radius, 2 * radius, 2 * radius}; }

Point direction(const BreakoutBall &ball) {
    const float speed = std::hypot(ball.velocity.x, ball.velocity.y);
    return {ball.velocity.x / speed, ball.velocity.y / speed};
}
void orb(Batch &batch, const BreakoutBall &ball, bool trail) {
    const auto heading = direction(ball);
    const int base = ball.kind == BallKind::Heavy ? 2 : 1;
    batch.add(around(ball.position, ball.radius + (trail ? 20.f : 5.f)), Layer::Ball,
              float(ball.kind), ball.radius, float(ball.damage - base),
              {heading.x, heading.y, float(ball.ignites), float(trail)});
}
} // namespace

void BreakoutNode::setScene(const games::Breakout *game, float visualSeconds, bool reducedMotion) {
    game_ = game;
    if (!game)
        aim_.reset();
    time_ = reducedMotion ? 0 : visualSeconds;
    reduced_ = reducedMotion;
    markPaintDirty();
}
void BreakoutNode::setAim(games::Point target) {
    if (aim_ && aim_->x == target.x && aim_->y == target.y)
        return;
    aim_ = target;
    markPaintDirty();
}
void BreakoutNode::setBall(games::BallKind kind) {
    if (ball_ == kind)
        return;
    ball_ = kind;
    markPaintDirty();
}

void BreakoutNode::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    if (!game_ || context.opacity <= 0)
        return;
    const auto scene = game_->scene();
    render_detail::GlState saved;
    auto &gpu = backend.extension<BreakoutGpu>();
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
    glUniform3f(gpu.frame, time_, context.opacity, reduced_ ? 0.f : 1.f);
    const auto accent = themeForegroundColor("primary");
    glUniform3f(gpu.accent, accent.r, accent.g, accent.b);
    Batch batch(gpu.marks);
    for (const auto &part : scene.elements) {
        if (!part.health || (part.health == part.maxHealth && !part.burn && !part.flash))
            continue;
        const float damage = 1.f - float(part.health) / part.maxHealth;
        const float flash = reduced_ ? 0.f : part.flash;
        batch.add(part.bounds, Layer::Damage, damage, part.burn, flash,
                  {float(part.id % 37), 0, 0, 0});
    }
    const auto &paddle = scene.paddle;
    batch.add({paddle.x - 1, paddle.y - 1, paddle.width + 2, paddle.height + 2}, Layer::Paddle,
              float(ball_));
    const auto target = aim_.value_or(Point{context.width * .62f, context.height * .18f});
    if (const auto serve = game_->preview(ball_, target)) {
        const auto heading = direction(*serve);
        const bool ready = scene.balls.empty();
        const int dots = ready ? 6 : 2;
        for (int i = 0; i < dots; ++i) {
            const float distance = serve->radius + 7 + i * 9;
            const Point point{serve->position.x + heading.x * distance,
                              serve->position.y + heading.y * distance};
            if (point.x < 2 || point.x > context.width - 2 || point.y < 2)
                break;
            batch.add(around(point, 2.75f), Layer::Guide, float(ball_),
                      (ready ? .98f : .65f) - .10f * i);
        }
        if (ready)
            orb(batch, *serve, false);
    }
    for (const auto &event : scene.events) {
        if (reduced_ && event.kind != BreakoutEventKind::Collect &&
            event.kind != BreakoutEventKind::Lost && event.kind != BreakoutEventKind::Split)
            continue;
        auto point = event.position;
        if (event.kind == BreakoutEventKind::Lost)
            point.y = context.height - 11;
        batch.add(around(point, 23), Layer::Event, float(event.kind),
                  float(event.age / Breakout::eventLifetimeSeconds), float(event.token));
    }
    for (const auto &token : scene.tokens) {
        const float arm = std::min(1.f, float(token.age / Breakout::tokenArmSeconds));
        const float fade = std::clamp(float(Breakout::tokenLifetimeSeconds - token.age), .4f, 1.f);
        const float radius = std::max(7.5f, token.radius);
        batch.add(around(token.position, radius + 5), Layer::Token, float(token.kind), radius, arm,
                  {fade, token.position.x * .07f, 0, 0});
    }
    for (const auto &ball : scene.balls)
        orb(batch, ball, !reduced_);
    batch.flush();
}
} // namespace blast
