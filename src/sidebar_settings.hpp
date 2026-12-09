#pragma once

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace blast {
struct SidebarCategory {
    std::string id, name;
    bool collapsed = false;
    bool operator==(const SidebarCategory &) const = default;
};

struct SidebarSettings {
    bool manualOrder = false;
    std::set<std::string> hideMuted;
    std::vector<std::string> networks, conversations;
    std::vector<SidebarCategory> categories;
    std::map<std::string, std::string> membership;
    bool operator==(const SidebarSettings &) const = default;

    auto category(const std::string &id) const {
        return std::ranges::find(categories, id, &SidebarCategory::id);
    }

    bool remapBuffer(const std::string &oldId, const std::string &newId) {
        if (oldId == newId)
            return false;
        auto source = membership.extract(oldId);
        const bool changed = !source.empty();
        if (changed) {
            source.key() = newId;
            membership.insert(std::move(source));
        }
        const auto previous = std::ranges::find(conversations, oldId);
        if (previous == conversations.end())
            return changed;
        const auto existing = std::ranges::find(conversations, newId);
        if (existing < previous) {
            conversations.erase(previous);
        } else {
            *previous = newId;
            if (existing != conversations.end())
                conversations.erase(existing);
        }
        return true;
    }
};

inline bool moveSidebarEntry(auto &order, const std::string &source, const std::string &target,
                             bool after, auto key) {
    if (source == target)
        return false;
    auto from = std::ranges::find(order, source, key);
    auto to = std::ranges::find(order, target, key);
    if (from == order.end() || to == order.end())
        return false;
    to += after;
    if (from < to) {
        if (from + 1 == to)
            return false;
        std::rotate(from, from + 1, to);
    } else if (to < from) {
        std::rotate(to, from, from + 1);
    } else {
        return false;
    }
    return true;
}
} // namespace blast
