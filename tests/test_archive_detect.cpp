#include "../src/archive_detect.h"
#include "../src/engine_status.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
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
    TestVolumes();
    TestVerdicts();
    if (g_failures) {
        std::cerr << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "PASS: archive detection, volumes, and engine verdicts\n";
    return 0;
}
