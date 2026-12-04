#pragma once

// Content-based archive detection. The file extension is never trusted.
// Callers rank the returned candidates and try them in that order.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace detect {

enum class Kind { None = 0, Zip, SevenZip, Rar, Lz4 };

struct Candidate {
    Kind kind = Kind::None;
    uint64_t offset = 0;
    uint64_t length = 0;  // bytes to carve; 0 means "through end of file"
    int score = 0;
};

inline uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

inline uint64_t ReadLe64(const uint8_t* p) {
    return static_cast<uint64_t>(ReadLe32(p)) | (static_cast<uint64_t>(ReadLe32(p + 4)) << 32);
}

inline uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint64_t ReadBe64(const uint8_t* p) {
    return (static_cast<uint64_t>(ReadBe32(p)) << 32) | ReadBe32(p + 4);
}

inline uint32_t Crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

inline bool LooksLikeType(const uint8_t* t) {
    for (int i = 0; i < 4; ++i) {
        const uint8_t c = t[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ';
        if (!ok) return false;
    }
    return true;
}

template <typename Src>
bool ReadExact(const Src& src, uint64_t offset, uint8_t* dst, size_t len) {
    if (len == 0) return true;
    if (offset > src.size() || len > src.size() - offset) return false;
    return src.read(offset, dst, len);
}

inline void AddUnique(std::vector<Candidate>& out, const Candidate& candidate) {
    if (candidate.kind == Kind::None) return;
    for (const auto& existing : out) {
        if (existing.kind == candidate.kind && existing.offset == candidate.offset) return;
    }
    out.push_back(candidate);
}

inline bool IsPk(const uint8_t* m, uint8_t third, uint8_t fourth) {
    return m[0] == 'P' && m[1] == 'K' && m[2] == third && m[3] == fourth;
}

// ZIP64 extra (0x0001) order: uncompressed size, compressed size, local-header
// offset, then disk number. Each field is present only when the matching
// 32-bit field was 0xFFFFFFFF / 0xFFFF.
inline bool Zip64LocalOffset(const uint8_t* extra, size_t extra_len, bool need_uncomp, bool need_comp,
                             uint64_t& offset_out) {
    size_t index = 0;
    while (index + 4 <= extra_len) {
        const uint16_t id = ReadLe16(extra + index);
        const uint16_t size = ReadLe16(extra + index + 2);
        if (index + 4 + size > extra_len) return false;
        if (id == 0x0001) {
            size_t cursor = index + 4;
            const size_t end = index + 4 + size;
            auto take = [&](uint64_t& value) {
                if (cursor + 8 > end) return false;
                value = ReadLe64(extra + cursor);
                cursor += 8;
                return true;
            };
            uint64_t ignored = 0;
            if (need_uncomp && !take(ignored)) return false;
            if (need_comp && !take(ignored)) return false;
            return take(offset_out);
        }
        index += 4u + size;
    }
    return false;
}

template <typename Src>
bool LocalHeaderMatches(const Src& src, uint64_t pos, uint16_t method, uint16_t flags, uint32_t comp, uint32_t uncomp) {
    uint8_t header[30];
    if (!ReadExact(src, pos, header, 30) || !IsPk(header, 0x03, 0x04)) return false;
    const uint16_t local_flags = ReadLe16(header + 6);
    const uint16_t local_method = ReadLe16(header + 8);
    const uint32_t local_comp = ReadLe32(header + 18);
    const uint32_t local_uncomp = ReadLe32(header + 22);
    if (local_method != method || local_flags != flags) return false;
    if ((flags & 0x0008) == 0 && (local_comp != comp || local_uncomp != uncomp)) return false;
    return true;
}

struct ZipCdEntry {
    uint16_t method = 0;
    uint16_t flags = 0;
    uint32_t comp = 0;
    uint32_t uncomp = 0;
    uint64_t local_offset = 0;
};

template <typename Src>
bool ReadZipCdEntry(const Src& src, uint64_t pos, uint64_t cd_limit, ZipCdEntry& entry, uint64_t& next) {
    uint8_t header[46];
    if (pos + 46 > cd_limit || !ReadExact(src, pos, header, 46) || !IsPk(header, 0x01, 0x02)) return false;
    entry.flags = ReadLe16(header + 8);
    entry.method = ReadLe16(header + 10);
    entry.comp = ReadLe32(header + 20);
    entry.uncomp = ReadLe32(header + 24);
    const uint64_t name_len = ReadLe16(header + 28);
    const uint64_t extra_len = ReadLe16(header + 30);
    const uint64_t comment_len = ReadLe16(header + 32);
    const uint64_t step = 46 + name_len + extra_len + comment_len;
    if (step < 46 || pos + step > cd_limit) return false;
    entry.local_offset = ReadLe32(header + 42);
    const bool need_uncomp = entry.uncomp == 0xFFFFFFFFu;
    const bool need_comp = entry.comp == 0xFFFFFFFFu;
    const bool need_offset = entry.local_offset == 0xFFFFFFFFu;
    if (need_offset || need_uncomp || need_comp) {
        std::vector<uint8_t> extra(static_cast<size_t>(extra_len));
        if (extra_len > 0 && !src.read(pos + 46 + name_len, extra.data(), extra.size())) return false;
        if (need_offset && !Zip64LocalOffset(extra.data(), extra.size(), need_uncomp, need_comp, entry.local_offset)) {
            return false;
        }
    }
    next = pos + step;
    return true;
}

template <typename Src> uint64_t WalkBmff(const Src& src);
template <typename Src> uint64_t WalkJpeg(const Src& src);
template <typename Src> uint64_t WalkPng(const Src& src);

template <typename Src>
bool ScanMatchingLocal(const Src& src, uint64_t cd_phys, const ZipCdEntry& entry, uint64_t& found) {
    const uint64_t hints[] = {WalkBmff(src), WalkJpeg(src), WalkPng(src)};
    for (uint64_t hint : hints) {
        if (hint < cd_phys && LocalHeaderMatches(src, hint, entry.method, entry.flags, entry.comp, entry.uncomp)) {
            found = hint;
            return true;
        }
    }
    const uint64_t window = 16ull * 1024ull * 1024ull;
    const uint64_t begin = cd_phys > window ? cd_phys - window : 0;
    constexpr size_t kChunk = 1024 * 1024;
    std::vector<uint8_t> buffer(kChunk + 4);
    uint64_t pos = begin;
    uint64_t earliest = cd_phys;
    bool any = false;
    while (pos < cd_phys) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(kChunk, cd_phys - pos));
        if (!src.read(pos, buffer.data(), n)) break;
        for (size_t i = 0; i + 4 <= n; ++i) {
            if (buffer[i] == 'P' && buffer[i + 1] == 'K' && buffer[i + 2] == 0x03 && buffer[i + 3] == 0x04) {
                const uint64_t at = pos + i;
                if (LocalHeaderMatches(src, at, entry.method, entry.flags, entry.comp, entry.uncomp) && at < earliest) {
                    earliest = at;
                    any = true;
                }
            }
        }
        if (n < kChunk) break;
        pos += kChunk - 3;
    }
    if (!any) return false;
    found = earliest;
    return true;
}

template <typename Src>
bool ValidateZipAtEocd(const Src& src, uint64_t eocd_pos, Candidate& out) {
    uint8_t eocd[22];
    if (!ReadExact(src, eocd_pos, eocd, 22) || !IsPk(eocd, 0x05, 0x06)) return false;
    const uint16_t entries = ReadLe16(eocd + 10);
    uint64_t cd_size = ReadLe32(eocd + 12);
    uint64_t cd_offset = ReadLe32(eocd + 16);
    const uint16_t comment = ReadLe16(eocd + 20);
    uint64_t cd_end = eocd_pos;
    if (cd_size == 0xFFFFFFFFull || cd_offset == 0xFFFFFFFFull || entries == 0xFFFF) {
        uint8_t locator[20];
        if (eocd_pos < 20 || !ReadExact(src, eocd_pos - 20, locator, 20) || !IsPk(locator, 0x06, 0x07)) return false;
        const uint64_t z64 = ReadLe64(locator + 8);
        uint8_t zhdr[56];
        if (!ReadExact(src, z64, zhdr, 56) || !IsPk(zhdr, 0x06, 0x06)) return false;
        cd_size = ReadLe64(zhdr + 40);
        cd_offset = ReadLe64(zhdr + 48);
        cd_end = z64;
    }
    if (cd_size > cd_end) return false;
    const uint64_t cd_phys = cd_end - cd_size;
    const uint64_t zip_end = eocd_pos + 22u + comment;
    if (zip_end > src.size()) return false;

    std::vector<ZipCdEntry> records;
    uint64_t cursor = cd_phys;
    const uint64_t cd_limit = cd_phys + cd_size;
    while (records.size() < 32 && cursor + 46 <= cd_limit) {
        ZipCdEntry entry;
        uint64_t next = 0;
        if (!ReadZipCdEntry(src, cursor, cd_limit, entry, next)) break;
        records.push_back(entry);
        cursor = next;
    }
    if (cd_size > 0 && records.empty()) return false;

    auto finish = [&](uint64_t start) {
        if (start >= zip_end) return false;
        out.kind = Kind::Zip;
        out.offset = start;
        out.length = zip_end - start;
        out.score = 100 + (start > 0 ? 20 : 0);
        return true;
    };

    if (records.empty()) {
        uint8_t magic[4];
        if (cd_offset <= cd_phys && ReadExact(src, cd_phys - cd_offset, magic, 4) && IsPk(magic, 0x05, 0x06)) {
            return finish(cd_phys - cd_offset);
        }
        return false;
    }

    bool relative_ok = false;
    uint64_t relative_start = 0;
    if (cd_offset <= cd_phys) {
        relative_start = cd_phys - cd_offset;
        relative_ok = true;
        uint8_t magic[4];
        if (!ReadExact(src, relative_start, magic, 4) || !IsPk(magic, 0x03, 0x04)) relative_ok = false;
        for (const auto& entry : records) {
            if (entry.local_offset > src.size() || relative_start > src.size() - entry.local_offset ||
                !LocalHeaderMatches(src, relative_start + entry.local_offset, entry.method, entry.flags, entry.comp, entry.uncomp)) {
                relative_ok = false;
                break;
            }
        }
    }

    bool absolute_ok = true;
    uint64_t absolute_start = src.size();
    for (const auto& entry : records) {
        if (!LocalHeaderMatches(src, entry.local_offset, entry.method, entry.flags, entry.comp, entry.uncomp)) {
            absolute_ok = false;
            break;
        }
        if (entry.local_offset < absolute_start) absolute_start = entry.local_offset;
    }
    if (records.empty()) absolute_ok = false;

    // Relative offsets are used only when the computed start is itself a local header.
    // Host-relative offsets (SFX / zip -A) make that value 0, i.e. the container, so
    // the central-directory local-header fields are then read as host-absolute.
    if (relative_ok) return finish(relative_start);
    if (absolute_ok && absolute_start < cd_phys) return finish(absolute_start);

    uint64_t scanned = 0;
    if (ScanMatchingLocal(src, cd_phys, records.front(), scanned)) return finish(scanned);
    return false;
}

template <typename Src>
bool Validate7z(const Src& src, uint64_t offset, Candidate& out) {
    uint8_t header[32];
    if (!ReadExact(src, offset, header, 32)) return false;
    const uint8_t sig[6] = {0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C};
    if (std::memcmp(header, sig, 6) != 0) return false;
    if (header[6] != 0 || header[7] < 2 || header[7] > 4) return false;
    const uint32_t stored = ReadLe32(header + 8);
    const uint32_t actual = Crc32(header + 12, 20);
    if (stored != actual) return false;
    const uint64_t next_off = ReadLe64(header + 12);
    const uint64_t next_size = ReadLe64(header + 20);
    if (next_off > src.size() || next_size > src.size()) return false;
    if (offset > src.size() || 32 + next_off + next_size > src.size() - offset) return false;
    out.kind = Kind::SevenZip;
    out.offset = offset;
    out.length = 32 + next_off + next_size;
    out.score = 100 + (offset > 0 ? 20 : 0);
    return true;
}

inline bool ReadVint(const uint8_t* data, size_t avail, size_t& used, uint64_t& value) {
    if (avail == 0) return false;
    size_t len = 1;
    uint8_t mask = 0x80;
    while (len < 9 && len <= avail && (data[0] & mask) == 0) {
        mask >>= 1;
        ++len;
    }
    if (len > avail || len > 8) return false;
    value = data[0] & (mask - 1);
    for (size_t i = 1; i < len; ++i) value = (value << 8) | data[i];
    used = len;
    return true;
}

// RAR5 vint: 7-bit groups, little-endian, high bit means another byte follows.
// Up to 10 bytes. 0x80 is a zero group used to pre-allocate a vint.
inline bool ReadRarVint(const uint8_t* data, size_t avail, size_t& used, uint64_t& value) {
    value = 0;
    used = 0;
    for (size_t i = 0; i < 10 && i < avail; ++i) {
        const uint8_t byte = data[i];
        const uint64_t bits = byte & 0x7Fu;
        if (i == 9 && bits > 1) return false;
        value |= bits << (7 * i);
        used = i + 1;
        if ((byte & 0x80u) == 0) return true;
    }
    return false;
}

inline bool SkipRarVint(const uint8_t* data, size_t avail, size_t& cursor) {
    size_t used = 0;
    uint64_t value = 0;
    if (cursor > avail || !ReadRarVint(data + cursor, avail - cursor, used, value)) return false;
    cursor += used;
    return true;
}

inline bool WalkRarExtra(const uint8_t* data, size_t size) {
    size_t cursor = 0;
    while (cursor < size) {
        size_t used = 0;
        uint64_t record = 0;
        if (!ReadRarVint(data + cursor, size - cursor, used, record)) return false;
        cursor += used;
        if (record > size - cursor) return false;
        cursor += static_cast<size_t>(record);
    }
    return cursor == size;
}

template <typename Src>
bool ValidateRar4(const Src& src, uint64_t offset, Candidate& out) {
    uint8_t block[8];
    if (!ReadExact(src, offset + 7, block, 7)) return false;
    const uint8_t type = block[2];
    const uint16_t flags = ReadLe16(block + 3);
    const uint16_t size = ReadLe16(block + 5);
    // MAIN_HEAD. Flags may include 0x0080 (encrypted headers), solid, volume, recovery, lock.
    if (type != 0x73 || size < 7) return false;
    if (static_cast<uint64_t>(size) > src.size() - offset - 7) return false;
    (void)flags;
    out.kind = Kind::Rar;
    out.offset = offset;
    out.length = src.size() - offset;
    // A valid RAR at byte 0 outranks a later header copy inside a recovery record.
    out.score = offset == 0 ? 130 : 110;
    return true;
}

template <typename Src>
bool ValidateRar5(const Src& src, uint64_t offset, Candidate& out) {
    uint8_t crc_bytes[4];
    if (!ReadExact(src, offset + 8, crc_bytes, 4)) return false;
    const uint32_t stored_crc = ReadLe32(crc_bytes);
    uint8_t size_bytes[10];
    const uint64_t size_pos = offset + 12;
    const size_t size_avail = static_cast<size_t>(std::min<uint64_t>(10, src.size() - size_pos));
    if (size_avail == 0 || !src.read(size_pos, size_bytes, size_avail)) return false;
    size_t size_used = 0;
    uint64_t header_size = 0;
    if (!ReadRarVint(size_bytes, size_avail, size_used, header_size)) return false;
    if (header_size > 2ull * 1024ull * 1024ull) return false;
    if (size_pos + size_used + header_size > src.size()) return false;
    std::vector<uint8_t> covered(size_used + static_cast<size_t>(header_size));
    if (!src.read(size_pos, covered.data(), covered.size())) return false;
    if (Crc32(covered.data(), covered.size()) != stored_crc) return false;

    size_t cursor = size_used;
    size_t type_used = 0;
    uint64_t type = 0;
    if (!ReadRarVint(covered.data() + cursor, covered.size() - cursor, type_used, type)) return false;
    cursor += type_used;
    // 1 = main header, 4 = archive encryption header (encrypted headers follow).
    if (type != 1 && type != 4) return false;
    size_t flags_used = 0;
    uint64_t header_flags = 0;
    if (!ReadRarVint(covered.data() + cursor, covered.size() - cursor, flags_used, header_flags)) return false;
    cursor += flags_used;
    uint64_t extra_size = 0;
    if ((header_flags & 0x0001u) != 0) {
        size_t used = 0;
        if (!ReadRarVint(covered.data() + cursor, covered.size() - cursor, used, extra_size)) return false;
        cursor += used;
    }
    if ((header_flags & 0x0002u) != 0 && !SkipRarVint(covered.data(), covered.size(), cursor)) return false;
    if (type == 1) {
        size_t used = 0;
        uint64_t archive_flags = 0;
        if (!ReadRarVint(covered.data() + cursor, covered.size() - cursor, used, archive_flags)) return false;
        cursor += used;
        if ((archive_flags & 0x0002u) != 0 && !SkipRarVint(covered.data(), covered.size(), cursor)) return false;
        if (cursor + extra_size != covered.size()) return false;
        if (extra_size > 0 && !WalkRarExtra(covered.data() + cursor, static_cast<size_t>(extra_size))) return false;
    }
    out.kind = Kind::Rar;
    out.offset = offset;
    out.length = src.size() - offset;
    out.score = offset == 0 ? 130 : 110;
    return true;
}

template <typename Src>
bool ValidateRar(const Src& src, uint64_t offset, Candidate& out) {
    uint8_t signature[8];
    if (src.size() < offset + 7 || !src.read(offset, signature, std::min<uint64_t>(8, src.size() - offset))) return false;
    const bool mark = signature[0] == 'R' && signature[1] == 'a' && signature[2] == 'r' && signature[3] == '!' &&
                      signature[4] == 0x1A && signature[5] == 0x07;
    if (!mark) return false;
    if (signature[6] == 0x00) return ValidateRar4(src, offset, out);
    if (signature[6] == 0x01 && src.size() >= offset + 8 && signature[7] == 0x00) return ValidateRar5(src, offset, out);
    return false;
}

template <typename Src>
bool ValidateLz4(const Src& src, uint64_t offset, Candidate& out) {
    uint8_t header[8];
    if (!ReadExact(src, offset, header, 7)) return false;
    if (!(header[0] == 0x04 && header[1] == 0x22 && header[2] == 0x4D && header[3] == 0x18)) return false;
    const uint8_t flg = header[4];
    const uint8_t bd = header[5];
    if ((flg & 0xC0) != 0x40) return false;
    if ((flg & 0x02) != 0) return false;
    if ((bd & 0x8F) != 0) return false;
    out.kind = Kind::Lz4;
    out.offset = offset;
    out.length = src.size() - offset;
    out.score = 70 + (offset > 0 ? 10 : 0);
    return true;
}

template <typename Src>
void ConsiderSignature(const Src& src, uint64_t offset, std::vector<Candidate>& out) {
    Candidate candidate;
    if (Validate7z(src, offset, candidate) || ValidateRar(src, offset, candidate) || ValidateLz4(src, offset, candidate)) {
        AddUnique(out, candidate);
    }
    uint8_t magic[4];
    if (ReadExact(src, offset, magic, 4) && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 0x03 && magic[3] == 0x04) {
        // A local header alone is not enough. ZIP candidates come from a parsed EOCD.
    }
}

template <typename Src>
uint64_t WalkBmff(const Src& src) {
    if (src.size() < 8) return 0;
    uint8_t head[8];
    if (!ReadExact(src, 0, head, 8) || !LooksLikeType(head + 4)) return 0;
    const uint32_t first_type = ReadBe32(head + 4);
    const bool known = first_type == ReadBe32(reinterpret_cast<const uint8_t*>("ftyp")) ||
                       first_type == ReadBe32(reinterpret_cast<const uint8_t*>("styp")) ||
                       first_type == ReadBe32(reinterpret_cast<const uint8_t*>("moov"));
    if (!known) return 0;
    uint64_t pos = 0;
    while (pos + 8 <= src.size()) {
        uint8_t box[16];
        if (!ReadExact(src, pos, box, 8)) break;
        if (!LooksLikeType(box + 4)) break;
        uint64_t box_size = ReadBe32(box);
        uint64_t header = 8;
        if (box_size == 1) {
            if (!ReadExact(src, pos + 8, box + 8, 8)) break;
            box_size = ReadBe64(box + 8);
            header = 16;
        } else if (box_size == 0) {
            box_size = src.size() - pos;
        }
        if (box_size < header || pos + box_size > src.size()) break;
        pos += box_size;
        if (ReadBe32(box) == 0) break;
    }
    return pos;
}

template <typename Src>
uint64_t WalkPng(const Src& src) {
    const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    uint8_t head[8];
    if (src.size() < 8 || !ReadExact(src, 0, head, 8) || std::memcmp(head, sig, 8) != 0) return 0;
    uint64_t pos = 8;
    for (int i = 0; i < 100000 && pos + 12 <= src.size(); ++i) {
        uint8_t chunk[8];
        if (!ReadExact(src, pos, chunk, 8)) break;
        const uint64_t length = ReadBe32(chunk);
        if (pos + 12 + length > src.size()) break;
        const uint32_t type = ReadBe32(chunk + 4);
        pos += 12 + length;
        if (type == ReadBe32(reinterpret_cast<const uint8_t*>("IEND"))) return pos;
    }
    return 0;
}

template <typename Src>
uint64_t WalkJpeg(const Src& src) {
    uint8_t soi[2];
    if (src.size() < 4 || !ReadExact(src, 0, soi, 2) || soi[0] != 0xFF || soi[1] != 0xD8) return 0;
    uint64_t pos = 2;
    const uint64_t limit = std::min<uint64_t>(src.size(), 64ull * 1024ull * 1024ull);
    while (pos + 1 < limit) {
        uint8_t marker[2];
        if (!ReadExact(src, pos, marker, 2) || marker[0] != 0xFF) return 0;
        while (marker[1] == 0xFF && pos + 2 < limit) {
            ++pos;
            if (!ReadExact(src, pos, marker, 2)) return 0;
        }
        const uint8_t code = marker[1];
        pos += 2;
        if (code == 0xD9) return pos;
        if (code == 0xD8 || (code >= 0xD0 && code <= 0xD7) || code == 0x01) continue;
        uint8_t lenb[2];
        if (!ReadExact(src, pos, lenb, 2)) return 0;
        const uint16_t seglen = static_cast<uint16_t>((lenb[0] << 8) | lenb[1]);
        if (seglen < 2) return 0;
        if (code == 0xDA) {
            pos += seglen;
            uint8_t window = 0;
            uint8_t prev = 0;
            while (pos < limit) {
                if (!ReadExact(src, pos, &window, 1)) return 0;
                if (prev == 0xFF) {
                    if (window == 0xD9) return pos + 1;
                    prev = 0;
                } else {
                    prev = window;
                }
                ++pos;
            }
            return 0;
        }
        if (pos + seglen > src.size()) return 0;
        pos += seglen;
    }
    return 0;
}

template <typename Src>
uint64_t WalkGif(const Src& src) {
    uint8_t head[13];
    if (src.size() < 13 || !ReadExact(src, 0, head, 13)) return 0;
    const bool gif = std::memcmp(head, "GIF87a", 6) == 0 || std::memcmp(head, "GIF89a", 6) == 0;
    if (!gif) return 0;
    uint64_t pos = 13;
    if (head[10] & 0x80) {
        const uint64_t gct = 3ull * (1u << ((head[10] & 0x07) + 1));
        if (pos + gct > src.size()) return 0;
        pos += gct;
    }
    for (int blocks = 0; blocks < 100000 && pos < src.size(); ++blocks) {
        uint8_t sep = 0;
        if (!ReadExact(src, pos, &sep, 1)) return 0;
        ++pos;
        if (sep == 0x3B) return pos;
        if (sep == 0x21) {
            if (pos >= src.size()) return 0;
            ++pos;
        } else if (sep == 0x2C) {
            uint8_t desc[9];
            if (!ReadExact(src, pos, desc, 9)) return 0;
            pos += 9;
            if (desc[8] & 0x80) {
                const uint64_t lct = 3ull * (1u << ((desc[8] & 0x07) + 1));
                if (pos + lct > src.size()) return 0;
                pos += lct;
            }
            if (pos >= src.size()) return 0;
            ++pos;  // LZW minimum code size
        } else {
            return 0;
        }
        for (int sub = 0; sub < 100000; ++sub) {
            uint8_t n = 0;
            if (!ReadExact(src, pos, &n, 1)) return 0;
            ++pos;
            if (n == 0) break;
            if (pos + n > src.size()) return 0;
            pos += n;
        }
    }
    return 0;
}

template <typename Src>
uint64_t WalkRiff(const Src& src) {
    uint8_t head[12];
    if (src.size() < 12 || !ReadExact(src, 0, head, 12)) return 0;
    if (std::memcmp(head, "RIFF", 4) != 0 && std::memcmp(head, "RF64", 4) != 0) return 0;
    uint64_t chunk = ReadLe32(head + 4);
    if (chunk == 0xFFFFFFFFu) return 0;
    chunk += 8;
    if (chunk > src.size()) return 0;
    return chunk;
}

template <typename Src>
uint64_t WalkBmp(const Src& src) {
    uint8_t head[6];
    if (src.size() < 26 || !ReadExact(src, 0, head, 6)) return 0;
    if (!(head[0] == 'B' && head[1] == 'M')) return 0;
    const uint64_t declared = ReadLe32(head + 2);
    if (declared < 26 || declared > src.size()) return 0;
    return declared;
}

template <typename Src>
uint64_t WalkPdf(const Src& src) {
    uint8_t head[5];
    if (src.size() < 8 || !ReadExact(src, 0, head, 5) || std::memcmp(head, "%PDF-", 5) != 0) return 0;
    const uint64_t scan_end = std::min<uint64_t>(src.size(), 32ull * 1024ull * 1024ull);
    uint64_t pos = 5;
    std::vector<uint8_t> buf(4096);
    uint64_t last = 0;
    std::string carry;
    while (pos < scan_end) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(buf.size(), scan_end - pos));
        if (!src.read(pos, buf.data(), n)) break;
        std::string text = carry + std::string(reinterpret_cast<char*>(buf.data()), n);
        const auto at = text.rfind("%%EOF");
        if (at != std::string::npos) last = pos - carry.size() + at + 5;
        carry = text.size() > 8 ? text.substr(text.size() - 8) : text;
        pos += n;
    }
    return last;
}

inline bool ReadEbmlId(const uint8_t* data, size_t avail, size_t& used, uint64_t& value) {
    return ReadVint(data, avail, used, value) && used > 0;
}

template <typename Src>
uint64_t WalkEbml(const Src& src) {
    uint8_t head[16];
    if (src.size() < 8 || !ReadExact(src, 0, head, 8)) return 0;
    if (!(head[0] == 0x1A && head[1] == 0x45 && head[2] == 0xDF && head[3] == 0xA3)) return 0;
    uint64_t pos = 0;
    for (int elements = 0; elements < 16 && pos + 4 < src.size(); ++elements) {
        uint8_t idb[16];
        const size_t peek = static_cast<size_t>(std::min<uint64_t>(16, src.size() - pos));
        if (!src.read(pos, idb, peek)) break;
        size_t id_used = 0, size_used = 0;
        uint64_t id = 0, size = 0;
        if (!ReadEbmlId(idb, peek, id_used, id)) break;
        if (id_used >= peek || !ReadVint(idb + id_used, peek - id_used, size_used, size)) break;
        // Unknown-size (all size bits 1) consumes the rest of the file.
        const uint64_t max_for_len = size_used >= 8 ? ~0ull : ((1ull << (7 * size_used)) - 1);
        if (size == max_for_len) return src.size();
        const uint64_t header = id_used + size_used;
        if (header + size < header || pos + header + size > src.size()) break;
        pos += header + size;
    }
    return pos;
}

template <typename Src>
uint64_t WalkPe(const Src& src) {
    uint8_t dos[64];
    if (src.size() < 64 || !ReadExact(src, 0, dos, 64)) return 0;
    if (!(dos[0] == 'M' && dos[1] == 'Z')) return 0;
    const uint32_t lfanew = ReadLe32(dos + 0x3C);
    if (lfanew > src.size() || lfanew + 24 > src.size()) return 0;
    uint8_t pe[24];
    if (!ReadExact(src, lfanew, pe, 24)) return 0;
    if (!(pe[0] == 'P' && pe[1] == 'E' && pe[2] == 0 && pe[3] == 0)) return 0;
    const uint16_t sections = ReadLe16(pe + 6);
    const uint16_t optional = ReadLe16(pe + 20);
    uint64_t table = static_cast<uint64_t>(lfanew) + 24u + optional;
    uint64_t end = 0;
    if (sections > 96) return 0;
    for (uint16_t i = 0; i < sections; ++i) {
        uint8_t section[40];
        if (!ReadExact(src, table + static_cast<uint64_t>(i) * 40u, section, 40)) return 0;
        const uint64_t raw = ReadLe32(section + 20);
        const uint64_t raw_size = ReadLe32(section + 16);
        if (raw + raw_size > end) end = raw + raw_size;
    }
    return end > src.size() ? 0 : end;
}

template <typename Src>
void SearchWindow(const Src& src, uint64_t begin, uint64_t end, std::vector<Candidate>& out) {
    if (end > src.size()) end = src.size();
    if (begin >= end) return;
    constexpr size_t kChunk = 1024 * 1024;
    std::vector<uint8_t> buf(kChunk + 16);
    uint64_t pos = begin;
    while (pos < end) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(kChunk, end - pos));
        if (!src.read(pos, buf.data(), n)) break;
        for (size_t i = 0; i + 6 <= n; ++i) {
            const uint64_t at = pos + i;
            if (buf[i] == 0x37 && i + 6 <= n && buf[i + 1] == 0x7A) ConsiderSignature(src, at, out);
            else if (buf[i] == 'R' && i + 8 <= n && buf[i + 1] == 'a') ConsiderSignature(src, at, out);
            else if (buf[i] == 0x04 && i + 4 <= n && buf[i + 1] == 0x22) ConsiderSignature(src, at, out);
            else if (buf[i] == 'P' && i + 4 <= n && buf[i + 1] == 'K' && buf[i + 2] == 0x05 && buf[i + 3] == 0x06) {
                Candidate zip;
                if (ValidateZipAtEocd(src, at, zip)) AddUnique(out, zip);
            }
        }
        if (n < kChunk) break;
        pos += kChunk - 16;
    }
}

template <typename Src>
std::vector<Candidate> FindArchives(const Src& src) {
    std::vector<Candidate> found;
    if (src.size() < 8) return found;
    const uint64_t full_limit = 48ull * 1024ull * 1024ull;
    if (src.size() <= full_limit) {
        SearchWindow(src, 0, src.size(), found);
    } else {
        SearchWindow(src, 0, 8ull * 1024ull * 1024ull, found);
        const uint64_t tail = src.size() > 8ull * 1024ull * 1024ull ? src.size() - 8ull * 1024ull * 1024ull : 0;
        SearchWindow(src, tail, src.size(), found);
    }
    const uint64_t boundaries[] = {
        WalkBmff(src), WalkPng(src), WalkJpeg(src), WalkGif(src), WalkRiff(src),
        WalkBmp(src), WalkPdf(src), WalkEbml(src), WalkPe(src)
    };
    for (uint64_t boundary : boundaries) {
        if (boundary == 0 || boundary >= src.size()) continue;
        const uint64_t stop = std::min<uint64_t>(src.size(), boundary + 256);
        for (uint64_t at = boundary; at < stop; ++at) ConsiderSignature(src, at, found);
    }
    std::sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score) return a.score > b.score;
        const bool a_embedded = a.offset > 0;
        const bool b_embedded = b.offset > 0;
        if (a_embedded != b_embedded) return a_embedded;
        return a.offset < b.offset;
    });
    return found;
}

struct MemorySource {
    const uint8_t* data = nullptr;
    uint64_t n = 0;
    uint64_t size() const { return n; }
    bool read(uint64_t offset, uint8_t* dst, size_t len) const {
        if (offset + len > n) return false;
        std::memcpy(dst, data + offset, len);
        return true;
    }
};

class FileSource {
public:
    explicit FileSource(const std::filesystem::path& path) {
#ifdef _WIN32
        handle_ = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            handle_ = nullptr;
            return;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(handle_, &size) || size.QuadPart < 0) {
            CloseHandle(handle_);
            handle_ = nullptr;
            return;
        }
        n_ = static_cast<uint64_t>(size.QuadPart);
#else
        fd_ = ::open(path.c_str(), O_RDONLY);
        if (fd_ < 0) return;
        struct stat st{};
        if (fstat(fd_, &st) != 0 || st.st_size < 0) {
            ::close(fd_);
            fd_ = -1;
            return;
        }
        n_ = static_cast<uint64_t>(st.st_size);
#endif
    }
    FileSource(const FileSource&) = delete;
    FileSource& operator=(const FileSource&) = delete;
    ~FileSource() {
#ifdef _WIN32
        if (handle_ != nullptr) CloseHandle(handle_);
#else
        if (fd_ >= 0) ::close(fd_);
#endif
    }
    uint64_t size() const { return n_; }
    bool read(uint64_t offset, uint8_t* dst, size_t len) const {
        if (dst == nullptr || offset > n_ || len > n_ - offset) return false;
        if (len == 0) return true;
#ifdef _WIN32
        if (handle_ == nullptr) return false;
        uint8_t* out = dst;
        uint64_t pos = offset;
        size_t left = len;
        while (left > 0) {
            LARGE_INTEGER li;
            li.QuadPart = static_cast<LONGLONG>(pos);
            if (!SetFilePointerEx(handle_, li, nullptr, FILE_BEGIN)) return false;
            const DWORD ask = static_cast<DWORD>(std::min<size_t>(left, 1u << 20));
            DWORD got = 0;
            if (!ReadFile(handle_, out, ask, &got, nullptr) || got == 0) return false;
            out += got;
            pos += got;
            left -= got;
        }
        return true;
#else
        if (fd_ < 0) return false;
        uint8_t* out = dst;
        uint64_t pos = offset;
        size_t left = len;
        while (left > 0) {
            const size_t ask = std::min<size_t>(left, 1u << 20);
            const ssize_t got = ::pread(fd_, out, ask, static_cast<off_t>(pos));
            if (got <= 0) return false;
            out += got;
            pos += static_cast<uint64_t>(got);
            left -= static_cast<size_t>(got);
        }
        return true;
#endif
    }
private:
#ifdef _WIN32
    HANDLE handle_ = nullptr;
#else
    int fd_ = -1;
#endif
    uint64_t n_ = 0;
};

inline std::vector<Candidate> FindArchivesInFile(const std::filesystem::path& path) {
    FileSource source(path);
    if (source.size() == 0) return {};
    return FindArchives(source);
}

inline std::wstring LowerWide(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
    });
    return value;
}

inline bool EndsWithWide(const std::wstring& value, const std::wstring& suffix) {
    const std::wstring lower = LowerWide(value);
    const std::wstring tail = LowerWide(suffix);
    return lower.size() >= tail.size() && lower.compare(lower.size() - tail.size(), tail.size(), tail) == 0;
}

inline std::wstring ShellSuffix(const std::wstring& name) {
    static const wchar_t* shells[] = {
        L".mp4", L".m4v", L".mov", L".mkv", L".avi", L".wmv", L".webm", L".jpg", L".jpeg",
        L".png", L".gif", L".bmp", L".webp", L".wav", L".mp3", L".flac", L".ogg", L".pdf",
        L".exe", L".dat", L".img", L".tmp", L".bin", L".txt", L".doc", L".docx", L".xls",
        L".xlsx", L".ppt", L".pptx"
    };
    for (const wchar_t* shell : shells) {
        if (EndsWithWide(name, shell)) return LowerWide(shell);
    }
    return L"";
}

inline std::wstring StripShell(const std::wstring& name) {
    const std::wstring suffix = ShellSuffix(name);
    if (suffix.empty() || name.size() <= suffix.size()) return name;
    return name.substr(0, name.size() - suffix.size());
}

inline bool AllDigits(const std::wstring& value) {
    if (value.empty()) return false;
    return std::all_of(value.begin(), value.end(), [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; });
}

struct VolumePlan {
    bool segmented = false;
    std::wstring primary;
    std::vector<std::wstring> parts;
    std::vector<std::wstring> missing;
};

inline bool NamePresent(const std::vector<std::wstring>& names, const std::wstring& wanted) {
    const std::wstring key = LowerWide(wanted);
    for (const auto& name : names) if (LowerWide(name) == key) return true;
    return false;
}

inline std::wstring ExistingName(const std::vector<std::wstring>& names, const std::wstring& logical, const std::wstring& shell) {
    if (NamePresent(names, logical + shell)) {
        const std::wstring key = LowerWide(logical + shell);
        for (const auto& name : names) if (LowerWide(name) == key) return name;
    }
    if (NamePresent(names, logical)) {
        const std::wstring key = LowerWide(logical);
        for (const auto& name : names) if (LowerWide(name) == key) return name;
    }
    return L"";
}

inline VolumePlan PlanVolumes(const std::vector<std::wstring>& names, const std::wstring& selected) {
    VolumePlan plan;
    const std::wstring shell = ShellSuffix(selected);
    const std::wstring logical = StripShell(selected);
    const std::wstring lower = LowerWide(logical);
    const size_t dot = lower.find_last_of(L'.');
    auto finish_numeric = [&](const std::wstring& base, int width, int first_index) {
        bool any_gap = false;
        for (int part = first_index; part < first_index + 100000; ++part) {
            std::wstring number = std::to_wstring(part);
            if (static_cast<int>(number.size()) < width) number = std::wstring(width - number.size(), L'0') + number;
            const std::wstring logical_name = base + L"." + number;
            const std::wstring found = ExistingName(names, logical_name, shell);
            if (found.empty()) {
                bool later = false;
                for (int look = 1; look <= 3; ++look) {
                    std::wstring ahead = std::to_wstring(part + look);
                    if (static_cast<int>(ahead.size()) < width) ahead = std::wstring(width - ahead.size(), L'0') + ahead;
                    if (!ExistingName(names, base + L"." + ahead, shell).empty()) {
                        later = true;
                        break;
                    }
                }
                if (later) {
                    plan.missing.push_back(logical_name + shell);
                    any_gap = true;
                    continue;
                }
                break;
            }
            if (plan.parts.empty()) plan.primary = found;
            plan.parts.push_back(found);
        }
        plan.segmented = plan.parts.size() > 1 || any_gap;
    };

    if (dot != std::wstring::npos) {
        const std::wstring ext = lower.substr(dot);
        const std::wstring base = logical.substr(0, dot);
        if (ext.size() >= 4 && ext[0] == L'.' && AllDigits(ext.substr(1))) {
            const int width = static_cast<int>(ext.size() - 1);
            finish_numeric(base, width, 1);
            if (plan.segmented || !plan.parts.empty()) return plan;
        }
        if (ext.size() >= 3 && ext[0] == L'.' && ext[1] == L'z' && AllDigits(ext.substr(2))) {
            const std::wstring zip_name = base + L".zip";
            const std::wstring primary = ExistingName(names, zip_name, shell);
            if (!primary.empty()) {
                plan.primary = primary;
                plan.parts.push_back(primary);
                for (int part = 1; part < 100000; ++part) {
                    const std::wstring logical_name = base + L".z" + (part < 10 ? L"0" : L"") + std::to_wstring(part);
                    const std::wstring found = ExistingName(names, logical_name, shell);
                    if (found.empty()) break;
                    plan.parts.push_back(found);
                }
                plan.segmented = plan.parts.size() > 1;
                return plan;
            }
        }
        const size_t part_marker = lower.find(L".part");
        if (EndsWithWide(logical, L".rar") && part_marker != std::wstring::npos) {
            const std::wstring number = lower.substr(part_marker + 5, lower.size() - part_marker - 9);
            if (AllDigits(number)) {
                const std::wstring prefix = logical.substr(0, part_marker);
                const int width = static_cast<int>(number.size());
                for (int part = 1; part < 100000; ++part) {
                    std::wstring text = std::to_wstring(part);
                    if (static_cast<int>(text.size()) < width) text = std::wstring(width - text.size(), L'0') + text;
                    const std::wstring logical_name = prefix + L".part" + text + L".rar";
                    const std::wstring found = ExistingName(names, logical_name, shell);
                    if (found.empty()) break;
                    if (plan.parts.empty()) plan.primary = found;
                    plan.parts.push_back(found);
                }
                plan.segmented = plan.parts.size() > 1;
                if (plan.segmented) return plan;
            }
        }
    }
    if (EndsWithWide(logical, L".rar")) {
        const std::wstring prefix = logical.substr(0, logical.size() - 4);
        std::vector<std::wstring> parts;
        for (int part = 0; part < 100000; ++part) {
            const std::wstring suffix = part == 0 ? L".rar" : (std::wstring(L".r") + (part < 10 ? L"0" : L"") + std::to_wstring(part - 1));
            const std::wstring found = ExistingName(names, prefix + suffix, shell);
            if (found.empty()) break;
            parts.push_back(found);
        }
        if (parts.size() > 1) {
            plan.segmented = true;
            plan.primary = parts.front();
            plan.parts = std::move(parts);
            return plan;
        }
    }
    return plan;
}

inline bool SignatureMatches(Kind kind, const uint8_t* data, size_t n) {
    if (data == nullptr || n < 4) return false;
    switch (kind) {
        case Kind::Zip:
            return data[0] == 'P' && data[1] == 'K' &&
                   ((data[2] == 0x03 && data[3] == 0x04) || (data[2] == 0x05 && data[3] == 0x06));
        case Kind::SevenZip:
            return n >= 6 && data[0] == 0x37 && data[1] == 0x7A && data[2] == 0xBC &&
                   data[3] == 0xAF && data[4] == 0x27 && data[5] == 0x1C;
        case Kind::Rar:
            return n >= 7 && data[0] == 'R' && data[1] == 'a' && data[2] == 'r' && data[3] == '!';
        case Kind::Lz4:
            return data[0] == 0x04 && data[1] == 0x22 && data[2] == 0x4D && data[3] == 0x18;
        default:
            return false;
    }
}

// Carve whenever the payload does not begin at the first byte, and also when a
// candidate claims offset 0 but the host file does not start with that format.
// A media container must never be handed to the extractor uncut.
inline bool ShouldCarve(const Candidate& candidate, const uint8_t* head, size_t head_len) {
    if (candidate.kind == Kind::None) return false;
    if (candidate.offset > 0) return true;
    return !SignatureMatches(candidate.kind, head, head_len);
}

inline const char* KindNameAscii(Kind kind) {
    switch (kind) {
        case Kind::Zip: return "ZIP";
        case Kind::SevenZip: return "7Z";
        case Kind::Rar: return "RAR";
        case Kind::Lz4: return "LZ4";
        default: return "NONE";
    }
}

}  // namespace detect
