#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace blast {

struct ChatSummaryMessage {
    std::string nick, text;
    bool action = false;
};

struct ChatSummaryHistory {
    uint64_t requestId = 0;
    std::vector<ChatSummaryMessage> messages;
    std::string error;
};

} // namespace blast
