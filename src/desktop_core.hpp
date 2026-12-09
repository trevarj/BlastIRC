#pragma once
#include <functional>
#include <memory>

namespace blast {
struct Model;

class DesktopCore {
  public:
    DesktopCore();
    ~DesktopCore();

    double now() const;
    bool exchange(Model &, bool preload = false);
    void finish(Model &, std::function<void()> reconcile = {});

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace blast
