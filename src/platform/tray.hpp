#pragma once

#include <functional>
#include <memory>

namespace blast {
struct Model;

class Tray {
  public:
    Tray(Model &model, std::function<void()> restore, std::function<void()> quit);
    ~Tray();
    void dispatch();
    void update();
    bool available() const;

  private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace blast
