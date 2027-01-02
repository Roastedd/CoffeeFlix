// Folder listings and opening files, shared by the SD card browser (My Media)
// and the network share browser so both behave the same.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "core/tasks.hpp"
#include "player/dvd.hpp"
#include "player/player.hpp"
#include "screens/media_files.hpp"  // Entry, kinds, sorting, subtitle files
#include "screens/widgets.hpp"

namespace screens::media {

int kind_icon(Kind k);

// Grid card for an entry; `service` is where its resume point is kept.
CardInfo entry_card(const Entry& e, const char* service);

// Opens a file the way a file manager would: videos play (resuming, with
// sidecar subtitles), music queues the folder's tracks, photos open the viewer
// on the folder's pictures. `service` keys resume points ("local", "smb") and
// `exists` looks up sidecar files (subtitles, cover art) by path; a video's
// subtitles come from Entry::subs instead when the listing found them. `scope`: the calling screen's, for what
// takes a while to open (a DVD image): it isn't opened any more once that screen is gone.
void open_file(const std::vector<Entry>& siblings, size_t index, const char* service,
               const std::function<bool(const std::string&)>& exists, const tasks::Scope* scope = nullptr);

// A DVD (base.url: an image, VIDEO_TS.IFO or the USB drive): with more than one title worth watching (episodes,
// extras), which to play; else it plays at once. `titles`: the disc's, already read (none: it just plays).
void play_disc(const player::Source& base, std::vector<player::DiscTitle> titles);
// The same with the titles read first, on a worker: a USB disk that has gone to sleep takes up to 30 s to answer.
// Nothing happens if another screen is on top by then.
void play_disc(const player::Source& base, const tasks::Scope* scope);

// The cover picture beside a song (cover.jpg, folder.jpg...), "" when there is none. A folder is asked once,
// however many of its songs are looked up.
class FolderArt {
public:
    explicit FolderArt(std::function<bool(const std::string&)> exists) : exists_(std::move(exists)) {}
    const std::string& of(const std::string& song);

private:
    std::function<bool(const std::string&)> exists_;
    std::map<std::string, std::string> known_;  // by folder
};

}  // namespace screens::media
