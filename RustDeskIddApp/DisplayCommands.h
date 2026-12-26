#pragma once
#include <windows.h>
#include <dxgi.h>
#include <filesystem>
#include <iostream>
#include <system_error>

namespace commands {
inline void PrintLine(HANDLE output, std::wstring line) {
    line += L"\r\n";
    std::cout.flush();
    DWORD mode{}, written{};
    if (GetConsoleMode(output, &mode)) {
        if (!WriteConsoleW(output, line.data(), static_cast<DWORD>(line.size()), &written, nullptr))
            throw std::system_error(GetLastError(), std::system_category(), "Write console output");
        if (written != line.size()) throw std::runtime_error("Incomplete console output");
        return;
    }
    const auto encode = [&](char* buffer, int size) {
        const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, line.data(),
                                              static_cast<int>(line.size()), buffer, size, nullptr, nullptr);
        if (!bytes) throw std::system_error(GetLastError(), std::system_category(), "Encode UTF-8 output");
        return bytes;
    };
    std::string utf8(encode(nullptr, 0), '\0');
    encode(utf8.data(), static_cast<int>(utf8.size()));
    if (!WriteFile(output, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr))
        throw std::system_error(GetLastError(), std::system_category(), "Write redirected output");
    if (written != utf8.size()) throw std::runtime_error("Incomplete redirected output");
}

inline void PrintProfilePath(const std::filesystem::path& path) {
    PrintLine(GetStdHandle(STD_OUTPUT_HANDLE), L"Display profile: " + path.native());
}

struct IoBuffer {
    void* data;
    DWORD bytes;
};

struct DriverRequest {
    DWORD code;
    IoBuffer input;
    const wchar_t* adapterId = nullptr;
    IoBuffer sdrInput{};

    template<class Submit> DWORD Send(Submit submit) const {
        const DWORD error = submit(input);
        if (error != ERROR_NOT_SUPPORTED || !sdrInput.bytes) return error;
        std::cerr << "hdr=auto: HDR profile request returned Win32 " << error << ". Retrying in SDR.\n";
        return submit(sdrInput);
    }
};

DWORD Control(const DriverRequest& request, IoBuffer output = {});
UINT Index(const wchar_t* text);
void PrintGpu(HANDLE output, UINT index, const DXGI_ADAPTER_DESC1& gpu);
void GpuCommand(int argc, wchar_t** argv, const wchar_t* adapter);
void OutputCommand(int argc, wchar_t** argv, const wchar_t* adapter);
} // namespace commands
