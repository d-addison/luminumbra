"""Offline source contracts for the optional profile build (issue #395)."""

import ast
from collections import Counter
import hashlib
import json
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[2]


def read(path):
    return (ROOT / path).read_text(encoding="utf-8")


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def links_profiler_publicly(cmake):
    # Only names between PUBLIC and the next scope keyword are public links.
    code = re.sub(r"#[^\n]*", "", cmake)
    return re.search(r"target_link_libraries\(luminumbra_engine PUBLIC\s"
                     r"(?:(?!\b(?:PRIVATE|INTERFACE)\b)[^()])*\bluminumbra_profiler\b", code) is not None


def check_configuration():
    cmake = read("cmake/tracy.cmake")
    code = re.sub(r"(?m)#.*$", "", cmake)
    require(re.search(r"option\(LUMINUMBRA_ENABLE_TRACY\s+\"[^\"]*\"\s+OFF\)", code),
            "Tracy must default to OFF")
    # All dependency operations belong to the enabled branch. The default branch
    # is an empty interface with a status message, without a network operation.
    enabled = code.split("if(LUMINUMBRA_ENABLE_TRACY)", 1)[1].split("else()", 1)
    require("FetchContent" not in code.split("if(LUMINUMBRA_ENABLE_TRACY)", 1)[0],
            "No Tracy fetch before the opt-in gate")
    require("FetchContent_MakeAvailable(tracy)" in enabled[0], "Missing opt-in fetch")
    require("FetchContent" not in enabled[1] and "target_link_libraries" not in enabled[1]
            and "target_compile_definitions" not in enabled[1], "Default must be profiler-free")
    presets = json.loads(read("CMakePresets.json"))
    configurations = {p["name"]: p for p in presets["configurePresets"]}

    def variables(name):
        preset = configurations[name]
        result = {}
        parents = preset.get("inherits", [])
        if isinstance(parents, str):
            parents = [parents]
        for parent in reversed(parents):
            result.update(variables(parent))
        result.update(preset.get("cacheVariables", {}))
        return result

    for name in configurations:
        expected = "ON" if name == "profile" else "OFF"
        require(variables(name).get("LUMINUMBRA_ENABLE_TRACY") == expected,
                f"Unexpected Tracy setting in {name}")
    require(variables("profile")["CMAKE_BUILD_TYPE"] == "RelWithDebInfo",
            "Profile needs optimized symbols")
    require(any(p["name"] == "profile" and p["configurePreset"] == "profile"
                for p in presets["buildPresets"]), "Missing profile build preset")
    common = read("src/luminumbra_common/CMakeLists.txt")
    require(links_profiler_publicly(common),
            "Common worker code and public headers must share the profile definition")
    # The check must notice a removed, private or commented-out link.
    link = re.compile(r"(target_link_libraries\(luminumbra_engine PUBLIC\s[^()]*?)\bluminumbra_profiler\b")
    for name, replacement in (("removed", r"\1"), ("private", r"\1PRIVATE luminumbra_profiler PUBLIC"),
                              ("interface", r"\1INTERFACE luminumbra_profiler PUBLIC"),
                              ("commented", r"\1# luminumbra_profiler")):
        changed, count = link.subn(replacement, common, count=1)
        require(count == 1 and not links_profiler_publicly(changed),
                f"Profiler link check must refuse a {name} link")


def check_pix_markers():
    pix = re.sub(r"(?m)#.*$", "", read("cmake/pix.cmake"))
    before, enabled = pix.split("if(LUMINUMBRA_ENABLE_PIX_MARKERS)", 1)
    require(re.fullmatch(r'\s*option\(LUMINUMBRA_ENABLE_PIX_MARKERS "[^"]*" OFF\)\s*', before),
            "PIX markers must default to OFF and add nothing outside the opt-in gate")
    require(enabled.strip().endswith("endif()"), "All PIX setup belongs to the opt-in gate")
    require(not re.search(r"FetchContent|file\(DOWNLOAD|ExternalProject", pix),
            "CMake must never download WinPixEventRuntime")
    for line in ("if(NOT WIN32 OR NOT MSVC)",
                 "target_link_libraries(luminumbra_profiler INTERFACE luminumbra_pix_markers)",
                 "target_compile_definitions(luminumbra_profiler INTERFACE LUMINUMBRA_ENABLE_PIX_MARKERS)"):
        require(line in enabled, f"Missing PIX setup: {line}")
    root = read("CMakeLists.txt")
    require(root.index("include(cmake/tracy.cmake)") < root.index("include(cmake/pix.cmake)")
            < root.index("add_subdirectory(src)"), "PIX setup must follow the profiler target")
    # Nothing that CI or a release configures may turn the markers on.
    require("PIX_MARKERS" not in read("CMakePresets.json"), "No preset may enable PIX markers")
    for workflow in (ROOT / ".github/workflows").glob("*.yml"):
        require("PIX_MARKERS" not in workflow.read_text(encoding="utf-8"),
                f"No workflow may enable PIX markers: {workflow.name}")
    header = read("src/luminumbra_common/core/Profiler.h")
    require(re.search(r"#elif defined\(LUMINUMBRA_ENABLE_PIX_MARKERS\)\s+(?://[^\n]*\s+)*"
                      r'#include "core/PixProfiler\.h"\s+#else\n', header),
            "Profiler.h must send its scopes to PIX when the markers are on")
    for path, zone in (
            ("src/luminumbra_client/main_client.cpp", "Input poll"),
            ("src/luminumbra_client/main_client.cpp", "UI render"),
            ("src/luminumbra_common/world/GameSession.cpp", "Simulation"),
            ("src/luminumbra_common/systems/SHIELD_WorldSystem.cpp", "World streaming"),
            ("src/luminumbra_client/rendering/RenderPipeline.cpp", "Render submit")):
        require(read(path).count(f'LUMIN_PROFILE_ZONE_N("{zone}");') == 1,
                f"Missing frame phase: {zone}")
    notice = read("THIRD_PARTY_LICENSES.md")
    for token in ("WinPixEventRuntime 1.0.240308001", "LUMINUMBRA_ENABLE_PIX_MARKERS"):
        require(token in notice, f"Missing PIX runtime notice: {token}")


def check_disabled():
    header = read("src/luminumbra_common/core/Profiler.h")
    disabled = header.split("\n#else\n", 1)[1].split("#endif", 1)[0]
    macros = ("FRAME", "FRAME_N", "ZONE", "ZONE_N", "PLOT", "MSG", "THREAD")
    for macro in macros:
        require(re.search(r"^#define LUMIN_PROFILE_" + macro + r"\([^\n)]*\)[ \t]*$",
                          disabled, re.MULTILINE), f"Disabled {macro} must expand to nothing")
    require("#define LUMIN_PROFILE_LOCK(type, variable, mutex, name) type variable(mutex)" in disabled,
            "Disabled locks must preserve the original declaration")
    require("#define LUMIN_PROFILE_WAIT(name, ...) (__VA_ARGS__)" in disabled,
            "Disabled waits must preserve exactly one evaluation")
    tests = read("test/CMakeLists.txt")
    require("add_test(NAME ProfilerSourceContract" in tests, "Source contract must be registered")
    require("add_library(profiler_disabled_compile OBJECT core/profiler_disabled_compile.cpp)" in tests,
            "Missing compile-only disabled-macro target")
    require(not re.search(r"target_link_libraries\(profiler_disabled_compile\b", tests),
            "Disabled compile target must not inherit instrumentation")
    fixture = read("test/core/profiler_disabled_compile.cpp")
    check_disabled_fixture(fixture)
    job_header = read("src/luminumbra_common/core/JobSystem.h")
    require(re.search(r"#if defined\(LUMINUMBRA_ENABLE_TRACY\)\s+"
                      r"std::chrono::steady_clock::time_point enqueued_at\{\};\s+#endif", job_header),
            "Queue timestamp storage must disappear when disabled")


def cpp_without_comments(source):
    # Keep literals and line boundaries intact for directive/body parsing.
    source = re.sub(r"\\\r?\n", "", source)
    return re.sub(r'"(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/',
                  lambda match: ' ' + '\n' * match[0].count('\n')
                  if match[0].startswith(("//", "/*")) else match[0],
                  source, flags=re.DOTALL)


def cpp_code(source):
    return ''.join(re.findall(r'"(?:\\.|[^"\\])*"|[^\s" ]+', cpp_without_comments(source)))


def check_disabled_fixture(fixture):
    # Check the complete executable program, including directive boundaries.
    # Comments and body formatting may change; evidence must not become macro
    # replacement text, an extra scope, an overload or a conditional bypass.
    expected = r'''
#include "core/Profiler.h"

#if defined(LUMINUMBRA_ENABLE_TRACY) || defined(TRACY_ENABLE)
#error This compile-only target must remain independent of the profiler interface.
#endif

// Adjacent literals measure expansion without forwarding an empty macro argument.
#define PROFILE_EXPANSION_CONTROL() "expansion_control"
static_assert(sizeof("" PROFILE_EXPANSION_CONTROL()) == sizeof("expansion_control"));
static_assert(sizeof("" PROFILE_EXPANSION_CONTROL()) > 1);

// Undeclared arguments also prove that disabled events never evaluate inputs.
static_assert(sizeof("" LUMIN_PROFILE_FRAME()) == 1);
static_assert(sizeof("" LUMIN_PROFILE_FRAME_N(unknown_name)) == 1);
static_assert(sizeof("" LUMIN_PROFILE_ZONE()) == 1);
static_assert(sizeof("" LUMIN_PROFILE_ZONE_N(unknown_name)) == 1);
static_assert(sizeof("" LUMIN_PROFILE_PLOT(unknown_name, unknown_value)) == 1);
static_assert(sizeof("" LUMIN_PROFILE_MSG(unknown_text, unknown_size)) == 1);
static_assert(sizeof("" LUMIN_PROFILE_THREAD(unknown_name)) == 1);
#undef PROFILE_EXPANSION_CONTROL

namespace {
struct LockState {
    int held = 0;
    int acquisitions = 0;
    int releases = 0;
};

class CompileLock {
    LockState* m_state;

public:
    constexpr explicit CompileLock(LockState& state)
        : m_state(&state) {
        ++m_state->held;
        ++m_state->acquisitions;
    }
    CompileLock(const CompileLock&) = delete;
    CompileLock(CompileLock&&) = delete;
    CompileLock& operator=(const CompileLock&) = delete;
    CompileLock& operator=(CompileLock&&) = delete;
    constexpr ~CompileLock() {
        --m_state->held;
        ++m_state->releases;
    }
};

// Check the probe itself separately from the wrapper. Named constexpr functions
// expose scope exit and each counter independently of an immediate lambda.
constexpr bool CheckDirectLockLifetime() {
    LockState state{0, 0, 0};
    {
        const CompileLock lock(state);
        if (state.held != 1 || state.acquisitions != 1 || state.releases != 0)
            return false;
    }
    return state.held == 0 && state.acquisitions == 1 && state.releases == 1;
}

template<class Actual, class Expected>
inline constexpr bool SameLockType = false;
template<class Lock>
inline constexpr bool SameLockType<Lock, Lock> = true;

template<class Lock>
constexpr bool CheckLockLifetime() {
    LockState state{0, 0, 0};
    int mutex_evaluations = 0;
    {
        LUMIN_PROFILE_LOCK(Lock, lock, (++mutex_evaluations, state), unknown_name);
        static_assert(SameLockType<decltype(lock), Lock>);
        if (state.held != 1 || state.acquisitions != 1 || state.releases != 0 ||
            mutex_evaluations != 1)
            return false;
    }
    return state.held == 0 && state.acquisitions == 1 && state.releases == 1 &&
           mutex_evaluations == 1;
}

// The direct probe exercises the same scalar, void and captured-lambda sequence.
constexpr bool CheckDirectWaitEvaluation() {
    int evaluations = 0;
    if (++evaluations != 1)
        return false;
    static_cast<void>(++evaluations);
    if (evaluations != 2)
        return false;
    const int result = [&evaluations, increment = 1] {
        evaluations += increment;
        return evaluations;
    }();
    return result == 3 && evaluations == 3;
}

constexpr bool CheckWaitEvaluation() {
    int evaluations = 0;
    if (LUMIN_PROFILE_WAIT(unknown_name, ++evaluations) != 1)
        return false;
    LUMIN_PROFILE_WAIT(unknown_name, static_cast<void>(++evaluations));
    if (evaluations != 2)
        return false;
    const int result = LUMIN_PROFILE_WAIT(unknown_name, [&evaluations, increment = 1] {
        evaluations += increment;
        return evaluations;
    }());
    return result == 3 && evaluations == 3;
}

constexpr bool CheckDisabledEvents() {
    LUMIN_PROFILE_FRAME();
    LUMIN_PROFILE_FRAME_N(unknown_name);
    LUMIN_PROFILE_ZONE();
    LUMIN_PROFILE_ZONE_N(unknown_name);
    LUMIN_PROFILE_PLOT(unknown_name, unknown_value);
    LUMIN_PROFILE_MSG(unknown_text, unknown_size);
    LUMIN_PROFILE_THREAD(unknown_name);
    return true;
}

static_assert(CheckDirectLockLifetime());
static_assert(CheckLockLifetime<CompileLock>());
static_assert(CheckLockLifetime<const CompileLock>());
static_assert(CheckDirectWaitEvaluation());
static_assert(CheckWaitEvaluation());
static_assert(CheckDisabledEvents());
} // namespace
'''
    def directives(source):
        return [line.strip() for line in cpp_without_comments(source).splitlines()
                if line.lstrip().startswith("#")]

    require(directives(fixture) == directives(expected),
            "Disabled fixture directive boundaries must preserve executable assertions")
    require(cpp_code(fixture) == cpp_code(expected),
            "Disabled fixture lost its executable expansion, type, lifetime or evaluation contract")


def check_enabled_compile():
    tests = read("test/CMakeLists.txt")
    code = re.sub(r"(?m)#.*$", "", tests)
    enabled = re.search(r"if\(LUMINUMBRA_ENABLE_TRACY\)(.*?)endif\(\)", code, re.DOTALL)
    require(enabled, "Missing enabled compile fixture gate")
    for command in (
            "add_library(profiler_enabled_compile OBJECT core/profiler_enabled_compile.cpp)",
            "target_include_directories(profiler_enabled_compile PRIVATE ../src/luminumbra_common)",
            "target_link_libraries(profiler_enabled_compile PRIVATE luminumbra_profiler)",
            "luminumbra_configure_first_party_target(profiler_enabled_compile)"):
        require(command in enabled[1], f"Missing enabled compile contract: {command}")
    fixture = read("test/core/profiler_enabled_compile.cpp")
    for definition in ("LUMINUMBRA_ENABLE_TRACY", "TRACY_ENABLE", "TRACY_ON_DEMAND"):
        require(f"!defined({definition})" in fixture,
                f"Enabled fixture must refuse missing {definition}")
    for macro in ("FRAME", "FRAME_N", "ZONE", "ZONE_N", "PLOT", "MSG", "THREAD", "LOCK", "WAIT"):
        require(re.search(r"\bLUMIN_PROFILE_" + macro + r"\(", fixture),
                f"Missing enabled compile coverage for {macro}")
    for form in ("std::lock_guard<std::mutex>", "std::unique_lock",
                 "std::shared_lock<std::shared_mutex>", "lock.unlock()", "lock.owns_lock()",
                 "[&mutex, &shared_mutex]"):
        require(form in fixture, f"Missing lock/wait compile form: {form}")

    workflow = read(".github/workflows/ci.yml")
    job = workflow.split("\n  gns-compile-probe:\n", 1)[1].split("\n  diligent-rhi:", 1)[0]
    require("    runs-on: ubuntu-24.04\n" in job and "    timeout-minutes: 45\n" in job,
            "Profile qualification must retain the existing hosted runner and timeout")
    require("!cancelled() && needs.changes.outputs.needs_native != 'false'" in job,
            "Profile qualification must follow the native route and fail open when path classification fails")
    commands = []
    for step in re.split(r"(?=^      - name: )", job, flags=re.MULTILINE)[1:]:
        if "uses: ./tools/ci/packages" in step and "list: apt/gns.txt" in step:
            fallback = "        if: env.CI_TOOLCHAIN_IMAGE == ''\n"
            require(fallback in step, "Only the pulled image can replace the GNS package install")
            step = step.replace(fallback, "", 1)
            commands.append("install gns packages")
        elif "        run:" not in step:
            continue
        require(not re.search(r"^        (?:if|continue-on-error):", step, re.MULTILINE),
                "Profile qualification steps must neither skip nor ignore failure")
        if "        run:" not in step:
            continue
        # Compare executable commands only, allowing YAML indentation and shell continuations.
        script = step.split("        run:", 1)[1]
        script = re.sub(r"(?m)^\s*#.*$", "", script).replace("\\\n", " ")
        commands.append(" ".join(script.split()).removeprefix("| "))
    configure = (
        "python3 -I -B tools/ci/rmlui_source.py init --root build/gns-probe "
        "cmake --preset profile -B build/gns-probe "
        "\"-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')\" "
        "-C scratch/offline-init.cmake -DBUILD_TESTING=ON -DLUMINUMBRA_ENABLE_GNS=ON")
    require(configure in commands,
            "CI must configure the enabled profile preset with both compile fixtures available")
    configure_index = commands.index(configure)
    bootstrap = commands[:configure_index]
    require(bootstrap == ["python3 -I -B tools/ci/image/runner.py select", "install gns packages"],
            "Profile dependencies must be selected before configure")
    packages = read("tools/ci/packages/apt/gns.txt").split()
    for package in ("python3-numpy", "python3-pil"):
        require(package in packages, f"Profile BUILD_TESTING configuration requires {package} before configure")
    require(any(command.startswith(
        "cmake --build build/gns-probe --parallel 4 --target "
        "luminumbra_common luminumbra_server_app luminumbra_client_app luminumbra_client_qa_app "
        "profiler_enabled_compile profiler_disabled_compile ") for command in commands),
        "CI must compile and link every production consumer, plus both macro fixtures")
    require("ctest --test-dir build/gns-probe --no-tests=error -R '^ProfilerSourceContract$' "
            "--output-on-failure" in commands, "CI must execute the registered source contract")
    require("-DFETCHCONTENT_SOURCE_DIR_TRACY" not in job,
            "CI qualification must use the real pinned FetchContent dependency")

    # Sweep all instrumented production TUs, including the QA capture source;
    # each must remain in the actual application/library source manifests.
    for component in ("luminumbra_common", "luminumbra_client", "luminumbra_server"):
        manifest = re.sub(r"(?m)#.*$", "", read(f"src/{component}/sources.cmake"))
        # A path in set_source_files_properties alone does not compile it.
        sources = "\n".join(re.findall(
            r"\bset\((?:COMMON_ENGINE_SOURCES|COMMON_GAME_SOURCES|COMMON_ENGINE_ONLY_SOURCES|CLIENT_ENGINE_SOURCES|CLIENT_GAME_SOURCES|CLIENT_VENDOR_SOURCES|"
            r"CLIENT_QA_SOURCES|CLIENT_APP_SOURCES|SERVER_APP_SOURCES|SERVER_ENGINE_SOURCES|SESSION_WORLD_SOURCES)\b(.*?)\n\)",
            manifest, re.DOTALL))
        for source in (ROOT / "src" / component).rglob("*.cpp"):
            if re.search(r"\bLUMIN_PROFILE_\w+\(", source.read_text(encoding="utf-8")):
                relative = source.relative_to(ROOT / "src" / component).as_posix()
                require("${CMAKE_CURRENT_LIST_DIR}/" + relative in sources,
                        f"Instrumented production TU missing from native build: {relative}")
    tree = ast.parse(read("tools/ci/ci_paths.py"))
    suites = next(ast.literal_eval(node.value) for node in tree.body
                  if isinstance(node, ast.Assign)
                  and any(isinstance(target, ast.Name) and target.id == "PYTHON_TESTS"
                          for target in node.targets))
    require("test/tools/check_profiler_contract.py" in suites,
            "Standalone CI must execute profiler regressions as well as CTest")
    require("ci_paths.py python-tests" in workflow, "CI must execute the Python suite plan")


def check_disabled_gate():
    # Exercise the gate's actual regexes and allowlist without PowerShell. Only
    # named captures and the absolute end anchor need translation for Python.
    gate = read("tools/gates/validate-engine-frontier.ps1").split(
        "function Test-ProfilerDeterminismNeutral {", 1)[1].split(
        "\nfunction ", 1)[0]

    def pattern(name):
        match = re.search(r"\$" + name + r" = '([^']*)'", gate)
        require(match, f"Missing disabled gate pattern: {name}")
        expression = re.sub(r"\(\?<([a-z]+)>", r"(?P<\1>", match[1])
        return re.compile(expression.replace(r"\z", r"\Z"))

    comments = pattern("commentPattern")
    shape = pattern("shimPattern")
    conditional = pattern("enabledDirectivePattern")
    definition_block = re.search(r"\$disabledDefinitions = @\((.*?)\n\s*\)", gate, re.DOTALL)
    require(definition_block, "Gate must enumerate all disabled definitions")
    definitions = re.findall(r"'([^']+)'", definition_block[1])
    expected = ["#define LUMIN_PROFILE_" + event for event in (
        "FRAME()", "FRAME_N(name)", "ZONE()", "ZONE_N(name)",
        "PLOT(name, val)", "MSG(txt, size)", "THREAD(name)",
        "LOCK(type, variable, mutex, name) type variable(mutex)",
        "WAIT(name, ...) (__VA_ARGS__)")]
    require(definitions == expected, "Gate and disabled macro contracts must agree")
    for guard in (
            "[regex]::Replace($shimTxt, $commentPattern, '')",
            "[regex]::Match($shimCode, $shimPattern)",
            "-not $shimMatch.Success",
            "[regex]::IsMatch($shimMatch.Groups['enabled'].Value, $enabledDirectivePattern)",
            "$shimMatch.Groups['disabled'].Value -split '\\r?\\n'",
            "$definition = $line.Trim()",
            "$definition -cnotin $disabledDefinitions",
            "-not $seenDefinitions.Add($definition)",
            "[System.StringComparer]::Ordinal",
            "-not $seenDefinitions.Contains($definition)"):
        require(guard in gate, f"Missing disabled gate guard: {guard}")

    def accepts(header):
        match = shape.search(comments.sub("", header))
        if not match or conditional.search(match["enabled"]):
            return False
        lines = [line.strip() for line in match["disabled"].splitlines() if line.strip()]
        return len(lines) == len(definitions) and set(lines) == set(definitions)

    header = read("src/luminumbra_common/core/Profiler.h")
    for newline in ("\n", "\r\n"):
        candidate = header.replace("\n", newline)
        require(accepts(candidate), "Disabled gate must accept empty macros with LF or CRLF")
        enabled, separator, disabled = candidate.partition("#else" + newline)
        require(separator, "Missing disabled branch in mutation fixture")
        for definition in definitions:
            for replacement in ("", definition + " SideEffect()",
                                definition + " \\" + newline + " SideEffect()",
                                definition + newline + definition):
                changed = enabled + separator + disabled.replace(definition, replacement, 1)
                require(not accepts(changed),
                        f"Disabled gate accepted a missing, active or duplicate macro: {definition}")
        for injected in ('#include <tracy/Tracy.hpp>', 'int profiler_symbol;',
                         '#define EXTRA_EVENT() SideEffect()'):
            for changed in (injected + newline + candidate,
                            candidate + newline + injected,
                            candidate.replace("#else", "#else" + newline + injected, 1)):
                require(not accepts(changed), "Disabled gate accepted an include or symbol")
        require(not accepts(candidate.replace("#else", "#if 1" + newline + "#else", 1)),
                "Disabled gate must reject an ambiguous nested conditional")
        require(not accepts(candidate.replace("(__VA_ARGS__)",
                                              "((__VA_ARGS__), (__VA_ARGS__))")),
                "Disabled wait must preserve exactly one evaluation")


def function_body(source, signature):
    start = source.index("{", source.index(signature))
    depth = 0
    # Ignore braces in comments and strings when locating the function's end.
    tokens = re.finditer(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|[{}]',
                         source[start:], re.DOTALL)
    for token in tokens:
        if token[0] == "{":
            depth += 1
        elif token[0] == "}":
            depth -= 1
            if depth == 0:
                return source[start + 1:start + token.start()]
    raise AssertionError(f"Unclosed function: {signature}")


def check_sampling_zones():
    source = read("src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
    # Scalar helpers are called per sample/cell/vertex, including warm-cache
    # hydrology hits. Neither read nor write acquisition may emit a zone here.
    for name in ("SampleHydroOffsetMeters", "ComputeShapedHeightSample",
                 "ComputeShapedHeightSampleImpl", "ComputeShapedHeight",
                 "GetTerrainHeightAtCoarse", "SurfaceVertexMaterial", "ComputeClimateSample"):
        body = function_body(source, f"SHIELD_WorldSystem::{name}(")
        require("LUMIN_PROFILE_" not in body, f"Per-sample profiler overhead in {name}")
    for name, zone in (
            ("ComputeShapedHeightGrid", "Terrain height grid batch"),
            ("ComputeShapedHeightsAtPositions", "Terrain height position batch"),
            ("PrefetchHydroRegions", "Hydrology prefetch batch")):
        body = function_body(source, f"SHIELD_WorldSystem::{name}(")
        require(body.lstrip().startswith(f'LUMIN_PROFILE_ZONE_N("{zone}");')
                and body.count("LUMIN_PROFILE_") == 1,
                f"{name} must profile once at the batch boundary, outside all loops")
    header = read("src/luminumbra_common/systems/SHIELD_WorldSystem.h")
    body = function_body(header, "acquire_worldgen_sample_scope() const")
    require(body.lstrip().startswith('LUMIN_PROFILE_ZONE_N("Worldgen epoch lock wait");')
            and body.count("LUMIN_PROFILE_") == 1,
            "Epoch retries must share one acquisition zone per sampling job")


def check_dependency():
    cmake = read("cmake/tracy.cmake")
    tag = re.search(r'set\(LUMINUMBRA_TRACY_TAG "(v[0-9.]+)"\)', cmake)
    revision = re.search(r'set\(LUMINUMBRA_TRACY_REVISION "([0-9a-f]{40})"\)', cmake)
    require(tag and revision, "Tracy requires an exact release tag and full commit hash")
    require(tag[1] == "v0.13.1"
            and revision[1] == "05cceee0df3b8d7c6fa87e9638af311dbabc63cb",
            "Tracy must use the verified v0.13.1 commit")
    require('GIT_TAG        "${LUMINUMBRA_TRACY_REVISION}"' in cmake,
            "FetchContent must use the immutable commit")
    require(not re.search(r"\bGIT_SHALLOW\s+(?:TRUE|ON|YES|1)\b", cmake, re.IGNORECASE),
            "A commit pin must not use shallow clone")
    notice = read("THIRD_PARTY_LICENSES.md")
    for token in (tag[1], revision[1], "Bartosz Taudul", "BSD-3-Clause",
                  "Redistribution and use in source and binary forms",
                  "Neither the name of the <organization>",
                  "THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS"):
        require(token in notice, f"Missing Tracy notice: {token}")
    licence = re.search(r"### Tracy v0\.13\.1\n\n.*?```text\n(.*?)```", notice, re.DOTALL)
    require(licence, "Missing verbatim Tracy licence block")
    require(hashlib.sha256(licence[1].encode("utf-8")).hexdigest()
            == "16f7df4828bd89c880c17dd2f45e834b754b6d5e8c9a9ee886af1be4b89475ca",
            "Tracy licence must match the complete upstream v0.13.1 text")
    documentation = read("docs/render-benchmark.md")
    for token in (tag[1], "BSD-3-Clause",
                  "https://github.com/d-addison/luminumbra/blob/devel/THIRD_PARTY_LICENSES.md#tracy-v0131"):
        require(token in documentation, f"Missing profile dependency documentation: {token}")
    require("../THIRD_PARTY_LICENSES.md" not in documentation,
            "Profile licence link must work from the generated documentation root")


def grouped_stage_entries(pipeline, header, scopes):
    # The frame graph owns most groups. Follow the actual receiver and method
    # inside each executor so an unrelated group elsewhere cannot cover a pass.
    receivers = {member: cls for cls, member in re.findall(
        r"unique_ptr<(\w+Pass)>\s+(m_\w+_pass);", header)}
    timers = re.findall(r"\b(\w+)\s*(?:=\s*0)?\s*,", function_body(header, "enum class GpuTimerPass"))
    labels = re.findall(r'"(\w+)"', function_body(pipeline, "kGpuTimerPassNames[] ="))
    require(timers and timers[-1] == "Count" and len(labels) + 1 == len(timers)
            and len(set(labels)) == len(labels),
            "Every GPU timer needs a distinct capture label")
    timer_by_label = dict(zip(labels, timers[:-1]))
    # Nested cloud timers also open groups. Foliage dispatches instead use
    # independent scopes so they are visible even without a timer callback.
    opened = Counter(re.findall(r"begin_gpu_pass_timer\(GpuTimerPass::(\w+)\);", pipeline))
    closed = Counter(re.findall(r"end_gpu_pass_timer\(GpuTimerPass::(\w+)\);", pipeline))
    require(opened == closed, "Unbalanced GPU timer groups")
    for label, timer in timer_by_label.items():
        require(timer in opened or label in scopes, f"Missing GPU pass group: {label}")
    begin = function_body(pipeline, "void RenderPipeline::begin_gpu_pass_timer(")
    end = function_body(pipeline, "void RenderPipeline::end_gpu_pass_timer(")
    require(begin.lstrip().startswith(
        "PassGl::push_debug_group(kGpuTimerPassNames[static_cast<size_t>(pass)]);")
        and end.lstrip().startswith("PassGl::pop_debug_group();"),
        "GPU timer groups must remain active with timestamp queries disabled")
    stages = re.findall(r'\{"(\w+)",\s*&RenderPipeline::(execute_stage_\w+)\}',
                        function_body(pipeline, "RenderPipeline::stage_executor_table()"))
    executors = set(re.findall(r"void RenderPipeline::(execute_stage_\w+)\(", pipeline))
    require(stages and {executor for _, executor in stages} == executors,
            "Frame graph and stage executor inventory differ")
    grouped = set()
    for label, executor in stages:
        body = function_body(pipeline, f"void RenderPipeline::{executor}(").strip()
        if label in timer_by_label:
            timer = timer_by_label[label]
            opening = f"begin_gpu_pass_timer(GpuTimerPass::{timer});"
            closing = f"end_gpu_pass_timer(GpuTimerPass::{timer});"
            # GBuffer stays open through plant_procgen.
            if timer == "GBuffer":
                body += function_body(pipeline, "void RenderPipeline::finish_gbuffer_stage(")
            start, stop = body.find(opening), body.find(closing)
            require(0 <= start < stop, f"Missing timer group: {executor}")
        else:
            # The nested plant group must close before the GBuffer timer.
            start = 1 if body.startswith("{") else 0
            interval = function_body(body, "{") if start else body
            stop = start + len(interval)
            require(re.match(r'\s*PassGl::ScopedDebugGroup \w+\("' + label + r'"\);', interval),
                    f"Missing named group: {executor}")
        for call in re.finditer(r"\b(m_\w+_pass)->(execute\w*)\(", body):
            require(start <= call.start() < stop, f"Ungrouped {call[0]} in {executor}")
            grouped.add((receivers[call[1]], call[2]))
    return grouped


def check_pass_groups():
    rendering = ROOT / "src/luminumbra_client/rendering"
    pipeline = cpp_without_comments(read(rendering / "RenderPipeline.cpp"))
    header = cpp_without_comments(read(rendering / "RenderPipeline.h"))
    # Include attributed substeps outside the pass classes (far LOD, UI, etc.).
    timing = cpp_without_comments(read(rendering.parent / "app/GpuPassTiming.h"))
    expected = set(re.findall(r'"(\w+)"', function_body(timing, "constexpr auto groups =")))
    # Migrated passes name the same RHI scope directly or via the PassGl alias.
    scope = r'(?:PassGl|Rhi)::ScopedDebug'
    scopes = {label for source in rendering.parent.rglob("*.cpp")
              for label in re.findall(scope + r'Group\s+\w+\("(\w+)"\);',
                                      cpp_without_comments(read(source)))}
    require(expected and expected <= scopes, f"Missing capture groups: {sorted(expected - scopes)}")
    # These labels have more than one owner, so check each use separately.
    for path, signature, label in (
            ("passes/FoliagePass.cpp", "bool FoliagePass::dispatch_scatter(", "foliage"),
            ("ImpostorBake.cpp", "ImpostorBakeResult BakeTreeImpostorAtlas(", "impostor_bake"),
            ("ImpostorBake.cpp", "ImpostorAtlasTextures BakeTreeImpostorAtlasToTextures(", "impostor_bake")):
        body = function_body(cpp_without_comments(read(rendering / path)), signature)
        require(re.match(r'\s*' + scope + r'Group \w+\("' + label + r'"\);', body),
                f"Missing {label} group in {signature}")
    grouped = grouped_stage_entries(pipeline, header, scopes)
    # Pass call sites keep the PassGl names; the scopes and GL dispatch live behind the RHI.
    aliases = cpp_without_comments(read(rendering / "passes/PassGlHelpers.h"))
    require(all(f"using Rhi::{name};" in aliases for name in (
                "push_debug_group", "pop_debug_group", "ScopedDebugGroup", "ScopedDebugMarker")),
            "PassGl must forward the RHI debug group scopes")
    helpers = cpp_without_comments(read(rendering / "rhi/DebugGroups.h"))
    gl_groups = cpp_without_comments(read(rendering / "rhi/gl/DebugGroups.cpp"))
    require("glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0u, -1, label);" in
            function_body(gl_groups, "bool push_debug_group(")
            and "glPopDebugGroup();" in function_body(gl_groups, "void pop_debug_group("),
            "Missing GL debug group dispatch")

    # Standalone calls bypass the graph. Hi-Z opens after input checks.
    entries = set()
    for source in sorted((rendering / "passes").glob("*.cpp")):
        code = cpp_without_comments(read(source))
        for entry in re.finditer(r"\b(\w+Pass)::(execute\w*|Render)\([^;{}]*\)(?: const)?\s*\{", code):
            cls, method = entry.groups()
            entries.add((cls, method))
            body = function_body(code[entry.end() - 1:], "{").strip()
            if method.startswith("execute"):
                zone = f'LUMIN_PROFILE_ZONE_N("GL {cls}.{method}");'
                require(body.startswith(zone), f"Unprofiled pass: {cls}.{method}")
                body = body[len(zone):].lstrip()
            if (cls, method) == ("HizPyramidPass", "execute"):
                require('PassGl::ScopedDebugGroup group("hiz_pyramid");' in body
                        and body.index("ScopedDebugGroup") < body.index("timer->begin()"),
                        "Missing Hi-Z group before GPU work")
            elif (cls, method) not in grouped or cls == "FoliagePass":
                require(re.match(scope + r'(?:Group|Marker) \w+\("[a-z]\w*"\);', body),
                        f"Missing named group: {cls}.{method}")

    # Inline overloads forward to the marked external entry without issuing GL work.
    for source in sorted((rendering / "passes").glob("*Pass.h")):
        code = cpp_without_comments(read(source))
        for entry in re.finditer(r"\b(execute\w*|Render)\([^;{}]*\)(?: const)?\s*\{", code):
            body = function_body(code[entry.end() - 1:], "{").strip()
            if (source.stem, entry[1]) == ("FinalBlitPass", "execute"):
                require(body.startswith('LUMIN_PROFILE_ZONE_N("GL FinalBlitPass.execute");'),
                        "Missing final blit zone")
            elif (source.stem, entry[1]) == ("PostPass", "execute"):
                continue  # The post entry and its bloom draws are checked below.
            else:
                require((source.stem, "execute_external") in entries
                        and re.fullmatch(r"return execute_external\([\w, ]+\);", body),
                        f"Ungrouped inline pass: {source.stem}.{entry[1]}")

    skybox = cpp_without_comments(read(rendering / "passes/SkyboxPass.cpp"))
    require(re.search(r'PassGl::ScopedDebugMarker \w+\("weather_overlay"\);\s*'
                      r'execute_weather_overlay\(', function_body(skybox, "SkyboxPass::execute(")),
            "Missing standalone skybox weather group")
    # The mandatory post draw and its bloom pyramid share one labelled group.
    post = function_body(cpp_without_comments(read(rendering / "passes/PostPass.h")),
                         "bool execute(const RenderContext& ctx,")
    require(("PostPass", "execute") in grouped and "draw_fullscreen(" in post
            and "m_bloom.filter(" in post
            and re.search(r'LUMIN_PROFILE_ZONE_N\("GL PostPass.execute"\);\s*'
                          r'PassGl::ScopedDebugMarker \w+\("post"\);', post),
            "Missing post group")
    require(grouped - {("PostPass", "execute")} <= entries, "Unrecognized pass definition")
    capture = function_body(pipeline, "bool RenderPipeline::capture_ssao_parity(")
    for method, label in (("execute_ssao", "ssao"), ("execute_blur", "ssao_blur")):
        require(re.search(r'PassGl::ScopedDebugMarker \w+\("' + label + r'"\);\s*'
                          r'm_ssao_pass->' + method + r'\(', capture),
                f"Missing standalone SSAO group: {label}")
    for scope in ("ScopedDebugGroup", "ScopedDebugMarker"):
        body = function_body(helpers, "struct " + scope)
        require("push_debug_group(label)" in body and "pop_debug_group();" in body,
                f"Unbalanced {scope}")


def check_zones():
    client = read("src/luminumbra_client/main_client.cpp")
    require('LUMIN_PROFILE_ZONE_N("Client frame")' in client
            and 'LUMIN_PROFILE_FRAME_N("Client")' in client, "Missing scoped client frame and marks")
    require(re.search(r'frame_limiter\.pace\(pacing\.frame_cap, frame_timing\);\s*'
                      r'LUMIN_PROFILE_ZONE_N\("Client frame"\);\s*'
                      r'const auto _frameStart', client),
            "Frame pacing must precede both the scoped profile zone and work timers")
    # Every presentation path, including capture and scenario paths, must keep
    # its wait zone when live settings update the swap interval.
    host = ROOT / "src/luminumbra_client/rendering/rhi/gl/WindowHost.cpp"
    for source in (ROOT / "src/luminumbra_client").rglob("*.cpp"):
        text = source.read_text(encoding="utf-8")
        if source != host:
            require(not re.search(r"\bglfwSwapBuffers\s*\(", text),
                    f"Presentation bypasses WindowHost: {source.relative_to(ROOT)}")
    text = host.read_text(encoding="utf-8")
    require(text.count("glfwSwapBuffers(") == 1 and
            "glfwSwapBuffers(m_window);" in function_body(text, "void WindowHost::swap_buffers(")
            and 'LUMIN_PROFILE_WAIT("Client present wait", swap_buffers());'
            in function_body(text, "bool WindowHost::present("),
            "Missing presentation wait zone")
    jobs = read("src/luminumbra_common/core/JobSystem.cpp")
    for name in ("Worker job execution", "Job queue delay (ms)", "Job queue lock wait",
                 "Job completion lock wait", "Job condition wait", "Worker condition wait"):
        require('"' + name + '"' in jobs, f"Missing worker zone/plot: {name}")
    require(jobs.count("slot.enqueued_at = std::chrono::steady_clock::now();") == 1,
            "Both queue lanes and both dispatch APIs must share one enqueue timestamp site")
    require('LUMIN_PROFILE_THREAD("Job worker")' in jobs, "Unnamed job worker")
    for path, thread, wait in (
            ("src/luminumbra_client/world/WorldgenPreview.cpp", "World preview worker", "Preview condition wait"),
            ("src/luminumbra_client/audio/AudioPropagationSystem.cpp", "Audio propagation worker", "Audio condition wait"),
            ("src/luminumbra_common/persistence/AsyncSavedWorldCatalog.cpp", "Saved world catalog worker", "Saved world catalog condition wait")):
        source = read(path)
        require(f'LUMIN_PROFILE_THREAD("{thread}")' in source, f"Unnamed {thread}")
        require(f'LUMIN_PROFILE_WAIT("{wait}"' in source, f"Missing wait zone: {wait}")
    tcp = read("src/luminumbra_server/modes/RuntimeTcpSlot.cpp")
    admission = function_body(tcp, "RuntimeTcpHost::Poll(")
    require(admission.lstrip().startswith('LUMIN_PROFILE_ZONE_N("TCP admission poll");'),
            "TCP admission must profile the whole poll including Hello processing")
    greeting = function_body(tcp, "RuntimeTcpHost::Greet(")
    require("m_listener.AcceptOne(" in admission and "Greet(pending" in admission and
            "TryReceiveFrame(" in greeting,
            "TCP admission zone must cover nonblocking accept and receive")
    require(not re.search(r"\b(?:std::async|AcceptOneBlocking|LUMIN_PROFILE_THREAD|"
                          r"SetThreadName(?:WithHint)?)\s*\(", tcp),
            "TCP admission must remain on the polling thread without blocking accepts")
    # Enumerate sibling shaders so additions cannot silently skip profiling.
    for source in (ROOT / "src").rglob("*.cpp"):
        text = source.read_text(encoding="utf-8")
        for operation, name in (("CompileShader", "compile"), ("LinkProgram", "link")):
            for call in re.finditer(r"\bgl" + operation + r"\(", text):
                require(re.search(r'LUMIN_PROFILE_ZONE_N\("Shader ' + name
                                  + r'"\);\s*$', text[:call.start()]),
                        f"Unprofiled shader {name}: {source.relative_to(ROOT)}")
    saves = read("src/luminumbra_common/persistence/WorldSaveService.cpp")
    for name in ("File save write", "File save replace"):
        require(saves.count('LUMIN_PROFILE_ZONE_N("' + name + '")') == 2,
                f"Windows and POSIX must both expose {name}")
    for name in ("File save read", "File world load"):
        require(f'LUMIN_PROFILE_ZONE_N("{name}")' in saves, f"Missing {name} zone")
    preset = read("src/luminumbra_common/world/TerrainPresetLoader.cpp")
    require('LUMIN_PROFILE_ZONE_N("File preset load")' in preset
            and 'LUMIN_PROFILE_ZONE_N("File preset override load")' in preset,
            "Missing preset load sibling zones")
    head = ("LoadTerrainPreset(const std::filesystem::path& preset_path,\n" + " " * 42
            + "const std::filesystem::path& data_root,\n" + " " * 42)
    loader = function_body(preset, head + "const WorldgenContentRoots& roots,")
    default_roots = function_body(preset, head + "const std::stop_token& stop)")
    require("return LoadTerrainPreset(preset_path, data_root, WorldgenContentRoots{}, stop);" in default_roots
            and "LUMIN_PROFILE_" not in default_roots,
            "Default-root loads must delegate without duplicating the file-load zone")
    require(loader.lstrip().startswith('LUMIN_PROFILE_ZONE_N("File preset load");'),
            "Explicit runtime-root loads must share the file-load zone")
    wrapper = function_body(preset, "LoadTerrainPreset(const std::filesystem::path& preset_path)")
    require("return LoadTerrainPreset(preset_path," in wrapper
            and "LUMIN_PROFILE_" not in wrapper,
            "Inferred-root loads must delegate without duplicating the file-load zone")


if __name__ == "__main__":
    check_configuration()
    check_pix_markers()
    check_disabled()
    check_enabled_compile()
    check_disabled_gate()
    check_sampling_zones()
    check_zones()
    check_pass_groups()
    check_dependency()
    print("Profiler source contracts passed")
