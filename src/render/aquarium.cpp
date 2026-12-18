#include "aquarium.hpp"
#include "../games/aquarium.hpp"
#include "gl_state.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <core/files/resource_paths.h>
#include <cstdint>
#include <render/backend/render_backend.h>
#include <render/codecs/codecs.h>
#include <render/core/shader_program.h>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace blast {
namespace {
// One two-plane texture: sample categorical material IDs at cell centres, solver data
// continuously. The other sampler holds either the atlas or an individual creature.
constexpr const char *lagoonShader = R"glsl(
precision highp float;
varying vec2 uv;
uniform sampler2D Grid, Art;
uniform vec2 Extent, Origin;
uniform vec4 Field; // logical extent, grid extent
uniform vec3 Style; // time in seconds, opacity, motion
uniform vec4 Pose;  // articulation, phase, horizontal flip, selected

vec3 tile(float type, vec2 st) {
    // One texel of wrapped gutter around every 128px tile keeps linear filtering seamless.
    vec2 cell = vec2(mod(type - 1., 5.), floor((type - 1.) / 5.));
    return texture2D(Art, (cell * 130. + 1. + fract(st) * 128.) / vec2(650., 260.)).rgb;
}
float same(float x, float y) { return 1. - step(.002, abs(x - y)); }
vec4 plane(vec2 p, float layer) {
    vec2 st = clamp(p, vec2(.5), Field.zw - .5) / Field.zw;
    return texture2D(Grid, vec2(st.x, (st.y + layer) * .5));
}
vec2 current(vec4 flow) { return (flow.rg * 255. - 128.) / 127.; }
float wet(float id) { return same(id, 2./255.); }
// A=0 is reserved for submerged prop interiors. Only exact cell-centre samples
// can distinguish it from real water with a small downward/upward residual.
float optical(float alpha) { return 1. - step(.5/255., alpha); }

// Render an isocontour of the four adjacent wet samples, not a row of exposed tile
// edges. Their bilinear gradient is the local surface normal in grid coordinates.
vec4 water(vec2 grid, vec2 centre, vec2 d, vec4 mask, vec4 dye) {
    vec4 local = plane(centre, 1.);
    vec4 flow = plane(grid, 1.);
    vec2 dir = sign(grid - centre);
    if (dot(mask, vec4(1.)) < 3.5) {
        vec4 bridge = vec4(optical(local.a),
                           optical(plane(centre + vec2(dir.x,0.), 1.).a),
                           optical(plane(centre + vec2(0.,dir.y), 1.).a),
                           optical(plane(centre + dir, 1.).a));
        mask = max(mask, bridge);
        if (mask.x == 0. && local.b > .999) discard; // dry fixture, not open air
        // Undo the sentinel's contribution to the filtered displacement only.
        vec2 weights = mix(bridge.xz, bridge.yw, d.x);
        flow.a += (128./255.) * mix(weights.x, weights.y, d.y);
    }
    vec2 vertical = mix(mask.xz, mask.yw, d.x);
    float coverage = mix(vertical.x, vertical.y, d.y);
    if (coverage < .10) discard;
    vec2 speed = current(flow) * Style.z;
    vec2 grad = dir *
                vec2(mix(mask.y-mask.x, mask.w-mask.z, d.y), vertical.y-vertical.x);
    // G is tracer concentration only on water. Interpolate the transported samples,
    // bending fine filaments along the local current without inventing any new dye.
    vec2 sampleAt = clamp(d - dir * speed * .12, 0., 1.);
    vec2 ink = mix(dye.xz, dye.yw, sampleAt.x);
    float tracer = sqrt(mix(ink.x, ink.y, sampleAt.y));
    float residual = (flow.a * 255. - 128.) / 254.;
    coverage -= grad.y * residual;
    float edge = smoothstep(.34, .66, coverage);
    vec2 cellSize = Field.xy / Field.zw;
    float column = local.b * 255. + grid.y - centre.y + .5;
    // Keep interpolation against the reserved dry/solid depth out of the optical path.
    float depth = mask.x * max(0., clamp(flow.b*255. + .5, column-.5, column+.5) -
                                   residual) * cellSize.y;
    vec2 p = grid * cellSize;
    // The water tile stores signed fine slopes and diffuse light, not painted caustics.
    // Sample at two unrelated scales and angles, advected locally by the solved flow.
    vec2 light = p - 6.*speed;
    vec3 wide = tile(2., (light + Style.x*vec2(2.9,-.6)) / vec2(537.,239.)) - .5;
    vec3 fine = tile(2., (mat2(.84,.54,-.54,.84)*light + Style.x*vec2(-1.3,1.8)) /
                         vec2(257.,401.)) - .5;
    vec2 slope = .12*wide.rg + .07*fine.rg + .15*speed;
    vec3 normal = normalize(vec3(slope - grad * cellSize.y / cellSize, .20));
    // Air to water, n=1.333: normal incidence reflectance is about 2%. Fresnel
    // becomes dominant only on the thin grazing-angle surface facing the viewer.
    float grazing = 1. - normal.z;
    float fresnel = .02037 + .97963*grazing*grazing*grazing*grazing*grazing;
    float lip = 1. - smoothstep(.035,.31,abs(coverage-.62));
    vec3 transmitted = exp(-vec3(.014,.007,.0048) * depth);
    vec3 rgb = mix(vec3(.016,.16,.28), vec3(.19,.82,.84), transmitted);
    float lightBand = .19*wide.b + .11*fine.b;
    rgb += vec3(.39,.89,.95) * transmitted * lightBand;
    vec3 stain = mix(vec3(.56,.26,.88), vec3(1.,.43,.68), tracer);
    rgb = mix(rgb, stain, .91*tracer);
    float facing = max(0., -normal.y);
    float freeSurface = 1. - smoothstep(.8, 1.6, depth / cellSize.y);
    float gleam = fresnel * lip * freeSurface * (.45 + 1.8*facing);
    rgb = mix(rgb, vec3(.85,1.,.99), min(.96, gleam));
    float opacity = .61 + .17*(1.-transmitted.g) + .27*gleam + .18*tracer;
    return vec4(clamp(rgb,0.,1.), edge*min(.98,opacity));
}

vec4 material() {
    vec2 grid = uv * Field.zw;
    vec2 i = min(floor(grid), Field.zw - 1.);
    vec2 at = i + .5;
    vec4 cell = plane(at, 0.);
    if (cell.a < .5 && plane(grid, 0.).a < .10 && optical(plane(at, 1.).a) == 0.) discard;
    vec2 f = grid - i, delta = grid - at;
    vec2 stepUV = sign(delta);
    vec4 x = plane(at + vec2(stepUV.x, 0.), 0.);
    vec4 y = plane(at + vec2(0., stepUV.y), 0.);
    vec4 xy = plane(at + stepUV, 0.);
    vec2 d = abs(delta);
    float type = floor(cell.r * 255. + .5);
    if (type == 2. || cell.a < .5) {
        vec4 mask = vec4(wet(cell.r), wet(x.r), wet(y.r), wet(xy.r));
        return water(grid, at, d, mask, mask * vec4(cell.g, x.g, y.g, xy.g));
    }

    float cover = mix(mix(1., x.a, d.x), mix(y.a, xy.a, d.x), d.y);
    float alpha = smoothstep(.44, .64, cover);
    float height = mix(mix(1., same(x.r,cell.r), d.x),
                       mix(same(y.r,cell.r), same(xy.r,cell.r), d.x), d.y);
    vec4 above = plane(at - vec2(0., 1.), 0.);
    float exposed = 1. - step(.5, i.y) * same(above.r, cell.r);
    float rim = exposed * (1. - smoothstep(.05, .49, f.y));
    vec2 p = uv * Field.xy;
    vec2 st = p / 90.;
    if (type == 3. || type == 8.) st.y += cell.g * 1.75;
    if (type == 10.) st = p / 48.;
    vec3 rgb = tile(type, st);
    if (type == 1. || type == 4. || type == 5.) {
        float damp = wet(above.r);
        rgb *= 1. - .14*damp;
        rgb += damp * vec3(.03,.10,.11) * rim;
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
    return vec4(clamp(rgb,0.,1.), alpha);
}

float bubble(vec2 p, float radius) {
    return 1. - smoothstep(.35, 1.12, abs(length(p) - radius));
}
// Equipment is drawn in logical pixels, inside the existing scissored field.
// The pump link is a rotated narrow strip; its basis also locates chat obstacles.
float stroke(float dist, float width) {
    return 1. - smoothstep(width-.5, width+.5, abs(dist));
}
vec4 instrument() {
    float part = Pose.x, signal = Pose.y;
    vec2 axis = Pose.zw, p = (uv - .5) * Extent;
    vec2 local = uv * Extent;
    if (part == 10.) local = mat2(axis, vec2(-axis.y,axis.x)) * local;
    vec2 centre = floor((Origin + local) * Field.zw / Field.xy) + .5;
    vec4 cell = plane(centre, 0.);
    if (cell.a < .5 && plane(centre, 1.).b > .999) discard;
    vec3 navy = vec3(.045,.15,.22), amber = vec3(1.,.74,.31);
    vec3 mint = vec3(.42,.99,.89), white = vec3(.93,1.,1.);
    if (part == 10.) { // Pump: bright arrows travel only when actually running.
        float run = max(0., signal);
        float s = mod(uv.x*Extent.x - Style.x*run*10., 23.) - 11.5;
        float edge = abs(p.y);
        float arrow = stroke(s + edge, .96) * (1.-smoothstep(2.5,3.8,edge));
        float wire = stroke(edge, .82) * (signal > 0. ? .69 : .38);
        vec3 hue = signal > 0. ? mix(amber,mint,uv.x) : vec3(.69,.78,.81);
        return vec4(hue, max(wire, arrow * (signal > 0. ? .95 : .49)));
    }
    if (part == 8. || part == 9.) { // Intake grille / directional outlet
        bool intake = part == 8.;
        bool fault = signal < -3.;
        vec3 accent = intake ? amber : mint;
        if (fault) accent = vec3(1.,.39,.26);
        float r = length(p);
        vec3 shell = mix(navy, accent, stroke(r-7.5, 1.28));
        vec2 q = vec2(dot(p,axis), dot(p,vec2(-axis.y,axis.x)));
        float mark;
        if (fault) {
            mark = max(stroke(p.x,1.1)*stroke(p.y+1.6,2.7), stroke(length(p-vec2(0.,3.)),1.2));
        } else if (signal < 0.) {
            mark = stroke(abs(p.x)-2.,.96)*stroke(p.y,3.6);
        } else if (intake) {
            mark = max(stroke(p.x,.78),stroke(abs(p.x)-3.,.78))*stroke(r,4.35);
        } else {
            mark = max(stroke(q.x+abs(q.y)-3.4,1.27)*stroke(q.y,3.9),
                       stroke(q.y,.94)*stroke(q.x+1.,3.8));
        }
        float lamp = min(abs(signal),3.);
        vec2 pip = vec2(p.x-clamp(floor(p.x/4.+.5),-1.,1.)*4., p.y-11.);
        float level = signal > 0. ? 1. : .45;
        float lit = stroke(length(pip),1.22)*step(p.x,4.*lamp-6.);
        shell = mix(shell, signal > 0. ? white : accent, mark);
        shell = mix(shell, mix(navy,accent,lit*level), step(9.4,p.y));
        float meter = stroke(length(pip),1.9) * (signal != 0. && !fault ? 1. : 0.);
        return vec4(shell, max(stroke(r,9.7),meter));
    }
    if (part == 11.) { // Air stone
        float d = length(vec2(max(0.,abs(p.x)-6.),p.y));
        vec3 ceramic = mix(vec3(.17,.37,.45), vec3(.75,.95,.94), clamp(.50-.10*p.y,0.,1.));
        vec3 shell = mix(navy, ceramic, stroke(d,4.2));
        float hole = length(vec2(p.x-clamp(floor(p.x/5.+.5),-1.,1.)*5.,p.y));
        vec3 led = signal > 0. ? mint : (signal < 0. ? amber : navy);
        shell = mix(shell,navy,stroke(hole,1.9));
        shell = mix(shell,led,stroke(hole,1.12));
        return vec4(mix(shell,amber,Pose.z*.45),stroke(d,5.5));
    }
    if (part == 12.) { // Solver bubble, not an always-on emitter.
        if (wet(cell.r) < .5) discard;
        float rim = bubble(p,signal);
        float bead = stroke(length(p+signal*vec2(.34,.44)),.77);
        return vec4(mix(mint,white,bead),max(.71*rim,bead));
    }
    if (part == 13.) { // Short paired wake arcs, opening astern.
        if (wet(cell.r) < .5) discard;
        vec2 q = vec2(-dot(p,axis),dot(p,vec2(-axis.y,axis.x)));
        float extent = Extent.x*.46;
        float t = q.x/extent;
        float arc = stroke(abs(q.y)-extent*(.09+.18*signal+.33*t*t),.78);
        return vec4(mint, arc * smoothstep(.0,.26,t) * (1.-smoothstep(.72,1.,t))
                          * .63 * (1.-smoothstep(.14,1.,signal)));
    }
    if (part == 14.) { // Depth to the local free surface.
        float tick = max(stroke(local.y-1.,.7), stroke(mod(local.y,16.)-8.,.63));
        float ruler = max(stroke(p.x,.64),tick);
        return vec4(mix(navy,white,ruler),max(ruler*.83,stroke(p.x,1.4)*.69));
    }
    // Held probe: still water gets a ring only. Never suggest a direction in dry air.
    float ring = stroke(length(p)-6.,1.);
    float arrow = 0.;
    if (signal > .1) {
        vec2 q = vec2(dot(p,axis),dot(p,vec2(-axis.y,axis.x)));
        float tip = min(30., 12.+signal*.15);
        float shaft = stroke(q.y,.92)*step(6.,q.x)*step(q.x,tip);
        arrow = max(shaft,stroke(q.x+abs(q.y)-tip,1.22)*stroke(q.y,3.9));
    }
    float halo = stroke(length(p)-6.,2.);
    float reticle = max(ring,stroke(length(p),1.6));
    return vec4(mix(navy,signal < 0. ? amber : white,max(reticle,arrow)),
                max(max(reticle,arrow),.85*halo));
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
    vec2 grid = world * Field.zw / Field.xy;
    vec2 at = floor(grid) + .5;
    float submerged = max(wet(plane(at, 0.).r), optical(plane(at, 1.).a));
    float motion = Style.z * (1. - Pose.w);
    vec4 flow = plane(grid, 1.);
    // Refract the transparent subject inside its own bounds, never the chat behind it.
    vec2 drift = current(flow) * submerged * motion;
    vec3 lens = normalize(vec3(.54 * drift, 1.));
    vec2 bend = refract(vec3(0.,0.,-1.), lens, 1./1.333).xy;
    q += bend * vec2(Pose.z > .5 ? -1. : 1., 1.) * 7. / Extent;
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
        q.x += motion * submerged * (.038 * sin(Style.x*1.16 + phase + q.y*2.) -
                                      .10 * drift.x) * (1. - q.y);
    }
    if (min(q.x,q.y) < 0. || max(q.x,q.y) > 1.) discard;
    vec4 color = texture2D(Art, q);
    float tint = submerged * min(.16, flow.b * .75);
    color.rgb = mix(color.rgb, vec3(.1,.62,.70), tint);
    color.rgb = mix(color.rgb, vec3(1.,.94,.65), .36*Pose.w);
    return color;
}
void main() {
    vec4 color;
    if (Pose.x < .5) color = material();
    else if (Pose.x > 7.5) color = instrument();
    else color = subject();
    gl_FragColor = vec4(color.rgb,1.) * (color.a * Style.y);
}
)glsl";

enum class Part {
    Field,
    Fin,
    Paddle,
    Legs,
    Leaf,
    Still,
    Feed,
    Bubbles,
    Inlet,
    Outlet,
    Link,
    AirStone,
    Bubble,
    Wake,
    Depth,
    Probe
};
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
    std::vector<games::Pixel> upload;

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
        newTexture(grid, GL_LINEAR);
    }
    void updatePlane(std::span<const games::Pixel> pixels, LayoutRect dirty, int offset) {
        if (dirty.width <= 0 || dirty.height <= 0)
            return;
        const int x = int(dirty.x), y = int(dirty.y), w = int(dirty.width), h = int(dirty.height);
        const auto *data = pixels.data() + y * columns + x;
        if (w != columns && h > 1) {
            // GLES2 doesn't expose UNPACK_ROW_LENGTH. Reuse scratch space across both planes.
            upload.resize(w * h);
            for (int row = 0; row < h; ++row)
                std::copy_n(data + row * columns, w, upload.data() + row * w);
            data = upload.data();
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, offset + y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, data);
    }
    void update(std::uint64_t id, const games::Glassfall &fieldGrid, LayoutRect dirty,
                LayoutRect flowDirty) {
        glBindTexture(GL_TEXTURE_2D, grid);
        if (columns != fieldGrid.columns() || rows != fieldGrid.rows()) {
            columns = fieldGrid.columns();
            rows = fieldGrid.rows();
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, columns, rows * 2, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         nullptr);
            dirty = flowDirty = {0, 0, float(columns), float(rows)};
        } else if (owner != id)
            dirty = flowDirty = {0, 0, float(columns), float(rows)};
        owner = id;
        updatePlane(fieldGrid.pixels(), dirty, 0);
        updatePlane(fieldGrid.flow(), flowDirty, rows);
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

void AquariumNode::setProbe(std::optional<games::Point> point) {
    if (!point && !probe_)
        return;
    probe_ = point;
    markPaintDirty();
}

void AquariumNode::setScene(games::Aquarium *tank, float visualTime, bool reducedMotion) {
    if (tank) {
        auto &grid = tank->materials();
        const auto merge = [&](LayoutRect &pending, games::Rect changed) {
            if (tank_ != tank)
                pending = {0, 0, float(grid.columns()), float(grid.rows())};
            else if (changed.width > 0 && changed.height > 0) {
                if (pending.width <= 0) {
                    pending = {changed.x, changed.y, changed.width, changed.height};
                    return;
                }
                const float x = std::min(pending.x, changed.x), y = std::min(pending.y, changed.y);
                pending = {x, y, std::max(pending.x + pending.width, changed.x + changed.width) - x,
                           std::max(pending.y + pending.height, changed.y + changed.height) - y};
            }
        };
        merge(dirty_, grid.takeDirty());
        merge(flowDirty_, grid.takeFlowDirty());
    }
    if (tank_ != tank)
        probe_.reset();
    tank_ = tank;
    reduced_ = reducedMotion;
    time_ = reducedMotion ? 0 : visualTime;
    markPaintDirty(); // Fish and props can change without disturbing a single water cell.
}

void AquariumNode::draw(RenderBackend &backend, const CustomDrawContext &context) const {
    if (!tank_ || context.opacity <= 0)
        return;
    render_detail::GlState saved(true);
    auto &gpu = backend.extension<AquariumGpu>();
    glActiveTexture(GL_TEXTURE0);
    gpu.initialize();
    gpu.update(renderIdentity(), tank_->materials(), dirty_, flowDirty_);
    dirty_ = flowDirty_ = {};
    glUseProgram(gpu.shader.id());
    glUniform2f(gpu.surface, context.surfaceWidth, context.surfaceHeight);
    glUniform4f(gpu.field, context.width, context.height, float(gpu.columns), float(gpu.rows));
    glUniform3f(gpu.style, time_, context.opacity, reduced_ ? 0.f : 1.f);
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

    const auto scene = tank_->scene();
    const auto draw = [&](games::Rect box, Part part, float phase, float x, float y) {
        auto transform = context.transform * Mat3::translation(box.x, box.y);
        if (part == Part::Link)
            transform = transform * Mat3{{x, y, 0, -y, x, 0, 0, 0, 1}};
        glUniformMatrix3fv(gpu.transform, 1, GL_FALSE, transform.m.data());
        glUniform2f(gpu.origin, box.x, box.y);
        glUniform2f(gpu.extent, box.width, box.height);
        glUniform4f(gpu.pose, float(part), phase, x, y);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    };
    const auto centred = [](games::Point at, float w, float h) -> games::Rect {
        return {at.x - w * .5f, at.y - h * .5f, w, h};
    };
    const auto &pump = scene.pump;
    using Status = games::PumpStatus;
    const auto status = pump.status;
    const float rate = status == Status::Running ? float(pump.rate) : -float(pump.rate);
    games::Point direction{1, 0};
    if (pump.inlet && pump.outlet) {
        const float dx = pump.outlet->x - pump.inlet->x, dy = pump.outlet->y - pump.inlet->y;
        const float distance = std::hypot(dx, dy);
        if (distance > 0) {
            direction = {dx / distance, dy / distance};
            draw({pump.inlet->x + 4 * direction.y, pump.inlet->y - 4 * direction.x, distance, 8},
                 Part::Link, rate, direction.x, direction.y);
        }
    }
    if (!reduced_) {
        for (const auto &wake : scene.wakes) {
            const float size = wake.radius * 2;
            const float speed = std::hypot(wake.direction.x, wake.direction.y);
            if (speed > 0)
                draw(centred(wake.position, size, size), Part::Wake, wake.age / .6f,
                     wake.direction.x / speed, wake.direction.y / speed);
        }
        for (const auto &bubble : scene.bubbles) {
            const float size = 2 * bubble.radius + 3;
            draw(centred(bubble.position, size, size), Part::Bubble, bubble.radius, 0, 0);
        }
    }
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
    for (const auto &stone : scene.airStones) {
        const float state =
            !stone.enabled                                                            ? 0.f
            : tank_->materials().materialAt(stone.position) == games::Material::Water ? 1.f
                                                                                      : -1.f;
        draw(centred(stone.position, 25, 13), Part::AirStone, state, stone.id == scene.dragging, 0);
    }
    if (pump.inlet) {
        const bool fault = status == Status::IntakeDry || status == Status::IntakeBlocked ||
                           status == Status::SameCell;
        draw(centred(*pump.inlet, 24, 28), Part::Inlet,
             fault          ? -4.f
             : !pump.outlet ? 0.f
                            : rate,
             direction.x, direction.y);
    }
    if (pump.outlet) {
        const bool fault = status == Status::OutletBlocked || status == Status::SameCell;
        draw(centred(*pump.outlet, 24, 28), Part::Outlet, fault ? -4.f : rate, direction.x,
             direction.y);
    }
    if (probe_) {
        const auto probe = tank_->inspect(*probe_);
        const auto v = probe.velocity;
        const float speed = probe.state == games::WaterState::Wet ? std::hypot(v.x, v.y) : -1.f;
        const float depth = std::min(probe.depth, probe_->y);
        if (speed >= 0 && depth > 6)
            draw({probe_->x - 3.5f, probe_->y - depth, 7, depth - 6}, Part::Depth, 0, 0, 0);
        draw(centred(*probe_, 66, 66), Part::Probe, speed, speed > 0 ? v.x / speed : 0,
             speed > 0 ? v.y / speed : 0);
    }
}
} // namespace blast
