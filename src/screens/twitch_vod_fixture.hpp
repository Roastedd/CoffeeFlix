#pragma once

#include <memory>
#include <string>

namespace app { class Screen; }
namespace screens {
#if !defined(__WIIU__) && !defined(__ANDROID__)
// Local metadata/pages/media only. Never creates account state or requests Twitch.
std::unique_ptr<app::Screen> make_twitch_vod_fixture(const std::string& path);
#endif
}
