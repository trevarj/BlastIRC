#pragma once

#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace blast {
inline constexpr char releasePage[] = "https://github.com/trevarj/BlastIRC/releases/latest";
std::string newerRelease(std::string_view build, std::string_view response);

class ReleaseCheck {
  public:
    std::string update(bool enabled);

  private:
    std::future<std::string> result_;
    std::jthread worker_;
    bool checked_ = false;
};

struct DesktopActivation {
    std::string token;
    std::vector<std::string> links;
    std::string activity{};
};

class ProfileActivation {
  public:
    explicit ProfileActivation(const std::optional<std::filesystem::path> &profile);
    ~ProfileActivation();
    bool forward(const DesktopActivation &);
    std::vector<DesktopActivation> receive();
    const std::string &activityPath() const;
    bool sendActivity(const std::string &session, const DesktopActivation &);
    bool refreshActivity();
    bool widgetAvailable() const;
    const std::string &activitySession() const;
    bool needsActivity() const;
    void publishActivity(std::string snapshot = {});

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace blast
