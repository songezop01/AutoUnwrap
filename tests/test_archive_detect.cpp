#include "../src/archive_detect.h"
#include "../src/engine_status.h"

#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool condition, const char* message) {
    if (condition) return;
    std::cerr << "FAIL: " << message << "\n";
    ++g_failures;
}

void Append(std::vector<uint8_t>& out, const void* data, size_t n) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    out.insert(out.end(), bytes, bytes + n);
}

void AppendLe16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void AppendLe32(std::vector<uint8_t>& out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
}

std::vector<uint8_t> StoredZip(const std::string& name, const std::string& payload) {
    std::vector<uint8_t> local;
    Append(local, "PK\x03\x04", 4);
    AppendLe16(local, 20);
    AppendLe16(local, 0);
    AppendLe16(local, 0);
    AppendLe16(local, 0);
    AppendLe16(local, 0);
    AppendLe32(local, detect::Crc32(reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    AppendLe32(local, static_cast<uint32_t>(payload.size()));
    AppendLe32(local, static_cast<uint32_t>(payload.size()));
    AppendLe16(local, static_cast<uint16_t>(name.size()));
    AppendLe16(local, 0);
    Append(local, name.data(), name.size());
    Append(local, payload.data(), payload.size());

    std::vector<uint8_t> central;
    Append(central, "PK\x01\x02", 4);
    AppendLe16(central, 20);
    AppendLe16(central, 20);
    AppendLe16(central, 0);
    AppendLe16(central, 0);
    AppendLe16(central, 0);
    AppendLe16(central, 0);
    AppendLe32(central, detect::Crc32(reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    AppendLe32(central, static_cast<uint32_t>(payload.size()));
    AppendLe32(central, static_cast<uint32_t>(payload.size()));
    AppendLe16(central, static_cast<uint16_t>(name.size()));
    AppendLe16(central, 0);
    AppendLe16(central, 0);
    AppendLe16(central, 0);
    AppendLe16(central, 0);
    AppendLe32(central, 0);
    AppendLe32(central, 0);
    Append(central, name.data(), name.size());

    std::vector<uint8_t> zip = local;
    const uint32_t cd_offset = static_cast<uint32_t>(zip.size());
    zip.insert(zip.end(), central.begin(), central.end());
    Append(zip, "PK\x05\x06", 4);
    AppendLe16(zip, 0);
    AppendLe16(zip, 0);
    AppendLe16(zip, 1);
    AppendLe16(zip, 1);
    AppendLe32(zip, static_cast<uint32_t>(central.size()));
    AppendLe32(zip, cd_offset);
    AppendLe16(zip, 0);
    return zip;
}

std::vector<uint8_t> Mp4(size_t payload) {
    std::vector<uint8_t> out;
    const char ftyp[] = "ftypisom";
    uint8_t size[4] = {0, 0, 0, 16};
    Append(out, size, 4);
    Append(out, ftyp, 4);
    Append(out, "isom", 4);
    Append(out, "mp41", 4);
    std::vector<uint8_t> body(payload, 0x11);
    uint32_t mdat = static_cast<uint32_t>(8 + body.size());
    uint8_t msize[4] = {
        static_cast<uint8_t>((mdat >> 24) & 0xFF), static_cast<uint8_t>((mdat >> 16) & 0xFF),
        static_cast<uint8_t>((mdat >> 8) & 0xFF), static_cast<uint8_t>(mdat & 0xFF)};
    Append(out, msize, 4);
    Append(out, "mdat", 4);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

detect::Candidate Best(const std::vector<uint8_t>& bytes) {
    detect::MemorySource source{bytes.data(), bytes.size()};
    const auto found = detect::FindArchives(source);
    return found.empty() ? detect::Candidate{} : found.front();
}

void TestZipMathAndContainers() {
    const auto zip = StoredZip("a.txt", "hello");
    const auto plain = Best(zip);
    Expect(plain.kind == detect::Kind::Zip && plain.offset == 0, "plain zip starts at 0");

    auto mp4 = Mp4(64);
    const uint64_t boundary = mp4.size();
    mp4.insert(mp4.end(), zip.begin(), zip.end());
    const auto embedded = Best(mp4);
    Expect(embedded.kind == detect::Kind::Zip, "mp4 plus zip is zip");
    Expect(embedded.offset == boundary, "zip offset is the end of the mp4 boxes");

    const auto only_mp4 = Best(Mp4(128));
    Expect(only_mp4.kind == detect::Kind::None, "plain mp4 is not an archive");

    std::vector<uint8_t> junk(48, 0xA5);
    junk.insert(junk.end(), zip.begin(), zip.end());
    junk.insert(junk.end(), 9, 0x5A);
    const auto prefixed = Best(junk);
    Expect(prefixed.kind == detect::Kind::Zip && prefixed.offset == 48, "junk prefix uses EOCD math");

    auto absolute = zip;
    const auto prefix_bytes = Mp4(80);
    const uint32_t prefix = static_cast<uint32_t>(prefix_bytes.size());
    const auto eocd = static_cast<uint32_t>(absolute.size() - 22);
    auto patch32 = [&](size_t at, uint32_t value) {
        for (int i = 0; i < 4; ++i) absolute[at + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xFF);
    };
    const uint32_t cd_off = absolute[eocd + 16] | (absolute[eocd + 17] << 8) |
                            (absolute[eocd + 18] << 16) | (absolute[eocd + 19] << 24);
    patch32(eocd + 16, cd_off + prefix);
    // First central-directory entry begins at the original cd_off; local-header offset is at +42.
    patch32(cd_off + 42, prefix);
    std::vector<uint8_t> host = prefix_bytes;
    host.insert(host.end(), absolute.begin(), absolute.end());
    const auto adjusted = Best(host);
    Expect(adjusted.kind == detect::Kind::Zip && adjusted.offset == prefix,
           "host-relative ZIP offsets carve at the local header, not at 0");
    uint8_t head[8] = {};
    std::memcpy(head, host.data(), 8);
    Expect(detect::ShouldCarve(adjusted, head, 8), "media host is carved even if a naive start is 0");

    std::vector<uint8_t> zip64 = host;
    const uint64_t classic = zip64.size() - 22;
    const uint32_t z_cd_size = zip64[classic + 12] | (zip64[classic + 13] << 8) |
                               (zip64[classic + 14] << 16) | (zip64[classic + 15] << 24);
    const uint32_t z_cd_off = zip64[classic + 16] | (zip64[classic + 17] << 8) |
                              (zip64[classic + 18] << 16) | (zip64[classic + 19] << 24);
    std::vector<uint8_t> zrec(56, 0);
    zrec[0] = 'P'; zrec[1] = 'K'; zrec[2] = 0x06; zrec[3] = 0x06;
    for (int i = 0; i < 8; ++i) zrec[4 + i] = static_cast<uint8_t>(((56u - 12u) >> (8 * i)) & 0xFF);
    for (int i = 0; i < 4; ++i) {
        zrec[40 + i] = static_cast<uint8_t>((z_cd_size >> (8 * i)) & 0xFF);
        zrec[48 + i] = static_cast<uint8_t>((z_cd_off >> (8 * i)) & 0xFF);
    }
    std::vector<uint8_t> loc(20, 0);
    loc[0] = 'P'; loc[1] = 'K'; loc[2] = 0x06; loc[3] = 0x07;
    for (int i = 0; i < 8; ++i) loc[8 + i] = static_cast<uint8_t>((classic >> (8 * i)) & 0xFF);
    loc[16] = 1;
    zip64.insert(zip64.begin() + static_cast<std::ptrdiff_t>(classic), zrec.begin(), zrec.end());
    zip64.insert(zip64.begin() + static_cast<std::ptrdiff_t>(classic + zrec.size()), loc.begin(), loc.end());
    const uint64_t moved = classic + zrec.size() + loc.size();
    for (int i = 0; i < 4; ++i) {
        zip64[moved + 8 + i] = 0xFF;
        zip64[moved + 12 + i] = 0xFF;
        zip64[moved + 16 + i] = 0xFF;
    }
    const auto zip64_found = Best(zip64);
    Expect(zip64_found.kind == detect::Kind::Zip && zip64_found.offset == prefix,
           "ZIP64 locator with host-relative offsets still finds the local header");

    std::vector<uint8_t> corrupt = {'P', 'K', 0x03, 0x04};
    corrupt.insert(corrupt.end(), 32, 0);
    Expect(Best(corrupt).kind == detect::Kind::None, "truncated local header is not a zip");

    std::vector<uint8_t> rar = {'R', 'a', 'r', '!', 0x1A, 0x07, 0x00, 0x00, 0x00, 0x73, 0x00, 0x00, 0x07, 0x00, 0, 0};
    auto wrapped = Mp4(32);
    const uint64_t rar_at = wrapped.size();
    wrapped.insert(wrapped.end(), rar.begin(), rar.end());
    const auto found_rar = Best(wrapped);
    Expect(found_rar.kind == detect::Kind::Rar && found_rar.offset == rar_at, "rar mark plus main header after mp4");
}

const uint8_t kRar5QuickOpen[] = {
    0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00, 0x49, 0xA4, 0x07, 0x21, 0x10, 0x01, 0x05, 0x0C,
    0x00, 0x0B, 0x01, 0x01, 0xD4, 0x91, 0xC5, 0xA1, 0x8B, 0x80, 0x80, 0x80, 0x00, 0x24, 0xAB, 0x09,
    0x4F, 0xC7, 0x01, 0x02, 0x03, 0x3C, 0x80, 0xB0, 0xFD, 0xCD, 0x85, 0x80, 0x00, 0x04, 0x92, 0xB9,
    0xE2, 0xEE, 0x85, 0x80, 0x00, 0x20, 0xC3, 0xBB, 0x3B, 0x2F, 0x80, 0x41, 0x00, 0x70, 0x41, 0x41
};

struct HugeSource {
    uint64_t n = 5ull << 30;
    uint64_t size() const { return n; }
    bool read(uint64_t offset, uint8_t* dst, size_t len) const {
        if (offset > n || len > n - offset) return false;
        std::memset(dst, 0, len);
        if (offset < sizeof(kRar5QuickOpen)) {
            const size_t take = std::min(len, sizeof(kRar5QuickOpen) - static_cast<size_t>(offset));
            std::memcpy(dst, kRar5QuickOpen + offset, take);
        }
        return true;
    }
};

void TestRarAndLargeFiles() {
    detect::MemorySource sample{kRar5QuickOpen, sizeof(kRar5QuickOpen)};
    const auto found = detect::FindArchives(sample);
    Expect(!found.empty() && found.front().kind == detect::Kind::Rar && found.front().offset == 0,
           "RAR5 main header with padded locator vint");

    const uint8_t rar4_encrypted[] = {
        0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00,
        0x00, 0x00, 0x73, 0x80, 0x00, 0x0F, 0x00,
        0, 0, 0, 0, 0, 0, 0, 0
    };
    detect::MemorySource rar4{rar4_encrypted, sizeof(rar4_encrypted)};
    const auto rar4_found = detect::FindArchives(rar4);
    Expect(!rar4_found.empty() && rar4_found.front().kind == detect::Kind::Rar,
           "RAR4 main header with encrypted-header flag");

    auto wrapped = Mp4(40);
    const uint64_t at = wrapped.size();
    wrapped.insert(wrapped.end(), kRar5QuickOpen, kRar5QuickOpen + sizeof(kRar5QuickOpen));
    const auto embedded = Best(wrapped);
    Expect(embedded.kind == detect::Kind::Rar && embedded.offset == at, "RAR5 after an MP4 box");

    HugeSource huge;
    const auto huge_found = detect::FindArchives(huge);
    Expect(!huge_found.empty() && huge_found.front().kind == detect::Kind::Rar && huge_found.front().offset == 0,
           "RAR5 at offset 0 of a >4 GiB source");
    Expect(huge_found.front().length == huge.size(), "RAR length uses 64-bit file size");

    const char* path = "/tmp/au-sparse-over-4g.bin";
    const int fd = ::open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    Expect(fd >= 0, "create sparse file");
    if (fd >= 0) {
        const off_t bytes = static_cast<off_t>(5ull << 30);
        Expect(::ftruncate(fd, bytes) == 0, "truncate sparse file past 4 GiB");
        Expect(::pwrite(fd, kRar5QuickOpen, sizeof(kRar5QuickOpen), 0) == static_cast<ssize_t>(sizeof(kRar5QuickOpen)),
               "write header at start");
        const char mark[] = {'M', 'A', 'R', 'K'};
        const off_t mark_at = static_cast<off_t>(4ull << 30) + 100;
        Expect(::pwrite(fd, mark, 4, mark_at) == 4, "write marker past 4 GiB");
        ::close(fd);
        detect::FileSource file(path);
        Expect(file.size() == 5ull << 30, "sparse file size is 5 GiB");
        uint8_t got[4] = {};
        Expect(file.read(static_cast<uint64_t>(mark_at), got, 4) && std::memcmp(got, mark, 4) == 0,
               "read past 4 GiB");
        const auto detected = detect::FindArchivesInFile(path);
        Expect(!detected.empty() && detected.front().kind == detect::Kind::Rar && detected.front().offset == 0,
               "detect RAR5 in a sparse file larger than 4 GiB");
        ::unlink(path);
    }
}

void TestVolumes() {
    const std::vector<std::wstring> names = {L"set.7z.001.mp4", L"set.7z.003.mp4", L"notes.txt"};
    const auto plan = detect::PlanVolumes(names, L"set.7z.001.mp4");
    Expect(plan.segmented, "disguised 7z volumes are segmented");
    Expect(plan.parts.size() == 2, "present disguised volumes are listed");
    Expect(plan.missing.size() == 1, "the gap is reported");
}

void TestVerdicts() {
    EngineFlags open_flags;
    AccumulateEngineFlags(open_flags, "ERROR: Cannot open archive (0xa0000058)");
    Expect(DecideEngineVerdict(open_flags, false) == EngineVerdict::OpenFormat, "cannot open is not a password error");

    EngineFlags password_flags;
    AccumulateEngineFlags(password_flags, "ERROR: Cannot open encrypted archive. Wrong password?");
    Expect(DecideEngineVerdict(password_flags, false) == EngineVerdict::WrongPassword, "encrypted open is a password error");

    EngineFlags crc_flags;
    AccumulateEngineFlags(crc_flags, "ERROR: CRC Failed in encrypted file. Wrong password?");
    Expect(DecideEngineVerdict(crc_flags, true) == EngineVerdict::Integrity, "crc with output stays integrity");
    Expect(DecideEngineVerdict(crc_flags, false) == EngineVerdict::WrongPassword, "crc with no output is a password failure");
}

}  // namespace

int main() {
    TestZipMathAndContainers();
    TestRarAndLargeFiles();
    TestVolumes();
    TestVerdicts();
    if (g_failures) {
        std::cerr << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "PASS: archive detection, volumes, and engine verdicts\n";
    return 0;
}
