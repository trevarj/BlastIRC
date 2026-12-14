#pragma once

#include <map>
#include <string>

namespace blast {
struct Buffer;
struct Model;

class DesktopActivity {
  public:
    static int mentions(const Model &, const Buffer &);
    bool jumpToNextMention(Model &);
    std::string snapshot(const Model &, const std::string &session, bool unlocked);
    std::string target(const Model &, const std::string &id) const;

  private:
    std::string lastMentionBuffer, lastMentionMessage;
    std::map<std::string, std::string> targets;
};

bool desktopUnlocked();
} // namespace blast
