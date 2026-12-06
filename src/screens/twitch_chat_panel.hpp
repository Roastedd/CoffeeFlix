#pragma once

#include <functional>
#include <memory>
#include <set>
#include <string>

#include "gfx/gfx.hpp"

namespace twitch_chat { struct Snapshot; }
namespace twitch_chat_assets { struct Assets; }

namespace screens {

// One panel is shared by the mirrored watch layout and the GamePad chat tab.
// The network worker and image cache are separate from frame rendering.
class TwitchChatPanel {
public:
    TwitchChatPanel();
    ~TwitchChatPanel();
    void show(const std::string& channel);
    void clear();
    void focus();
    void frame(const gfx::Rect& rect, float alpha = 1, std::function<void()> close = {}, bool open = true);
#if !defined(__WIIU__) && !defined(__ANDROID__)
    // Desktop visual fixtures never connect, authenticate or send messages.
    // attention_ids only paints synthetic attention styling; it never supplies an account identity.
    void fixture(const twitch_chat::Snapshot& snapshot, const twitch_chat_assets::Assets& assets,
                 const std::set<std::string>& attention_ids = {});
#endif
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace screens
