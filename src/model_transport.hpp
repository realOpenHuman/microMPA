#pragma once
#include "base.hpp"

namespace mpa {
inline constexpr char modelEndpoint[] = "https://chatgpt.com/backend-api/codex/responses";
struct ModelConnectError : TransportError {
    using TransportError::TransportError;
};
struct ModelProgress {
    using Clock = std::chrono::steady_clock;
    Clock::time_point last = Clock::now();
    std::int64_t received = 0, sent = 0;
    bool idle = false;

    bool expired(std::int64_t down, std::int64_t up, Clock::time_point at) noexcept {
        if (down > received || up > sent) {
            received = down;
            sent = up;
            last = at;
        }
        idle = at - last >= 180s;
        return idle;
    }
};
} // namespace mpa
