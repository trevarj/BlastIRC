#pragma once

#include "emoji.hpp"
#include <array>
#include <string>

namespace blast::symbols {
std::span<const emoji::Match> faces();
std::string recentKey(std::string_view glyph);

class Catalog {
  public:
    Catalog() = default;
    Catalog(const Catalog &) = delete;
    Catalog &operator=(const Catalog &) = delete;

    // Both methods reuse the same result storage.
    std::span<const emoji::Match> matches(std::string_view query);
    std::span<const emoji::Match> recents(std::span<const std::string> keys);

  private:
    struct Character {
        char32_t codepoint;
        std::array<char, 4> glyph;
        std::array<char, 8> shortcode;
        std::array<char, 128> name;
    };

    void addCharacter(char32_t codepoint, std::string_view name = {});

    std::array<emoji::Match, emoji::maxResults> results_;
    std::array<Character, emoji::maxResults> characters_;
    std::size_t used_ = 0;
};
} // namespace blast::symbols
