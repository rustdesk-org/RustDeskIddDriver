#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../RustDeskIddDriver/ProfileValidation.h"
#include <filesystem>
#include <iosfwd>
#include <string>

namespace profiles {
constexpr size_t MaxInteractiveModes = 10;
constexpr CtlDisplayProfile DefaultHeader{IDD_PROFILE_VERSION, 0, {}, IDD_PROFILE_ENABLED};
struct File {
    CtlDisplayProfile header = DefaultHeader;
    std::vector<CtlDisplayMode> modes;
    bool automaticHdr = false;
};

UINT Number(const std::string& text);
std::vector<CtlDisplayMode> ReadInteractiveModes(std::istream& input);
CtlMonitorIdentity LoadIdentity(const std::filesystem::path& path);
File Load(const std::filesystem::path& path);
void ValidateTimings(const File& file);
std::filesystem::path ConnectorFile(const std::wstring& adapterId, UINT connector);
void Create(const std::filesystem::path& path, UINT connector);
std::vector<BYTE> Packet(const File& file, const GUID* attachmentId = nullptr, bool disableHdr = false);
} // namespace profiles
