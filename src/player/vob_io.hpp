// FFmpeg I/O for a DVD title: the numbered VOB files of one title set (VTS_01_1.VOB, VTS_01_2.VOB ...) read as one
// stream, from the one picked to the last. A DVD cuts its video into files of 1 GB; the film runs on across them.
#pragma once

#include <atomic>
#include <string>

struct AVIOContext;

namespace player {

// True for the numbered parts of a title (VTS_nn_k.VOB, k from 1) with a following part next to it.
bool vob_has_more_parts(const std::string& path);
// Returns a context to set as AVFormatContext::pb (with AVFMT_FLAG_CUSTOM_IO), or nullptr (with `error` set when
// the files could not be opened). Reads fail with AVERROR_EXIT once *abort is set.
AVIOContext* vob_io_open(const std::string& path, const std::atomic<bool>* abort, std::string& error);
// Frees a context from vob_io_open(); anything else (and null) is ignored.
bool vob_io_free(AVIOContext* pb);  // true: it was one of these, and `pb` is gone

}  // namespace player
