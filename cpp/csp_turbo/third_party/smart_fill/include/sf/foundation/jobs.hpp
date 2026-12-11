#pragma once

#include <atomic>

namespace sf {

class JobContext {
public:
    explicit JobContext(const std::atomic<bool>* cancel_flag = nullptr) noexcept
        : cancel_flag_(cancel_flag) {}

    [[nodiscard]] bool cancelled() const noexcept {
        return cancel_flag_ != nullptr && cancel_flag_->load(std::memory_order_relaxed);
    }

private:
    const std::atomic<bool>* cancel_flag_ = nullptr;
};

}  // namespace sf
