#include "screens/twitch_chat_panel.hpp"
#if !defined(__WIIU__) && !defined(__ANDROID__)
#include "screens/twitch_chat_fixture.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "app/updater.hpp"
#include "gfx/images.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "screens/osk.hpp"
#include "screens/twitch_chat_options.hpp"
#include "screens/twitch_points_screen.hpp"
#include "services/twitch_account.hpp"
#include "services/twitch_chat.hpp"
#include "services/twitch_chat_assets.hpp"
#include "services/twitch_irc.hpp"
#include "ui/ui.hpp"

namespace screens {
namespace {
using namespace ui;
constexpr float ROW_PAD = 8, HEADER_H = 88, FOOTER_H = 96, PANEL_PAD = 16;
constexpr const char* RECENT_EMOTES = "twitch_chat_emote_recent";
constexpr const char* FAVORITE_EMOTES = "twitch_chat_emote_favorites";
constexpr size_t MAX_SAVED_EMOTES = 32;

struct Piece {
    std::string text, image;
    float x = 0, y = 0, w = 0;
};
struct Layout {
    std::string text, name;
    std::vector<Piece> pieces;
    float height = 44;
    float name_width = 0;
    bool attention = false;
};

std::string emote_key(const twitch_chat_assets::Emote& emote) {
    return emote.provider + '\n' + emote.name + '\n' + emote.url;
}

std::string message_name(const twitch_chat::Message& message) {
    return message.system ? tr("Twitch") : message.display_name.empty() ? message.login : message.display_name;
}

Color name_color(uint32_t rgb, const Theme& theme) {
    if (!rgb) return theme.accent;
    Color c = gfx::rgb(rgb);
    // Server/user colours need enough contrast against a dark chat background.
    if (int(c.r) + int(c.g) + int(c.b) < 240) {
        c.r = uint8_t((int(c.r) + 255) / 2);
        c.g = uint8_t((int(c.g) + 255) / 2);
        c.b = uint8_t((int(c.b) + 255) / 2);
    }
    return c;
}

const char* status_text(twitch_chat::State state) {
    switch (state) {
    case twitch_chat::SIGN_IN_REQUIRED: return tr("Sign in to join chat");
    case twitch_chat::CHAT_PERMISSION_REQUIRED: return tr("Allow chat access to join");
    case twitch_chat::CONNECTING: return tr("Connecting to chat\xE2\x80\xA6");
    case twitch_chat::CONNECTED: return tr("Connected");
    case twitch_chat::RECONNECTING: return tr("Reconnecting to chat\xE2\x80\xA6");
    case twitch_chat::FAILED: return tr("Chat couldn't connect");
    default: return tr("Chat is closed");
    }
}

std::string key_for(const twitch_chat::Message& m, size_t index) {
    return m.id.empty() ? "row-" + std::to_string(index) : m.id;
}

Layout layout_message(const twitch_chat::Message& message, const twitch_chat_assets::Assets& assets,
                      const std::map<std::string, float>& artwork_widths, float width,
                      const chat_options::Sizing& sizing, bool attention) {
    Layout out;
    out.text = message.text;
    out.attention = attention;
    const text::Font chat_font{text::REGULAR, sizing.text}, name_font{text::SEMIBOLD, sizing.text};
    const float badge_step = sizing.badge + 4;
    float badges_width = 0;
    int shown_badges = 0;
    for (const auto& badge : message.badges) {
        if (shown_badges++ >= 3) break;
        if (assets.badges.count(twitch_chat_assets::badge_key(badge.name, badge.version))) badges_width += badge_step;
    }
    const float suffix = text::measure(chat_font, message.action ? " " : ": ");
    out.name = text::ellipsize(name_font, message_name(message),
                              std::max(48.0f, width * 0.5f - badges_width - suffix));
    out.name_width = text::measure(name_font, out.name);
    // Names and the first words share a line, as on Twitch. Wrapped lines use the whole width.
    float x = badges_width + out.name_width + suffix, y = 0;
    const float space = text::measure(chat_font, " ");
    auto add = [&](std::string value, std::string image) {
        const auto known = artwork_widths.find(image);
        const float w = image.empty() ? text::measure(chat_font, value) :
                        known == artwork_widths.end() ? sizing.emote : std::min(width, known->second);
        if (x > 0 && x + w > width) { x = 0; y += sizing.line; }
        if (image.empty() && w > width) {
            // Split a single long token on UTF-8 code-point boundaries.
            size_t start = 0, pos = 0;
            std::string part;
            float part_width = 0;
            while (pos < value.size()) {
                start = pos;
                text::next_codepoint(value, pos);
                const std::string next = value.substr(start, pos - start);
                const float next_width = text::measure(chat_font, next);
                if (!part.empty() && part_width + next_width > width) {
                    out.pieces.push_back({part, "", x, y, part_width});
                    part.clear(); part_width = 0; x = 0; y += sizing.line;
                }
                part += next;
                part_width += next_width;
            }
            if (!part.empty()) {
                const float pw = text::measure(chat_font, part);
                out.pieces.push_back({part, "", x, y, pw}); x += pw + space;
            }
            return;
        }
        out.pieces.push_back({std::move(value), std::move(image), x, y, w});
        x += w + space;
    };

    size_t at = 0, emote = 0;
    while (at < message.text.size() && out.pieces.size() < 128) {
        while (emote < message.emotes.size() && message.emotes[emote].end <= at) ++emote;
        if (emote < message.emotes.size() && message.emotes[emote].begin == at &&
            message.emotes[emote].end > at && message.emotes[emote].end <= message.text.size()) {
            const auto& e = message.emotes[emote++];
            add(message.text.substr(at, e.end - at), twitch_chat_assets::native_emote_url(e.id));
            at = e.end;
            continue;
        }
        const unsigned char c = message.text[at];
        if (c == '\n' || c == '\r') { x = 0; y += sizing.line; ++at; continue; }
        if (c == ' ' || c == '\t') { ++at; continue; }
        size_t end = at;
        while (end < message.text.size() && message.text[end] != ' ' && message.text[end] != '\t' &&
               message.text[end] != '\n' && message.text[end] != '\r') {
            if (emote < message.emotes.size() && message.emotes[emote].begin == end) break;
            ++end;
        }
        if (end == at) { ++at; continue; }
        const std::string word = message.text.substr(at, end - at);
        const auto third_party = assets.emotes.find(word);
        const bool usable = third_party != assets.emotes.end() && !third_party->second.zero_width;
        add(word, usable ? third_party->second.url : "");
        at = end;
    }
    out.height = y + sizing.line + ROW_PAD * 2;
    if (!message.reply_name.empty()) out.height += 20;
    if (message.highlighted || !message.reward_id.empty()) out.height += 20;
    return out;
}
}  // namespace

struct TwitchChatPanel::Impl {
    twitch_chat::Snapshot snapshot;
    twitch_chat_assets::Assets assets;
    tasks::Scope assets_scope, emotes_scope, lifetime;
    twitch_chat_assets::Assets personal_emotes;
    std::vector<twitch_chat_assets::Emote> picker_entries;
    std::map<std::string, Layout> layouts;
    std::map<std::string, float> artwork_widths;
    std::string channel, assets_room, draft, reply_to, reply_name, error;
    float width = 0, scroll = 0;
    double next_snapshot = 0;
    double next_assets = 0;
    int asset_failures = 0;  // answers of emote providers that did not come, in a row (the wait before asking again grows)
    int language = -1, account_version = -1, unread = 0;
    bool follow = true, focus = true, fixture_mode = false, assets_loading = false, was_open = false;
    bool picker_open = false, picker_focus = false, emotes_loading = false, emotes_loaded = false;
    bool emotes_resume = false;
    int picker_page = 0;
    enum PickerFilter { ALL_EMOTES, RECENT, FAVORITES };
    PickerFilter picker_filter = ALL_EMOTES;
    std::string picker_query, picker_selected, picker_selected_key;
    std::vector<std::string> recent_keys;
    std::set<std::string> favorite_keys;
    store::Context preference_owner;
    bool preferences_loaded = false, highlight_mentions = true;
    int size_preset = 0, viewer_version = -1;
    chat_options::Sizing sizing;
    std::string viewer_login, viewer_user_id;
#if !defined(__WIIU__) && !defined(__ANDROID__)
    std::set<std::string> fixture_attention;
#endif

    std::function<void()> owned(std::function<void()> action) {
        const auto weak = std::weak_ptr<std::atomic<bool>>(lifetime.token());
        const auto owner = store::context();
        return [weak, owner, action = std::move(action)] {
            const auto alive = weak.lock();
            if (alive && alive->load() && store::context_current(owner)) action();
        };
    }

    void sync_preferences() {
        const auto owner = store::context();
        if (preferences_loaded && preference_owner == owner) return;
        preference_owner = owner; preferences_loaded = true;
        size_preset = std::clamp((int)store::get_int("twitch_chat_size", 0), 0, 2);
        sizing = chat_options::sizing(size_preset);
        highlight_mentions = store::get_bool("twitch_chat_mentions", true);
        recent_keys.clear(); favorite_keys.clear();
        for (const auto& favorite : store::favs(FAVORITE_EMOTES)) {
            if (favorite_keys.size() >= MAX_SAVED_EMOTES) break;
            favorite_keys.insert(favorite.id);
        }
        for (const auto& recent : store::favs(RECENT_EMOTES)) {
            if (recent_keys.size() >= MAX_SAVED_EMOTES) break;
            recent_keys.push_back(recent.id);
        }
        layouts.clear(); artwork_widths.clear();
    }

    void set_size(int choice) {
        size_preset = choice; sizing = chat_options::sizing(choice);
        store::set_int("twitch_chat_size", choice);
        layouts.clear(); artwork_widths.clear(); focus = true;
    }

    void size_options() {
        const char* labels[] = {tr("Standard"), tr("Large"), tr("Extra large")};
        std::vector<MenuItem> items;
        for (int i = 0; i < 3; ++i)
            items.push_back({labels[i], i == size_preset ? ic::RADIO_CHECKED : ic::RADIO_UNCHECKED,
                             owned([this, i] { set_size(i); }), ""});
        show_menu(tr("Text and emote size"), "", std::move(items));
    }

    void remember_emote(const twitch_chat_assets::Emote& emote) {
        const auto key = emote_key(emote);
        std::erase(recent_keys, key); recent_keys.insert(recent_keys.begin(), key);
        if (recent_keys.size() > MAX_SAVED_EMOTES) recent_keys.resize(MAX_SAVED_EMOTES);
        store::fav_set(RECENT_EMOTES, {key, emote.name, emote.provider, emote.url, ""}, true);
        store::fav_trim(RECENT_EMOTES, MAX_SAVED_EMOTES);
    }

    void toggle_favorite() {
        const auto selected = std::find_if(picker_entries.begin(), picker_entries.end(),
            [this](const auto& emote) { return emote_key(emote) == picker_selected_key; });
        if (selected == picker_entries.end()) return;
        const auto key = emote_key(*selected);
        const bool on = !favorite_keys.count(key);
        if (on && favorite_keys.size() >= MAX_SAVED_EMOTES) {
            error = tr("Favorite emotes are full. Remove one first."); return;
        }
        store::fav_set(FAVORITE_EMOTES, {key, selected->name, selected->provider, selected->url, ""}, on);
        if (on) favorite_keys.insert(key); else favorite_keys.erase(key);
        error.clear();
        if (picker_filter == FAVORITES) rebuild_picker();
    }

    void list_options() {
        show_menu(tr("Emote lists"), "", {
            {tr("Clear recent emotes"), ic::HISTORY, owned([this] {
                store::fav_clear(RECENT_EMOTES); recent_keys.clear(); error.clear(); rebuild_picker();
            }), ""},
            {tr("Clear favorite emotes"), ic::FAVORITE_BORDER, owned([this] {
                store::fav_clear(FAVORITE_EMOTES); favorite_keys.clear(); error.clear(); rebuild_picker();
            }), ""}
        });
    }

    void options() {
        std::vector<MenuItem> items{
            {tr("Text and emote size"), ic::SETTINGS, owned([this] { size_options(); }), ""},
            {tr("Highlight mentions and replies"), highlight_mentions ? ic::CHECK : ic::RADIO_UNCHECKED,
                owned([this] {
                    highlight_mentions = !highlight_mentions; store::set_bool("twitch_chat_mentions", highlight_mentions);
                    layouts.clear();
                }), ""},
            {tr("Emote lists"), ic::FAVORITE, owned([this] { list_options(); }), ""}
        };
        items.push_back({tr("Channel points"), ic::BOLT, owned([this] { app::push(make_twitch_points(channel)); }), ""});
        if (snapshot.writable) items.push_back({tr("Message Twitch chat"), ic::KEYBOARD, owned([this] { choose_keyboard(); }), ""});
        if (!fixture_mode) items.push_back({tr("Reconnect chat"), ic::REFRESH, owned([] { twitch_chat::retry(); }), ""});
        show_menu(tr("Chat options"), "", std::move(items));
    }

    void reset() {
        assets_scope.reset(); emotes_scope.reset(); lifetime.reset();
        snapshot = {}; assets = {}; layouts.clear(); artwork_widths.clear();
        assets_room.clear(); draft.clear(); reply_to.clear(); reply_name.clear(); error.clear();
        personal_emotes = {}; picker_entries.clear(); picker_query.clear(); picker_selected.clear(); picker_page = 0;
        picker_selected_key.clear(); picker_filter = ALL_EMOTES;
        preferences_loaded = false; viewer_version = -1; viewer_login.clear(); viewer_user_id.clear();
#if !defined(__WIIU__) && !defined(__ANDROID__)
        fixture_attention.clear();
#endif
        picker_open = picker_focus = emotes_loading = emotes_loaded = emotes_resume = false;
        next_snapshot = next_assets = 0; scroll = 0; follow = true; unread = 0; focus = true; assets_loading = false; was_open = false;
    }

    void pull() {
        if (fixture_mode || ui::time() < next_snapshot) return;
        next_snapshot = ui::time() + 0.1;
        if (account_version != twitch_account::version()) {
            account_version = twitch_account::version();
            lifetime.reset(); snapshot = {}; unread = 0; follow = true; scroll = 0;
            assets_scope.reset(); assets_room.clear(); assets = {}; layouts.clear();
            emotes_scope.reset(); personal_emotes = {}; picker_entries.clear();
            picker_open = emotes_loading = emotes_loaded = emotes_resume = false;
            assets_loading = false; next_assets = 0;
            draft.clear(); reply_to.clear(); reply_name.clear();
            if (!channel.empty()) twitch_chat::start(channel);
        }
        if (viewer_version != account_version) {
            viewer_version = account_version;
            viewer_login = twitch_account::login(); viewer_user_id = twitch_account::user_id();
            layouts.clear();
        }
        if (snapshot.revision != twitch_chat::revision()) {
            const size_t before = snapshot.messages.size();
            const std::string last = snapshot.messages.empty() ? "" : snapshot.messages.back().id;
            twitch_chat::snapshot(snapshot);
            if (!follow && !snapshot.messages.empty() && snapshot.messages.back().id != last)
                unread = std::min(999, unread + std::max(1, int(snapshot.messages.size()) - int(before)));
            std::set<std::string> kept;
            for (size_t i = 0; i < snapshot.messages.size(); ++i) kept.insert(key_for(snapshot.messages[i], i));
            for (auto it = layouts.begin(); it != layouts.end();)
                if (!kept.count(it->first)) it = layouts.erase(it); else ++it;
        }
        const std::string room = snapshot.room.id.empty() ? "globals" : snapshot.room.id;
        // Emotes and badges only for a chat that is running: nothing is fetched from BTTV and 7TV (which would see the console's address)
        // for someone who is not signed in or has not allowed chat.
        const bool chat_on = snapshot.state == twitch_chat::CONNECTED ||
                             (snapshot.state == twitch_chat::RECONNECTING && !snapshot.room.id.empty());
        if (!chat_on && assets_loading) {
            assets_scope.reset(); assets_loading = false; next_assets = 0;
        }
        if (!chat_on && emotes_loading) { emotes_scope.reset(); emotes_loading = false; emotes_resume = true; }
        if (snapshot.state == twitch_chat::CONNECTED && picker_open && emotes_resume) open_emotes();
        if (chat_on && (room != assets_room || (!assets_loading && ui::time() >= next_assets))) {
            if (room != assets_room) asset_failures = 0;
            assets_room = room; assets_scope.reset();
            assets_loading = true; next_assets = ui::time() + 300;
            const auto alive = assets_scope.token();
            const std::string id = snapshot.room.id;
            assets_scope.run<twitch_chat_assets::Assets>([id, alive] { return twitch_chat_assets::fetch(id, alive); },
                [this, room](twitch_chat_assets::Assets a) {
                    if (assets_room != room || a.cancelled) return;
                    // A provider that did not answer is asked again after 1, 2, 4, 8 and then 15 minutes, not every 20 s.
                    if (a.unavailable_providers.empty()) asset_failures = 0;
                    next_assets = ui::time() + (a.unavailable_providers.empty() ? 300 : std::min(900, 60 << std::min(4, asset_failures++)));
                    assets_loading = false; assets = std::move(a); layouts.clear(); rebuild_picker();
                });
        }
    }

    // The emote a saved key (provider, name, address) stands for, when this room can still use it.
    const twitch_chat_assets::Emote* usable_emote(const std::string& name) const {
        const auto mine = personal_emotes.emotes.find(name);
        if (mine != personal_emotes.emotes.end()) return &mine->second;
        const auto room = assets.emotes.find(name);
        return room == assets.emotes.end() ? nullptr : &room->second;
    }

    // What the app keyboard offers for the word being typed. A new word: the emotes used last, then the favorites, so the
    // ones said again and again are one press. "@": the people who spoke last. Otherwise the emotes that begin with it,
    // or (from two letters) contain it, the recent and favorite ones first.
    std::vector<osk::Suggestion> suggest(const std::string& word) const {
        std::vector<osk::Suggestion> out;
        std::set<std::string> seen;
        const auto add = [&](const twitch_chat_assets::Emote& emote) {
            if (out.size() < 6 && seen.insert(emote.name).second) out.push_back({emote.name, emote.url});
        };
        const auto recent_rank = [&](const twitch_chat_assets::Emote& emote) {
            const auto found = std::find(recent_keys.begin(), recent_keys.end(), emote_key(emote));
            return found == recent_keys.end() ? 1000 : int(found - recent_keys.begin());
        };
        if (word.empty()) {
            for (const auto& key : recent_keys) {
                const size_t first = key.find('\n');
                const size_t second = first == std::string::npos ? first : key.find('\n', first + 1);
                if (second == std::string::npos) continue;
                const auto* emote = usable_emote(key.substr(first + 1, second - first - 1));
                if (emote && emote_key(*emote) == key) add(*emote);
            }
            const auto favorite = [&](const auto& emotes) {
                for (const auto& [name, emote] : emotes) if (favorite_keys.count(emote_key(emote))) add(emote);
            };
            favorite(personal_emotes.emotes);
            favorite(assets.emotes);
            return out;
        }
        const std::string query = util::lower(word);
        if (query[0] == '@') {
            const std::string prefix = query.substr(1);
            for (size_t i = snapshot.messages.size(); i > 0 && out.size() < 6; --i) {
                const auto& m = snapshot.messages[i - 1];
                if (m.system || m.login.empty()) continue;
                const std::string name = message_name(m);
                if (util::lower(name).rfind(prefix, 0) == 0 && seen.insert(name).second) out.push_back({"@" + name, ""});
            }
            return out;
        }
        std::vector<std::pair<std::string, const twitch_chat_assets::Emote*>> starts, contains;
        const auto scan = [&](const auto& emotes) {
            for (const auto& [name, emote] : emotes) {
                const std::string lowered = util::lower(name);
                if (lowered == query) continue;  // already typed whole
                if (lowered.rfind(query, 0) == 0) starts.push_back({lowered, &emote});
                else if (query.size() >= 2 && lowered.find(query) != std::string::npos) contains.push_back({lowered, &emote});
            }
        };
        scan(personal_emotes.emotes);
        scan(assets.emotes);
        const auto order = [&](const auto& a, const auto& b) {
            const int ra = recent_rank(*a.second) + (favorite_keys.count(emote_key(*a.second)) ? 0 : 500);
            const int rb = recent_rank(*b.second) + (favorite_keys.count(emote_key(*b.second)) ? 0 : 500);
            return ra != rb ? ra < rb : a.first.size() != b.first.size() ? a.first.size() < b.first.size() : a.first < b.first;
        };
        std::sort(starts.begin(), starts.end(), order);
        std::sort(contains.begin(), contains.end(), order);
        for (const auto& hit : starts) add(*hit.second);
        for (const auto& hit : contains) add(*hit.second);
        return out;
    }

    void send_draft() {
        if (draft.empty() || !snapshot.writable) return;
        if (fixture_mode) { error = tr("Preview messages aren't sent."); return; }
        if (!twitch_chat::send(draft, error, reply_to)) return;
        // The emotes in what was said become the recent ones, ahead of the picker's.
        size_t at = 0;
        int remembered = 0;
        while (at < draft.size() && remembered < 3) {
            const size_t end = std::min(draft.find(' ', at), draft.size());
            if (const auto* emote = usable_emote(draft.substr(at, end - at))) { remember_emote(*emote); remembered++; }
            at = end + 1;
        }
        draft.clear(); reply_to.clear(); reply_name.clear(); follow = true; unread = 0;
    }

    void compose(bool system = false) {
        const auto weak = std::weak_ptr<std::atomic<bool>>(lifetime.token());
        const int owner = twitch_account::version();
        const size_t overhead = twitch_chat::irc::wire_message(channel, "", reply_to).size();
        const auto current = [this, weak, owner] {
            const auto alive = weak.lock();
            return alive && alive->load() && (fixture_mode || owner == twitch_account::version());
        };
        // The TV keeps playing in Default view. The system keyboard only fills in the draft; the app's own keyboard has a
        // Send key (and +), keeps what was typed when it is closed with B, and offers emotes and names as you type.
        auto keep = [this, current](std::string text) {
            if (current()) { draft = std::move(text); error.clear(); }
        };
        if (system) {
            prompt_text(tr("Message Twitch chat"), draft, tr("Write a message"), std::move(keep));
            return;
        }
        osk::Options options;
        options.title = reply_name.empty() ? std::string(tr("Message Twitch chat")) : util::fmt(tr("Replying to %s"), reply_name.c_str());
        options.initial = draft;
        options.ok_label = tr("Send");
        options.max_bytes = overhead < 512 ? 512 - overhead : 1;
        options.suggest = [this, current](const std::string& word) {
            return current() ? suggest(word) : std::vector<osk::Suggestion>{};
        };
        options.done = [this, current](std::string text) {
            if (!current()) return;
            draft = std::move(text); error.clear();
            send_draft();
        };
        options.back = keep;
        osk::open(options);
    }

    void choose_keyboard() {
        const auto weak = std::weak_ptr<std::atomic<bool>>(lifetime.token());
        auto choose = [this, weak](bool system) {
            const auto alive = weak.lock();
            if (alive && alive->load()) compose(system);
        };
        show_menu(tr("Message Twitch chat"), "", {
            {tr("App keyboard"), ic::GAMEPAD, [choose] { choose(false); }, ""},
            {tr("System keyboard"), ic::KEYBOARD, [choose] { choose(true); }, ""}
        });
    }

    void rebuild_picker() {
        auto available = assets.emotes;
        for (const auto& [name, emote] : personal_emotes.emotes) available[name] = emote;
        picker_entries.clear();
        picker_selected.clear(); picker_selected_key.clear();
        const std::string query = util::lower(picker_query);
        const auto matching = [&](const auto& emote) {
            return !emote.zero_width && (query.empty() || util::lower(emote.name).find(query) != std::string::npos);
        };
        if (picker_filter == RECENT) {
            // Saved URLs never grant access or fetch artwork. Only current, available catalog
            // entries with exactly the same provider/name/URL can appear in these lists.
            std::map<std::string, twitch_chat_assets::Emote> by_key;
            for (const auto& [name, emote] : available) if (matching(emote)) by_key[emote_key(emote)] = emote;
            for (const auto& key : recent_keys) {
                const auto found = by_key.find(key);
                if (found != by_key.end()) picker_entries.push_back(found->second);
            }
        } else for (const auto& [name, emote] : available) {
            if (!matching(emote) || (picker_filter == FAVORITES && !favorite_keys.count(emote_key(emote)))) continue;
            picker_entries.push_back(emote);
        }
        picker_page = 0; picker_focus = true;
    }

    void open_emotes() {
        picker_open = true; rebuild_picker();
        emotes_resume = false;
        if (fixture_mode || emotes_loading || emotes_loaded) return;
        emotes_loading = true;
        const auto alive = emotes_scope.token();
        const std::string target = snapshot.room.id, target_channel = channel;
        const int owner = twitch_account::version();
        emotes_scope.run<twitch_chat_assets::Assets>([target, alive] {
            return twitch_chat_assets::fetch_user_emotes(target, alive);
        }, [this, target_channel, owner](twitch_chat_assets::Assets result) {
            emotes_loading = false;
            if (channel != target_channel || owner != twitch_account::version() || result.cancelled) return;
            emotes_loaded = result.unavailable_providers.empty();
            personal_emotes = std::move(result); rebuild_picker();
        });
    }

    void frame_picker(const Rect& rect, Id g, bool active) {
        const Theme& t = theme();
        const Id pg = id(g, "emote_picker");
        Input& in = input();
        if (active && in.pressed_(BTN_B)) {
            picker_open = false; focus = true; in.eat(BTN_B); return;
        }
        const Rect area(rect.x + PANEL_PAD, rect.y + HEADER_H + 8, rect.w - PANEL_PAD * 2,
                        rect.h - HEADER_H - FOOTER_H - 16);
        const auto action = [&](Id key, const Rect& box, const char* label, int icon, bool selected = false) {
            const Item item = active ? focusable(key, box, pg) : Item{};
            gfx::fill_rrect(box, 12, item.focused || selected ? t.accent.alpha(0.22f) : Color(255, 255, 255, 18));
            if (item.focused) gfx::stroke_rrect(box, 12, 2, t.accent);
            if (icon) text::icon(icon, 20, *label ? box.x + 22 : box.cx(), box.cy(), t.text2);
            const float label_x = box.x + (icon ? 42 : 12);
            if (*label) text::draw_fit(font::small, label_x, box.cy() - 10, box.r() - label_x - 12, label, t.text);
            return item.clicked;
        };
        const Id search = id(pg, "search");
        if (action(search, Rect(area.x, area.y, area.w - 148, 40),
                   picker_query.empty() ? tr("Search emotes") : picker_query.c_str(), ic::SEARCH)) {
            const auto weak = std::weak_ptr<std::atomic<bool>>(lifetime.token());
            const auto owner = store::context();
            osk::open(tr("Search emotes"), picker_query, false, [this, weak, owner](std::string query) {
                const auto alive = weak.lock();
                if (alive && alive->load() && store::context_current(owner)) { picker_query = std::move(query); rebuild_picker(); }
            }, 64);
        }
        if (action(id(pg, "done"), Rect(area.r() - 92, area.y, 92, 40), tr("Done"), 0)) {
            picker_open = false; focus = true; return;
        }
        const bool selected_favorite = favorite_keys.count(picker_selected_key);
        if (action(id(pg, "favorite"), Rect(area.r() - 140, area.y, 40, 40), "",
                   selected_favorite ? ic::FAVORITE : ic::FAVORITE_BORDER, selected_favorite)) toggle_favorite();
        const char* filters[] = {tr("All"), tr("Recent"), tr("Favorites")};
        const float filter_w = (area.w - 16) / 3;
        for (int i = 0; i < 3; ++i) {
            if (action(id(pg, filters[i]), Rect(area.x + i * (filter_w + 8), area.y + 48, filter_w, 36),
                       filters[i], 0, picker_filter == i)) {
                picker_filter = (PickerFilter)i; rebuild_picker();
            }
        }
        const bool notice = personal_emotes.permission_required || !personal_emotes.unavailable_providers.empty() || emotes_loading;
        const float notice_h = notice ? 42 : 0;
        if (personal_emotes.permission_required && !fixture_mode) {
            if (action(id(pg, "allow"), Rect(area.x, area.y + 92, area.w, 34), tr("Allow my Twitch emotes"), ic::ACCOUNT_CIRCLE))
                app::push(make_twitch_signin(true));
        } else if (!personal_emotes.unavailable_providers.empty()) {
            if (action(id(pg, "retry"), Rect(area.x, area.y + 92, area.w, 34), tr("Retry"), ic::REFRESH)) {
                emotes_loaded = false; open_emotes();
            }
        } else if (emotes_loading)
            text::draw_fit(font::small, area.x + 8, area.y + 100, area.w - 16, tr("Loading emotes\xE2\x80\xA6"), t.text3);
        const float pager_y = area.b() - 36;
        const float grid_y = area.y + 96 + notice_h;
        const float grid_h = std::max(68.0f, pager_y - 12 - grid_y);
        const int cols = std::clamp(int((area.w + 8) / 120), 3, 8);
        const int rows = std::clamp(int((grid_h + 8) / 68), 1, 6);
        const float row_gap = rows > 1 ? std::clamp((grid_h - rows * 60) / (rows - 1), 8.0f, 16.0f) : 8;
        const int per_page = cols * rows;
        const int pages = std::max(1, (int(picker_entries.size()) + per_page - 1) / per_page);
        picker_page = std::clamp(picker_page, 0, pages - 1);
        const float cw = (area.w - (cols - 1) * 8) / cols;
        bool tile_focused = false, recent_changed = false;
        for (int cell = 0; cell < per_page; ++cell) {
            const size_t index = size_t(picker_page * per_page + cell);
            if (index >= picker_entries.size()) break;
            const auto& emote = picker_entries[index];
            const Rect box(area.x + (cell % cols) * (cw + 8), grid_y + (cell / cols) * (60 + row_gap), cw, 60);
            const Id key = id(pg, emote.name);
            if (active && picker_focus && cell == 0) { set_focus(key); picker_focus = false; }
            const Item tile = active ? focusable(key, box, pg) : Item{};
            if (tile.focused) {
                tile_focused = true;
                picker_selected_key = emote_key(emote);
                picker_selected = emote.name + (emote.provider.empty() ? "" : " \xC2\xB7 " + emote.provider);
            }
            gfx::fill_rrect(box, 12, tile.focused ? t.accent.alpha(0.22f) : Color(255, 255, 255, 16));
            if (tile.focused) gfx::stroke_rrect(box, 12, 2, t.accent);
            if (tile.clicked) {
                std::string proposed = draft;
                if (!proposed.empty() && proposed.back() != ' ') proposed += ' ';
                proposed += emote.name;
                if (twitch_chat::irc::valid_message(proposed, channel, reply_to)) {
                    draft = std::move(proposed); error.clear(); remember_emote(emote); recent_changed = true;
                } else error = tr("The message is full. Remove some text before adding an emote.");
            }
            const auto* image = images::get(emote.url, 56, 56, images::CACHE);
            if (image && image->ready && image->tex && image->w > 0 && image->h > 0) {
                const float scale = std::min((cw - 12) / image->w, 32.0f / image->h);
                const float iw = image->w * scale, ih = image->h * scale;
                gfx::image(image->tex, Rect(box.cx() - iw / 2, box.y + 7 + (32 - ih) / 2, iw, ih));
            }
            text::draw_fit(font::caption, box.cx(), box.y + 41, cw - 12, emote.name, t.text, text::CENTER);
            if (favorite_keys.count(emote_key(emote))) text::icon(ic::FAVORITE, 13, box.r() - 11, box.y + 11, t.accent);
        }
        if (picker_entries.empty())
            text::draw_wrapped(font::body, Rect(area.x + 12, grid_y + 20, area.w - 24, 100),
                emotes_loading ? tr("Loading emotes\xE2\x80\xA6") : !picker_query.empty() ? tr("No matching emotes") :
                picker_filter == RECENT ? tr("No recent emotes. Choose an emote to add it here.") :
                picker_filter == FAVORITES ? tr("No favorite emotes. Use the heart to save an emote.") : tr("No matching emotes"),
                t.text2, 4, text::CENTER);
        if (pages > 1) {
            if (action(id(pg, "previous"), Rect(area.x, pager_y, 58, 36), "", ic::CHEVRON_LEFT)) {
                picker_page = (picker_page + pages - 1) % pages; picker_focus = true;
            }
            if (action(id(pg, "next"), Rect(area.r() - 58, pager_y, 58, 36), "", ic::CHEVRON_RIGHT)) {
                picker_page = (picker_page + 1) % pages; picker_focus = true;
            }
            text::draw_fit(font::small, area.cx(), pager_y + 8, area.w - 130,
                util::fmt(tr("Page %d of %d"), picker_page + 1, pages), t.text2, text::CENTER);
        }
        if (active) {
            set_group_entry(pg, picker_entries.empty() ? search : id(pg, picker_entries[size_t(picker_page * per_page)].name));
            if (tile_focused && in.pressed_(BTN_X)) { in.eat(BTN_X); toggle_favorite(); }
        }
        if (recent_changed && picker_filter == RECENT) rebuild_picker();
    }

    void reply(const twitch_chat::Message& message) {
        const auto weak = std::weak_ptr<std::atomic<bool>>(lifetime.token());
        show_menu(message.display_name.empty() ? message.login : message.display_name, "",
            {{tr("Reply"), ic::SUBDIRECTORY_ARROW_RIGHT, [this, weak, message] {
                const auto alive = weak.lock();
                if (!alive || !alive->load()) return;
                reply_to = message.id;
                reply_name = message.display_name.empty() ? message.login : message.display_name;
                compose();
            }, ""}});
    }

    void frame(const Rect& rect, float alpha, const std::function<void()>& close, bool open) {
        sync_preferences();
        pull();
        if (open && !was_open) focus = true;
        was_open = open;
        const Theme& t = theme();
        const text::Font chat_font{text::REGULAR, sizing.text}, name_font{text::SEMIBOLD, sizing.text};
        const Id g = id(id("twitch_chat_panel"), channel);
        const Id body_id = id(g, "messages"), compose_id = id(g, "compose"), close_id = id(g, "close");
        const Id emotes_id = id(g, "emotes");
        std::string action_hint;
        const auto interactive = [&] { return open && alpha >= 0.9f && !menu_active() && !prompt_active(); };
        const auto panel_icon = [&](Id iid, float x, float y, float radius, int icon, bool selected = false,
                                    const char* label = nullptr) {
            if (interactive()) {
                const bool clicked = icon_button(iid, x, y, radius, icon, g, 0, selected);
                if (label && focused() == iid) action_hint = label;
                return clicked;
            }
            text::icon(icon, radius, x, y, t.text2);
            return false;
        };
        const auto panel_button = [&](Id iid, const Rect& box, const char* label, int icon, int style) {
            if (interactive()) return button(iid, box, label, icon, style, g);
            gfx::fill_rrect(box, box.h / 2, Color(255, 255, 255, 20));
            if (icon) text::icon(icon, 20, box.x + 24, box.cy(), t.text2);
            text::draw_fit(font::small, box.cx(), box.cy() - 10, box.w - 32, label, t.text2, text::CENTER);
            return false;
        };
        if (width != rect.w || language != i18n::generation()) {
            width = rect.w; language = i18n::generation(); layouts.clear(); focus = true;
        }
        gfx::push_alpha(alpha);
        gfx::fill_rect(rect, Color(15, 12, 21, 250));
        gfx::fill_rect(Rect(rect.x, rect.y, 1, rect.h), Color(255, 255, 255, 24));
        const float footer_top = rect.b() - FOOTER_H;
        gfx::fill_rect(Rect(rect.x + PANEL_PAD, rect.y + HEADER_H - 1, rect.w - PANEL_PAD * 2, 1), Color(255, 255, 255, 16));
        gfx::fill_rect(Rect(rect.x + PANEL_PAD, footer_top, rect.w - PANEL_PAD * 2, 1), Color(255, 255, 255, 16));
        float action_x = rect.r() - PANEL_PAD - 18;
        if (close) {
            if (panel_icon(close_id, action_x, rect.y + 31, 18, ic::CLOSE, false, tr("Close"))) {
                close(); gfx::pop_alpha(); return;
            }
            action_x -= 44;
        }
        if (panel_icon(id(g, "options"), action_x, rect.y + 31, 18, ic::SETTINGS, false, tr("Chat options"))) options();
        action_x -= 44;
        text::draw_fit(font::title, rect.x + PANEL_PAD, rect.y + 16,
                       std::max(64.0f, action_x + 18 - rect.x - PANEL_PAD), tr("Live chat"), t.text);
        const bool connected = snapshot.state == twitch_chat::CONNECTED;
        const float status_w = std::min(text::measure(font::caption, status_text(snapshot.state)) + 14,
                                        (rect.w - PANEL_PAD * 2) * 0.55f);
        const float status_x = rect.r() - PANEL_PAD - status_w;
        text::draw_fit(font::small, rect.x + PANEL_PAD, rect.y + 58,
                       status_x - rect.x - PANEL_PAD - 12, "#" + channel, t.text2);
        gfx::fill_circle(status_x + 4, rect.y + 67, 3, connected ? t.good : t.warn);
        text::draw_fit(font::caption, status_x + 14, rect.y + 59, status_w - 14, status_text(snapshot.state), t.text3);

        if (picker_open) {
            frame_picker(rect, g, interactive());
        } else {
        Rect body(rect.x + 8, rect.y + HEADER_H + 4, rect.w - 16,
                  std::max(60.0f, footer_top - rect.y - HEADER_H - 12));
        const float line_w = body.w - 16;
        std::vector<float> heights;
        float total = 0;
        for (size_t i = 0; i < snapshot.messages.size(); ++i) {
            const auto it = layouts.find(key_for(snapshot.messages[i], i));
            const float h = it == layouts.end() ? sizing.line + ROW_PAD * 2 : it->second.height;
            heights.push_back(h); total += h;
        }
        if (follow) scroll = std::max(0.0f, total - body.h);
        // Wrap visible rows plus one row of overscan, rather than the full room
        // history. Cap both the number of layouts and elapsed batch time. One
        // unusually complex Unicode message can still exceed the soft time cap.
        int budget = 6;
        const double layout_deadline = util::now_seconds() + 0.0015;
        float row_end = total;
        for (size_t n = snapshot.messages.size(); n > 0 && budget > 0; --n) {
            const float old_height = heights[n - 1];
            const float row_top = row_end - old_height;
            const bool visible = row_end >= scroll - 76 && row_top <= scroll + body.h + 76;
            row_end = row_top;
            if (!visible) continue;
            if (budget < 6 && util::now_seconds() >= layout_deadline) break;
            const auto& m = snapshot.messages[n - 1]; const auto key = key_for(m, n - 1);
            const auto it = layouts.find(key);
            if (it == layouts.end() || it->second.text != m.text) {
                bool attention = highlight_mentions && chat_options::attention(m, viewer_login, viewer_user_id);
#if !defined(__WIIU__) && !defined(__ANDROID__)
                if (fixture_mode && highlight_mentions && fixture_attention.count(m.id)) attention = true;
#endif
                auto made = layout_message(m, assets, artwork_widths, line_w, sizing, attention);
                total += made.height - old_height;
                heights[n - 1] = made.height;
                layouts[key] = std::move(made); --budget;
            }
        }
        const float max_scroll = std::max(0.0f, total - body.h);
        if (follow) scroll = max_scroll;
        Input& in = input();
        const bool active = interactive();
        // focusable() consumes a touch that activates the body. Keep its coordinates/intent
        // for the row action, but require that this region (not Jump to live) received it.
        const bool message_tap = active && in.tap && body.contains(in.tx, in.ty);
        const Item region = active ? focusable(body_id, body, g, F_DEFAULT) : Item{};
        if (active) set_group_entry(g, body_id);
        if (focus && active) { set_focus(body_id); focus = false; }
        if (active) {
            bool moved = false;
            if (in.dragging && body.contains(in.touch_start_x, in.touch_start_y)) {
                scroll -= in.tdy; moved = true; in.tap = false;
            }
            if (in.wheel && in.pointer && body.contains(in.px, in.py)) { scroll -= in.wheel * 85; moved = true; }
            if (std::fabs(in.ry) > 0.2f) { scroll -= in.ry * dt() * 550; moved = true; }
            if (region.focused) {
                if (in.rep(BTN_UP)) {
                    if (scroll <= 0 && close) set_focus(close_id);
                    else { scroll -= 70; moved = true; }
                    in.eat(BTN_UP); suspend_nav();
                }
                if (in.rep(BTN_DOWN)) {
                    if (scroll >= max_scroll) set_focus(compose_id);
                    else { scroll += 70; moved = true; }
                    in.eat(BTN_DOWN); suspend_nav();
                }
                if (in.rep(BTN_RIGHT)) { set_focus(compose_id); in.eat(BTN_RIGHT); suspend_nav(); }
            }
            if (moved) { scroll = std::clamp(scroll, 0.0f, max_scroll); follow = scroll >= max_scroll - 3; }
            if (in.pressed_(BTN_Y)) { follow = true; unread = 0; scroll = max_scroll; in.eat(BTN_Y); }
            if (in.pressed_(BTN_X) && snapshot.writable) { compose(); in.eat(BTN_X); }
        }
        scroll = std::clamp(scroll, 0.0f, max_scroll);
        gfx::push_clip(body);
        float y = body.y - scroll;
        for (size_t i = 0; i < snapshot.messages.size(); ++i) {
            const auto& m = snapshot.messages[i];
            const float h = heights[i];
            if (y + h < body.y) { y += h; continue; }
            if (y > body.b()) break;
            const Rect row(body.x, y, body.w, h - 2);
            const auto layout = layouts.find(key_for(m, i));
            const bool attention = layout != layouts.end() && layout->second.attention;
            if (m.highlighted || !m.reward_id.empty() || attention)
                gfx::fill_rrect(row, 8, t.accent.alpha(attention ? 0.18f : 0.12f));
            if (attention) gfx::fill_rrect(Rect(row.x + 1, row.y + 5, 3, std::max(0.0f, row.h - 10)), 1, t.accent);
            float tx = row.x + 8, top = row.y + ROW_PAD;
            if (!m.reply_name.empty()) {
                text::draw_fit(font::caption, tx, top, line_w, util::fmt(tr("Replying to %s"), m.reply_name.c_str()), t.text3); top += 20;
            }
            if (m.highlighted || !m.reward_id.empty()) {
                text::draw(font::caption, tx, top, m.reward_id.empty() ? tr("Highlighted message") : tr("Reward message"), t.accent); top += 20;
            }
            bool relayout = false;
            if (layout != layouts.end()) {
                int shown_badges = 0;
                for (const auto& b : m.badges) {
                    if (shown_badges++ >= 3) break;
                    const auto found = assets.badges.find(twitch_chat_assets::badge_key(b.name, b.version));
                    if (found == assets.badges.end()) continue;
                    const auto* image = images::get(found->second, 36, 36, images::CACHE);
                    if (image && image->ready && image->tex)
                        gfx::image(image->tex, Rect(tx, top + (sizing.line - sizing.badge) / 2, sizing.badge, sizing.badge));
                    tx += (sizing.badge + 4);
                }
                const Color user_color = m.system ? t.text3 : name_color(m.color, t);
                text::draw(name_font, tx, top, layout->second.name, user_color);
                if (!m.action) text::draw(chat_font, tx + layout->second.name_width + 1, top, ":", user_color);
                for (const auto& piece : layout->second.pieces) {
                    const Color color = m.system ? t.text3 : m.action ? name_color(m.color, t) : t.text;
                    const auto* image = piece.image.empty() ? nullptr : images::get(piece.image, 56, 56, images::CACHE);
                    if (image && image->ready && image->tex && image->w > 0 && image->h > 0) {
                        const float aspect = float(image->w) / image->h;
                        const float wanted = std::clamp(sizing.emote * aspect, 12.0f, std::min(line_w, sizing.emote * 4));
                        if (std::fabs(piece.w - wanted) > 0.5f) {
                            if (!artwork_widths.count(piece.image) && artwork_widths.size() >= 512) artwork_widths.erase(artwork_widths.begin());
                            artwork_widths[piece.image] = wanted; relayout = true;
                        }
                        const float iw = std::min(piece.w, sizing.emote * aspect), ih = iw / aspect;
                        gfx::image(image->tex, Rect(row.x + 8 + piece.x + (piece.w - iw) / 2,
                                   top + piece.y + (sizing.emote - ih) / 2, iw, ih));
                    } else {
                        if (image && image->failed) {
                            const float wanted = std::clamp(text::measure(chat_font, piece.text), 12.0f, line_w);
                            if (std::fabs(piece.w - wanted) > 0.5f) {
                                if (!artwork_widths.count(piece.image) && artwork_widths.size() >= 512) artwork_widths.erase(artwork_widths.begin());
                                artwork_widths[piece.image] = wanted; relayout = true;
                            }
                        }
                        text::draw_fit(chat_font, row.x + 8 + piece.x, top + piece.y, piece.w, piece.text, color);
                    }
                }
            } else text::draw_fit(chat_font, row.x + 8, top, line_w, m.text, t.text);
            if (relayout) layouts.erase(key_for(m, i));
            if (message_tap && region.clicked && row.contains(in.tx, in.ty) &&
                !m.system && !m.local_echo && !m.id.empty() && snapshot.writable) {
                in.tap = false; reply(m);
            }
            y += h;
        }
        if (snapshot.messages.empty()) {
            const bool permission = snapshot.state == twitch_chat::SIGN_IN_REQUIRED || snapshot.state == twitch_chat::CHAT_PERMISSION_REQUIRED;
            text::draw_wrapped(font::body, Rect(body.x + 16, body.y + body.h / 2 - 35, body.w - 32, 100),
                permission ? tr("Allow Twitch chat to read and send messages here.") :
                snapshot.state == twitch_chat::CONNECTED ? tr("Waiting for messages\xE2\x80\xA6") : status_text(snapshot.state),
                t.text2, 4, text::CENTER);
        }
        gfx::pop_clip();

        if (!follow) {
            const std::string label = unread ? util::fmt(tr("Jump to live (%d)"), unread) : tr("Jump to live");
            const float bw = std::min(body.w - 24, measure_button(label.c_str(), ic::EXPAND_MORE));
            if (panel_button(id(g, "live"), Rect(body.cx() - bw / 2, body.b() - 48, bw, 42), label.c_str(), ic::EXPAND_MORE,
                             BTN_PRIMARY)) { follow = true; unread = 0; }
        }
        }
        std::string info;
        if (snapshot.room.subscribers_only) info = tr("Subscribers only");
        if (snapshot.room.followers_minutes >= 0) info += (info.empty() ? "" : " \xC2\xB7 ") + std::string(tr("Followers only"));
        if (snapshot.room.emote_only) info += (info.empty() ? "" : " \xC2\xB7 ") + std::string(tr("Emote only"));
        if (snapshot.room.slow_seconds > 0) info += (info.empty() ? "" : " \xC2\xB7 ") + util::fmt(tr("Slow mode: %ds"), snapshot.room.slow_seconds);
        if (!reply_name.empty()) info = util::fmt(tr("Replying to %s"), reply_name.c_str());
        if (picker_open && !picker_selected.empty()) info = picker_selected;
        if (focused() == emotes_id) action_hint = tr("Emotes");
        if (info.empty() && !action_hint.empty()) info = action_hint;
        if (!error.empty()) info = error;
        else if (!snapshot.error.empty()) info = snapshot.error;
        text::draw_fit(font::caption, rect.x + PANEL_PAD, rect.b() - 86, rect.w - (reply_name.empty() ? PANEL_PAD * 2 : 64), info,
                       error.empty() ? t.text3 : t.bad);
        if (!reply_name.empty() && panel_icon(id(g, "cancel_reply"), rect.r() - 26, rect.b() - 78, 13, ic::CLOSE, false, tr("Close"))) {
            reply_to.clear(); reply_name.clear();
        }
        const bool needs_auth = snapshot.state == twitch_chat::SIGN_IN_REQUIRED || snapshot.state == twitch_chat::CHAT_PERMISSION_REQUIRED;
        if (needs_auth) {
            if (panel_button(compose_id, Rect(rect.x + PANEL_PAD, rect.b() - 64, rect.w - PANEL_PAD * 2, 48), tr("Allow chat"), ic::ACCOUNT_CIRCLE,
                             BTN_PRIMARY)) app::push(make_twitch_signin(true));
        } else {
            const float send_w = std::max(76.0f, text::measure(font::label, tr("Send")) + 32);
            const float emotes_w = 48;
            const Rect compose_rect(rect.x + PANEL_PAD, rect.b() - 64,
                                    std::max(48.0f, rect.w - PANEL_PAD * 2 - send_w - emotes_w - 16), 48);
            // A wide text field must not use button()'s proportional focus zoom: on the
            // GamePad that grew into the neighboring emote action by dozens of pixels.
            const Item compose_item = interactive() ? focusable(compose_id, compose_rect, g) : Item{};
            gfx::fill_rrect(compose_rect, 24, compose_item.focused ? t.surface_focus : t.surface_hi);
            if (compose_item.focused) gfx::stroke_rrect(compose_rect.inset(-3), 27, 2, t.accent);
            if (compose_item.clicked && snapshot.writable) compose();
            const Color compose_color = compose_item.focused ? gfx::rgb(0x17151C) : t.text2;
            text::icon(ic::KEYBOARD, 20, compose_rect.x + 21, compose_rect.cy(), compose_color);
            text::draw_fit(font::small, compose_rect.x + 40, compose_rect.cy() - 10, compose_rect.w - 52,
                           draft.empty() ? std::string(tr("Write a message")) : draft, compose_color);
            if (panel_button(emotes_id, Rect(rect.r() - PANEL_PAD - send_w - emotes_w - 8, rect.b() - 64, emotes_w, 48),
                             "", ic::SENTIMENT_SATISFIED, BTN_NORMAL) && snapshot.writable) {
                if (picker_open) { picker_open = false; focus = true; }
                else open_emotes();
            }
            if (panel_button(id(g, "send"), Rect(rect.r() - send_w - PANEL_PAD, rect.b() - 64, send_w, 48), tr("Send"), 0,
                             draft.empty() || !snapshot.writable ? BTN_GHOST : BTN_PRIMARY)) send_draft();
        }
        gfx::pop_alpha();
    }
};

TwitchChatPanel::TwitchChatPanel() : p_(std::make_unique<Impl>()) {}
TwitchChatPanel::~TwitchChatPanel() { if (!p_->fixture_mode && !p_->channel.empty()) twitch_chat::stop(); }
void TwitchChatPanel::show(const std::string& channel) {
#if !defined(__WIIU__) && !defined(__ANDROID__)
    if (apply_twitch_chat_fixture(*this, channel)) return;
#endif
    if (p_->channel == channel && !p_->fixture_mode) return;
    p_->reset(); p_->channel = channel; p_->fixture_mode = false;
    p_->account_version = twitch_account::version();
    twitch_chat::start(channel);
}
void TwitchChatPanel::clear() {
    if (!p_->fixture_mode && !p_->channel.empty()) twitch_chat::stop();
    p_->reset(); p_->channel.clear();
}
void TwitchChatPanel::focus() { p_->focus = true; }
void TwitchChatPanel::frame(const gfx::Rect& rect, float alpha, std::function<void()> close, bool open) { p_->frame(rect, alpha, close, open); }
#if !defined(__WIIU__) && !defined(__ANDROID__)
void TwitchChatPanel::fixture(const twitch_chat::Snapshot& snapshot, const twitch_chat_assets::Assets& assets,
                             const std::set<std::string>& attention_ids) {
    p_->reset(); p_->snapshot = snapshot; p_->assets = assets; p_->channel = snapshot.channel; p_->fixture_mode = true;
    p_->fixture_attention = attention_ids;
}
#endif
}  // namespace screens
