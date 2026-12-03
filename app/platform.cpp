#include "platform.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#endif

namespace atlas_repair_app {

#ifdef _WIN32

std::optional<std::filesystem::path> choose_model_file() {
    wchar_t file[32768] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = L"3D models (*.stl;*.obj)\0*.stl;*.obj\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file));
    ofn.lpstrTitle = L"Choose a model to repair";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&ofn)) return std::nullopt;
    return std::filesystem::path(file);
}

void show_in_folder(const std::filesystem::path& file) {
    const std::wstring args = L"/select,\"" + file.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

#else

namespace {

// Runs a command and returns the first line it prints, without the line break.
std::optional<std::string> first_line_of(const std::string& command) {
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) return std::nullopt;
    std::string line;
    std::array<char, 4096> buffer{};
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe)) {
        line += buffer.data();
        if (!line.empty() && line.back() == '\n') break;
    }
    const int status = pclose(pipe);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    if (status != 0 || line.empty()) return std::nullopt;
    return line;
}

// Single-quotes a string for /bin/sh.
std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}

} // namespace

std::optional<std::filesystem::path> choose_model_file() {
#ifdef __APPLE__
    const auto line = first_line_of(
        "osascript -e 'POSIX path of (choose file with prompt \"Choose a model to repair\" of type {\"stl\", \"obj\"})' 2>/dev/null");
#else
    auto line = first_line_of("zenity --file-selection --title='Choose a model to repair' "
                              "--file-filter='3D models | *.stl *.STL *.obj *.OBJ' 2>/dev/null");
    if (!line) {
        line = first_line_of("kdialog --getopenfilename . '3D models (*.stl *.STL *.obj *.OBJ)' 2>/dev/null");
    }
#endif
    if (!line) return std::nullopt;
    return std::filesystem::path(std::u8string(line->begin(), line->end()));
}

void show_in_folder(const std::filesystem::path& file) {
    const std::u8string u8 = file.u8string();
    const std::u8string dir8 = file.parent_path().u8string();
#ifdef __APPLE__
    const std::string command = "open -R " + shell_quote(std::string(u8.begin(), u8.end())) + " >/dev/null 2>&1 &";
#else
    const std::string command = "xdg-open " + shell_quote(std::string(dir8.begin(), dir8.end())) + " >/dev/null 2>&1 &";
    (void)u8;
#endif
    const int ignored = std::system(command.c_str());
    (void)ignored;
}

#endif

} // namespace atlas_repair_app
