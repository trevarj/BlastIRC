#pragma once

#include "../chat_summary_data.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace blast {

struct ChatSummaryModel {
    std::string id, label;
};

struct ChatSummaryResult {
    std::string text, error;
    std::vector<ChatSummaryModel> models;
    std::string currentModel;
};

class ChatSummaryRequest {
  public:
    ChatSummaryRequest(std::string command, std::string model,
                       std::vector<ChatSummaryMessage> messages, std::string workDirectory = {},
                       std::string topic = {});
    ~ChatSummaryRequest();

    static std::unique_ptr<ChatSummaryRequest> testAgent(std::string command, std::string model,
                                                         std::string workDirectory);
    void cancel();
    std::optional<ChatSummaryResult> takeResult();

  private:
    struct Impl;
    explicit ChatSummaryRequest(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> impl_;
};

} // namespace blast
