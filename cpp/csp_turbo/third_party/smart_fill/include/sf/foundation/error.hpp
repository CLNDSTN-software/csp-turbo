#pragma once

#include <cstdint>
#include <string>

namespace sf {

enum class ErrorCode : std::uint8_t {
    Internal = 0,
    Cancelled = 1,
    InvalidArgument = 2,
};

struct Error {
    ErrorCode   code = ErrorCode::Internal;
    std::string userMessage{};
    std::string logDetail{};
};

}  // namespace sf
