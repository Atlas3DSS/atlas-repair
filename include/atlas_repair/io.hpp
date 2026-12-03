#pragma once
#include "atlas_repair/types.hpp"
#include <filesystem>
#include <string>

namespace atlas_repair {
Soup load_mesh(const std::filesystem::path& path);
void write_binary_stl(const std::filesystem::path& path, const std::vector<Tri3f>& triangles);
std::string sha256_file(const std::filesystem::path& path);
uint64_t file_size_bytes(const std::filesystem::path& path);
} // namespace atlas_repair
