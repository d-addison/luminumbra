#include "../support/UniqueTempPath.h"
#include "app/GraphicsSessionOverrides.h"
#include "core/RuntimeScenarioConfig.h"
#include "core/StrictNumeric.h"
#include "core/TimelapseVista.h"
#include "core/scenarios/PerfLeverTiming.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <filesystem>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Luminumbra::Client::ScenarioHarness::ParseRuntimeScenarioConfig;
using Luminumbra::Core::ParseNumber;

auto Parse(std::vector<std::string> arguments, const fs::path& root = {}) {
    std::vector<char*> argv;
    for (auto& argument : arguments)
        argv.push_back(argument.data());
    return ParseRuntimeScenarioConfig(static_cast<int>(argv.size()), argv.data(), root);
}

auto ParsePaths(std::vector<std::string> arguments) {
    std::vector<char*> argv;
    for (auto& argument : arguments)
        argv.push_back(argument.data());
    return Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
        static_cast<int>(argv.size()), argv.data());
}

template<class Parser>
auto ParseNumericOption(std::vector<std::string> arguments,
                        const Parser& parser,
                        const std::string& flag = "--value") {
    std::vector<char*> argv;
    for (auto& argument : arguments)
        argv.push_back(argument.data());
    return parser(static_cast<int>(argv.size()), argv.data(), flag);
}

template<class Parser>
void ExpectInvalidNumericOption(const std::vector<std::string>& arguments, const Parser& parser) {
    decltype(ParseNumericOption(arguments, parser)) result;
    EXPECT_THROW(
        {
            try {
                result = ParseNumericOption(arguments, parser);
            } catch (const std::invalid_argument& error) {
                EXPECT_NE(std::string(error.what()).find("--value"), std::string::npos);
                throw;
            }
        },
        std::invalid_argument);
    EXPECT_FALSE(result.has_value()) << "no partial result may escape a failed parse";
}

struct LeverTimestamps {
    static inline std::array<std::uint64_t, 10> stamps;
    static inline std::uint64_t time;
    static bool supported() {
        return true;
    }
    static unsigned counter_bits() {
        return 64;
    }
    static void create(std::uint32_t* ids, std::size_t count) {
        ASSERT_EQ(count, stamps.size());
        for (std::size_t i = 0; i < count; ++i)
            ids[i] = static_cast<std::uint32_t>(i);
    }
    static void stamp(std::uint32_t id) {
        time += (1 + id) * 1000000;
        stamps.at(id) = time;
    }
    static std::uint64_t result(std::uint32_t id) {
        return stamps.at(id);
    }
    static void destroy(const std::uint32_t*, std::size_t) {}
};

TEST(RuntimePathOptions, PackagesTakeTheServersValues) {
    EXPECT_TRUE(ParsePaths({"client"}).packages.empty());
    EXPECT_EQ(ParsePaths({"client", "--packages", "mods/packages"}).packages, "mods/packages");
    EXPECT_EQ(ParsePaths({"client", "--packages=mods"}).packages, "mods");
    EXPECT_THROW(ParsePaths({"client", "--packages"}), std::invalid_argument);
    EXPECT_THROW(ParsePaths({"client", "--packages="}), std::invalid_argument);
    EXPECT_THROW(ParsePaths({"client", "--packages", "a", "--packages", "b"}),
                 std::invalid_argument);
    // The other folders still have to be absolute.
    EXPECT_THROW(ParsePaths({"client", "--save-root", "saves"}), std::invalid_argument);
}

TEST(PerfLeverTiming, RecordsTheGlAdapterAndSoftwareClassification) {
    using Luminumbra::Client::ScenarioHarness::PerfLeverTimingHeader;
    luminumbra::core::GraphicsHardwareInputs inputs;
    inputs.vendor = "AMD";
    inputs.renderer = "AMD Radeon RX 6800 XT (radeonsi, LLVM 18.1.8)";
    inputs.version = "4.6 Mesa";
    const auto header = PerfLeverTimingHeader(inputs);
    const nlohmann::json expected{{"vendor", inputs.vendor},
                                  {"renderer", inputs.renderer},
                                  {"version", inputs.version},
                                  {"software", false}};
    EXPECT_EQ(header.at("schema"), "luminumbra.perf_lever_timing.v1");
    EXPECT_EQ(header.at("gl_renderer"), expected);

    inputs.vendor = "Mesa";
    constexpr auto software =
        std::to_array<const char*>({"llvmpipe (LLVM 18.1)", "D3D12 (AMD Radeon RX 6800 XT)"});
    for (const auto* renderer : software) {
        inputs.renderer = renderer;
        const auto fixture = PerfLeverTimingHeader(inputs);
        EXPECT_EQ(fixture.at("gl_renderer").at("software"), true) << renderer;
    }
    inputs.version.clear();
    EXPECT_THROW(PerfLeverTimingHeader(inputs), std::runtime_error);
}

TEST(PerfLeverTiming, ReplaysIdenticalPathAndResolvesEachPassInItsOwnArm) {
    using namespace Luminumbra::Client::ScenarioHarness;
    using namespace Luminumbra::Rendering;
    const auto* original = &PerformanceLevers();
    const auto ids = PerfLeverSwitches::Ids();
    std::vector<std::string> observed;
    const auto rounds = MeasurePerfLevers<LeverTimestamps>([&](PerfLeverPose pose) {
        const auto expected = kPerfLeverPath[observed.size() % kPerfLeverPath.size()];
        EXPECT_EQ(pose.yaw, expected.yaw);
        EXPECT_EQ(pose.solar_time, expected.solar_time);
        std::string off;
        for (std::size_t i = 0; i < ids.size(); ++i)
            if (!PerformanceLevers().Enabled(static_cast<PerfLever>(i)))
                off += ids[i];
        observed.push_back(off);
        auto& probe = *PerfLeverProbe::current;
        probe.opaque_copies = off == "opaque_copy_prune" ? 1u : 0u;
        for (const auto pass : {PerfLeverProbe::Pass::SkyView,
                                PerfLeverProbe::Pass::GBuffer,
                                PerfLeverProbe::Pass::OpaqueSnapshot,
                                PerfLeverProbe::Pass::Water}) {
            const PerfLeverProbe::Interval interval(pass);
            EXPECT_EQ(probe.active, pass);
        }
    });
    EXPECT_EQ(&PerformanceLevers(), original);
    ASSERT_EQ(rounds.size(), 8u);
    std::size_t index = 5 * kPerfLeverPath.size(); // discarded warmup
    ASSERT_EQ(observed.size(), 9 * index);
    for (const auto& runs : rounds) {
        ASSERT_EQ(runs.size(), 5u);
        EXPECT_EQ(runs[0]["off"], "");
        std::set<std::string> seen;
        for (const auto& run : runs) {
            const auto off = run["off"].get<std::string>();
            EXPECT_TRUE(seen.insert(off).second);
            ASSERT_EQ(run["frames"].size(), kPerfLeverPath.size());
            for (const auto& frame : run["frames"]) {
                EXPECT_EQ(observed.at(index++), off);
                EXPECT_EQ(frame["opaque_snapshot"]["copies"], off == "opaque_copy_prune" ? 1 : 0);
                EXPECT_EQ(frame["gbuffer"]["gpu_ms"], 4);
                EXPECT_EQ(frame["water"]["gpu_ms"], 6);
                EXPECT_EQ(frame["opaque_snapshot"]["gpu_ms"], 8);
                EXPECT_EQ(frame["sky_view_refresh"]["gpu_ms"], 10);
                EXPECT_GE(frame["gbuffer"]["cpu_ms"].get<double>(), 0);
            }
        }
    }
}

TEST(PerfLeverTiming, MissingPassCannotReusePriorQueriesAndRestoresSwitches) {
    using namespace Luminumbra::Client::ScenarioHarness;
    using namespace Luminumbra::Rendering;
    const auto* original = &PerformanceLevers();
    PerfLeverTimers<LeverTimestamps> timers;
    EXPECT_THROW(timers.frame(PerfLeverSwitches::Parse("static_prop_spatial"), [] {}),
                 std::runtime_error);
    EXPECT_EQ(&PerformanceLevers(), original);
    EXPECT_EQ(PerfLeverProbe::current, nullptr);
}

TEST(PerfLeverTiming, StartsOneFreshWorldAndRefusesCompetingDrivers) {
    const auto config = Parse({"client", "--scenario", "perf_lever_timing"});
    EXPECT_TRUE(config.auto_create_world);
    EXPECT_TRUE(config.auto_enter_world);
    EXPECT_TRUE(config.no_ui);
    EXPECT_EQ(config.world_preset, "flat_lands");
    EXPECT_EQ(config.software_renderer_refusal({}), "perf_lever_timing");
    const auto fixture =
        Parse({"client", "--scenario", "perf_lever_timing", "--allow-software-renderer"});
    EXPECT_TRUE(fixture.software_renderer_refusal({}).empty());
    for (const auto option : {"--load-world=existing",
                              "--world-preset=archipelago",
                              "--preset-json=custom.json",
                              "--render-benchmark=out.json",
                              "--runtime-boot-metrics",
                              "--isolation-layers=water",
                              "--frame-scan=scan"}) {
        EXPECT_THROW(Parse({"client", "--scenario=perf_lever_timing", option}),
                     std::invalid_argument)
            << option;
    }
}

TEST(RuntimeSurfaceOptionsTest, SoftwareRendererRefusesOnlyTimingModesUnlessExplicitlyAllowed) {
    const auto play = Parse({"client"});
    EXPECT_TRUE(play.software_renderer_refusal({}).empty());
    EXPECT_EQ(play.software_renderer_refusal({.render_benchmark = true}), "--render-benchmark");
    EXPECT_EQ(play.software_renderer_refusal({.runtime_boot = true}), "--runtime-boot-metrics");
    EXPECT_EQ(play.software_renderer_refusal({.gpu_pass_timing = true}), "--gpu-pass-timing");
    EXPECT_EQ(play.software_renderer_refusal({.profile_fly = true}), "--profile-fly");
    EXPECT_EQ(play.software_renderer_refusal({.frame_csv = true}), "--frame-attribution-csv");
    EXPECT_EQ(play.software_renderer_refusal({.frame_attribution = true}), "--frame-attribution");
    const auto visual = Parse({"client", "--scenario", "water_visual_smoke", "--timed-run", "30"});
    EXPECT_TRUE(visual.software_renderer_refusal({}).empty());
    auto performance = play;
    performance.scenario = "perf_example";
    EXPECT_EQ(performance.software_renderer_refusal({}), performance.scenario);
    performance.allow_software_renderer = true;
    EXPECT_TRUE(performance.software_renderer_refusal({}).empty());
    EXPECT_TRUE(performance.software_renderer_refusal({.render_benchmark = true}).empty());

    const auto foliage = Parse({"client", "--scenario", "foliage_visual_smoke"});
    EXPECT_EQ(foliage.software_renderer_refusal({}), foliage.scenario);
    const auto diagnostic =
        Parse({"client", "--scenario", "foliage_visual_smoke", "--allow-software-renderer"});
    EXPECT_TRUE(diagnostic.software_renderer_refusal({}).empty());
    EXPECT_TRUE(diagnostic.software_renderer_refusal({.render_benchmark = true}).empty());
}

TEST(RuntimeSurfaceOptionsTest, TerrainCullingIsOptOutForCaptures) {
    EXPECT_TRUE(Parse({"client"}).terrain_culling);
    const auto config = Parse({"client",
                               "--timelapse-frames",
                               "2",
                               "--no-terrain-culling",
                               "--isolation-layers=terrain,skybox"});
    EXPECT_FALSE(config.terrain_culling);
    EXPECT_EQ(config.isolation_layers, "terrain,skybox");
    EXPECT_TRUE(Parse({"client", "--no-terrain-culling=false"}).terrain_culling);
}

TEST(RuntimeSurfaceOptionsTest, DuskIsATimelapseStartTimeOnly) {
    const auto parse = Luminumbra::Client::ScenarioHarness::ParseCommandLineFloatOption;
    const std::string tod = "--timelapse-tod";
    EXPECT_EQ(ParseNumericOption({"client", tod, "dusk"}, parse, tod), 0.25f);
    EXPECT_EQ(ParseNumericOption({"client", "--timelapse-tod=dusk"}, parse, tod),
              ParseNumericOption({"client", tod, "0.25"}, parse, tod));
    EXPECT_THROW(ParseNumericOption({"client", tod, "dusky"}, parse, tod), std::invalid_argument);
    EXPECT_THROW(
        ParseNumericOption({"client", "--timelapse-daystep=dusk"}, parse, "--timelapse-daystep"),
        std::invalid_argument);
}

TEST(RuntimeSurfaceOptionsTest, StrictFloatOperandsDistinguishAbsentValidAndInvalid) {
    using Luminumbra::Client::ScenarioHarness::ParseCommandLineFloatOption;
    struct ValidCase {
        std::vector<std::string> arguments;
        std::optional<float> expected;
    };
    const ValidCase valid[] = {
        {{"client"}, std::nullopt},
        {{"client", "--other=3", "--value-extra=4"}, std::nullopt},
        {{"client", "--value", "0"}, 0.0f},
        {{"client", "--value=-2.5"}, -2.5f},
        {{"client", "--value", "-2.5"}, -2.5f},
        {{"client", "--value=+3.5"}, 3.5f},
        {{"client", "--value", "+3.5"}, 3.5f},
        {{"client", "--value", "1", "--value=2"}, 1.0f},
        {{"client", "--value=2", "--value", "1"}, 2.0f},
        {{"client", "--value=2", "--value"}, 2.0f},
    };
    for (const auto& test : valid) {
        SCOPED_TRACE(testing::PrintToString(test.arguments));
        EXPECT_EQ(ParseNumericOption(test.arguments, ParseCommandLineFloatOption), test.expected);
    }
    const std::vector<std::string> invalid[] = {
        {"client", "--value"},
        {"client", "--value="},
        {"client", "--value", ""},
        {"client", "--value", "--other", "3"},
        {"client", "--value=", "--value", "2"},
        {"client", "--value", "", "--value=2"},
    };
    for (const auto& arguments : invalid) {
        SCOPED_TRACE(testing::PrintToString(arguments));
        ExpectInvalidNumericOption(arguments, ParseCommandLineFloatOption);
    }
    for (const std::string operand :
         {"1abc", " 1", "1 ", "\t1", "1\n", "nan", "inf", "-inf", "1e9999"}) {
        SCOPED_TRACE(operand);
        ExpectInvalidNumericOption({"client", "--value", operand}, ParseCommandLineFloatOption);
        ExpectInvalidNumericOption({"client", "--value=" + operand}, ParseCommandLineFloatOption);
    }
}

TEST(RuntimeSurfaceOptionsTest, StrictFloat3OperandsDistinguishAbsentValidAndInvalid) {
    using Luminumbra::Client::ScenarioHarness::ParseCommandLineFloat3Option;
    struct ValidCase {
        std::vector<std::string> arguments;
        std::optional<std::array<float, 3>> expected;
    };
    const ValidCase valid[] = {
        {{"client"}, std::nullopt},
        {{"client", "--value-extra=1,2,3"}, std::nullopt},
        {{"client", "--value", "0,-2.5,+3.5"}, std::array{0.0f, -2.5f, 3.5f}},
        {{"client", "--value=+1,-2,3"}, std::array{1.0f, -2.0f, 3.0f}},
        {{"client", "--value", "1,2,3", "--value=4,5,6"}, std::array{1.0f, 2.0f, 3.0f}},
        {{"client", "--value=4,5,6", "--value", "1,2,3"}, std::array{4.0f, 5.0f, 6.0f}},
        {{"client", "--value=4,5,6", "--value"}, std::array{4.0f, 5.0f, 6.0f}},
    };
    for (const auto& test : valid) {
        SCOPED_TRACE(testing::PrintToString(test.arguments));
        EXPECT_EQ(ParseNumericOption(test.arguments, ParseCommandLineFloat3Option), test.expected);
    }
    const std::vector<std::string> invalid[] = {
        {"client", "--value"},
        {"client", "--value="},
        {"client", "--value", ""},
        {"client", "--value", "--other", "3"},
        {"client", "--value=", "--value", "1,2,3"},
        {"client", "--value", "", "--value=1,2,3"},
    };
    for (const auto& arguments : invalid) {
        SCOPED_TRACE(testing::PrintToString(arguments));
        ExpectInvalidNumericOption(arguments, ParseCommandLineFloat3Option);
    }
    for (const std::string operand : {"1,2",
                                      "1,2,3,4",
                                      "1,,3",
                                      ",2,3",
                                      "1,2,",
                                      "1,2,3,",
                                      "1,2,3abc",
                                      " 1,2,3",
                                      "1,2,3 ",
                                      "1, 2,3",
                                      "1,2,\t3",
                                      "nan,2,3",
                                      "1,inf,3",
                                      "1,2,nan",
                                      "1,2,inf",
                                      "1,2,-inf",
                                      "1,2,1e9999",
                                      "1e9999,2,3"}) {
        SCOPED_TRACE(operand);
        ExpectInvalidNumericOption({"client", "--value", operand}, ParseCommandLineFloat3Option);
        ExpectInvalidNumericOption({"client", "--value=" + operand}, ParseCommandLineFloat3Option);
    }
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        path = Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra-runtime-surface-");
    }
    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
    fs::path path;
};

TEST(RuntimeSurfaceOptionsTest, RefusesUnknownScenarioByNameBeforeCreatingOutputs) {
    const TemporaryDirectory temp;
    const auto save_root = temp.path / "saves";
    const auto artifact_dir = temp.path / "artifacts";
    const std::string unknown = "world_visual_swep";
    for (const std::vector<std::string>& arguments :
         {std::vector<std::string>{"client", "--scenario", unknown},
          std::vector<std::string>{"client", "--scenario=" + unknown}}) {
        auto options = arguments;
        options.insert(
            options.end(),
            {"--save-root", save_root.string(), "--runtime-artifact-dir", artifact_dir.string()});
        EXPECT_THROW(
            {
                try {
                    (void)ParsePaths(options);
                } catch (const std::invalid_argument& error) {
                    EXPECT_NE(std::string(error.what()).find(unknown), std::string::npos);
                    throw;
                }
            },
            std::invalid_argument);
        EXPECT_FALSE(fs::exists(save_root));
        EXPECT_FALSE(fs::exists(artifact_dir));
    }
}

TEST(RuntimeSurfaceOptionsTest, StartupAdmitsEveryRegisteredScenarioName) {
    namespace Harness = Luminumbra::Client::ScenarioHarness;
    for (const auto scenario : Harness::ScenarioName::kKnownNames) {
        SCOPED_TRACE(scenario);
        std::array<std::string, 3> arguments{"client", "--scenario", std::string(scenario)};
        std::array argv{arguments[0].data(), arguments[1].data(), arguments[2].data()};
        EXPECT_EQ(Harness::ResolveRuntimeScenario(static_cast<int>(argv.size()), argv.data()),
                  scenario);
    }
}

TEST(StrictNumericParsing, RefusesMalformedAndOutOfRangeNumbersWithoutAssignment) {
    for (const std::string text : {"12abc",
                                   "nan",
                                   "inf",
                                   " 12",
                                   "",
                                   "12 ",
                                   "\t12",
                                   "1e9999",
                                   "1e999",
                                   "+",
                                   "-",
                                   "++12",
                                   "+-12",
                                   "0x",
                                   "0x-1",
                                   "-0x",
                                   "0x1p2junk"}) {
        SCOPED_TRACE(text);
        int integer = 7;
        float single = 7.0f;
        double wide = 7.0;
        EXPECT_FALSE(ParseNumber(text, integer));
        EXPECT_FALSE(ParseNumber(text, single));
        EXPECT_FALSE(ParseNumber(text, wide));
        EXPECT_EQ(integer, 7);
        EXPECT_EQ(single, 7.0f);
        EXPECT_EQ(wide, 7.0);
    }
    for (const std::string text :
         {"1e-9999", "-1e-9999", "0x1p99999", "0x1p-99999", "NaN(payload)", "-infinity"}) {
        float single = 7.0f;
        double wide = 7.0;
        EXPECT_FALSE(ParseNumber(text, single)) << text;
        EXPECT_FALSE(ParseNumber(text, wide)) << text;
        EXPECT_EQ(single, 7.0f);
        EXPECT_EQ(wide, 7.0);
    }
    int integer = 7;
    double wide = 7.0;
    EXPECT_FALSE(ParseNumber("2147483648", integer));
    EXPECT_FALSE(ParseNumber("-2147483649", integer));
    EXPECT_FALSE(ParseNumber(std::string("12\0abc", 6), wide));
    EXPECT_EQ(integer, 7);
    EXPECT_EQ(wide, 7.0);
    uint64_t count = 7;
    EXPECT_FALSE(ParseNumber(std::string("12\0abc", 6), count));
    EXPECT_EQ(count, 7);
    for (const std::string text : {"-1", "18446744073709551616", "12abc", " 12", ""}) {
        EXPECT_FALSE(ParseNumber(text, count)) << text;
        EXPECT_EQ(count, 7);
    }
    ASSERT_TRUE(ParseNumber("18446744073709551615", count));
    EXPECT_EQ(count, std::numeric_limits<uint64_t>::max());
}

TEST(StrictNumericParsing, ValidNumbersMatchPreviousConversionsIncludingSignsAndHexFloats) {
    for (const std::string text : {"12", "+12", "-12", "0", "012", "2147483647", "-2147483648"}) {
        int parsed = 0;
        ASSERT_TRUE(ParseNumber(text, parsed)) << text;
        EXPECT_EQ(parsed, std::stoi(text));
    }
    for (const std::string text : {"12",
                                   "+12",
                                   "-12",
                                   "0",
                                   "-0",
                                   "+0.5",
                                   ".25",
                                   "12.",
                                   "1.25e-2",
                                   "3.4028234e38",
                                   "1.1754944e-38",
                                   "0x1.8p2",
                                   "-0X1.8p+2",
                                   "+0x1p-2"}) {
        float single = 0.0f;
        double wide = 0.0;
        ASSERT_TRUE(ParseNumber(text, single)) << text;
        ASSERT_TRUE(ParseNumber(text, wide)) << text;
        EXPECT_EQ(single, std::stof(text));
        EXPECT_EQ(wide, std::stod(text));
        EXPECT_EQ(std::signbit(single), std::signbit(std::stof(text)));
        EXPECT_EQ(std::signbit(wide), std::signbit(std::stod(text)));
    }
    uint64_t count = 0;
    ASSERT_TRUE(ParseNumber("18446744073709551615", count));
    EXPECT_EQ(count, std::numeric_limits<uint64_t>::max());
    ASSERT_TRUE(ParseNumber("+12", count));
    EXPECT_EQ(count, 12u);
}

TEST(StrictNumericParsing, RenderScaleOverrideKeepsSettingsOnFailureAndClampsValidValues) {
    for (const std::string text :
         {"0.5junk", "nan", "inf", "-inf", "", " 0.5", "0.5 ", "1e9999", "1e-9999"}) {
        SCOPED_TRACE(text);
        float scale = 0.0f;
        EXPECT_FALSE(ParseNumber(text, scale));
        EXPECT_EQ(scale, 0.0f);
        EXPECT_TRUE(Luminumbra::Client::GraphicsSessionOverrides("", scale, std::nullopt).empty());
    }
    for (const std::string text : {"0", "-0", "-0.5"}) {
        float scale = 1.0f;
        ASSERT_TRUE(ParseNumber(text, scale));
        EXPECT_TRUE(Luminumbra::Client::GraphicsSessionOverrides("", scale, std::nullopt).empty());
    }
    struct ScaleCase {
        const char* text;
        double expected;
    };
    constexpr ScaleCase cases[] = {
        {"0.25", 0.5}, {"0.5", 0.5}, {"+0.75", 0.75}, {"1", 1.0}, {"2", 1.0}, {"0x1p-1", 0.5}};
    for (const auto& test_case : cases) {
        float scale = 0.0f;
        ASSERT_TRUE(ParseNumber(test_case.text, scale));
        const auto overrides =
            Luminumbra::Client::GraphicsSessionOverrides("", scale, std::nullopt);
        ASSERT_EQ(overrides.count("render_scale"), 1u);
        const auto* actual_scale = std::get_if<double>(&overrides.at("render_scale"));
        ASSERT_NE(actual_scale, nullptr);
        EXPECT_EQ(*actual_scale, test_case.expected);
    }
}

TEST(StrictNumericParsing, ScenarioCaptureScalePinWinsOverEveryOtherScaleSource) {
    const auto render_scale = [](const luminumbra::core::GraphicsOverrides& overrides) {
        const auto found = overrides.find("render_scale");
        return found == overrides.end() ? std::optional<double>{}
                                        : std::optional<double>{std::get<double>(found->second)};
    };
    // An unpinned host keeps the benchmark profile and the environment scale.
    EXPECT_EQ(render_scale(Luminumbra::Client::GraphicsSessionOverrides(
                  "performance", std::nullopt, std::nullopt)),
              0.67);
    EXPECT_EQ(render_scale(Luminumbra::Client::GraphicsSessionOverrides("", 0.5f, std::nullopt)),
              0.5);
    // A scenario capture pins native scale over every sub-1.0 source.
    for (const std::string profile : {"", "quality", "performance"}) {
        for (const std::optional<float> environment :
             {std::optional<float>{}, std::optional<float>{0.5f}, std::optional<float>{0.8f}}) {
            SCOPED_TRACE(profile);
            EXPECT_EQ(render_scale(Luminumbra::Client::GraphicsSessionOverrides(
                          profile, environment, std::nullopt, true)),
                      1.0);
        }
    }
    // The pin carries no other override.
    EXPECT_EQ(Luminumbra::Client::GraphicsSessionOverrides("", std::nullopt, 1, true).size(), 2u);
}

TEST(StrictNumericParsing, MoonOverridesKeepTheirFallbacksOnFailureAndAcceptFiniteValues) {
    for (const std::string text : {"0.5junk",
                                   "nan",
                                   "NaN(payload)",
                                   "inf",
                                   "-inf",
                                   "",
                                   " 0.5",
                                   "0.5 ",
                                   "1e9999",
                                   "1e-9999"}) {
        SCOPED_TRACE(text);
        float illumination = -1.0f; // Select the configured illumination.
        float wrap_floor = 0.25f;
        EXPECT_FALSE(ParseNumber(text, illumination));
        EXPECT_FALSE(ParseNumber(text, wrap_floor));
        EXPECT_EQ(illumination, -1.0f);
        EXPECT_EQ(wrap_floor, 0.25f);
    }
    for (const std::string text : {"0", "0.5", "+0.75", "1", "2", "-1", "0x1p-1"}) {
        SCOPED_TRACE(text);
        float illumination = -1.0f;
        float wrap_floor = 0.25f;
        ASSERT_TRUE(ParseNumber(text, illumination));
        ASSERT_TRUE(ParseNumber(text, wrap_floor));
        EXPECT_EQ(illumination, std::stof(text));
        EXPECT_EQ(wrap_floor, std::stof(text));
    }
}

TEST(StrictNumericParsing, WorldGenSeedKeepsPreviousSeedOnFailureAndAcceptsIntBoundaries) {
    for (const std::string text : {"2147483648",
                                   "-2147483649",
                                   "9999999999999999999999",
                                   "0.5junk",
                                   "1337junk",
                                   "nan",
                                   "inf",
                                   "",
                                   "+",
                                   "-",
                                   " 12",
                                   "12 ",
                                   "1.5"}) {
        int seed = 1337;
        EXPECT_FALSE(ParseNumber(text, seed)) << text;
        EXPECT_EQ(seed, 1337) << text;
    }
    for (const std::string text : {"0", "42", "+42", "-42", "2147483647", "-2147483648"}) {
        int seed = 1337;
        ASSERT_TRUE(ParseNumber(text, seed)) << text;
        EXPECT_EQ(seed, std::stoi(text));
    }
}

TEST(RuntimeSurfaceOptionsTest, StrictScalarOptionsKeepTheirExistingFallbacksAndClamps) {
    namespace Harness = Luminumbra::Client::ScenarioHarness;
    for (const std::string text : {"12abc", "nan", "inf", " 12", "", "999999999999999999999999"}) {
        SCOPED_TRACE(text);
        std::vector<std::string> arguments{"client", "--number=" + text};
        std::vector<char*> argv;
        for (auto& argument : arguments)
            argv.push_back(argument.data());
        EXPECT_EQ(Harness::GetCommandLineIntOption(2, argv.data(), "--number", 9), 9);
        EXPECT_EQ(Harness::GetCommandLineUInt64Option(2, argv.data(), "--number", 9), 9u);
        const auto config =
            Parse({"client", "--foliage-density-scale=" + text, "--hang-watchdog-seconds=" + text});
        EXPECT_EQ(config.foliage_density_scale, 1.0f);
        EXPECT_EQ(config.hang_watchdog_seconds, 0);
    }
    const auto config = Parse({"client",
                               "--avatars=-2",
                               "--foliage-density-scale=2.5",
                               "--hang-watchdog-seconds=12",
                               "--memory-watermark-mb=+12"});
    EXPECT_EQ(config.avatars, 1); // Integer options retain their minimum-one clamp.
    EXPECT_EQ(config.foliage_density_scale, 2.5f);
    EXPECT_EQ(config.hang_watchdog_seconds, 12);
    EXPECT_EQ(config.memory_watermark_mb, 12u);
    EXPECT_EQ(Parse({"client", "--memory-watermark-mb=-1"}).memory_watermark_mb, 0u);
    EXPECT_EQ(Parse({"client", "--hang-watchdog-seconds=-1"}).hang_watchdog_seconds, 0);
    EXPECT_EQ(Parse({"client", "--foliage-density-scale=9"}).foliage_density_scale, 1.0f);
}

TEST(RuntimeSurfaceOptionsTest, StrictResolutionFailureKeepsBothDimensions) {
    const auto defaults = Parse({"client"});
    for (const std::string text : {"12abcx900",
                                   "1600x900abc",
                                   " 1600x900",
                                   "1600x 900",
                                   "",
                                   "nanx900",
                                   "1600xinf",
                                   "1600x",
                                   "x900",
                                   "1600",
                                   "0x900",
                                   "1600x0",
                                   "-1x900",
                                   "1600x99999999999999999999999",
                                   "1600x900x1"}) {
        const auto config = Parse({"client", "--resolution=" + text});
        EXPECT_EQ(config.windowed_width, defaults.windowed_width) << text;
        EXPECT_EQ(config.windowed_height, defaults.windowed_height) << text;
    }
    for (const std::string text : {"1600x900", "+1600X+900"}) {
        const auto config = Parse({"client", "--resolution=" + text});
        EXPECT_EQ(config.windowed_width, 1600);
        EXPECT_EQ(config.windowed_height, 900);
    }
}

TEST(StrictNumericParsing, WindowPresetsRoundTripWithoutPartialUpdates) {
    int width = 0;
    int height = 0;
    for (const std::string preset :
         {"1280x720", "1920x1080", "2560x1440", "3440x1440", "3840x1600", "3840x2160"}) {
        ASSERT_TRUE(Luminumbra::Core::ParseResolution(preset, width, height));
        EXPECT_EQ(std::to_string(width) + "x" + std::to_string(height), preset);
    }
    EXPECT_FALSE(Luminumbra::Core::ParseResolution("800x600junk", width, height));
    EXPECT_EQ(width, 3840);
    EXPECT_EQ(height, 2160);
}

TEST(StrictNumericParsing, TimelapsePanRefusesPrefixesAndKeepsItsClamp) {
    namespace Vista = Luminumbra::TimelapseVista;
    for (const std::string text : {"12abc", "nan", "inf", " 12", "", "1e9999"})
        EXPECT_EQ(Vista::ParsePanDegrees(text), std::nullopt) << text;
    EXPECT_EQ(Vista::ParsePanDegrees("+0.5"), std::optional<float>(0.5f));
    EXPECT_EQ(Vista::ParsePanDegrees("-12"), std::optional<float>(-2.0f));
    EXPECT_EQ(Vista::ParsePanDegrees("12"), std::optional<float>(2.0f));
}

TEST(RuntimeSurfaceOptionsTest, RefusesBeforeCreatingSaveRootInEitherArgumentOrder) {
    const TemporaryDirectory directory;
    const auto save_root = directory.path / "absent";
    for (const std::string flag :
         {"--horizon-radius", "--collision-radius", "--render-benchmark-stream-radius"}) {
        for (const std::string value : {"", "-1", "13", "10000", "1junk", "999999999999999999"}) {
            for (const bool radius_first : {false, true}) {
                for (const bool equals : {false, true}) {
                    const std::vector<std::string> radius_arguments =
                        equals
                            ? std::vector<std::string>{std::string(flag).append("=").append(value)}
                            : std::vector<std::string>{flag, value};
                    std::vector<std::string> arguments{"client"};
                    if (radius_first)
                        arguments.insert(
                            arguments.end(), radius_arguments.begin(), radius_arguments.end());
                    arguments.insert(arguments.end(), {"--save-root", save_root.string()});
                    if (!radius_first)
                        arguments.insert(
                            arguments.end(), radius_arguments.begin(), radius_arguments.end());
                    EXPECT_THROW(ParsePaths(arguments), std::invalid_argument);
                    EXPECT_FALSE(fs::exists(save_root));
                }
            }
        }
    }
    for (const std::string schema : {"v2", "v3", "v5", ""}) {
        for (const bool assigned : {false, true}) {
            std::vector<std::string> arguments{
                "client", "--save-root", save_root.string(), "--render-benchmark-schema=" + schema};
            if (assigned)
                arguments.emplace_back("--render-benchmark-stream-radius=0");
            else
                arguments.insert(arguments.end(), {"--render-benchmark-stream-radius", "1"});
            EXPECT_THROW(ParsePaths(arguments), std::invalid_argument);
            EXPECT_FALSE(fs::exists(save_root)) << "schema refusal created the save root";
        }
    }
    EXPECT_THROW(
        ParsePaths(
            {"client", "--save-root", save_root.string(), "--render-benchmark-stream-radius", "0"}),
        std::invalid_argument);
    EXPECT_FALSE(fs::exists(save_root)) << "stream-radius refusal created the save root";
    const auto accepted = ParsePaths({"client",
                                      "--save-root",
                                      save_root.string(),
                                      "--horizon-radius=12",
                                      "--collision-radius",
                                      "0"});
    EXPECT_EQ(accepted.save_root, save_root);
    EXPECT_TRUE(fs::is_directory(save_root));
}

TEST(RuntimeSurfaceOptionsTest, RefusesInvalidRadiiAndAcceptsBoundariesInBothSpellings) {
    for (const std::string flag :
         {"--horizon-radius", "--collision-radius", "--render-benchmark-stream-radius"}) {
        EXPECT_THROW(Parse({"client", flag}), std::invalid_argument);
        for (const std::string value : {"",
                                        "-1",
                                        "13",
                                        "10000",
                                        "2147483647",
                                        "4294967295",
                                        "99999999999999999999999999",
                                        "1junk",
                                        "0junk"}) {
            EXPECT_THROW(Parse({"client", flag, value}), std::invalid_argument);
            EXPECT_THROW(Parse({"client", std::string(flag).append("=").append(value)}),
                         std::invalid_argument);
        }
        for (const std::string value : {"0", "4", "12"}) {
            const auto separate = Parse({"client", "--render-benchmark-schema=v4", flag, value});
            const auto assigned = Parse({"client",
                                         "--render-benchmark-schema=v4",
                                         std::string(flag).append("=").append(value)});
            for (const auto* parsed : {&separate, &assigned}) {
                EXPECT_EQ(parsed->horizon_radius,
                          flag == "--horizon-radius" ? std::stoi(value) : 12);
                EXPECT_EQ(parsed->collision_radius,
                          flag == "--collision-radius" ? std::stoi(value) : 4);
                EXPECT_EQ(parsed->benchmark_stream_radius,
                          flag == "--render-benchmark-stream-radius" ? std::stoi(value) : 0);
            }
        }
        EXPECT_THROW(Parse({"client", flag, "13", flag, "4"}), std::invalid_argument);
        EXPECT_THROW(Parse({"client", flag, "4", flag, "13"}), std::invalid_argument);
    }
    EXPECT_EQ(Parse({"client"}).horizon_radius, 12);
    EXPECT_EQ(Parse({"client"}).collision_radius, 4);
    EXPECT_EQ(Parse({"client"}).benchmark_stream_radius, 0);
}

} // namespace
