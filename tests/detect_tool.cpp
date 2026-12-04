#include "../src/archive_detect.h"
#include "../src/engine_status.h"

#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--classify") {
        std::ifstream input(argv[2], std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        const bool entries = argc >= 4 && std::string(argv[3]) == "entries";
        EngineFlags flags;
        AccumulateEngineFlags(flags, text);
        const EngineVerdict verdict = DecideEngineVerdict(flags, entries);
        const char* name = "other";
        switch (verdict) {
            case EngineVerdict::WrongPassword: name = "wrong-password"; break;
            case EngineVerdict::Integrity: name = "integrity"; break;
            case EngineVerdict::OpenFormat: name = "open-format"; break;
            case EngineVerdict::MissingVolume: name = "missing-volume"; break;
            case EngineVerdict::DiskIo: name = "disk-io"; break;
            default: break;
        }
        std::cout << name << "\n";
        return 0;
    }
    if (argc >= 3 && std::string(argv[1]) == "--volumes") {
        std::ifstream input(argv[2]);
        std::vector<std::wstring> names;
        std::string line;
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            names.emplace_back(line.begin(), line.end());
        }
        std::wstring selected;
        if (argc >= 4) selected.assign(argv[3], argv[3] + std::strlen(argv[3]));
        const auto plan = detect::PlanVolumes(names, selected);
        std::cout << (plan.segmented ? "segmented" : "single") << " parts=" << plan.parts.size()
                  << " missing=" << plan.missing.size() << "\n";
        return plan.segmented || !plan.missing.empty() ? 0 : 1;
    }
    if (argc < 2) return 2;
    const auto found = detect::FindArchivesInFile(argv[1]);
    if (found.empty()) {
        std::cout << "NONE\n";
        return 0;
    }
    uint8_t head[8] = {};
    {
        std::ifstream input(argv[1], std::ios::binary);
        if (input) input.read(reinterpret_cast<char*>(head), sizeof(head));
    }
    for (const auto& candidate : found) {
        const bool carve = detect::ShouldCarve(candidate, head, sizeof(head));
        std::cout << detect::KindNameAscii(candidate.kind) << " offset=" << candidate.offset
                  << " length=" << candidate.length << " score=" << candidate.score
                  << " carve=" << (carve ? "yes" : "no") << "\n";
    }
    return 0;
}
