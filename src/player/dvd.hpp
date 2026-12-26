// A DVD-Video disc as one stream: the film of an ISO image (or of a VIDEO_TS folder), found by reading the
// disc's own tables (the .IFO files), played through FFmpeg's MPEG program stream reader.
//
// Written for CoffeeFlix, with no DVD library (those are GPL). Reads unprotected discs only: a disc with
// copy protection (CSS) would show scrambled data, so it is refused with a message. Menus are not played.
//
// A title's cells are joined in order, and only the first angle of a multi-angle part is kept. Without a choice
// the longest title is played: the film (as most players do).
#pragma once

#include <atomic>
#include <string>
#include <vector>

struct AVDictionary;
struct AVFormatContext;
struct AVIOContext;
struct AVStream;

namespace player {

// The disc in the USB drive (usb_drive.hpp), as a path for the disc reader and the player.
constexpr const char* DVD_DRIVE_PATH = "usb-drive:";

// A picked file that opens a disc: "Name.iso", "Name.iso.001" (an image cut in pieces for FAT32: .001, .002 ...)
// or "VIDEO_TS.IFO" in a VIDEO_TS folder; and DVD_DRIVE_PATH.
bool dvd_is_disc_path(const std::string& path);
// A file on a data disc (a collection of videos and music on a CD or DVD): "usb-drive:/Movies/film.mkv". `inner` is
// the path on the disc ("/Movies/film.mkv"). Not a DVD-Video: the player reads it as any file.
bool disc_file_path(const std::string& url, std::string& inner);
struct DiscEntry {
    std::string name;
    bool dir = false;
    int64_t size = 0;
};
// The folder `dir` ("/" or "/Movies") of a disc (ISO 9660 with Joliet names, or UDF): folders first, then by name.
bool disc_list(const std::string& disc, const std::string& dir, std::vector<DiscEntry>& out, std::string& error);
// A context for the file `file` on the disc, for AVFormatContext::pb (with AVFMT_FLAG_CUSTOM_IO); freed by dvd_io_free().
AVIOContext* disc_file_open(const std::string& disc, const std::string& file, const std::atomic<bool>* abort, std::string& error);
// The disc's own name ("ZOOLANDER"), "" when it has none.
std::string dvd_volume_name(const std::string& path);

// A sample of the film's first 64 sectors. READABLE means no scrambling was found
// in that sample; READ_REFUSED is a platform refusal, not confirmation of CSS.
enum class DiscFilmStatus { NOT_CHECKED, READABLE, SCRAMBLED, READ_REFUSED, UNREADABLE };
DiscFilmStatus dvd_film_status(const std::string& path);
// True only when MPEG scrambling flags were actually observed.
bool dvd_film_protected(const std::string& path);

// A title of a disc, as listed for choosing (episodes, extras).
struct DiscTitle {
    int number = 0;  // counted from 1, in the disc's order (repeats of another title left out)
    double seconds = 0;
    int chapters = 0;
    bool film = false;  // the longest: what plays without a choice
};
// The disc's titles, or none with `error` set. Reads the disc's tables (small files): quick.
std::vector<DiscTitle> dvd_titles(const std::string& path, std::string& error);

// Returns a context to set as AVFormatContext::pb (with AVFMT_FLAG_CUSTOM_IO), or nullptr with `error` set.
// `title`: a DiscTitle::number, 0 for the film. Reads fail with AVERROR_EXIT once *abort is set.
AVIOContext* dvd_io_open(const std::string& path, int title, const std::atomic<bool>* abort, std::string& error);
// For a quick look at a disc (the file list's details, thumbnails): avformat_open_input() on the film, and
// its counterpart that frees the reader too.
int dvd_open_input(AVFormatContext** fmt, const std::string& path, AVDictionary** opts);
void dvd_close_input(AVFormatContext** fmt);
// After the streams are known: puts the length and the audio languages the disc names on `fmt`
// (nothing happens when `fmt` was not opened with dvd_io_open()).
void dvd_io_describe(AVFormatContext* fmt);
// Whether `fmt` reads a disc through dvd_io_open().
bool dvd_io_is(const AVFormatContext* fmt);
// Where the title's chapters start, in seconds (empty: one chapter, or not a disc).
std::vector<double> dvd_io_chapters(const AVFormatContext* fmt);
// The title's subtitles, by the id their stream has in FFmpeg (0x20 + n), with the language the disc names.
// Their streams appear only when their first picture is read, so they are chosen by id.
struct DiscSubtitle {
    int stream_id = 0;
    std::string language;  // "en", or "" when the disc doesn't say
};
std::vector<DiscSubtitle> dvd_io_subtitles(const AVFormatContext* fmt);
// Gives a subtitle stream of the disc the title's colours, before its decoder is opened.
void dvd_io_prepare_subtitle(const AVFormatContext* fmt, AVStream* st);
// Frees a context from dvd_io_open(); anything else (and null) is ignored.
bool dvd_io_free(AVIOContext* pb);  // true: it was one of these, and `pb` is gone

}  // namespace player
