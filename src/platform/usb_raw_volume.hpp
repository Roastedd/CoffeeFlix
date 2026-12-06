// Read-only identification for an ISO 9660 volume on a raw optical-device alias.
// Shared by background detection and foreground probing; no permission or USB operations here.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace usbdrive::rawvolume {

constexpr uint32_t sector_size = 2048;

struct Volume {
    bool valid = false;
    bool iso_seen = false;
    int read_status = 0;
    uint32_t descriptor_lba = 0;
    uint32_t sectors = 0;
    std::string name;
};

inline uint32_t little32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

inline uint32_t big32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}

// read(lba, bytes) returns a nonnegative status only after filling one 2048-byte sector.
// Stop at the descriptor terminator, an invalid identifier or a failed read. A boot
// record may precede the PVD; do not require the primary descriptor to be sector 16.
// Both-endian fields must agree so corrupt headers cannot invent a disc size.
template <typename Read>
Volume inspect(Read read, uint8_t* scratch) {
    Volume out;
    for (uint32_t lba = 16; lba < 32; ++lba) {
        std::memset(scratch, 0, sector_size);
        out.read_status = read(lba, scratch);
        if (out.read_status < 0) return out;
        if (std::memcmp(scratch + 1, "CD001", 5) != 0 || scratch[6] != 1) return out;
        out.iso_seen = true;
        if (scratch[0] == 255) return out;
        if (scratch[0] != 1) continue;
        const uint32_t sectors = little32(scratch + 80);
        const uint32_t block = uint32_t(scratch[128]) | uint32_t(scratch[129]) << 8;
        const uint32_t mirror_block = uint32_t(scratch[130]) << 8 | uint32_t(scratch[131]);
        if (sectors <= lba || sectors != big32(scratch + 84) || block != sector_size || block != mirror_block)
            return out;
        out.valid = true;
        out.descriptor_lba = lba;
        out.sectors = sectors;
        out.name.assign(reinterpret_cast<const char*>(scratch + 40), 32);
        while (!out.name.empty() && (out.name.back() == ' ' || out.name.back() == '\0')) out.name.pop_back();
        // The label is UI/log text, not a C string or terminal control sequence.
        for (char& c : out.name)
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
        return out;
    }
    return out;
}

}  // namespace usbdrive::rawvolume
