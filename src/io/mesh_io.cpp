#include "atlas_repair/io.hpp"
#include "io_internal.hpp"
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>

namespace atlas_repair {

uint64_t file_size_bytes(const std::filesystem::path& path) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec) {
        throw std::runtime_error("Cannot stat file '" + path.string() + "': " + ec.message());
    }
    return static_cast<uint64_t>(sz);
}

Soup load_mesh(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    if (ext == ".stl") {
        return detail::load_stl(path);
    }
    if (ext == ".obj") {
        return detail::load_obj(path);
    }
    throw std::runtime_error("Unsupported mesh file extension '" + ext + "' for path: " + path.string());
}

} // namespace atlas_repair
