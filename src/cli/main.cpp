#include "atlas_repair/pipeline.hpp"
#include "atlas_repair/types.hpp"

#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void print_usage(std::ostream& os) {
    os << "atlas-repair " << atlas_repair::engine_version() << "\n"
       << "Repairs STL and OBJ meshes for 3D printing.\n\n"
       << "Usage:\n"
       << "  atlas-repair INPUT [-o OUTPUT.stl] [--mode auto|standard|union|audit]\n"
       << "               [--fill-cavities] [--report REPORT.json] [--threads N]\n"
       << "               [--json] [--quiet]\n\n"
       << "Modes:\n"
       << "  auto      standard repair, then union only if defects remain (default)\n"
       << "  standard  close holes, fix orientation, drop degenerate and duplicate faces\n"
       << "  union     standard, then merge everything into one outer surface;\n"
       << "            use for supported models and overlapping or intersecting shells\n"
       << "  audit     report defects, write no mesh\n\n"
       << "--fill-cavities  with union: also remove sealed voids inside the solid\n\n"
       << "Without -o the result is written next to the input as NAME_repaired.stl.\n"
       << "Units are millimetres. Output is always binary STL.\n\n"
       << "Exit status: 0 result is watertight and clean, 2 defects remain, 1 error.\n";
}

std::filesystem::path path_from_utf8(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

std::string utf8(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

void print_row(const char* label, uint64_t before, uint64_t after, bool show_after) {
    std::cout << "  " << std::left << std::setw(26) << label << std::right << std::setw(12) << before;
    if (show_after) std::cout << std::setw(12) << after;
    std::cout << "\n";
}

void print_summary(const atlas_repair::PipelineResult& res, bool audit_only) {
    const auto& b = res.audit_before.defects;
    const auto& a = res.audit_after.defects;
    const bool show_after = !audit_only;
    std::cout << "  " << std::left << std::setw(26) << "" << std::right << std::setw(12) << "before";
    if (show_after) std::cout << std::setw(12) << "after";
    std::cout << "\n";
    print_row("triangles", b.triangles, a.triangles, show_after);
    print_row("separate shells", b.shells, a.shells, show_after);
    print_row("open edges", b.open_edges, a.open_edges, show_after);
    print_row("non-manifold edges", b.non_manifold_edges, a.non_manifold_edges, show_after);
    print_row("non-manifold vertices", b.non_manifold_vertices, a.non_manifold_vertices, show_after);
    print_row("flipped-face edges", b.misoriented_edges, a.misoriented_edges, show_after);
    print_row("degenerate faces", b.degenerate_faces, a.degenerate_faces, show_after);
    print_row("duplicate faces", b.duplicate_faces, a.duplicate_faces, show_after);
    print_row("self-intersecting faces", b.self_intersecting_faces, a.self_intersecting_faces, show_after);
    std::cout << std::fixed << std::setprecision(3);
    if (!audit_only) {
        std::cout << "  volume (mm^3)             " << std::setw(12) << b.signed_volume_mm3 << std::setw(12)
                  << a.signed_volume_mm3 << "\n";
        if (res.applied != "none") {
            std::cout << std::setprecision(4) << "  largest move of existing surface: " << res.surface_moved_max_mm << " mm\n";
        }
        if (res.holes_closed > 0) {
            std::cout << std::setprecision(2) << "  holes closed with new surface: " << res.holes_closed << " (largest about "
                      << res.largest_hole_span_mm << " mm across)\n";
        }
        if (a.inverted_shells > 0) {
            std::cout << "  sealed cavities inside the solid: " << a.inverted_shells << "\n";
        }
        if (res.input_samples_outside > 0) {
            std::cout << std::setprecision(3) << "  original surface left out of the result: up to " << res.input_outside_max_mm
                      << " mm away (" << res.input_samples_outside << " sample points)\n"
                      << "  (surface with no thickness encloses nothing and cannot be kept)\n";
        }
    }
    std::cout << std::setprecision(1) << "  repair applied: " << res.applied << "   time: " << res.wall_seconds << " s\n";
    if (audit_only) {
        std::cout << (res.clean ? "  The mesh is watertight and clean.\n" : "  The mesh has defects.\n");
    } else {
        std::cout << (res.clean ? "  Result is watertight and clean.\n"
                                : "  Defects remain in the result; see the counts above.\n");
    }
}

int run(const std::vector<std::string>& args) {
    if (args.empty()) {
        print_usage(std::cerr);
        return 1;
    }

    std::optional<std::string> output, report, mode_arg;
    std::optional<int> threads;
    bool as_json = false, quiet = false, fill_cavities = false;
    std::vector<std::string> positionals;

    try {
        for (size_t i = 0; i < args.size(); ++i) {
            const std::string& raw = args[i];
            if (raw.empty() || raw[0] != '-' || raw == "-") {
                positionals.push_back(raw);
                continue;
            }
            std::string flag = raw;
            std::optional<std::string> inline_value;
            if (const size_t eq = raw.find('='); eq != std::string::npos && raw.rfind("--", 0) == 0) {
                flag = raw.substr(0, eq);
                inline_value = raw.substr(eq + 1);
            }
            auto value = [&]() -> std::string {
                if (inline_value) return *inline_value;
                if (i + 1 >= args.size()) throw std::invalid_argument("Missing value for " + flag);
                return args[++i];
            };
            if (flag == "-h" || flag == "--help") {
                print_usage(std::cout);
                return 0;
            } else if (flag == "-V" || flag == "--version") {
                std::cout << "atlas-repair " << atlas_repair::engine_version() << "\n";
                return 0;
            } else if (flag == "-o" || flag == "--output") {
                output = value();
            } else if (flag == "--report") {
                report = value();
            } else if (flag == "--mode") {
                mode_arg = value();
            } else if (flag == "--threads") {
                const std::string v = value();
                size_t pos = 0;
                const int n = std::stoi(v, &pos);
                if (pos != v.size() || n < 1) throw std::invalid_argument("--threads needs a positive integer");
                threads = n;
            } else if (flag == "--fill-cavities") {
                fill_cavities = true;
            } else if (flag == "--json") {
                as_json = true;
            } else if (flag == "--quiet") {
                quiet = true;
            } else {
                throw std::invalid_argument("Unknown option: " + raw);
            }
        }
        if (positionals.size() != 1) {
            throw std::invalid_argument("Expected exactly one input file");
        }

        atlas_repair::PipelineRequest req;
        req.input_path = path_from_utf8(positionals[0]);
        req.options.mode = mode_arg ? atlas_repair::parse_mode(*mode_arg) : atlas_repair::Mode::Auto;
        req.options.threads = threads.value_or(0);
        req.options.fill_cavities = fill_cavities;
        const bool audit_only = req.options.mode == atlas_repair::Mode::Audit;
        if (audit_only) {
            if (output) throw std::invalid_argument("--mode audit writes no mesh; remove -o");
        } else if (output) {
            req.output_path = path_from_utf8(*output);
        } else {
            std::filesystem::path out = req.input_path;
            out.replace_filename(req.input_path.stem().u8string() + u8"_repaired.stl");
            req.output_path = out;
        }
        if (report) req.report_path = path_from_utf8(*report);
        if (!quiet && !as_json) {
            req.progress = [](std::string_view stage) { std::cerr << stage << "...\n"; };
        }

        const atlas_repair::PipelineResult res = atlas_repair::run_pipeline(req);
        if (res.exit_code == 1) {
            std::cerr << "atlas-repair: " << res.error_message << "\n";
            return 1;
        }
        if (as_json) {
            std::cout << res.report_json.dump(2) << "\n";
        } else if (!quiet) {
            print_summary(res, audit_only);
            if (res.output_written) std::cout << "  written: " << utf8(*req.output_path) << "\n";
        }
        return res.exit_code;
    } catch (const std::exception& e) {
        std::cerr << "atlas-repair: " << e.what() << "\n";
        return 1;
    }
}

} // namespace

#ifdef _WIN32
#include <windows.h>

// wmain receives arguments as UTF-16, so file names outside the ANSI code page survive.
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const std::u8string s = std::filesystem::path(argv[i]).u8string();
        args.emplace_back(s.begin(), s.end());
    }
    return run(args);
}
#else
int main(int argc, char** argv) {
    return run(std::vector<std::string>(argv + 1, argv + argc));
}
#endif
