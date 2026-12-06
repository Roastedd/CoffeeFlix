// Internet radio via the community radio-browser.info directory.
#pragma once

#include <string>
#include <vector>

namespace player { struct Source; }

namespace radio {

struct Station {
    std::string uuid, name, url, favicon, country, countrycode, tags, codec, homepage;
    int bitrate = 0, votes = 0;
    bool hls = false;
};

struct List {
    std::vector<Station> items;
    bool ok = false;
    std::string error;
};

List top(int limit = 40);
List by_country(const std::string& country_code, int limit = 40);
List by_tag(const std::string& tag, int limit = 40);
List search(const std::string& query, int limit = 60);
// Stations of the app itself that the directory does not have (with the logo that comes with the app): found by search, and in
// the list of their country. Never in a kids profile.
const std::vector<Station>& built_in();
// The BBC's local radio stations and nations' stations (not in the directory), from the BBC's own simulcast playlists.
const std::vector<Station>& bbc_local();

struct Genre { const char* name; const char* tag; int icon; };  // name: English (N_), tr() it where it's shown
const std::vector<Genre>& genres();

enum class StationSource { LIVE_FEED, RECORDING };
// Anchor publishes a finite recording as well as its live mount. The explicit
// chooser keeps this recording distinct from live radio; other stations are unchanged.
bool has_source_choice(const Station& s);
player::Source make_source(const Station& s, StationSource choice = StationSource::LIVE_FEED);
// Favorites store stations as serialized records.
bool is_favorite(const Station& s);
// The stations played lately, newest first (kept per profile in the store), at most 12.
std::vector<Station> recent();
// The station that is playing now (what make_source() was last given), when the player is playing it.
bool now_playing(Station& out);
// A station of the user's own: a name and the address of its stream (http or https, MP3, AAC, Ogg, or an HLS playlist).
// False, with `error` set, when the address is not one.
bool make_custom(const std::string& name, const std::string& url, Station& out, std::string& error);
bool toggle_favorite(const Station& s);
std::vector<Station> favorites();

// Learned from the stations played and favorited (their genre tags): the "For you" shelf is built from the
// tags played most, skipping favorites. Empty list (ok = true) until something has been played. Blocks on the network.
bool has_taste();
List for_you(int limit = 40);

}  // namespace radio
