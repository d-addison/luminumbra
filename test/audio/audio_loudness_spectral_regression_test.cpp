// Offline loudness and per-band spectral regression suite for the client audio
// model. Renders all 6 scripted scenarios at 48 kHz stereo with zero hardware
// audio device and compares deterministic metrics against the committed JSON
// reference fixture:
//   - cave
//   - forest
//   - open
//   - indoor
//   - rain_to_storm
//   - thunder_three_distances (near, mid, far)
//
// Also supports a reviewed reference-regeneration CLI mode:
//   --write-reference <path> --confirm-reviewed --reason "<why>"
// Refuses to overwrite an existing reference fixture unless both
// --confirm-reviewed and a non-empty --reason are supplied.

#include "../support/UniqueTempPath.h"
#include "audio/OfflineAudioRegression.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Luminumbra::Client::AudioRegression::AnalyzeStereoMetrics;
using Luminumbra::Client::AudioRegression::BuildDefaultScenarios;
using Luminumbra::Client::AudioRegression::FindDefaultScenario;
using Luminumbra::Client::AudioRegression::RenderScenarioStereo;
using Luminumbra::Client::AudioRegression::RunScenario;
using Luminumbra::Client::AudioRegression::ScenarioMetrics;
using Luminumbra::Client::AudioRegression::ScenarioParams;
using nlohmann::json;

constexpr std::string_view kReferenceSchema = "luminumbra.audio.loudness_spectral_reference.v1";
constexpr std::string_view kRelativeFixturePath =
    "test/fixtures/audio/loudness_spectral_reference.json";

constexpr float kNegativeReverbWetDelta = 0.25f;
constexpr float kNegativeBusGainDelta = -0.25f;
constexpr double kNegativeFilterCutoffDeltaHz = 2700.0;

struct MetricTolerances {
    double integrated_lufs = 0.25;
    double short_term_lra_lu = 0.25;
    double band_low_db = 0.25;
    double band_mid_db = 0.25;
    double band_high_db = 0.25;
    double sample_peak_dbfs = 0.25;
};

struct MetricComparison {
    bool all_within_tolerance = true;
    double max_tolerance_ratio = 0.0;
    std::string worst_metric{};
    std::string detail{};
};

std::filesystem::path ReferenceFixturePath() {
#ifdef LUMINUMBRA_SOURCE_ROOT
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / kRelativeFixturePath;
#else
    return std::filesystem::path(kRelativeFixturePath);
#endif
}

double Round4(double value) {
    return std::round(value * 10000.0) / 10000.0;
}

double Round6(double value) {
    return std::round(value * 1000000.0) / 1000000.0;
}

std::optional<json> LoadReferenceJson(const std::filesystem::path& path, std::string& out_error) {
    std::ifstream input(path);
    if (!input.is_open()) {
        out_error = "Unable to open reference fixture: " + path.string();
        return std::nullopt;
    }
    try {
        json document = json::parse(input);
        return document;
    } catch (const json::parse_error& err) {
        out_error = std::string("Failed to parse reference fixture: ") + err.what();
        return std::nullopt;
    }
}

ScenarioMetrics ParseMetrics(const json& metrics_json) {
    ScenarioMetrics metrics;
    metrics.integrated_lufs = metrics_json.at("integrated_lufs").get<double>();
    metrics.short_term_lra_lu = metrics_json.at("short_term_lra_lu").get<double>();
    metrics.band_low_db = metrics_json.at("band_low_db").get<double>();
    metrics.band_mid_db = metrics_json.at("band_mid_db").get<double>();
    metrics.band_high_db = metrics_json.at("band_high_db").get<double>();
    metrics.sample_peak_dbfs = metrics_json.at("sample_peak_dbfs").get<double>();
    return metrics;
}

MetricTolerances ParseTolerances(const json& tolerances_json) {
    MetricTolerances tol;
    tol.integrated_lufs = tolerances_json.at("integrated_lufs").get<double>();
    tol.short_term_lra_lu = tolerances_json.at("short_term_lra_lu").get<double>();
    tol.band_low_db = tolerances_json.at("band_low_db").get<double>();
    tol.band_mid_db = tolerances_json.at("band_mid_db").get<double>();
    tol.band_high_db = tolerances_json.at("band_high_db").get<double>();
    tol.sample_peak_dbfs = tolerances_json.at("sample_peak_dbfs").get<double>();
    return tol;
}

json MetricsToJson(const ScenarioMetrics& metrics) {
    return json{
        {"integrated_lufs", Round4(metrics.integrated_lufs)},
        {"short_term_lra_lu", Round4(metrics.short_term_lra_lu)},
        {"band_low_db", Round4(metrics.band_low_db)},
        {"band_mid_db", Round4(metrics.band_mid_db)},
        {"band_high_db", Round4(metrics.band_high_db)},
        {"sample_peak_dbfs", Round4(metrics.sample_peak_dbfs)},
    };
}

MetricComparison CompareMetrics(const ScenarioMetrics& actual,
                                const ScenarioMetrics& expected,
                                const MetricTolerances& tolerances) {
    MetricComparison comparison;
    const auto check = [&](std::string_view label, double got, double ref, double tol) {
        const double diff = got - ref;
        const double ratio = tol > 0.0 ? std::fabs(diff) / tol : 0.0;
        if (ratio > comparison.max_tolerance_ratio) {
            comparison.max_tolerance_ratio = ratio;
            comparison.worst_metric = std::string(label);
        }
        if (std::fabs(diff) > tol) {
            comparison.all_within_tolerance = false;
            comparison.detail += std::string(label) + ": actual=" + std::to_string(got) +
                                 " expected=" + std::to_string(ref) +
                                 " diff=" + std::to_string(diff) + " tol=" + std::to_string(tol) +
                                 "; ";
        }
    };
    check("integrated_lufs",
          actual.integrated_lufs,
          expected.integrated_lufs,
          tolerances.integrated_lufs);
    check("short_term_lra_lu",
          actual.short_term_lra_lu,
          expected.short_term_lra_lu,
          tolerances.short_term_lra_lu);
    check("band_low_db", actual.band_low_db, expected.band_low_db, tolerances.band_low_db);
    check("band_mid_db", actual.band_mid_db, expected.band_mid_db, tolerances.band_mid_db);
    check("band_high_db", actual.band_high_db, expected.band_high_db, tolerances.band_high_db);
    check("sample_peak_dbfs",
          actual.sample_peak_dbfs,
          expected.sample_peak_dbfs,
          tolerances.sample_peak_dbfs);
    return comparison;
}

json BuildReferenceDocument(std::string_view review_reason) {
    json scenarios_json = json::object();
    json thunder_distances = json::object();
    const auto defaults = BuildDefaultScenarios();
    for (const auto& params : defaults) {
        const auto rendered = RunScenario(params);
        if (params.name == "thunder_three_distances") {
            thunder_distances[std::string(params.distance_label)] = json{
                {"distance_m", params.thunder_distance_m},
                {"filter_cutoff_hz", params.filter_cutoff_hz},
                {"cue_gain", Round6(static_cast<double>(rendered.thunder_cue_gain))},
                {"flash_to_bang_s", Round6(static_cast<double>(rendered.flash_to_bang_s))},
                {"metrics", MetricsToJson(rendered.metrics)},
            };
        } else {
            scenarios_json[std::string(params.name)] = json{
                {"reverb_wet", params.reverb_wet},
                {"reverb_dry", params.reverb_dry},
                {"reverb_decay_s", params.reverb_decay},
                {"filter_cutoff_hz", params.filter_cutoff_hz},
                {"ambient_bus_gain", params.ambient_bus_gain},
                {"sfx_bus_gain", params.sfx_bus_gain},
                {"metrics", MetricsToJson(rendered.metrics)},
            };
        }
    }
    scenarios_json["thunder_three_distances"] = json{{"distances", thunder_distances}};

    return json{
        {"schema", kReferenceSchema},
        {"review_reason", std::string(review_reason)},
        {"sample_rate_hz", Luminumbra::Client::AudioRegression::kSampleRate},
        {"channels", Luminumbra::Client::AudioRegression::kChannels},
        {"duration_seconds", Luminumbra::Client::AudioRegression::kScenarioDurationSeconds},
        {"fixed_seed", "0x4C554D415544494F"},
        {"methodology",
         json{
             {"loudness",
              "ITU-R BS.1770-4 K-weighting at 48 kHz with 400 ms / 100 ms sliding blocks, "
              "-70 LUFS absolute gate, -10 LU relative gate."},
             {"lra",
              "P95 - P10 of gated 400 ms block loudness (-70 LUFS absolute gate, "
              "-20 LU relative gate)."},
             {"spectral_bands",
              "2nd-order Butterworth crossover: low (<250 Hz), mid (250-4000 Hz), "
              "high (>4000 Hz) mean-square dBFS."},
             {"peak", "Sample peak max(|s|) in dBFS across stereo output."},
         }},
        {"tolerances",
         json{
             {"integrated_lufs", 0.25},
             {"short_term_lra_lu", 0.25},
             {"band_low_db", 0.25},
             {"band_mid_db", 0.25},
             {"band_high_db", 0.25},
             {"sample_peak_dbfs", 0.25},
         }},
        {"negative_control_deltas",
         json{
             {"reverb_wet", json{{"scenario", "cave"}, {"delta", kNegativeReverbWetDelta}}},
             {"bus_gain", json{{"scenario", "open"}, {"delta", kNegativeBusGainDelta}}},
             {"filter_cutoff_hz",
              json{{"scenario", "indoor"}, {"delta", kNegativeFilterCutoffDeltaHz}}},
         }},
        {"scenarios", scenarios_json},
    };
}

bool IsBlank(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](unsigned char ch) {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    });
}

int WriteReferenceFixture(const std::filesystem::path& output_path,
                          bool confirm_reviewed,
                          std::string_view reason,
                          std::ostream& err_stream) {
    if (std::filesystem::exists(output_path) && (!confirm_reviewed || IsBlank(reason))) {
        err_stream << "Refusing to overwrite existing reference fixture without "
                      "--confirm-reviewed and a non-empty --reason.\n";
        return 2;
    }

    const std::string effective_reason =
        IsBlank(reason) ? std::string("initial committed baseline") : std::string(reason);
    const json document = BuildReferenceDocument(effective_reason);
    const auto parent = output_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent);
    }
    std::ofstream output(output_path);
    if (!output.is_open()) {
        err_stream << "Failed to open reference fixture for write: " << output_path << '\n';
        return 3;
    }
    output << std::setw(2) << document << '\n';
    return 0;
}

TEST(AudioLoudnessSpectralRegression, MatchesCommittedReferenceForAllSixScenarios) {
    std::string error;
    const auto maybe_doc = LoadReferenceJson(ReferenceFixturePath(), error);
    if (!maybe_doc) {
        FAIL() << error;
        return;
    }
    const json& document = *maybe_doc;
    ASSERT_EQ(document.at("schema").get<std::string>(), kReferenceSchema);
    const MetricTolerances tolerances = ParseTolerances(document.at("tolerances"));
    const json& scenarios_json = document.at("scenarios");

    const auto defaults = BuildDefaultScenarios();
    for (const auto& params : defaults) {
        const auto rendered = RunScenario(params);
        const json& expected_metrics_json =
            params.name == "thunder_three_distances"
                ? scenarios_json.at("thunder_three_distances")
                      .at("distances")
                      .at(std::string(params.distance_label))
                      .at("metrics")
                : scenarios_json.at(std::string(params.name)).at("metrics");
        const ScenarioMetrics expected = ParseMetrics(expected_metrics_json);
        const MetricComparison cmp = CompareMetrics(rendered.metrics, expected, tolerances);
        EXPECT_TRUE(cmp.all_within_tolerance)
            << "Scenario '" << params.name << "'"
            << (params.distance_label.empty() ? "" : "/" + std::string(params.distance_label))
            << " drifted from committed reference: " << cmp.detail;
    }
}

TEST(AudioLoudnessSpectralRegression, RenderIsBitDeterministicWithFixedSeed) {
    ScenarioParams cave{};
    ASSERT_TRUE(FindDefaultScenario("cave", "", cave));
    const std::vector<float> first = RenderScenarioStereo(cave);
    const std::vector<float> second = RenderScenarioStereo(cave);
    ASSERT_EQ(first.size(), second.size());
    EXPECT_EQ(first, second);
    const ScenarioMetrics m1 = AnalyzeStereoMetrics(first);
    const ScenarioMetrics m2 = AnalyzeStereoMetrics(second);
    EXPECT_DOUBLE_EQ(m1.integrated_lufs, m2.integrated_lufs);
    EXPECT_DOUBLE_EQ(m1.short_term_lra_lu, m2.short_term_lra_lu);
    EXPECT_DOUBLE_EQ(m1.sample_peak_dbfs, m2.sample_peak_dbfs);
}

TEST(AudioLoudnessSpectralRegression, PhysicalOrderingAcrossEnvironmentsAndThunderDistances) {
    ScenarioParams open_params{};
    ScenarioParams indoor_params{};
    ScenarioParams storm_params{};
    ScenarioParams thunder_near_params{};
    ScenarioParams thunder_mid_params{};
    ScenarioParams thunder_far_params{};
    ASSERT_TRUE(FindDefaultScenario("open", "", open_params));
    ASSERT_TRUE(FindDefaultScenario("indoor", "", indoor_params));
    ASSERT_TRUE(FindDefaultScenario("rain_to_storm", "", storm_params));
    ASSERT_TRUE(FindDefaultScenario("thunder_three_distances", "near", thunder_near_params));
    ASSERT_TRUE(FindDefaultScenario("thunder_three_distances", "mid", thunder_mid_params));
    ASSERT_TRUE(FindDefaultScenario("thunder_three_distances", "far", thunder_far_params));

    const auto open_res = RunScenario(open_params);
    const auto indoor_res = RunScenario(indoor_params);
    const auto storm_res = RunScenario(storm_params);
    const auto near_res = RunScenario(thunder_near_params);
    const auto mid_res = RunScenario(thunder_mid_params);
    const auto far_res = RunScenario(thunder_far_params);

    EXPECT_GT(storm_res.metrics.short_term_lra_lu, open_res.metrics.short_term_lra_lu + 3.0);
    EXPECT_GT(open_res.metrics.band_high_db, indoor_res.metrics.band_high_db + 3.0);

    EXPECT_GT(near_res.metrics.integrated_lufs, mid_res.metrics.integrated_lufs);
    EXPECT_GT(mid_res.metrics.integrated_lufs, far_res.metrics.integrated_lufs);
    EXPECT_GT(near_res.metrics.sample_peak_dbfs, mid_res.metrics.sample_peak_dbfs);
    EXPECT_GT(mid_res.metrics.sample_peak_dbfs, far_res.metrics.sample_peak_dbfs);
    EXPECT_GT(near_res.metrics.band_high_db, far_res.metrics.band_high_db);
    EXPECT_LT(near_res.flash_to_bang_s, mid_res.flash_to_bang_s);
    EXPECT_LT(mid_res.flash_to_bang_s, far_res.flash_to_bang_s);
}

TEST(AudioLoudnessSpectralRegression, NegativeControlDetectsReverbWetShift) {
    std::string error;
    const auto maybe_doc = LoadReferenceJson(ReferenceFixturePath(), error);
    if (!maybe_doc) {
        FAIL() << error;
        return;
    }
    const json& document = *maybe_doc;
    const MetricTolerances tolerances = ParseTolerances(document.at("tolerances"));
    const ScenarioMetrics expected =
        ParseMetrics(document.at("scenarios").at("cave").at("metrics"));

    ScenarioParams altered{};
    ASSERT_TRUE(FindDefaultScenario("cave", "", altered));
    altered.reverb_wet += kNegativeReverbWetDelta;
    const auto actual = RunScenario(altered);
    const MetricComparison cmp = CompareMetrics(actual.metrics, expected, tolerances);
    EXPECT_FALSE(cmp.all_within_tolerance)
        << "Reverb wet delta +" << kNegativeReverbWetDelta << " must fail regression check";
    EXPECT_GT(cmp.max_tolerance_ratio, 1.0);
}

TEST(AudioLoudnessSpectralRegression, NegativeControlDetectsBusGainShift) {
    std::string error;
    const auto maybe_doc = LoadReferenceJson(ReferenceFixturePath(), error);
    if (!maybe_doc) {
        FAIL() << error;
        return;
    }
    const json& document = *maybe_doc;
    const MetricTolerances tolerances = ParseTolerances(document.at("tolerances"));
    const ScenarioMetrics expected =
        ParseMetrics(document.at("scenarios").at("open").at("metrics"));

    ScenarioParams altered{};
    ASSERT_TRUE(FindDefaultScenario("open", "", altered));
    altered.sfx_bus_gain += kNegativeBusGainDelta;
    const auto actual = RunScenario(altered);
    const MetricComparison cmp = CompareMetrics(actual.metrics, expected, tolerances);
    EXPECT_FALSE(cmp.all_within_tolerance)
        << "SFX bus gain delta " << kNegativeBusGainDelta << " must fail regression check";
    EXPECT_GT(cmp.max_tolerance_ratio, 1.0);
}

TEST(AudioLoudnessSpectralRegression, NegativeControlDetectsFilterCutoffShift) {
    std::string error;
    const auto maybe_doc = LoadReferenceJson(ReferenceFixturePath(), error);
    if (!maybe_doc) {
        FAIL() << error;
        return;
    }
    const json& document = *maybe_doc;
    const MetricTolerances tolerances = ParseTolerances(document.at("tolerances"));
    const ScenarioMetrics expected =
        ParseMetrics(document.at("scenarios").at("indoor").at("metrics"));

    ScenarioParams altered{};
    ASSERT_TRUE(FindDefaultScenario("indoor", "", altered));
    altered.filter_cutoff_hz += kNegativeFilterCutoffDeltaHz;
    const auto actual = RunScenario(altered);
    const MetricComparison cmp = CompareMetrics(actual.metrics, expected, tolerances);
    EXPECT_FALSE(cmp.all_within_tolerance)
        << "Filter cutoff delta +" << kNegativeFilterCutoffDeltaHz
        << " Hz must fail regression check";
    EXPECT_GT(cmp.max_tolerance_ratio, 1.0);
}

TEST(AudioLoudnessSpectralRegression, ReferenceWriterRefusesUnreviewedOverwrite) {
    const Luminumbra::TestSupport::ScopedTempFile temp_file("audio_ref_writer_", ".json");
    const auto& target = temp_file.Path();
    {
        std::ofstream seed_file(target);
        seed_file << "{\"sentinel\":true}\n";
    }

    std::ostringstream err_stream;
    EXPECT_NE(WriteReferenceFixture(target, false, "", err_stream), 0);
    EXPECT_NE(WriteReferenceFixture(target, true, "   ", err_stream), 0);

    std::ifstream check_file(target);
    const json retained = json::parse(check_file);
    EXPECT_TRUE(retained.value("sentinel", false));
}

TEST(AudioLoudnessSpectralRegression, ReferenceWriterAllowsReviewedOverwrite) {
    const Luminumbra::TestSupport::ScopedTempFile temp_file("audio_ref_writer_ok_", ".json");
    const auto& target = temp_file.Path();
    {
        std::ofstream seed_file(target);
        seed_file << "{\"sentinel\":true}\n";
    }

    std::ostringstream err_stream;
    ASSERT_EQ(WriteReferenceFixture(target, true, "reviewed baseline check", err_stream), 0);

    std::ifstream check_file(target);
    const json updated = json::parse(check_file);
    EXPECT_EQ(updated.at("schema").get<std::string>(), kReferenceSchema);
    EXPECT_EQ(updated.at("review_reason").get<std::string>(), "reviewed baseline check");
    EXPECT_TRUE(updated.at("scenarios").contains("thunder_three_distances"));
}

} // namespace

int main(int argc, char** argv) {
    std::optional<std::filesystem::path> write_path;
    bool confirm_reviewed = false;
    std::string reason;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--write-reference" && i + 1 < argc) {
            write_path = std::filesystem::path(argv[++i]);
        } else if (arg == "--confirm-reviewed") {
            confirm_reviewed = true;
        } else if (arg == "--reason" && i + 1 < argc) {
            reason = argv[++i];
        }
    }

    if (write_path) {
        return WriteReferenceFixture(*write_path, confirm_reviewed, reason, std::cerr);
    }

    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
