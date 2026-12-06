#include "screens/twitch_chat_fixture.hpp"

#if !defined(__WIIU__) && !defined(__ANDROID__)

#include <algorithm>
#include <cstdlib>
#include <fstream>

#include "app/pad_views.hpp"
#include "core/json.hpp"
#include "gfx/images.hpp"
#include "logger/logger.hpp"
#include "screens/twitch_chat_panel.hpp"
#include "services/twitch_chat.hpp"
#include "services/twitch_chat_assets.hpp"

namespace screens {
namespace {

std::string string_value(json_t* object, const char* key, size_t maximum = 2048) {
    json_t* value = json::at(object, {key});
    if (!json_is_string(value)) return {};
    const auto text = json::str(value);
    return text.size() <= maximum ? text : std::string();
}

size_t offset(json_t* object, const char* key) {
    json_t* value = json::at(object, {key});
    if (!json_is_integer(value) || json_integer_value(value) < 0) return 0;
    return static_cast<size_t>(json_integer_value(value));
}

void artwork(const std::string& key, size_t index, int width = 32, int height = 32) {
    if (key.empty() || images::has(key, images::CACHE)) return;
    width = std::clamp(width ? width : 32, 8, 128);
    height = std::clamp(height ? height : 32, 8, 128);
    auto* surface = SDL_CreateRGBSurfaceWithFormat(0, width, height, 32, SDL_PIXELFORMAT_RGBA32);
    if (!surface) return;
    const Uint32 edge = SDL_MapRGBA(surface->format, 242, 244, 250, 255);
    const Uint32 dark = SDL_MapRGBA(surface->format, 25, 30, 42, 255);
    const Uint32 color = SDL_MapRGBA(surface->format, index % 2 ? 42 : 245, index % 2 ? 210 : 174, index % 2 ? 156 : 55, 255);
    SDL_FillRect(surface, nullptr, edge);
    const SDL_Rect inner{2, 2, width - 4, height - 4}; SDL_FillRect(surface, &inner, color);
    const SDL_Rect eye1{width / 4, height / 4, 5, 6}, eye2{width * 3 / 4 - 4, height / 4, 5, 6},
                   mouth{width / 4, height * 2 / 3, width / 2, 4};
    SDL_FillRect(surface, &eye1, dark); SDL_FillRect(surface, &eye2, dark); SDL_FillRect(surface, &mouth, dark);
    images::put(key, surface, images::CACHE);
}

twitch_chat::State state(const std::string& value) {
    if (value == "signin") return twitch_chat::SIGN_IN_REQUIRED;
    if (value == "permissions") return twitch_chat::CHAT_PERMISSION_REQUIRED;
    if (value == "connecting") return twitch_chat::CONNECTING;
    if (value == "reconnecting") return twitch_chat::RECONNECTING;
    if (value == "failed") return twitch_chat::FAILED;
    return twitch_chat::CONNECTED;
}

}  // namespace

bool apply_twitch_chat_fixture(TwitchChatPanel& panel, const std::string& channel) {
    const char* path = std::getenv("COFFEEFLIX_CHAT_FIXTURE");
    if (!path || !*path) return false;
    twitch_chat::Snapshot snapshot;
    twitch_chat_assets::Assets assets;
    std::set<std::string> attention_ids;
    snapshot.revision = 1;
    snapshot.channel = channel;
    snapshot.room.id = "424242";
    snapshot.state = twitch_chat::FAILED;
    snapshot.error = "The local chat preview fixture could not be loaded.";
    // An invalid/missing fixture still enters fixture mode, never real chat.
    std::ifstream file(path, std::ios::binary);
    std::string text(256 * 1024 + 1, '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(file.gcount()));
    const auto doc = text.size() <= 256 * 1024 ? json::Doc::parse(text) : json::Doc();
    if (doc && json_is_object(doc.get())) {
        const auto view = string_value(doc.get(), "view", 16);
        if (view == "mirror") pad_views::set_view(pad_views::VIEW_MIRROR);
        else if (view == "default") pad_views::set_view(pad_views::VIEW_HYBRID);
        snapshot.state = state(string_value(doc.get(), "state", 32));
        snapshot.writable = snapshot.state == twitch_chat::CONNECTED && json::boolean(doc.get(), {"writable"}, true);
        snapshot.error = string_value(doc.get(), "error", 160);
        snapshot.room.slow_seconds = static_cast<int>(std::min<size_t>(120, offset(doc.get(), "slow_seconds")));
        snapshot.room.subscribers_only = json::boolean(doc.get(), {"subscribers_only"});
        json_t* messages = json::at(doc.get(), {"messages"});
        for (size_t i = 0; i < std::min<size_t>(json::size(messages), 200); ++i) {
            json_t* value = json_array_get(messages, i);
            twitch_chat::Message message;
            message.id = "fixture-" + std::to_string(i);
            if (json::boolean(value, {"attention"})) attention_ids.insert(message.id);
            message.user_id = "42" + std::to_string(i);
            message.login = string_value(value, "login", 128);
            message.display_name = string_value(value, "display_name", 128);
            message.text = string_value(value, "text");
            message.color = static_cast<uint32_t>(offset(value, "color") & 0xffffff);
            message.highlighted = json::boolean(value, {"highlighted"});
            message.system = json::boolean(value, {"system"});
            message.action = json::boolean(value, {"action"});
            message.local_echo = json::boolean(value, {"local_echo"});
            message.reward_id = string_value(value, "reward_id", 128);
            message.reply_name = string_value(value, "reply_name", 128);
            message.reply_user_id = string_value(value, "reply_user_id", 32);
            message.reply_text = string_value(value, "reply_text", 256);
            json_t* badges = json::at(value, {"badges"});
            for (size_t j = 0; j < std::min<size_t>(json::size(badges), 3); ++j) {
                json_t* badge = json_array_get(badges, j);
                message.badges.push_back({string_value(badge, "name", 64), string_value(badge, "version", 64)});
            }
            json_t* emotes = json::at(value, {"emotes"});
            for (size_t j = 0; j < std::min<size_t>(json::size(emotes), 16); ++j) {
                json_t* emote = json_array_get(emotes, j);
                const auto id = string_value(emote, "id", 128);
                const auto begin = offset(emote, "begin"), end = offset(emote, "end");
                if (begin < end && end <= message.text.size()) {
                    message.emotes.push_back({id, begin, end});
                    artwork(twitch_chat_assets::native_emote_url(id), j);
                }
            }
            snapshot.messages.push_back(std::move(message));
        }
        json_t* emotes = json::at(doc.get(), {"emotes"});
        for (size_t i = 0; i < std::min<size_t>(json::size(emotes), 32); ++i) {
            json_t* item = json_array_get(emotes, i);
            const auto name = string_value(item, "name", 64);
            const auto url = "fixture://emote/" + std::to_string(i);
            if (!name.empty()) {
                assets.emotes[name] = {name, url, string_value(item, "provider", 16), json::boolean(item, {"zero_width"})};
                artwork(url, i + 1, static_cast<int>(std::min<size_t>(128, offset(item, "width"))),
                        static_cast<int>(std::min<size_t>(128, offset(item, "height"))));
            }
        }
        json_t* badges = json::at(doc.get(), {"badges"});
        for (size_t i = 0; i < std::min<size_t>(json::size(badges), 16); ++i) {
            json_t* item = json_array_get(badges, i);
            const auto key = twitch_chat_assets::badge_key(string_value(item, "name", 64), string_value(item, "version", 64));
            if (!key.empty()) {
                const auto url = "fixture://badge/" + std::to_string(i);
                assets.badges[key] = url;
                artwork(url, i + 1);
            }
        }
    }
    const auto count = snapshot.messages.size();
    panel.fixture(snapshot, assets, attention_ids);
    log_message(LOG_OK, "TwitchFixture", "Local fixture active: %zu messages; no chat connection or sends", count);
    return true;
}
}  // namespace screens

#else

namespace screens {
bool apply_twitch_chat_fixture(TwitchChatPanel&, const std::string&) { return false; }
}  // namespace screens

#endif
