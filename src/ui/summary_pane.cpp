#include "summary_pane.hpp"

#include "../model.hpp"
#include "summary_markdown.hpp"

#include <core/text_clipboard.h>
#include <ui/controls/button.h>
#include <ui/controls/input.h>
#include <ui/controls/label.h>
#include <ui/controls/scroll_view.h>
#include <ui/palette.h>
#include <ui/style.h>

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>

namespace blast {
namespace {
std::string summaryDate(std::int64_t timestamp) {
    const auto time = static_cast<std::time_t>(timestamp);
    std::tm local{};
    char formatted[64];
    if (localtime_r(&time, &local) &&
        std::strftime(formatted, sizeof formatted, "%Y-%m-%d %H:%M:%S", &local))
        return formatted;
    return "Unknown date";
}
} // namespace

SummaryPane::SummaryPane() {
    setClipChildren(true);
    header = static_cast<Flex *>(addChild(std::make_unique<Flex>()));
    header->setDirection(FlexDirection::Vertical);
    header->setAlign(FlexAlign::Stretch);
    heading = static_cast<Label *>(header->addChild(std::make_unique<Label>()));
    heading->setFontWeight(FontWeight::Bold);
    heading->setText("Chat summaries");
    details = static_cast<Label *>(header->addChild(std::make_unique<Label>()));
    details->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
    details->setVisible(false);

    actions = static_cast<Flex *>(header->addChild(std::make_unique<Flex>()));
    actions->setWrap(true);
    actions->setVisible(false);
    const auto button = [this](const char *label, const char *key, std::function<void()> action) {
        auto control = std::make_unique<Button>();
        control->setText(label);
        control->setVariant(ButtonVariant::Outline);
        control->setTabStop(true);
        control->inputArea()->setTabFocusKey(key);
        control->setOnClick(std::move(action));
        return static_cast<Button *>(actions->addChild(std::move(control)));
    };
    older = button(olderLabel, "summary-older", [this] { navigate(-1); });
    newer = button(newerLabel, "summary-newer", [this] { navigate(1); });
    copyText = button(copyTextLabel, "summary-copy-text", [this] {
        if (auto *clipboard = Input::textClipboard())
            clipboard->setClipboardText(plainText);
    });
    copyMarkdown = button(copyMarkdownLabel, "summary-copy-markdown", [this] {
        if (auto *clipboard = Input::textClipboard())
            clipboard->setClipboardText(markdown);
    });

    viewport = static_cast<ScrollView *>(addChild(std::make_unique<ScrollView>()));
    viewport->setViewportPaddingH(0);
    viewport->setViewportPaddingV(0);
    viewport->setReserveScrollbarGutter(true);
    viewport->content()->setAlign(FlexAlign::Stretch);
    body = static_cast<Label *>(viewport->content()->addChild(std::make_unique<Label>()));
    body->setMaxLines(0);
    body->setUseMarkup(true);
    body->setText("No saved chat summaries yet.");
}

void SummaryPane::showNewest() {
    pendingStep = 0;
    newestRequested = true;
}

void SummaryPane::navigate(int direction) {
    const auto next = static_cast<std::ptrdiff_t>(selectedIndex) + pendingStep + direction;
    if (next >= 0 && static_cast<std::size_t>(next) < count) {
        pendingStep += direction;
        markLayoutDirty();
    }
}

void SummaryPane::sync(const Buffer &history, float newScale) {
    if (scale != newScale) {
        scale = newScale;
        header->setGap(Style::spaceXs * scale);
        actions->setGap(Style::spaceSm * scale);
        heading->setFontSize(Style::fontSizeTitle * scale);
        details->setFontSize(Style::fontSizeCaption * scale);
        for (auto *button : {older, newer, copyText, copyMarkdown}) {
            button->setFontSize(Style::fontSizeBody * scale);
            button->setControlHeight(std::max(32.f, Style::controlHeightSm * scale));
        }
        viewport->setContentScale(scale);
        body->setFontSize(Style::fontSizeBody * scale);
    }

    const auto &rows = history.messages;
    const auto step = std::exchange(pendingStep, 0);
    const bool newest = std::exchange(newestRequested, false);
    if (rows.empty()) {
        if (count) {
            selectedId.clear();
            selectedDate.clear();
            plainText.clear();
            markdown.clear();
            heading->setText("Chat summaries");
            details->setVisible(false);
            actions->setVisible(false);
            body->setText("No saved chat summaries yet.");
            viewport->setScrollOffset(0);
        }
        count = selectedIndex = 0;
        return;
    }

    auto index = rows.size() - 1;
    if (!newest && count && (step || selectedIndex + 1 < count)) {
        const auto anchor = selectedIndex < rows.size() && rows[selectedIndex].id == selectedId
                                ? rows.begin() + static_cast<std::ptrdiff_t>(selectedIndex)
                                : std::ranges::find(rows, selectedId, &Message::id);
        if (anchor != rows.end())
            index =
                static_cast<std::size_t>(std::clamp(anchor - rows.begin() + step, std::ptrdiff_t{0},
                                                    static_cast<std::ptrdiff_t>(index)));
    }

    const auto &row = rows[index];
    const bool changed = count == 0 || row.id != selectedId;
    if (changed) {
        selectedId = row.id;
        selectedDate = summaryDate(row.timestamp);
        heading->setText("Summary of " +
                         (row.sourceTarget.empty() ? row.sourceBuffer : row.sourceTarget));
        markdown = row.text;
        auto rendered = renderSummaryMarkdown(row.text);
        plainText = std::move(rendered.text);
        body->setText(plainText.empty() ? "This summary has no displayable text."
                                        : std::string_view(rendered.markup));
        viewport->setScrollOffset(0);
    }
    if (changed || count != rows.size() || selectedIndex != index) {
        count = rows.size();
        selectedIndex = index;
        details->setText("Summary " + std::to_string(count - index) + " of " +
                         std::to_string(count) + " · " + selectedDate);
        details->setVisible(true);
        actions->setVisible(true);
        older->setEnabled(index > 0);
        newer->setEnabled(index + 1 < count);
    }
    const bool hasClipboard = Input::textClipboard() != nullptr;
    copyText->setEnabled(hasClipboard && !plainText.empty());
    copyMarkdown->setEnabled(hasClipboard && !markdown.empty());
}

void SummaryPane::doLayout(Renderer &renderer) {
    LayoutConstraints constraints;
    constraints.setExactWidth(width());
    const auto headerHeight = header->measure(renderer, constraints).height;
    header->arrange(renderer, {0, 0, width(), headerHeight});
    const auto top = headerHeight + Style::spaceMd * scale;
    const auto viewportHeight = height() - top;
    viewport->setVisible(width() > 0 && viewportHeight > 0);
    if (viewport->visible()) {
        viewport->setPosition(0, top);
        viewport->setSize(width(), viewportHeight);
        viewport->layout(renderer);
    }
}
} // namespace blast
