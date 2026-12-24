#include "eye_angle_timeline.h"
#include "zarr/archive_context.h"
#include "zarr/tensorstore_eye_angle_timeline_repository.h"

#include <nlohmann/json.hpp>
#include <tensorstore/array.h>
#include <tensorstore/open.h>
#include <tensorstore/tensorstore.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {
namespace ts = tensorstore;
using json = nlohmann::json;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::cerr << "CHECK failed at " << __FILE__ << ':' << __LINE__         \
                << ": " #condition << '\n';                                  \
      return false;                                                            \
    }                                                                          \
  } while (false)

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    const auto seed =
        std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 100; ++attempt) {
      path_ = std::filesystem::temp_directory_path() /
              ("crimson-eye-angle-timeline-" + std::to_string(seed) + "-" +
               std::to_string(attempt));
      std::error_code error;
      if (std::filesystem::create_directory(path_, error)) {
        return;
      }
    }
    path_.clear();
  }
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

bool WriteJson(const std::filesystem::path& path, const json& value) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path);
  output << value.dump(2) << '\n';
  return output.good();
}

template <typename T, size_t Rank>
bool WriteArray(const std::filesystem::path& root, const std::string& path,
                const std::string& data_type,
                const std::array<ts::Index, Rank>& shape,
                const std::vector<T>& values, ts::Index chunk_rows = 0) {
  size_t count = 1;
  json shape_json = json::array();
  json chunk_json = json::array();
  for (const auto extent : shape) {
    count *= static_cast<size_t>(extent);
    shape_json.push_back(extent);
    chunk_json.push_back(std::max<ts::Index>(1, extent));
  }
  if (count != values.size()) {
    return false;
  }
  if (chunk_rows > 0) {
    chunk_json[0] = chunk_rows;
  }
  json bytes = {{"name", "bytes"}};
  if (sizeof(T) > 1) {
    bytes["configuration"] = {{"endian", "little"}};
  }
  const json spec = {
      {"driver", "zarr3"},
      {"kvstore", {{"driver", "file"}, {"path", root.string() + "/"}}},
      {"path", path},
      {"metadata",
       {{"shape", shape_json},
        {"data_type", data_type},
        {"chunk_grid",
         {{"name", "regular"},
          {"configuration", {{"chunk_shape", chunk_json}}}}},
        {"chunk_key_encoding",
         {{"name", "default"}, {"configuration", {{"separator", "/"}}}}},
        {"fill_value", 0},
        {"codecs", json::array({bytes})}}}};
  auto store =
      ts::Open<T, Rank>(spec, ts::OpenMode::open | ts::OpenMode::create,
                        ts::ReadWriteMode::read_write)
          .result();
  if (!store.ok()) {
    return false;
  }
  auto source = ts::AllocateArray<T>(shape);
  std::copy(values.begin(), values.end(), source.data());
  return ts::Write(source, *store).commit_future.result().ok();
}

std::vector<uint8_t> Names(const std::vector<std::string>& names) {
  std::vector<uint8_t> bytes(names.size() * 64, 0);
  for (size_t row = 0; row < names.size(); ++row) {
    const size_t count = std::min<size_t>(63, names[row].size());
    std::copy_n(names[row].begin(), count, bytes.begin() + row * 64);
  }
  return bytes;
}

// Channel order differs from Palette's on purpose: columns are found by name.
// As in Palette, valid_left is listed but holds only padding on the frame axis.
bool WriteFrameQa(const std::filesystem::path& root, const std::string& run,
                  const std::vector<uint16_t>& valid_frame,
                  const std::vector<uint16_t>& reason_codes,
                  const std::vector<std::string>& names = {"reason_codes",
                                                           "valid_left",
                                                           "valid_frame"},
                  const std::vector<uint8_t>& available = {1, 0, 1}) {
  std::filesystem::remove_all(root / run / "frame_qa");
  std::filesystem::remove_all(root / run / "qa_channel_index");
  const auto columns = static_cast<ts::Index>(names.size());
  const auto frames = static_cast<ts::Index>(valid_frame.size());
  std::vector<uint16_t> values(valid_frame.size() * names.size(), 0);
  for (size_t frame = 0; frame < valid_frame.size(); ++frame) {
    for (size_t column = 0; column < names.size(); ++column) {
      if (names[column] == "valid_frame") {
        values[frame * names.size() + column] = valid_frame[frame];
      } else if (names[column] == "reason_codes") {
        values[frame * names.size() + column] = reason_codes[frame];
      }
    }
  }
  return WriteArray<uint8_t, 2>(root, run + "/qa_channel_index/name", "uint8",
                                {columns, 64}, Names(names)) &&
         WriteArray<uint8_t, 1>(root, run + "/qa_channel_index/frame_available",
                                "uint8", {columns}, available) &&
         WriteArray<uint16_t, 2>(root, run + "/frame_qa", "uint16",
                                 {frames, columns}, values, 4);
}

json VariantSchema() {
  return {
      {"schema_id", "analysis.eye_angle_variant_schema"},
      {"schema_version", 1},
      {"default_representation", "eye_frame"},
      {"representation_order", {"eye_frame", "gaze"}},
      {"representations",
       {{"eye_frame",
         {{"display_name", "Bianco/Engert eye-frame angles"},
          {"role", "biological_presentation"},
          {"coordinate_frame", "per_eye_nasal_positive"},
          {"units", "deg"},
          {"default_plot_fields",
           {"left_eye_angle_deg_smoothed",
            "right_eye_angle_deg_smoothed",
            "vergence_eye_angle_deg_smoothed"}}}},
        {"gaze",
         {{"display_name", "Gaze direction"},
          {"role", "gaze_direction"},
          {"coordinate_frame", "fish_body_frame"},
          {"units", "deg"},
          {"default_plot_fields",
           {"left_gaze_signed_deg_smoothed",
            "right_gaze_signed_deg_smoothed"}}}}}},
      {"fields", json::object()},
  };
}

bool WriteFixture(const std::filesystem::path& root,
                  bool channel_shape_mismatch = false) {
  CHECK(WriteJson(root / "zarr.json",
                  {{"zarr_format", 3}, {"node_type", "group"}}));
  const std::string group = "analysis/eye_angle_runs";
  const std::string run = group + "/timeline_fixture";
  CHECK(WriteJson(root / group / "zarr.json",
                  {{"zarr_format", 3},
                   {"node_type", "group"},
                   {"attributes", {{"latest_complete", "timeline_fixture"}}}}));
  CHECK(WriteJson(
      root / run / "zarr.json",
      {{"zarr_format", 3},
       {"node_type", "group"},
       {"attributes",
        {{"schema_id", "analysis.eye_angle_runs"},
         {"schema_version", 5},
         {"method", "ellipse_and_centroid_eye_angles"},
         {"method_version", "eye_angle_analysis.v5"},
         {"layout", "compact_dense_v2"},
         {"reason_code_map",
          {{"1", "detection_failure"},
           {"2", "heading_invalid"},
           {"4", "left_ellipse_invalid"},
           {"8", "right_ellipse_invalid"},
           {"16", "multiple_detections"},
           {"32", "no_detection"}}},
         {"eye_angle_variant_schema", VariantSchema()}}}}));

  std::vector<std::string> names = {
      "left_eye_angle_deg", "right_eye_angle_deg_smoothed",
      "vergence_eye_angle_deg", "left_gaze_signed_deg",
      "right_gaze_signed_deg"};
  if (channel_shape_mismatch) {
    names.push_back("invalid_channel");
  }
  CHECK((WriteArray<uint8_t, 2>(root, run + "/angle_channel_index/name",
                                "uint8", {static_cast<ts::Index>(names.size()),
                                          64},
                                Names(names))));
  CHECK((WriteArray<uint8_t, 1>(
      root, run + "/angle_channel_index/frame_available", "uint8",
      {static_cast<ts::Index>(names.size())},
      std::vector<uint8_t>(names.size(), 1))));

  constexpr size_t frames = 12;
  constexpr size_t columns = 5;
  std::vector<float> frame_values(frames * columns);
  for (size_t frame = 0; frame < frames; ++frame) {
    frame_values[frame * columns + 0] = 10.0f + frame;
    frame_values[frame * columns + 1] = -10.0f - frame;
    frame_values[frame * columns + 2] = 20.0f + frame * 2.0f;
    frame_values[frame * columns + 3] = 30.0f + frame * 3.0f;
    frame_values[frame * columns + 4] = -30.0f - frame * 4.0f;
  }
  CHECK((WriteArray<float, 2>(root, run + "/frame_angles", "float32",
                              {frames, columns}, frame_values, 4)));
  CHECK(WriteFrameQa(root, run, std::vector<uint16_t>(frames, 1),
                     std::vector<uint16_t>(frames, 0)));
  CHECK((WriteArray<float, 2>(root, run + "/roi_angles", "float32",
                              {6, columns},
                              std::vector<float>(6 * columns, 0.0f))));
  std::vector<float> times(frames);
  for (size_t frame = 0; frame < frames; ++frame) {
    times[frame] = static_cast<float>(frame) * 0.0125f;
  }
  CHECK((WriteArray<float, 1>(root, run + "/support/frame_time_seconds",
                              "float32", {frames}, times)));
  return true;
}

bool WriteV7Fixture(const std::filesystem::path& root,
                    bool corrupt_source_path = false) {
  CHECK(WriteFixture(root));
  const std::string group = "analysis/eye_angle_runs";
  const std::string run = group + "/timeline_fixture";
  const std::string keypoint_run = "keypoint_fixture";
  const std::string mask_run = "mask_fixture";
  const std::string shape_run = "shape_fixture";
  const std::string keypoint_base = "keypoints_runs/" + keypoint_run;
  const std::string source_instance_path =
      (corrupt_source_path ? "keypoints_runs/wrong_fixture" : keypoint_base) +
      "/instance_key";
  CHECK(WriteJson(
      root / run / "zarr.json",
      {{"zarr_format", 3},
       {"node_type", "group"},
       {"attributes",
        {{"schema_id", "analysis.eye_angle_runs"},
         {"schema_version", 7},
         {"method", "ellipse_and_centroid_eye_angles"},
         {"method_version", "eye_angle_analysis.v7"},
         {"layout", "compact_dense_v2"},
         {"reason_code_map",
          {{"1", "detection_failure"},
           {"2", "heading_invalid"},
           {"4", "left_ellipse_invalid"},
           {"8", "right_ellipse_invalid"},
           {"16", "multiple_detections"},
           {"32", "no_detection"},
           {"64", "body_frame_keypoint_fallback"}}},
         {"palette_run_completion_status", "complete"},
         {"stage_selector_eligible", true},
         {"source_base_keypoints_run", keypoint_run},
         {"source_refined_subject_masks_run", mask_run},
         {"source_subject_shape_run", shape_run},
         {"source_instance_key_path", source_instance_path},
         {"source_acquisition_frame_index_path",
          keypoint_base + "/source_acquisition_frame_index"},
         {"source_detection_success_path", keypoint_base + "/pose_success"},
         {"eye_angle_array_schema",
          {{"schema_id", "palette.analysis.eye_angle.compact_dense_arrays"},
           {"schema_version", 1},
           {"run_schema_version", 7},
           {"layout", "compact_dense_v2"},
           {"dimensions",
            {{"n_roi_rows", 6},
             {"n_frames", 12},
             {"n_angle_channels", 5}}}}},
         {"eye_angle_variant_schema", VariantSchema()}}}}));
  for (const auto& path : {keypoint_base,
                           "refined_subject_masks_runs/" + mask_run}) {
    CHECK(WriteJson(root / path / "zarr.json",
                    {{"zarr_format", 3},
                     {"node_type", "group"},
                     {"attributes",
                      {{"palette_run_completion_status", "complete"}}}}));
  }
  CHECK(WriteJson(
      root / "analysis/subject_shape_runs" / shape_run / "zarr.json",
      {{"zarr_format", 3},
       {"node_type", "group"},
       {"attributes",
        {{"palette_run_completion_status", "complete"},
         {"source_refined_subject_masks_run", mask_run}}}}));
  CHECK((WriteArray<uint64_t, 1>(
      root, source_instance_path, "uint64", {6}, {1, 2, 3, 4, 5, 6})));
  CHECK((WriteArray<int64_t, 1>(
      root, keypoint_base + "/source_acquisition_frame_index", "int64", {6},
      {0, 2, 4, 6, 8, 10})));
  return true;
}

bool TestRepository(const std::filesystem::path& root) {
  using namespace crimson::timeline;
  std::string error;
  auto archive = crimson::zarr::ArchiveContext::Open(root, &error);
  CHECK(archive != nullptr);
  auto repository =
      crimson::zarr::OpenEyeAngleTimelineRepository(archive, {}, &error);
  CHECK(repository != nullptr);
  const auto& descriptor = repository->descriptor();
  CHECK(descriptor.run_name == "timeline_fixture");
  CHECK(descriptor.schema_version == 5);
  CHECK(descriptor.roi_row_count == 6);
  CHECK(descriptor.frame_count == 12);
  CHECK(descriptor.default_representation == "eye_frame");
  CHECK(descriptor.representations.size() == 2);
  CHECK(descriptor.representations[0].fields.size() == 3);
  CHECK(descriptor.representations[0].fields[0].fallback);
  CHECK(descriptor.representations[0].fields[0].source_name ==
        "left_eye_angle_deg");
  CHECK(!descriptor.representations[0].fields[1].fallback);
  CHECK(descriptor.representations[0].fields[2].fallback);

  EyeAngleTimelineRequest request;
  request.representation_key = "eye_frame";
  request.first_frame = 2;
  request.last_frame = 9;
  request.anchor_frame = 5;
  request.max_points_per_trace = 5;
  request.fallback_frames_per_second = 100.0;
  const auto window = repository->resolveWindow(request);
  CHECK(window.ready());
  CHECK(window.source_row_count == 8);
  CHECK(window.traces.size() == 3);
  CHECK(window.traces[0].values.front() == 12.0);
  CHECK(window.qa.masked_samples == 0);
  CHECK(window.qa.unexplained_frames == 0);
  CHECK(std::fabs(window.traces[0].times_seconds.front() - 0.025) < 1e-6);
  for (const auto& trace : window.traces) {
    CHECK(trace.values.size() <= 5);
  }

  request.representation_key = "gaze";
  const auto gaze = repository->resolveWindow(request);
  CHECK(gaze.ready());
  CHECK(gaze.traces.size() == 2);
  CHECK(gaze.traces[0].field.fallback);
  CHECK(gaze.traces[0].field.role == EyeAngleTraceRole::Left);
  CHECK(gaze.traces[1].field.role == EyeAngleTraceRole::Right);

  auto preloaded = crimson::zarr::OpenEyeAngleTimelineRepository(
      archive, {}, &error, {1024 * 1024});
  CHECK(preloaded != nullptr);
  const auto preload_open_metrics = preloaded->metrics();
  CHECK(preload_open_metrics.preload_candidate_bytes > 0);
  CHECK(preload_open_metrics.frame_series_preloaded);
  CHECK(preload_open_metrics.preloaded_retained_bytes > 0);
  request.representation_key = "eye_frame";
  CHECK(preloaded->resolveWindow(request).ready());
  const auto preload_resolve_metrics = preloaded->metrics();
  CHECK(preload_resolve_metrics.preloaded_window_resolves == 1);
  CHECK(preload_resolve_metrics.paged_window_resolves == 0);
  request.representation_key = "gaze";
  CHECK(preloaded->resolveWindow(request).ready());
  const auto mixed_resolve_metrics = preloaded->metrics();
  CHECK(mixed_resolve_metrics.preloaded_window_resolves == 1);
  CHECK(mixed_resolve_metrics.paged_window_resolves == 1);
  return true;
}

bool TestQaGate(const std::filesystem::path& root) {
  using namespace crimson::timeline;
  const std::string run = "analysis/eye_angle_runs/timeline_fixture";
  std::vector<uint16_t> valid_frame(12, 1);
  std::vector<uint16_t> reason_codes(12, 0);
  // Frame 2: right ellipse invalid, so only the left eye is valid.
  valid_frame[2] = 0;
  reason_codes[2] = 8;
  // Frame 3: no detection, although finite nonzero angles are stored.
  valid_frame[3] = 0;
  reason_codes[3] = 32;
  CHECK(WriteFrameQa(root, run, valid_frame, reason_codes));
  // Frames 4-7: the angle and QA chunks are absent and read as 0.
  CHECK(std::filesystem::remove(root / run / "frame_angles/c/1/0"));
  CHECK(std::filesystem::remove(root / run / "frame_qa/c/1/0"));

  std::string error;
  auto archive = crimson::zarr::ArchiveContext::Open(root, &error);
  CHECK(archive != nullptr);
  for (const uint64_t preload_bytes : {uint64_t{0}, uint64_t{1024 * 1024}}) {
    auto repository = crimson::zarr::OpenEyeAngleTimelineRepository(
        archive, {}, &error, {preload_bytes});
    CHECK(repository != nullptr);
    CHECK(repository->metrics().frame_series_preloaded == (preload_bytes > 0));
    const EyeAngleTimelineRequest request{"eye_frame", 0, 11, 5, 12, 100.0};
    const auto window = repository->resolveWindow(request);
    CHECK(window.ready());
    CHECK(window.traces.size() == 3);
    CHECK((window.traces[0].frames ==
           std::vector<int64_t>{0, 1, 2, 8, 9, 10, 11}));
    CHECK((window.traces[0].values ==
           std::vector<double>{10, 11, 12, 18, 19, 20, 21}));
    CHECK((window.traces[1].frames == std::vector<int64_t>{0, 1, 8, 9, 10, 11}));
    CHECK((window.traces[1].values ==
           std::vector<double>{-10, -11, -18, -19, -20, -21}));
    CHECK((window.traces[2].frames == window.traces[1].frames));
    // Frame 2: right and vergence. Frames 3-7: all three fields.
    CHECK(window.qa.masked_samples == 2 + 5 * 3);
    CHECK(window.qa.unexplained_frames == 4);

    // A window wholly inside the absent chunk plots nothing.
    const auto absent = repository->resolveWindow(
        EyeAngleTimelineRequest{"eye_frame", 4, 7, 5, 12, 100.0});
    CHECK(absent.status == EyeAngleTimelineStatus::Missing);
    CHECK(absent.traces.empty());
    CHECK(absent.qa.unexplained_frames == 4);
  }
  return true;
}

bool TestMissingQaChannels(const std::filesystem::path& root) {
  const std::string run = "analysis/eye_angle_runs/timeline_fixture";
  const std::vector<uint16_t> valid(12, 1);
  const std::vector<uint16_t> reasons(12, 0);
  const auto refusal = [&]() {
    std::string error;
    auto archive = crimson::zarr::ArchiveContext::Open(root, &error);
    auto repository =
        crimson::zarr::OpenEyeAngleTimelineRepository(archive, {}, &error);
    return repository ? std::string{} : error;
  };
  CHECK(refusal().empty());
  // The run's reason_code_map must be one of Palette's two maps.
  {
    std::ifstream input(root / run / "zarr.json");
    const json stored = json::parse(input);
    input.close();
    json changed = stored;
    changed["attributes"]["reason_code_map"]["128"] = "unknown";
    CHECK(WriteJson(root / run / "zarr.json", changed));
    CHECK(refusal().find("reason_code_map") != std::string::npos);
    changed["attributes"].erase("reason_code_map");
    CHECK(WriteJson(root / run / "zarr.json", changed));
    CHECK(refusal().find("reason_code_map") != std::string::npos);
    CHECK(WriteJson(root / run / "zarr.json", stored));
    CHECK(refusal().empty());
  }
  CHECK(WriteFrameQa(root, run, valid, reasons, {"reason_codes"}, {1}));
  CHECK(refusal().find("QA channel valid_frame") != std::string::npos);
  CHECK(WriteFrameQa(root, run, valid, reasons, {"valid_frame"}, {1}));
  CHECK(refusal().find("QA channel reason_codes") != std::string::npos);
  // Listed, but declared unavailable on the frame axis.
  CHECK(WriteFrameQa(root, run, valid, reasons, {"reason_codes", "valid_frame"},
                     {1, 0}));
  CHECK(refusal().find("QA channel valid_frame") != std::string::npos);
  std::filesystem::remove_all(root / run / "frame_qa");
  CHECK(refusal().find("frame QA is unavailable") != std::string::npos);
  return true;
}

bool TestInvalidChannelShape(const std::filesystem::path& root) {
  std::string error;
  auto archive = crimson::zarr::ArchiveContext::Open(root, &error);
  CHECK(archive != nullptr);
  auto repository =
      crimson::zarr::OpenEyeAngleTimelineRepository(archive, {}, &error);
  CHECK(repository == nullptr);
  CHECK(error.find("exceeds") != std::string::npos);
  return true;
}

bool TestV7Contract(const std::filesystem::path& valid_root,
                    const std::filesystem::path& invalid_root) {
  std::string error;
  auto archive = crimson::zarr::ArchiveContext::Open(valid_root, &error);
  CHECK(archive != nullptr);
  auto repository = crimson::zarr::OpenEyeAngleTimelineRepository(
      archive, "timeline_fixture", &error);
  CHECK(repository != nullptr);
  CHECK(repository->descriptor().schema_version == 7);
  CHECK(repository->descriptor().frame_count == 12);

  archive = crimson::zarr::ArchiveContext::Open(invalid_root, &error);
  CHECK(archive != nullptr);
  repository = crimson::zarr::OpenEyeAngleTimelineRepository(
      archive, "timeline_fixture", &error);
  CHECK(repository == nullptr);
  CHECK(error.find("bound upstream identity") != std::string::npos);
  return true;
}

}  // namespace

int main() {
  TemporaryDirectory valid;
  TemporaryDirectory invalid;
  TemporaryDirectory gated;
  TemporaryDirectory missing_qa;
  TemporaryDirectory v7_valid;
  TemporaryDirectory v7_invalid;
  if (valid.path().empty() || invalid.path().empty() ||
      gated.path().empty() || missing_qa.path().empty() ||
      v7_valid.path().empty() || v7_invalid.path().empty() ||
      !WriteFixture(valid.path()) ||
      !WriteFixture(invalid.path(), true) || !TestRepository(valid.path()) ||
      !TestInvalidChannelShape(invalid.path()) ||
      !WriteFixture(gated.path()) || !TestQaGate(gated.path()) ||
      !WriteFixture(missing_qa.path()) ||
      !TestMissingQaChannels(missing_qa.path()) ||
      !WriteV7Fixture(v7_valid.path()) ||
      !WriteV7Fixture(v7_invalid.path(), true) ||
      !TestV7Contract(v7_valid.path(), v7_invalid.path())) {
    return 1;
  }
  std::cout << "eye_angle_timeline_repository_tests: PASS\n";
  return 0;
}
