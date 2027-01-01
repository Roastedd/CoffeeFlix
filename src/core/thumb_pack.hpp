// The small pictures of photos and videos in My Media, kept in ONE file on the card (thumbs.pack) instead of a file for each:
// a folder with hundreds of small .jpg and .meta files is clutter to look at, slow to list and to copy, and each one is a
// separate card write. The pack is append-only; the index lives in memory, with a copy beside the pack (thumbs.pack.idx)
// so that a start doesn't have to read the header of every picture; when it grows past its limit the newest part is copied to a new file and the rest is dropped. Nothing in it is
// precious: delete the files and the pictures are made again.
//
// A picture is found by a `key` (what it is a picture of: path and size shown) and valid while its `stamp` (what the
// source looked like: its size and date) is the same, so a changed photo is simply written over.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace thumb_pack {

// `max_age_seconds` > 0: a picture made longer ago than that is not given (pictures from a site, which may change, are
// asked for again after a while).
bool get(uint64_t key, uint64_t stamp, std::string& jpg, int64_t max_age_seconds = 0);
void put(uint64_t key, uint64_t stamp, const std::string& jpg);
// "Making a picture of this didn't work" is remembered for a day, so a broken video isn't opened again at every visit.
void put_failure(uint64_t key, uint64_t stamp);
bool failed_recently(uint64_t key, uint64_t stamp);
void forget(uint64_t key);

// Whether My Media shows small pictures at all (Settings > Show thumbnails; on unless turned off). Off: cards show their icon,
// and nothing is read or kept for them.
bool enabled();
void set_enabled(bool on);
// Drops the pictures made more than `days` ago (the ones seen again within a week are kept fresh by get()), so a pack of
// things long since deleted or never looked at again doesn't stay. Called once at start. (Only when they are a fifth of the file or
// more: it means copying the rest.)
void tidy(int days);

// Everything: the file goes away. Waits for whatever is using the file, as all of these do: not for the main thread.
void clear();
// What the pack takes on the card, without waiting for the card: for the main thread. 0 until its index has been read
// (size_known), which tidy() does at start.
uint64_t bytes();
bool size_known();
// How many pictures it holds. Reads the index if need be.
size_t count();
// An older version's thumbs folder (a file for each picture): removed once, its files only.
void remove_old_folder();

// Where it lives and how big it may get (the defaults are the app's data folder, 40 MB and 4000 pictures); for the tests.
void configure(const std::string& path, uint64_t max_bytes, size_t max_entries);

}  // namespace thumb_pack
