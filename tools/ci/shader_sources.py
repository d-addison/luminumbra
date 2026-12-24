"""Inventory the embedded desktop strings in place, before the adapter moves.

A symbol identifies the C++ input. Source contains exactly the strings passed
to GL, with physical lines pointing back to the host. Keep upstream notices
alongside the source, outside the compilation bytes.
"""
from __future__ import annotations

from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from compile_shaders import REPO_ROOT as ROOT, ShaderError, Source, lines, read_source

CLIENT = "src/luminumbra_client/"
BAKE = CLIENT + "rendering/rhi/gl/AtlasBake.cpp"
SKY = CLIENT + "rendering/SkyAtmosphereLut.ipp"
RML = CLIENT + "rendering/rhi/gl/UiPrograms.cpp"
IMGUI_HOST = CLIENT + "rendering/rhi/gl/ImGuiBackend.cpp"
IMGUI = "backends/imgui_impl_opengl3.cpp"
IMGUI_SHA256 = "103331ed68d6b92dcf667b8d37602b087528a2063045f097746c80fd5b725158"
KERNELS = {name: "comp" for name in ("kTransmittanceComputeSrc", "kMultiscatterComputeSrc", "kSkyViewComputeSrc")}
RML_GROUPS = {
    "main": ("color", "texture", "gradient", "creation"),
    "passthrough": ("passthrough", "color_matrix", "blend_mask", "drop_shadow"),
    "blur": ("blur",),
}
RML_PAIRS = tuple((f"shader_vert_{vertex}", f"shader_frag_{fragment}")
                  for vertex, fragments in RML_GROUPS.items() for fragment in fragments)


@dataclass(frozen=True)
class EmbeddedStage:
    path: str
    symbol: str
    stage: str
    source: Source
    license: str = ""


def _line(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def _symbols(path: str, matches, expected: set[str]) -> dict[str, re.Match]:
    found = {}
    for match in matches:
        symbol = match["symbol"]
        if symbol in found:
            raise ShaderError(f"{path}: duplicate shader {symbol}")
        found[symbol] = match
    if found.keys() != expected:
        raise ShaderError(f"{path}: missing {sorted(expected - found.keys())}, extra {sorted(found.keys() - expected)}")
    return found


def raw_stages(path: str, text: str, stages: dict[str, str]) -> list[EmbeddedStage]:
    text = text.replace("\r\n", "\n")  # C++ source line splicing and raw strings use LF.
    matches = re.finditer(r'\b(?P<symbol>\w+)\s*=\s*R"GLSL\((?P<body>.*?)\)GLSL";', text, re.S)
    found = _symbols(path, matches, set(stages))
    result = []
    for symbol, stage in stages.items():
        match = found[symbol]
        first = _line(text, match.start("body"))
        body = match["body"]
        locations = tuple((path, first + i) for i, _ in enumerate(lines(body)))
        result.append(EmbeddedStage(path, symbol, stage, Source(body, locations)))
    return result


def engine_sources(root: Path = ROOT) -> list[EmbeddedStage]:
    return (raw_stages(BAKE, read_source(root / BAKE), {"kVert": "vert", "kFrag": "frag"})
            + raw_stages(SKY, read_source(root / SKY), KERNELS))


def rml_sources(text: str) -> list[EmbeddedStage]:
    text = text.replace("\r\n", "\n")
    notice = re.search(r'/\*.*?\*/', text, re.S)
    if not notice or "Permission is hereby granted" not in notice[0] or "Copyright" not in notice[0]:
        raise ShaderError(f"{RML}: missing license")
    # Check the small macro vocabulary before expanding it. __LINE__ refers
    # to the shader declaration, including in the nested blur macro.
    macros = re.sub(r'[ \t]*\\\n[ \t]*', ' ', text).splitlines()
    expected = (
        'MAX_NUM_STOPS 16', 'BLUR_SIZE 7', 'BLUR_NUM_WEIGHTS ((BLUR_SIZE + 1) / 2)',
        'RMLUI_STRINGIFY_IMPL(x) #x', 'RMLUI_STRINGIFY(x) RMLUI_STRINGIFY_IMPL(x)',
        (r'RMLUI_SHADER_HEADER RMLUI_SHADER_HEADER_VERSION "#define MAX_NUM_STOPS " '
         r'RMLUI_STRINGIFY( MAX_NUM_STOPS) "\n#line " RMLUI_STRINGIFY(__LINE__) "\n"'),
        (r'RMLUI_SHADER_BLUR_HEADER RMLUI_SHADER_HEADER "\n#define BLUR_SIZE " '
         r'RMLUI_STRINGIFY( BLUR_SIZE) "\n#define BLUR_NUM_WEIGHTS " RMLUI_STRINGIFY(BLUR_NUM_WEIGHTS)'),
    )
    for macro in expected:
        if macros.count("#define " + macro) != 1:
            raise ShaderError(f"{RML}: unexpected {macro.split()[0]} macro")
    versions = list(re.finditer(r'^#define RMLUI_SHADER_HEADER_VERSION (.+)$', text, re.M))
    if [m[1].strip() for m in versions] != [r'"#version 330\n"']:
        raise ShaderError(f"{RML}: expected one desktop GLSL 330 header")
    symbols = {name for pair in RML_PAIRS for name in pair}
    matches = re.finditer(r'\b(?P<symbol>shader_(?:vert|frag)_\w+)\s*=\s*(?P<header>\w+)\s*R"\((?P<body>.*?)\)";',
                          text, re.S)
    found = _symbols(RML, matches, symbols)
    for vertex, fragment in RML_PAIRS:
        vert = vertex.removeprefix("shader_vert_").title()
        frag = fragment.removeprefix("shader_frag_").title().replace("_", "")
        if not re.search(rf'ProgramId::{frag},\s*"\w+",\s*VertShaderId::{vert},\s*FragShaderId::{frag}\}}', text):
            raise ShaderError(f"{RML}: missing program {vert} + {frag}")
    result = []
    for symbol, match in found.items():
        stage = symbol.split("_")[1]
        shader_id = symbol.split("_", 2)[2].title().replace("_", "")
        if not re.search(rf'{stage.title()}ShaderId::{shader_id},\s*"\w+",\s*{symbol}\}}', text):
            raise ShaderError(f"{RML}: missing stage registration {symbol}")
        blur = symbol.endswith("_blur")
        if match["header"] != ("RMLUI_SHADER_BLUR_HEADER" if blur else "RMLUI_SHADER_HEADER"):
            raise ShaderError(f"{RML}: wrong header on {symbol}")
        first = _line(text, match.start("body"))
        header = json.loads(versions[0][1]) + f"#define MAX_NUM_STOPS 16\n#line {first}\n"
        locations = [(RML, _line(text, versions[0].start())),
                     (RML, _line(text, text.index("#define MAX_NUM_STOPS"))), (RML, first)]
        body_locations = [(RML, first + i) for i, _ in enumerate(lines(match["body"]))]
        if blur:
            header += "\n#define BLUR_SIZE 7\n#define BLUR_NUM_WEIGHTS ((7 + 1) / 2)"
            locations.extend([(RML, first), (RML, _line(text, text.index("#define BLUR_SIZE")))])
            # The raw string supplies the final macro's terminating newline.
            body_locations[0] = (RML, _line(text, text.index("#define BLUR_NUM_WEIGHTS")))
        locations.extend(body_locations)
        result.append(EmbeddedStage(RML, symbol, stage, Source(header + match["body"], tuple(locations)), notice[0]))
    return result


def imgui_choices(root: Path = ROOT) -> dict[str, tuple[str, str]]:
    host = read_source(root / IMGUI_HOST)
    vendor = read_source(root / "vendor/CMakeLists.txt")
    if not re.search(r"FetchContent_Declare\(imgui_src\b.*GIT_TAG v1\.92\.1\b", vendor):
        raise ShaderError(f"{IMGUI}: expected imgui_src v1.92.1")
    selections = re.findall(r"ImGui_ImplOpenGL3_Init\(([^)]*)\)", host)
    headless = 'if (!window)\n        return ImGui_ImplOpenGL3_Init("#version 330");'
    if selections != ['"#version 450"', '"#version 330"'] or headless not in host:
        raise ShaderError(f"{IMGUI_HOST}: unexpected ImGui version selection")
    return {f"#version {version}\n": (f"vertex_shader_glsl_{suffix}", f"fragment_shader_glsl_{suffix}")
            for version, suffix in ((450, "410_core"), (330, "130"))}


def imgui_sources(imgui_src: Path, root: Path = ROOT) -> list[EmbeddedStage]:
    """The pinned backend appends LF to the host version and passes two strings to GL."""
    text = read_source(imgui_src / IMGUI).replace("\r\n", "\n")
    if hashlib.sha256(text.encode()).hexdigest() != IMGUI_SHA256:
        raise ShaderError(f"{IMGUI}: expected the pinned imgui_src backend")
    notice = read_source(imgui_src / "LICENSE.txt")
    if "Copyright" not in notice or "Permission is hereby granted" not in notice:
        raise ShaderError(f"{IMGUI}: missing license")
    host = read_source(root / IMGUI_HOST)
    result = []
    for version, pair in imgui_choices(root).items():
        for stage, symbol in zip(("vert", "frag"), pair):
            match = re.search(rf'const GLchar\* {symbol}\s*=\s*((?:"[^"\n]*"\s*)+);', text)
            if not match:
                raise ShaderError(f"{IMGUI}: missing {symbol}")
            literals = list(re.finditer(r'"[^"\n]*"', match[1]))
            locations = [(IMGUI_HOST, _line(host, host.index(version.strip())))]
            locations.extend((IMGUI, _line(text, match.start(1) + literal.start())) for literal in literals)
            body = "".join(json.loads(literal[0]) for literal in literals)
            result.append(EmbeddedStage(IMGUI, symbol, stage, Source(version + body, tuple(locations)), notice))
    return result


def embedded_sources(imgui_src: Path, root: Path = ROOT) -> list[EmbeddedStage]:
    """All 21 assembled desktop inputs, including both ImGui version choices."""
    return engine_sources(root) + rml_sources(read_source(root / RML)) + imgui_sources(imgui_src, root)
