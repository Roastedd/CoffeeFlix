// Chapters and timestamps of a YouTube video, read from text.
//
// YouTube's own rule for chapters in a description: a list of timestamps, the first at 0:00, at least three, in order,
// each chapter at least ten seconds long, one per line, the time first ("0:00 Intro", "1:02:30 - The end"). The playback
// clients' answers carry the description but not YouTube's own list of chapters, so the list is read from the text the
// same way. A comment saying "see 4:12" gets a jump to that time the same way (find_stamps).
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace youtube {

// A time written in some text: "4:12", "1:02:30". `pos` and `len` are byte offsets into the text.
struct Stamp {
    size_t pos = 0, len = 0;
    double seconds = 0;
};
// Every time in `text`, in order. Not clock times with am or pm after them, not parts of longer numbers ("1:2:3:4", "3.14:15").
std::vector<Stamp> find_stamps(const std::string& text);

// {start in seconds, title}, or nothing when the description doesn't make a list by YouTube's rule. `duration` (0: not
// known) drops entries at or after the end.
std::vector<std::pair<double, std::string>> parse_chapters(const std::string& description, double duration = 0);

}  // namespace youtube
