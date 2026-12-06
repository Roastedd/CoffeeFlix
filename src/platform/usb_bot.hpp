// USB mass-storage Bulk-Only Transport response checks, independent of the host USB API.
#pragma once

#include <cstddef>
#include <cstdint>

namespace usbdrive::bot {

enum class Completion { success, command_failed, invalid_csw, phase_error, incomplete_data };

constexpr uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// Optical 8020i/8070i interfaces accept ATAPI's padded 12-byte packet; transparent SCSI keeps its CDB length.
constexpr int command_length(int length, uint8_t subclass) {
    if (length <= 0 || length > 16) return 0;
    return (subclass == 0x02 || subclass == 0x05) && length < 12 ? 12 : length;
}

// These callers request fixed-size replies and must never consume short successful data. A device's genuine
// command-failed status is kept even if its data stage stalled: the caller must issue REQUEST SENSE, not reset it.
inline Completion validate(const uint8_t* csw, size_t size, uint32_t tag, uint32_t requested, int32_t transferred) {
    if (size != 13 || csw[0] != 'U' || csw[1] != 'S' || csw[2] != 'B' || csw[3] != 'S' ||
        le32(csw + 4) != tag || le32(csw + 8) > requested || csw[12] > 2 ||
        transferred > (int64_t)requested)
        return Completion::invalid_csw;
    if (csw[12] == 2) return Completion::phase_error;
    if (csw[12] == 1) return Completion::command_failed;
    if (transferred < 0 || (uint32_t)transferred != requested || le32(csw + 8) != 0)
        return Completion::incomplete_data;
    return Completion::success;
}

struct Sense {
    bool valid = false;
    uint8_t key = 0, asc = 0, ascq = 0;
};

inline Sense parse_sense(const uint8_t* p, size_t size) {
    Sense s;
    if (size < 8) return s;
    const uint8_t response = p[0] & 0x7F;
    if ((response == 0x70 || response == 0x71) && size >= 14 && p[7] >= 6) {
        s = {true, (uint8_t)(p[2] & 0x0F), p[12], p[13]};
    } else if (response == 0x72 || response == 0x73) {
        s = {true, (uint8_t)(p[1] & 0x0F), p[2], p[3]};
    }
    return s;
}

// MMC's explicit authentication error is evidence of an authentication-gated read; a generic Illegal Request is not.
constexpr bool authentication_required(const Sense& s) {
    return s.valid && s.key == 5 && s.asc == 0x6F && s.ascq == 3;
}

}  // namespace usbdrive::bot
