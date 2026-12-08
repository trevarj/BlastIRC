#pragma once

#include <functional>
#include <memory>
#include <string>

namespace blast {
struct Model;

class Tray {
  public:
    Tray(Model &model, std::function<void(std::string)> restore, std::function<void()> quit);
    ~Tray();
    void update();
    bool available() const;

  private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace blast
