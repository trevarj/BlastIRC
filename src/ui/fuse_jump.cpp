#include "fuse_jump.hpp"
#include "../render/fuse_jump.hpp"
#include "../theme/theme.hpp"
#include "foundry_avatar.hpp"
#include "game_skin.hpp"
#include "message_selection.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <glib.h>
#include <ranges>
#include <render/scene/rect_node.h>
#include <render/scene/text_node.h>
#include <ui/controls/image.h>
#include <ui/controls/label.h>

namespace blast {
namespace {
constexpr float captionHeight = 24;
constexpr auto jumpSkin = GameSkin::FuseJump;
constexpr auto tileMix = 0x9e3779b97f4a7c15ULL;

std::vector<games::JumpSource> sources(std::span<const FurnaceJumpTile> tiles) {
    std::vector<games::JumpSource> result;
    result.reserve(tiles.size());
    for (const auto &tile : tiles)
        result.push_back({tile.id, tile.width});
    return result;
}

std::uint64_t stripId(std::uint64_t message, std::size_t offset) {
    return std::max<std::uint64_t>(1, message + (offset + 1) * tileMix);
}

void pickWord(FurnaceSnapshot &stage, std::uint64_t message, std::string_view plain) {
    if (!stage.jumpWord.empty())
        return;
    for (auto *begin = plain.data(), *end = begin + plain.size(); begin < end;) {
        const auto *next = begin;
        while (next < end && !g_unichar_isspace(g_utf8_get_char(next)))
            next = g_utf8_next_char(next);
        const auto size = next - begin;
        if (size >= 4 && size <= 7 && std::all_of(begin, next, [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
            })) {
            stage.jumpWord.assign(begin, next);
            stage.jumpWordMessage = message;
            return;
        }
        begin = next < end ? g_utf8_next_char(next) : end;
    }
}

template <class T, class... Args> T *child(Node &host, Args &&...args) {
    auto node = std::make_unique<T>(std::forward<Args>(args)...);
    node->setHitTestVisible(false);
    return static_cast<T *>(host.addChild(std::move(node)));
}

void font(TextNode &node, const TextFont &style) {
    if (node.fontFamily() != style.family)
        node.setFontFamily(style.family);
    if (node.fontFeatures() != style.features)
        node.setFontFeatures(style.features);
    node.setFontWeight(style.weight);
}

std::unique_ptr<TextNode> textNode(std::string_view text, const TextFont &style, float size,
                                   Color ink, bool markup) {
    auto node = std::make_unique<TextNode>();
    node->setText(std::string(text));
    node->setUseMarkup(markup);
    node->setFontSize(size);
    font(*node, style);
    node->setColor(ink);
    node->setMaxLines(1);
    node->setHitTestVisible(false);
    return node;
}

void place(Node &node, float x, float y, float w, float h) {
    node.setPosition(x, y);
    node.setSize(w, h);
}

RoundedRectStyle plate(Color paper, Color edge, float radius = 8) {
    RoundedRectStyle result;
    result.fill = paper;
    result.border = edge;
    result.radius = radius;
    result.borderWidth = 1;
    return result;
}

void caption(Label &label, std::string text) {
    if (label.text() != text)
        label.setText(std::move(text));
}
} // namespace

std::uint64_t jumpMessageId(std::string_view id) {
    return std::max<std::uint64_t>(1, std::hash<std::string_view>{}(id));
}

void addJumpAuthor(FurnaceSnapshot &stage, Renderer &renderer, std::uint64_t message,
                   std::string_view nick, Color tint, const TextFont &font, float size,
                   bool monogram) {
    const auto metrics = renderer.measureText(nick, size, font, 0, 1);
    const auto scale = stage.scale.chat;
    FurnaceRun run{std::string(nick), font, {}, size, tint, 0, 1, TextAlign::Start,
                   TextEllipsize::End, false};
    run.capturedMetrics = metrics;
    stage.jumpTiles.push_back({stripId(message, 0), message,
                               std::min({(metrics.width + 2) / scale + 24, 144.f,
                                         stage.worldWidth() - 22}),
                               tint, std::string(nick), monogram,
                               std::make_shared<FurnaceRun>(std::move(run)), {}});
}

void addJumpStrips(FurnaceSnapshot &stage, std::uint64_t message, FurnaceRun run,
                   const MessageSelectionText &body, const MessageSelectionFragment &shape,
                   std::size_t begin, std::size_t end, std::size_t limit) {
    if (begin >= end || end > body.text().size() || stage.jumpTiles.size() >= limit)
        return;
    pickWord(stage, message, body.text().substr(begin, end - begin));
    const auto &metrics = shape.metrics();
    const auto scale = stage.scale.chat;
    const float maxWidth = std::min(126.f, std::max(16.f, stage.worldWidth() - 24)) * scale;
    auto point = std::ranges::lower_bound(body.boundaries(), body.snap(begin, MessageSelectionSnap::Before));
    const auto stop = std::ranges::lower_bound(body.boundaries(), body.snap(end, MessageSelectionSnap::After));
    struct Cell { float left, right; std::size_t byte; };
    std::vector<Cell> cells;
    std::vector<MessageSelectionRect> rects;
    for (; point < stop && cells.size() < 96; ++point) {
        if (g_unichar_isspace(g_utf8_get_char(body.text().data() + *point)))
            continue;
        shape.rectangles(*point, *(point + 1), rects);
        for (const auto &r : rects)
            if (r.width > .1f)
                cells.push_back({r.x - metrics.alignOffsetX, r.x + r.width - metrics.alignOffsetX,
                                 *point});
    }
    if (cells.empty())
        return;
    std::ranges::sort(cells, {}, &Cell::left);
    std::shared_ptr<const FurnaceRun> ink;
    auto first = cells.begin();
    while (first != cells.end() && stage.jumpTiles.size() < limit) {
        auto split = std::next(first);
        auto lastBreak = split;
        for (; split != cells.end() && split->right - first->left <= maxWidth; ++split)
            if (split->left - std::prev(split)->right > 1.5f * scale)
                lastBreak = split;
        if (split != cells.end() && lastBreak > std::next(first) &&
            std::prev(lastBreak)->right - first->left > maxWidth * .38f)
            split = lastBreak;
        if (std::none_of(first, split, [&](const Cell &cell) {
                const auto c = static_cast<unsigned char>(body.text()[cell.byte]);
                return c >= 128 || g_ascii_isalnum(c);
            })) {
            first = split;
            continue;
        }
        if (!ink) {
            run.capturedMetrics = metrics;
            ink = std::make_shared<FurnaceRun>(std::move(run));
        }
        const float left = first == cells.begin() ? std::min(first->left, metrics.inkLeft)
                                                 : first->left;
        const float right = split == cells.end() ? std::max(cells.back().right, metrics.inkRight)
                                                : std::prev(split)->right;
        const auto offset = std::max(begin, first->byte) + 1;
        stage.jumpTiles.push_back({stripId(message, offset), message, (right - left) / scale + 2,
                                   {}, {}, false, ink,
                                   {left, metrics.inkTop - 1, right - left,
                                    std::max(scale, metrics.inkBottom - metrics.inkTop + 2)}});
        first = split;
    }
}

JumpCourse::JumpCourse(FurnaceSnapshot &shot)
    : game(shot.worldWidth(), shot.worldHeight(), sources(shot.jumpTiles), 1, shot.jumpWord),
      wordMessage_(shot.jumpWordMessage) {
    for (auto &tile : shot.jumpTiles)
        tiles_.try_emplace(tile.id, std::move(tile));
    shot.jumpTiles.clear();
}

bool JumpCourse::append(std::vector<FurnaceJumpTile> tiles) {
    const bool added = game.addSources(sources(tiles));
    if (!added)
        return false;
    for (auto &tile : tiles)
        tiles_.try_emplace(tile.id, std::move(tile));
    if (tiles_.size() > games::FuseJump::sourceCapacity) {
        const auto used = game.sources();
        const auto platforms = game.scene().platforms;
        std::erase_if(tiles_, [&](const auto &entry) {
            return std::ranges::find(used, entry.first, &games::JumpSource::id) == used.end() &&
                   std::ranges::find(platforms, entry.first, &games::JumpPlatform::source) == platforms.end();
        });
    }
    return true;
}

void JumpCourse::forget(std::uint64_t message) {
    std::vector<std::uint64_t> removed;
    std::erase_if(tiles_, [&](const auto &entry) {
        if (entry.second.message != message)
            return false;
        removed.push_back(entry.first);
        return true;
    });
    const bool word = wordMessage_ == message;
    if (word) {
        wordMessage_ = 0;
        game.forgetWord();
    }
    if (!removed.empty())
        game.forgetSources(removed);
    if (word || !removed.empty())
        ++revision_;
}

const FurnaceJumpTile *JumpCourse::tile(std::uint64_t id) const {
    const auto it = tiles_.find(id);
    return it == tiles_.end() ? nullptr : &it->second;
}

bool JumpCourse::matches(Renderer &renderer) const {
    for (const auto &[id, tile] : tiles_) {
        const auto &ink = *tile.ink;
        const auto &old = *ink.capturedMetrics;
        const auto now = renderer.measureText(ink.markup, ink.size, ink.font, ink.maxWidth,
                                              ink.maxLines, ink.align, ink.ellipsize, ink.useMarkup);
        if (old.width != now.width || old.inkLeft != now.inkLeft || old.inkRight != now.inkRight ||
            old.inkTop != now.inkTop || old.inkBottom != now.inkBottom)
            return false;
    }
    return true;
}

bool JumpCourse::usesMessage(std::uint64_t id) const {
    return std::ranges::any_of(tiles_, [&](const auto &entry) { return entry.second.message == id; });
}

struct FuseJumpView::Impl {
    struct Ribbon {
        Node *node;
        Image *avatar = nullptr;
        std::uint64_t source = 0;
        bool uploaded = false;
    };
    struct Letter {
        TextNode *node;
        char value = '\0';
    };
    FuseJumpView &owner;
    FuseJumpPaint *back, *front;
    Node *ink, *letters, *status, *card;
    GameChrome *statusBack, *boostBack, *boostGlyph, *cardBack, *keyBack;
    Label *score, *boost, *word, *title, *detail, *keys;
    TextNode *record;
    std::array<GameChrome *, games::FuseJump::chargeCapacity> charge;
    std::vector<Letter> letterLabels;
    std::unordered_map<std::uint64_t, Ribbon> ribbons;
    struct Readout {
        std::uint64_t score, best;
        unsigned height, power, charge, letters, sets, shields;
        bool wire, magnet, arrived, compact, ready, dead, gamepad, boots;
    };
    std::optional<Readout> readout;
    JumpCourse *course = nullptr;
    FurnaceScale scale;
    std::string mapping;
    float newChatAt = -100;
    std::uint64_t revision = 0;
    bool arrived = false, gamepad = false, reduced = false;

    explicit Impl(FuseJumpView &owner) : owner(owner) {
        back = child<FuseJumpPaint>(owner, false);
        ink = child<Node>(owner);
        front = child<FuseJumpPaint>(owner, true);
        letters = child<Node>(owner);
        record = child<TextNode>(owner);
        record->setText("BEST HEIGHT");
        record->setMaxLines(1);
        status = child<Node>(owner);
        statusBack = child<GameChrome>(*status, jumpSkin, GamePatch::Header);
        boostBack = child<GameChrome>(*status, jumpSkin, GamePatch::Badge);
        boostGlyph = child<GameChrome>(*status, jumpSkin, GamePatch::Glyph);
        score = child<Label>(*status);
        boost = child<Label>(*status);
        word = child<Label>(*status);
        for (auto &segment : charge)
            segment = child<GameChrome>(*status, jumpSkin, GamePatch::Glyph);
        card = child<Node>(owner);
        cardBack = child<GameChrome>(*card, jumpSkin, GamePatch::Header);
        keyBack = child<GameChrome>(*card, jumpSkin, GamePatch::Key);
        title = child<Label>(*card);
        detail = child<Label>(*card);
        keys = child<Label>(*card);
        for (auto *label : {score, boost, word, title, detail, keys}) {
            label->setMaxLines(1);
            label->setEllipsize(TextEllipsize::End);
        }
        for (auto *label : {title, detail, keys})
            label->setTextAlign(TextAlign::Center);
    }

    Ribbon makeRibbon(const FurnaceJumpTile &tile, float width) {
        auto *root = child<Node>(*ink);
        root->setClipChildren(true);
        root->setTransformOrigin(0, 0);
        const auto &spec = *tile.ink;
        const float chat = scale.chat;
        const float nativeWidth = width * chat;
        root->setScale(1 / chat);
        root->setSize(nativeWidth, captionHeight * chat);
        Ribbon ribbon{root, nullptr, tile.id};
        const auto paper = themeForegroundColor("surface_container_high");
        auto glyphs = textNode(spec.markup, spec.font, spec.size,
                               themePairedForeground(paper, spec.ink), spec.useMarkup);
        if (tile.nick.empty()) {
            const auto &r = tile.window;
            auto *window = child<Node>(*root);
            const float scale = std::min({1.f, nativeWidth / r.width, captionHeight * chat / r.height});
            window->setClipChildren(true);
            window->setTransformOrigin(0, 0);
            window->setScale(scale);
            place(*window, (nativeWidth - r.width * scale) * .5f,
                  (captionHeight * chat - r.height * scale) * .5f, r.width, r.height);
            glyphs->setPosition(-r.x, -r.y);
            window->addChild(std::move(glyphs));
            return ribbon;
        }
        const auto &m = *spec.capturedMetrics;
        const float imageSize = 17 * chat;
        const float nickX = 25 * chat;
        auto *photo = child<RectNode>(*root);
        place(*photo, 4 * chat, (captionHeight * chat - imageSize) * .5f, imageSize, imageSize);
        photo->setStyle(plate(themeSurfaceFill(tile.tint), themeForegroundColor("outline_variant"),
                              imageSize * .28f));
        if (tile.monogram) {
            const auto *end = g_utf8_next_char(tile.nick.data());
            auto initial = textNode(std::string_view(tile.nick.data(), end - tile.nick.data()), spec.font,
                                    10 * chat, themePairedForeground(tile.tint, paper), false);
            initial->setTextAlign(TextAlign::Center);
            initial->setMaxWidth(imageSize);
            initial->setInkCenterY(imageSize * .5f);
            photo->addChild(std::move(initial));
        } else {
            ribbon.avatar = child<Image>(*photo);
            ribbon.avatar->setSize(imageSize, imageSize);
            ribbon.avatar->setRadius(imageSize * .28f);
            ribbon.avatar->setFit(ImageFit::Contain);
        }
        glyphs->setMaxWidth(std::max(1.f, nativeWidth - nickX - 3 * chat));
        glyphs->setEllipsize(TextEllipsize::End);
        glyphs->setPosition(nickX, (captionHeight * chat - m.inkTop - m.inkBottom) * .5f);
        root->addChild(std::move(glyphs));
        return ribbon;
    }

    void refreshRibbons(const games::JumpScene &scene) {
        const auto inView = [&](const games::JumpPlatform &p) {
            return p.source && p.integrity > 0 && p.bounds.y - scene.camera < owner.height() &&
                   p.bounds.y - scene.camera > -32;
        };
        std::erase_if(ribbons, [&](const auto &pair) {
            const auto p = std::ranges::find(scene.platforms, pair.first, &games::JumpPlatform::id);
            if (p != scene.platforms.end() && inView(*p))
                return false;
            ink->removeChild(pair.second.node);
            return true;
        });
        for (const auto &p : scene.platforms) {
            if (!inView(p))
                continue;
            const auto found = ribbons.find(p.id);
            Node *node;
            if (found != ribbons.end()) {
                node = found->second.node;
            } else if (const auto *tile = course->tile(p.source)) {
                auto ribbon = makeRibbon(*tile, p.bounds.width - 4);
                node = ribbon.node;
                ribbons.emplace(p.id, ribbon);
            } else {
                continue;
            }
            node->setPosition(p.bounds.x + 2, p.bounds.y - scene.camera + 4);
            node->setOpacity(p.integrity);
        }
    }

    void refreshLetters(const games::JumpScene &scene) {
        std::size_t n = 0;
        for (const auto &pickup : scene.pickups) {
            if (pickup.kind != games::JumpPickupKind::Letter ||
                pickup.bounds.y - scene.camera >= owner.height() ||
                pickup.bounds.y - scene.camera <= -16)
                continue;
            if (n == letterLabels.size()) {
                auto *node = child<TextNode>(*letters);
                node->setFontSize(10);
                node->setTextAlign(TextAlign::Center);
                node->setMaxWidth(14);
                node->setInkCenterY(7);
                setLetterStyle(*node);
                letterLabels.push_back({node});
            }
            auto &[node, value] = letterLabels[n++];
            const auto letter = scene.word[pickup.letter];
            if (value != letter) {
                value = letter;
                node->setText(std::string(1, letter));
            }
            node->setVisible(true);
            node->setPosition(pickup.bounds.x, pickup.bounds.y - scene.camera);
        }
        for (; n < letterLabels.size(); ++n)
            letterLabels[n].node->setVisible(false);
    }

    static void setLetterStyle(TextNode &node) {
        font(node, gameFont(jumpSkin));
        node.setColor(rgba(1.f, .91f, .67f, 1.f));
    }

    void refreshHud(const games::JumpScene &scene) {
        constexpr std::array tier{"Spring", "Propeller", "Rocket"};
        const auto power = std::size_t(scene.tier);
        const float ui = scale.ui / scale.chat;
        const bool compact = owner.width() < 330 * ui;
        const auto height = compact ? 0u : unsigned(scene.altitude / 8);
        const bool dead = scene.state == games::RunState::Dead;
        const Readout current{scene.score, scene.best, height, unsigned(power), scene.charge,
                              scene.letters, scene.wordsCompleted, scene.shields,
                              scene.safetyWire, scene.magnet > 0, arrived, compact, !scene.started,
                              dead, gamepad, scene.bootsThrust > 0};
        const auto old = std::exchange(readout, current);
        if (!old || old->score != current.score || old->best != current.best ||
            old->height != current.height || old->compact != compact)
            caption(*score, std::to_string(scene.score) + " pts  ·  Best " + std::to_string(scene.best) +
                                (compact ? "" : "  ·  " + std::to_string(height) + " m"));
        if (current.boots) {
            if (!old || !old->boots)
                caption(*boost, "Giant boots!");
        } else if (!old || old->boots || old->power != power || old->charge != scene.charge ||
                   old->compact != compact) {
            std::string engine = std::string(tier[power]) + " " + std::to_string(scene.charge) + '/' +
                                 std::to_string(scene.boostCost);
            if (scene.nextUpgrade)
                engine += "  ·  " + std::string(tier[power + 1]) + " at " +
                          std::to_string(unsigned(std::ceil(scene.nextUpgrade / 8))) + " m";
            else if (!compact)
                engine += "  ·  Max tier";
            caption(*boost, std::move(engine));
        }
        if (!old || old->letters != current.letters || old->sets != current.sets ||
            old->wire != current.wire || old->shields != current.shields ||
            old->magnet != current.magnet || old->arrived != arrived) {
            std::string letters = "Word ";
            for (unsigned i = 0; i < scene.word.size(); ++i) {
                letters += (scene.letters & (1u << i)) ? scene.word[i] : char(scene.word[i] - 'A' + 'a');
                letters += ' ';
            }
            if (scene.wordsCompleted)
                letters += " · " + std::to_string(scene.wordsCompleted) + " complete";
            if (scene.safetyWire)
                letters += " · Wire";
            if (scene.shields)
                letters += " · Shield " + std::to_string(scene.shields);
            if (scene.magnet > 0)
                letters += " · Magnet";
            if (arrived)
                letters += " · New chat queued";
            caption(*word, std::move(letters));
        }
        card->setVisible(dead || !scene.started);
        if (!card->visible() || (old && old->dead == dead && old->ready == current.ready &&
                                old->compact == compact && old->gamepad == gamepad))
            return;
        caption(*title, dead ? "Signal lost" : "Fuse Jump");
        caption(*detail, dead ? std::to_string(scene.score) + " points  ·  Best " +
                                    std::to_string(scene.best)
                              : "Bounce up the conversation");
        caption(*keys, dead ? (gamepad ? "Start to replay" : "Press R to replay")
                            : gamepad ? "Stick move · A fire · X boost"
                            : compact ? "← → Move · Space Fire · E Boost"
                                      : "← → or A/D Move  ·  Space Fire  ·  E Boost");
    }

    void sync(bool quiet, bool pad) {
        reduced = quiet;
        gamepad = pad;
        if (!course)
            return;
        const auto scene = course->game.scene();
        if (std::exchange(revision, course->revision()) != course->revision())
            readout.reset();
        if (arrived && scene.altitude > newChatAt + 95)
            arrived = false;
        back->setScene(&course->game, quiet);
        front->setScene(&course->game, quiet);
        refreshRibbons(scene);
        refreshLetters(scene);
        const float unit = scale.ui / scale.chat;
        const float y = scene.previousBestLine.value_or(-100.f) - scene.camera;
        record->setVisible(scene.previousBestLine && y > 18 * unit && y < owner.height() - 3);
        if (record->visible())
            record->setPosition(std::max(4.f, owner.width() - 81 * unit), y - 6 * unit);
        refreshHud(scene);
    }
};

FuseJumpView::FuseJumpView() : impl_(std::make_unique<Impl>(*this)) {}
FuseJumpView::~FuseJumpView() = default;

void FuseJumpView::attach(JumpCourse *course, FurnaceScale scale, std::string_view mapping) {
    auto &v = *impl_;
    v.ribbons.clear();
    while (!v.ink->children().empty())
        v.ink->removeChild(v.ink->children().back().get());
    v.arrived = false;
    v.readout.reset();
    v.course = course;
    v.scale = scale;
    v.mapping = mapping.empty() ? "rfc1459" : mapping;
    for (const auto &letter : v.letterLabels)
        letter.node->setVisible(false);
    v.back->setScene(course ? &course->game : nullptr, v.reduced);
    v.front->setScene(course ? &course->game : nullptr, v.reduced);
    setVisible(course != nullptr);
}

void FuseJumpView::sync(bool reducedMotion, bool gamepad) { impl_->sync(reducedMotion, gamepad); }
bool FuseJumpView::needsSync() const {
    const auto &v = *impl_;
    return v.course && v.revision != v.course->revision();
}

void FuseJumpView::noteArrival() {
    auto &v = *impl_;
    v.arrived = true;
    v.newChatAt = v.course->game.scene().altitude;
    v.sync(v.reduced, v.gamepad);
}

void FuseJumpView::doLayout(Renderer &renderer) {
    auto &v = *impl_;
    if (!v.course)
        return;
    for (auto *layer : {static_cast<Node *>(v.front), static_cast<Node *>(v.back), v.ink, v.letters})
        layer->setSize(width(), height());
    v.sync(v.reduced, v.gamepad);
    for (auto &[id, ribbon] : v.ribbons)
        if (ribbon.avatar && !ribbon.uploaded)
            if (const auto *tile = v.course->tile(ribbon.source)) {
                ribbon.uploaded = true;
                setFoundryAvatar(*ribbon.avatar, renderer, tile->nick, tile->tint, v.mapping);
            }
    const float ui = v.scale.ui / v.scale.chat;
    const float w = width() / ui, h = height() / ui;
    const float inset = 7;
    const float statsWidth = std::min(315.f, w - 2 * inset);
    font(*v.record, gameFont(jumpSkin));
    v.record->setFontSize(9 * ui);
    v.record->setColor(gameInk(jumpSkin, GameInk::Accent));
    constexpr float hudHeight = 62;
    const auto art = [&](GameChrome &node, float x, float y, float w, float h) {
        node.arrange(renderer, {x * ui, y * ui, w * ui, h * ui});
    };
    place(*v.status, inset * ui, inset * ui, statsWidth * ui, hudHeight * ui);
    art(*v.statusBack, 0, 0, statsWidth, hudHeight);
    art(*v.boostBack, 5, 23, statsWidth - 10, 19);
    const auto label = [&](Label &item, float x, float y, float size, float width,
                           GameInk ink = GameInk::Primary) {
        gameLabel(item, jumpSkin, size * ui, ink);
        const float room = std::max(1.f, width * ui);
        item.setMaxWidth(room);
        item.arrange(renderer, {x * ui, y * ui, room, 18 * ui});
    };
    const bool showCells = statsWidth >= 247;
    const auto scene = v.course->game.scene();
    constexpr std::array engineGlyphs{GameGlyph::Jump, GameGlyph::Spin, GameGlyph::Spark};
    v.boostGlyph->setGlyph(scene.bootsThrust > 0 ? GameGlyph::Boot
                                               : engineGlyphs[std::size_t(scene.tier)]);
    art(*v.boostGlyph, 10, 26, 13, 13);
    label(*v.score, 10, 4, 12, statsWidth - (showCells ? 70 : 20));
    label(*v.boost, 29, 23, statsWidth < 220 ? 9 : 11, statsWidth - 36, GameInk::Accent);
    label(*v.word, 10, 41, 10, statsWidth - 20, GameInk::Muted);
    for (unsigned i = 0; i < v.charge.size(); ++i) {
        auto &segment = *v.charge[i];
        segment.setVisible(showCells);
        if (showCells) {
            segment.setGlyph(i < scene.boostCost ? GameGlyph::Spark : GameGlyph::Core);
            segment.setOpacity(i < scene.charge ? 1.f : .32f);
            art(segment, statsWidth - 57 + i * 9.5f, 8, 8, 8);
        }
    }
    if (v.card->visible()) {
        const float cardWidth = std::min(327.f, w - 2 * inset);
        const float cardY = std::clamp(h * .51f - 42, 0.f, std::max(0.f, h - 81));
        place(*v.card, (w - cardWidth) * .5f * ui, cardY * ui, cardWidth * ui, 81 * ui);
        art(*v.cardBack, 0, 0, cardWidth, 81);
        art(*v.keyBack, 9, 54, cardWidth - 18, 19);
        label(*v.title, 9, 8, 21, cardWidth - 18, GameInk::Accent);
        label(*v.detail, 9, 33, 12, cardWidth - 18);
        label(*v.keys, 13, 54, cardWidth < 210 ? 9 : 11, cardWidth - 26);
    }
    Node::doLayout(renderer);
}
} // namespace blast
