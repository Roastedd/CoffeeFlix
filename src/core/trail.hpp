// A trail of the steps the app takes at starting, at HOME and at closing, each one written to the SD card at once
// (opened, written, flushed to the card and closed), so that when the console stops, in the loading screen before the
// first line of the log or in a closing that never ends, the file says which step was the last. The next start reports
// the end of a trail that did not finish. Cheap: a dozen lines a run.
#pragma once

namespace trail {

// At the very start: keeps the last run's trail to report, and begins a new file in `dir`.
void begin(const char* dir);
// One step, with the seconds since the start. Safe from any thread.
void step(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// The run ended the way it should.
void finish();
// Once the log works: says in it where the last run's trail stopped. One that did not finish is also kept in BAD_FILE, for Send logs.
constexpr const char* BAD_FILE = "trail-stopped.txt";
void report_last_run();

}  // namespace trail
