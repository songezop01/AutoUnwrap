#pragma once

#include <algorithm>
#include <cctype>
#include <string>

// How an extractor's text output should be shown to the user.
// A pure open/format failure is never a wrong password. CRC text that also
// asks "wrong password?" is an integrity failure when files were produced,
// and a password failure when the run produced nothing.
enum class EngineVerdict {
    Other = 0,
    WrongPassword,
    Integrity,
    OpenFormat,
    MissingVolume,
    DiskIo
};

struct EngineFlags {
    bool password_hint = false;
    bool crc_failure = false;
    bool open_phrase = false;
    bool missing_volume = false;
    bool disk_io = false;
    bool explicit_error = false;
};

inline bool EngineContains(const std::string& haystack, const char* needle) {
    if (!needle || !*needle) return false;
    std::string lower = haystack;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    std::string wanted = needle;
    std::transform(wanted.begin(), wanted.end(), wanted.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return lower.find(wanted) != std::string::npos;
}

inline void AccumulateEngineFlags(EngineFlags& flags, const std::string& window) {
    if (window.empty()) return;
    if (EngineContains(window, "invalid password") || EngineContains(window, "wrong password")) {
        flags.password_hint = true;
    }
    if (EngineContains(window, "crc failed") || EngineContains(window, "checksum failed") ||
        EngineContains(window, "crc error") || EngineContains(window, "data error")) {
        // "Data error in encrypted file" is 7-Zip's corrupt-or-password signal.
        // Keep it on the CRC/integrity flag; the verdict decides whether it is
        // a password failure based on whether any file was produced.
        if (EngineContains(window, "crc failed") || EngineContains(window, "checksum failed") ||
            EngineContains(window, "crc error") ||
            (EngineContains(window, "data error") && EngineContains(window, "encrypt"))) {
            flags.crc_failure = true;
        }
    }
    if (EngineContains(window, "cannot open the file as") ||
        EngineContains(window, "can't open as archive") ||
        EngineContains(window, "can not open") ||
        EngineContains(window, "is not archive") ||
        EngineContains(window, "not an archive") ||
        EngineContains(window, "unsupported method") ||
        EngineContains(window, "cannot open archive") ||
        EngineContains(window, "can't open archive") ||
        EngineContains(window, "0xa0000058")) {
        flags.open_phrase = true;
    }
    if (EngineContains(window, "missing volume") ||
        EngineContains(window, "next volume") ||
        EngineContains(window, "previous volume") ||
        EngineContains(window, "cannot find volume") ||
        EngineContains(window, "can't find volume")) {
        flags.missing_volume = true;
    }
    if (EngineContains(window, "no space left") ||
        EngineContains(window, "disk full") ||
        EngineContains(window, "not enough space") ||
        EngineContains(window, "there is not enough space")) {
        flags.disk_io = true;
    }
    if (EngineContains(window, "error:") || EngineContains(window, "can't open") ||
        EngineContains(window, "cannot open") || EngineContains(window, "not an archive")) {
        flags.explicit_error = true;
    }
}

inline EngineVerdict DecideEngineVerdict(const EngineFlags& flags, bool has_entries) {
    if (flags.disk_io) return EngineVerdict::DiskIo;
    if (flags.missing_volume) return EngineVerdict::MissingVolume;
    // "Cannot open encrypted archive. Wrong password?" is a password failure.
    // "Cannot open archive" with no password wording is a format/open failure.
    if (flags.password_hint && flags.crc_failure && has_entries) return EngineVerdict::Integrity;
    if (flags.password_hint && !(flags.crc_failure && has_entries)) return EngineVerdict::WrongPassword;
    if (flags.crc_failure) return EngineVerdict::Integrity;
    if (flags.open_phrase) return EngineVerdict::OpenFormat;
    return EngineVerdict::Other;
}
