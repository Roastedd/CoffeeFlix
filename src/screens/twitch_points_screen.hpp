#pragma once

#include <memory>
#include <string>

#include "app/app.hpp"

namespace screens {

// Honest viewer capabilities and an official-channel handoff. No automatic
// point requests; the private developer balance check remains explicitly manual.
std::unique_ptr<app::Screen> make_twitch_points(const std::string& login);

}  // namespace screens
