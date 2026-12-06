// Manual read-only capability diagnostic. Exported builds never issue this request.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace twitch_points_probe {

enum class Status { Unavailable, Rejected, Unsupported, Available };

struct Result {
    Status status = Status::Unavailable;
    std::optional<int64_t> balance;
    std::string safe_message;
};

// Worker call from an explicit developer action for the currently watched login.
// Uses only this app's validated session; never claims, spends or reports watch time.
Result check(const std::string& channel_login, std::shared_ptr<std::atomic<bool>> alive = {});

}  // namespace twitch_points_probe
