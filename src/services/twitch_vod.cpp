#include "services/twitch_vod.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <set>
#include <sstream>

#include "core/http.hpp"
#include "core/i18n.hpp"
#include "core/json.hpp"
#include "core/store.hpp"
#include "core/util.hpp"
#include "player/player.hpp"
#include "services/hls.hpp"
#include "services/twitch_account.hpp"

namespace twitch_vod {
namespace {
constexpr size_t PAGE_SIZE = 30, MAX_CATALOG = 512 * 1024;
constexpr size_t MAX_TOKEN_RESPONSE = 256 * 1024, MAX_MASTER = 512 * 1024, MAX_MEDIA = 4 * 1024 * 1024;
constexpr double MAX_DURATION = 31 * 86400.0;
constexpr const char* WEB_CLIENT = "kimne78kx3ncx6brgo4mv6wki5h1ko";

bool numeric_id(const std::string& value) {
    return !value.empty() && value.size() <= 24 && value[0] != '0' &&
           std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}
std::string login(const std::string& value) {
    if (value.empty() || value.size() > 25) return {};
    std::string result;
    for (unsigned char c : value) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return {};
        result += char(c);
    }
    return result;
}
bool cursor_ok(const std::string& value) {
    return value.size() <= 2048 && std::none_of(value.begin(), value.end(), [](unsigned char c) { return c <= 32 || c == 127; });
}
std::string string_value(json_t* object, const char* key, size_t maximum) {
    json_t* value = json_is_object(object) ? json_object_get(object, key) : nullptr;
    if (!json_is_string(value) || json_string_length(value) > maximum) return {};
    std::string result(json_string_value(value), json_string_length(value));
    return result.find('\0') == std::string::npos ? result : std::string();
}
std::string field(json_t* object, const char* key, size_t maximum = 2048) {
    auto result = string_value(object, key, maximum);
    for (char& c : result) if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    return result;
}
std::string saved_text(const std::string& value, size_t maximum) {
    if (value.size() > maximum) return {};
    json_t* valid = json_stringn(value.data(), value.size());
    if (!valid) return {};
    json_decref(valid);
    std::string result = value;
    for (char& c : result) if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    return result;
}
bool https_url(const std::string& value) {
    if (!value.starts_with("https://") || value.size() > 8192 || value.size() <= 8 ||
        std::any_of(value.begin(), value.end(), [](unsigned char c) { return c <= 32 || c == 127; })) return false;
    const auto end = value.find_first_of("/?#", 8);
    const auto host = value.substr(8, end == std::string::npos ? value.size() - 8 : end - 8);
    return !host.empty() && host.find('@') == std::string::npos;
}
bool duration(const std::string& text, double& seconds) {
    if (text.empty() || text.size() > 32) return false;
    size_t at = text.starts_with("PT") ? 2 : 0;
    int previous = 4;
    seconds = 0;
    while (at < text.size()) {
        const auto begin = at;
        double number = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
            number = number * 10 + text[at++] - '0';
            if (number > MAX_DURATION) return false;
        }
        if (at == begin || at == text.size()) return false;
        const char unit = text[at++];
        const int rank = unit == 'h' || unit == 'H' ? 3 : unit == 'm' || unit == 'M' ? 2 : unit == 's' || unit == 'S' ? 1 : 0;
        if (!rank || rank >= previous) return false;
        previous = rank;
        seconds += number * (rank == 3 ? 3600 : rank == 2 ? 60 : 1);
        if (seconds > MAX_DURATION) return false;
    }
    return previous != 4;
}
bool stopped(const player::Source& source) { return source.resolve_cancel && source.resolve_cancel->load(); }
http::Response playback_request(const std::string& url, const player::Source& source, size_t maximum,
                                const std::string& body = {}) {
    if (stopped(source)) return {};
    http::Request request;
    request.url = url;
    request.timeout = 15; request.max_bytes = maximum;
    request.require_tls = request.private_url = true;
    request.follow_redirects = false;
    if (source.resolve_cancel) request.keep_going = [cancel = source.resolve_cancel](double) { return !cancel->load(); };
    if (!body.empty()) {
        request.method = "POST"; request.body = body;
        // Anonymous public web context, matching the existing live resolver.
        // Never attach a registered account's access/refresh token here.
        request.headers = {{"Client-ID", WEB_CLIENT}, {"Content-Type", "application/json"}};
    }
    return http::perform(request);
}
bool failed_response(const http::Response& response, const player::Source& source, std::string& error) {
    if (stopped(source)) error = tr("The request was cancelled.");
    else if (response.status == 401 || response.status == 403)
        error = tr("This Twitch video is restricted. Open it on Twitch to check access.");
    else if (response.status == 404 || response.status == 410)
        error = tr("This Twitch video is unavailable or has been removed.");
    else if (response.status == 429) error = tr("Twitch asked us to wait. Try again shortly.");
    else error = tr("Couldn't load this Twitch video. Try again.");
    return false;
}
bool no_key(const std::string& line) {
    const auto at = line.find("METHOD=NONE");
    return at != std::string::npos && (at + 11 == line.size() || line[at + 11] == ',');
}
bool media_playlist(const std::string& text, const std::string& base, std::string& error) {
    if (!text.starts_with("#EXTM3U") || text.find('\0') != std::string::npos) {
        error = tr("Twitch returned no playable video playlist."); return false;
    }
    bool ended = false, segment = false, timed = false;
    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        line = util::trim(line);
        if (line == "#EXT-X-ENDLIST") ended = true;
        if (line.starts_with("#EXTINF:")) timed = true;
        if ((line.starts_with("#EXT-X-KEY:") || line.starts_with("#EXT-X-SESSION-KEY:")) && !no_key(line)) {
            error = tr("Protected Twitch videos aren't supported."); return false;
        }
        if (!line.empty() && line[0] != '#') {
            if (!https_url(hls::resolve_url(base, line))) { error = tr("Twitch returned no playable video playlist."); return false; }
            segment = true;
        }
    }
    if (!ended) { error = tr("This Twitch recording is still being processed. Try again later."); return false; }
    if (!segment || !timed) { error = tr("Twitch returned no playable video playlist."); return false; }
    return true;
}
bool resolve_public(const std::string& id, player::Source& source, std::string& error) {
    source.url.clear(); source.audio_url.clear();  // a failed refresh never leaves an expired media link usable
    if (!numeric_id(id)) { error = tr("Invalid Twitch video ID."); return false; }
    if (stopped(source)) { error = tr("The request was cancelled."); return false; }
    json_t* body = json_object();
    json_object_set_new(body, "query", json_string(
        "query VideoPlaybackAccessToken($id: ID!) { videoPlaybackAccessToken(id: $id, params: {platform: \"web\", playerBackend: \"mediaplayer\", playerType: \"site\"}) { value signature } }"));
    json_t* vars = json_object(); json_object_set_new(vars, "id", json_string(id.c_str()));
    json_object_set_new(body, "variables", vars);
    const auto payload = json::dump(body); json_decref(body);
    auto response = playback_request("https://gql.twitch.tv/gql", source, MAX_TOKEN_RESPONSE, payload);
    if (stopped(source) || !response.ok() || response.body.size() > MAX_TOKEN_RESPONSE) return failed_response(response, source, error);
    auto doc = json::Doc::parse(response.body);
    json_t* token = json::at(doc.get(), {"data", "videoPlaybackAccessToken"});
    const auto value = string_value(token, "value", 32768), signature = string_value(token, "signature", 256);
    if (value.empty() || signature.empty()) {
        error = json::size(json::at(doc.get(), {"errors"})) ? tr("Twitch couldn't authorize this video. Try again later.")
                                                       : tr("This Twitch video is unavailable or has been removed.");
        return false;
    }
    const auto claims = json::Doc::parse(value);
    if (json::boolean(claims.get(), {"authorization", "forbidden"})) {
        error = tr("This Twitch video is restricted. Open it on Twitch to check access."); return false;
    }
    const std::string master_url = "https://usher.ttvnw.net/vod/v2/" + id + ".m3u8?nauthsig=" + util::url_encode(signature) +
        "&nauth=" + util::url_encode(value) + "&allow_source=true&allow_audio_only=true&playlist_include_framerate=true&supported_codecs=h264&platform=web";
    response = playback_request(master_url, source, MAX_MASTER);
    if (stopped(source) || !response.ok() || response.body.size() > MAX_MASTER) return failed_response(response, source, error);
    if (!response.body.starts_with("#EXTM3U") || response.body.find('\0') != std::string::npos) {
        error = tr("Twitch returned no playable video playlist."); return false;
    }
    std::istringstream master_lines(response.body);
    std::string line;
    while (std::getline(master_lines, line)) {
        line = util::trim(line);
        if ((line.starts_with("#EXT-X-SESSION-KEY:") || line.starts_with("#EXT-X-KEY:")) && !no_key(line)) {
            error = tr("Protected Twitch videos aren't supported."); return false;
        }
    }
    hls::Master master = hls::parse(response.body, master_url), supported;
    for (const auto& variant : master.variants) {
        if (variant.height <= 0 || variant.height > 1080 || !https_url(variant.url) ||
            (!variant.codecs.empty() && variant.codecs.find("avc1") == std::string::npos)) continue;
        if (variant.fps > 0 && variant.fps > player::max_fps(variant.height) + 0.5f) continue;
        supported.variants.push_back(variant);
    }
    const bool automatic = source.quality <= 0;
    int budget = 0;
    if (automatic) {
        const int cap = source.bitrate_cap > 0 ? source.bitrate_cap : player::auto_cap();
        budget = player::auto_budget();
        if (cap > 0 && (budget <= 0 || cap < budget)) budget = cap;
    }
    const auto* selected = hls::pick(supported, automatic ? 1080 : source.quality, true,
                                    [](int height) { return player::max_fps(height); }, budget);
    if (!selected) { error = tr("No compatible stream quality"); return false; }
    const auto* audio = hls::audio_for(master, *selected);
    const std::string audio_url = audio ? audio->url : "";
    if (!audio_url.empty() && !https_url(audio_url)) { error = tr("Twitch returned no playable video playlist."); return false; }
    response = playback_request(selected->url, source, MAX_MEDIA);
    if (stopped(source) || !response.ok() || response.body.size() > MAX_MEDIA) return failed_response(response, source, error);
    if (!media_playlist(response.body, selected->url, error)) return false;
    if (!audio_url.empty() && audio_url != selected->url) {
        response = playback_request(audio_url, source, MAX_MEDIA);
        if (stopped(source) || !response.ok() || response.body.size() > MAX_MEDIA) return failed_response(response, source, error);
        if (!media_playlist(response.body, audio_url, error)) return false;
    }
    if (stopped(source)) { error = tr("The request was cancelled."); return false; }
    source.qualities.clear(); source.bitrate = selected->bandwidth; source.min_bitrate = 0;
    for (const auto& variant : supported.variants) {
        if (std::find(source.qualities.begin(), source.qualities.end(), variant.height) == source.qualities.end())
            source.qualities.push_back(variant.height);
        if (variant.bandwidth > 0 && (!source.min_bitrate || variant.bandwidth < source.min_bitrate)) source.min_bitrate = variant.bandwidth;
    }
    std::sort(source.qualities.begin(), source.qualities.end());
    if (!automatic) source.quality = selected->height;
    source.url = selected->url; source.audio_url = audio_url;
    source.http_only = true; source.live = false;
    return true;
}
player::Source invalid_saved_source() {
    player::Source source;
    source.service = "twitch_vod"; source.remember_position = false;
    source.resolve = [](player::Source&, std::string& error) {
        error = tr("This saved Twitch video is invalid. Open it from the channel again."); return false;
    };
    return source;
}
}  // namespace

Page channel_videos(const std::string& broadcaster_id, const std::string& cursor, std::shared_ptr<std::atomic<bool>> alive) {
    Page out;
    if (!numeric_id(broadcaster_id) || !cursor_ok(cursor)) { out.error = tr("Invalid Twitch channel ID."); return out; }
    const auto cancelled = [&] { return alive && !alive->load(); };
    if (cancelled()) { out.cancelled = true; return out; }
    std::string error;
    const auto auth = twitch_account::authorize(false, error, alive);
    if (cancelled()) { out.cancelled = true; return out; }
    if (auth.access.empty()) { out.error = error.empty() ? tr("Sign in to browse Twitch videos.") : error; return out; }
    const auto stale = [&] {
        if (!cancelled() && twitch_account::current(auth)) return false;
        out = {}; out.cancelled = true; return true;
    };
    if (stale()) return out;
    http::Request request;
    request.url = "https://api.twitch.tv/helix/videos?user_id=" + broadcaster_id + "&type=all&sort=time&first=30" +
                  (cursor.empty() ? "" : "&after=" + util::url_encode(cursor));
    request.headers = {{"Client-Id", auth.client}, {"Authorization", "Bearer " + auth.access}};
    request.require_tls = request.private_url = true; request.follow_redirects = false;
    request.timeout = 12; request.max_bytes = MAX_CATALOG;
    request.keep_going = [alive, auth](double) { return (!alive || alive->load()) && twitch_account::current(auth); };
    const auto response = http::perform(request);
    if (stale()) return out;
    if (!response.ok() || response.body.size() > MAX_CATALOG) {
        out.error = response.status == 429 ? tr("Twitch asked us to wait. Try again shortly.") : tr("Couldn't load Twitch videos. Try again.");
        return out;  // metadata failure never rejects/revokes the account
    }
    const auto doc = json::Doc::parse(response.body);
    json_t* data = json::at(doc.get(), {"data"});
    json_t* pagination = json::at(doc.get(), {"pagination"});
    const auto malformed = [&]() { out = {}; out.error = tr("Twitch sent an unexpected video list."); return out; };
    if (!json_is_array(data) || json_array_size(data) > PAGE_SIZE || !json_is_object(pagination)) return malformed();
    std::set<std::string> seen;
    for (size_t i = 0; i < json_array_size(data); ++i) {
        json_t* item = json_array_get(data, i);
        Video video;
        video.id = field(item, "id", 24); video.channel_id = field(item, "user_id", 24);
        video.login = login(field(item, "user_login", 25)); video.name = field(item, "user_name", 256);
        video.title = field(item, "title"); video.published_at = field(item, "published_at", 64);
        video.type = field(item, "type", 16);
        json_t* views = json_is_object(item) ? json_object_get(item, "view_count") : nullptr;
        if (!numeric_id(video.id) || video.channel_id != broadcaster_id || video.login.empty() ||
            !json_is_integer(views) || json_integer_value(views) < 0 ||
            !duration(field(item, "duration", 32), video.duration) ||
            (video.type != "archive" && video.type != "highlight" && video.type != "upload")) return malformed();
        video.views = int(std::min<json_int_t>(json_integer_value(views), std::numeric_limits<int>::max()));
        if (video.name.empty()) video.name = video.login;
        if (video.title.empty()) video.title = tr("Twitch video");
        video.preview = field(item, "thumbnail_url", 4096);
        for (const auto& placeholder : {"%{width}", "${width}", "{width}"}) video.preview = util::replace_all(video.preview, placeholder, "320");
        for (const auto& placeholder : {"%{height}", "${height}", "{height}"}) video.preview = util::replace_all(video.preview, placeholder, "180");
        if (!https_url(video.preview)) video.preview.clear();
        const auto visibility = field(item, "viewable", 32);
        video.restricted = !visibility.empty() && visibility != "public";
        if (seen.insert(video.id).second) out.items.push_back(std::move(video));
    }
    json_t* cursor_value = json_object_get(pagination, "cursor");
    if (cursor_value && !json_is_string(cursor_value)) return malformed();
    out.cursor = string_value(pagination, "cursor", 2048);
    if (!cursor_ok(out.cursor) || (!cursor.empty() && out.cursor == cursor) ||
        (cursor_value && json_string_length(cursor_value) != out.cursor.size())) return malformed();
    out.ok = true;
    return out;
}

player::Source make_source(const Video& video) {
    player::Source source;
    source.service = "twitch_vod"; source.id = video.id;
    source.title = saved_text(video.title, 2048); if (source.title.empty()) source.title = tr("Twitch video");
    source.extra = login(video.login);
    source.channel_id = numeric_id(video.channel_id) ? video.channel_id : "";
    source.subtitle = saved_text(video.name, 256); if (source.subtitle.empty()) source.subtitle = source.extra;
    source.artwork = https_url(video.preview) ? video.preview : "";
    source.live = false; source.remember_position = true; source.http_only = true;
    source.start = store::resume_position(source.service, source.id);
    if (!std::isfinite(source.start) || source.start < 0 || source.start > MAX_DURATION) source.start = 0;
    if (std::isfinite(video.duration) && video.duration > 0) source.start = std::min(source.start, std::max(0.0, video.duration - 1));
    source.quality = int(store::get_int("twitch_vod_quality", 0));
    if (source.quality < 0 || source.quality > 1080) source.quality = 0;
    source.quality_setting = "twitch_vod_quality"; source.auto_quality = true;
    const auto id = video.id;
    const bool restricted = video.restricted;
    source.resolve = [id, restricted](player::Source& out, std::string& error) {
        if (restricted) { error = tr("This Twitch video is restricted. Open it on Twitch to check access."); return false; }
        return resolve_public(id, out, error);
    };
    return source;
}

player::Source source_from_resume(const store::Resume& saved) {
    if (saved.service != "twitch_vod" || !numeric_id(saved.id) || (!saved.extra.empty() && login(saved.extra).empty()))
        return invalid_saved_source();
    Video video;
    video.id = saved.id; video.login = login(saved.extra); video.title = saved_text(saved.title, 2048);
    video.name = saved_text(saved.subtitle, 256); video.preview = https_url(saved.image) ? saved.image : "";
    video.duration = saved.duration;
    auto source = make_source(video);
    source.start = std::isfinite(saved.position) && saved.position >= 0 && saved.position <= MAX_DURATION ? saved.position : 0;
    if (std::isfinite(saved.duration) && saved.duration > 0) source.start = std::min(source.start, std::max(0.0, saved.duration - 1));
    return source;
}
}  // namespace twitch_vod
