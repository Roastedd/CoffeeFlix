#include "services/twitch_points_probe.hpp"


namespace twitch_points_probe {
Result check(const std::string&, std::shared_ptr<std::atomic<bool>>) {
    return {Status::Unsupported, std::nullopt, "Channel points are not available in this build."};
}
}  // namespace twitch_points_probe

