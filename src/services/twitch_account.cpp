#include "services/twitch_account.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <mutex>

#include "core/http.hpp"
#include "core/i18n.hpp"
#include "core/json.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "platform/platform.hpp"

#ifndef COFFEEFLIX_TWITCH_CLIENT_ID
#define COFFEEFLIX_TWITCH_CLIENT_ID ""
#endif

namespace twitch_account {
namespace {

constexpr const char* SESSION = "twitch_account_session";
constexpr const char* SCOPE = "user:read:follows";
constexpr const char* CHAT_READ = "chat:read";
constexpr const char* CHAT_EDIT = "chat:edit";
constexpr const char* EMOTES_READ = "user:read:emotes";
constexpr const char* OAUTH = "https://id.twitch.tv/oauth2/";

struct Session {
    std::string access, refresh, client, user, login, display, avatar;
    int64_t expires = 0;
    double validated = 0;
    std::vector<std::string> scopes;
};
struct Snapshot {
    Session session;
    store::Context owner;
    uint64_t version = 0;
};

std::mutex g_m, g_network_m;
std::mutex g_secrets_m;
std::vector<std::string> g_secrets;
Session g_session;
store::Context g_owner;
bool g_loaded = false, g_validation_pending = false;
uint64_t g_version = 0, g_flow = 0;
store::Context g_flow_owner;
double g_next_validation = 0, g_flow_expires = 0;
std::string g_flow_device;
bool g_flow_chat = false;

bool includes_scope(const std::vector<std::string>& scopes, const char* name) {
    return std::find(scopes.begin(), scopes.end(), name) != scopes.end();
}

std::vector<std::string> read_scopes(json_t* array) {
    std::vector<std::string> result;
    if (!json_is_array(array)) return result;
    // Retain only capabilities used by this application. A malformed/provider
    // response cannot grow saved credential metadata without a bound.
    for (size_t i = 0; i < json_array_size(array) && i < 256; ++i) {
        const std::string scope = json::str(json_array_get(array, i));
        if ((scope == SCOPE || scope == CHAT_READ || scope == CHAT_EDIT || scope == EMOTES_READ) &&
            std::find(result.begin(), result.end(), scope) == result.end()) result.push_back(scope);
    }
    return result;
}

void remember(const std::string& value) {
    if (value.empty() || value.size() > 8192) return;
    std::lock_guard<std::mutex> lk(g_secrets_m);
    if (std::find(g_secrets.begin(), g_secrets.end(), value) != g_secrets.end()) return;
    if (g_secrets.size() == 64) g_secrets.erase(g_secrets.begin());
    g_secrets.push_back(value);
}

Session read_session(const std::string& value) {
    const auto doc = json::Doc::parse(value);
    Session s;
    if (!doc || !json_is_object(doc.get())) return s;
    s.access = json::str(doc.get(), {"access"});
    s.refresh = json::str(doc.get(), {"refresh"});
    remember(s.access);
    remember(s.refresh);
    s.client = json::str(doc.get(), {"client"});
    s.user = json::str(doc.get(), {"user"});
    s.login = json::str(doc.get(), {"login"});
    s.display = json::str(doc.get(), {"display"});
    s.avatar = json::str(doc.get(), {"avatar"});
    s.expires = json::num(doc.get(), {"expires"});
    s.scopes = read_scopes(json::at(doc.get(), {"scopes"}));
    if (s.access.empty() || s.refresh.empty() || s.user.empty() || s.client != client_id()) return {};
    return s;
}

std::string serialize(const Session& s) {
    json::Doc doc(json_object());
    for (const auto& [key, value] : {std::pair{"access", s.access}, {"refresh", s.refresh}, {"client", s.client},
                                   {"user", s.user}, {"login", s.login}, {"display", s.display}, {"avatar", s.avatar}})
        json_object_set_new(doc.get(), key, json_string(value.c_str()));
    json_object_set_new(doc.get(), "expires", json_integer(s.expires));
    json_t* scopes = json_array();
    for (const auto& scope : s.scopes) json_array_append_new(scopes, json_string(scope.c_str()));
    json_object_set_new(doc.get(), "scopes", scopes);
    return json::dump(doc.get());
}

void sync_locked() {
    const store::Context owner = store::context();
    if (g_loaded && owner == g_owner) return;
    g_owner = owner;
    g_session = read_session(store::get_str_in_context(owner, SESSION));
    g_loaded = true;
    ++g_version;
    ++g_flow;
    g_flow_device.clear();
    g_validation_pending = false;
    g_next_validation = 0;
}

Snapshot snapshot() {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return {g_session, g_owner, g_version};
}

bool matches_locked(const Snapshot& s) {
    return g_version == s.version && g_owner == s.owner && store::context_current(s.owner);
}

// g_m is never held while the card is written: tick() and the screens take it on the main thread, and a card can take seconds to
// answer. `save` writes to the card, so it's for a worker.
bool forget(const Snapshot& old, bool save = true) {
    {
        std::lock_guard<std::mutex> lk(g_m);
        if (!matches_locked(old)) return false;
        if (!store::set_str_in_context(old.owner, SESSION, "")) return false;
        g_session = {};
        ++g_version;
        ++g_flow;
        g_flow_device.clear();
        g_validation_pending = false;
    }
    if (save) (void)store::save_now_checked();
    return true;
}

// The hourly check of a sign-in that nothing about has changed: there is nothing to write. The end is worked out anew from "seconds
// left" each time, so it can be off by a little. A renewed pair is never the same, so it's always written.
bool same_saved(const Session& a, const Session& b) {
    return a.access == b.access && a.refresh == b.refresh && a.client == b.client && a.user == b.user && a.login == b.login &&
           a.display == b.display && a.avatar == b.avatar && a.scopes == b.scopes && std::abs(a.expires - b.expires) <= 30;
}

bool keep(const Snapshot& old, const Session& s, bool new_account, uint64_t flow = 0) {
    const bool write = new_account || !same_saved(old.session, s);
    if (write) {
        std::lock_guard<std::mutex> lk(g_m);
        if (!matches_locked(old)) return false;
        if (flow && (flow != g_flow || !store::context_current(g_flow_owner))) return false;
        if (!store::set_str_in_context(old.owner, SESSION, serialize(s))) return false;
    }
    // Without g_m (see forget()). Only one of these runs at a time: authorize() and poll() hold g_network_m.
    const bool saved = !write || store::save_now_checked();
    std::lock_guard<std::mutex> lk(g_m);
    // Signed out, or another user or profile, while it was written: what they left is what counts.
    if (!matches_locked(old)) return false;
    if (!saved) {
        // A rotated refresh credential must not be reported as saved when the SD save failed.
        (void)store::set_str_in_context(old.owner, SESSION, "");
        g_session = {};
        ++g_version;
        g_validation_pending = false;
        return false;
    }
    g_session = s;
    if (new_account) {
        ++g_version;
        ++g_flow;
        g_flow_device.clear();
        g_validation_pending = false;
    }
    return true;
}

bool cancelled(const std::shared_ptr<std::atomic<bool>>& alive) { return alive && !alive->load(); }

http::Response oauth(const char* endpoint, const std::string& form = "", const std::string& access = "",
                     const std::shared_ptr<std::atomic<bool>>& alive = {}, bool* started = nullptr) {
    if (started) *started = false;
    if (cancelled(alive)) { http::Response r; r.error = tr("The request was cancelled."); return r; }
    if (http::paused()) { http::Response r; r.error = "Network paused"; return r; }
    http::Request r;
    r.url = std::string(OAUTH) + endpoint;
    r.timeout = 15;
    r.max_bytes = 128 * 1024;
    r.require_tls = true;
    r.private_url = true;
    r.follow_redirects = false;
    if (!form.empty()) {
        r.method = "POST";
        r.body = form;
        r.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
    }
    if (!access.empty()) r.headers.emplace_back("Authorization", "OAuth " + access);
    if (alive) r.keep_going = [alive](double) { return alive->load(); };
    if (started) *started = true;
    auto response = http::perform(r);
    // core/http returns this internal error only before it creates a transfer.
    if (started && response.status == 0 && response.error == "Network paused") *started = false;
    return response;
}

std::string service_error(const http::Response& r) {
    if (!r.error.empty()) return tr("Couldn't reach Twitch. Try again.");
    if (r.status == 429) return tr("Twitch asked us to wait. Try again shortly.");
    return util::fmt(tr("Twitch answered %ld. Try again."), r.status);
}

bool has_scope(json_t* scopes) {
    if (!json_is_array(scopes)) return false;
    for (size_t i = 0; i < json_array_size(scopes); ++i)
        if (json::str(json_array_get(scopes, i)) == SCOPE) return true;
    return false;
}

// Successful validation binds credentials to this application's client and the expected user.
bool validate(Session& s, std::string& error, bool& invalid, const std::shared_ptr<std::atomic<bool>>& alive = {}) {
    const auto r = oauth("validate", "", s.access, alive);
    invalid = r.status == 401;
    if (!r.ok()) {
        error = invalid ? tr("Your Twitch sign-in ended. Sign in again.") : service_error(r);
        return false;
    }
    const auto doc = json::Doc::parse(r.body);
    const std::string user = json::str(doc.get(), {"user_id"});
    const int64_t expires = json::num(doc.get(), {"expires_in"}, -1);
    if (!doc || json::str(doc.get(), {"client_id"}) != s.client || user.empty() ||
        (!s.user.empty() && user != s.user) || !has_scope(json::at(doc.get(), {"scopes"})) || expires <= 0) {
        invalid = true;
        error = tr("Twitch couldn't verify this sign-in. Sign in again.");
        return false;
    }
    s.user = user;
    s.login = json::str(doc.get(), {"login"});
    s.scopes = read_scopes(json::at(doc.get(), {"scopes"}));
    s.expires = util::unix_time() + expires;
    s.validated = util::now_seconds();
    return true;
}

void fetch_profile(Session& s) {
    http::Request r;
    r.url = "https://api.twitch.tv/helix/users";
    r.headers = {{"Client-Id", s.client}, {"Authorization", "Bearer " + s.access}};
    r.require_tls = true;
    r.private_url = true;
    r.follow_redirects = false;
    r.timeout = 10;
    r.max_bytes = 128 * 1024;
    const auto response = http::perform(r);
    if (!response.ok()) return;
    const auto doc = json::Doc::parse(response.body);
    json_t* user = json::at(doc.get(), {"data", 0});
    if (json::str(user, {"id"}) != s.user) return;
    s.display = json::str(user, {"display_name"});
    const std::string image = json::str(user, {"profile_image_url"});
    if (util::starts_with(image, "https://")) s.avatar = image;
}

bool valid_flow_locked(const Code& code) {
    return code.generation == g_flow && code.enable_chat == g_flow_chat && !g_flow_device.empty() && code.device_code == g_flow_device &&
           g_owner == g_flow_owner && store::context_current(g_flow_owner);
}

}  // namespace

std::string client_id() {
    const std::string configured = util::env_or("COFFEEFLIX_TWITCH_CLIENT_ID", COFFEEFLIX_TWITCH_CLIENT_ID);
    if (!configured.empty()) return configured;
    static std::once_flag once;
    static std::string bundled;
    std::call_once(once, [] {
        std::string value;
        if (util::read_file(platform::content_dir() + "/twitch-client-id.txt", value) && value.size() <= 256)
            bundled = util::trim(value);
    });
    return bundled;
}

bool configured() {
    const std::string id = client_id();
    if (id.size() < 6 || id.size() > 128 || id == "kimne78kx3ncx6brgo4mv6wki5h1ko") return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '-'; });
}

Code request_code(bool enable_chat) {
    Code c;
    c.enable_chat = enable_chat;
    if (!configured()) {
        c.error = tr("Twitch sign-in isn't available in this build yet.");
        return c;
    }
    store::Context owner;
    {
        std::lock_guard<std::mutex> lk(g_m);
        sync_locked();
        c.generation = ++g_flow;
        owner = g_flow_owner = g_owner;
        g_flow_chat = enable_chat;
        g_flow_device.clear();
    }
    const std::string scopes = enable_chat ? std::string(SCOPE) + " " + CHAT_READ + " " + CHAT_EDIT + " " + EMOTES_READ : SCOPE;
    const auto r = oauth("device", "client_id=" + util::url_encode(client_id()) + "&scopes=" + util::url_encode(scopes));
    const auto doc = json::Doc::parse(r.body);
    c.device_code = json::str(doc.get(), {"device_code"});
    c.user_code = json::str(doc.get(), {"user_code"});
    remember(c.device_code);
    remember(c.user_code);
    c.url = json::str(doc.get(), {"verification_uri"});
    const int64_t interval = json::num(doc.get(), {"interval"}, 5);
    const int64_t expiry = json::num(doc.get(), {"expires_in"});
    const bool url_ok = c.url == "https://www.twitch.tv/activate" ||
                        util::starts_with(c.url, "https://www.twitch.tv/activate?");
    c.ok = r.ok() && !c.device_code.empty() && !c.user_code.empty() && c.device_code.size() < 4096 &&
           c.user_code.size() <= 128 && url_ok && interval > 0 && interval <= 300 && expiry > 0 && expiry <= 3600;
    std::lock_guard<std::mutex> lk(g_m);
    if (c.generation != g_flow || !store::context_current(owner)) {
        c.ok = false;
        c.error = tr("Sign-in was cancelled.");
    } else if (c.ok) {
        c.interval = (int)interval;
        c.expires_in = (int)expiry;
        g_flow_device = c.device_code;
        g_flow_expires = util::now_seconds() + expiry;
    } else {
        c.error = r.ok() ? tr("Twitch sent an unexpected sign-in response.") : service_error(r);
    }
    return c;
}

Poll poll(const Code& code, int& interval, std::string& error) {
    std::lock_guard<std::mutex> network(g_network_m);
    Snapshot old;
    {
        std::lock_guard<std::mutex> lk(g_m);
        sync_locked();
        if (!valid_flow_locked(code)) {
            error = tr("Sign-in was cancelled.");
            return FAILED;
        }
        if (util::now_seconds() >= g_flow_expires) {
            error = tr("The code ran out of time. Get a new code.");
            return FAILED;
        }
        old = {g_session, g_owner, g_version};
    }
    const auto r = oauth("token", "client_id=" + util::url_encode(client_id()) + "&device_code=" +
                                    util::url_encode(code.device_code) + "&grant_type=" +
                                    util::url_encode("urn:ietf:params:oauth:grant-type:device_code"));
    const auto doc = json::Doc::parse(r.body);
    std::string why = json::str(doc.get(), {"error"});
    if (why.empty()) why = json::str(doc.get(), {"message"});
    {
        std::lock_guard<std::mutex> lk(g_m);
        if (!valid_flow_locked(code)) {
            error = tr("Sign-in was cancelled.");
            return FAILED;
        }
    }
    if (why == "authorization_pending") return WAITING;
    if (why == "slow_down" || r.status == 429) {
        interval = std::min(300, std::max(code.interval, interval) + 5);
        return WAITING;
    }
    // HTTP errors also populate Response.error. Only transport/5xx failures are
    // retryable here; a provider's terminal 400 (denied/expired/invalid code) is not.
    if (r.status == 0 || r.status >= 500 || (!r.error.empty() && r.status < 400)) return WAITING;
    if (!r.ok()) {
        error = why == "expired_token" ? tr("The code ran out of time. Get a new code.") :
                why == "access_denied" ? tr("Sign-in was cancelled on the other device.") : service_error(r);
        return FAILED;
    }
    Session s;
    s.client = client_id();
    s.access = json::str(doc.get(), {"access_token"});
    s.refresh = json::str(doc.get(), {"refresh_token"});
    remember(s.access);
    remember(s.refresh);
    if (s.access.empty() || s.refresh.empty()) {
        error = tr("Twitch sent an unexpected sign-in response.");
        return FAILED;
    }
    bool invalid = false;
    if (!validate(s, error, invalid)) return FAILED;
    if (code.enable_chat && (!includes_scope(s.scopes, CHAT_READ) || !includes_scope(s.scopes, CHAT_EDIT))) {
        error = tr("Twitch didn't grant chat access. Your previous sign-in is unchanged.");
        return FAILED;
    }
    fetch_profile(s);
    if (!keep(old, s, true, code.generation)) {
        error = tr("Couldn't save the Twitch sign-in. Try signing in again.");
        return FAILED;
    }
    return SIGNED_IN;
}

void cancel_sign_in() {
    std::lock_guard<std::mutex> lk(g_m);
    ++g_flow;
    g_flow_device.clear();
}

Auth authorize(bool renew, std::string& error, const std::shared_ptr<std::atomic<bool>>& alive) {
    std::lock_guard<std::mutex> network(g_network_m);
    // Check after taking the shared network mutex: a caller may have waited here
    // while the app/profile closed and HTTP's global cancel round advanced.
    if (cancelled(alive)) { error = tr("The request was cancelled."); return {}; }
    if (http::paused()) { error = tr("The network is paused. Try again when it resumes."); return {}; }
    Snapshot old = snapshot();
    Session s = old.session;
    if (!configured() || s.refresh.empty()) {
        error = tr("Sign in to Twitch to see your followed channels.");
        return {};
    }
    if (renew || s.expires <= util::unix_time() + 60) {
        bool started = false;
        const auto r = oauth("token", "client_id=" + util::url_encode(s.client) + "&refresh_token=" +
                                       util::url_encode(s.refresh) + "&grant_type=refresh_token", "", alive, &started);
        if (!started) {
            error = cancelled(alive) ? tr("The request was cancelled.") : tr("The network is paused. Try again when it resumes.");
            return {};
        }
        const auto doc = json::Doc::parse(r.body);
        const std::string access = json::str(doc.get(), {"access_token"});
        const std::string refresh = json::str(doc.get(), {"refresh_token"});
        remember(access);
        remember(refresh);
        if (r.status == 429) {
            error = tr("Twitch asked us to wait. Try again shortly.");
            return {};
        }
        if (r.not_sent() || (r.status >= 500 && r.status <= 599)) {
            // No network yet (the app starts before the Wi-Fi may be up, and after the console wakes), or Twitch had a fault
            // of its own: nothing was consumed, so the sign-in stays and the next try renews it.
            error = tr("Couldn't reach Twitch. Try again shortly.");
            return {};
        }
        if (!r.ok() || access.empty() || refresh.empty()) {
            // A refresh that was sent and went unanswered (a timeout) may already have consumed the one-use credential. Do
            // not replay it.
            forget(old);
            error = tr("Your Twitch sign-in needs to be renewed. Sign in again.");
            return {};
        }
        s.access = access;
        s.refresh = refresh;
        s.expires = util::unix_time() + std::max<int64_t>(1, json::num(doc.get(), {"expires_in"}, 1));
        s.validated = 0;
        // Save the rotated pair even if the subsequent validation has a transient network failure.
        if (!keep(old, s, false)) {
            error = tr("Couldn't save the Twitch sign-in. Sign in again.");
            return {};
        }
        // The rotated pair is durable even if its caller closed just after the
        // response. Never replay the consumed old refresh or begin another call.
        if (cancelled(alive)) { error = tr("The request was cancelled."); return {}; }
    }
    if (s.validated == 0 || util::now_seconds() - s.validated >= 3600) {
        bool invalid = false;
        if (!validate(s, error, invalid, alive)) {
            if (invalid) forget(old);
            return {};
        }
        if (!keep(old, s, false)) {
            error = tr("Your Twitch account changed. Try again.");
            return {};
        }
    }
    if (cancelled(alive)) { error = tr("The request was cancelled."); return {}; }
    std::lock_guard<std::mutex> lk(g_m);
    if (!matches_locked(old)) {
        error = tr("Your Twitch account changed. Try again.");
        return {};
    }
    return {s.access, s.client, s.user, g_version, s.login, s.scopes};
}

Auth authorize(bool renew, std::string& error) { return authorize(renew, error, {}); }

Auth authorize_chat(bool renew, std::string& error, std::shared_ptr<std::atomic<bool>> alive) {
    auto auth = authorize(renew, error, alive);
    if (auth.access.empty()) return {};
    if (auth.login.empty() || !includes_scope(auth.scopes, CHAT_READ) || !includes_scope(auth.scopes, CHAT_EDIT)) {
        error = tr("Reconnect Twitch to enable chat. Your followed channels stay available.");
        return {};
    }
    return auth;
}

bool can_chat() {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return !g_session.refresh.empty() && includes_scope(g_session.scopes, CHAT_READ) && includes_scope(g_session.scopes, CHAT_EDIT);
}
bool chat_authorization_needed() { return signed_in() && !can_chat(); }

bool current(const Auth& auth) {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return auth.generation == g_version && !auth.access.empty() && auth.access == g_session.access &&
           auth.user == g_session.user && auth.client == g_session.client;
}

void reject(const Auth& auth) {
    const Snapshot old = snapshot();
    if (old.version == auth.generation && old.session.access == auth.access) (void)forget(old);
}

std::string access_token(bool renew, std::string& error) { return authorize(renew, error).access; }
std::vector<std::string> secrets() {
    std::lock_guard<std::mutex> lk(g_secrets_m);
    return g_secrets;
}
bool signed_in() {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return !g_session.refresh.empty();
}
std::string name() {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return !g_session.display.empty() ? g_session.display : !g_session.login.empty() ? g_session.login : tr("Twitch account");
}
std::string photo() {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return g_session.avatar;
}
std::string login() {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return g_session.refresh.empty() ? "" : g_session.login;
}
std::string user_id() {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return g_session.refresh.empty() ? "" : g_session.user;
}
int version() {
    std::lock_guard<std::mutex> lk(g_m);
    sync_locked();
    return (int)g_version;
}
void reload() {
    std::lock_guard<std::mutex> lk(g_m);
    g_loaded = false;
    sync_locked();
}

void tick() {
    uint64_t version;
    {
        std::lock_guard<std::mutex> lk(g_m);
        sync_locked();
        const double now = util::now_seconds();
        if (g_session.refresh.empty() || g_validation_pending || now < g_next_validation ||
            (g_session.validated != 0 && now - g_session.validated < 3600 && g_session.expires > util::unix_time() + 60)) return;
        g_validation_pending = true;
        g_next_validation = now + 60;
        version = g_version;
    }
    tasks::submit(tasks::API, [version]() -> std::function<void()> {
        std::string error;
        (void)authorize(false, error);
        return [version] {
            std::lock_guard<std::mutex> lk(g_m);
            if (version == g_version) g_validation_pending = false;
        };
    });
}

void sign_out() {
    const Snapshot old = snapshot();
    if (!forget(old, false)) return;
    const Session s = old.session;
    tasks::submit(tasks::API, [s]() -> std::function<void()> {
        (void)store::save_now_checked();
        if (!s.access.empty())
            (void)oauth("revoke", "client_id=" + util::url_encode(s.client) + "&token=" + util::url_encode(s.access));
        return nullptr;
    });
}

}  // namespace twitch_account
