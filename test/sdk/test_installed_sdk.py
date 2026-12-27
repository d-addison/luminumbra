"""Relocated SDK contracts, independent consumers and standalone runtime hosts."""

import ast
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from hang_guard import CMAKE_CONFIGURE_GUARD_SECONDS, HANG_GUARD_SECONDS


ROOT = Path(__file__).resolve().parents[2]
STARTUP_PARSERS = (
    "src/luminumbra_server/main_server.cpp",
    "src/luminumbra_client/main_client.cpp",
    "src/luminumbra_client/core/RuntimeScenarioConfig.cpp",
    "src/luminumbra_client/app/ProfileFlight.h",
    "src/luminumbra_client/app/RenderMeasurement.h",
    "src/luminumbra_client/rendering/DiagnosticCapture.cpp",
    "src/luminumbra_client/app/HearthCapture.cpp",
    "src/luminumbra_client/app/BodyShot.cpp",
)
PUBLIC_HEADERS = {
    "include/luminumbra/abi/luminumbra_abi.h": "include/luminumbra/abi/luminumbra_abi.h",
    "include/luminumbra/abi/body_feature.h": "include/luminumbra/abi/body_feature.h",
    "include/luminumbra/body/Feature.h": "include/luminumbra/body/Feature.h",
    "include/luminumbra/modules/AuthorityContributor.h": "src/luminumbra_common/core/AuthorityContributor.h",
    "include/luminumbra/modules/ConfigRegistry.h": "src/luminumbra_common/core/ConfigRegistry.h",
    "include/luminumbra/rendering/LightAndEffectSubmissionQueue.h":
        "include/luminumbra/rendering/LightAndEffectSubmissionQueue.h",
    "include/luminumbra/modules/ModuleRegistry.h": "src/luminumbra_common/core/ModuleRegistry.h",
    "include/luminumbra/modules/PhaseScheduler.h": "src/luminumbra_common/core/PhaseScheduler.h",
}
CORE = "src/luminumbra_common/core/"
ARCHIVES = {
    "luminumbra_runtime": ("AuthorityContributor", "ConfigRegistry", "LifecycleGraph",
                            "ModuleRegistry", "PhaseScheduler"),
    "luminumbra_simulation_clock": ("SimulationClock",),
    "luminumbra_commands": ("CommandRegistry",),
    "luminumbra_fields": ("FieldService",),
}
ARCHIVE_HEADERS = {
    "luminumbra_runtime": ("Behavior",),
    "luminumbra_simulation_clock": ("SimulationClock", "OrderedEventBus"),
    "luminumbra_commands": ("CommandRegistry",),
    "luminumbra_fields": ("FieldService",),
}
SURFACE_ARCHIVES = ("luminumbra_runtime", "luminumbra_simulation_clock")
PACKAGE_FILES = {
    "lib/cmake/Luminumbra/LuminumbraTargets.cmake",
    "lib/cmake/Luminumbra/LuminumbraConfig.cmake",
    "lib/cmake/Luminumbra/LuminumbraConfigVersion.cmake",
}


def runtime_headers(archives):
    return {f"include/luminumbra/core/{name}.h": CORE + name + ".h"
            for target in archives for name in ARCHIVE_HEADERS[target]}


def runtime_inputs(archives):
    if not archives:
        return ()
    return (*runtime_headers(archives).values(), CORE + "LifecycleGraph.h",
            CORE + "CanonicalStateHash.h", CORE + "IntegerPrimitives.h",
            *(CORE + name + ".cpp" for target in archives for name in ARCHIVES[target]))


RUNTIME_HEADERS = runtime_headers(ARCHIVES)
RUNTIME_INPUTS = runtime_inputs(ARCHIVES)


def run(*args, cwd, timeout=HANG_GUARD_SECONDS, expected_code=0):
    result = subprocess.run(args, cwd=cwd, capture_output=True, text=True, encoding="utf-8", timeout=timeout)
    if result.returncode != expected_code:
        # Report the tool's own diagnosis; CalledProcessError alone hides stderr.
        raise AssertionError(f"{args!r} exited {result.returncode}:\n"
                             f"{(result.stderr or result.stdout).strip()[-2000:]}")
    return result


def portable_dir(root, name):
    """Windows drops a trailing space or dot from a directory name, so refuse one."""
    if not name or name != name.rstrip(" ."):
        raise ValueError(f"directory name {name!r} is not portable to Windows")
    return root / name


def copy_fixture_source(root, *, version_probe=True, archives=()):
    """Copy the fixed recipe, version inputs and headers without scanning the tree."""
    source = root / "producer source"
    extra = ("CMakeLists.txt", CORE + "EngineVersion.h.in", *STARTUP_PARSERS) if version_probe else ()
    for relative in ("VERSION", "cmake/engine_version.cmake", "tools/sdk/CMakeLists.txt",
                     "tools/sdk/LuminumbraConfig.cmake.in", *PUBLIC_HEADERS.values(),
                     *extra, *runtime_inputs(archives)):
        target = source / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / relative, target)
    return source


def install_relocated(root, *, archives=()):
    """Use a source tree containing only the package recipe and its fixed inputs."""
    source = copy_fixture_source(root, version_probe=False, archives=archives)
    build = root / "producer build"
    if archives:
        omitted = [target.removeprefix("luminumbra_").upper()
                   for target in ARCHIVES if target not in archives]
        options = ("-G", "Ninja", *(f"-DLUMINUMBRA_SDK_{name}=OFF" for name in omitted))
    else:
        options = ("-DLUMINUMBRA_SDK_RUNTIME=OFF",)
    run("cmake", "-S", str(source / "tools/sdk"), "-B", str(build), *options, cwd=root,
        timeout=CMAKE_CONFIGURE_GUARD_SECONDS)
    for target in archives:
        run("cmake", "--build", str(build), "--target", target, "--parallel", "1", cwd=root)
    relocated = relocate_sdk(root, build)
    shutil.rmtree(source)
    shutil.rmtree(build)
    return relocated


def relocate_sdk(root, build, config=""):
    original = root / "original prefix"
    relocated = root / "relocated prefix"
    options = ("--config", config) if config else ()
    run("cmake", "--install", str(build), *options, "--prefix", str(original),
        "--component", "SDK", cwd=root)
    original.rename(relocated)
    for package_file in (relocated / "lib/cmake/Luminumbra").glob("*.cmake"):
        text = package_file.read_text(encoding="utf-8")
        if any(path in text for directory in (ROOT, root, build)
               for path in (directory.as_posix(), str(directory))):
            raise AssertionError(f"non-relocatable SDK file: {package_file.name}")
    return relocated


def probe(root, prefix, name, package_request, assertions=""):
    source = root / name
    source.mkdir()
    (source / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.20)\nproject(InstalledSdkProbe LANGUAGES NONE)\n"
        "set(CMAKE_FIND_USE_PACKAGE_REGISTRY FALSE)\n"
        "set(CMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY FALSE)\n"
        f"find_package(Luminumbra {package_request})\n{assertions}\n", encoding="utf-8")
    return subprocess.run(
        ["cmake", "-S", str(source), "-B", str(root / (name + " build")),
         f"-DCMAKE_PREFIX_PATH={prefix.as_posix()}"], cwd=root, capture_output=True, text=True,
        timeout=300, encoding="utf-8")


class InstalledSdkPackage(unittest.TestCase):
    def test_ctest_timeouts_cover_internal_subprocess_allowances(self):
        # Scope this check to the SDK contract and all sixteen of its entries.
        tree = ast.parse(Path(__file__).read_text(encoding="utf-8"))
        allowances = []
        for node in ast.walk(tree):
            if isinstance(node, ast.FunctionDef) and node.name == "run":
                defaults = dict(zip((arg.arg for arg in node.args.args[-len(node.args.defaults):]),
                                    node.args.defaults))
                defaults.update(zip((arg.arg for arg in node.args.kwonlyargs), node.args.kw_defaults))
                if isinstance(defaults["timeout"], ast.Name):
                    self.assertEqual(defaults["timeout"].id, "HANG_GUARD_SECONDS")
                    allowances.append(HANG_GUARD_SECONDS)
                else:
                    allowances.append(ast.literal_eval(defaults["timeout"]))
            elif isinstance(node, ast.Call):
                for keyword in node.keywords:
                    if keyword.arg == "timeout":
                        if isinstance(keyword.value, ast.Name):
                            self.assertIn(keyword.value.id, ("timeout", "CMAKE_CONFIGURE_GUARD_SECONDS"),
                                          "unknown timeout allowance")
                            if keyword.value.id == "CMAKE_CONFIGURE_GUARD_SECONDS":
                                allowances.append(CMAKE_CONFIGURE_GUARD_SECONDS)
                        else:
                            allowances.append(ast.literal_eval(keyword.value))
        self.assertTrue(allowances)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        for partition in range(16):
            name = "InstalledSdkPackageContract" + (str(partition + 1) if partition else "")
            timeout = re.search(r"set_tests_properties\(" + name + r"\s+PROPERTIES TIMEOUT (\d+)\)", cmake)
            self.assertIsNotNone(timeout, name)
            self.assertGreaterEqual(int(timeout.group(1)), max(allowances), name)

    def test_relocated_configure_and_install_use_shared_guards(self):
        def tool(args, **kwargs):
            if "--install" in args:
                Path(args[args.index("--prefix") + 1]).mkdir()
            else:
                Path(args[args.index("-B") + 1]).mkdir()
            return subprocess.CompletedProcess(args, 0)

        with tempfile.TemporaryDirectory() as temporary, \
                mock.patch.object(subprocess, "run", side_effect=tool) as child:
            root = Path(temporary)
            self.assertEqual(install_relocated(root), root / "relocated prefix")
        self.assertEqual([call.kwargs["timeout"] for call in child.call_args_list], [120, 60])

    def test_isolated_relocated_install_and_components(self):
        with tempfile.TemporaryDirectory(prefix="installed-sdk-") as temporary:
            root = Path(temporary)
            prefix = install_relocated(root)
            files = {path.relative_to(prefix).as_posix() for path in prefix.rglob("*")
                     if path.is_file()}
            self.assertEqual(files, set(PUBLIC_HEADERS) | PACKAGE_FILES)
            for installed, source in PUBLIC_HEADERS.items():
                self.assertEqual((prefix / installed).read_bytes(), (ROOT / source).read_bytes())
            for relative in PACKAGE_FILES:
                text = (prefix / relative).read_text(encoding="utf-8")
                for private in (str(ROOT), ROOT.as_posix(), str(root), root.as_posix()):
                    self.assertNotIn(private, text)
                self.assertNotIn("find_dependency(", text)

            version = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
            numeric = re.fullmatch(r"([0-9]+\.[0-9]+\.[0-9]+)(?:[-+].*)?", version)[1]
            result = probe(root, prefix, "valid",
                           f"{numeric} EXACT CONFIG REQUIRED COMPONENTS ABI ModuleContracts", r'''
get_target_property(abi_imported Luminumbra::ABI IMPORTED)
get_target_property(modules_imported Luminumbra::ModuleContracts IMPORTED)
get_target_property(abi_type Luminumbra::ABI TYPE)
get_target_property(modules_type Luminumbra::ModuleContracts TYPE)
get_target_property(includes Luminumbra::ABI INTERFACE_INCLUDE_DIRECTORIES)
get_target_property(abi_links Luminumbra::ABI INTERFACE_LINK_LIBRARIES)
get_target_property(abi_features Luminumbra::ABI INTERFACE_COMPILE_FEATURES)
get_target_property(links Luminumbra::ModuleContracts INTERFACE_LINK_LIBRARIES)
get_target_property(features Luminumbra::ModuleContracts INTERFACE_COMPILE_FEATURES)
if(NOT abi_imported OR NOT modules_imported OR NOT abi_type STREQUAL "INTERFACE_LIBRARY"
        OR NOT modules_type STREQUAL "INTERFACE_LIBRARY")
    message(FATAL_ERROR "Expected imported header contract targets")
endif()
if(NOT includes STREQUAL "${CMAKE_PREFIX_PATH}/include" OR abi_links OR abi_features
        OR NOT links STREQUAL "Luminumbra::ABI" OR NOT features STREQUAL "cxx_std_20")
    message(FATAL_ERROR "Unexpected public dependency graph")
endif()
''')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = probe(root, prefix, "headers only", "CONFIG REQUIRED COMPONENTS Runtime")
            self.assertNotEqual(result.returncode, 0)
            result = probe(root, prefix, "session", "CONFIG REQUIRED COMPONENTS SessionHost")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Luminumbra_FOUND", result.stdout + result.stderr)
            result = probe(root, prefix, "unknown", "CONFIG REQUIRED COMPONENTS Renderer")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Luminumbra_FOUND", result.stdout + result.stderr)
            incompatible = f"{int(numeric.split('.')[0]) + 1}.0.0"
            result = probe(root, prefix, "wrong version", f"{incompatible} CONFIG REQUIRED")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("version", (result.stdout + result.stderr).lower())
            result = probe(root, prefix, "optional", "CONFIG REQUIRED OPTIONAL_COMPONENTS Renderer",
                           'if(Luminumbra_Renderer_FOUND)\nmessage(FATAL_ERROR "Unknown component found")\nendif()')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_late_build_only_game_link_refused(self):
        with tempfile.TemporaryDirectory(prefix="sdk-late-link-") as temporary:
            root = Path(temporary)
            source = copy_fixture_source(root, version_probe=False)
            recipe = source / "tools/sdk/CMakeLists.txt"
            with recipe.open("a", encoding="utf-8") as output:
                output.write("\nadd_library(game INTERFACE)\n"
                             "target_link_libraries(luminumbra_module_contracts INTERFACE $<BUILD_INTERFACE:game>)\n")
            result = subprocess.run(
                ["cmake", "-S", str(recipe.parent), "-B", str(root / "build"),
                 "-DLUMINUMBRA_SDK_RUNTIME=OFF"], cwd=root, capture_output=True, text=True,
                timeout=CMAKE_CONFIGURE_GUARD_SECONDS, encoding="utf-8")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("External SDK dependency on luminumbra_module_contracts", result.stderr)

    def test_registration_and_standalone_version(self):
        main_cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        sdk_cmake = (ROOT / "tools/sdk/CMakeLists.txt").read_text(encoding="utf-8")
        for cmake in (main_cmake, sdk_cmake):
            self.assertIn('project(Luminumbra VERSION "${LUMINUMBRA_VERSION_NUMERIC}" LANGUAGES ', cmake)
            self.assertIn("engine_version.cmake", cmake)
            self.assertLess(cmake.index("luminumbra_read_version()"), cmake.index("project("))
        self.assertLess(main_cmake.index("add_subdirectory(tools/sdk)"),
                        main_cmake.index("include(cmake/dependencies.cmake)"))
        test_cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("add_test(NAME InstalledSdkPackageContract", test_cmake)
        expected = [case.id() for case in contract_cases()]
        selected = [case.id() for partition in range(16) for case in contract_suite(partition)]
        self.assertCountEqual(selected, expected)
        self.assertEqual(len(selected), len(set(selected)))
        for partition in (-1, 16):
            with self.assertRaises(ValueError):
                contract_suite(partition)
        for partition in range(16):
            name = "InstalledSdkPackageContract" + (str(partition + 1) if partition else "")
            self.assertIn(f"add_test(NAME {name} COMMAND", test_cmake)
            self.assertIn(f'"${{CMAKE_SOURCE_DIR}}/test/sdk/test_installed_sdk.py" --contract-partition {partition})', test_cmake)

        for target, source, capability in (("abi", "abi.c", "ABI"),
                                            ("modules", "main.cpp", "ModuleContracts")):
            self.assertIn(f"add_library(installed_sdk_{target}_compile OBJECT EXCLUDE_FROM_ALL "
                          f"sdk/installed_consumer/{source})", test_cmake)
            self.assertIn(f"target_link_libraries(installed_sdk_{target}_compile PRIVATE "
                          f"Luminumbra::{capability})", test_cmake)
        self.assertRegex(test_cmake, r'if\(CMAKE_SYSTEM_NAME STREQUAL "Linux"\)\s+'
                                    r'add_test\(NAME InstalledSdkConsumer')
        self.assertIn("add_test(NAME InstalledSdkSession COMMAND", test_cmake)
        self.assertIn('"${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --session', test_cmake)
        self.assertIn('"test/sdk/test_installed_sdk.py",',
                      (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8"))


class EngineVersionContract(unittest.TestCase):
    def test_runtime_discovery_uses_native_executable_before_argv_fallback(self):
        helper = (ROOT / "src/luminumbra_common/core/FilesystemPath.cpp").read_text(encoding="utf-8")
        self.assertIn('readlink("/proc/self/exe"', helper)
        self.assertIn("GetModuleFileNameW(", helper)
        for relative in ("src/luminumbra_client/app/RuntimeRoot.cpp",
                         "src/luminumbra_server/main_server.cpp"):
            text = (ROOT / relative).read_text(encoding="utf-8")
            self.assertIn("Filesystem::ExecutablePath(argv0)", text)
        # Compile the actual acquisition body against constexpr OS responses.
        # Path construction is represented by an owning character buffer because
        # std::filesystem::path itself is not constexpr. No native program runs.
        function = re.search(r'std::filesystem::path ExecutablePath\([^\n]+\) \{[\s\S]*?\n\}', helper)[0]
        function = function.replace('std::filesystem::path', 'Path')
        function = function.replace('Path ExecutablePath', 'constexpr Path ExecutablePath')
        platform = re.search(r'#if[^\n]+\n([\s\S]*?)#elif[^\n]+\n([\s\S]*?)#endif', function)
        self.assertIsNotNone(platform)
        declarations = r'''
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
struct Path {
    // Fixtures contain at most 64 characters, including the terminator.
    std::array<wchar_t, 64> characters{};
    constexpr Path() = default;
    constexpr explicit Path(const char* text) {
        for (std::size_t i = 0; text[i] != '\0'; ++i)
            characters.at(i) = static_cast<unsigned char>(text[i]);
    }
    template<class Character>
    constexpr explicit Path(const std::basic_string<Character>& text) {
        for (std::size_t i = 0; i < text.size(); ++i)
            characters.at(i) = static_cast<wchar_t>(text[i]);
    }
};
'''
        checks = []
        for branch, native_path in ((0, 'C:/package/bin/app.exe'), (1, '/package/bin/app'), (2, '')):
            selected = (function[:platform.start()] + (platform[branch + 1] if branch < 2 else '')
                        + function[platform.end():])
            lengths = (len(native_path), 0, -1, 32768) if branch < 2 else (-1,)
            for case, length in enumerate(lengths):
                if branch == 0:
                    response = f'''
using DWORD = unsigned int;
constexpr DWORD GetModuleFileNameW(const void*, wchar_t* buffer, DWORD) {{
    constexpr std::wstring_view path = L"{native_path}";
    for (std::size_t i = 0; i < path.size(); ++i) buffer[i] = path[i];
    return {max(0, length)};
}}
'''
                elif branch == 1:
                    response = f'''
constexpr int readlink(const char* name, char* buffer, std::size_t) {{
    if (std::string_view(name) != "/proc/self/exe") return -1;
    constexpr std::string_view path = "{native_path}";
    for (std::size_t i = 0; i < path.size(); ++i) buffer[i] = path[i];
    return {length};
}}
'''
                else:
                    response = ''
                expected = native_path if length == len(native_path) else 'fallback/bin/app'
                empty_expected = native_path if length == len(native_path) else ''
                checks.append(f'namespace check{branch}_{case} {{\n{response}\n{selected}\n'
                              f'static_assert(ExecutablePath("fallback/bin/app").characters == Path("{expected}").characters);\n'
                              f'static_assert(ExecutablePath(nullptr).characters == Path("{empty_expected}").characters);\n'
                              f'static_assert(ExecutablePath("").characters == Path("{empty_expected}").characters);\n}}\n')
        with tempfile.TemporaryDirectory(prefix="executable-path-") as temporary:
            root = Path(temporary)
            probe = root / "native-path.cpp"
            probe.write_text(declarations + '\n'.join(checks), encoding="utf-8")
            command = (("cl", "/nologo", "/std:c++20", "/Zs", str(probe))
                       if sys.platform == "win32" and shutil.which("cl")
                       else ("c++", "-std=c++20", "-fsyntax-only", str(probe)))
            run(*command, cwd=root)

    def test_value_options_cover_parsers_and_follow_new_options(self):
        # Independent inventory: each server branch that calls next_value, every
        # client helper consumer, and the custom parsers' own value tables.
        server = (ROOT / STARTUP_PARSERS[0]).read_text(encoding="utf-8")
        branches = re.split(r'std::strcmp\(arg, "(--[^"]+)"\) == 0', server)
        expected = {name for name, body in zip(branches[1::2], branches[2::2])
                    if "next_value(i)" in body}
        forwarded = 0
        for path in (ROOT / "src/luminumbra_client").rglob("*"):
            if path.suffix not in (".h", ".cpp"):
                continue
            text = path.read_text(encoding="utf-8")
            expected.update(re.findall(
                r'GetCommandLine(?:Int|UInt64)?Option\(\s*argc,\s*argv,\s*"(--[^"]+)"', text))
            for variable in re.findall(
                    r'GetCommandLine(?:Int|UInt64)?Option\(\s*argc,\s*argv,\s*([A-Za-z_][A-Za-z0-9_]*)\s*,', text):
                if variable == "flag":
                    self.assertEqual(path, ROOT / STARTUP_PARSERS[2])
                    forwarded += 1
                    continue
                table = re.search(r'for \(const auto\* ' + re.escape(variable) +
                                  r' : \{([^}]+)\}', text)
                self.assertIsNotNone(table, f"unknown value-option source: {path.name}: {variable}")
                expected.update(re.findall(r'"(--[^"]+)"', table[1]))
        # The integer and floating-point helpers forward their argument; every other consumer must
        # expose its literal or table so an unknown source cannot silently drift.
        self.assertEqual(forwarded, 4)
        custom = (ROOT / STARTUP_PARSERS[2]).read_text(encoding="utf-8")
        for expression in (r'for \(const (?:char\*|auto) flag : \{([^}]+)\}',
                           r'constexpr std::array<std::string_view, \d+> flags = \{([^}]+)\}'):
            for table in re.findall(expression, custom):
                expected.update(re.findall(r'"(--[^"]+)"', table))
        for relative in STARTUP_PARSERS[1:]:
            text = (ROOT / relative).read_text(encoding="utf-8")
            expected.update(re.findall(r'constexpr std::string_view flag = "(--[^"]+)"', text))
            expected.update(re.findall(
                r'if \(argument == "(--[^"]+)"\) \{\s*if \(\+\+index', text))
        with tempfile.TemporaryDirectory(prefix="version-option-inventory-") as temporary:
            root = Path(temporary)
            source = copy_fixture_source(root)
            build = root / "build"
            self.configure_version(source, build, without_git=True)
            header_path = build / "generated/luminumbra_common/core/EngineVersion.h"
            generated = set(re.findall(r'std::string_view\("(--[^"]+)"\)',
                                       header_path.read_text(encoding="utf-8")))
            self.assertEqual(expected, generated)
            # Adding real parser consumers must regenerate the set without a second edit.
            server_path = source / STARTUP_PARSERS[0]
            server_path.write_text(server_path.read_text(encoding="utf-8").replace(
                'if (std::strcmp(arg, "--wind-bench") == 0) {',
                'if (std::strcmp(arg, "--new-server-value") == 0) {\n'
                '            options.seed = next_value(i);\n'
                '        } else if (std::strcmp(arg, "--wind-bench") == 0) {'), encoding="utf-8")
            client_path = source / STARTUP_PARSERS[1]
            client_path.write_text(client_path.read_text(encoding="utf-8").replace(
                'int main(int argc, char* argv[]) {',
                'int main(int argc, char* argv[]) {\n'
                '    GetCommandLineOption(argc, argv, "--New-client_value", "");'), encoding="utf-8")
            custom_path = source / STARTUP_PARSERS[2]
            custom_path.write_text(custom_path.read_text(encoding="utf-8").replace(
                'for (const auto* parity : {',
                'for (const auto* parity : {"--new-table-value", '), encoding="utf-8")
            # Reconfigure the same build: the existing generated header must change.
            self.configure_version(source, build, without_git=True)
            regenerated = set(re.findall(r'std::string_view\("(--[^"]+)"\)',
                                         header_path.read_text(encoding="utf-8")))
            self.assertIn("--new-server-value", regenerated)
            self.assertIn("--New-client_value", regenerated)
            self.assertEqual(regenerated, generated | {
                "--new-server-value", "--New-client_value", "--new-table-value"})

    def test_version_scan_respects_parser_values(self):
        with tempfile.TemporaryDirectory(prefix="version-arguments-") as temporary:
            root = Path(temporary)
            source = copy_fixture_source(root)
            build = root / "build"
            self.configure_version(source, build, without_git=True)
            header = (build / "generated/luminumbra_common/core/EngineVersion.h").read_text(encoding="utf-8")
            # Evaluate the production loop during compilation. Printing is the only
            # removed side effect; no executable or runtime resource is needed.
            header = header.replace("inline bool", "constexpr bool")
            header = re.sub(r"std::printf\([\s\S]*?;", "static_cast<void>(authority_rules_revision);", header)
            cases = ((["--seed", "--version"], False), (["--version"], True),
                     (["--headless", "--version"], True),
                     (["--seed", "--version-json"], False),
                     (["--seed"], False), ([], False),
                     (["--seed", "--version", "--version-json"], True),
                     (["--seed=anything", "--version"], True),
                     (["--version", "--seed"], True),
                     (["--seed", "--seed", "--version"], True),
                     (["--runtime-root", "--version"], False),
                     (["--capture-probe", "--version-json"], False),
                     (["--temporal-roi", "--version"], False),
                     (["--seed", "", "--version"], True),
                     (["--unknown", "--version"], True),
                     (["--seed=--version"], False),
                     (["--version-json", "--seed", "--version"], True))
            generated = re.findall(r'std::string_view\("(--[^"]+)"\)', header)
            cases += tuple(([option, version], False) for option in generated
                           for version in ("--version", "--version-json"))
            cases += tuple(([option], False) for option in generated)
            checks = []
            for index, (arguments, expected) in enumerate(cases):
                declarations = 'char program[] = "app";\n'
                declarations += "\n".join(f'char arg{item}[] = "{value}";'
                                           for item, value in enumerate(arguments))
                pointers = ", ".join(["program", *(f"arg{item}" for item in range(len(arguments)))])
                checks.append(f'constexpr bool check{index}() {{ {declarations}\n'
                              f'char* argv[] = {{{pointers}}};\n'
                              f'return luminumbra::core::PrintEngineVersionIfRequested({len(arguments) + 1}, argv, 0); }}\n'
                              f'static_assert(check{index}() == {str(expected).lower()}, "case {index}");\n')
            probe = root / "scan.cpp"
            probe.write_text(header + "\n" + "\n".join(checks), encoding="utf-8")
            if sys.platform == "win32" and shutil.which("cl"):
                command = ("cl", "/nologo", "/std:c++20", "/Zs", str(probe))
            else:
                compiler = shutil.which("c++") or shutil.which("g++") or "c++"
                command = (compiler, "-std=c++20", "-fsyntax-only", str(probe))
            run(*command, cwd=root)

    def configure_version(self, source, build, *, without_git=False):
        (source / "CMakeLists.txt").write_text(
            'cmake_minimum_required(VERSION 3.20)\n'
            'include(cmake/engine_version.cmake)\n'
            'luminumbra_read_version()\n'
            'project(VersionProbe VERSION "${LUMINUMBRA_VERSION_NUMERIC}" LANGUAGES NONE)\n'
            'luminumbra_configure_engine_version()\n', encoding="utf-8")
        options = ("-DCMAKE_DISABLE_FIND_PACKAGE_Git=TRUE",) if without_git else ()
        run("cmake", "-S", str(source), "-B", str(build), *options, cwd=source.parent,
            timeout=CMAKE_CONFIGURE_GUARD_SECONDS)
        header = build / "generated/luminumbra_common/core/EngineVersion.h"
        return dict(re.findall(r'kEngine(\w+)\s*=\s*"([^"\n]*)";',
                               header.read_text(encoding="utf-8")))

    def malformed_semver_rejected_before_dependency_configuration(self, batch):
        invalid_versions = ("", "0", "1.2", "1.2.3.4", "v1.2.3", "01.2.3", "1.02.3",
                            "1.2.03", "1.2.3-01", "1.2.3-rc.01", "1.2.3-", "1.2.3+",
                            "1.2.3-rc..1", "1.2.3+build..1", "1.2.3_rc", "1.2.3;other",
                            "1.2.3\n2.3.4", "1.2.3\n\n", " 1.2.3", "1.2.3 ",
                            '1.2.3-rc"', "1.2.3-rc\\", "\0", "\0" + "1.2.3",
                            "1.2.3\0", "1.2.3\0other", "1.2.3\n\0other")
        with tempfile.TemporaryDirectory(prefix="engine-version-invalid-") as temporary:
            root = Path(temporary)
            source = copy_fixture_source(root)
            for index, version in enumerate(invalid_versions):
                if index % 16 != batch:
                    continue
                (source / "VERSION").write_text(version, encoding="utf-8")
                for entry in (".", "tools/sdk"):
                    with self.subTest(version=version, entry=entry):
                        build = portable_dir(root, f"build {index} {Path(entry).name or 'root'}")
                        result = subprocess.run(
                            ["cmake", "-S", str(source / entry), "-B", str(build)],
                            cwd=root, capture_output=True, text=True, encoding="utf-8", timeout=300)
                        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertIn("VERSION must contain", result.stderr)
                        self.assertFalse((build / "generated").exists())

    def test_missing_version_is_a_configure_error(self):
        with tempfile.TemporaryDirectory(prefix="engine-version-missing-") as temporary:
            root = Path(temporary)
            source = copy_fixture_source(root)
            (source / "VERSION").unlink()
            # Probe the shared reader without invoking compiler detection after a read error.
            (source / "CMakeLists.txt").write_text(
                'cmake_minimum_required(VERSION 3.20)\n'
                'include(cmake/engine_version.cmake)\n'
                'luminumbra_read_version()\n'
                'project(MissingVersion LANGUAGES NONE)\n', encoding="utf-8")
            for index, entry in enumerate((".", "tools/sdk")):
                with self.subTest(entry=entry):
                    result = subprocess.run(
                        ["cmake", "-S", str(source / entry), "-B", str(root / f"build {index}")],
                        cwd=root, capture_output=True, text=True, encoding="utf-8", timeout=300)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("VERSION", result.stderr)
                    self.assertIn("file failed to open for reading", result.stderr)

    def test_untagged_and_no_git_version_strings(self):
        cases = ((b"1.2.3", "1.2.3", "dev", "1.2.3-dev+unknown"),
                 (b"1.2.3\n", "1.2.3", "dev", "1.2.3-dev+unknown"),
                 (b"1.2.3\r", "1.2.3", "dev", "1.2.3-dev+unknown"),
                 (b"1.2.3-rc.2\r\n", "1.2.3-rc.2", "rc.2", "1.2.3-rc.2+unknown"),
                 (b"0.0.0-0+build.001\n", "0.0.0-0+build.001", "0", "0.0.0-0+unknown"),
                 (b"1.2.3+build.001\n", "1.2.3+build.001", "dev", "1.2.3-dev+unknown"),
                 (b"1.2.3-01a.x-y\n", "1.2.3-01a.x-y", "01a.x-y", "1.2.3-01a.x-y+unknown"))
        with tempfile.TemporaryDirectory(prefix="engine-version-no-git-") as temporary:
            root = Path(temporary)
            source = copy_fixture_source(root)
            for index, (content, version, prerelease, display) in enumerate(cases):
                with self.subTest(content=content):
                    (source / "VERSION").write_bytes(content)
                    values = self.configure_version(source, root / f"build {index}", without_git=True)
                    self.assertEqual(values, {"Version": version, "VersionNumeric": version.split("-")[0].split("+")[0],
                                              "VersionPrerelease": prerelease, "GitSha": "unknown",
                                              "VersionString": display})
            # Finding Git without a repository must have the same fallback as disabling Git.
            values = self.configure_version(source, root / "not a repository")
            self.assertEqual(values["GitSha"], "unknown")
            self.assertEqual(values["VersionString"], cases[-1][-1])

    def test_tagged_rc_tagged_and_untagged_git_version_strings(self):
        with tempfile.TemporaryDirectory(prefix="engine-version-git-") as temporary:
            root = Path(temporary)
            source = root / "producer source"
            # Tag resolution needs a real commit, not this checkout's history:
            # commit the copied fixture inputs into a private repository. CI
            # checkouts are shallow and may borrow objects themselves, so
            # neither cloning nor borrowing from them is portable or cheap.
            copy_fixture_source(root)
            run("git", "init", "-q", str(source), cwd=root)
            run("git", "add", "-A", cwd=source)
            run("git", "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                "-c", "commit.gpgSign=false", "-c", "core.hooksPath=", "commit", "-q",
                "--no-verify", "-m", "Version fixture", cwd=source)
            sha = run("git", "rev-parse", "HEAD", cwd=source).stdout.strip()[:12]
            run("git", "-c", "tag.gpgSign=false", "tag", "v9.9.9", cwd=source)
            cases = (("1.2.3", False, "dev", f"1.2.3-dev+{sha}"),
                     ("1.2.3", True, "", "1.2.3"),
                     ("1.2.3-rc.2", False, "rc.2", f"1.2.3-rc.2+{sha}"),
                     ("1.2.3-rc.2", True, "rc.2", "1.2.3-rc.2"),
                     ("1.2.3-rc.2+build.001", True, "rc.2", "1.2.3-rc.2+build.001"))
            for index, (version, tagged, prerelease, display) in enumerate(cases):
                with self.subTest(version=version, tagged=tagged):
                    (source / "VERSION").write_text(version + "\n", encoding="utf-8")
                    if tagged:
                        annotation = ("-a", "-m", "Version fixture") if "-rc." in version else ()
                        run("git", "-c", "tag.gpgSign=false", "-c", "user.name=Fixture",
                            "-c", "user.email=fixture@example.invalid", "tag", *annotation,
                            f"v{version}", cwd=source)
                    values = self.configure_version(source, root / f"build {index}")
                    self.assertEqual(values, {"Version": version, "VersionNumeric": "1.2.3",
                                              "VersionPrerelease": prerelease, "GitSha": sha,
                                              "VersionString": display})

    def test_version_flags_precede_runtime_initialization(self):
        for relative, runtime in (("src/luminumbra_client/main_client.cpp", "ClientRuntimeState runtime;"),
                                  ("src/luminumbra_server/main_server.cpp", "Log::Init();")):
            with self.subTest(source=relative):
                text = (ROOT / relative).read_text(encoding="utf-8")
                main = text[text.index("int main(int argc, char* argv[]) {"):]
                self.assertRegex(main, r"^int main\(int argc, char\* argv\[\]\) \{\s+"
                                 r"if \(luminumbra::core::PrintEngineVersionIfRequested\(\s*"
                                 r"argc, argv, luminumbra::core::SimulationIdentityValues::"
                                 r"kAuthorityRulesRevision\)\) \{\s+return 0;\s+\}")
                self.assertLess(main.index("PrintEngineVersionIfRequested"), main.index(runtime))
        header = (ROOT / "src/luminumbra_common/core/EngineVersion.h.in").read_text(encoding="utf-8")
        for flag in ("--version-json", "--version"):
            with self.subTest(flag=flag):
                self.assertRegex(header, r'if \(argument == "' + re.escape(flag)
                                 + r'"\) \{[^}]*std::printf\([\s\S]*?return true;\s+\}')
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("add_test(NAME ServerVersionJson", cmake)
        self.assertIn('("--smoke", "--version-json"), ("--root", "data", "--version-json")', cmake)
        self.assertIn('("--no-audio", "--version-json")', cmake)


def consume():
    with tempfile.TemporaryDirectory(prefix="installed-sdk-consumer-") as temporary:
        root = Path(temporary)
        prefix = install_relocated(root)
        source = root / "consumer source"
        shutil.copytree(ROOT / "test/sdk/installed_consumer", source)
        build = root / "consumer build"
        run("cmake", "-S", str(source), "-B", str(build),
            f"-DCMAKE_PREFIX_PATH={prefix.as_posix()}", "-DCMAKE_BUILD_TYPE=Release", cwd=root,
            timeout=CMAKE_CONFIGURE_GUARD_SECONDS)
        run("cmake", "--build", str(build), "--config", "Release",
            "--target", "installed_consumer", "--parallel", "1", cwd=root)
        result = run("ctest", "--test-dir", str(build), "-C", "Release",
                     "--output-on-failure", cwd=root)
        print(result.stdout, end="")


def consume_session(producer, compiler, config=""):
    """Install the composed SDK and build a fresh project using only the relocated package."""
    with tempfile.TemporaryDirectory(prefix="installed-session-") as temporary:
        root = Path(temporary)
        prefix = relocate_sdk(root, Path(producer).resolve(), config)
        headers = {path.relative_to(prefix).as_posix() for path in (prefix / "include").rglob("*")
                   if path.is_file()}
        expected = set(PUBLIC_HEADERS) | set(RUNTIME_HEADERS) | {
            "include/luminumbra/session/SessionHost.h", "include/luminumbra/engine/EngineHost.h"}
        if headers != expected:
            raise AssertionError(f"unexpected session SDK headers: {headers ^ expected}")
        source = root / "consumer source"
        shutil.copytree(ROOT / "test/sdk/session_consumer", source)
        build = root / "consumer build"
        run("cmake", "-G", "Ninja", "-S", str(source), "-B", str(build),
            f"-DCMAKE_PREFIX_PATH={prefix.as_posix()}", f"-DCMAKE_CXX_COMPILER={compiler}",
            f"-DCMAKE_BUILD_TYPE={config}", cwd=root, timeout=CMAKE_CONFIGURE_GUARD_SECONDS)
        run("cmake", "--build", str(build), "--target", "session_consumer", "--parallel", "1",
            cwd=root)

        # Require the hash comparison itself to catch an extra tick. A boot, loader or
        # process failure must never count as detection.
        mismatch = run(str(build / "session_consumer"), "--extra-tick",
                       str(prefix / "share/luminumbra"), cwd=root, expected_code=2)
        hashes = re.search(r"World hash mismatch: ([0-9a-f]{16}) != ([0-9a-f]{16})", mismatch.stderr)
        if not hashes or hashes[1] == hashes[2]:
            raise AssertionError(f"extra tick missed: {mismatch.stdout}\n{mismatch.stderr}")
        print(hashes[0])
        for _ in range(2):
            result = run("ctest", "--test-dir", str(build), "--verbose", "--no-tests=error",
                         cwd=root)
            observed = re.findall(r"Session hashes ([0-9a-f]{16}) ([0-9a-f]{16})", result.stdout)
            if observed != [hashes.groups()]:
                raise AssertionError(f"session hashes diverged: {observed} vs {hashes.groups()}")
            print("Session hashes", *observed[0])


def consume_engine(producer, compiler, config, native_host):
    """Build the engine's headless program from the relocated package and match the in-tree host."""
    check = runpy.run_path(str(ROOT / "test/sdk/test_engine_headless.py"))["main"]
    with tempfile.TemporaryDirectory(prefix="installed-engine-") as temporary:
        root = Path(temporary)
        prefix = relocate_sdk(root, Path(producer).resolve(), config)
        library = prefix / "lib/libluminumbra_engine_host.so"
        symbols = run("nm", "-DC", "--defined-only", str(library), cwd=root).stdout.splitlines()
        leaked = [line for line in symbols if "luminumbra::engine::EngineHost::" not in line]
        if not symbols or leaked:
            raise AssertionError(f"unexpected engine host exports: {leaked[:10]}")
        source = root / "consumer source"
        shutil.copytree(ROOT / "test/sdk/engine_consumer", source)
        shutil.copy(ROOT / "src/luminumbra_engine_host/HeadlessHost.cpp", source)
        build = root / "consumer build"
        run("cmake", "-G", "Ninja", "-S", str(source), "-B", str(build),
            f"-DCMAKE_PREFIX_PATH={prefix.as_posix()}", f"-DCMAKE_CXX_COMPILER={compiler}",
            f"-DCMAKE_BUILD_TYPE={config}", cwd=root, timeout=CMAKE_CONFIGURE_GUARD_SECONDS)
        run("cmake", "--build", str(build), "--target", "engine_consumer", "--parallel", "1",
            cwd=root)
        installed = check(str(build / "engine_consumer"), prefix / "share/luminumbra/engine")
        native = check(str(Path(native_host).resolve()))
        if installed != native:
            raise AssertionError(f"installed engine diverged:\n{installed}\n{native}")
        print(installed)


def prepare_runtime():
    # CTest runs both fixture stages in the test build directory. Transfer
    # only the installation between them, never a source or build tree.
    with tempfile.TemporaryDirectory(prefix="sdk-producer-") as temporary:
        prefix = install_relocated(Path(temporary), archives=ARCHIVES)
        shutil.make_archive("installed-runtime", "zip", prefix)


def check_runtime_install(prefix, archives):
    headers = {**PUBLIC_HEADERS, **runtime_headers(archives)}
    expected = set(headers) | PACKAGE_FILES | {f"lib/lib{target}.a" for target in archives}
    files = {path.relative_to(prefix).as_posix() for path in prefix.rglob("*") if path.is_file()}
    # CMake writes one additional import map for the built configuration.
    maps = {name for name in files if re.fullmatch(
        r"lib/cmake/Luminumbra/LuminumbraTargets-[-a-z0-9_]+\.cmake", name)}
    if len(maps) != 1 or files != expected | maps:
        raise AssertionError(f"unexpected SDK contents: {files ^ expected}")
    for installed, original in headers.items():
        if (prefix / installed).read_bytes() != (ROOT / original).read_bytes():
            raise AssertionError(f"wrong installed header: {installed}")


def check_surface_components(root, prefix):
    result = probe(root, prefix, "optional services",
                   "CONFIG REQUIRED COMPONENTS Runtime SimulationClock "
                   "OPTIONAL_COMPONENTS Commands Fields SessionHost EngineHost", r'''
foreach(service IN ITEMS Commands Fields SessionHost EngineHost)
    if(TARGET Luminumbra::${service} OR NOT DEFINED Luminumbra_${service}_FOUND
            OR Luminumbra_${service}_FOUND)
        message(FATAL_ERROR "Unexpected service: ${service}")
    endif()
endforeach()
''')
    if result.returncode:
        raise AssertionError(result.stdout + result.stderr)
    for service in ("Commands", "Fields"):
        result = probe(root, prefix, "required " + service, "CONFIG REQUIRED COMPONENTS " + service)
        if result.returncode == 0 or "Luminumbra_FOUND" not in result.stdout + result.stderr:
            raise AssertionError(f"expected missing {service}: {result.stdout}{result.stderr}")


def consume_runtime(*, prepared=False, surface_only=False):
    """Compile the SDK from an explicit subset, discard it, then build only from imports."""
    with tempfile.TemporaryDirectory(prefix="installed-runtime-") as temporary:
        root = Path(temporary)
        archives = SURFACE_ARCHIVES if surface_only else ARCHIVES
        if prepared:
            prefix = root / "relocated prefix"
            shutil.unpack_archive("installed-runtime.zip", prefix)
        else:
            prefix = install_relocated(root, archives=archives)
        check_runtime_install(prefix, archives)

        if surface_only:
            with tempfile.TemporaryDirectory(dir=root) as probes:
                check_surface_components(Path(probes), prefix)
            hosts = {"surface": ()}
            options = ("-DBUILD_HEADLESS_HOST=OFF", "-DBUILD_GRAPHICAL_HOST=OFF")
        else:
            hosts = {"headless": (), "graphical": ("xvfb-run", "-a", "-s", "-noreset")}
            options = ()

        source = root / "host source"
        ignore = shutil.ignore_patterns("headless.cpp", "graphical.cpp") if surface_only else None
        shutil.copytree(ROOT / "test/sdk/runtime_hosts", source, ignore=ignore)
        build = root / "host build"
        run("cmake", "-G", "Ninja", "-S", str(source), "-B", str(build), *options,
            f"-DLuminumbra_DIR={prefix.as_posix()}/lib/cmake/Luminumbra", cwd=root,
            timeout=CMAKE_CONFIGURE_GUARD_SECONDS)
        for target in hosts:
            run("cmake", "--build", str(build), "--target", target, "--parallel", "1", cwd=root)
        # Run with no host or producer source, build files, SDK or data directories.
        for target in hosts:
            (build / target).rename(root / target)
        for directory in (build, source, prefix):
            shutil.rmtree(directory)
        launch = root / "empty"
        launch.mkdir()
        # Independent FNV-1a vectors for time/output startup, reverse teardown,
        # and four ordered step/emit pairs. A stable but empty trace also fails.
        expected_trace = "ticks=4 value=10 lifecycle=8618311157940344593 schedule=9142187942534935989"
        for target, wrapper in hosts.items():
            for _ in range(2):
                result = run(*wrapper, str(root / target), cwd=launch)
                if result.stdout.strip() != expected_trace or any(launch.iterdir()):
                    raise AssertionError(f"{target}: unexpected startup, trace or output: {result.stdout!r}")
                print(target, result.stdout.strip())


# Bound malformed-version work to four configure processes per case, on both
# the engine and standalone SDK entry points, without dropping any input.
for _batch in range(16):
    def _malformed_case(self, batch=_batch):
        self.malformed_semver_rejected_before_dependency_configuration(batch)
    setattr(EngineVersionContract, f"test_malformed_semver_batch_{_batch:02d}", _malformed_case)


def contract_cases():
    loader = unittest.TestLoader()
    return [case for owner in (InstalledSdkPackage, EngineVersionContract)
            for case in loader.loadTestsFromTestCase(owner)]


def contract_suite(partition):
    if not 0 <= partition < 16:
        raise ValueError("SDK contract partition must be in [0, 16)")
    # Git-backed and no-Git version sweeps own entries; never combine their
    # process startup costs with another configure sweep on a loaded runner.
    heavy = ("test_tagged_rc_tagged_and_untagged_git_version_strings",
             "test_untagged_and_no_git_version_strings")
    cases = contract_cases()
    if partition >= 14:
        return unittest.TestSuite(case for case in cases if case._testMethodName == heavy[partition - 14])
    local = [case for case in cases if case._testMethodName not in heavy]
    return unittest.TestSuite(local[partition::14])


if __name__ == "__main__":
    if sys.argv[1:] == ["--consume"]:
        consume()
    elif sys.argv[1:2] == ["--session"]:
        consume_session(*sys.argv[2:])
    elif sys.argv[1:2] == ["--engine"]:
        consume_engine(*sys.argv[2:])
    elif sys.argv[1:] == ["--prepare-runtime"]:
        prepare_runtime()
    elif sys.argv[1:] == ["--surface"]:
        consume_runtime(surface_only=True)
    elif sys.argv[1:] in (["--hosts"], ["--hosts", "--prepared"]):
        consume_runtime(prepared="--prepared" in sys.argv)
    elif len(sys.argv) == 3 and sys.argv[1] == "--contract-partition":
        raise SystemExit(not unittest.TextTestRunner(verbosity=2).run(contract_suite(int(sys.argv[2]))).wasSuccessful())
    else:
        unittest.main(verbosity=2)
