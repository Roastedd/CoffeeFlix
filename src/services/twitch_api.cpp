#include "services/twitch_api.hpp"

#include <set>
#include <map>
#include <algorithm>
#include <limits>

#include "core/http.hpp"
#include "core/i18n.hpp"
#include "core/json.hpp"
#include "core/util.hpp"
#include "services/twitch_account.hpp"

namespace twitch_api {
namespace {
std::string canonical_login(const std::string& value) {
    if (value.empty() || value.size() > 25) return {};
    std::string out;
    for (unsigned char c : value) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return {};
        out += static_cast<char>(c);
    }
    return out;
}
bool numeric_id(const std::string& id) {
    return !id.empty() && id.size() <= 24 && std::all_of(id.begin(), id.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}
std::string field(json_t* value, const char* name, size_t limit = 4096) {
    json_t* entry = json_is_object(value) ? json_object_get(value, name) : nullptr;
    return json_is_string(entry) && json_string_length(entry) <= limit ? json::str(entry) : std::string();
}
}  // namespace

std::string channel_url(const std::string& login) {
    const auto canonical = canonical_login(login);
    return canonical.empty() ? std::string() : "https://www.twitch.tv/" + canonical;
}

Channel channel(const std::string& login, std::shared_ptr<std::atomic<bool>> alive) {
    Channel out;
    const std::string name = canonical_login(login);
    if (name.empty()) { out.error = tr("Invalid Twitch channel name."); return out; }
    const auto stopped = [&] { return alive && !alive->load(); };
    if (stopped()) { out.cancelled = true; return out; }
    std::string error;
    const auto auth = twitch_account::authorize(false, error, alive);
    if (stopped()) { out.cancelled = true; return out; }
    if (auth.access.empty() || !numeric_id(auth.user)) {
        out.error = !error.empty() ? error : tr("Sign in to load channel details.");
        return out;
    }
    const auto stale = [&] {
        if (!stopped() && twitch_account::current(auth)) return false;
        out = {};
        out.cancelled = true;
        return true;
    };
    constexpr size_t MAX_BYTES = 512 * 1024;
    const auto get = [&](const std::string& path) {
        if (stopped() || !twitch_account::current(auth)) return http::Response{};
        http::Request r;
        r.url = "https://api.twitch.tv/helix/" + path;
        r.headers = {{"Client-Id", auth.client}, {"Authorization", "Bearer " + auth.access}};
        r.require_tls = r.private_url = true;
        r.follow_redirects = false;
        r.timeout = 12;
        r.max_bytes = MAX_BYTES;
        r.keep_going = [alive, auth](double) { return (!alive || alive->load()) && twitch_account::current(auth); };
        return http::perform(r);
    };
    const auto entries = [&](const http::Response& r) {
        return r.ok() && r.body.size() <= MAX_BYTES ? json::Doc::parse(r.body) : json::Doc{};
    };
    const auto failed = [&](const http::Response& r) {
        out.error = r.status == 429 ? tr("Twitch asked us to wait. Try again shortly.") : tr("Couldn't load channel details. Try again.");
    };
    if (stale()) return out;
    auto response = get("users?login=" + name);
    if (stale()) return out;
    auto doc = entries(response);
    json_t* data = json::at(doc.get(), {"data"});
    if (!json_is_array(data) || json_array_size(data) != 1) { failed(response); return out; }
    json_t* user = json_array_get(data, 0);
    out.id = field(user, "id", 24);
    if (!numeric_id(out.id) || canonical_login(field(user, "login", 25)) != name) { failed(response); return out; }
    out.stream.login = name;
    out.stream.name = field(user, "display_name", 256);
    if (out.stream.name.empty()) out.stream.name = name;
    out.stream.avatar = field(user, "profile_image_url");
    out.description = field(user, "description");

    response = get("channels?broadcaster_id=" + out.id);
    if (stale()) return out;
    doc = entries(response);
    data = json::at(doc.get(), {"data"});
    if (!json_is_array(data) || json_array_size(data) != 1 || field(json_array_get(data, 0), "broadcaster_id", 24) != out.id) {
        failed(response); return out;
    }
    json_t* info = json_array_get(data, 0);
    out.stream.title = field(info, "title");
    out.stream.game = field(info, "game_name", 256);
    out.language = field(info, "broadcaster_language", 32);

    response = get("streams?user_id=" + out.id);
    if (stale()) return out;
    doc = entries(response);
    data = json::at(doc.get(), {"data"});
    if (!json_is_array(data) || json_array_size(data) > 1) { failed(response); return out; }
    if (json_array_size(data) == 1) {
        json_t* stream = json_array_get(data, 0);
        json_t* viewers = json_object_get(stream, "viewer_count");
        if (field(stream, "user_id", 24) != out.id || !json_is_integer(viewers) || json_integer_value(viewers) < 0 ||
            json_integer_value(viewers) > std::numeric_limits<int>::max()) { failed(response); return out; }
        out.stream.live = true;
        out.stream.viewers = static_cast<int>(json_integer_value(viewers));
        out.stream.title = field(stream, "title");
        out.stream.game = field(stream, "game_name", 256);
        out.stream.preview = util::replace_all(field(stream, "thumbnail_url"), "{width}", "440");
        out.stream.preview = util::replace_all(out.stream.preview, "{height}", "248");
        out.started_at = field(stream, "started_at", 64);
    }
    out.ok = true;
    if (std::find(auth.scopes.begin(), auth.scopes.end(), "user:read:follows") == auth.scopes.end()) {
        out.follow_error = tr("Sign in to check your Twitch follow status.");
        return out;
    }
    response = get("channels/followed?user_id=" + auth.user + "&broadcaster_id=" + out.id + "&first=1");
    if (stale()) return out;
    doc = entries(response);
    data = json::at(doc.get(), {"data"});
    if (!json_is_array(data) || json_array_size(data) > 1 ||
        (json_array_size(data) == 1 && field(json_array_get(data, 0), "broadcaster_id", 24) != out.id)) {
        out.follow_error = tr("Couldn't check your Twitch follow status. Try again.");
        return out;
    }
    out.following_known = true;
    out.following = json_array_size(data) == 1;
    if (out.following) out.followed_at = field(json_array_get(data, 0), "followed_at", 64);
    return out;
}

twitch::Streams followed(bool live_only, std::shared_ptr<std::atomic<bool>> alive) {
    twitch::Streams out;
    const auto cancelled = [&] {
        if (!alive || alive->load()) return false;
        out.items.clear();
        out.error = tr("The request was cancelled.");
        return true;
    };
    if (cancelled()) return out;
    std::string error;
    auto auth = twitch_account::authorize(false, error);
    if (cancelled()) return out;
    if (auth.access.empty()) {
        out.error = error;
        return out;
    }
    const auto original = auth;
    std::set<std::string> cursors, seen;
    std::vector<std::string> ids;
    std::string cursor;
    // Bounded so a broken service cannot queue an unlimited series of downloads.
    constexpr int MAX_PAGES = 100;
    bool renewed = false;
    for (int page = 0; page < MAX_PAGES;) {
        if (cancelled()) return out;
        if (!twitch_account::current(auth)) {
            out.items.clear();
            out.error = tr("Your Twitch account changed. Try again.");
            return out;
        }
        http::Request request;
        request.url = std::string("https://api.twitch.tv/helix/") + (live_only ? "streams/followed" : "channels/followed") +
                      "?user_id=" + util::url_encode(auth.user) + "&first=100";
        if (!cursor.empty()) request.url += "&after=" + util::url_encode(cursor);
        request.headers = {{"Client-Id", auth.client}, {"Authorization", "Bearer " + auth.access}};
        request.require_tls = true;
        request.private_url = true;
        request.follow_redirects = false;
        request.timeout = 15;
        request.max_bytes = 2 * 1024 * 1024;
        if (alive) request.keep_going = [alive](double) { return alive->load(); };
        const auto response = http::perform(request);
        if (cancelled()) return out;
        if (!twitch_account::current(auth)) {
            out.items.clear();
            out.error = tr("Your Twitch account changed. Try again.");
            return out;
        }
        if (response.status == 401 && !renewed) {
            renewed = true;
            auth = twitch_account::authorize(true, error);
            if (!auth.access.empty() && auth.generation == original.generation && auth.user == original.user &&
                auth.client == original.client) continue;
            out.items.clear();
            out.error = !error.empty() ? error : tr("Your Twitch account changed. Try again.");
            return out;
        }
        if (!response.ok()) {
            if (response.status == 401) twitch_account::reject(auth);
            out.items.clear();
            out.error = response.status == 429 ? tr("Twitch asked us to wait. Try again shortly.") :
                        tr("Couldn't load your Twitch follows. Try again.");
            return out;
        }
        const auto doc = json::Doc::parse(response.body);
        json_t* data = json::at(doc.get(), {"data"});
        json_t* pagination = json::at(doc.get(), {"pagination"});
        if (!json_is_array(data) || !json_is_object(pagination) || json_array_size(data) > 100) {
            out.items.clear();
            out.error = tr("Twitch sent an unexpected follows response.");
            return out;
        }
        for (size_t i = 0; i < json_array_size(data); ++i) {
            json_t* item = json_array_get(data, i);
            twitch::Stream stream;
            const std::string id = json::str(item, {live_only ? "user_id" : "broadcaster_id"});
            stream.login = json::str(item, {live_only ? "user_login" : "broadcaster_login"});
            stream.name = json::str(item, {live_only ? "user_name" : "broadcaster_name"});
            if (id.empty() || stream.login.empty()) {
                out.items.clear();
                out.error = tr("Twitch sent an unexpected follows response.");
                return out;
            }
            stream.live = live_only;
            if (live_only) {
                stream.title = json::str(item, {"title"});
                stream.game = json::str(item, {"game_name"});
                stream.viewers = (int)json::num(item, {"viewer_count"});
                stream.preview = util::replace_all(json::str(item, {"thumbnail_url"}), "{width}", "440");
                stream.preview = util::replace_all(stream.preview, "{height}", "248");
            }
            if (seen.insert(id).second) {
                ids.push_back(id);
                out.items.push_back(std::move(stream));
            }
        }
        ++page;
        json_t* next = json_object_get(pagination, "cursor");
        if (next && !json_is_string(next)) {
            out.items.clear();
            out.error = tr("Twitch sent an unexpected follows response.");
            return out;
        }
        cursor = json::str(next);
        if (cursor.empty()) {
            // The all-follows endpoint has no live status or pictures. Join ordinary
            // users/streams metadata so All does not mistake every live channel for offline.
            if (!live_only) {
                std::map<std::string, size_t> positions;
                for (size_t i = 0; i < ids.size(); ++i) positions[ids[i]] = i;
                for (size_t start = 0; start < ids.size(); start += 100) {
                    for (const bool users : {true, false}) {
                        if (cancelled()) return out;
                        if (!twitch_account::current(auth)) {
                            out.items.clear();
                            out.error = tr("Your Twitch account changed. Try again.");
                            return out;
                        }
                        std::string suffix = users ? "users?" : "streams?first=100&";
                        for (size_t i = start; i < std::min(ids.size(), start + 100); ++i) {
                            if (i != start) suffix += "&";
                            suffix += std::string(users ? "id=" : "user_id=") + util::url_encode(ids[i]);
                        }
                        http::Request metadata = request;
                        metadata.url = "https://api.twitch.tv/helix/" + suffix;
                        const auto response = http::perform(metadata);
                        if (cancelled()) return out;
                        const auto doc = json::Doc::parse(response.body);
                        json_t* entries = json::at(doc.get(), {"data"});
                        if (!response.ok() || !json_is_array(entries) || !twitch_account::current(auth)) {
                            // A 401 here usually means the token ran out during a long load: the sign-in is kept and the next try
                            // renews it (the page loop above signs out only after a renewed token is refused too).
                            out.items.clear();
                            out.error = response.status == 429 ? tr("Twitch asked us to wait. Try again shortly.") :
                                        tr("Couldn't load your Twitch follows. Try again.");
                            return out;
                        }
                        for (size_t i = 0; i < json_array_size(entries); ++i) {
                            json_t* entry = json_array_get(entries, i);
                            const std::string id = json::str(entry, {users ? "id" : "user_id"});
                            const auto found = positions.find(id);
                            if (found == positions.end()) continue;
                            auto& stream = out.items[found->second];
                            if (users) {
                                stream.avatar = json::str(entry, {"profile_image_url"});
                            } else {
                                stream.live = true;
                                stream.title = json::str(entry, {"title"});
                                stream.game = json::str(entry, {"game_name"});
                                stream.viewers = (int)json::num(entry, {"viewer_count"});
                                stream.preview = util::replace_all(json::str(entry, {"thumbnail_url"}), "{width}", "440");
                                stream.preview = util::replace_all(stream.preview, "{height}", "248");
                            }
                        }
                    }
                }
            }
            out.ok = true;
            return out;
        }
        if (cursor.size() > 4096 || !cursors.insert(cursor).second) {
            out.items.clear();
            out.error = tr("Twitch couldn't finish loading your follows. Try again.");
            return out;
        }
    }
    out.items.clear();
    out.error = tr("There are too many Twitch follows to load at once.");
    return out;
}

}  // namespace twitch_api
