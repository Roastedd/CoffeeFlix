#include "services/twitch_chat.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <charconv>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "core/cpu.hpp"
#include "core/http.hpp"
#include "core/i18n.hpp"
#include "core/util.hpp"
#include "services/twitch_account.hpp"
#include "services/twitch_irc.hpp"
#include "logger/logger.hpp"

namespace twitch_chat {
namespace {

// CONNECT_ONLY=1 establishes verified TLS without an HTTP request. The fixed
// endpoint is Twitch's documented IRC TLS service, never a media/redirect host.
constexpr const char* IRC_URL = "https://irc.chat.twitch.tv:6697";
constexpr double SERVER_TIMEOUT = 360;
struct Outgoing { std::string text, reply; };

class Manager {
public:
    ~Manager() {
        shutdown();
        // A false shutdown result requires retaining the shared runtime. Do
        // not destroy this manager beneath a worker if a caller misses that
        // contract; normal app close already reaps it before runtime teardown.
        if (thread_.joinable()) thread_.join();
    }
    void start(std::string channel) {
        for (char& c : channel) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        const int account = twitch_account::version();
        std::lock_guard<std::mutex> lk(m_);
        if (quitting_ && thread_.joinable()) return;  // a timed-out close still owns this worker
        if (!irc::valid_login(channel)) {
            if (alive_) alive_->store(false);
            ++generation_; desired_.clear(); outgoing_.clear(); writable_ = false;
            model_.reset(""); state_ = FAILED; error_ = tr("This channel has no valid chat address."); ++revision_;
            cv_.notify_all(); return;
        }
        if (desired_ == channel && requested_account_ == account && state_ != FAILED && state_ != STOPPED) return;
        desired_ = std::move(channel); requested_account_ = account;
        if (alive_) alive_->store(false);
        alive_ = std::make_shared<std::atomic<bool>>(true);
        ++generation_; outgoing_.clear(); model_.reset(desired_); writable_ = false;
        state_ = CONNECTING; error_.clear(); ++revision_;
        if (!thread_.joinable()) { quitting_ = false; finished_ = false; thread_ = std::thread(&Manager::run, this); }
        cv_.notify_all();
    }
    void retry() {
        const int account = twitch_account::version();
        std::lock_guard<std::mutex> lk(m_);
        if (quitting_ || desired_.empty()) return;
        if (alive_) alive_->store(false);
        alive_ = std::make_shared<std::atomic<bool>>(true);
        requested_account_ = account; ++generation_; outgoing_.clear(); writable_ = false;
        model_.clear_notice(); state_ = CONNECTING; error_.clear(); ++revision_;
        cv_.notify_all();
    }
    void stop() {
        std::lock_guard<std::mutex> lk(m_);
        if (alive_) alive_->store(false);
        ++generation_; desired_.clear(); outgoing_.clear(); writable_ = false;
        model_.reset(""); state_ = STOPPED; error_.clear(); ++revision_;
        cv_.notify_all();
    }
    bool shutdown(int wait_ms = 3000) {
        {
            std::unique_lock<std::mutex> lk(m_);
            if (alive_) alive_->store(false);
            quitting_ = true; ++generation_; desired_.clear(); outgoing_.clear(); writable_ = false;
            state_ = STOPPED; error_.clear(); model_.reset(""); ++revision_;
            cv_.notify_all();
            if (!thread_.joinable()) return true;
            // curl with a synchronous resolver can stay inside DNS despite
            // NOSIGNAL/timeouts/progress cancellation. Authorization can also
            // be waiting in HTTP. Preserve ownership if either has not returned:
            // the app must keep the runtime alive and retry (its exit watchdog
            // can end a stuck process without running destructors).
            if (!cv_.wait_for(lk, std::chrono::milliseconds(std::max(wait_ms, 0)), [&] { return finished_; }))
                return false;
        }
        thread_.join();
        return true;
    }
    uint64_t revision() { std::lock_guard<std::mutex> lk(m_); return revision_; }
    bool snapshot(Snapshot& out) {
        std::lock_guard<std::mutex> lk(m_);
        if (out.revision == revision_) return false;
        out.revision = revision_; out.state = state_; out.channel = desired_; out.error = error_;
        out.writable = writable_ && outgoing_.empty() && !http::paused(); out.room = model_.room();
        out.messages.assign(model_.messages().begin(), model_.messages().end());
        return true;
    }
    bool send(std::string text, std::string& error, const std::string& reply) {
        if (http::paused()) { error = tr("The network is paused. Chat will reconnect when it resumes."); return false; }
        const int account = twitch_account::version();
        for (unsigned char c : text) if (c < 32 || c == 127) {
            error = tr("Chat messages cannot contain line breaks or control characters."); return false;
        }
        text = util::trim(text);
        std::lock_guard<std::mutex> lk(m_);
        if (!writable_ || state_ != CONNECTED || requested_account_ != account) {
            error = tr("Chat is not ready to send. Reconnect and try again."); return false;
        }
        if (!irc::valid_message(text, desired_, reply)) {
            error = tr("The message is empty, too long, or contains unsupported characters."); return false;
        }
        if (!outgoing_.empty()) { error = tr("Wait for your previous message to send."); return false; }
        const double now = util::now_seconds();
        while (!sent_.empty() && now - sent_.front() >= 30) sent_.pop_front();
        const double interval = std::max(1.6, double(model_.room().slow_seconds));
        if (sent_.size() >= 20 || (!sent_.empty() && now - sent_.back() < interval)) {
            error = tr("Please wait before sending another chat message."); return false;
        }
        sent_.push_back(now); outgoing_.push_back({std::move(text), reply});
        model_.clear_notice(); error_.clear(); ++revision_; cv_.notify_all();
        return true;
    }

private:
    bool current(uint64_t generation) {
        std::lock_guard<std::mutex> lk(m_);
        return !quitting_ && generation_ == generation && !desired_.empty();
    }
    bool wait(uint64_t generation, std::chrono::milliseconds length) {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait_for(lk, length, [&] { return quitting_ || generation != generation_ || desired_.empty(); });
        return !quitting_ && generation == generation_ && !desired_.empty();
    }
    void state(uint64_t generation, State state, const std::string& error = "", bool writable = false) {
        std::lock_guard<std::mutex> lk(m_);
        if (generation != generation_ || quitting_) return;
        if (state_ == state && error_ == error && writable_ == writable && (writable || outgoing_.empty())) return;
        state_ = state; error_ = error; writable_ = writable;
        if (!writable) outgoing_.clear();
        if (state == CONNECTED) model_.clear_notice();
        ++revision_;
        if (state == CONNECTED) log_message(LOG_OK, "TwitchChat", "Connected; authenticated chat is ready");
    }
    struct Progress { Manager* manager; uint64_t generation; };
    static int progress(void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        auto* data = static_cast<Progress*>(p);
        return data->manager->current(data->generation) && !http::paused() ? 0 : 1;
    }
    CURL* connect(uint64_t generation) {
        if (http::paused() || http::offline()) return nullptr;
        CURL* curl = curl_easy_init();
        if (!curl) return nullptr;
        Progress p{this, generation};
        curl_easy_setopt(curl, CURLOPT_URL, IRC_URL);
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
        curl_easy_setopt(curl, CURLOPT_PROXY, "");
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_CAINFO, http::ca_bundle().c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &p);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        const CURLcode result = curl_easy_perform(curl);
        // The progress data lives only during setup. send/recv below are explicit
        // nonblocking calls and perform their own generation/account checks.
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, nullptr);
        if (result != CURLE_OK || !current(generation)) {
            if (result != CURLE_OK && current(generation) && !http::paused())
                log_message(LOG_WARNING, "TwitchChat", "TLS connection setup failed (curl %d)", int(result));
            curl_easy_cleanup(curl); return nullptr;
        }
        return curl;
    }
    bool write(CURL* curl, const std::string& line, uint64_t generation, const twitch_account::Auth& auth) {
        size_t sent = 0;
        const double deadline = util::now_seconds() + 8;
        while (sent < line.size()) {
            if (!current(generation) || !twitch_account::current(auth) || http::paused() || util::now_seconds() >= deadline) return false;
            size_t moved = 0;
            const CURLcode r = curl_easy_send(curl, line.data() + sent, line.size() - sent, &moved);
            if (r == CURLE_AGAIN) { if (!wait(generation, std::chrono::milliseconds(25))) return false; continue; }
            if (r != CURLE_OK || moved == 0 || moved > line.size() - sent) return false;
            sent += moved;
        }
        return true;
    }
    enum Result { LOST, JOIN_TIMEOUT, RECEIVE_TIMEOUT, SERVER_RECONNECT, REAUTHENTICATE, STALE, CHANNEL_REJECTED };
    Result serve(CURL* curl, uint64_t generation, const std::string& channel, const twitch_account::Auth& auth, bool& ready) {
        // No membership capability: joining/leaving viewers would generate large
        // amounts of metadata that this one-channel watch client does not use.
        if (!write(curl, "CAP REQ :twitch.tv/tags twitch.tv/commands\r\n", generation, auth) ||
            !write(curl, "PASS oauth:" + auth.access + "\r\n", generation, auth) ||
            !write(curl, "NICK " + auth.login + "\r\n", generation, auth)) return LOST;
        irc::Framer framer;
        bool joined = false, reconnect = false, server_reconnect = false, auth_failed = false, rejected = false;
        double received = util::now_seconds(), started = received;
        double blocked_until = 0;
        while (current(generation) && twitch_account::current(auth) && !http::paused()) {
            bool got_data = false;
            // Bound work per iteration, even if a large channel is continuously busy.
            for (int reads = 0; reads < 16; ++reads) {
                if (http::paused()) return STALE;
                char bytes[4096]; size_t count = 0;
                const CURLcode result = curl_easy_recv(curl, bytes, sizeof(bytes), &count);
                if (result == CURLE_AGAIN) break;
                if (result != CURLE_OK || count == 0 || count > sizeof(bytes)) return LOST;
                got_data = true; received = util::now_seconds();
                framer.feed(std::string_view(bytes, count), [&](std::string_view bytes) {
                    irc::Line line;
                    if (!irc::parse(bytes, line)) return;
                    irc::Event event;
                    {
                        std::lock_guard<std::mutex> lk(m_);
                        if (generation != generation_ || quitting_) return;
                        event = model_.consume(line);
                        if (event.changed) { error_ = model_.notice(); ++revision_; }
                        const auto target = line.tags.find("target-user-id");
                        if (line.command == "CLEARCHAT" && target != line.tags.end() && target->second == auth.user) {
                            const auto duration = line.tags.find("ban-duration");
                            // A permanent ban has no duration. Unknown/malformed timeouts
                            // stay read-only until the next explicit reconnect.
                            int seconds = 0;
                            if (duration != line.tags.end()) {
                                const auto& value = duration->second;
                                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), seconds);
                                if (parsed.ec != std::errc() || parsed.ptr != value.data() + value.size()) seconds = 0;
                            }
                            blocked_until = seconds > 0 ? util::now_seconds() + std::min(seconds, 31536000) : -1;
                            writable_ = false; outgoing_.clear(); ++revision_;
                        }
                    }
                    if (!event.reply.empty() && !write(curl, event.reply, generation, auth)) reconnect = true;
                    if (event.welcome && !joined) {
                        joined = true;
                        if (!write(curl, "JOIN #" + channel + "\r\n", generation, auth)) reconnect = true;
                    }
                    if (event.ready && !ready) { ready = true; state(generation, CONNECTED, "", true); }
                    if (event.restricted && ready) {
                        std::lock_guard<std::mutex> lk(m_);
                        if (generation == generation_) { blocked_until = -1; writable_ = false; outgoing_.clear(); ++revision_; }
                    }
                    rejected = rejected || event.channel_unavailable || (event.restricted && !ready);
                    server_reconnect = server_reconnect || event.reconnect;
                    reconnect = reconnect || event.reconnect;
                    auth_failed = auth_failed || event.authentication_failed;
                });
                if (reconnect || auth_failed || rejected || !current(generation) || !twitch_account::current(auth)) break;
            }
            if (auth_failed) return REAUTHENTICATE;
            if (rejected) return CHANNEL_REJECTED;
            if (reconnect) return server_reconnect ? SERVER_RECONNECT : LOST;
            if (!ready && util::now_seconds() - started >= 20) return JOIN_TIMEOUT;
            if (util::now_seconds() - received >= SERVER_TIMEOUT) return RECEIVE_TIMEOUT;
            if (!current(generation) || !twitch_account::current(auth)) return STALE;
            if (blocked_until > 0 && util::now_seconds() >= blocked_until) { blocked_until = 0; state(generation, CONNECTED, "", ready); }
            Outgoing pending;
            {
                std::lock_guard<std::mutex> lk(m_);
                if (generation == generation_ && ready && writable_ && !outgoing_.empty()) pending = outgoing_.front();
            }
            if (!pending.text.empty()) {
                if (!write(curl, irc::wire_message(channel, pending.text, pending.reply), generation, auth)) return LOST;
                std::lock_guard<std::mutex> lk(m_);
                if (generation == generation_ && !quitting_) {
                    if (!outgoing_.empty()) outgoing_.pop_front();
                    model_.local_echo(auth.login, auth.user, pending.text, pending.reply); ++revision_;
                }
            }
            if (!wait(generation, std::chrono::milliseconds(got_data ? 10 : 100))) return STALE;
        }
        return STALE;
    }
    void run() {
        run_loop();
        { std::lock_guard<std::mutex> lk(m_); finished_ = true; }
        cv_.notify_all();
    }
    void run_loop() {
        cpu::ThreadTag tag("twitch-chat");
        for (;;) {
            uint64_t generation;
            std::string channel;
            std::shared_ptr<std::atomic<bool>> alive;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait(lk, [&] { return quitting_ || !desired_.empty(); });
                if (quitting_) return;
                generation = generation_; channel = desired_; alive = alive_;
            }
            int delay = 1;
            bool renew = false, renewed = false;
            while (current(generation)) {
                if (http::paused()) {
                    state(generation, RECONNECTING, tr("The network is paused. Chat will reconnect when it resumes."));
                    if (!wait(generation, std::chrono::milliseconds(250))) break;
                    continue;
                }
                int expected_account;
                { std::lock_guard<std::mutex> lk(m_); expected_account = requested_account_; }
                if (twitch_account::version() != expected_account) {
                    state(generation, SIGN_IN_REQUIRED, tr("Your Twitch account changed. Open chat again to reconnect."));
                    std::unique_lock<std::mutex> lk(m_);
                    model_.reset(desired_); ++revision_;
                    cv_.wait(lk, [&] { return quitting_ || generation_ != generation; });
                    break;
                }
                std::string error;
                auto auth = twitch_account::authorize_chat(renew, error, alive);
                renew = false;
                if (!current(generation)) break;
                if (!auth.access.empty() && (auth.generation != uint64_t(expected_account) || !irc::valid_login(auth.login))) {
                    state(generation, SIGN_IN_REQUIRED, tr("Your Twitch account changed. Open chat again to reconnect."));
                    std::unique_lock<std::mutex> lk(m_);
                    model_.reset(desired_); ++revision_;
                    cv_.wait(lk, [&] { return quitting_ || generation_ != generation; });
                    break;
                }
                if (auth.access.empty()) {
                    log_message(LOG_WARNING, "TwitchChat", "No chat authorization: %s", error.c_str());
                    const bool missing = !twitch_account::signed_in();
                    const bool permission = twitch_account::chat_authorization_needed();
                    state(generation, missing ? SIGN_IN_REQUIRED : permission ? CHAT_PERMISSION_REQUIRED : RECONNECTING, error);
                    if (missing || permission) {
                        std::unique_lock<std::mutex> lk(m_);
                        cv_.wait(lk, [&] { return quitting_ || generation_ != generation; });
                        break;
                    }
                } else {
                    state(generation, delay == 1 ? CONNECTING : RECONNECTING);
                    CURL* curl = connect(generation);
                    if (!curl) log_message(LOG_WARNING, "TwitchChat", "Could not set up the chat connection");
                    if (curl) {
                        const auto up_since = std::chrono::steady_clock::now();
                        bool ready = false;
                        const Result result = serve(curl, generation, channel, auth, ready);
                        curl_easy_cleanup(curl);
                        const double up = std::chrono::duration<double>(std::chrono::steady_clock::now() - up_since).count();
                        if (!current(generation)) break;
                        log_message(LOG_OK, "TwitchChat", "The chat connection ended after %.0f s: %s", up,
                                    result == LOST ? "transport lost or closed" : result == JOIN_TIMEOUT ? "joining chat timed out"
                                    : result == RECEIVE_TIMEOUT ? "nothing arrived for too long" : result == SERVER_RECONNECT ? "Twitch requested reconnect"
                                    : result == STALE ? "account changed or network paused"
                                    : result == REAUTHENTICATE ? "Twitch asked for a new login" : "the channel refused it");
                        if (ready) delay = 1;  // an authenticated join restores the short retry wait
                        if (result == CHANNEL_REJECTED) {
                            std::string notice;
                            { std::lock_guard<std::mutex> lk(m_); notice = model_.notice(); }
                            state(generation, FAILED, notice.empty() ? tr("Twitch does not allow joining this channel's chat.") : notice);
                            std::unique_lock<std::mutex> lk(m_);
                            cv_.wait(lk, [&] { return quitting_ || generation_ != generation; });
                            break;
                        }
                        if (result == REAUTHENTICATE) {
                            if (!renewed) { renewed = true; renew = true; continue; }
                            state(generation, CHAT_PERMISSION_REQUIRED, tr("Twitch refused chat access. Reconnect your account to try again."));
                            std::unique_lock<std::mutex> lk(m_);
                            cv_.wait(lk, [&] { return quitting_ || generation_ != generation; });
                            break;
                        }
                    }
                    if (!current(generation)) break;
                    state(generation, RECONNECTING, tr("Chat disconnected. Reconnecting\xE2\x80\xA6"));
                }
                if (!wait(generation, std::chrono::seconds(delay))) break;
                delay = std::min(delay * 2, 30);
            }
        }
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::thread thread_;
    std::shared_ptr<std::atomic<bool>> alive_;
    uint64_t generation_ = 0, revision_ = 1;
    std::string desired_, error_;
    int requested_account_ = -1;
    State state_ = STOPPED;
    bool quitting_ = false, writable_ = false;
    bool finished_ = false;  // under m_; join still waits for the final notify/return
    irc::Model model_;
    std::deque<Outgoing> outgoing_;
    std::deque<double> sent_;
};

Manager& manager() { static Manager m; return m; }
}  // namespace

void start(const std::string& channel) { manager().start(channel); }
void retry() { manager().retry(); }
void stop() { manager().stop(); }
bool shutdown(int wait_ms) { return manager().shutdown(wait_ms); }
uint64_t revision() { return manager().revision(); }
bool snapshot(Snapshot& out) { return manager().snapshot(out); }
bool send(const std::string& text, std::string& error, const std::string& reply) { return manager().send(text, error, reply); }

}  // namespace twitch_chat
