// Blocking HTTP client (libcurl). Call from worker threads via tasks::run.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace http {

struct Response;
class Connection;

struct Request {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    long timeout = 20;                         // seconds, whole transfer
    // Gives up on a transfer that got under 1 KB a second for this many seconds (a connection
    // gone quiet) instead of waiting out `timeout`. 0: only the timeout.
    long stall_seconds = 0;
    size_t max_bytes = 32 * 1024 * 1024;       // abort larger responses
    const std::atomic<bool>* cancel = nullptr; // abort when set
    // Asked now and then while the transfer runs (at least once a second), with when the request
    // went out (0 while it is still connecting): false gives up on it, as `cancel` does.
    std::function<bool(double sent_at)> keep_going;
    // Hands the body over as it arrives instead of collecting it in Response::body (the
    // status and headers are already in the response). Return false to stop the transfer.
    std::function<bool(const Response& so_far, const char* data, size_t size)> on_data;
    // Media downloads: new sockets get the socket_setup from init() (large receive buffers).
    bool big_buffers = false;
    // Checks the server's certificate even when set_verify_tls(false), and follows redirects to
    // https only: for what gets installed (app updates).
    bool require_tls = false;
    // Authentication requests must not forward credentials or form bodies to a redirect target.
    bool follow_redirects = true;
    bool private_url = false;                 // configured addon/media URLs may contain credentials
    // Made on this connection rather than one from the shared pool (see Connection).
    Connection* connection = nullptr;
    // On a new connection even when one to the host is open: after giving up on a transfer that
    // went quiet (over HTTP/2 curl would keep the connection it was on).
    bool fresh_connection = false;
    // Goes ahead while the app is in the background or closing (set_background): the developer log's own sending.
    bool background_ok = false;
};

struct Response {
    long status = 0;
    std::string body;
    std::map<std::string, std::string> headers;  // lower-case names
    std::string error;
    std::string effective_url;
    long connects = 0;  // connections the request had to open (0: it reused one)
    long curl_code = 0;  // libcurl's own result when the transfer failed (0: it did not)

    // Cumulative curl timings in seconds (redirects included); zero may mean connection reuse.
    double dns_seconds = 0, connect_seconds = 0, tls_seconds = 0, first_byte_seconds = 0, total_seconds = 0;

    bool ok() const { return error.empty() && status >= 200 && status < 300; }
    // The request did not get as far as the server (no address, no connection, no handshake): nothing was received by it, so
    // whatever it would have used up (a one-use credential) is still there to try again.
    bool not_sent() const { return status == 0 && (curl_code == 6 || curl_code == 7 || curl_code == 35 || curl_code == 60); }
};

// socket_setup, when given, runs on new sockets of big_buffers requests before they connect
// (Wii U buffer sizes).
void init(const std::string& ca_bundle_path, void (*socket_setup)(int fd) = nullptr);
bool shutdown();  // false when a request is still on the way after a second: then nothing was taken down, and it can be asked again
void set_verify_tls(bool verify);
bool verify_tls();
// Ends the transfers in progress now, each failing as cancelled; ones started afterwards go ahead.
// For the app closing: its worker threads wait for the transfers, and not every request can be told.
void cancel_running();
// While paused every request fails at once ("Network paused"): the system asked the app to stop using the network
// (developer option), and it is let go again when the system allows it or the app is back in front.
void set_paused(bool paused);
bool paused();
// The app is in the background (HOME) or closing: requests fail at once ("App in the background") and the ones running end,
// except those with a Connection of their own (the player's stream) or marked background_ok. False when the app is back.
void set_background(bool background);
// The console lost its network connection: requests fail at once, and those on the way end, until it is back. Without this every screen's
// request ran into its timeout, or sat in a name lookup that can't be cancelled, and all the threads there are waited for nothing.
void set_offline(bool offline);
bool offline();  // for what looks names up without going through here
const std::string& ca_bundle();

Response perform(const Request& req);
// Retry-After seconds or HTTP-date; -1 if absent/invalid. Bounded to one day.
double retry_after(const Response& response, int64_t unix_now);

// A connection of one caller's own (a download thread of the player's), apart from the pool the
// other requests share: its next request goes out on the same connection, which nothing else
// can take over in between (and close, for one to another server).
class Connection {
public:
    Connection() = default;
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

private:
    friend Response perform(const Request& req);
    void* curl_ = nullptr;
    unsigned net_round_ = 0;  // which stretch of being online its open connection is from
};

Response get(const std::string& url, std::vector<std::pair<std::string, std::string>> headers = {}, long timeout = 20,
             bool private_url = false);
Response post_json(const std::string& url, const std::string& body,
                   std::vector<std::pair<std::string, std::string>> headers = {}, long timeout = 20);

const char* user_agent();

}  // namespace http
