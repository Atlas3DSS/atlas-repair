#include "atlas_repair/pipeline.hpp"

#include "atlas_repair/audit.hpp"
#include "atlas_repair/io.hpp"
#include "../repair/repair.hpp"

#include <oneapi/tbb/global_control.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <fstream>
#include <string>
#include <thread>

namespace atlas_repair {

namespace {

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

nlohmann::json finite_or_null(double v) {
    return std::isfinite(v) ? nlohmann::json(v) : nlohmann::json(nullptr);
}

// Paths go into the report as UTF-8 regardless of the platform's narrow encoding.
std::string utf8(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

void write_report_file(const std::filesystem::path& path, const nlohmann::json& report) {
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path());
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("Cannot open report path for writing: " + utf8(path));
    }
    out << report.dump(2) << "\n";
}

// Everything that has to hold before touching contacts is considered.
bool only_contacts_remain(const DefectCounts& d) {
    return d.open_edges == 0 && d.degenerate_faces == 0 && d.duplicate_faces == 0 &&
           d.misoriented_edges == 0 && d.self_intersecting_pairs == 0;
}

} // namespace

const char* engine_version() noexcept {
#ifdef ATLAS_REPAIR_VERSION
    return ATLAS_REPAIR_VERSION;
#else
    return "0.0.0";
#endif
}

nlohmann::json defects_to_json(const DefectCounts& d) {
    return nlohmann::json{
        {"triangles", d.triangles},
        {"vertices", d.vertices},
        {"open_edges", d.open_edges},
        {"non_manifold_edges", d.non_manifold_edges},
        {"non_manifold_vertices", d.non_manifold_vertices},
        {"degenerate_faces", d.degenerate_faces},
        {"collapsed_index_faces", d.collapsed_index_faces},
        {"collinear_faces", d.collinear_faces},
        {"duplicate_faces", d.duplicate_faces},
        {"misoriented_edges", d.misoriented_edges},
        {"self_intersecting_pairs", d.self_intersecting_pairs},
        {"self_intersecting_faces", d.self_intersecting_faces},
        {"shells", d.shells},
        {"manifold_shells", d.manifold_shells},
        {"inverted_shells", d.inverted_shells},
        {"area_mm2", finite_or_null(d.area_mm2)},
        {"signed_volume_mm3", finite_or_null(d.signed_volume_mm3)},
        {"bbox_min", {finite_or_null(d.bbox_min[0]), finite_or_null(d.bbox_min[1]), finite_or_null(d.bbox_min[2])}},
        {"bbox_max", {finite_or_null(d.bbox_max[0]), finite_or_null(d.bbox_max[1]), finite_or_null(d.bbox_max[2])}},
        {"bbox_diagonal_mm", finite_or_null(d.bbox_diagonal_mm)},
        {"non_finite", d.non_finite},
        {"empty", d.empty},
        {"watertight_and_clean", d.is_watertight_and_clean()},
    };
}

PipelineResult run_pipeline(const PipelineRequest& request) {
    const auto t_start = std::chrono::steady_clock::now();
    PipelineResult res;
    const Options& opt = request.options;

    const unsigned hw = std::thread::hardware_concurrency();
    res.threads = opt.threads > 0 ? opt.threads : static_cast<int>(hw > 0 ? hw : 1);
    oneapi::tbb::global_control thread_limit(oneapi::tbb::global_control::max_allowed_parallelism,
                                             static_cast<size_t>(res.threads));

    auto progress = [&](std::string_view stage) {
        if (request.progress) request.progress(stage);
    };
    auto timed_step = [&](const std::string& name, const std::function<nlohmann::json()>& body) {
        const auto t0 = std::chrono::steady_clock::now();
        StepRecord step;
        step.name = name;
        step.changed = body();
        step.seconds = seconds_since(t0);
        res.steps.push_back(std::move(step));
    };

    if (opt.mode != Mode::Audit && !request.output_path.has_value()) {
        res.error_message = "An output path is required for every mode except audit";
        return res;
    }

    Soup soup;
    try {
        progress("Reading the file");
        res.input_bytes = file_size_bytes(request.input_path);
        res.input_sha256 = sha256_file(request.input_path);
        soup = load_mesh(request.input_path);
    } catch (const std::exception& e) {
        res.error_message = e.what();
        return res;
    }
    res.provenance = soup.provenance;

    try {
        progress("Checking the mesh");
        res.audit_before = audit_soup(soup, res.threads);
        const DefectCounts& before = res.audit_before.defects;
        if (before.empty || before.non_finite) {
            res.error_message = before.empty ? "The file contains no triangles"
                                             : "The file contains coordinates that are not finite numbers";
            return res;
        }

        std::vector<Tri3f> output_triangles;
        res.audit_after = res.audit_before;
        res.applied = "none";

        if (opt.mode == Mode::Audit) {
            // Measure only.
        } else if (before.is_watertight_and_clean() && before.inverted_shells == 0 && opt.mode != Mode::Union) {
            // Nothing to repair: the triangles are written back bit for bit.
            output_triangles = soup.raw_triangles;
        } else {
            repair::IndexedMesh mesh = repair::index_soup(soup.raw_triangles, res.threads);
            std::vector<repair::Vec3f> patch_vertices; // vertices that hole patches added

            // A clean mesh with an inward-facing shell also comes through here: only the
            // winding test in this step can tell a cavity from an inside-out model.
            progress("Closing holes and fixing orientation");
            timed_step("standard", [&] { return repair::heal(mesh, res.threads, &patch_vertices); });
            bool healed_anything = false;
            for (const auto& [key, value] : res.steps.back().changed.items()) {
                healed_anything = healed_anything || (value.is_number() && value.get<double>() != 0.0);
            }
            res.applied = healed_anything ? "standard" : "none";
            Soup current;
            current.raw_triangles = repair::to_triangles(mesh);
            res.audit_after = audit_soup(current, res.threads);

            const bool run_union = opt.mode == Mode::Union ||
                                   (opt.mode == Mode::Auto && !res.audit_after.defects.is_watertight_and_clean());
            if (run_union) {
                const repair::IndexedMesh healed = mesh;
                const AuditOutput healed_audit = res.audit_after;
                const repair::Progress union_progress = [&](std::string_view stage, double) { progress(stage); };
                bool produced = false;
                auto record_check = [&](const DefectCounts& d) {
                    res.steps.push_back(StepRecord{"check",
                                                   {{"triangles", d.triangles},
                                                    {"shells", d.shells},
                                                    {"open_edges", d.open_edges},
                                                    {"non_manifold_edges", d.non_manifold_edges},
                                                    {"non_manifold_vertices", d.non_manifold_vertices},
                                                    {"degenerate_faces", d.degenerate_faces},
                                                    {"duplicate_faces", d.duplicate_faces},
                                                    {"self_intersecting_pairs", d.self_intersecting_pairs}},
                                                   res.audit_after.audit_seconds});
                };
                double accepted_volume = 0.0;
                for (int pass = 1; pass <= std::max(1, opt.max_union_passes); ++pass) {
                    // Rounding the exact result to float32 leaves a few slivers that cross their
                    // neighbours or sit where parts touch. From the second pass on, slivers
                    // narrower than `radius` around such places are removed first: 1/8192 mm,
                    // then four times more per pass, at most 2 microns.
                    const double radius = pass == 1 ? 0.0 : std::min(2e-3, std::ldexp(1.0, -13 + 2 * (pass - 2)));
                    const repair::IndexedMesh before_pass = mesh;
                    timed_step("union_pass_" + std::to_string(pass),
                               [&] { return repair::union_pass(mesh, res.threads, radius, union_progress); });
                    if (!res.steps.back().changed.value("classified", true)) {
                        // The surface going in was not closed, so nothing was classified.
                        timed_step("standard", [&] { return repair::heal(mesh, res.threads, &patch_vertices); });
                        continue;
                    }
                    if (mesh.faces.empty()) {
                        mesh = before_pass;
                        break;
                    }
                    timed_step("remove_shells",
                               [&] { return repair::remove_shells(mesh, opt.dust_volume_mm3, opt.fill_cavities); });
                    progress("Checking the result");
                    current.raw_triangles = repair::to_triangles(mesh);
                    const AuditOutput pass_audit = audit_soup(current, res.threads);

                    // A union can remove a lot (everything hidden inside), but it cannot shrink
                    // the model to a fraction of its size, and once the outer surface exists a
                    // further pass only tidies it. Anything else means the pass went wrong:
                    // drop it and keep the previous state.
                    const DefectCounts& d = pass_audit.defects;
                    bool sane = d.signed_volume_mm3 > 0.0 &&
                                d.bbox_diagonal_mm >= 0.5 * res.audit_before.defects.bbox_diagonal_mm;
                    if (produced) {
                        sane = sane && std::fabs(d.signed_volume_mm3 - accepted_volume) <= 1e-3 * std::fabs(accepted_volume);
                    }
                    if (!sane) {
                        mesh = before_pass;
                        res.steps.push_back(StepRecord{"union_pass_rejected",
                                                       {{"pass", pass},
                                                        {"volume_mm3", finite_or_null(d.signed_volume_mm3)},
                                                        {"bbox_diagonal_mm", finite_or_null(d.bbox_diagonal_mm)}},
                                                       0.0});
                        break;
                    }
                    produced = true;
                    accepted_volume = d.signed_volume_mm3;
                    res.audit_after = pass_audit;
                    record_check(res.audit_after.defects);
                    if (res.audit_after.defects.is_watertight_and_clean()) {
                        break;
                    }
                    if (only_contacts_remain(res.audit_after.defects)) {
                        // The solid touches itself along an edge or at a vertex. Larger moves
                        // are tried first; a move that would make faces cross is not applied.
                        progress("Separating touching parts");
                        for (const double move_mm : {5e-4, 1e-4, 2e-5}) {
                            timed_step("separate_contacts",
                                       [&] { return repair::separate_contacts(mesh, res.threads, move_mm); });
                            current.raw_triangles = repair::to_triangles(mesh);
                            res.audit_after = audit_soup(current, res.threads);
                            record_check(res.audit_after.defects);
                            if (res.audit_after.defects.non_manifold_edges == 0 &&
                                res.audit_after.defects.non_manifold_vertices == 0) {
                                break;
                            }
                        }
                        accepted_volume = res.audit_after.defects.signed_volume_mm3;
                        if (res.audit_after.defects.is_watertight_and_clean()) {
                            break;
                        }
                    }
                    if (res.audit_after.defects.open_edges > 0 || res.audit_after.defects.misoriented_edges > 0) {
                        // The next pass needs a closed surface to define inside and outside.
                        timed_step("standard", [&] { return repair::heal(mesh, res.threads, &patch_vertices); });
                    }
                }
                if (produced && !mesh.faces.empty()) {
                    res.applied = "union";
                } else {
                    // The union kept nothing (no region is enclosed). Fall back to the standard result.
                    mesh = healed;
                    res.audit_after = healed_audit;
                    res.steps.push_back(StepRecord{"union_discarded", {{"reason", "no enclosed volume"}}, 0.0});
                }
                current.raw_triangles = repair::to_triangles(mesh);
                res.audit_after = audit_soup(current, res.threads);
            }

            if (res.applied == "none") {
                // The standard step found nothing to change: keep the file's own triangles and order.
                output_triangles = soup.raw_triangles;
                res.audit_after = res.audit_before;
            } else {
                progress("Measuring the change");
                const repair::Deviation dev = repair::measure_deviation(
                    soup.raw_triangles, mesh, res.applied == "union" && res.audit_after.defects.open_edges == 0,
                    &patch_vertices);
                res.deviation_max_mm = dev.max_mm;
                res.deviation_rms_mm = dev.rms_mm;
                res.surface_moved_max_mm = dev.max_vertex_mm;
                for (const StepRecord& step : res.steps) {
                    if (step.name != "standard") continue;
                    res.holes_closed += step.changed.value("holes_capped", uint64_t{0});
                    res.largest_hole_span_mm =
                        std::max(res.largest_hole_span_mm, step.changed.value("largest_hole_span_mm", 0.0));
                }
                res.input_samples_outside = dev.input_samples_outside;
                res.input_outside_max_mm = dev.input_outside_max_mm;
                output_triangles = repair::to_triangles(mesh);
            }
        }

        res.clean = res.audit_after.defects.is_watertight_and_clean();

        if (opt.mode != Mode::Audit) {
            progress("Saving");
            write_binary_stl(*request.output_path, output_triangles);
            res.output_sha256 = sha256_file(*request.output_path);
            res.output_written = true;
        }
        res.exit_code = res.clean ? 0 : 2;
    } catch (const std::exception& e) {
        res.exit_code = 1;
        res.error_message = e.what();
    }

    res.wall_seconds = seconds_since(t_start);

    nlohmann::json steps = nlohmann::json::array();
    for (const StepRecord& s : res.steps) {
        steps.push_back({{"name", s.name}, {"changed", s.changed}, {"seconds", s.seconds}});
    }
    res.report_json = nlohmann::json{
        {"schema", "atlas-repair.report.v1"},
        {"engine_version", engine_version()},
        {"mode_requested", to_string(opt.mode)},
        {"applied", res.applied},
        {"clean", res.clean},
        {"exit_code", res.exit_code},
        {"error", res.error_message.empty() ? nlohmann::json(nullptr) : nlohmann::json(res.error_message)},
        {"input",
         {{"path", utf8(request.input_path)},
          {"sha256", res.input_sha256},
          {"bytes", res.input_bytes},
          {"format", res.provenance.format},
          {"header_count_mismatch", res.provenance.header_count_mismatch},
          {"stale_tail_bytes", res.provenance.stale_tail_bytes}}},
        {"output",
         res.output_written
             ? nlohmann::json{{"path", utf8(*request.output_path)},
                              {"sha256", res.output_sha256},
                              {"triangles", res.audit_after.defects.triangles}}
             : nlohmann::json(nullptr)},
        {"defects_before", defects_to_json(res.audit_before.defects)},
        {"defects_after", defects_to_json(res.audit_after.defects)},
        {"deviation_mm",
         {{"existing_surface_moved_max", finite_or_null(res.surface_moved_max_mm)},
          {"output_to_input_max", finite_or_null(res.deviation_max_mm)},
          {"output_to_input_rms", finite_or_null(res.deviation_rms_mm)},
          {"input_samples_outside_output", res.input_samples_outside},
          {"input_outside_output_max", finite_or_null(res.input_outside_max_mm)}}},
        {"holes_closed", res.holes_closed},
        {"largest_hole_span_mm", finite_or_null(res.largest_hole_span_mm)},
        {"sealed_cavities", res.audit_after.defects.inverted_shells},
        {"steps", std::move(steps)},
        {"threads", res.threads},
        {"wall_seconds", res.wall_seconds},
    };

    if (request.report_path.has_value()) {
        try {
            write_report_file(*request.report_path, res.report_json);
        } catch (const std::exception& e) {
            if (res.exit_code != 1) {
                res.exit_code = 1;
                res.error_message = e.what();
            }
        }
    }
    return res;
}

} // namespace atlas_repair
