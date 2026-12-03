#pragma once
#include <filesystem>
#include <optional>

namespace atlas_repair_app {

// Shows the system's file chooser for .stl and .obj files. Returns nothing if the user
// cancels or no chooser is available (on Linux this needs zenity or kdialog).
std::optional<std::filesystem::path> choose_model_file();

// Opens the system file manager at the file's folder, with the file selected where the
// platform supports that.
void show_in_folder(const std::filesystem::path& file);

} // namespace atlas_repair_app
