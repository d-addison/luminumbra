#include "luminumbra_client/rendering/IndexedUniformNames.h"
#include "luminumbra_client/rendering/ShaderSource.h"
#include "luminumbra_client/rendering/passes/PassUniformLocations.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using Luminumbra::Rendering::InjectShaderDefines;
const std::array<std::string, 1> kDefines{"LUMINUMBRA_FAR_WORLD_LADDER 1"};

struct HeaderCase {
    const char* source;
    const char* expected;
};

TEST(ShaderSource, DefinesFollowRealVersionAndRestoreOriginalLines) {
    const std::array cases{
        HeaderCase{" \t\n\n#version 450 core\nvoid main() {}\n",
                   " \t\n\n#version 450 core\n#define LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 4\nvoid "
                   "main() {}\n"},
        HeaderCase{"// #version 110 is a comment\n#version 450 core\nvoid main() {}\n",
                   "// #version 110 is a comment\n#version 450 core\n#define "
                   "LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 3\nvoid main() {}\n"},
        HeaderCase{"/* leading\n#version 110\ncomment */\n#version 450 core\nvoid main() {}\n",
                   "/* leading\n#version 110\ncomment */\n#version 450 core\n#define "
                   "LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 5\nvoid main() {}\n"},
        HeaderCase{"// header\r\n#version 450 core\r\nvoid main() {}\r\n",
                   "// header\r\n#version 450 core\r\n#define LUMINUMBRA_FAR_WORLD_LADDER "
                   "1\r\n#line 3\r\nvoid main() {}\r\n"},
        HeaderCase{"#version 450 core // trailing #version 110\nvoid main() {}\n",
                   "#version 450 core // trailing #version 110\n#define "
                   "LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 2\nvoid main() {}\n"},
        HeaderCase{
            "/* no version */\nvoid main() {}\n",
            "#define LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 1\n/* no version */\nvoid main() {}\n"},
        HeaderCase{"#version 450 core /* trailing\n#version 110\ncomment */\nvoid main() {}\n",
                   "#version 450 core /* trailing\n#version 110\ncomment */\n#define "
                   "LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 4\nvoid main() {}\n"},
        HeaderCase{"# /* trivia */ version 450 core\nvoid main() {}\n",
                   "# /* trivia */ version 450 core\n#define LUMINUMBRA_FAR_WORLD_LADDER 1\n#line "
                   "2\nvoid main() {}\n"},
        HeaderCase{"#version 450 core",
                   "#version 450 core\n#define LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 2\n"},
        HeaderCase{
            "void main() {}\n#version 450 core\n",
            "#define LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 1\nvoid main() {}\n#version 450 core\n"},
        HeaderCase{"#versioned 450\n",
                   "#define LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 1\n#versioned 450\n"},
        HeaderCase{"/* comment */\r\nvoid main() {}\r\n",
                   "#define LUMINUMBRA_FAR_WORLD_LADDER 1\r\n#line 1\r\n/* comment */\r\nvoid "
                   "main() {}\r\n"},
        HeaderCase{"", "#define LUMINUMBRA_FAR_WORLD_LADDER 1\n#line 1\n"}};
    for (const auto& item : cases) {
        SCOPED_TRACE(item.source);
        std::string source = item.source, diagnostic;
        ASSERT_TRUE(InjectShaderDefines(source, kDefines, diagnostic)) << diagnostic;
        EXPECT_EQ(source, item.expected);
        // The no-define production path performs no lexer edits, even on CRLF,
        // a missing final newline, or a versionless source.
        source = item.source;
        ASSERT_TRUE(InjectShaderDefines(source, {}, diagnostic));
        EXPECT_EQ(source, item.source);
    }
}

TEST(ShaderSource, UnterminatedBlockCommentRefusesWithoutMutatingSource) {
    for (const char* text : {"/* leading\n#version 450 core\n",
                             "#version 450 core /* trailing\n",
                             "#version 450 core\nvoid main() {}\n/* unterminated",
                             "void main() {}\n/* unterminated"}) {
        SCOPED_TRACE(text);
        std::string source = text, diagnostic;
        EXPECT_FALSE(InjectShaderDefines(source, kDefines, diagnostic));
        EXPECT_EQ(source, text);
        EXPECT_NE(diagnostic.find("unterminated GLSL block comment at line "), std::string::npos);
    }
}

TEST(ShaderSource, CommentMarkersInLineCommentsAndQuotedOperandsAreInert) {
    std::string source = "// /* not a block comment\n#version 450 core\n"
                         "#define TEXT \"/* not a block comment\"\nvoid main() {}\n";
    std::string diagnostic;
    ASSERT_TRUE(InjectShaderDefines(source, kDefines, diagnostic)) << diagnostic;
    EXPECT_NE(source.find("#line 3\n#define TEXT"), std::string::npos);
}

TEST(ShaderSource, MultipleDefinesUseVersionLineEndingAndPreserveBodyLine) {
    std::string source = "// LF header\n#version 450 core\r\nvoid main() {}";
    const std::array<std::string, 2> defines{"FIRST 1", "SECOND 2"};
    std::string diagnostic;
    ASSERT_TRUE(InjectShaderDefines(source, defines, diagnostic)) << diagnostic;
    EXPECT_EQ(source,
              "// LF header\n#version 450 core\r\n"
              "#define FIRST 1\r\n#define SECOND 2\r\n#line 3\r\nvoid main() {}");
}
} // namespace

namespace {
using Luminumbra::Rendering::IndexedUniformNames;

template<std::size_t Count, std::size_t Fields>
void CheckIndexedNames(const std::array<std::string, Fields>& prefixes,
                       const std::array<std::string, Fields>& suffixes) {
    IndexedUniformNames<Count, Fields> cache;
    std::array<std::size_t, Count> builds{};
    const auto build = [&](std::size_t index) {
        ++builds[index];
        std::array<std::string, Fields> names{};
        for (std::size_t field = 0; field < Fields; ++field)
            names[field] = prefixes[field] + std::to_string(index) + suffixes[field];
        return names;
    };
    // Empty frames build nothing; shrinking/growing and reverse upload order
    // still build each accessed name only once in the current generation.
    for (std::uint64_t generation : {0U, 1U, 2U}) {
        for (std::size_t frame = 0; frame < 4; ++frame) {
            const auto count = frame == 0 ? 0 : (frame == 1 ? Count / 2 : Count);
            for (std::size_t offset = 0; offset < count; ++offset) {
                const auto index = count - offset - 1;
                const auto& names = cache.Get(generation, index, build);
                for (std::size_t field = 0; field < Fields; ++field)
                    EXPECT_EQ(names[field],
                              prefixes[field] + std::to_string(index) + suffixes[field]);
            }
        }
        for (const auto count : builds)
            EXPECT_EQ(count, generation + 1);
        // Failed reload keeps the generation, so even another full frame is free.
        for (std::size_t index = 0; index < Count; ++index) {
            cache.Get(generation, index, build);
            EXPECT_EQ(builds[index], generation + 1);
        }
    }
    cache.Reset(); // replacement shader can restart at the same generation
    for (std::size_t index = 0; index < Count; ++index) {
        cache.Get(2, index, build);
        cache.Get(2, index, build);
        EXPECT_EQ(builds[index], 4U);
    }
}

TEST(IndexedUniformNames, EveryShippingFamilyBuildsOncePerGeneration) {
    CheckIndexedNames<64, 1>({"u_samples["}, {"]"});
    CheckIndexedNames<32, 4>(
        {"u_pointLights[", "u_pointLights[", "u_pointLights[", "u_pointLights["},
        {"].position", "].color", "].radius", "].intensity"});
    CheckIndexedNames<4, 1>({"u_lightSpaceMatrices["}, {"]"});
    CheckIndexedNames<8, 3>({"u_flashNdc[", "u_flashPulse[", "u_flashOnscreen["}, {"]", "]", "]"});
    CheckIndexedNames<96, 2>({"u_bolt[", "u_boltInverseDepth["}, {"]", "]"});
}

TEST(IndexedUniformNames, ShaderInstancesRetainIndependentGenerations) {
    IndexedUniformNames<1> normal, contribution;
    std::size_t builds = 0;
    const auto build = [&](std::size_t) {
        ++builds;
        return IndexedUniformNames<1>::Names{"u_samples[0]"};
    };
    for (int frame = 0; frame < 4; ++frame) {
        normal.Get(1, 0, build);
        contribution.Get(1, 0, build);
    }
    EXPECT_EQ(builds, 2U);
    normal.Get(2, 0, build);
    contribution.Get(1, 0, build);
    EXPECT_EQ(builds, 3U);
}

TEST(IndexedUniformNames, RefusedIndexAndFailedBuildDoNotPublishEntries) {
    IndexedUniformNames<1> cache;
    std::size_t builds = 0;
    bool refuse = true;
    const auto build = [&](std::size_t) -> IndexedUniformNames<1>::Names {
        ++builds;
        if (refuse)
            throw std::runtime_error("name build refused");
        return {"u_samples[0]"};
    };
    EXPECT_THROW(cache.Get(1, 1, build), std::out_of_range);
    EXPECT_THROW(cache.Get(1, static_cast<std::size_t>(-1), build), std::out_of_range);
    EXPECT_EQ(builds, 0U);
    EXPECT_THROW(cache.Get(1, 0, build), std::runtime_error);
    refuse = false;
    EXPECT_EQ(cache.Get(1, 0, build)[0], "u_samples[0]");
    EXPECT_EQ(builds, 2U);
    refuse = true;
    EXPECT_EQ(cache.Get(1, 0, build)[0], "u_samples[0]");
    EXPECT_THROW(cache.Get(2, 0, build), std::runtime_error);
    // An unsuccessful generation change leaves the previous entry usable.
    EXPECT_EQ(cache.Get(1, 0, build)[0], "u_samples[0]");
    refuse = false;
    EXPECT_EQ(cache.Get(2, 0, build)[0], "u_samples[0]");
    EXPECT_EQ(builds, 4U);
    IndexedUniformNames<0> empty;
    EXPECT_THROW(empty.Get(0, 0, build), std::out_of_range);
    EXPECT_EQ(builds, 4U);
}

using Luminumbra::Rendering::PassUniformLocations;

TEST(PassUniformLocations, ResolvesOncePerProgramIdentityAndGeneration) {
    PassUniformLocations<3> cache;
    std::size_t resolves = 0;
    const auto resolve = [&](std::size_t index) {
        ++resolves;
        return static_cast<std::int32_t>(10 + index);
    };
    const int owner_a = 0;
    const int owner_b = 0;
    // Every later frame with the same identity reads the stored locations.
    for (int frame = 0; frame < 5; ++frame) {
        const auto& locations = cache.Get(&owner_a, 7, 1, resolve);
        EXPECT_EQ(locations[0], 10);
        EXPECT_EQ(locations[2], 12);
    }
    EXPECT_EQ(resolves, 3U);
    // A successful reload bumps the generation and re-resolves exactly once.
    cache.Get(&owner_a, 7, 2, resolve);
    cache.Get(&owner_a, 7, 2, resolve);
    EXPECT_EQ(resolves, 6U);
    // A different program name or Shader object is a different identity.
    cache.Get(&owner_a, 8, 2, resolve);
    EXPECT_EQ(resolves, 9U);
    cache.Get(&owner_b, 8, 2, resolve);
    EXPECT_EQ(resolves, 12U);
    cache.Get(&owner_b, 8, 2, resolve);
    EXPECT_EQ(resolves, 12U);
}

TEST(PassUniformLocations, ResetForcesResolveAndKeepsMissingUniformsAsNegative) {
    PassUniformLocations<2> cache;
    std::size_t resolves = 0;
    const auto resolve = [&](std::size_t index) {
        ++resolves;
        return index == 0 ? std::int32_t{4} : std::int32_t{-1};
    };
    const int owner = 0;
    EXPECT_EQ(cache.Get(&owner, 3, 1, resolve)[1], -1);
    cache.Get(&owner, 3, 1, resolve);
    EXPECT_EQ(resolves, 2U);
    cache.Reset();
    EXPECT_EQ(cache.Get(&owner, 3, 1, resolve)[0], 4);
    EXPECT_EQ(resolves, 4U);
}

TEST(PassUniformLocations, FailedResolveKeepsPreviousIdentityUsable) {
    PassUniformLocations<2> cache;
    bool refuse = false;
    std::size_t resolves = 0;
    const auto resolve = [&](std::size_t index) -> std::int32_t {
        if (refuse && index == 1) {
            throw std::runtime_error("resolve refused");
        }
        ++resolves;
        return static_cast<std::int32_t>(index);
    };
    const int owner = 0;
    cache.Get(&owner, 3, 1, resolve);
    refuse = true;
    EXPECT_THROW(cache.Get(&owner, 3, 2, resolve), std::runtime_error);
    // The previous generation still hits; the failed one stays eligible for a retry.
    const auto before = resolves;
    EXPECT_EQ(cache.Get(&owner, 3, 1, resolve)[1], 1);
    EXPECT_EQ(resolves, before);
    refuse = false;
    EXPECT_EQ(cache.Get(&owner, 3, 2, resolve)[1], 1);
    EXPECT_GT(resolves, before);
}

struct FakePassShader {
    std::uint32_t id = 0;
    std::uint64_t generation = 0;
    std::uint32_t Id() const {
        return id;
    }
    std::uint64_t ProgramGeneration() const {
        return generation;
    }
};

TEST(PassUniformLocations, ResolveHelperQueriesEachNameOncePerProgramGeneration) {
    using Luminumbra::Rendering::ResolvePassUniformLocations;
    PassUniformLocations<3> cache;
    const std::array<const char*, 3> names{"u_live_factor", "u_crest_y", "u_foot_y"};
    std::vector<std::string> queries;
    const auto query = [&](std::uint32_t program, const char* name) {
        queries.push_back(std::to_string(program) + ":" + name);
        return std::string_view(name) == "u_foot_y" ? -1 : static_cast<int>(queries.size());
    };
    FakePassShader shader{5, 1};
    for (int draw = 0; draw < 100; ++draw) {
        const auto& locations = ResolvePassUniformLocations(cache, shader, names, query);
        EXPECT_EQ(locations[0], 1);
        EXPECT_EQ(locations[1], 2);
        EXPECT_EQ(locations[2], -1);
    }
    ASSERT_EQ(queries.size(), 3U);
    EXPECT_EQ(queries[0], "5:u_live_factor");
    EXPECT_EQ(queries[2], "5:u_foot_y");
    // A successful reload bumps the generation; the next draw re-resolves once.
    shader.generation = 2;
    ResolvePassUniformLocations(cache, shader, names, query);
    ResolvePassUniformLocations(cache, shader, names, query);
    EXPECT_EQ(queries.size(), 6U);
    // A rebuilt shader (new program name) re-resolves in the new program.
    shader.id = 9;
    ResolvePassUniformLocations(cache, shader, names, query);
    ASSERT_EQ(queries.size(), 9U);
    EXPECT_EQ(queries[6], "9:u_live_factor");
    cache.Reset();
    ResolvePassUniformLocations(cache, shader, names, query);
    EXPECT_EQ(queries.size(), 12U);
}
// The offline shader gate (tools/ci/compile_shaders.py) keeps byte fixtures in
// tools/ci/shader_programs.json. Replay the post-include source of each one through the
// production define injection with the variant's defines in runtime order, so the Python
// model and InjectShaderDefines cannot drift apart.
TEST(ShaderSource, ManifestFixturesMatchRuntimeInjection) {
    std::ifstream stream(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                             "tools/ci/shader_programs.json",
                         std::ios::binary);
    ASSERT_TRUE(stream.good());
    const nlohmann::json manifest = nlohmann::json::parse(stream);
    ASSERT_FALSE(manifest.at("fixtures").empty());
    for (const nlohmann::json& fixture : manifest.at("fixtures")) {
        SCOPED_TRACE(fixture.at("name").get<std::string>());
        const std::string stage = fixture.at("stage").get<std::string>();
        const std::string variant = fixture.at("variant").get<std::string>();
        std::string source = fixture.at("pre").get<std::string>();
        if (!variant.empty()) {
            const nlohmann::json& entry = manifest.at("variants").at(variant);
            std::vector<std::string> defines = entry.at("defines").get<std::vector<std::string>>();
            if (stage == "frag" && entry.contains("fragment_defines")) {
                for (const std::string& define :
                     entry.at("fragment_defines").get<std::vector<std::string>>()) {
                    defines.push_back(define);
                }
            }
            if (entry.value("placement", std::string("after_version")) == "after_first_line") {
                std::string block;
                for (const std::string& define : defines) {
                    block += "#define " + define + "\n";
                }
                source.insert(source.find('\n') + 1, block);
            } else {
                std::string diagnostic;
                ASSERT_TRUE(InjectShaderDefines(source, defines, diagnostic)) << diagnostic;
            }
            if (stage == "frag" && entry.value("wrapper", false)) {
                source += manifest.at("wrapper_tail").get<std::string>();
            }
        }
        EXPECT_EQ(source, fixture.at("final").get<std::string>());
    }
}

// Runtime define lists for the combined permutations: each define lands in list order after
// the version line and the original line numbering is restored once.
TEST(ShaderSource, CombinedDiagnosticAndLadderDefinesKeepRuntimeOrder) {
    const std::string base = "#version 450 core\nvoid main() {}\n";
    const std::array<std::string, 2> ids_ladder{"LUMIN_DIAG_IDS 1",
                                                "LUMINUMBRA_FAR_WORLD_LADDER 1"};
    std::string source = base;
    std::string diagnostic;
    ASSERT_TRUE(InjectShaderDefines(source, ids_ladder, diagnostic)) << diagnostic;
    EXPECT_EQ(source,
              "#version 450 core\n#define LUMIN_DIAG_IDS 1\n#define LUMINUMBRA_FAR_WORLD_LADDER "
              "1\n#line 2\nvoid main() {}\n");

    const std::array<std::string, 2> surface_ladder{"LUMIN_DIAG_SURFACE 1",
                                                    "LUMINUMBRA_FAR_WORLD_LADDER 1"};
    source = base;
    ASSERT_TRUE(InjectShaderDefines(source, surface_ladder, diagnostic)) << diagnostic;
    EXPECT_EQ(
        source,
        "#version 450 core\n#define LUMIN_DIAG_SURFACE 1\n#define LUMINUMBRA_FAR_WORLD_LADDER "
        "1\n#line 2\nvoid main() {}\n");

    const std::array<std::string, 3> zero_ids_fragment{"LUMIN_DIAG_ZERO_IDS 1",
                                                       "LUMINUMBRA_FAR_WORLD_LADDER 1",
                                                       "main lumin_diagnostic_original_main"};
    source = base;
    ASSERT_TRUE(InjectShaderDefines(source, zero_ids_fragment, diagnostic)) << diagnostic;
    EXPECT_EQ(source,
              "#version 450 core\n#define LUMIN_DIAG_ZERO_IDS 1\n#define "
              "LUMINUMBRA_FAR_WORLD_LADDER 1\n#define main lumin_diagnostic_original_main\n#line "
              "2\nvoid main() {}\n");
}
} // namespace
