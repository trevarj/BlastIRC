#include "../src/ui/irc_format.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <core/application_identity.h>
#include <core/input/key_modifiers.h>
#include <core/timer_manager.h>
#include <cstdio>
#include <pango/pangocairo.h>
#include <render/animation/animation_manager.h>
#include <render/animation/motion_service.h>
#include <render/gl_shared_context.h>
#include <render/render_context.h>
#include <render/render_target.h>
#include <render/scene/custom_draw_node.h>
#include <render/scene/input_area.h>
#include <render/scene/input_dispatcher.h>
#include <render/scene/rect_node.h>
#include <render/scene/text_node.h>
#include <render/text/cairo_text_renderer.h>
#include <string>
#include <string_view>
#include <thread>
#include <ui/controls/input.h>
#include <ui/controls/input_caret.h>
#include <ui/controls/input_caret_trail.h>
#include <ui/controls/label.h>
#include <vector>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {
bool near(float a, float b) { return std::abs(a - b) < 0.02F; }

using namespace std::chrono_literals;

void tickCursorTimers(std::chrono::milliseconds elapsed) {
    std::this_thread::sleep_for(elapsed);
    TimerManager::instance().tick();
}

bool sameImeRect(const TextInputState &a, const TextInputState &b) {
    return a.cursorRectX == b.cursorRectX && a.cursorRectY == b.cursorRectY &&
           a.cursorRectWidth == b.cursorRectWidth && a.cursorRectHeight == b.cursorRectHeight;
}

void trailGestureCheck() {
    namespace trail = input_caret_trail;
    using Trail = Input::CaretTrailStyle;
    const trail::Clock::time_point start{};
    const LayoutRect origin{0, 0, 2, 16}, tap{8, 0, 2, 16}, jump{80, 0, 2, 16};
    const auto weight = [](const auto &vertices) {
        float sum = 0;
        for (const auto &v : vertices) {
            for (int i = 0; i < 3; ++i)
                assert(v.color[i] >= 0 && v.color[i] <= v.color[3]);
            sum += v.color[3];
        }
        return sum;
    };
    for (auto style :
         {Trail::Blaze, Trail::Lightning, Trail::Railgun, Trail::Torpedo, Trail::Pixiedust}) {
        trail::Effects shortMove, longMove;
        shortMove.emit(origin, tap, 16, .8F, start);
        longMove.emit(origin, jump, 16, .8F, start);
        shortMove.sample(style, start + 12ms, .8F);
        longMove.sample(style, start + 12ms, .8F);
        const auto &small = shortMove.mesh.vertices, &large = longMove.mesh.vertices;
        assert(weight(small) > 0 && weight(small) < weight(large));
        assert(small.size() < large.size() && large.size() <= 408);
        if (style == Trail::Lightning) {
            const auto bolt = large;
            longMove.sample(style, start + 75ms, .8F);
            assert(weight(large) < weight(bolt));
            assert(std::ranges::equal(large, bolt, {}, &trail::Vertex::xyUv, &trail::Vertex::xyUv));
        }
        longMove.reset();
        longMove.sample(style, start + 90ms, .8F);
        assert(large.empty());
    }

    trail::Effects repeat;
    const LayoutRect next{88, 0, 2, 16};
    repeat.emit(origin, jump, 16, 1, start);
    repeat.emit(jump, next, 16, 1, start + 12ms);
    repeat.sample(Trail::Lightning, start + 16ms, 1);
    float oldPeak = 0, newPeak = 0;
    for (const auto &v : repeat.mesh.vertices) {
        auto &peak = v.xyUv[0] < 76 ? oldPeak : newPeak;
        peak = std::max(peak, v.color[3]);
    }
    assert(oldPeak < newPeak * .6F && newPeak > 0);
    repeat.emit(next, jump, 16, 1, start + 24ms);
    repeat.sample(Trail::Lightning, start + 28ms, 1);
    assert(weight(repeat.mesh.vertices) > 0);
    for (const auto &v : repeat.mesh.vertices)
        assert(v.xyUv[0] >= jump.x);

    const auto color = rgba(.9F, .3F, .5F, .7F);
    const auto from = input_caret::corners(origin);
    auto current = from;
    assert(input_caret::advance(current, jump, 16, 1.25F));
    const auto strip = trail::Mesh::classic(current, jump, color, 16);
    assert(strip[0].color[3] < strip[1].color[3] && weight(strip) > 0);
    assert(strip[2].xyUv[1] - strip[0].xyUv[1] < strip[3].xyUv[1] - strip[1].xyUv[1]);
    trail::retarget(current, jump, tap, 16);
    for (const auto &p : current)
        assert(p.x >= jump.x);

    const auto exposure = [&](float em) {
        trail::Mesh blur;
        blur.blur(from, current, color, em, .8F, 16);
        const auto &v = blur.vertices;
        assert(!v.empty() && v.size() <= 8 * 30);
        const float left = std::ranges::min_element(v, {}, &trail::Vertex::xyUv)->xyUv[0];
        const auto peak = [](const auto &vertices) {
            float alpha = 0;
            for (const auto &p : vertices)
                alpha = std::max(alpha, p.color[3]);
            return alpha;
        };
        const float moving = peak(v);
        blur.vertices.clear();
        blur.blur(input_caret::corners({79, 0, 2, 16}), current, color, em, .8F, 16);
        assert(peak(v) < moving * .5F);
        return jump.x - left;
    };
    assert(exposure(32) > exposure(16));
}

void caretGlideCheck(RenderTarget &target, const auto &capture) {
    constexpr int width = 240, height = 160, bufferWidth = 360, bufferHeight = 240;
    constexpr float scale = 1.5F;
    target.setLogicalSize(width, height);
    target.resize(bufferWidth, bufferHeight);
    target.setContentScale(scale);
    auto &renderer = target.renderer();

    auto &motion = MotionService::instance();
    const bool wasEnabled = motion.enabled();
    const float previousSpeed = motion.speed();
    motion.setEnabled(true);
    motion.setSpeed(.4F);

    AnimationManager animations;
    Input input;
    input.setAnimationManager(&animations);
    input.setMultiline(true);
    input.setFrameVisible(false);
    input.setFontFamily("monospace");
    input.setFontSize(24);
    input.setCaretStyle(Input::CaretShape::Box, Input::CaretBlink::Off);
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&input);
    dispatcher.setFocus(input.inputArea());
    input.measure(renderer, LayoutConstraints::exact(width, height));
    input.setSize(width, height);
    input.layout(renderer);

    const Node *viewport = nullptr;
    const Node *caret = nullptr;
    for (const auto &child : input.children())
        if (child->clipChildren())
            for (const auto &layer : child->children())
                if (layer->type() == NodeType::Rect && layer->zIndex() == 1) {
                    viewport = child.get();
                    caret = layer.get();
                }
    assert(viewport && caret);
    struct Resting {
        TextInputState ime;
        float x;
    };
    const auto rest = [&](std::string_view value) {
        input.setValue(value);
        input.layout(renderer);
        assert(caret->visible());
        return Resting{input.textInputState(), caret->x()};
    };
    const auto expectValue = [&](const Resting &expected) {
        const auto state = input.textInputState();
        assert(input.value() == expected.ime.surroundingText &&
               state.surroundingText == expected.ime.surroundingText &&
               state.cursor == expected.ime.cursor && state.anchor == expected.ime.anchor);
    };
    const auto expectIme = [&](const Resting &expected) {
        expectValue(expected);
        assert(sameImeRect(input.textInputState(), expected.ime));
    };
    const auto key = [&](std::uint32_t sym, std::uint32_t utf32 = 0) {
        dispatcher.keyEvent(sym, utf32, 0, true);
        dispatcher.keyEvent(sym, utf32, 0, false);
    };
    const auto edit = [&](const Resting &expected, std::uint32_t sym, std::uint32_t utf32 = 0) {
        key(sym, utf32);
        expectValue(expected);
        input.layout(renderer);
        expectIme(expected);
    };
    const auto expectX = [&](float x) { assert(caret->visible() && near(caret->x(), x)); };
    const auto drive = [&](float start, const Resting &destination, const auto &interrupt) {
        const float direction = destination.x > start ? 1.F : -1.F;
        const float row = caret->y();
        float last = start;
        bool advanced = false;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (animations.hasActive() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(2ms);
            animations.tick(0);
            input.layout(renderer);
            expectIme(destination);
            const float x = caret->x();
            assert(caret->visible() && near(caret->y(), row) && direction * (x - last) >= -.02F &&
                   direction * (destination.x - x) >= -.02F);
            last = x;
            if (!near(x, start) && !near(x, destination.x)) {
                advanced = true;
                if (interrupt())
                    return x;
            }
        }
        assert(advanced && !animations.hasActive());
        expectX(destination.x);
        return last;
    };
    const auto finish = [&](float start, const Resting &end) {
        drive(start, end, [] { return false; });
    };
    const auto atRest = [&](const Resting &end) {
        expectX(end.x);
        assert(!animations.hasActive());
    };

    const auto replacement = rest("x");
    const auto committed = rest("abéx");
    const auto third = rest("abécd");
    const auto second = rest("abéc");
    const auto first = rest("abé");
    const float rowY = caret->y();
    const auto before = rest("ab");
    assert(before.x < first.x && first.x < second.x && second.x < third.x &&
           before.ime.cursorRectY == first.ime.cursorRectY);
    input.setCaretGlide(true);
    input.layout(renderer);

    edit(first, XKB_KEY_eacute, U'é');
    expectX(before.x);
    assert(near(caret->y(), rowY));
    finish(before.x, first);
    edit(before, XKB_KEY_BackSpace);
    expectX(first.x);
    finish(first.x, before);

    input.textInputApplyEdit({.commitText = "é", .preeditText = {}, .hasCommitText = true});
    expectValue(first);
    input.layout(renderer);
    expectIme(first);
    expectX(before.x);
    finish(before.x, first);
    rest("ab");

    edit(first, XKB_KEY_eacute, U'é');
    edit(second, XKB_KEY_c, U'c');
    expectX(before.x);
    const float sampled = drive(before.x, second, [] { return true; });
    assert(sampled > before.x && sampled < second.x);
    edit(third, XKB_KEY_d, U'd');
    expectX(sampled);
    finish(sampled, third);

    rest("ab");
    edit(first, XKB_KEY_eacute, U'é');
    edit(before, XKB_KEY_BackSpace);
    atRest(before);
    edit(first, XKB_KEY_eacute, U'é');
    const float forward =
        drive(before.x, first, [&] { return caret->x() > before.x + (first.x - before.x) / 3; });
    assert(forward > before.x && forward < first.x);
    edit(before, XKB_KEY_BackSpace);
    expectX(forward);
    finish(forward, before);

    rest("abé");
    edit(before, XKB_KEY_BackSpace);
    key(XKB_KEY_Left);
    key(XKB_KEY_x, U'x');
    input.layout(renderer);
    const auto midline = input.textInputState();
    float sceneX = 0, sceneY = 0;
    Node::mapToScene(viewport, caret->x(), caret->y(), sceneX, sceneY);
    assert(input.value() == "axb" && midline.cursor == 2 && midline.anchor == 2 &&
           std::lround(sceneX) == midline.cursorRectX && !animations.hasActive());

    rest("ab");
    edit(first, XKB_KEY_eacute, U'é');
    input.selectAll();
    assert(!caret->visible() && !animations.hasActive());
    edit(replacement, XKB_KEY_x, U'x');
    atRest(replacement);

    rest("ab");
    edit(first, XKB_KEY_eacute, U'é');
    input.setInlineGhost(" suffix");
    expectIme(first);
    atRest(first);
    edit(before, XKB_KEY_BackSpace);
    atRest(before);
    input.setInlineGhost({});

    key(XKB_KEY_End);
    edit(first, XKB_KEY_eacute, U'é');
    expectX(before.x);
    motion.setEnabled(false);
    input.layout(renderer);
    expectIme(first);
    expectX(first.x);
    edit(before, XKB_KEY_BackSpace);
    expectX(before.x);
    motion.setEnabled(true);

    rest("ab");
    edit(first, XKB_KEY_eacute, U'é');
    input.textInputApplyEdit({.commitText = {},
                              .preeditText = "x",
                              .preeditCursorBegin = 1,
                              .preeditCursorEnd = 1,
                              .hasPreedit = true});
    input.layout(renderer);
    const auto composing = input.textInputState();
    assert(input.composing() && composing.surroundingText == first.ime.surroundingText &&
           composing.cursor == first.ime.cursor && sameImeRect(composing, committed.ime));
    atRest(committed);
    input.textInputApplyEdit({.commitText = "x", .preeditText = {}, .hasCommitText = true});
    expectValue(committed);
    input.layout(renderer);
    assert(!input.composing());
    expectIme(committed);
    atRest(committed);

    input.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off);
    const auto rtlEnd = rest("אבג");
    const auto rtlStart = rest("אב");
    assert(rtlStart.x > rtlEnd.x && rtlStart.ime.cursorRectY == rtlEnd.ime.cursorRectY);
    edit(rtlEnd, XKB_KEY_hebrew_gimel, U'ג');
    expectX(rtlStart.x);
    finish(rtlStart.x, rtlEnd);
    edit(rtlStart, XKB_KEY_BackSpace);
    expectX(rtlEnd.x);
    finish(rtlEnd.x, rtlStart);

    motion.setSpeed(.2F);
    input.setTextColors(rgbHex(0x00ff00), {}, {}, rgbHex(0xff0000));
    input.setDisplayProjector([](std::string_view raw) {
        const auto doc = blast::parseIrcFormatting(raw, rgbHex(0x00ff00), rgbHex(0x111111));
        return Input::DisplayProjection{doc.text, blast::ircMarkup(doc),
                                        blast::ircMarkup(doc, false), doc.rawToDisplay};
    });
    const std::string wrapped = "\x04"
                                "00FF00" +
                                std::string(40, 'W') + "\nab";
    const auto inkEnd = rest(wrapped + 'W');
    const auto afterFrame = capture(input);
    const auto inkStart = rest(wrapped);
    const auto beforeFrame = capture(input);
    float startX = 0, top = 0;
    Node::absolutePosition(caret, startX, top);
    const float endX = startX + inkEnd.x - inkStart.x;
    const float stroke = caret->width();
    assert(startX < endX && top > 2 * caret->height() &&
           inkStart.ime.cursorRectY == inkEnd.ime.cursorRectY);

    const auto checkInk = [&](float edge) {
        const auto frame = capture(input);
        bool revealed = false, hidden = false, precedingInk = false;
        for (int y = 0; y < bufferHeight; ++y) {
            const float ly = (y + .5F) / scale;
            for (int x = 0; x < bufferWidth; ++x) {
                const float lx = (x + .5F) / scale;
                const auto pixel = (std::size_t(bufferHeight - 1 - y) * bufferWidth + x) * 4;
                if (ly < top - 1.F) {
                    assert(std::equal(frame.data() + pixel, frame.data() + pixel + 4,
                                      beforeFrame.data() + pixel));
                    precedingInk |= beforeFrame[pixel + 1] > 0;
                } else if (lx > startX + stroke + 1.F && lx < endX - 1.F &&
                           afterFrame[pixel + 1] > beforeFrame[pixel + 1]) {
                    if (lx < edge - 1.F) {
                        assert(frame[pixel + 1] == afterFrame[pixel + 1]);
                        revealed = true;
                    } else if (lx > edge + stroke + 1.F) {
                        assert(frame[pixel + 1] == beforeFrame[pixel + 1]);
                        hidden = true;
                    }
                }
            }
        }
        assert(precedingInk);
        return std::pair{revealed, hidden};
    };
    edit(inkEnd, XKB_KEY_W, U'W');
    expectX(inkStart.x);
    const auto [revealedAtStart, hiddenAtStart] = checkInk(startX);
    assert(!revealedAtStart && hiddenAtStart);
    bool partialInk = false;
    drive(inkStart.x, inkEnd, [&] {
        if (!partialInk) {
            const auto [revealed, hidden] = checkInk(startX + caret->x() - inkStart.x);
            partialInk = revealed && hidden;
        }
        return false;
    });
    assert(partialInk && capture(input) == afterFrame);
    edit(inkStart, XKB_KEY_BackSpace);
    expectX(inkEnd.x);
    const auto [revealedAfterErase, hiddenAfterErase] = checkInk(startX);
    assert(!revealedAfterErase && hiddenAfterErase);
    finish(inkEnd.x, inkStart);
    assert(capture(input) == beforeFrame);

    using Trail = Input::CaretTrailStyle;
    for (const auto style : {Trail::Classic, Trail::MotionBlur, Trail::Blaze, Trail::Lightning,
                             Trail::Railgun, Trail::Torpedo, Trail::Pixiedust}) {
        input.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off, true, style);
        rest(wrapped);
        edit(inkEnd, XKB_KEY_W, U'W');
        atRest(inkEnd);
        assert(capture(input) == afterFrame);
        tickCursorTimers(10ms);
        assert(capture(input) != afterFrame);
        input.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off);
        assert(capture(input) == afterFrame);
        input.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off, true, style);
        edit(inkStart, XKB_KEY_BackSpace);
        atRest(inkStart);
        assert(capture(input) == beforeFrame);
        tickCursorTimers(10ms);
        assert(capture(input) != beforeFrame);
        input.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off);
        assert(capture(input) == beforeFrame);
    }

    input.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off, true, Trail::Torpedo);
    rest(wrapped);
    input.textInputApplyEdit({.commitText = "W", .preeditText = {}, .hasCommitText = true});
    input.layout(renderer);
    expectIme(inkEnd);
    atRest(inkEnd);
    tickCursorTimers(10ms);
    assert(capture(input) != afterFrame);
    dispatcher.keyEvent(XKB_KEY_z, 0, KeyMod::Ctrl, true);
    dispatcher.keyEvent(XKB_KEY_z, 0, KeyMod::Ctrl, false);
    input.layout(renderer);
    expectIme(inkStart);
    tickCursorTimers(10ms);
    assert(capture(input) != beforeFrame);

    input.textInputApplyEdit({.commitText = {},
                              .preeditText = "W",
                              .preeditCursorBegin = 0,
                              .preeditCursorEnd = 0,
                              .hasPreedit = true});
    input.layout(renderer);
    const auto composingFrame = capture(input);
    tickCursorTimers(10ms);
    assert(input.composing() && capture(input) == composingFrame);
    input.textInputApplyEdit({.commitText = "W", .preeditText = {}, .hasCommitText = true});
    input.layout(renderer);
    expectIme(inkEnd);
    assert(!input.composing() && capture(input) == afterFrame);
    tickCursorTimers(10ms);
    assert(capture(input) != afterFrame);

    rest(wrapped);
    key(XKB_KEY_W, U'W');
    key(XKB_KEY_W, U'W');
    input.layout(renderer);
    assert(input.value() == wrapped + "WW" && !animations.hasActive());
    const auto repeated = capture(input);
    tickCursorTimers(10ms);
    assert(capture(input) != repeated);
    input.refreshDisplayProjection(true);
    input.layout(renderer);
    assert(capture(input) != repeated);
    key(XKB_KEY_BackSpace);
    key(XKB_KEY_BackSpace);
    input.layout(renderer);
    expectIme(inkStart);
    tickCursorTimers(10ms);
    assert(capture(input) != beforeFrame);
    motion.setEnabled(false);
    assert(capture(input) == beforeFrame);
    rest(wrapped);
    edit(inkEnd, XKB_KEY_W, U'W');
    tickCursorTimers(10ms);
    assert(capture(input) == afterFrame);
    motion.setEnabled(true);
    rest(wrapped);
    assert(input.insertText("W"));
    input.layout(renderer);
    tickCursorTimers(10ms);
    assert(capture(input) != afterFrame);

    rest(wrapped + 'W');
    input.textInputApplyEdit(
        {.commitText = {}, .preeditText = {}, .deleteBeforeLength = 1, .hasDelete = true});
    input.layout(renderer);
    expectIme(inkStart);
    tickCursorTimers(10ms);
    assert(capture(input) != beforeFrame);

    rest(wrapped + 'W');
    auto middle = input.editingState();
    middle.current.cursorPos = middle.current.selectionAnchor = wrapped.size();
    input.restoreEditingState(middle);
    input.layout(renderer);
    assert(sameImeRect(input.textInputState(), inkStart.ime));
    edit(inkStart, XKB_KEY_Delete);
    assert(capture(input) == beforeFrame);
    tickCursorTimers(10ms);
    assert(capture(input) != beforeFrame);

    rest(wrapped + 'M');
    assert(input.replaceRange(wrapped.size(), wrapped.size() + 1, "W"));
    input.layout(renderer);
    expectIme(inkEnd);
    tickCursorTimers(10ms);
    assert(capture(input) != afterFrame);

    rest(wrapped + 'W');
    key(XKB_KEY_Delete);
    assert(input.replaceRange(wrapped.size(), wrapped.size() + 1, "W"));
    input.layout(renderer);
    tickCursorTimers(10ms);
    assert(capture(input) == afterFrame);
    input.setEditValidator([](auto, auto, bool) { return false; });
    key(XKB_KEY_W, U'W');
    input.layout(renderer);
    tickCursorTimers(10ms);
    assert(capture(input) == afterFrame);

    // Reproduce the tiny leftward kerning of "ow" independent of the installed font.
    // After Delete the insertion edge shifts right inside its own stroke, but the
    // trail should still extend into the removed w, not just into the previous o.
    input.setEditValidator({});
    input.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off, true);
    input.setFontSize(16);
    const std::string prefix = "Here we go no";
    input.setValue(prefix);
    input.setDisplayProjector([](std::string_view raw) {
        auto doc = blast::parseIrcFormatting(raw, rgbHex(0x00ff00), rgbHex(0x111111));
        auto markup = doc.text;
        if (markup.ends_with("ow"))
            markup.replace(markup.size() - 2, 2, "<span letter_spacing=\"-1024\">ow</span>");
        return Input::DisplayProjection{doc.text, markup, markup, doc.rawToDisplay};
    });
    const auto final = rest(prefix);
    const auto settled = capture(input);
    rest(prefix + 'w');
    input.moveCaretLeft();
    input.restoreEditingState(input.editingState());
    input.layout(renderer);
    const float drift = final.x - caret->x();
    assert(drift > 0 && drift <= caret->width());
    edit(final, XKB_KEY_Delete);
    tickCursorTimers(10ms);
    const auto deleted = capture(input);
    float left, topEdge;
    Node::absolutePosition(caret, left, topEdge);
    bool reachesRemovedCell = false;
    for (std::size_t p = 0; p < deleted.size(); ++p)
        if (deleted[p] != settled[p] && (p / 4 % bufferWidth) > (left + caret->width()) * scale)
            reachesRemovedCell = true;
    assert(reachesRemovedCell);

    dispatcher.setFocus(nullptr);
    dispatcher.setSceneRoot(nullptr);
    motion.setSpeed(previousSpeed);
    motion.setEnabled(wasEnabled);
}

void pixelPartitionCheck(wl_display *display, RenderContext &context) {
    wl_compositor *compositor = nullptr;
    auto *registry = wl_display_get_registry(display);
    const wl_registry_listener listener{
        [](void *data, wl_registry *registry, std::uint32_t name, const char *interface,
           std::uint32_t version) {
            if (std::string_view(interface) == "wl_compositor")
                *static_cast<wl_compositor **>(data) =
                    static_cast<wl_compositor *>(wl_registry_bind(
                        registry, name, &wl_compositor_interface, std::min(version, 4u)));
        },
        [](void *, wl_registry *, std::uint32_t) {}};
    wl_registry_add_listener(registry, &listener, &compositor);
    assert(wl_display_roundtrip(display) >= 0 && compositor);
    auto *surface = wl_compositor_create_surface(compositor);
    assert(surface);
    {
        // Actual per-axis ratios (101/64, 83/48), deliberately not contentScale().
        RenderTarget target;
        target.create(surface, context);
        target.setLogicalSize(64, 48);
        target.resize(101, 83);
        struct Readback final : CustomDrawNode {
            explicit Readback(const RenderTarget &target) : target(target) {}
            const RenderTarget &target;
            mutable std::vector<std::uint8_t> pixels;
            void draw(RenderBackend &, const CustomDrawContext &) const override {
                pixels.resize(std::size_t(target.bufferWidth()) * target.bufferHeight() * 4);
                glReadPixels(0, 0, target.bufferWidth(), target.bufferHeight(), GL_RGBA,
                             GL_UNSIGNED_BYTE, pixels.data());
                assert(glGetError() == GL_NO_ERROR);
            }
        } readback(target);
        readback.setHitTestVisible(false);
        const auto capture = [&](Node &scene) {
            readback.setSize(target.logicalWidth(), target.logicalHeight());
            readback.pixels.clear();
            context.renderScene(target, &scene, &readback);
            assert(readback.pixels.size() ==
                   std::size_t(target.bufferWidth()) * target.bufferHeight() * 4);
            return readback.pixels;
        };

        // Change tint, baked RGB, and finally opacity on already-rasterized text.
        TextNode ink;
        ink.setPosition(5, 35);
        ink.setFontSize(26);
        const auto checkInk = [&](Color color, std::array<int, 4> expected) {
            ink.setColor(color);
            const auto frame = capture(ink);
            std::array<int, 4> peak{};
            for (std::size_t i = 0; i < frame.size(); ++i)
                peak[i % 4] = std::max(peak[i % 4], int(frame[i]));
            for (std::size_t channel = 0; channel < peak.size(); ++channel)
                assert(std::abs(peak[channel] - expected[channel]) <= 2);
        };
        for (const bool markup : {false, true}) {
            ink.setText(markup ? "H<span foreground=\"#00ff00\">H</span>" : "HH");
            ink.setUseMarkup(markup);
            checkInk(rgba(1, 0, 0, .5F), {128, markup ? 128 : 0, 0, 128});
            checkInk(rgbHex(0x0000ff), {0, markup ? 255 : 0, 255, 255});
            checkInk(rgbHex(0xff0000), {255, markup ? 255 : 0, 0, 255});
        }

        // The live source outlives both proxy trees. No cloned models or text/AA dependencies.
        RectNode source;
        RoundedRectStyle transparent;
        transparent.fill = rgba(0.F, 0.F, 0.F, 0.F);
        source.setStyle(transparent);
        source.setSize(64, 48);
        source.setClipChildren(true);
        auto fill = std::make_unique<RectNode>();
        RoundedRectStyle style;
        style.fill = rgba(.2F, .4F, .6F, .5F);
        style.noAa = true;
        fill->setStyle(style);
        fill->setSize(64, 48);
        source.addChild(std::move(fill));
        RenderProxyNode reference(&source);
        reference.setSize(64, 48);
        Node partitioned;
        partitioned.setSize(64, 48);
        partitioned.setClipChildren(true);
        const std::array<float, 4> xs{0.F, 17.3F, 39.7F, 64.F};
        const std::array<float, 4> ys{0.F, 13.2F, 31.6F, 48.F};
        for (std::size_t row = 0; row + 1 < ys.size(); ++row)
            for (std::size_t column = 0; column + 1 < xs.size(); ++column) {
                auto tile = std::make_unique<Node>();
                tile->setPosition(0, 0);
                tile->setSize(64, 48);
                tile->setClipChildren(true);
                tile->setPixelPartitionClip(xs[column], ys[row], xs[column + 1], ys[row + 1]);
                auto proxy = std::make_unique<RenderProxyNode>(&source);
                proxy->setPosition(0, 0);
                proxy->setSize(64, 48);
                tile->addChild(std::move(proxy));
                partitioned.addChild(std::move(tile));
            }
        for (const auto offset :
             {std::array{.17F, .43F}, std::array{.37F, .11F}, std::array{.71F, .67F}}) {
            reference.setPosition(offset[0], offset[1]);
            partitioned.setPosition(offset[0], offset[1]);
            const auto expected = capture(reference);
            const auto actual = capture(partitioned);
            // Ignore outer round-vs-outward edges, but include every internal seam and crossing.
            for (int y = 4; y < 79; ++y)
                for (int x = 8; x < 94; ++x) {
                    const auto index = (std::size_t(82 - y) * 101 + x) * 4;
                    assert(expected[index] > 0 && expected[index + 3] >= 126 &&
                           expected[index + 3] <= 129);
                    for (std::size_t channel = 0; channel < 4; ++channel) {
                        const int delta = int(actual[index + channel]) - expected[index + channel];
                        if (std::abs(delta) > 1)
                            std::fprintf(stderr,
                                         "pixel partition seam: offset=(%g,%g) pixel=(%d,%d) "
                                         "channel=%zu expected=%u actual=%u\n",
                                         offset[0], offset[1], x, y, channel,
                                         unsigned(expected[index + channel]),
                                         unsigned(actual[index + channel]));
                        assert(std::abs(delta) <= 1);
                    }
                }
        }
        {
            struct BlurSource final : CustomDrawNode {
                mutable int captures = 0;
                void draw(RenderBackend &, const CustomDrawContext &) const override {
                    ++captures;
                    GLint viewport[4]{};
                    glGetIntegerv(GL_VIEWPORT, viewport);
                    assert(viewport[2] == 20 && viewport[3] == 16);
                }
            } blurSource;
            blurSource.setSize(20, 16);
            auto blurInk = std::make_unique<RectNode>();
            auto *inkNode = blurInk.get();
            RoundedRectStyle inkStyle;
            inkStyle.fill = rgbHex(0xffffff);
            inkStyle.noAa = true;
            blurInk->setStyle(inkStyle);
            blurInk->setPosition(10, 0);
            blurInk->setSize(10, 16);
            blurSource.addChild(std::move(blurInk));

            Node blurScene;
            blurScene.setPosition(8.25F, 6.5F);
            blurScene.setSize(20, 16);
            blurScene.setClipChildren(true);
            blurScene.setPixelPartitionClip(9, 0, 20, 16);
            auto blur = std::make_unique<RenderProxyNode>(&blurSource);
            blur->setSize(20, 16);
            blur->setForegroundBlurRadius(4);
            blurScene.addChild(std::move(blur));

            const std::unique_ptr<wl_surface, decltype(&wl_surface_destroy)> menuSurface(
                wl_compositor_create_surface(compositor), wl_surface_destroy);
            assert(menuSurface);
            RenderTarget menuTarget;
            const auto createMenu = [&] {
                menuTarget.create(menuSurface.get(), context);
                menuTarget.setLogicalSize(64, 48);
                menuTarget.resize(101, 83);
            };
            createMenu();

            const auto initial = capture(blurScene);
            const auto alpha = [&](int x, int y) {
                return initial[(std::size_t(82 - y) * 101 + x) * 4 + 3];
            };
            assert(blurSource.captures == 1 && alpha(26, 18) == 0 && alpha(27, 18) > 0 &&
                   alpha(29, 18) < 255);

            Node menu;
            context.renderScene(menuTarget, &menu);
            assert(capture(blurScene) == initial && blurSource.captures == 1);
            context.renderScene(menuTarget, &blurScene);
            assert(capture(blurScene) == initial && blurSource.captures == 2);

            inkStyle.fill = rgbHex(0xff0000);
            inkNode->setStyle(inkStyle);
            const auto updated = capture(blurScene);
            context.renderScene(menuTarget, &blurScene);
            assert(updated != initial && blurSource.captures == 4);

            menuTarget.destroy();
            createMenu();
            context.renderScene(menuTarget, &blurScene);
            assert(capture(blurScene) == updated && blurSource.captures == 5);

            context.invalidateGlyphTexturesNextFrame();
            assert(capture(blurScene) == updated && blurSource.captures == 6);
            context.renderScene(menuTarget, &blurScene);
            assert(blurSource.captures == 7);
        }
        // Compare live trail and blink against the same native caret and text without effects.
        using Shape = Input::CaretShape;
        using Blink = Input::CaretBlink;
        Input editor;
        editor.setFrameVisible(false);
        editor.setFontFamily("monospace");
        editor.setFontSize(12);
        editor.setValue("i  i  ");
        editor.setCaretStyle(Shape::Box, Blink::Off);
        // A translucent caret makes any trail paint leaking through the destination mask visible.
        constexpr float caretAlpha = .65F;
        editor.setTextColors({}, {}, {}, rgba(.9F, .2F, .5F, caretAlpha));
        editor.setSize(64, 48);
        InputDispatcher focus;
        focus.setSceneRoot(&editor);
        focus.setFocus(editor.inputArea());
        ScaledRenderer renderer(context, 1.F);
        const bool motion = MotionService::instance().enabled();
        MotionService::instance().setEnabled(true);
        const auto placeAt = [&](std::size_t pos = 0) {
            auto state = editor.editingState();
            state.current.cursorPos = state.current.selectionAnchor = pos;
            editor.restoreEditingState(state);
            editor.measure(renderer, LayoutConstraints::exact(64, 48));
            editor.layout(renderer);
        };
        const auto moveRight = [&](int cells) {
            for (int i = 0; i < cells; ++i)
                editor.moveCaretRight();
        };
        placeAt();
        moveRight(2);
        const auto shortPlain = capture(editor);
        moveRight(2);
        const auto plain = capture(editor);
        tickCursorTimers(2ms);
        assert(capture(editor) == plain); // Trail is opt-in even for a long move.
        const auto ime = editor.textInputState();
        const auto moved = editor.editingState();

        editor.setCaretStyle(Shape::Box, Blink::Off, true);
        placeAt();
        moveRight(4);
        assert(editor.editingStateMatches(moved) && sameImeRect(editor.textInputState(), ime));
        assert(capture(editor) == plain); // Destination moves immediately, before trail dwell.
        tickCursorTimers(2ms);
        tickCursorTimers(50ms);
        const auto trailing = capture(editor);
        assert(trailing != plain);

        Node *viewport = nullptr;
        Node *caret = nullptr;
        Node *trail = nullptr;
        for (const auto &child : editor.children())
            if (child->clipChildren()) {
                viewport = child.get();
                for (const auto &layer : child->children()) {
                    if (layer->type() == NodeType::Rect && layer->zIndex() == 1)
                        caret = layer.get();
                    if (layer->type() == NodeType::CustomDraw)
                        trail = layer.get();
                }
            }
        assert(viewport && caret && trail);
        enum Tone { Accent = 1, Flame = 2, Electric = 4, Violet = 8, Aqua = 16, Glitter = 32 };
        const auto checkPixels = [&](const auto &frame, const auto &baseline) {
            float cx = 0, cy = 0;
            Node::absolutePosition(caret, cx, cy);
            bool translucentTrailPixel = false;
            bool nativeOpacity = false;
            unsigned tones = 0;
            for (int y = 0; y < 83; ++y)
                for (int x = 0; x < 101; ++x) {
                    const float lx = (x + .5F) * 64.F / 101.F;
                    const float ly = (y + .5F) * 48.F / 83.F;
                    const auto pixel = (std::size_t(82 - y) * 101 + x) * 4;
                    const bool outside = lx < viewport->x() || ly < viewport->y() ||
                                         lx >= viewport->x() + viewport->width() ||
                                         ly >= viewport->y() + viewport->height();
                    const bool masked = lx > cx + 1 && lx < cx + caret->width() - 1 &&
                                        ly > cy + 1 && ly < cy + caret->height() - 1;
                    nativeOpacity |=
                        masked && std::abs(baseline[pixel + 3] / 255.F - caretAlpha) <= 1.F / 255.F;
                    if (outside || masked)
                        assert(std::equal(frame.begin() + pixel, frame.begin() + pixel + 4,
                                          baseline.begin() + pixel));
                    translucentTrailPixel |=
                        baseline[pixel + 3] == 0 && frame[pixel + 3] > 0 && frame[pixel + 3] < 255;
                    if (baseline[pixel + 3] == 0)
                        for (int channel = 0; channel < 3; ++channel)
                            assert(frame[pixel + channel] <= frame[pixel + 3]);
                    if (baseline[pixel + 3] == 0 && frame[pixel + 3] >= 36) {
                        const float a = frame[pixel + 3];
                        const float r = frame[pixel] / a, g = frame[pixel + 1] / a,
                                    b = frame[pixel + 2] / a;
                        if (r > .83F && g < .32F && b > .43F && b < .60F)
                            tones |= Accent;
                        if (r > .85F && g > .26F && b < .38F)
                            tones |= Flame;
                        if (r < .25F && g > .36F && g < .65F && b > .9F)
                            tones |= Electric;
                        if (r > .8F && g > .39F && g < .58F && b > .9F)
                            tones |= Violet;
                        if (r < .5F && g > .81F && b > .86F)
                            tones |= Aqua;
                        if (r > .91F && g > .62F && b > .62F && b < .95F)
                            tones |= Glitter;
                    }
                }
            assert(nativeOpacity && translucentTrailPixel);
            return tones;
        };
        assert(checkPixels(trailing, plain) & Accent);

        editor.setWindowActive(false);
        const auto inactive = capture(editor);
        assert(inactive != plain && focus.focusedArea() == editor.inputArea());
        assert(editor.editingStateMatches(moved) && sameImeRect(editor.textInputState(), ime));
        editor.layout(renderer);
        assert(capture(editor) == inactive);
        editor.setWindowActive(true);
        assert(capture(editor) == plain && focus.focusedArea() == editor.inputArea());
        assert(editor.editingStateMatches(moved) && sameImeRect(editor.textInputState(), ime));

        placeAt(1);
        moveRight(1);
        tickCursorTimers(5ms);
        assert(checkPixels(capture(editor), shortPlain) & Accent);

        using Trail = Input::CaretTrailStyle;
        constexpr std::array styles{
            std::pair{Trail::MotionBlur, Accent},  std::pair{Trail::Blaze, Flame},
            std::pair{Trail::Lightning, Electric}, std::pair{Trail::Railgun, Violet},
            std::pair{Trail::Torpedo, Aqua},       std::pair{Trail::Pixiedust, Glitter}};
        for (const auto &[style, tone] : styles) {
            editor.setCaretStyle(Shape::Box, Blink::Off, true, style);
            placeAt(1);
            moveRight(1);
            tickCursorTimers(5ms);
            checkPixels(capture(editor), shortPlain);
            placeAt();
            editor.setWindowActive(false);
            editor.setWindowActive(true);
            moveRight(4);
            assert(capture(editor) == plain);
            tickCursorTimers(5ms);
            tickCursorTimers(26ms);
            const auto live = capture(editor);
            assert(live != plain && live != trailing);
            assert(checkPixels(live, plain) & tone);
            assert(editor.editingStateMatches(moved) && sameImeRect(editor.textInputState(), ime));
            tickCursorTimers(550ms);
            assert(capture(editor) == plain);
        }

        editor.setCaretStyle(Shape::Box, Blink::Off, true, Trail::Torpedo);
        for (const auto &[from, arrow] :
             {std::pair{1U, XKB_KEY_Right}, std::pair{3U, XKB_KEY_Left}}) {
            placeAt(from);
            focus.keyEvent(arrow, 0, 0, true);
            focus.keyEvent(arrow, 0, 0, false);
            assert(editor.cursorPosition() == 2 && capture(editor) == shortPlain);
            tickCursorTimers(5ms);
            tickCursorTimers(26ms);
            const auto frame = capture(editor);
            assert(checkPixels(frame, shortPlain) & Aqua);
            float caretX = 0, caretY = 0;
            Node::absolutePosition(caret, caretX, caretY);
            float reach = 0;
            for (std::size_t p = 0; p < frame.size(); p += 4) {
                if (shortPlain[p + 3] != 0 || frame[p + 3] < 64 || 2 * frame[p] >= frame[p + 1] ||
                    frame[p + 1] < .75F * frame[p + 3])
                    continue;
                const float x = ((p / 4 % 101) + .5F) * 64.F / 101.F;
                const float behind = from < 2 ? caretX - x : x - (caretX + caret->width());
                reach = std::max(reach, behind);
            }
            assert(reach >= 4.F);
            tickCursorTimers(300ms);
            assert(capture(editor) == shortPlain);
        }
        placeAt(4);

        using TrailStyle = Input::CaretTrailStyle;
        editor.setCaretStyle(Shape::Box, Blink::Step, false, TrailStyle::Classic, 200ms);
        assert(capture(editor) == plain);
        tickCursorTimers(525ms);
        assert(capture(editor) == inactive);
        assert(editor.editingStateMatches(moved) && sameImeRect(editor.textInputState(), ime));
        editor.moveCaretLeft();
        moveRight(1);
        assert(capture(editor) == plain); // Movement restarts a hidden step blink immediately.
        focus.pointerEnter(20, 24, 402);
        editor.setCaretStyle(Shape::Box, Blink::Smooth);
        assert(capture(editor) == plain);
        for (int i = 0; i < 4; ++i) {
            focus.keyEvent(XKB_KEY_x, 'x', 0, true);
            focus.keyEvent(XKB_KEY_BackSpace, 0, 0, true);
            editor.layout(renderer);
            tickCursorTimers(140ms);
            assert(capture(editor) == plain);
        }
        editor.restoreEditingState(moved);
        editor.layout(renderer);
        tickCursorTimers(750ms);
        focus.syncPointerHover();
        const auto faded = capture(editor);
        assert(faded != plain && faded != inactive);
        assert(editor.editingStateMatches(moved) && sameImeRect(editor.textInputState(), ime));
        focus.pointerMotion(21, 24, 403);
        assert(capture(editor) == plain);
        const auto opacity = [&](const auto &frame) {
            int alpha = 0;
            for (std::size_t i = 3; i < frame.size(); i += 4)
                if (plain[i] > inactive[i])
                    alpha += int(frame[i]) - int(inactive[i]);
            return alpha;
        };
        const int solid = opacity(plain);
        editor.setCaretStyle(Shape::Box, Blink::Smooth, false, TrailStyle::Classic, 250ms);
        tickCursorTimers(625ms);
        const int fadingOut = opacity(capture(editor));
        tickCursorTimers(125ms);
        const int trough = opacity(capture(editor));
        tickCursorTimers(125ms);
        const int fadingIn = opacity(capture(editor));
        tickCursorTimers(100ms);
        const int recovered = opacity(capture(editor));
        assert(trough > solid / 10 && trough < solid / 3);
        assert(fadingOut > trough && fadingOut < solid * 4 / 5);
        assert(fadingIn > trough && fadingIn < solid * 4 / 5);
        assert(recovered > solid * 9 / 10);

        const auto smoothOpacity = [&](std::chrono::milliseconds fade) {
            editor.setCaretStyle(Shape::Box, Blink::Smooth, false, TrailStyle::Classic, fade);
            assert(capture(editor) == plain);
            tickCursorTimers(720ms);
            return opacity(capture(editor));
        };
        const int fast = smoothOpacity(200ms);
        const int slow = smoothOpacity(5000ms);
        assert(slow > 2 * fast && slow > 0);
        editor.setCaretStyle(Shape::Box, Blink::Off);
        assert(capture(editor) == plain);
        for (const bool composing : {false, true}) {
            editor.selectAll();
            if (composing)
                editor.textInputApplyEdit({.commitText = {},
                                           .preeditText = "猫",
                                           .preeditCursorBegin = 0,
                                           .preeditCursorEnd = 0,
                                           .hasPreedit = true});
            editor.layout(renderer);
            const auto preserved = editor.editingState();
            const auto undo = preserved.history->undo, redo = preserved.history->redo;
            editor.setOnContextMenu([&](const InputArea::PointerData *) {
                assert(editor.editingStateMatches(preserved));
                assert(preserved.history->undo == undo && preserved.history->redo == redo);
            });
            float left = 0, top = 0, right = 0, bottom = 0;
            Node::transformedBounds(editor.inputArea(), left, top, right, bottom);
            const float x = (left + right) * .5F, y = (top + bottom) * .5F;
            assert(focus.inputAreaAt(x, y) == editor.inputArea());
            focus.pointerButton(x, y, BTN_RIGHT, true, 400, 1000, false);
            focus.pointerMotion(left + (right - left) * .75F, y, 401);
            focus.pointerButton(x, y, BTN_RIGHT, false, 402, 1010, false);
            assert(editor.editingStateMatches(preserved));
            focus.keyEvent(XKB_KEY_Menu, 0, 0, true);
            assert(editor.editingStateMatches(preserved));
            focus.keyEvent(XKB_KEY_F10, 0, KeyMod::Shift, true);
            assert(editor.editingStateMatches(preserved));
            assert(preserved.history->undo == undo && preserved.history->redo == redo);
            editor.setOnContextMenu({});
            editor.textInputResetPreedit();
        }
        for (const bool pointer : {false, true}) {
            Node menuScene;
            menuScene.setSize(64, 48);
            auto field = std::make_unique<Input>();
            auto *temporary = field.get();
            temporary->setOnContextMenu(
                [&](const InputArea::PointerData *) { menuScene.removeChild(temporary); });
            temporary->measure(renderer, LayoutConstraints::exact(64, 48));
            temporary->setSize(64, 48);
            temporary->layout(renderer);
            menuScene.addChild(std::move(field));
            focus.setSceneRoot(&menuScene);
            focus.setFocus(temporary->inputArea());
            if (pointer) {
                float left = 0, top = 0, right = 0, bottom = 0;
                Node::transformedBounds(temporary->inputArea(), left, top, right, bottom);
                const float x = (left + right) * .5F, y = (top + bottom) * .5F;
                assert(focus.inputAreaAt(x, y) == temporary->inputArea());
                focus.pointerButton(x, y, BTN_RIGHT, true, 403, 1020, false);
                focus.pointerButton(x, y, BTN_RIGHT, false, 404, 1030, false);
            } else
                focus.keyEvent(XKB_KEY_Menu, 0, 0, true);
            assert(menuScene.children().empty());
            assert(focus.focusedArea() == nullptr && !focus.pointerCaptured() &&
                   focus.pendingTouchPressArea() == nullptr);
            focus.setSceneRoot(&editor);
        }

        auto &input = editor;
        auto &dispatcher = focus;
        dispatcher.setFocus(input.inputArea());
        input.setCaretStyle(Shape::Box, Blink::Off, true);
        const auto scrollFixture = [&](bool multiline, const std::string &value) {
            input.setMultiline(multiline);
            input.setValue(value);
            auto atStart = input.editingState();
            atStart.current.cursorPos = atStart.current.selectionAnchor = 0;
            atStart.scrollX = atStart.scrollY = 0;
            input.restoreEditingState(atStart);
            input.measure(renderer, LayoutConstraints::exact(96, 54));
            input.setSize(96, 54);
            input.layout(renderer);
        };
        const auto key = [&](std::uint32_t sym, std::uint32_t utf32 = 0) {
            dispatcher.keyEvent(sym, utf32, 0, true);
            dispatcher.keyEvent(sym, utf32, 0, false);
        };
        const auto verifyNavigationScroll = [&](std::uint32_t sym, auto scroll) {
            auto before = input.editingState();
            for (std::size_t i = 0; i < before.current.value.size(); ++i) {
                key(sym);
                auto after = input.editingState();
                assert(after.current.cursorPos > before.current.cursorPos);
                if (after.*scroll > before.*scroll)
                    break;
                before = std::move(after);
            }
            // Replay just the scrolling keystroke, without a pending trail from earlier keys.
            input.restoreEditingState(before);
            input.layout(renderer);
            assert(!trail->visible());
            key(sym);
            const auto after = input.editingState();
            assert(after.current.value == before.current.value &&
                   after.current.cursorPos > before.current.cursorPos &&
                   after.*scroll > before.*scroll);
            assert(!trail->visible());
            tickCursorTimers(2ms);
            assert(trail->visible() && caret->visible());
        };
        target.setLogicalSize(96, 54);
        target.resize(96, 54);
        const std::string longLine(60, 'i');
        scrollFixture(false, longLine);
        verifyNavigationScroll(XKB_KEY_Right, &Input::EditingState::scrollX);
        input.restoreEditingState(input.editingState());
        input.layout(renderer);
        const auto insertion = input.cursorPosition();
        const auto editedLine = longLine.substr(0, insertion) + 'x' + longLine.substr(insertion);
        key(XKB_KEY_x, 'x');
        input.layout(renderer);
        assert(input.cursorPosition() == insertion + 1 && input.value() == editedLine);
        const auto inserted = capture(input);
        tickCursorTimers(15ms);
        assert(trail->visible() && capture(input) != inserted);

        key(XKB_KEY_Right);
        tickCursorTimers(2ms);
        assert(trail->visible());
        key(XKB_KEY_BackSpace);
        input.layout(renderer);
        assert(input.cursorPosition() == insertion + 1 &&
               input.value() == editedLine.substr(0, insertion + 1) + editedLine.substr(insertion + 2));
        tickCursorTimers(15ms);
        assert(trail->visible());

        scrollFixture(true, "ii\nii\nii\nii\nii\nii");
        verifyNavigationScroll(XKB_KEY_Down, &Input::EditingState::scrollY);
        const auto beforeWheel = input.editingState();
        input.restoreEditingState(beforeWheel);
        input.layout(renderer);
        assert(!trail->visible());
        assert(dispatcher.pointerAxis(30, 20, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                      WL_POINTER_AXIS_SOURCE_WHEEL, -15, 0, -120, -1.F));
        input.layout(renderer);
        const auto wheeled = input.editingState();
        assert(wheeled.current == beforeWheel.current && wheeled.scrollY < beforeWheel.scrollY);
        tickCursorTimers(15ms);
        assert(!trail->visible());

        const auto checkRows = [&](Shape shape, Trail style, float scale) {
            target.setLogicalSize(96, 72);
            target.resize(int(96 * scale), int(72 * scale));
            target.setContentScale(scale);
            auto &scaled = target.renderer();
            input.setCaretStyle(shape, Blink::Off, true, style);
            input.setValue(longLine);
            auto start = input.editingState();
            start.current.cursorPos = start.current.selectionAnchor = 0;
            start.scrollX = start.scrollY = 0;
            input.restoreEditingState(start);
            input.measure(scaled, LayoutConstraints::exact(96, 72));
            input.layout(scaled);
            key(XKB_KEY_End);
            key(XKB_KEY_Left);
            input.restoreEditingState(input.editingState());
            input.layout(scaled);
            const auto last = input.textInputState();
            key(XKB_KEY_Right);
            const auto first = input.textInputState();
            assert(first.cursorRectY > last.cursorRectY &&
                   last.cursorRectX - first.cursorRectX > 36);
            const auto still = capture(input);
            tickCursorTimers(5ms);
            const auto wrapped = capture(input);
            assert(wrapped != still);
            for (std::size_t i = 0; i < still.size(); ++i)
                if (wrapped[i] != still[i])
                    assert((i / 4 % target.bufferWidth()) / scale < first.cursorRectX + 24);

            MotionService::instance().setEnabled(false);
            assert(capture(input) == still);
            tickCursorTimers(12ms);
            MotionService::instance().setEnabled(true);
            assert(!trail->visible() && capture(input) == still);
            input.restoreEditingState(input.editingState());
            input.layout(scaled);
            key(XKB_KEY_Up);
            const auto up = input.textInputState();
            assert(up.cursorRectY < first.cursorRectY && up.cursorRectX == first.cursorRectX);
            const auto arrived = capture(input);
            tickCursorTimers(5ms);
            const auto vertical = capture(input);
            bool priorRow = false;
            for (std::size_t i = 0; i < arrived.size(); ++i)
                if (vertical[i] != arrived[i]) {
                    const auto y = target.bufferHeight() - 1 - int(i / 4 / target.bufferWidth());
                    priorRow |= y / scale >= first.cursorRectY;
                }
            assert(priorRow);
        };
        checkRows(Shape::Line, Trail::Classic, 1.F);
        checkRows(Shape::Box, Trail::MotionBlur, 1.5F);
        checkRows(Shape::Underline, Trail::Lightning, 2.F);
        focus.setFocus(nullptr);
        focus.setSceneRoot(nullptr);
        MotionService::instance().setEnabled(motion);
        caretGlideCheck(target, capture);
    }
    wl_surface_destroy(surface);
    wl_compositor_destroy(compositor);
    wl_registry_destroy(registry);
}

// Run with --native inside the same isolated Wayland/EGL environment as the app captures.
void nativeCheck(bool pixelsOnly) {
    const std::unique_ptr<wl_display, decltype(&wl_display_disconnect)> connection(
        wl_display_connect(nullptr), wl_display_disconnect);
    auto *display = connection.get();
    assert(display);
    {
        GlSharedContext shared;
        shared.initialize(display);
        RenderContext context;
        context.initialize(shared);
        pixelPartitionCheck(display, context);
        ScaledRenderer renderer(context, 1.F);
        if (pixelsOnly)
            return;
        // The block and inverse glyph use exactly the native cell/layout, never the IME edge.
        const bool initialMotion = MotionService::instance().enabled();
        MotionService::instance().setEnabled(false);
        for (const float scale : {1.F, 1.5F, 2.F}) {
            ScaledRenderer scaled(context, scale);
            Input block;
            block.setMultiline(true);
            block.setFontSize(16);
            block.setFontFamily("monospace");
            block.setValue("Wi猫👩‍💻 á אב");
            block.setCaretStyle(Input::CaretShape::Box, Input::CaretBlink::Off);
            auto state = block.editingState();
            state.current.cursorPos = state.current.selectionAnchor = 0;
            block.restoreEditingState(state);
            InputDispatcher focus;
            focus.setSceneRoot(&block);
            focus.setFocus(block.inputArea());
            const auto bounds = LayoutConstraints::exact(180, 80);
            block.measure(scaled, bounds);
            block.setSize(180, 80);
            for (const auto fill : {rgbHex(0xeeeeee), rgbHex(0x111111)}) {
                block.setTextColors({}, {}, {}, fill);
                block.layout(scaled);
                Node *viewport = nullptr;
                RectNode *caret = nullptr;
                Label *original = nullptr;
                Node *inverse = nullptr;
                for (const auto &child : block.children())
                    if (child->clipChildren()) {
                        viewport = child.get();
                        for (const auto &layer : child->children()) {
                            if (layer->type() == NodeType::Rect && layer->zIndex() == 1)
                                caret = static_cast<RectNode *>(layer.get());
                            if (auto *label = dynamic_cast<Label *>(layer.get()))
                                original = label;
                            if (layer->zIndex() == 2)
                                inverse = layer.get();
                        }
                    }
                assert(viewport && caret && original && inverse && inverse->visible());
                assert(caret->style().fillMode == FillMode::Solid && caret->style().fill == fill);
                assert(inverse->clipChildren() && !inverse->hitTestVisible());
                assert(near(inverse->x(), caret->x()) && near(inverse->y(), caret->y()) &&
                       near(inverse->width(), caret->width()) &&
                       near(inverse->height(), caret->height()));
                assert(caret->x() >= 0 && caret->y() >= 0 &&
                       caret->x() + caret->width() <= viewport->width() + .01F &&
                       caret->y() + caret->height() <= viewport->height() + .01F);
                auto *glyph = dynamic_cast<Label *>(inverse->children().front().get());
                assert(glyph && glyph->text() == original->text() &&
                       glyph->font() == original->font() &&
                       near(glyph->x() + inverse->x(), original->x()) &&
                       near(glyph->y() + inverse->y(), original->y()));
                bool foundInk = false;
                for (const auto &child : glyph->children())
                    if (const auto *ink = dynamic_cast<const TextNode *>(child.get())) {
                        foundInk = true;
                        assert(!ink->useMarkup() &&
                               ink->color() == readableTextColorForBackground(fill));
                    }
                assert(foundInk);
                const auto imeEdge = block.textInputState();
                assert(caret->width() > imeEdge.cursorRectWidth);
                const auto saved = block.editingState();
                block.selectAll();
                assert(!caret->visible() && !inverse->visible());
                block.restoreEditingState(saved);
                block.layout(scaled);
                assert(caret->visible() && inverse->visible());
                block.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off);
                block.layout(scaled);
                assert(!inverse->visible() && block.editingStateMatches(saved));
                const auto lineIme = block.textInputState();
                assert(lineIme.cursorRectWidth == imeEdge.cursorRectWidth &&
                       lineIme.cursorRectHeight == imeEdge.cursorRectHeight);
                block.setCaretStyle(Input::CaretShape::Box, Input::CaretBlink::Off);
            }
            auto end = block.editingState();
            end.current.cursorPos = end.current.selectionAnchor = block.value().size();
            block.restoreEditingState(end);
            block.layout(scaled);
            assert(block.textInputState().cursor ==
                   static_cast<std::int32_t>(block.value().size()));
            for (const auto &viewport : block.children())
                if (viewport->clipChildren())
                    for (const auto &layer : viewport->children())
                        if (layer->zIndex() == 1 && layer->type() == NodeType::Rect)
                            assert(layer->width() > block.textInputState().cursorRectWidth);
            // Plain native fields must reshape the committed row after cancelling preedit too.
            for (const auto &[sym, expected] : {std::pair{XKB_KEY_Home, std::size_t{6}},
                                                std::pair{XKB_KEY_End, std::size_t{12}}}) {
                block.setValue("first\nsecond");
                auto base = block.editingState();
                base.current.cursorPos = base.current.selectionAnchor = 8;
                block.restoreEditingState(base);
                block.textInputApplyEdit({.commitText = {},
                                          .preeditText = "日本😀\nwrapped\n",
                                          .preeditCursorBegin = 10,
                                          .preeditCursorEnd = 10,
                                          .hasPreedit = true});
                block.layout(scaled);
                const auto composing = block.editingState();
                const auto undo = composing.history->undo, redo = composing.history->redo;
                focus.keyEvent(sym, 0, 0, true);
                focus.keyEvent(sym, 0, 0, false);
                assert(!block.composing() && block.value() == "first\nsecond" &&
                       block.cursorPosition() == expected && block.selectionAnchor() == expected &&
                       composing.history->undo == undo && composing.history->redo == redo);
            }
            block.setMultiline(false);
            block.setTextAlign(TextAlign::Center);
            block.setValue("abcXYZ");
            auto centered = block.editingState();
            centered.current.cursorPos = centered.current.selectionAnchor = 4;
            block.restoreEditingState(centered);
            block.layout(scaled);
            const auto committedFour = block.textInputState();
            centered.current.cursorPos = centered.current.selectionAnchor = 2;
            block.restoreEditingState(centered);
            block.layout(scaled);
            const auto committedTwo = block.textInputState();
            block.textInputApplyEdit({.commitText = {},
                                      .preeditText = "WWWWWWWW",
                                      .preeditCursorBegin = 1,
                                      .preeditCursorEnd = 1,
                                      .hasPreedit = true});
            block.layout(scaled);
            const auto painted = block.textInputState();
            const auto composing = block.editingState();
            const auto undo = composing.history->undo, redo = composing.history->redo;
            const auto allocatedX = block.x(), allocatedY = block.y();
            const auto allocatedW = block.width(), allocatedH = block.height();
            const float pressX = painted.cursorRectX;
            const float pressY = painted.cursorRectY + painted.cursorRectHeight / 2;
            assert(focus.pointerButton(pressX, pressY, BTN_LEFT, true, 100, 1000, false));
            const auto cancelled = block.textInputState();
            assert(!block.composing() && block.cursorPosition() == 2 &&
                   cancelled.cursorRectX == committedTwo.cursorRectX &&
                   cancelled.cursorRectY == committedTwo.cursorRectY && block.x() == allocatedX &&
                   block.y() == allocatedY && block.width() == allocatedW &&
                   block.height() == allocatedH);
            focus.pointerMotion(committedFour.cursorRectX,
                                committedFour.cursorRectY + committedFour.cursorRectHeight / 2,
                                101);
            assert(block.cursorPosition() == 4 && block.selectionAnchor() == 2 &&
                   block.value() == "abcXYZ" && composing.history->undo == undo &&
                   composing.history->redo == redo);
            focus.pointerButton(committedFour.cursorRectX,
                                committedFour.cursorRectY + committedFour.cursorRectHeight / 2,
                                BTN_LEFT, false, 102, 1020, false);
            block.setTextAlign(TextAlign::Start);
            block.setMultiline(true);
            block.setSize(180, 80);
            block.setValue("");
            block.layout(scaled);
            for (const auto &viewport : block.children())
                if (viewport->clipChildren())
                    for (const auto &layer : viewport->children())
                        if (layer->zIndex() == 2)
                            assert(!layer->visible());
            std::string longRtl;
            for (int repeat = 0; repeat < 64; ++repeat)
                longRtl += "אב";
            for (const bool clipped : {false, true}) {
                block.setMultiline(!clipped);
                block.setValue(clipped ? longRtl : "אב");
                block.setCaretStyle(Input::CaretShape::Line, Input::CaretBlink::Off);
                block.layout(scaled);
                const auto insertion = block.textInputState();
                const auto document = block.editingState();
                for (const auto shape : {Input::CaretShape::Box, Input::CaretShape::Underline}) {
                    block.setCaretStyle(shape, Input::CaretBlink::Off);
                    block.layout(scaled);
                    const auto shaped = block.textInputState();
                    assert(block.editingStateMatches(document) &&
                           shaped.cursorRectX == insertion.cursorRectX &&
                           shaped.cursorRectWidth == insertion.cursorRectWidth);
                    for (const auto &viewport : block.children())
                        if (viewport->clipChildren())
                            for (const auto &layer : viewport->children())
                                if (layer->zIndex() == 1 && layer->type() == NodeType::Rect) {
                                    float x = 0, y = 0;
                                    Node::absolutePosition(layer.get(), x, y);
                                    assert(layer->visible() && layer->width() > 0 &&
                                           layer->x() >= 0 &&
                                           layer->x() + layer->width() <= viewport->width() + .01F);
                                    if (clipped) {
                                        assert(layer->width() <=
                                               insertion.cursorRectWidth + 1.F / scale);
                                        assert(std::abs(x - insertion.cursorRectX) <= .5F);
                                    } else {
                                        assert(layer->width() > insertion.cursorRectWidth &&
                                               x + layer->width() <= insertion.cursorRectX + .5F);
                                    }
                                }
                }
            }
            focus.setFocus(nullptr);
            focus.setSceneRoot(nullptr);
        }
        // Rich inputs paint and navigate the same decoded native Pango layout; raw IME
        // protocol bytes and history never become markup/display offsets.
        for (const float scale : {1.F, 1.5F, 2.F})
            for (const auto *family : {"sans-serif", "monospace"}) {
                ScaledRenderer scaled(context, scale);
                Input rich;
                rich.setMultiline(true);
                rich.setFontFamily(family);
                rich.setFontSize(20);
                rich.setTextColors(rgbHex(0xffffff), rgbHex(0x225588), rgbHex(0xffffff),
                                   rgbHex(0xeeeeee));
                size_t projectionCalls = 0;
                rich.setDisplayProjector([&](std::string_view raw) {
                    ++projectionCalls;
                    const auto doc =
                        blast::parseIrcFormatting(raw, rgbHex(0xffffff), rgbHex(0x111111));
                    return Input::DisplayProjection{doc.text, blast::ircMarkup(doc),
                                                    blast::ircMarkup(doc, false), doc.rawToDisplay};
                });
                const std::string raw = "\x02"
                                        "Wi\x02 \x03"
                                        "04,02猫\x0f \x1d"
                                        "אב\x1d "
                                        "á 👩‍💻\tZ\nlast";
                rich.setValue(raw);
                rich.setCaretStyle(Input::CaretShape::Box, Input::CaretBlink::Off);
                InputDispatcher focus;
                focus.setSceneRoot(&rich);
                focus.setFocus(rich.inputArea());
                const auto layout = [&] {
                    rich.measure(scaled, LayoutConstraints::exact(360, 140));
                    rich.setSize(360, 140);
                    rich.layout(scaled);
                };
                layout();
                Node *viewport = nullptr, *inverse = nullptr;
                RectNode *caret = nullptr;
                Label *main = nullptr;
                for (const auto &child : rich.children())
                    if (child->clipChildren()) {
                        viewport = child.get();
                        for (const auto &layer : child->children()) {
                            if (auto *label = dynamic_cast<Label *>(layer.get()))
                                main = label;
                            if (layer->type() == NodeType::Rect && layer->zIndex() == 1)
                                caret = static_cast<RectNode *>(layer.get());
                            if (layer->zIndex() == 2)
                                inverse = layer.get();
                        }
                    }
                assert(viewport && main && caret && inverse);
                auto *contrast = dynamic_cast<Label *>(inverse->children().front().get());
                assert(contrast);
                const auto *projection = rich.displayProjection();
                assert(projection && main->text() == projection->markup &&
                       contrast->text() == projection->contrastMarkup &&
                       main->font() == contrast->font() &&
                       !contrast->text().contains("foreground=") &&
                       !contrast->text().contains("background="));
                for (const auto *label : {main, contrast})
                    for (const auto &child : label->children())
                        if (const auto *text = dynamic_cast<TextNode *>(child.get()))
                            assert(text->useMarkup());
                std::vector<size_t> displayOffsets;
                for (size_t offset = 0; offset <= raw.size(); ++offset)
                    if (offset == raw.size() ||
                        (static_cast<unsigned char>(raw[offset]) & 0xc0) != 0x80)
                        displayOffsets.push_back(projection->rawToDisplay[offset]);
                std::vector<TextCursorStop> cells, contrastCells;
                scaled.measureTextCaretStops(main->text(), main->fontSize(), displayOffsets,
                                             main->textWrapWidth(), cells, main->font(), true);
                scaled.measureTextCaretStops(contrast->text(), contrast->fontSize(), displayOffsets,
                                             contrast->textWrapWidth(), contrastCells,
                                             contrast->font(), true);
                assert(cells.size() == displayOffsets.size() &&
                       contrastCells.size() == cells.size());
                const auto metrics = scaled.measureText(main->text(), main->fontSize(),
                                                        main->font(), main->textWrapWidth(), 0,
                                                        TextAlign::Start, TextEllipsize::End, true);
                const auto contrastMetrics = scaled.measureText(
                    contrast->text(), contrast->fontSize(), contrast->font(),
                    contrast->textWrapWidth(), 0, TextAlign::Start, TextEllipsize::End, true);
                assert(near(metrics.width, contrastMetrics.width) &&
                       near(metrics.layoutBaseline, contrastMetrics.layoutBaseline) &&
                       near(metrics.layoutHeight, contrastMetrics.layoutHeight) &&
                       metrics.layoutBaseline > 0 && metrics.layoutHeight > metrics.layoutBaseline);
                size_t index = 0;
                for (size_t offset = 0; offset <= raw.size(); ++offset) {
                    if (offset < raw.size() &&
                        (static_cast<unsigned char>(raw[offset]) & 0xc0) == 0x80)
                        continue;
                    const auto &cell = cells[index], &other = contrastCells[index++];
                    assert(near(cell.x, other.x) && near(cell.y, other.y) &&
                           near(cell.height, other.height) && near(cell.cellX, other.cellX) &&
                           near(cell.cellWidth, other.cellWidth) && cell.cellWidth > 0);
                    auto state = rich.editingState();
                    state.current.cursorPos = state.current.selectionAnchor = offset;
                    rich.restoreEditingState(state);
                    layout();
                    const auto ime = rich.textInputState();
                    assert(ime.surroundingText == raw && ime.cursor == static_cast<int>(offset) &&
                           ime.anchor == static_cast<int>(offset));
                    assert(inverse->visible() && caret->visible() &&
                           near(inverse->x(), caret->x()) && near(inverse->y(), caret->y()) &&
                           near(inverse->width(), caret->width()) &&
                           near(inverse->height(), caret->height()));
                    assert(near(contrast->x() + inverse->x() + contrast->textOriginX(),
                                main->x() + main->textOriginX()) &&
                           near(contrast->y() + inverse->y() + contrast->baselineOffset(),
                                main->y() + main->baselineOffset()));
                    const float originX = main->x() + main->textOriginX() - metrics.alignOffsetX;
                    const float originY = main->y() + main->baselineOffset() -
                                          std::floor(metrics.layoutBaseline * scale) / scale;
                    const float tolerance = 1.01F / scale;
                    assert(std::abs(caret->x() - (originX + cell.cellX)) <= tolerance &&
                           std::abs(caret->y() - (originY + cell.y)) <= tolerance &&
                           std::abs(caret->width() - cell.cellWidth) <= 2 * tolerance &&
                           std::abs(caret->height() - cell.height) <= 2 * tolerance);
                    float caretX = 0, caretY = 0;
                    Node::absolutePosition(viewport, caretX, caretY);
                    assert(std::abs(ime.cursorRectX - (caretX + originX + cell.x)) <= 1.5F &&
                           std::abs(ime.cursorRectY - (caretY + originY + cell.y)) <= 1.5F);
                }
                auto selection = rich.editingState();
                selection.current.selectionAnchor = raw.find("Wi");
                selection.current.cursorPos = raw.size();
                rich.restoreEditingState(selection);
                layout();
                assert(!caret->visible() && !inverse->visible() &&
                       rich.textInputState().cursor == static_cast<int>(raw.size()) &&
                       rich.textInputState().anchor == static_cast<int>(raw.find("Wi")));
                size_t selectionOverlays = 0;
                for (const auto &layer : viewport->children())
                    if (layer->clipChildren() && layer->visible() && layer.get() != inverse)
                        for (const auto &child : layer->children())
                            if (const auto *overlay = dynamic_cast<Label *>(child.get())) {
                                ++selectionOverlays;
                                assert(overlay->text() == contrast->text() &&
                                       overlay->font() == main->font() &&
                                       near(layer->x() + overlay->x() + overlay->textOriginX(),
                                            main->x() + main->textOriginX()) &&
                                       near(layer->y() + overlay->y() + overlay->baselineOffset(),
                                            main->y() + main->baselineOffset()));
                                for (const auto &ink : overlay->children())
                                    if (const auto *text = dynamic_cast<TextNode *>(ink.get()))
                                        assert(text->useMarkup());
                            }
                assert(selectionOverlays >= 2);
                // Preedit protocol state refers to the raw committed document, while the
                // composition caret follows the projected Japanese/emoji bytes.
                auto selected = rich.editingState();
                selected.current.cursorPos = selected.current.selectionAnchor = raw.find("猫");
                rich.restoreEditingState(selected);
                const auto beforeIme = rich.textInputState();
                rich.textInputApplyEdit({.commitText = {},
                                         .preeditText = "日本😀",
                                         .preeditCursorBegin = 10,
                                         .preeditCursorEnd = 10,
                                         .hasPreedit = true});
                layout();
                const auto composing = rich.editingState();
                const auto preeditIme = rich.textInputState();
                assert(composing.preeditBase && composing.preeditBase->value == raw &&
                       composing.preeditStart == selected.current.cursorPos &&
                       composing.preeditLength == 10 && rich.composing());
                assert(preeditIme.surroundingText == raw && preeditIme.cursor == beforeIme.cursor &&
                       preeditIme.anchor == beforeIme.anchor);
                const auto *preeditProjection = rich.displayProjection();
                assert(preeditProjection && preeditProjection->text.contains("日本😀猫"));
                std::vector<TextCursorStop> preeditCell;
                scaled.measureTextCaretStops(
                    preeditProjection->markup, main->fontSize(),
                    {preeditProjection->rawToDisplay[composing.current.cursorPos]},
                    main->textWrapWidth(), preeditCell, main->font(), true);
                assert(preeditCell.size() == 1);
                const auto preeditMetrics = scaled.measureText(
                    main->text(), main->fontSize(), main->font(), main->textWrapWidth(), 0,
                    TextAlign::Start, TextEllipsize::End, true);
                float viewportX = 0, viewportY = 0;
                Node::absolutePosition(viewport, viewportX, viewportY);
                const float preeditY = viewportY + main->y() + main->baselineOffset() -
                                       std::floor(preeditMetrics.layoutBaseline * scale) / scale +
                                       preeditCell[0].y;
                assert(std::abs(preeditIme.cursorRectY - preeditY) <= 1.5F &&
                       std::abs(preeditIme.cursorRectX -
                                (viewportX + main->x() + main->textOriginX() -
                                 preeditMetrics.alignOffsetX + preeditCell[0].x)) <= 1.5F);
                rich.textInputResetPreedit();
                assert(!rich.composing() && rich.value() == raw);
                // Metadata is not a navigation/deletion step; zero-pixel Unicode scalars are.
                const std::string metadata = "a\x03"
                                             "04,02b\x0f"
                                             "c";
                rich.setValue(metadata);
                auto at = rich.editingState();
                at.current.cursorPos = at.current.selectionAnchor = 0;
                rich.restoreEditingState(at);
                layout();
                for (size_t expected = 1; expected <= 3; ++expected) {
                    rich.moveCaretRight();
                    assert(rich.displayProjection()->rawToDisplay[rich.cursorPosition()] ==
                           expected);
                }
                for (size_t expected : {2, 1, 0}) {
                    rich.moveCaretLeft();
                    assert(rich.displayProjection()->rawToDisplay[rich.cursorPosition()] ==
                           expected);
                }
                for (const bool backwards : {false, true}) {
                    rich.setValue(metadata);
                    at = rich.editingState();
                    at.current.cursorPos = at.current.selectionAnchor =
                        metadata.find('b') + (backwards ? 2 : 0);
                    rich.restoreEditingState(at);
                    layout();
                    const auto undoCount = at.history->undo.size();
                    const auto key = backwards ? XKB_KEY_BackSpace : XKB_KEY_Delete;
                    rich.inputArea()->dispatchKey(key, 0, 0, true);
                    rich.inputArea()->dispatchKey(key, 0, 0, false);
                    assert(rich.value() == "a\x03"
                                           "04,02\x0f"
                                           "c" &&
                           rich.displayProjection()->text == "ac" &&
                           rich.editingState().history->undo.size() == undoCount + 1);
                    rich.inputArea()->dispatchKey('z', 0, KeyMod::Ctrl, true);
                    rich.inputArea()->dispatchKey('z', 0, KeyMod::Ctrl, false);
                    assert(rich.value() == metadata);
                }
                rich.setValue("á👩‍💻");
                at = rich.editingState();
                at.current.cursorPos = at.current.selectionAnchor = 0;
                rich.restoreEditingState(at);
                layout();
                for (size_t expected : {1, 3, 7, 10, 14}) {
                    rich.moveCaretRight();
                    assert(rich.cursorPosition() == expected);
                }
                for (size_t expected : {10, 7, 3, 1, 0}) {
                    rich.moveCaretLeft();
                    assert(rich.cursorPosition() == expected);
                }
                // Visual RTL word starts must land after leading metadata, not before its style.
                const std::string boldRtl = "\x02"
                                            "אב\x02";
                rich.setMultiline(false);
                rich.setValue(boldRtl);
                layout();
                const auto rtlDocument =
                    blast::parseIrcFormatting(boldRtl, rgbHex(0xffffff), rgbHex(0x111111));
                const auto &rtlMap = rich.displayProjection()->rawToDisplay;
                assert(rich.displayProjection()->text == "אב" &&
                       rtlMap == rtlDocument.rawToDisplay);
                auto rtlStart = static_cast<size_t>(
                    std::upper_bound(rtlMap.begin(), rtlMap.end(), 0) - rtlMap.begin() - 1);
                // The display map repeats at UTF-8 continuation bytes as well as hidden metadata.
                while (rtlStart > 0 && rtlStart < boldRtl.size() &&
                       (static_cast<unsigned char>(boldRtl[rtlStart]) & 0xc0) == 0x80)
                    --rtlStart;
                const auto rtlEnd = static_cast<size_t>(
                    std::lower_bound(rtlMap.begin(), rtlMap.end(), rtlDocument.text.size()) -
                    rtlMap.begin());
                assert(boldRtl.substr(rtlStart, rtlEnd - rtlStart) == "אב" &&
                       !rtlDocument.styleAt(0).bold && rtlDocument.styleAt(rtlStart).bold &&
                       rtlDocument.styleAt(rtlEnd).bold &&
                       !rtlDocument.styleAt(boldRtl.size()).bold);
                for (int repeat = 0; repeat < 2; ++repeat) {
                    rich.inputArea()->dispatchKey(XKB_KEY_Right, 0, KeyMod::Ctrl, true);
                    rich.inputArea()->dispatchKey(XKB_KEY_Right, 0, KeyMod::Ctrl, false);
                    assert(rich.cursorPosition() == rtlStart &&
                           rich.selectionAnchor() == rtlStart &&
                           rtlDocument.styleAt(rich.cursorPosition()).bold);
                    rich.inputArea()->dispatchKey(XKB_KEY_Left, 0, KeyMod::Ctrl, true);
                    rich.inputArea()->dispatchKey(XKB_KEY_Left, 0, KeyMod::Ctrl, false);
                    assert(rich.cursorPosition() == rtlEnd && rich.selectionAnchor() == rtlEnd &&
                           rtlDocument.styleAt(rich.cursorPosition()).bold);
                }
                rich.setMultiline(true);
                // Home/End follow native rows, not font-run caret tops.
                const auto rowKey = [&](std::uint32_t sym) {
                    focus.keyEvent(sym, 0, 0, true);
                    focus.keyEvent(sym, 0, 0, false);
                    assert(rich.cursorPosition() <= rich.value().size() &&
                           rich.selectionAnchor() == rich.cursorPosition());
                    const auto ime = rich.textInputState();
                    assert(ime.cursor == static_cast<int>(rich.cursorPosition()) &&
                           ime.anchor == ime.cursor);
                };
                const std::string mixedRow = "A\x02猫\x02 😀 \x1dZ\x1d tail";
                for (const auto &text :
                     {mixedRow, mixedRow + "\nsecond", mixedRow + std::string(80, 'W')}) {
                    rich.setValue(text);
                    layout();
                    const auto *projection = rich.displayProjection();
                    std::vector<std::size_t> offsets;
                    for (std::size_t byte = 0; byte <= text.size(); ++byte)
                        if (byte == text.size() ||
                            (static_cast<unsigned char>(text[byte]) & 0xc0) != 0x80)
                            offsets.push_back(byte);
                    std::vector<std::size_t> displayed;
                    for (const auto byte : offsets)
                        displayed.push_back(projection->rawToDisplay[byte]);
                    std::vector<TextCursorStop> rows;
                    scaled.measureTextCaretStops(main->text(), main->fontSize(), displayed,
                                                 main->textWrapWidth(), rows, main->font(), true);
                    assert(rows.size() == offsets.size() && rows.front().lineHeight > 0);
                    if (text == mixedRow)
                        assert(rows.back().lineIndex == 0);
                    else
                        assert(rows.back().lineIndex > 0);
                    rowKey(XKB_KEY_Home);
                    const auto lastRow = rows.back().lineIndex;
                    const auto first = std::find_if(rows.begin(), rows.end(), [&](const auto &row) {
                        return row.lineIndex == lastRow;
                    });
                    assert(rich.cursorPosition() == offsets[first - rows.begin()]);
                    rowKey(XKB_KEY_End);
                    assert(rich.cursorPosition() == text.size());
                    if (lastRow > 0) {
                        rowKey(XKB_KEY_Up);
                        const auto current =
                            std::lower_bound(offsets.begin(), offsets.end(), rich.cursorPosition());
                        assert(current != offsets.end() &&
                               rows[current - offsets.begin()].lineIndex == lastRow - 1);
                        rowKey(XKB_KEY_Home);
                        const auto previous =
                            std::find_if(rows.begin(), rows.end(), [&](const auto &row) {
                                return row.lineIndex == lastRow - 1;
                            });
                        assert(rich.cursorPosition() == offsets[previous - rows.begin()]);
                        rowKey(XKB_KEY_End);
                        const auto end = std::find_if(previous, rows.end(), [&](const auto &row) {
                            return row.lineIndex == lastRow;
                        });
                        const auto boundary = static_cast<std::size_t>(end - rows.begin());
                        const auto previousByte = offsets[boundary - 1];
                        const auto expected =
                            text[previousByte] == '\n' ? previousByte : offsets[boundary];
                        assert(rich.cursorPosition() == expected);
                    }
                }
                const auto committedRows = mixedRow + "\nsecond";
                for (const auto &[sym, expected] : {std::pair{XKB_KEY_Home, mixedRow.size() + 1},
                                                    std::pair{XKB_KEY_End, committedRows.size()}}) {
                    rich.setValue(committedRows);
                    auto base = rich.editingState();
                    base.current.cursorPos = base.current.selectionAnchor = mixedRow.size() + 3;
                    rich.restoreEditingState(base);
                    rich.textInputApplyEdit({.commitText = {},
                                             .preeditText = "日本😀\nwrapped\n",
                                             .preeditCursorBegin = 10,
                                             .preeditCursorEnd = 10,
                                             .hasPreedit = true});
                    layout();
                    const auto composing = rich.editingState();
                    const auto undo = composing.history->undo, redo = composing.history->redo;
                    rowKey(sym);
                    assert(!rich.composing() && rich.value() == committedRows &&
                           rich.cursorPosition() == expected && composing.history->undo == undo &&
                           composing.history->redo == redo);
                }
                {
                    rich.setValue("\x02"
                                  "first\x02\nsecond");
                    auto base = rich.editingState();
                    base.current.cursorPos = base.current.selectionAnchor = 4;
                    rich.restoreEditingState(base);
                    layout();
                    const auto committedFour = rich.textInputState();
                    base.current.cursorPos = base.current.selectionAnchor = 3;
                    rich.restoreEditingState(base);
                    layout();
                    const auto committedThree = rich.textInputState();
                    rich.textInputApplyEdit({.commitText = {},
                                             .preeditText = "日本😀\nwrapped",
                                             .preeditCursorBegin = 3,
                                             .preeditCursorEnd = 3,
                                             .hasPreedit = true});
                    layout();
                    const auto painted = rich.textInputState();
                    const auto composing = rich.editingState();
                    const auto undo = composing.history->undo, redo = composing.history->redo;
                    const auto allocatedX = rich.x(), allocatedY = rich.y();
                    const auto allocatedW = rich.width(), allocatedH = rich.height();
                    const float pressX = painted.cursorRectX;
                    const float pressY = painted.cursorRectY + painted.cursorRectHeight / 2;
                    assert(focus.pointerButton(pressX, pressY, BTN_LEFT, true, 100, 1000, false));
                    const auto cancelled = rich.textInputState();
                    assert(!rich.composing() && rich.cursorPosition() == 3 &&
                           cancelled.cursorRectX == committedThree.cursorRectX &&
                           cancelled.cursorRectY == committedThree.cursorRectY &&
                           rich.x() == allocatedX && rich.y() == allocatedY &&
                           rich.width() == allocatedW && rich.height() == allocatedH);
                    focus.pointerMotion(
                        committedFour.cursorRectX,
                        committedFour.cursorRectY + committedFour.cursorRectHeight / 2, 101);
                    assert(rich.cursorPosition() == 4 && rich.selectionAnchor() == 3 &&
                           composing.history->undo == undo && composing.history->redo == redo);
                    focus.pointerButton(committedFour.cursorRectX,
                                        committedFour.cursorRectY +
                                            committedFour.cursorRectHeight / 2,
                                        BTN_LEFT, false, 102, 1020, false);
                }
                {
                    rich.setValue("\x02"
                                  "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda"
                                  "\x02");
                    layout();
                    const auto &display = rich.displayProjection()->text;
                    std::vector<std::size_t> offsets;
                    for (std::size_t byte = 0; byte <= display.size(); ++byte)
                        offsets.push_back(byte);
                    std::vector<TextCursorStop> native;
                    scaled.measureTextCaretStops(main->text(), main->fontSize(), offsets,
                                                 main->textWrapWidth(), native, main->font(), true);
                    std::size_t space = 0;
                    while (space + 1 < native.size() &&
                           !(display[space] == ' ' &&
                             (native[space + 1].lineIndex != native[space].lineIndex ||
                              native[space + 1].x == native[space].x)))
                        ++space;
                    assert(space > 0 && space < display.size() && native[space].cellWidth > 0 &&
                           native[space].cellIsVirtual && display[space - 1] != ' ');
                    const auto paintedSelections = [&] {
                        std::size_t count = 0;
                        for (const auto &layer : viewport->children())
                            if (layer->type() == NodeType::Rect &&
                                static_cast<const RectNode *>(layer.get())->style().fill ==
                                    rgbHex(0x225588) &&
                                layer->visible() && layer->width() > 0 && layer->height() > 0)
                                ++count;
                        return count;
                    };
                    auto selection = rich.editingState();
                    // The leading bold token is one raw byte, with no display cell.
                    selection.current.cursorPos = selection.current.selectionAnchor = space + 1;
                    rich.restoreEditingState(selection);
                    layout();
                    assert(caret->visible() && inverse->visible() && caret->width() > 0);
                    selection.current.cursorPos = space + 2;
                    rich.restoreEditingState(selection);
                    layout();
                    assert(paintedSelections() == 0);
                    selection.current.selectionAnchor = space;
                    selection.current.cursorPos = space + 1;
                    rich.restoreEditingState(selection);
                    layout();
                    assert(paintedSelections() > 0);
                    for (const auto &text : {std::string{"\x02"
                                                         "a\nb"
                                                         "\x02"},
                                             std::string{"\x02"
                                                         "a ́b"
                                                         "\x02"}}) {
                        rich.setValue(text);
                        auto selected = rich.editingState();
                        selected.current.selectionAnchor = 2;
                        selected.current.cursorPos =
                            3; // Hard newline or the combining cluster's space.
                        rich.restoreEditingState(selected);
                        layout();
                        assert(paintedSelections() > 0);
                    }
                }
                const std::string coloredWord = "\x03"
                                                "04,02hello\x0f";
                rich.setValue(coloredWord);
                layout();
                const auto wordDocument =
                    blast::parseIrcFormatting(coloredWord, rgbHex(0xffffff), rgbHex(0x111111));
                const auto &wordMap = rich.displayProjection()->rawToDisplay;
                assert(rich.displayProjection()->text == "hello" &&
                       wordMap == wordDocument.rawToDisplay);
                // Start after the color token, end before the reset: both retain the word's style.
                const auto wordStart = static_cast<size_t>(
                    std::upper_bound(wordMap.begin(), wordMap.end(), 0) - wordMap.begin() - 1);
                const auto wordEnd = static_cast<size_t>(
                    std::lower_bound(wordMap.begin(), wordMap.end(), wordDocument.text.size()) -
                    wordMap.begin());
                assert(coloredWord.substr(wordStart, wordEnd - wordStart) == "hello" &&
                       wordEnd < coloredWord.size() && coloredWord[wordEnd] == '\x0f' &&
                       wordDocument.styleAt(wordStart) == wordDocument.styleAt(wordEnd) &&
                       wordDocument.styleAt(wordEnd).foreground &&
                       wordDocument.styleAt(wordEnd).background &&
                       !wordDocument.styleAt(coloredWord.size()).foreground &&
                       !wordDocument.styleAt(coloredWord.size()).background);
                assert(rich.projectedWordBoundary(coloredWord.size(), false) == wordStart &&
                       rich.projectedWordBoundary(wordStart, true) == wordEnd);
                rich.inputArea()->dispatchKey(XKB_KEY_Left, 0, KeyMod::Ctrl, true);
                rich.inputArea()->dispatchKey(XKB_KEY_Left, 0, KeyMod::Ctrl, false);
                assert(rich.cursorPosition() == wordStart && rich.selectionAnchor() == wordStart);
                rich.inputArea()->dispatchKey(XKB_KEY_Right, 0, KeyMod::Ctrl, true);
                rich.inputArea()->dispatchKey(XKB_KEY_Right, 0, KeyMod::Ctrl, false);
                assert(rich.cursorPosition() == wordEnd && rich.selectionAnchor() == wordEnd);
                // Repeating Ctrl+Right must not introduce an invisible step over the reset.
                rich.inputArea()->dispatchKey(XKB_KEY_Right, 0, KeyMod::Ctrl, true);
                rich.inputArea()->dispatchKey(XKB_KEY_Right, 0, KeyMod::Ctrl, false);
                assert(rich.cursorPosition() == wordEnd && rich.selectionAnchor() == wordEnd);
                std::vector<TextCursorStop> wordCell;
                scaled.measureTextCaretStops(main->text(), main->fontSize(), {0},
                                             main->textWrapWidth(), wordCell, main->font(), true);
                assert(wordCell.size() == 1);
                const auto wordMetrics = scaled.measureText(
                    main->text(), main->fontSize(), main->font(), main->textWrapWidth(), 0,
                    TextAlign::Start, TextEllipsize::End, true);
                Node::absolutePosition(viewport, viewportX, viewportY);
                const float wordX = viewportX + main->x() + main->textOriginX() -
                                    wordMetrics.alignOffsetX + wordCell[0].cellX +
                                    wordCell[0].cellWidth / 2;
                const float wordY = viewportY + main->y() + main->baselineOffset() -
                                    std::floor(wordMetrics.layoutBaseline * scale) / scale +
                                    wordCell[0].y + wordCell[0].height / 2;
                assert(focus.inputAreaAt(wordX, wordY) == rich.inputArea());
                std::uint32_t serial = 10;
                for (int click = 0; click < 2; ++click)
                    for (const bool pressed : {true, false}) {
                        ++serial;
                        assert(focus.pointerButton(wordX, wordY, BTN_LEFT, pressed, serial,
                                                   1000 + serial * 10, false));
                    }
                assert(std::min(rich.cursorPosition(), rich.selectionAnchor()) == wordStart &&
                       std::max(rich.cursorPosition(), rich.selectionAnchor()) == wordEnd);
                // An empty insertion is a real selected deletion, and must pass validation.
                const auto rejected = rich.editingState();
                const auto rejectedUndo = rejected.history->undo,
                           rejectedRedo = rejected.history->redo;
                size_t validatorCalls = 0;
                rich.setEditValidator(
                    [&](std::string_view before, std::string_view after, bool preedit) {
                        ++validatorCalls;
                        assert(!preedit && before == coloredWord &&
                               after == "\x03"
                                        "04,02\x0f");
                        return false;
                    });
                assert(!rich.insertText("") && validatorCalls == 1 &&
                       rich.editingStateMatches(rejected) &&
                       rejected.history->undo == rejectedUndo &&
                       rejected.history->redo == rejectedRedo);
                rich.setEditValidator({});
                size_t committedChanges = 0;
                rich.setOnChange([&](const std::string &) { ++committedChanges; });
                rich.setValue("\x02"
                              "a\x02");
                auto base = rich.editingState();
                base.current.cursorPos = base.current.selectionAnchor = 1;
                rich.restoreEditingState(base);
                std::string tallPreedit;
                for (int line = 0; line < 16; ++line)
                    tallPreedit += "日本😀\n";
                const auto tail = static_cast<int>(tallPreedit.size());
                rich.textInputApplyEdit({.commitText = {},
                                         .preeditText = tallPreedit,
                                         .preeditCursorBegin = tail,
                                         .preeditCursorEnd = tail,
                                         .hasPreedit = true});
                layout();
                const auto tall = rich.editingState();
                const auto tallUndo = tall.history->undo, tallRedo = tall.history->redo;
                const auto parses = projectionCalls;
                assert(tall.preeditBase && tall.scrollY > 0 && committedChanges == 0);
                rich.textInputApplyEdit({.commitText = {},
                                         .preeditText = tallPreedit,
                                         .preeditCursorBegin = 0,
                                         .preeditCursorEnd = 3,
                                         .hasPreedit = true});
                assert(rich.editingState().scrollY == 0);
                layout();
                auto movedPreedit = rich.editingState();
                assert(movedPreedit.current.value == tall.current.value &&
                       movedPreedit.current.cursorPos == 1 &&
                       movedPreedit.current.selectionAnchor == 4 &&
                       movedPreedit.preeditBase == tall.preeditBase &&
                       movedPreedit.history == tall.history &&
                       movedPreedit.history->undo == tallUndo &&
                       movedPreedit.history->redo == tallRedo && projectionCalls == parses &&
                       committedChanges == 0 && !caret->visible());
                bool selectedPreedit = false;
                for (const auto &layer : viewport->children())
                    selectedPreedit |= layer.get() != inverse && layer->clipChildren() &&
                                       layer->visible() && !layer->children().empty();
                assert(selectedPreedit);
                rich.textInputApplyEdit({.commitText = {},
                                         .preeditText = tallPreedit,
                                         .preeditCursorBegin = -1,
                                         .preeditCursorEnd = -1,
                                         .hasPreedit = true});
                layout();
                assert(rich.editingState().preeditCaretHidden && !caret->visible() &&
                       !inverse->visible() && projectionCalls == parses && committedChanges == 0);
                rich.textInputApplyEdit({.commitText = {},
                                         .preeditText = tallPreedit,
                                         .preeditCursorBegin = 0,
                                         .preeditCursorEnd = 0,
                                         .hasPreedit = true});
                layout();
                movedPreedit = rich.editingState();
                assert(!movedPreedit.preeditCaretHidden && movedPreedit.scrollY == 0 &&
                       caret->visible() && inverse->visible() && projectionCalls == parses &&
                       movedPreedit.preeditBase == tall.preeditBase &&
                       movedPreedit.history->undo == tallUndo &&
                       movedPreedit.history->redo == tallRedo &&
                       rich.textInputState().surroundingText == base.current.value &&
                       committedChanges == 0);
                rich.textInputResetPreedit();
                // Cancel the displayed preedit before computing a decoded word range.
                for (const bool deleting : {false, true}) {
                    rich.setValue("a b");
                    auto committed = rich.editingState();
                    committed.current.cursorPos = committed.current.selectionAnchor = 1;
                    rich.restoreEditingState(committed);
                    rich.textInputApplyEdit({.commitText = {},
                                             .preeditText = "z",
                                             .preeditCursorBegin = 1,
                                             .preeditCursorEnd = 1,
                                             .hasPreedit = true});
                    layout();
                    assert(rich.value() == "az b" && rich.composing());
                    const auto beforeCancelParses = projectionCalls;
                    const auto key = deleting ? XKB_KEY_Delete : XKB_KEY_Left;
                    const auto modifiers = deleting ? KeyMod::Ctrl : 0;
                    rich.inputArea()->dispatchKey(key, 0, modifiers, true);
                    rich.inputArea()->dispatchKey(key, 0, modifiers, false);
                    layout();
                    assert(!rich.composing() && rich.value() == (deleting ? "a" : "a b") &&
                           rich.cursorPosition() == (deleting ? 1 : 0) &&
                           projectionCalls == beforeCancelParses + (deleting ? 2 : 1));
                    if (deleting) {
                        rich.inputArea()->dispatchKey('z', 0, KeyMod::Ctrl, true);
                        rich.inputArea()->dispatchKey('z', 0, KeyMod::Ctrl, false);
                        assert(rich.value() == "a b" && !rich.composing());
                    }
                }
                rich.setMultiline(false);
                rich.setValue("אב");
                layout();
                rich.textInputApplyEdit({.commitText = {},
                                         .preeditText = "z",
                                         .preeditCursorBegin = 1,
                                         .preeditCursorEnd = 1,
                                         .hasPreedit = true});
                layout();
                rich.inputArea()->dispatchKey(XKB_KEY_Right, 0, 0, true);
                rich.inputArea()->dispatchKey(XKB_KEY_Right, 0, 0, false);
                assert(!rich.composing() && rich.value() == "אב" && rich.cursorPosition() == 2 &&
                       rich.selectionAnchor() == 2);
                layout(); // Right from the RTL end slot uses committed shaping, not raw +1.
                assert(rich.cursorPosition() == 2);
                for (const bool hidden : {false, true}) {
                    rich.setValue("a");
                    rich.textInputApplyEdit({.commitText = {},
                                             .preeditText = "猫猫",
                                             .preeditCursorBegin = hidden ? -1 : 0,
                                             .preeditCursorEnd = hidden ? -1 : 3,
                                             .hasPreedit = true});
                    layout();
                    const auto held = rich.editingState();
                    const auto heldUndo = held.history->undo, heldRedo = held.history->redo;
                    size_t rejectedKeys = 0;
                    rich.setEditValidator([&](std::string_view, std::string_view, bool) {
                        ++rejectedKeys;
                        return false;
                    });
                    rich.inputArea()->dispatchKey('q', 'q', KeyMod::Alt, true);
                    rich.inputArea()->dispatchKey('q', 'q', KeyMod::Alt, false);
                    assert(rejectedKeys == 1 && rich.editingStateMatches(held) &&
                           held.history->undo == heldUndo && held.history->redo == heldRedo &&
                           rich.composing() && rich.editingState().preeditCaretHidden == hidden);
                    rich.setEditValidator({});
                    rich.textInputResetPreedit();
                    assert(rich.value() == "a" && !rich.composing());
                }
                focus.setFocus(nullptr);
                focus.setSceneRoot(nullptr);
            }
        MotionService::instance().setEnabled(initialMotion);
        Input input;
        input.setMultiline(true);
        input.setValue(
            "Variable width Wiii 猫 👩‍💻 words wrap across several lines without "
            "another text engine.");
        auto constraints = LayoutConstraints::unconstrained();
        constraints.setExactWidth(480);
        input.measure(renderer, constraints);
        input.layout(renderer);
        const float wide = input.measuredMultilineHeight();
        const auto document = input.editingState();
        const auto ime = input.textInputState();
        constraints.setExactWidth(140);
        input.measure(renderer, constraints);
        const float narrow = input.measuredMultilineHeight();
        assert(narrow > wide && input.editingStateMatches(document));
        const auto afterMeasure = input.textInputState();
        assert(afterMeasure.cursor == ime.cursor && afterMeasure.anchor == ime.anchor);
        assert(afterMeasure.cursorRectX == ime.cursorRectX &&
               afterMeasure.cursorRectY == ime.cursorRectY);
        assert(afterMeasure.cursorRectWidth == ime.cursorRectWidth &&
               afterMeasure.cursorRectHeight == ime.cursorRectHeight);
        input.setFontSize(24);
        input.measure(renderer, constraints);
        assert(input.measuredMultilineHeight() > narrow && input.editingStateMatches(document));
        // Keep the final ASCII word on one visible row so no move rebases the scroll.
        input.setFontFamily("monospace");
        constraints.setExactWidth(480);
        input.measure(renderer, constraints);
        input.setSize(480, input.measuredMultilineHeight());
        InputDispatcher dispatcher;
        dispatcher.setSceneRoot(&input);
        dispatcher.setFocus(input.inputArea());
        const bool motion = MotionService::instance().enabled();
        MotionService::instance().setEnabled(true);
        using Shape = Input::CaretShape;
        using Blink = Input::CaretBlink;
        input.setCaretStyle(Shape::Box, Blink::Off, true);
        input.layout(renderer);

        const Node *viewport = nullptr;
        const Node *trail = nullptr;
        const Node *caret = nullptr;
        for (const auto &child : input.children())
            if (child->clipChildren()) {
                viewport = child.get();
                for (const auto &layer : child->children()) {
                    if (layer->type() == NodeType::CustomDraw) {
                        assert(!trail);
                        trail = layer.get();
                    }
                    if (layer->type() == NodeType::Rect && layer->zIndex() == 1)
                        caret = layer.get();
                }
            }
        assert(viewport && caret && trail && !trail->hitTestVisible() && !trail->visible());
        const auto start = input.editingState();
        const auto placeAtStart = [&] {
            input.restoreEditingState(start);
            input.layout(renderer);
        };
        const auto moveLeft = [&] {
            for (int i = 0; i < 4; ++i)
                input.moveCaretLeft();
        };
        const auto beginTrail = [&] {
            placeAtStart();
            moveLeft();
            assert(!trail->visible());
            tickCursorTimers(2ms);
            assert(trail->visible() && caret->visible());
        };
        const auto beforeMove = input.textInputState();
        beginTrail();
        const auto moved = input.textInputState();
        const auto movedState = input.editingState();
        assert(moved.cursor < beforeMove.cursor &&
               moved.cursorRectWidth == beforeMove.cursorRectWidth);
        assert(moved.cursorRectX != beforeMove.cursorRectX ||
               moved.cursorRectY != beforeMove.cursorRectY);
        float x = 0, y = 0;
        Node::mapToScene(viewport, caret->x() + caret->width() / 4,
                         caret->y() + caret->height() / 2, x, y);
        assert(Node::hitTest(&input, x, y) == input.inputArea());
        tickCursorTimers(425ms);
        assert(!trail->visible() && caret->visible());
        assert(input.editingStateMatches(movedState) && sameImeRect(input.textInputState(), moved));
        tickCursorTimers(15ms);
        assert(!trail->visible()); // Stationary caret never restarts the trail.

        placeAtStart();
        input.restoreEditingState(movedState, Input::RestoreMode::Command);
        input.layout(renderer);
        tickCursorTimers(2ms);
        assert(trail->visible());
        auto selected = movedState;
        --selected.current.selectionAnchor;
        input.restoreEditingState(selected, Input::RestoreMode::Command);
        assert(!trail->visible() && !caret->visible());

        placeAtStart();
        assert(dispatcher.pointerButton(x, y, BTN_LEFT, true, 1, 1000, false));
        assert(dispatcher.pointerButton(x, y, BTN_LEFT, false, 2, 1010, false));
        assert(input.cursorPosition() < start.current.cursorPos &&
               input.cursorPosition() == input.selectionAnchor());
        tickCursorTimers(2ms);
        assert(trail->visible() && caret->visible());

        const TextInputEdit hiddenCaret{.commitText = {},
                                        .preeditText = "猫",
                                        .preeditCursorBegin = -1,
                                        .preeditCursorEnd = -1,
                                        .hasPreedit = true};
        beginTrail();
        input.textInputApplyEdit(hiddenCaret);
        assert(!trail->visible() && !caret->visible());
        input.layout(renderer);
        const auto hiddenState = input.editingState();
        assert(hiddenState.history == start.history && hiddenState.preeditCaretHidden);
        input.setWindowActive(false);
        input.layout(renderer);
        assert(input.editingStateMatches(hiddenState) &&
               dispatcher.focusedArea() == input.inputArea());
        input.setWindowActive(true);
        assert(input.editingStateMatches(hiddenState));

        beginTrail();
        input.restoreEditingState(hiddenState, Input::RestoreMode::Sync);
        assert(!trail->visible() && !caret->visible()); // Same history never overrides IME hiding.
        beginTrail();
        input.restoreEditingState(movedState); // Full restore must clear even the same history.
        tickCursorTimers(15ms);
        assert(!trail->visible());

        beginTrail();
        input.setSize(input.width() + 1, input.height());
        input.layout(renderer);
        tickCursorTimers(15ms);
        assert(!trail->visible());
        input.setSize(input.width() - 1, input.height());
        input.layout(renderer);

        beginTrail();
        dispatcher.setFocus(nullptr);
        assert(!trail->visible() && !caret->visible());
        dispatcher.setFocus(input.inputArea());
        beginTrail();
        MotionService::instance().setEnabled(false);
        tickCursorTimers(15ms);
        assert(!trail->visible() && caret->visible());
        placeAtStart();
        moveLeft();
        tickCursorTimers(2ms);
        assert(!trail->visible());

        MotionService::instance().setEnabled(true);
        const auto boxIme = input.textInputState();
        const float boxHeight = caret->height();
        input.setCaretStyle(Shape::Underline, Blink::Off, true);
        input.layout(renderer);
        assert(caret->height() < boxHeight && sameImeRect(input.textInputState(), boxIme));
        beginTrail();
        input.setCaretStyle(Shape::Underline, Blink::Off);
        assert(!trail->visible() && caret->visible());
        input.resetCaretEffects();
        assert(input.value() == document.current.value &&
               input.editingState().history == document.history);
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
        MotionService::instance().setEnabled(motion);
    }
}
} // namespace

int main(int argc, char **argv) {
    setApplicationIdentity({.name = "blastirc", .envPrefix = "BLASTIRC"});
    trailGestureCheck();
    // Verify production snap/clip geometry without a Wayland surface.
    for (float scale : {1.F, 1.25F, 1.5F, 2.F}) {
        const LayoutRect viewport{10.2F, 20.3F, 100.1F, 40.2F};
        const auto rect = input_caret::clippedPixels({-20, 0, 200, 200}, viewport, scale);
        assert(rect.x >= viewport.x && rect.y >= viewport.y);
        assert(rect.x + rect.width <= viewport.x + viewport.width);
        assert(rect.y + rect.height <= viewport.y + viewport.height);
        for (float edge : {rect.x, rect.y, rect.x + rect.width, rect.y + rect.height})
            assert(near(edge * scale, std::round(edge * scale)));
        const auto outside = input_caret::clippedPixels({500, 500, 2, 20}, viewport, scale);
        assert(outside.width == 0 && outside.height == 0);
    }

    // Exercise real Pango geometry without a Wayland surface or a GL/mock backend.
    CairoTextRenderer text;
    text.initialize(nullptr, nullptr);
    const TextFont font{.family = "sans-serif", .features = {}};
    {
        // Reuse caller storage, then revisit the old keys while that storage still differs.
        const std::string narrow(64, 'i');
        std::string value = narrow;
        TextFont selected = font;
        const float initial = text.measure(1.F, value, 40, selected).width;
        const auto initialFont = text.measureFont(1.F, 40, selected);
        assert(initial > 0 &&
               near(initialFont.capHeight, -text.measure(1.F, "H", 40, font).inkTop));

        std::ranges::fill(value, 'W');
        const float wider = text.measure(1.F, value, 40, selected).width;
        assert(wider > initial && near(text.measure(1.F, narrow, 40, selected).width, initial));

        selected.family = "monospace";
        const float mono = text.measure(1.F, value, 40, selected).width;
        const auto monoFont = text.measureFont(1.F, 40, selected);
        assert(mono > 0 && near(text.measure(1.F, narrow, 40, selected).width, mono));
        assert(near(monoFont.capHeight, -text.measure(1.F, "H", 40, selected).inkTop));
        assert(near(text.measure(1.F, value, 40, font).width, wider));
        const auto revisitedFont = text.measureFont(1.F, 40, font);
        assert(near(revisitedFont.top, initialFont.top) &&
               near(revisitedFont.bottom, initialFont.bottom) &&
               near(revisitedFont.capHeight, initialFont.capHeight));
    }
    std::vector<TextCursorStop> cells;
    for (float scale : {1.F, 2.F}) {
        text.measureCursorStopsWrapped(scale, "Wi", 16, {0, 1, 2}, 0, cells, font, true);
        assert(cells.size() == 3 && cells[0].cellWidth > cells[1].cellWidth);
        const float space = text.measure(scale, " ", 16, font).width;
        assert(space > 0 && near(cells.back().cellWidth, space));
        text.measureCursorStopsWrapped(scale,
                                       "a\xcc\x81"
                                       "b",
                                       16, {0, 1, 3, 4}, 0, cells, font, true);
        assert(near(cells[0].cellX, cells[1].cellX));
        assert(near(cells[0].cellWidth, cells[1].cellWidth) && cells[0].cellWidth > 0);
        text.measureCursorStopsWrapped(scale, "👩‍💻x", 16, {0, 4, 7, 11, 12}, 0, cells, font,
                                       true);
        assert(cells.size() == 5 && cells[0].cellWidth > 0);
        for (int i : {1, 2}) {
            assert(near(cells[0].cellX, cells[i].cellX));
            assert(near(cells[0].cellWidth, cells[i].cellWidth));
        }
        text.measureCursorStopsWrapped(scale, "猫\nאב", 16, {0, 3, 4, 6, 8}, 40, cells, font, true);
        assert(cells.size() == 5 && cells[0].cellWidth > 0 && cells[2].y > cells[0].y);
        assert(near(cells[1].cellWidth, space)); // Newline, not a cross-line caret subtraction.
        assert(cells[2].cellWidth > 0 && cells[3].cellWidth > 0 && cells[4].cellWidth > 0);
        for (const auto rtl : {"אב", "אב abc"}) {
            const std::string value(rtl);
            text.measureCursorStopsWrapped(scale, value, 16, {value.size()}, 100, cells, font,
                                           true);
            assert(cells.size() == 1 && near(cells[0].cellWidth, space));
            assert(near(cells[0].cellX + cells[0].cellWidth, cells[0].x));
        }
        text.measureCursorStopsWrapped(scale, "אב\n", 16, {2, 4}, 100, cells, font, true);
        assert(cells.size() == 2 && near(cells[1].cellX + cells[1].cellWidth, cells[1].x) &&
               cells[1].cellX + cells[1].cellWidth <= cells[0].cellX + .02F);
        const std::string ltrWithRtlEnd = "abc אב";
        text.measureCursorStopsWrapped(scale, ltrWithRtlEnd, 16, {ltrWithRtlEnd.size()}, 100, cells,
                                       font, true);
        assert(cells.size() == 1 && near(cells[0].cellX, cells[0].x));
        text.measureCursorStopsWrapped(scale, "", 16, {0}, 40, cells, font, true);
        assert(cells.size() == 1 && cells[0].height > 0 && near(cells[0].cellWidth, space));
        const auto rich = blast::parseIrcFormatting("\x02"
                                                    "Wi\x02"
                                                    "猫\n\x1d"
                                                    "אב\x1d"
                                                    "á👩‍💻\tZ",
                                                    rgbHex(0xffffff), rgbHex(0x111111));
        const auto markup = blast::ircMarkup(rich);
        const auto combining = rich.text.find("á"), zwj = rich.text.find("👩‍💻");
        const auto spaces = rich.text.find("    ");
        const std::vector<size_t> offsets{0,
                                          1,
                                          2,
                                          5,
                                          6,
                                          8,
                                          10,
                                          combining,
                                          combining + 1,
                                          combining + 3,
                                          zwj + 4,
                                          zwj + 7,
                                          zwj + 11,
                                          spaces + 1,
                                          spaces + 2,
                                          spaces + 3,
                                          spaces + 4,
                                          rich.text.size()};
        text.measureCursorStopsWrapped(scale, markup, 16, offsets, 140, cells, font, true, true);
        assert(cells.size() == offsets.size() && cells[0].cellWidth > cells[1].cellWidth &&
               cells[2].cellWidth > 0 && near(cells[3].cellWidth, space) &&
               cells[4].y > cells[0].y && cells[4].cellWidth > 0 && cells[5].cellWidth > 0);
        assert(near(cells[7].cellX, cells[8].cellX) &&
               near(cells[7].cellWidth, cells[8].cellWidth));
        for (size_t index : {10, 11}) {
            assert(near(cells[9].cellX, cells[index].cellX) &&
                   near(cells[9].cellWidth, cells[index].cellWidth));
        }
        for (size_t index : {12, 13, 14, 15})
            assert(near(cells[index].cellWidth, space));
        const auto metrics = text.measure(scale, markup, 16, font, 140, 0, TextAlign::Start,
                                          TextEllipsize::End, true);
        // Reference the native layout box, not the final cursor's run box:
        // fallback fonts can give different runs different vertical extents.
        // Like CairoTextRenderer, this map uses process-global Fontconfig fonts.
        auto *fontMap = pango_cairo_font_map_new();
        auto *context = pango_font_map_create_context(fontMap);
        pango_context_set_base_dir(context, PANGO_DIRECTION_LTR);
        auto *fontOptions = cairo_font_options_create();
        cairo_font_options_set_antialias(fontOptions, CAIRO_ANTIALIAS_GRAY);
        pango_cairo_context_set_font_options(context, fontOptions);
        cairo_font_options_destroy(fontOptions);
        auto *layout = pango_layout_new(context);
        auto *description = pango_font_description_new();
        pango_font_description_set_family(description, font.family.c_str());
        pango_font_description_set_weight(description, static_cast<PangoWeight>(font.weight));
        pango_font_description_set_absolute_size(description, 16 * scale * PANGO_SCALE);
        pango_layout_set_font_description(layout, description);
        pango_font_description_free(description);
        pango_layout_set_markup(layout, markup.data(), static_cast<int>(markup.size()));
        auto *attributes = pango_attr_list_copy(pango_layout_get_attributes(layout));
        auto *hyphens = pango_attr_insert_hyphens_new(FALSE);
        hyphens->start_index = 0;
        hyphens->end_index = PANGO_ATTR_INDEX_TO_TEXT_END;
        pango_attr_list_insert(attributes, hyphens);
        pango_layout_set_attributes(layout, attributes);
        pango_attr_list_unref(attributes);
        pango_layout_set_width(layout, static_cast<int>(140 * scale * PANGO_SCALE));
        pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_height(layout, -500); // Native maxLines=0 safety budget.
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        pango_layout_set_alignment(layout, PANGO_ALIGN_LEFT);
        PangoRectangle logical{};
        pango_layout_get_extents(layout, nullptr, &logical);
        const float unit = 1.F / PANGO_SCALE / scale;
        assert(metrics.layoutBaseline > 0 && metrics.layoutHeight > metrics.layoutBaseline &&
               near(metrics.layoutBaseline, pango_layout_get_baseline(layout) * unit) &&
               near(metrics.layoutHeight, logical.height * unit) &&
               metrics.lineCount == pango_layout_get_line_count(layout));
        for (size_t index = 0; index < cells.size(); ++index) {
            const auto &cell = cells[index];
            assert(cell.y >= logical.y * unit && cell.height > 0 &&
                   cell.y + cell.height <= (logical.y + logical.height) * unit);
            PangoRectangle cursor{};
            pango_layout_get_cursor_pos(layout, static_cast<int>(offsets[index]), &cursor, nullptr);
            assert(near(cell.x, cursor.x * unit) && near(cell.y, cursor.y * unit) &&
                   near(cell.height, cursor.height * unit));
        }
        g_object_unref(layout);
        g_object_unref(context);
        g_object_unref(fontMap);
    }

    // Caret appearance cannot alter real native editing/IME state.
    Input input;
    input.setMultiline(true);
    input.setValue("a猫z");
    input.clearSelection();
    const auto saved = input.editingState();
    const auto ime = input.textInputState();
    RectNode *caret = nullptr;
    for (const auto &child : input.children())
        for (const auto &layer : child->children())
            if (layer->type() == NodeType::Rect && layer->zIndex() == 1)
                caret = static_cast<RectNode *>(layer.get());
    assert(caret);
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&input);
    dispatcher.setFocus(input.inputArea());
    input.setCaretStyle(Input::CaretShape::Box, Input::CaretBlink::Off, true);
    assert(input.editingStateMatches(saved));
    auto after = input.textInputState();
    assert(after.cursorRectX == ime.cursorRectX && after.cursorRectY == ime.cursorRectY);
    assert(after.cursorRectWidth == ime.cursorRectWidth &&
           after.cursorRectHeight == ime.cursorRectHeight);
    const bool motion = MotionService::instance().enabled();
    MotionService::instance().setEnabled(false);
    input.setCaretStyle(Input::CaretShape::Box, Input::CaretBlink::Off);
    assert(caret->visible());
    input.resetCaretEffects();
    assert(input.editingStateMatches(saved) && caret->visible());
    input.setWindowActive(false);
    assert(!caret->visible() && dispatcher.focusedArea() == input.inputArea());
    assert(input.editingStateMatches(saved));
    const auto inactiveIme = input.textInputState();
    assert(inactiveIme.cursorRectX == ime.cursorRectX &&
           inactiveIme.cursorRectY == ime.cursorRectY &&
           inactiveIme.cursorRectWidth == ime.cursorRectWidth &&
           inactiveIme.cursorRectHeight == ime.cursorRectHeight);
    input.setWindowActive(true);
    assert(caret->visible() && dispatcher.focusedArea() == input.inputArea());
    assert(input.editingStateMatches(saved));
    input.selectAll();
    assert(!caret->visible());
    input.restoreEditingState(saved);
    assert(caret->visible());
    dispatcher.setFocus(nullptr);
    assert(!caret->visible());
    dispatcher.setSceneRoot(nullptr);
    // Shared text/preedit/history are authoritative, but same-document peers retain their scroll.
    auto local = input.editingState();
    local.scrollX = 7;
    local.scrollY = 11;
    input.restoreEditingState(local);
    const TextInputEdit hidden{.commitText = {},
                               .preeditText = "猫",
                               .preeditCursorBegin = -1,
                               .preeditCursorEnd = -1,
                               .hasPreedit = true};
    input.textInputApplyEdit(hidden);
    auto remote = input.editingState();
    remote.scrollX = 20;
    remote.scrollY = 30;
    remote.history = std::make_shared<Input::EditHistory>();
    const auto composingIme = input.textInputState();
    input.restoreEditingState(remote, Input::RestoreMode::Sync);
    const auto retained = input.editingState();
    assert(retained.scrollX == local.scrollX && retained.scrollY == local.scrollY);
    assert(retained.current == remote.current && retained.history == remote.history);
    assert(retained.preeditBase == remote.preeditBase && retained.preeditCaretHidden &&
           input.composing());
    assert(input.textInputState().cursor == composingIme.cursor &&
           input.textInputState().anchor == composingIme.anchor);
    input.restoreEditingState(remote);
    assert(input.editingStateMatches(
        remote)); // Explicit identity changes restore the complete viewport.
    MotionService::instance().setEnabled(motion);
    if (argc > 1) {
        assert(argc == 2);
        const std::string_view mode(argv[1]);
        assert(mode == "--native" || mode == "--native-caret");
        nativeCheck(mode == "--native-caret");
    }
}
