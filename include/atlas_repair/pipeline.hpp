#pragma once

#include "atlas_repair/types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace atlas_repair {

struct StepRecord {
    std::string name;
    nlohmann::json changed = nlohmann::json::object();
    double seconds = 0.0;
};

// Called from the thread running the pipeline with a short stage name.
using ProgressCallback = std::function<void(std::string_view stage)>;

struct PipelineRequest {
    std::filesystem::path input_path;
    std::optional<std::filesystem::path> output_path; // required unless mode is Audit
    std::optional<std::filesystem::path> report_path;
    Options options;
    ProgressCallback progress;
};

struct PipelineResult {
    // 0 = the result is watertight and clean (in Audit mode: the input is)
    // 2 = defects remain; in repair modes the best result is still written
    // 1 = usage or I/O error, nothing written
    int exit_code = 1;
    std::string error_message;

    std::string applied;        // "none" | "standard" | "union"
    bool clean = false;         // audit_after.defects.is_watertight_and_clean()
    bool output_written = false;

    std::string input_sha256;
    uint64_t input_bytes = 0;
    LoadProvenance provenance;
    std::string output_sha256;

    AuditOutput audit_before;
    AuditOutput audit_after;
    std::vector<StepRecord> steps;

    double deviation_max_mm = 0.0;   // output surface to input surface, including patches over holes
    double deviation_rms_mm = 0.0;
    double surface_moved_max_mm = 0.0; // output vertices to input surface: how far existing surface moved
    uint64_t holes_closed = 0;
    double largest_hole_span_mm = 0.0;
    // Union only: input sample points (vertices and face centroids) left more than 0.01 mm
    // outside the result, and the farthest one's distance. Geometry with no thickness
    // encloses nothing and is removed by a union.
    uint64_t input_samples_outside = 0;
    double input_outside_max_mm = 0.0;
    double wall_seconds = 0.0;
    int threads = 1;

    nlohmann::json report_json; // schema "atlas-repair.report.v1", set once the input has loaded
};

const char* engine_version() noexcept;
nlohmann::json defects_to_json(const DefectCounts& d);

PipelineResult run_pipeline(const PipelineRequest& request);

} // namespace atlas_repair
