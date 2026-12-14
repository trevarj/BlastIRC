#pragma once

#include <map>
#include <string>
#include <utility>

namespace blast {
struct Buffer;
struct Model;

class DesktopActivity {
  public:
    static int mentions(const Model &, const Buffer &);
    bool jumpToNextMention(Model &);
    std::string snapshot(const Model &, const std::string &session, bool unlocked);
    std::string target(const Model &, const std::string &id) const;
    bool jumpToPreview(Model &, const std::string &session, const std::string &id,
                       bool unlocked) const;

  private:
    std::string lastMentionBuffer, lastMentionMessage;
    std::map<std::string, std::string> targets;
    std::string previewSession;
    std::map<std::pair<std::string, std::string>, std::string> lineTargets;
};

bool desktopUnlocked();
} // namespace blast
