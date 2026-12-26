#include "ProfileFile.h"
#include "../RustDeskIddDriver/DescriptorTimings.h"
#include <charconv>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")

namespace profiles {
namespace fs = std::filesystem;
using std::runtime_error;

UINT Number(const std::string& text)
{
    UINT value = 0;
    const char* end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw runtime_error("Expected an unsigned integer: " + text);
    return value;
}

static std::string Trim(const std::string& value)
{
    const auto first = value.find_first_not_of(" \t\r");
    return first == value.npos ? "" : value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
}

static CtlDisplayMode ParseMode(const std::string& value, char sizeSeparator = 'x', char rateSeparator = '@')
{
    const auto widthEnd = value.find(sizeSeparator);
    const auto heightEnd = value.rfind(rateSeparator);
    if (widthEnd == value.npos || heightEnd == value.npos || widthEnd >= heightEnd)
        throw runtime_error(std::string("Expected WIDTH") + sizeSeparator + "HEIGHT" +
                            rateSeparator + "NUMERATOR[/DENOMINATOR]");
    const auto rate = Trim(value.substr(heightEnd + 1));
    const auto slash = rate.find('/');
    return {Number(Trim(value.substr(0, widthEnd))),
            Number(Trim(value.substr(widthEnd + 1, heightEnd - widthEnd - 1))),
            Number(rate.substr(0, slash)), slash == rate.npos ? 1 : Number(rate.substr(slash + 1))};
}

static void ValidateModeList(std::vector<CtlDisplayMode>& modes, bool requireTexture)
{
    const auto status = display::ValidateModes(modes, requireTexture);
    if (status == display::ModeListStatus::TextureTooLarge)
        throw runtime_error("Display width and height must each fit the D3D11 texture limit of " +
                            std::to_string(D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) + " pixels");
    if (status != display::ModeListStatus::Valid) throw runtime_error("Invalid, duplicate or missing display mode");
}

std::vector<CtlDisplayMode> ReadInteractiveModes(std::istream& input)
{
    // After Ctrl+Z, the Windows console can supply input on the next menu command.
    if (input.eof() && !input.bad()) input.clear();

    // Consume the whole entry before parsing so a rejected line leaves no input for the next command.
    std::vector<std::string> lines;
    std::string line;
    while (lines.size() < MaxInteractiveModes) {
        if (!std::getline(input, line)) throw runtime_error("Mode input ended before the list was complete");
        line = Trim(line);
        if (line == "e") break;
        lines.push_back(std::move(line));
    }
    std::vector<CtlDisplayMode> modes;
    for (const auto& value : lines) modes.push_back(ParseMode(value, ',', ','));
    ValidateModeList(modes, true);
    return modes;
}

static GUID ParseGuid(const std::string& value)
{
    GUID id{};
    // CLSIDFromString also accepts ProgIDs. A profile specifies a GUID literal.
    if (value.size() != 38 || value.front() != '{' || value.back() != '}' ||
        FAILED(CLSIDFromString(std::wstring(value.begin(), value.end()).c_str(), &id)) || IsEqualGUID(id, GUID_NULL))
        throw runtime_error("Expected a nonzero braced GUID");
    return id;
}

static void SetFlag(UINT& flags, UINT bit, const std::string& value)
{
    if (value == "1") flags |= bit;
    else if (value == "0") flags &= ~bit;
    else throw runtime_error(bit == IDD_PROFILE_HDR ? "hdr must be auto, 0 or 1" : "Boolean values must be 0 or 1");
}

void ValidateTimings(const File& file)
{
    if (!(file.header.Flags & IDD_PROFILE_ENABLED)) return;
    display::DescriptorTimings timings;
    if (timings.Generate(file.modes, (file.header.Flags & IDD_PROFILE_HDR) != 0).empty())
        throw runtime_error("Cannot generate EDID for the configured modes");
    const auto result = timings.Validate(file.modes);
    if (result == display::SignalListStatus::Duplicate) throw runtime_error("Duplicate display modes resolve to the same Windows signal");
    if (result == display::SignalListStatus::InvalidFrequency) throw runtime_error("Display frequency cannot be represented by Windows");
}

using Fields = std::map<std::string, std::string>;

static CtlMonitorIdentity ParseIdentity(const Fields& fields)
{
    const auto connector = fields.find("connector");
    if (connector == fields.end()) throw runtime_error("Missing connector");
    const auto id = fields.find("id");
    if (id == fields.end()) throw runtime_error("Missing id");
    const auto index = Number(connector->second);
    if (index >= IDD_MAX_CONNECTORS) throw runtime_error("Connector out of range");
    return {index, ParseGuid(id->second)};
}

static File ParseSettings(const Fields& fields)
{
    File file;
    auto& header = file.header;
    header.Flags |= IDD_PROFILE_HDR | IDD_PROFILE_CURSOR;
    file.automaticHdr = true;
    const auto monitor = ParseIdentity(fields);
    header.ContainerId = monitor.ContainerId;
    header.ConnectorIndex = monitor.ConnectorIndex;
    for (const auto& [key, value] : fields) {
        if (key == "enabled") SetFlag(header.Flags, IDD_PROFILE_ENABLED, value);
        else if (key == "hdr") {
            file.automaticHdr = value == "auto";
            if (!file.automaticHdr) SetFlag(header.Flags, IDD_PROFILE_HDR, value);
        } else if (key == "cursor") SetFlag(header.Flags, IDD_PROFILE_CURSOR, value);
        else if (key == "edid") throw runtime_error("EDID import is not supported. Configure display timings with mode=.");
        else if (key != "id" && key != "connector") throw runtime_error("Unknown setting: " + key);
    }
    return file;
}

static Fields ReadFields(const fs::path& path, std::vector<CtlDisplayMode>* modes = nullptr)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) throw runtime_error("Cannot open profile");
    Fields fields;
    std::string line;
    for (size_t number = 1; std::getline(in, line); ++number) {
        if (number == 1 && line.compare(0, 3, "\xef\xbb\xbf") == 0) line.erase(0, 3);
        line = Trim(line);
        if (line.empty() || line.front() == '#') continue;
        const auto eq = line.find('=');
        if (eq == line.npos) throw runtime_error("Expected key=value on line " + std::to_string(number));
        const auto key = Trim(line.substr(0, eq));
        if (!modes && key != "connector" && key != "id") continue;
        const auto value = Trim(line.substr(eq + 1));
        if (key == "mode") {
            modes->push_back(ParseMode(value));
        } else if (!fields.emplace(key, value).second) throw runtime_error("Duplicate setting: " + key);
    }
    if (!in.eof()) throw runtime_error("Error reading profile");
    return fields;
}

CtlMonitorIdentity LoadIdentity(const fs::path& path)
{
    return ParseIdentity(ReadFields(path));
}

File Load(const fs::path& path)
{
    std::vector<CtlDisplayMode> modes;
    const auto fields = ReadFields(path, &modes);
    auto file = ParseSettings(fields);
    file.modes = std::move(modes);
    const bool enabled = (file.header.Flags & IDD_PROFILE_ENABLED) != 0;
    if (enabled || !file.modes.empty()) ValidateModeList(file.modes, enabled);
    return file;
}

fs::path ConnectorFile(const std::wstring& adapterId, UINT connector)
{
    // PnP instance IDs are case-insensitive. Use a fixed-size, filesystem-safe directory name.
    auto canonical = adapterId;
    for (auto& ch : canonical)
        if (ch >= L'a' && ch <= L'z') ch -= L'a' - L'A';
    constexpr size_t Sha256Bytes = 32;
    BYTE digest[Sha256Bytes];
    DWORD size = sizeof(digest);
    if (!CryptHashCertificate2(L"SHA256", 0, nullptr, reinterpret_cast<const BYTE*>(canonical.data()),
                               static_cast<DWORD>(canonical.size() * sizeof(wchar_t)), digest, &size))
        throw std::system_error(GetLastError(), std::system_category(), "Identify adapter profile directory");
    constexpr char hex[] = "0123456789abcdef";
    constexpr unsigned radix = sizeof(hex) - 1;
    std::string directory;
    for (BYTE value : digest) {
        directory += hex[value / radix];
        directory += hex[value % radix];
    }
    return fs::path(directory) / ("connector-" + std::to_string(connector) + ".profile");
}

void Create(const fs::path& path, UINT connector)
{
    if (connector >= IDD_MAX_CONNECTORS) throw runtime_error("Connector out of range");
    GUID id;
    if (FAILED(CoCreateGuid(&id))) throw runtime_error("Cannot generate a monitor GUID");
    wchar_t wideId[39];
    if (!StringFromGUID2(id, wideId, ARRAYSIZE(wideId))) throw runtime_error("Cannot format monitor GUID");
    std::string guid;
    for (const wchar_t* p = wideId; *p; ++p) guid.push_back(static_cast<char>(*p));
    std::ostringstream text;
    text << "connector=" << connector << "\nid=" << guid
         << "\nenabled=1\nhdr=auto\ncursor=1\nmode=1920x1080@60\n"
         << "mode=1920x1080@60000/1001\nmode=1920x1080@240\n"
         << "mode=2560x1440@60\nmode=2560x1440@120\nmode=2560x1440@144\n"
         << "mode=3840x2160@60\nmode=3840x2160@120\n";
    const auto data = text.str();
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) throw std::system_error(GetLastError(), std::system_category(), "Create profile");
    DWORD written = 0;
    const BOOL ok = WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    const DWORD error = ok ? ERROR_WRITE_FAULT : GetLastError();
    if (!ok || written != data.size()) {
        FILE_DISPOSITION_INFO remove{TRUE};
        SetFileInformationByHandle(handle, FileDispositionInfo, &remove, sizeof(remove));
        CloseHandle(handle);
        throw std::system_error(error, std::system_category(), "Write profile");
    }
    if (!CloseHandle(handle)) throw std::system_error(GetLastError(), std::system_category(), "Close profile");
}

std::vector<BYTE> Packet(const File& file, const GUID* attachmentId, bool disableHdr)
{
    auto header = file.header;
    if (disableHdr) header.Flags &= ~IDD_PROFILE_HDR;
    const size_t prefix = attachmentId ? offsetof(CtlSessionProfile, Profile) : 0;
    size_t modeBytes = 0;
    if (header.Flags & IDD_PROFILE_ENABLED) {
        const size_t available = MAXDWORD - prefix - sizeof(header);
        if (file.modes.size() > available / sizeof(CtlDisplayMode))
            throw runtime_error("Profile exceeds the IOCTL buffer size");
        header.ModeCount = static_cast<UINT>(file.modes.size());
        modeBytes = file.modes.size() * sizeof(CtlDisplayMode);
    }
    std::vector<BYTE> data(prefix + sizeof(header) + modeBytes);
    if (attachmentId) memcpy(data.data(), attachmentId, sizeof(*attachmentId));
    BYTE* payload = data.data() + prefix;
    memcpy(payload, &header, sizeof(header));
    if (modeBytes) memcpy(payload + sizeof(header), file.modes.data(), modeBytes);
    return data;
}
} // namespace profiles
