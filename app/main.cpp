// Atlas Repair desktop application.
//
// One window: drop a file, pick what is wrong with it, read the before/after
// scorecard, save the repaired copy. The repair itself is the same engine the
// command-line tool uses.

#include "atlas_repair/pipeline.hpp"
#include "atlas_repair/types.hpp"

#include "platform.hpp"
#include "png.hpp"

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

using atlas_repair::DefectCounts;
using atlas_repair::PipelineResult;

static const unsigned char kFontData[] = {
#include "font_roboto_medium.inc"
};

std::string utf8(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::filesystem::path path_from_utf8(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

// ---------------------------------------------------------------------------------
// The few OpenGL calls the application makes itself, loaded by name so that no
// OpenGL development headers are needed to build.
// ---------------------------------------------------------------------------------
#ifdef _WIN32
#define ATLAS_GL_CALL __stdcall
#else
#define ATLAS_GL_CALL
#endif

struct Gl {
    void (ATLAS_GL_CALL* Viewport)(int, int, int, int) = nullptr;
    void (ATLAS_GL_CALL* ClearColor)(float, float, float, float) = nullptr;
    void (ATLAS_GL_CALL* Clear)(unsigned) = nullptr;
    void (ATLAS_GL_CALL* PixelStorei)(unsigned, int) = nullptr;
    void (ATLAS_GL_CALL* ReadPixels)(int, int, int, int, unsigned, unsigned, void*) = nullptr;
    void (ATLAS_GL_CALL* GenTextures)(int, unsigned*) = nullptr;
    void (ATLAS_GL_CALL* BindTexture)(unsigned, unsigned) = nullptr;
    void (ATLAS_GL_CALL* TexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) = nullptr;
    void (ATLAS_GL_CALL* GenFramebuffers)(int, unsigned*) = nullptr;
    void (ATLAS_GL_CALL* BindFramebuffer)(unsigned, unsigned) = nullptr;
    void (ATLAS_GL_CALL* FramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int) = nullptr;
    unsigned (ATLAS_GL_CALL* CheckFramebufferStatus)(unsigned) = nullptr;

    bool load(bool need_framebuffer_objects) {
        auto get = [](const char* name) { return glfwGetProcAddress(name); };
        Viewport = reinterpret_cast<decltype(Viewport)>(get("glViewport"));
        ClearColor = reinterpret_cast<decltype(ClearColor)>(get("glClearColor"));
        Clear = reinterpret_cast<decltype(Clear)>(get("glClear"));
        PixelStorei = reinterpret_cast<decltype(PixelStorei)>(get("glPixelStorei"));
        ReadPixels = reinterpret_cast<decltype(ReadPixels)>(get("glReadPixels"));
        GenTextures = reinterpret_cast<decltype(GenTextures)>(get("glGenTextures"));
        BindTexture = reinterpret_cast<decltype(BindTexture)>(get("glBindTexture"));
        TexImage2D = reinterpret_cast<decltype(TexImage2D)>(get("glTexImage2D"));
        GenFramebuffers = reinterpret_cast<decltype(GenFramebuffers)>(get("glGenFramebuffers"));
        BindFramebuffer = reinterpret_cast<decltype(BindFramebuffer)>(get("glBindFramebuffer"));
        FramebufferTexture2D = reinterpret_cast<decltype(FramebufferTexture2D)>(get("glFramebufferTexture2D"));
        CheckFramebufferStatus = reinterpret_cast<decltype(CheckFramebufferStatus)>(get("glCheckFramebufferStatus"));
        const bool basic = Viewport && ClearColor && Clear && PixelStorei && ReadPixels;
        const bool fbo = GenTextures && BindTexture && TexImage2D && GenFramebuffers && BindFramebuffer &&
                         FramebufferTexture2D && CheckFramebufferStatus;
        return basic && (fbo || !need_framebuffer_objects);
    }
};

constexpr unsigned kGlColorBufferBit = 0x00004000;
constexpr unsigned kGlTexture2D = 0x0DE1;
constexpr unsigned kGlRgba = 0x1908;
constexpr unsigned kGlUnsignedByte = 0x1401;
constexpr unsigned kGlPackAlignment = 0x0D05;
constexpr unsigned kGlFramebuffer = 0x8D40;
constexpr unsigned kGlColorAttachment0 = 0x8CE0;
constexpr unsigned kGlFramebufferComplete = 0x8CD5;

// ---------------------------------------------------------------------------------
// Application state
// ---------------------------------------------------------------------------------
enum class Screen { Drop, Ready, Running, Done, Failed };
enum class Preset { BrokenModel = 0, PreSupported = 1 };

struct App {
    Screen screen = Screen::Drop;
    float scale = 1.0f;

    std::filesystem::path input;
    uintmax_t input_bytes = 0;
    Preset preset = Preset::BrokenModel;
    bool fill_cavities = false;
    int threads = 0;
    std::string notice; // shown under the drop zone, e.g. after dropping an unsupported file

    std::thread worker;
    std::mutex mutex;
    std::string stage;           // guarded by mutex
    std::atomic<bool> finished{false};
    PipelineResult result;       // written by the worker, read after `finished`
    std::chrono::steady_clock::time_point started;
    std::filesystem::path temp_output;

    std::filesystem::path saved_path;
    std::string save_error;
    std::string failure;

    std::vector<std::string> dropped; // filled by the GLFW drop callback
};

int default_threads() {
    const unsigned hw = std::thread::hardware_concurrency();
    // One thread is left for the window so it stays responsive.
    return hw > 1 ? static_cast<int>(hw) - 1 : 1;
}

std::string lower_extension(const std::filesystem::path& p) {
    std::string ext = utf8(p.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

void open_file(App& app, const std::filesystem::path& file) {
    const std::string ext = lower_extension(file);
    std::error_code ec;
    if (ext != ".stl" && ext != ".obj") {
        app.notice = "That file is not an .stl or .obj model.";
        return;
    }
    if (!std::filesystem::is_regular_file(file, ec)) {
        app.notice = "That file could not be opened.";
        return;
    }
    app.input = file;
    app.input_bytes = std::filesystem::file_size(file, ec);
    app.notice.clear();
    app.saved_path.clear();
    app.save_error.clear();
    app.failure.clear();
    app.screen = Screen::Ready;
}

void start_repair(App& app) {
    if (app.worker.joinable()) app.worker.join();
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec) / "atlas-repair";
    std::filesystem::create_directories(dir, ec);
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    app.temp_output = dir / path_from_utf8("result_" + std::to_string(stamp) + ".stl");

    atlas_repair::PipelineRequest request;
    request.input_path = app.input;
    request.output_path = app.temp_output;
    request.options.mode = app.preset == Preset::BrokenModel ? atlas_repair::Mode::Auto : atlas_repair::Mode::Union;
    request.options.threads = app.threads > 0 ? app.threads : default_threads();
    request.options.fill_cavities = app.fill_cavities;
    request.progress = [&app](std::string_view stage) {
        std::lock_guard<std::mutex> lock(app.mutex);
        app.stage.assign(stage);
    };

    {
        std::lock_guard<std::mutex> lock(app.mutex);
        app.stage = "Starting";
    }
    app.finished = false;
    app.saved_path.clear();
    app.save_error.clear();
    app.started = std::chrono::steady_clock::now();
    app.screen = Screen::Running;
    app.worker = std::thread([&app, request]() {
        PipelineResult result;
        try {
            result = atlas_repair::run_pipeline(request);
        } catch (const std::exception& e) {
            result.exit_code = 1;
            result.error_message = e.what();
        } catch (...) {
            result.exit_code = 1;
            result.error_message = "Unexpected error";
        }
        app.result = std::move(result);
        app.finished = true;
    });
}

// NAME_repaired.stl next to the input; NAME_repaired_2.stl and so on if that exists.
std::filesystem::path free_output_path(const std::filesystem::path& input) {
    const std::u8string stem = input.stem().u8string();
    for (int n = 1; n < 10000; ++n) {
        std::u8string name = stem + u8"_repaired";
        if (n > 1) {
            const std::string suffix = "_" + std::to_string(n);
            name += std::u8string(suffix.begin(), suffix.end());
        }
        name += u8".stl";
        std::filesystem::path candidate = input.parent_path() / std::filesystem::path(name);
        std::error_code ec;
        if (!std::filesystem::exists(candidate, ec)) return candidate;
    }
    return input.parent_path() / std::filesystem::path(stem + u8"_repaired_new.stl");
}

void save_result(App& app) {
    const std::filesystem::path target = free_output_path(app.input);
    std::error_code ec;
    std::filesystem::copy_file(app.temp_output, target, std::filesystem::copy_options::none, ec);
    if (ec) {
        app.save_error = "Could not save next to the original file: " + ec.message();
        return;
    }
    app.saved_path = target;
    app.save_error.clear();
}

void reset(App& app) {
    if (app.worker.joinable()) app.worker.join();
    std::error_code ec;
    if (!app.temp_output.empty()) std::filesystem::remove(app.temp_output, ec);
    app.temp_output.clear();
    app.input.clear();
    app.saved_path.clear();
    app.save_error.clear();
    app.failure.clear();
    app.notice.clear();
    app.screen = Screen::Drop;
}

// ---------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------
namespace color {
const ImU32 background = IM_COL32(246, 247, 249, 255);
const ImU32 card = IM_COL32(255, 255, 255, 255);
const ImU32 border = IM_COL32(214, 219, 227, 255);
const ImU32 text = IM_COL32(17, 24, 39, 255);
const ImU32 muted = IM_COL32(100, 109, 123, 255);
const ImU32 primary = IM_COL32(37, 99, 235, 255);
const ImU32 primary_soft = IM_COL32(232, 240, 254, 255);
const ImU32 good = IM_COL32(22, 128, 61, 255);
const ImU32 good_soft = IM_COL32(226, 245, 232, 255);
const ImU32 bad = IM_COL32(200, 38, 38, 255);
const ImU32 bad_soft = IM_COL32(253, 232, 232, 255);
const ImU32 warn = IM_COL32(180, 95, 6, 255);
const ImU32 warn_soft = IM_COL32(254, 243, 219, 255);
} // namespace color

ImVec4 vec(ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); }

void text_colored(ImU32 c, const char* s) {
    ImGui::PushStyleColor(ImGuiCol_Text, vec(c));
    ImGui::TextUnformatted(s);
    ImGui::PopStyleColor();
}

void text_centered(const char* s, ImU32 c, float size) {
    ImGui::PushFont(nullptr, size);
    const float w = ImGui::CalcTextSize(s).x;
    ImGui::SetCursorPosX((ImGui::GetWindowWidth() - w) * 0.5f);
    text_colored(c, s);
    ImGui::PopFont();
}

bool button(const char* label, ImVec2 size, bool primary) {
    if (primary) {
        ImGui::PushStyleColor(ImGuiCol_Button, vec(color::primary));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, vec(IM_COL32(29, 78, 216, 255)));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, vec(IM_COL32(30, 64, 175, 255)));
        ImGui::PushStyleColor(ImGuiCol_Text, vec(IM_COL32(255, 255, 255, 255)));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, vec(color::card));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, vec(color::primary_soft));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, vec(IM_COL32(210, 225, 252, 255)));
        ImGui::PushStyleColor(ImGuiCol_Text, vec(color::text));
    }
    const bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return pressed;
}

void centered_x(float width) { ImGui::SetCursorPosX((ImGui::GetWindowWidth() - width) * 0.5f); }

std::string human_size(uintmax_t bytes) {
    char buf[64];
    if (bytes >= 1024ull * 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f KB", std::max(1.0, static_cast<double>(bytes) / 1024.0));
    }
    return buf;
}

std::string with_separators(uint64_t n) {
    std::string digits = std::to_string(n);
    for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3) digits.insert(static_cast<size_t>(i), ",");
    return digits;
}

void draw_check(ImDrawList* dl, ImVec2 c, float r, ImU32 col) {
    const ImVec2 pts[3] = {{c.x - r * 0.55f, c.y + r * 0.05f}, {c.x - r * 0.12f, c.y + r * 0.45f}, {c.x + r * 0.6f, c.y - r * 0.4f}};
    dl->AddPolyline(pts, 3, col, ImDrawFlags_None, r * 0.28f);
}

void draw_cross(ImDrawList* dl, ImVec2 c, float r, ImU32 col) {
    dl->AddLine({c.x - r * 0.45f, c.y - r * 0.45f}, {c.x + r * 0.45f, c.y + r * 0.45f}, col, r * 0.28f);
    dl->AddLine({c.x - r * 0.45f, c.y + r * 0.45f}, {c.x + r * 0.45f, c.y - r * 0.45f}, col, r * 0.28f);
}

void draw_header(const App& app) {
    const float s = app.scale;
    ImGui::Dummy({0, 14 * s});
    text_centered("Atlas Repair", color::text, 30.0f);
    text_centered("Fix 3D models so they print", color::muted, 16.0f);
    ImGui::Dummy({0, 10 * s});
}

void draw_file_line(const App& app) {
    const std::string line = utf8(app.input.filename()) + "   (" + human_size(app.input_bytes) + ")";
    text_centered(line.c_str(), color::text, 18.0f);
}

void draw_drop_screen(App& app) {
    const float s = app.scale;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float width = ImGui::GetWindowWidth() - 96 * s;
    const float height = 330 * s;
    centered_x(width);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1 = {p0.x + width, p0.y + height};
    dl->AddRectFilled(p0, p1, color::card, 16 * s);

    // Dashed outline.
    const float dash = 12 * s, gap = 8 * s, inset = 1 * s;
    for (float x = p0.x + 18 * s; x < p1.x - 18 * s; x += dash + gap) {
        const float x2 = std::min(x + dash, p1.x - 18 * s);
        dl->AddLine({x, p0.y + inset}, {x2, p0.y + inset}, color::primary, 2 * s);
        dl->AddLine({x, p1.y - inset}, {x2, p1.y - inset}, color::primary, 2 * s);
    }
    for (float y = p0.y + 18 * s; y < p1.y - 18 * s; y += dash + gap) {
        const float y2 = std::min(y + dash, p1.y - 18 * s);
        dl->AddLine({p0.x + inset, y}, {p0.x + inset, y2}, color::primary, 2 * s);
        dl->AddLine({p1.x - inset, y}, {p1.x - inset, y2}, color::primary, 2 * s);
    }

    // Arrow pointing into a tray.
    const ImVec2 c = {(p0.x + p1.x) * 0.5f, p0.y + 84 * s};
    dl->AddLine({c.x, c.y - 34 * s}, {c.x, c.y + 14 * s}, color::primary, 5 * s);
    const ImVec2 head[3] = {{c.x - 18 * s, c.y - 4 * s}, {c.x, c.y + 16 * s}, {c.x + 18 * s, c.y - 4 * s}};
    dl->AddPolyline(head, 3, color::primary, ImDrawFlags_None, 5 * s);
    const ImVec2 tray[4] = {{c.x - 38 * s, c.y + 12 * s}, {c.x - 38 * s, c.y + 34 * s}, {c.x + 38 * s, c.y + 34 * s}, {c.x + 38 * s, c.y + 12 * s}};
    dl->AddPolyline(tray, 4, color::primary, ImDrawFlags_None, 5 * s);

    ImGui::SetCursorScreenPos({p0.x, p0.y + 142 * s});
    text_centered("Drop an .stl or .obj file here", color::text, 24.0f);
    ImGui::Dummy({0, 4 * s});
    text_centered("or", color::muted, 16.0f);
    ImGui::Dummy({0, 6 * s});
    const ImVec2 size = {200 * s, 46 * s};
    centered_x(size.x);
    ImGui::PushFont(nullptr, 18.0f);
    if (button("Choose File", size, true)) {
        if (auto chosen = atlas_repair_app::choose_model_file()) {
            open_file(app, *chosen);
        } else {
            app.notice = "No file was chosen. You can also drag a file onto this window.";
        }
    }
    ImGui::PopFont();

    ImGui::SetCursorScreenPos({p0.x, p1.y + 14 * s});
    if (!app.notice.empty()) {
        text_centered(app.notice.c_str(), color::warn, 16.0f);
    }
    ImGui::Dummy({0, 6 * s});
    text_centered("Your original file is never changed. The repaired copy is saved separately.", color::muted, 15.0f);
}

bool preset_card(const App& app, const char* id, const char* title, const char* line1, const char* line2, bool selected,
                 ImVec2 size) {
    const float s = app.scale;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1 = {p0.x + size.x, p0.y + size.y};
    const bool pressed = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, selected ? color::primary_soft : color::card, 12 * s);
    dl->AddRect(p0, p1, selected || hovered ? color::primary : color::border, 12 * s, ImDrawFlags_None, (selected ? 2.5f : 1.5f) * s);

    // Radio mark.
    const ImVec2 rc = {p0.x + 26 * s, p0.y + 30 * s};
    dl->AddCircle(rc, 9 * s, selected ? color::primary : color::border, 24, 2 * s);
    if (selected) dl->AddCircleFilled(rc, 5 * s, color::primary, 24);

    ImFont* font = ImGui::GetFont();
    dl->AddText(font, 19 * s, {p0.x + 46 * s, p0.y + 19 * s}, color::text, title);
    dl->AddText(font, 15 * s, {p0.x + 20 * s, p0.y + 58 * s}, color::muted, line1);
    dl->AddText(font, 15 * s, {p0.x + 20 * s, p0.y + 80 * s}, color::muted, line2);
    return pressed;
}

void draw_ready_screen(App& app) {
    const float s = app.scale;
    draw_file_line(app);
    ImGui::Dummy({0, 14 * s});
    text_centered("What needs fixing?", color::text, 20.0f);
    ImGui::Dummy({0, 8 * s});

    const float total = ImGui::GetWindowWidth() - 96 * s;
    const float gap = 16 * s;
    const ImVec2 size = {(total - gap) * 0.5f, 116 * s};
    centered_x(total);
    if (preset_card(app, "##broken", "Fix Broken Model", "Holes, flipped faces, or a slicer saying", "\"not watertight\" or \"non-manifold\".",
                    app.preset == Preset::BrokenModel, size)) {
        app.preset = Preset::BrokenModel;
    }
    ImGui::SameLine(0, gap);
    if (preset_card(app, "##supported", "Fix Pre-Supported STL", "A model already fused with its supports,", "or parts that overlap. Makes one solid.",
                    app.preset == Preset::PreSupported, size)) {
        app.preset = Preset::PreSupported;
    }

    ImGui::Dummy({0, 12 * s});
    centered_x(total);
    ImGui::BeginGroup();
    ImGui::PushFont(nullptr, 15.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, vec(color::muted));
    ImGui::PushStyleColor(ImGuiCol_Header, vec(color::background));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, vec(color::primary_soft));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, vec(color::primary_soft));
    const bool open = ImGui::TreeNodeEx("Advanced", ImGuiTreeNodeFlags_SpanLabelWidth);
    ImGui::PopStyleColor(4);
    if (open) {
        ImGui::PushStyleColor(ImGuiCol_Text, vec(color::text));
        ImGui::Checkbox("Fill sealed hollow spaces inside the model", &app.fill_cavities);
        int threads = app.threads > 0 ? app.threads : default_threads();
        const int max_threads = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
        ImGui::SetNextItemWidth(220 * s);
        if (ImGui::SliderInt("Processor threads", &threads, 1, max_threads)) app.threads = threads;
        ImGui::PopStyleColor();
        ImGui::TreePop();
    }
    ImGui::PopFont();
    ImGui::EndGroup();

    ImGui::Dummy({0, 12 * s});
    const ImVec2 big = {260 * s, 52 * s};
    centered_x(big.x);
    ImGui::PushFont(nullptr, 20.0f);
    if (button("Repair", big, true)) start_repair(app);
    ImGui::PopFont();
    ImGui::Dummy({0, 6 * s});
    const ImVec2 secondary_size = {260 * s, 38 * s};
    centered_x(secondary_size.x);
    if (button("Choose a different file", secondary_size, false)) reset(app);
}

void draw_running_screen(App& app) {
    const float s = app.scale;
    draw_file_line(app);
    ImGui::Dummy({0, 60 * s});
    std::string stage;
    {
        std::lock_guard<std::mutex> lock(app.mutex);
        stage = app.stage;
    }
    text_centered("Repairing...", color::text, 24.0f);
    ImGui::Dummy({0, 10 * s});
    const float width = ImGui::GetWindowWidth() - 240 * s;
    centered_x(width);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, vec(color::primary));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, vec(color::border));
    // A negative fraction draws a moving bar: the engine reports stages, not a percentage.
    ImGui::ProgressBar(-1.0f * static_cast<float>(ImGui::GetTime()), {width, 14 * s}, "");
    ImGui::PopStyleColor(2);
    ImGui::Dummy({0, 10 * s});
    text_centered(stage.c_str(), color::muted, 17.0f);
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - app.started).count();
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%d:%02d elapsed", static_cast<int>(elapsed) / 60, static_cast<int>(elapsed) % 60);
    text_centered(buf, color::muted, 15.0f);
    ImGui::Dummy({0, 30 * s});
    text_centered("Large or badly damaged files can take a few minutes.", color::muted, 15.0f);
}

struct Row {
    const char* label;
    std::string before;
    std::string after;
    bool before_ok;
    bool after_ok;
};

void draw_cell(const App& app, const std::string& value, bool ok, bool neutral) {
    const float s = app.scale;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight();
    if (!neutral) {
        const ImVec2 c = {p.x + 10 * s, p.y + h * 0.5f};
        dl->AddCircleFilled(c, 10 * s, ok ? color::good_soft : color::bad_soft, 24);
        if (ok) draw_check(dl, c, 9 * s, color::good);
        else draw_cross(dl, c, 9 * s, color::bad);
    }
    ImGui::SetCursorScreenPos({p.x + 28 * s, p.y});
    text_colored(neutral ? color::muted : (ok ? color::good : color::bad), value.c_str());
}

void draw_done_screen(App& app) {
    const float s = app.scale;
    const PipelineResult& r = app.result;
    const DefectCounts& b = r.audit_before.defects;
    const DefectCounts& a = r.audit_after.defects;
    const bool changed = r.applied != "none";

    draw_file_line(app);
    ImGui::Dummy({0, 8 * s});

    // Verdict banner.
    const char* verdict;
    ImU32 fg, bg;
    if (r.clean && !changed) {
        verdict = "No problems found. This file is already watertight.";
        fg = color::good; bg = color::good_soft;
    } else if (r.clean) {
        verdict = "Repaired. The model is watertight and ready to slice.";
        fg = color::good; bg = color::good_soft;
    } else {
        verdict = "Improved, but some problems remain. See the table below.";
        fg = color::warn; bg = color::warn_soft;
    }
    const float total = ImGui::GetWindowWidth() - 96 * s;
    centered_x(total);
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1 = {p0.x + total, p0.y + 48 * s};
        dl->AddRectFilled(p0, p1, bg, 10 * s);
        const ImVec2 c = {p0.x + 28 * s, (p0.y + p1.y) * 0.5f};
        if (r.clean) draw_check(dl, c, 12 * s, fg);
        else dl->AddText(ImGui::GetFont(), 22 * s, {c.x - 4 * s, c.y - 12 * s}, fg, "!");
        dl->AddText(ImGui::GetFont(), 18 * s, {p0.x + 52 * s, p0.y + 14 * s}, fg, verdict);
        ImGui::Dummy({total, 48 * s});
    }
    ImGui::Dummy({0, 8 * s});

    char change[64];
    std::snprintf(change, sizeof(change), "%.4f mm", r.surface_moved_max_mm);
    const Row rows[] = {
        {"Holes", with_separators(b.open_edges) + (b.open_edges == 1 ? " open edge" : " open edges"),
         with_separators(a.open_edges) + (a.open_edges == 1 ? " open edge" : " open edges"), b.open_edges == 0, a.open_edges == 0},
        {"Non-manifold edges", with_separators(b.non_manifold_edges), with_separators(a.non_manifold_edges),
         b.non_manifold_edges == 0, a.non_manifold_edges == 0},
        {"Self-intersections", with_separators(b.self_intersecting_faces) + " faces", with_separators(a.self_intersecting_faces) + " faces",
         b.self_intersecting_faces == 0, a.self_intersecting_faces == 0},
        {"Watertight solid", b.is_watertight_and_clean() ? "Yes" : "No", a.is_watertight_and_clean() ? "Yes" : "No",
         b.is_watertight_and_clean(), a.is_watertight_and_clean()},
    };

    centered_x(total);
    ImGui::PushStyleColor(ImGuiCol_TableBorderLight, vec(color::border));
    ImGui::PushStyleColor(ImGuiCol_TableBorderStrong, vec(color::border));
    ImGui::PushStyleColor(ImGuiCol_TableRowBg, vec(color::card));
    ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, vec(color::card));
    ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, vec(IM_COL32(236, 239, 244, 255)));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {14 * s, 9 * s});
    ImGui::PushFont(nullptr, 17.0f);
    if (ImGui::BeginTable("scorecard", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersOuter | ImGuiTableFlags_RowBg,
                          {total, 0})) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 1.15f);
        ImGui::TableSetupColumn("Before", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("After", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, vec(color::muted));
        ImGui::TableHeadersRow();
        ImGui::PopStyleColor();
        for (const Row& row : rows) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            text_colored(color::text, row.label);
            ImGui::TableSetColumnIndex(1);
            draw_cell(app, row.before, row.before_ok, false);
            ImGui::TableSetColumnIndex(2);
            draw_cell(app, row.after, row.after_ok, false);
        }
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        text_colored(color::text, "Max shape change");
        ImGui::TableSetColumnIndex(1);
        draw_cell(app, "-", true, true);
        ImGui::TableSetColumnIndex(2);
        draw_cell(app, changed ? change : "none", true, false);
        ImGui::EndTable();
    }
    ImGui::PopFont();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(5);

    // Plain notes about anything the table does not show.
    ImGui::Dummy({0, 4 * s});
    ImGui::PushFont(nullptr, 15.0f);
    char note[256];
    std::snprintf(note, sizeof(note), "%s triangles before, %s after.  %s separate %s before, %s after.  Took %.1f s.",
                  with_separators(b.triangles).c_str(), with_separators(a.triangles).c_str(), with_separators(b.shells).c_str(),
                  b.shells == 1 ? "shell" : "shells", with_separators(a.shells).c_str(), r.wall_seconds);
    centered_x(total);
    text_colored(color::muted, note);
    if (r.holes_closed > 0) {
        std::snprintf(note, sizeof(note), "%s %s closed with new surface (the largest about %.1f mm across).",
                      with_separators(r.holes_closed).c_str(), r.holes_closed == 1 ? "hole" : "holes", r.largest_hole_span_mm);
        centered_x(total);
        text_colored(color::muted, note);
    }
    if (a.non_manifold_vertices > 0) {
        std::snprintf(note, sizeof(note), "%s points remain where the surface touches itself.",
                      with_separators(a.non_manifold_vertices).c_str());
        centered_x(total);
        text_colored(color::warn, note);
    }
    if (r.input_samples_outside > 0) {
        std::snprintf(note, sizeof(note), "Some surface with no thickness could not be kept (up to %.2f mm from the result).",
                      r.input_outside_max_mm);
        centered_x(total);
        text_colored(color::warn, note);
    }
    if (a.inverted_shells > 0 && r.applied == "union") {
        std::snprintf(note, sizeof(note), "%s sealed hollow %s inside the model. Advanced has an option to fill them.",
                      with_separators(a.inverted_shells).c_str(), a.inverted_shells == 1 ? "space is" : "spaces are");
        centered_x(total);
        text_colored(color::muted, note);
    }
    ImGui::PopFont();

    ImGui::Dummy({0, 10 * s});
    const ImVec2 big = {280 * s, 52 * s};
    if (app.saved_path.empty()) {
        centered_x(big.x);
        ImGui::PushFont(nullptr, 20.0f);
        if (button("Save Repaired File", big, true)) save_result(app);
        ImGui::PopFont();
        if (!app.save_error.empty()) {
            ImGui::Dummy({0, 4 * s});
            text_centered(app.save_error.c_str(), color::bad, 15.0f);
        }
    } else {
        const std::string saved = "Saved as " + utf8(app.saved_path.filename()) + ", next to your original file.";
        text_centered(saved.c_str(), color::good, 17.0f);
        ImGui::Dummy({0, 4 * s});
        const ImVec2 mid = {200 * s, 40 * s};
        centered_x(mid.x);
        if (button("Show in folder", mid, false)) atlas_repair_app::show_in_folder(app.saved_path);
    }
    ImGui::Dummy({0, 6 * s});
    const ImVec2 secondary_size = {280 * s, 38 * s};
    centered_x(secondary_size.x);
    if (button("Repair another file", secondary_size, false)) reset(app);
}

void draw_failed_screen(App& app) {
    const float s = app.scale;
    draw_file_line(app);
    ImGui::Dummy({0, 50 * s});
    text_centered("This file could not be repaired.", color::bad, 22.0f);
    ImGui::Dummy({0, 8 * s});
    const float total = ImGui::GetWindowWidth() - 140 * s;
    centered_x(total);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + total);
    text_colored(color::muted, app.failure.c_str());
    ImGui::PopTextWrapPos();
    ImGui::Dummy({0, 24 * s});
    const ImVec2 size = {260 * s, 44 * s};
    centered_x(size.x);
    if (button("Try another file", size, true)) reset(app);
}

void draw(App& app) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, vec(color::background));
    ImGui::Begin("main", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    draw_header(app);
    switch (app.screen) {
        case Screen::Drop: draw_drop_screen(app); break;
        case Screen::Ready: draw_ready_screen(app); break;
        case Screen::Running: draw_running_screen(app); break;
        case Screen::Done: draw_done_screen(app); break;
        case Screen::Failed: draw_failed_screen(app); break;
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

void update(App& app) {
    if (!app.dropped.empty()) {
        // A drop while a repair is running is ignored; otherwise the first file is opened.
        if (app.screen != Screen::Running) {
            if (app.screen == Screen::Done || app.screen == Screen::Failed) reset(app);
            open_file(app, path_from_utf8(app.dropped.front()));
        }
        app.dropped.clear();
    }
    if (app.screen == Screen::Running && app.finished) {
        if (app.worker.joinable()) app.worker.join();
        if (app.result.exit_code == 1) {
            app.failure = app.result.error_message.empty() ? "Unknown error" : app.result.error_message;
            app.screen = Screen::Failed;
        } else {
            app.screen = Screen::Done;
        }
    }
}

// ---------------------------------------------------------------------------------
// Command line (used by the self-test; a normal user never needs it)
// ---------------------------------------------------------------------------------
struct Args {
    std::optional<std::string> open;       // file to open at start
    std::optional<std::string> selftest;   // run this file through the whole flow, then exit
    std::optional<std::string> shots_dir;  // write a PNG of each screen here
    Preset preset = Preset::BrokenModel;
    bool offscreen = false;                // render without a window system (Linux, Mesa)
    int width = 900;
    int height = 660;
};

Args parse_args(const std::vector<std::string>& argv) {
    Args args;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        auto value = [&]() -> std::string { return i + 1 < argv.size() ? argv[++i] : std::string(); };
        if (a == "--selftest") args.selftest = value();
        else if (a == "--shots") args.shots_dir = value();
        else if (a == "--preset") args.preset = value() == "supported" ? Preset::PreSupported : Preset::BrokenModel;
        else if (a == "--offscreen") args.offscreen = true;
        else if (a == "--size") {
            const std::string v = value();
            const size_t x = v.find('x');
            if (x != std::string::npos) {
                args.width = std::max(320, std::atoi(v.substr(0, x).c_str()));
                args.height = std::max(240, std::atoi(v.substr(x + 1).c_str()));
            }
        } else if (!a.empty() && a[0] != '-') args.open = a;
    }
    return args;
}

void drop_callback(GLFWwindow* window, int count, const char** paths) {
    App* app = static_cast<App*>(glfwGetWindowUserPointer(window));
    for (int i = 0; i < count; ++i) app->dropped.emplace_back(paths[i]);
}

int run(const std::vector<std::string>& argv) {
    const Args args = parse_args(argv);

    glfwSetErrorCallback([](int code, const char* description) {
        std::fprintf(stderr, "AtlasRepair: window system error %d: %s\n", code, description);
    });
    if (args.offscreen) {
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_NULL);
    }
    if (!glfwInit()) return 1;
#ifdef __APPLE__
    const char* glsl_version = "#version 150";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, 1);
#else
    const char* glsl_version = "#version 130";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
#endif
    if (args.offscreen) {
        glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
    }
    if (args.selftest) {
        // The self-test must not take keyboard focus from whatever else is running.
        glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
        glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
    }

    float scale = 1.0f;
    if (!args.offscreen) {
        if (GLFWmonitor* monitor = glfwGetPrimaryMonitor()) scale = ImGui_ImplGlfw_GetContentScaleForMonitor(monitor);
    }
    if (!(scale >= 0.5f && scale <= 4.0f)) scale = 1.0f;
    const int win_w = static_cast<int>(args.width * scale);
    const int win_h = static_cast<int>(args.height * scale);
    GLFWwindow* window = glfwCreateWindow(win_w, win_h, "Atlas Repair", nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        return 1;
    }
    glfwSetWindowSizeLimits(window, static_cast<int>(760 * scale), static_cast<int>(640 * scale), GLFW_DONT_CARE, GLFW_DONT_CARE);
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    Gl gl;
    if (!gl.load(args.offscreen)) {
        std::fprintf(stderr, "AtlasRepair: the graphics driver does not provide the OpenGL functions needed\n");
        glfwDestroyWindow(window);
        glfwTerminate();
        return 1;
    }

    // Without a window system there is no default framebuffer; draw into a texture.
    unsigned framebuffer = 0;
    if (args.offscreen) {
        unsigned texture = 0;
        gl.GenTextures(1, &texture);
        gl.BindTexture(kGlTexture2D, texture);
        gl.TexImage2D(kGlTexture2D, 0, static_cast<int>(kGlRgba), win_w, win_h, 0, kGlRgba, kGlUnsignedByte, nullptr);
        gl.GenFramebuffers(1, &framebuffer);
        gl.BindFramebuffer(kGlFramebuffer, framebuffer);
        gl.FramebufferTexture2D(kGlFramebuffer, kGlColorAttachment0, kGlTexture2D, texture, 0);
        if (gl.CheckFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete) {
            std::fprintf(stderr, "AtlasRepair: could not create the off-screen drawing surface\n");
            glfwDestroyWindow(window);
            glfwTerminate();
            return 1;
        }
        gl.BindTexture(kGlTexture2D, 0);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // nothing is written next to the program
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ImGui::StyleColorsLight();
    ImGuiStyle& style = ImGui::GetStyle();
    style.FrameRounding = 8.0f;
    style.GrabRounding = 8.0f;
    style.FramePadding = {12.0f, 8.0f};
    style.ItemSpacing = {8.0f, 6.0f};
    style.WindowPadding = {0.0f, 0.0f};
    style.FrameBorderSize = 1.0f;
    style.Colors[ImGuiCol_Border] = vec(color::border);
    style.Colors[ImGuiCol_Text] = vec(color::text);
    style.Colors[ImGuiCol_CheckMark] = vec(color::primary);
    style.Colors[ImGuiCol_SliderGrab] = vec(color::primary);
    style.Colors[ImGuiCol_SliderGrabActive] = vec(color::primary);
    style.Colors[ImGuiCol_FrameBg] = vec(color::card);
    style.FontSizeBase = 16.0f;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;

    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false; // the bytes live in the executable
    io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(kFontData), static_cast<int>(sizeof(kFontData)), 16.0f, &font_config);

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init(glsl_version);

    App app;
    app.scale = scale;
    app.preset = args.preset;
    glfwSetWindowUserPointer(window, &app);
    glfwSetDropCallback(window, drop_callback);
    if (args.open) app.dropped.push_back(*args.open);

    // Self-test: drives the same code paths a user does and writes a screenshot of each
    // screen. Steps: 0 drop screen, 1 file opened, 2 running, 3 result, 4 saved.
    int test_step = 0;
    int frames_in_step = 0;
    int exit_code = 0;
    bool quit = false;
    std::optional<std::filesystem::path> pending_shot;
    const std::filesystem::path shots = args.shots_dir ? path_from_utf8(*args.shots_dir) : std::filesystem::path();
    if (args.shots_dir) {
        std::error_code ec;
        std::filesystem::create_directories(shots, ec);
    }
    auto shot = [&](const char* name) {
        if (args.shots_dir) pending_shot = shots / name;
    };

    while (!glfwWindowShouldClose(window) && !quit) {
        glfwPollEvents();
        if (!args.selftest && glfwGetWindowAttrib(window, GLFW_ICONIFIED) != 0) {
            ImGui_ImplGlfw_Sleep(20);
            continue;
        }
        update(app);

        if (args.selftest) {
            ++frames_in_step;
            // Each screen is drawn for a few frames before its picture is taken.
            if (test_step == 0 && frames_in_step == 4) {
                shot("1_drop.png");
            } else if (test_step == 0 && frames_in_step == 5) {
                app.dropped.push_back(*args.selftest);
                test_step = 1;
                frames_in_step = 0;
            } else if (test_step == 1 && frames_in_step == 4) {
                if (app.screen != Screen::Ready) {
                    exit_code = 3;
                    quit = true;
                }
                shot("2_choose.png");
            } else if (test_step == 1 && frames_in_step == 5) {
                start_repair(app);
                test_step = 2;
                frames_in_step = 0;
            } else if (test_step == 2 && frames_in_step == 2) {
                shot("3_running.png");
            } else if (test_step == 2 && frames_in_step > 2 && app.screen == Screen::Done) {
                test_step = 3;
                frames_in_step = 0;
            } else if (test_step == 2 && app.screen == Screen::Failed) {
                shot("4_failed.png");
                exit_code = 4;
                test_step = 5;
                frames_in_step = 0;
            } else if (test_step == 3 && frames_in_step == 4) {
                shot("4_result.png");
            } else if (test_step == 3 && frames_in_step == 5) {
                save_result(app);
                test_step = 4;
                frames_in_step = 0;
            } else if (test_step == 4 && frames_in_step == 4) {
                shot("5_saved.png");
            } else if (test_step == 4 && frames_in_step == 5) {
                // Summary for whoever ran the test: the engine's report plus where the file went.
                nlohmann::json summary = app.result.report_json;
                summary["saved_path"] = utf8(app.saved_path);
                summary["save_error"] = app.save_error;
                if (args.shots_dir) {
                    std::ofstream out(shots / "selftest.json", std::ios::binary | std::ios::trunc);
                    out << summary.dump(2) << "\n";
                }
                exit_code = (app.result.clean && !app.saved_path.empty()) ? 0 : 2;
                quit = true;
            } else if (test_step == 5 && frames_in_step == 3) {
                quit = true;
            }
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        if (args.offscreen) {
            // The null platform reports no framebuffer scale; state the size outright.
            io.DisplaySize = {static_cast<float>(win_w), static_cast<float>(win_h)};
            io.DisplayFramebufferScale = {1.0f, 1.0f};
        }
        ImGui::NewFrame();
        draw(app);
        ImGui::Render();

        int fb_w = win_w, fb_h = win_h;
        if (!args.offscreen) glfwGetFramebufferSize(window, &fb_w, &fb_h);
        if (args.offscreen) gl.BindFramebuffer(kGlFramebuffer, framebuffer);
        gl.Viewport(0, 0, fb_w, fb_h);
        gl.ClearColor(246 / 255.0f, 247 / 255.0f, 249 / 255.0f, 1.0f);
        gl.Clear(kGlColorBufferBit);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        if (pending_shot) {
            std::vector<uint8_t> pixels(static_cast<size_t>(fb_w) * fb_h * 4);
            gl.PixelStorei(kGlPackAlignment, 1);
            gl.ReadPixels(0, 0, fb_w, fb_h, kGlRgba, kGlUnsignedByte, pixels.data());
            // OpenGL rows run bottom to top.
            std::vector<uint8_t> flipped(pixels.size());
            const size_t row = static_cast<size_t>(fb_w) * 4;
            for (int y = 0; y < fb_h; ++y) {
                std::copy_n(pixels.begin() + static_cast<std::ptrdiff_t>(row * (fb_h - 1 - y)), row,
                            flipped.begin() + static_cast<std::ptrdiff_t>(row * y));
            }
            for (size_t i = 3; i < flipped.size(); i += 4) flipped[i] = 255;
            atlas_repair_app::write_png(*pending_shot, fb_w, fb_h, flipped);
            pending_shot.reset();
        }
        if (!args.offscreen) glfwSwapBuffers(window);
    }

    if (app.worker.joinable()) app.worker.join();
    std::error_code ec;
    if (!app.temp_output.empty()) std::filesystem::remove(app.temp_output, ec);

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return exit_code;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
#ifdef _WIN32
    // The narrow argv loses characters outside the ANSI code page; take the wide one.
    (void)argc;
    (void)argv;
    int wide_count = 0;
    if (wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &wide_count)) {
        for (int i = 1; i < wide_count; ++i) args.push_back(utf8(std::filesystem::path(wide[i])));
        LocalFree(wide);
    }
#else
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
#endif
    return run(args);
}
