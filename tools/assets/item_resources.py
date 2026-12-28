"""LANM resource profile for particle systems, light cues, banks and PCM."""

import io
import struct
from wave import Error as WaveError, open as open_wave
from graphlib import CycleError, TopologicalSorter
from pathlib import Path

import numpy as np

from item_profiles import versioned
from item_geometry import Invalid, decode, require

MODULES = {
    "spawn": "mode count per_second scale lifetime_s",
    "shape": "kind radius_m offset_m",
    "bend": "wind velocity response max_offset_m root_lock",
    "render": ("kind flipbook size_m scale heat fuel wetness emission_gain phase_jitter "
               "blend depth_fade_m aspect lighting"),
    "velocity": "direction speed_mps cone_rad inherit",
    "force": "acceleration",
    "wind": "value response",
    "drag": "per_second",
    "curl": "frequency_per_m strength_mps2",
    "collision": "surface response",
    "event": "on emit count",
    "life": "size_m opacity color",
}
ATTACHMENTS = {
    "point_light": "anchor offset_m color radius_m intensity scale flicker casts_shadow",
    "sound": "event anchor group_by enabled_phases gain",
    "distortion": "anchor scale max_displacement_px minimum_quality",
}


def fields(obj, required, optional=""):
    keys = set(required.split())
    require(isinstance(obj, dict) and keys <= obj.keys() <= keys.union(optional.split()),
            "missing or unexpected resource fields")


def positive(value):
    require(type(value) in (int, float) and value > 0, "expected positive magnitude")


def number(value):
    return type(value) in (float, int) and np.isfinite(value)


def vector(value, length):
    return isinstance(value, list) and len(value) == length and all(number(x) for x in value)


def count(value):
    require(type(value) is int and value > 0, "expected positive integer count")


def text(value):
    return isinstance(value, str) and value.isprintable() and bool(value.strip())


def names(value):
    return isinstance(value, list) and all(text(v) for v in value) and len(set(value)) == len(value)


def phase_set(params, values):
    phase = params.get("phase", {})
    require(phase.get("type") == "enum" and values and names(values) and
            set(values) <= set(phase["values"]), "invalid phase list")
    return set(values)


def module_values(module, params):
    op = module.get("op")
    for field, value in module.items():
        if field == "enabled_phases":
            phase_set(params, value)
        elif field == "casts_shadow":
            require(type(value) is bool, "invalid shadow flag")
        elif field == "count":
            count(value)
        elif field in ("op", "mode", "kind", "flipbook", "lighting", "blend", "on", "emit",
                       "anchor", "event", "group_by", "flicker", "surface", "minimum_quality") or (
                field == "response" and op == "collision"):
            require(text(value), "invalid "+field)
        elif op == "life":
            require(isinstance(value, list) and value, "invalid life curve")
            previous = -1
            for age, sample in value:
                require(number(age) and 0 <= age <= 1 and previous < age, "invalid curve time")
                require(vector(sample, 3) if field == "color" else number(sample),
                        "invalid curve sample")
                previous = age
        elif field in ("size_m", "lifetime_s", "speed_mps"):
            require(vector(value, 2) and min(value) >= 0, "invalid "+field)
            require(min(value) > 0 if field == "size_m" else value[1] >= value[0],
                    "invalid dimensions or range")
        else:
            triple = field in ("wind", "velocity", "value", "offset_m", "acceleration",
                               "color", "direction")
            if isinstance(value, str) and value.startswith("$"):
                require(value[1:] in params and
                        params[value[1:]]["type"] == ("vec3" if triple else "float"),
                        "unbound or mistyped parameter")
            else:
                require(vector(value, 3) if triple else number(value), "invalid "+field)


def profile(doc, key, kind):
    require(doc["id"] == key, "wrong resource identity")
    if "schema" not in doc:
        fields(doc, "id kind parameters", "textures")
        require(doc["kind"] == kind, "wrong resource type")
        metric = {"particle": "count", "light": "lumens"}[kind]
        fields(doc["parameters"], metric)
        value = doc["parameters"][metric]
        positive(value)
        require(kind != "particle" or type(value) is int and value <= 65536, "invalid burst")
        for tex in doc.get("textures", []):
            fields(tex, "path sha256")
        return False

    require(kind == "particle" and versioned(doc["schema"], "particle_system.v1"),
            "unsupported profile")
    fields(doc, "schema id parameters textures flipbooks emitters max_particles",
           "checker units simulation_hz seed anchor category priority bounds_radius_m "
           "events attachments")
    if "units" in doc:
        require(doc["units"] == dict(length="m", time="s", velocity="m/s", acceleration="m/s2",
                                     angle="rad", color="linear_rgb", up="+Y"), "invalid units")
    for k in ("simulation_hz", "bounds_radius_m"):
        if k in doc:
            positive(doc[k])
    for k in ("seed", "priority"):
        if k in doc:
            require(type(doc[k]) is int, "invalid "+k)
    for k in ("checker", "anchor", "category"):
        if k in doc:
            require(text(doc[k]), "invalid "+k)
    for k in ("textures", "flipbooks", "emitters", "events", "attachments"):
        require(isinstance(doc.get(k, []), list), "invalid "+k)
    require(isinstance(doc["parameters"], dict), "invalid parameters")
    for param in doc["parameters"].values():
        fields(param, "type default", "range values")
        if param["type"] == "float":
            require(set(param) == {"type", "default", "range"} and
                    vector(param["range"], 2) and number(param["default"]), "invalid float")
            low, high = param["range"]
            require(low <= param["default"] <= high, "invalid parameter range")
        elif param["type"] == "enum":
            require(set(param) == {"type", "default", "values"} and names(param["values"])
                    and param["default"] in param["values"], "unknown default")
        else:
            require(set(param) == {"type", "default"} and param["type"] == "vec3"
                    and vector(param["default"], 3), "invalid vector")
    textures = {}
    for tex in doc["textures"]:
        fields(tex, "id path sha256 format channels size layers")
        require(all(text(tex[k]) for k in ("id", "path", "format", "channels")) and
                tex["id"] not in textures and vector(tex["size"], 2), "invalid texture")
        for value in [*tex["size"], tex["layers"]]:
            count(value)
        require(tex["format"] == "rgba8_linear", "unsupported texture format")
        textures[tex["id"]] = tex
    books = {}
    for book in doc["flipbooks"]:
        fields(book, "id texture frames fps loop interpolation", "flow_texture flow_scale_uv")
        require(book["id"] not in books and book["texture"] in textures and
                book.get("flow_texture", book["texture"]) in textures, "unbound flipbook")
        positive(book["fps"])
        count(book["frames"])
        image = textures[book["texture"]]
        require(book["frames"] <= image["layers"], "too few flipbook layers")
        if "flow_texture" in book:
            flow = textures[book["flow_texture"]]
            require(flow["channels"] == "forward_rg_backward_ba" and
                    flow["size"] == image["size"] and flow["layers"] == image["layers"],
                    "incompatible flow texture")
        require(text(book["id"]) and type(book["loop"]) is bool and
                book["interpolation"] in ("nearest", "linear", "bidirectional_flow"),
                "invalid flipbook settings")
        if book["interpolation"] == "bidirectional_flow":
            require("flow_texture" in book, "missing flow texture")
        if "flow_scale_uv" in book:
            positive(book["flow_scale_uv"])
        books[book["id"]] = image
    emitters = doc["emitters"]
    count(doc["max_particles"])
    allowed = {}
    all_phases = set(doc["parameters"].get("phase", {}).get("values", [None]))
    for emitter in emitters:
        count(emitter["max_particles"])
        require(text(emitter["id"]) and emitter["space"] in ("local", "world"), "invalid emitter")
        allowed[emitter["id"]] = (phase_set(doc["parameters"], emitter["enabled_phases"])
                                  if "enabled_phases" in emitter else all_phases)
    ids = {e["id"] for e in emitters}
    require(0 < len(ids) == len(emitters) <= 128 and
            sum(e["max_particles"] for e in emitters) <= doc["max_particles"] <= 65536,
            "invalid emitter count or budget")
    fire = doc.get("category") in ("fire", "flame")
    sheets = set()
    parents = {name: set() for name in ids}
    reachable = {name: set() for name in ids}
    collisions = {name: [] for name in ids}
    incoming = {name: set() for name in ids}
    lifetime = {name: set() for name in ids}
    events = {name: [] for name in ids}
    for emitter in emitters:
        name = emitter["id"]
        fields(emitter, "id space max_particles modules", "enabled_phases")
        positive(emitter["max_particles"])
        ops = set()
        for module in emitter["modules"]:
            op = module["op"]
            require(op in MODULES, "unsupported module")
            fields(module, "op", MODULES[op])
            module_values(module, doc["parameters"])
            ops.add(op)
            if op == "spawn":
                require("mode" in module, "invalid spawn")
                mode = module["mode"]
                require(mode in ("event", "rate", "persistent", "burst"), "invalid spawn")
                if "scale" in module:
                    scale = module["scale"]
                    if isinstance(scale, str):
                        scale = doc["parameters"][scale[1:]]["range"][1]
                    require(number(scale) and scale > 0, "spawn scale has no attainable positive value")
                if "lifetime_s" in module and module["lifetime_s"][1] > 0:
                    lifetime[name].add(mode)
                if mode != "event":
                    positive(module["per_second" if mode == "rate" else "count"])
                    reachable[name].update(allowed[name])
            if op == "collision":
                fields(module, "op surface response")
                require(module["surface"] in ("ground", "water", "ground_water") and
                        module["response"] in ("die", "bounce", "stick"),
                        "invalid collision module")
                collisions[name].append((module["surface"], module["response"]))
            if op == "render":
                require(module["kind"] in ("flame_sheet", "streak", "billboard"),
                        "invalid renderer")
                if "flipbook" in module:
                    require(module["flipbook"] in books, "unbound render flipbook")
                if "emission_gain" in module:
                    positive(module["emission_gain"])
                if "fuel" in module or ("heat" in module and "wetness" in module):
                    fire = True
                if module["kind"] == "flame_sheet":
                    require(module.get("flipbook") in books and
                            books[module["flipbook"]]["channels"] == "emission_rgb_opacity_a",
                            "unbound flame")
                    sheets.add(name)
                    fire = True
            if op == "event":
                fields(module, "op on emit count")
                count(module["count"])
                require(module["on"] in ("ground_impact", "water_impact", "collision", "death"),
                        "unsupported event trigger")
                require(module["emit"] in ids, "missing event emitter")
                events[name].append((module["on"], module["emit"]))
                parents[module["emit"]].add(name)
        require({"spawn", "render"} <= ops, "empty emitter")
    for event in doc.get("events", []):
        fields(event, "on from to emit count")
        require(event["emit"] in ids, "missing event emitter")
        count(event["count"])
        require(event["on"] == "phase_change", "invalid phase event")
        phase_set(doc["parameters"], [event["from"], event["to"]])
        incoming[event["emit"]].add(event["to"])
    try:
        order = list(TopologicalSorter(parents).static_order())
    except CycleError as exc:
        raise Invalid("cyclic emitter events") from exc
    for name in order:
        # Only incoming events can start an event-mode spawn. Keep its phases
        # separate from persistent, rate and burst particles in the same emitter.
        triggered = incoming[name] & allowed[name]
        reachable[name].update(triggered)
        for trigger, target in events[name]:
            phases = reachable[name]
            surfaces = {s for s, _ in collisions[name]}
            if trigger == "ground_impact":
                require(surfaces & {"ground", "ground_water"},
                        "ground_impact event requires ground collision")
            elif trigger == "water_impact":
                require(surfaces & {"water", "ground_water"},
                        "water_impact event requires water collision")
            elif trigger == "collision":
                require(surfaces, "collision event requires collision module")
            elif not any(r == "die" for _, r in collisions[name]):
                if not lifetime[name] - {"event"}:
                    phases = triggered if "event" in lifetime[name] else set()
                require(phases, "death event requires reachable finite lifetime or die collision")
            incoming[target].update(phases)
    require(all(reachable.values()), "unreachable emitter")
    require(not fire or sheets, "flame needs a working flame sheet")
    for attach in doc.get("attachments", []):
        require(attach["kind"] in ATTACHMENTS, "unknown attachment")
        fields(attach, "kind anchor", ATTACHMENTS[attach["kind"]])
        module_values(attach, doc["parameters"])
        if attach["kind"] == "sound":
            require(text(attach.get("event")), "invalid audio event")
            gain = attach.get("gain", 1)
            if isinstance(gain, str):
                gain = doc["parameters"][gain[1:]]["range"][1]
            require(number(gain) and gain > 0, "sound has no attainable positive gain")
        if attach["kind"] == "point_light":
            positive(attach["intensity"])
            positive(attach["radius_m"])
    return fire


def texture(data, spec):
    """Uncompressed linear RGBA8 KTX2 arrays with ordinary 2D mip levels."""
    require(len(data) >= 104 and data[:12] == b"\xabKTX 20\xbb\r\n\x1a\n", "invalid KTX2 header")
    fmt, size, w, h, depth, layers, faces, levels, compression = struct.unpack_from("<9I", data, 12)
    require((fmt, size, depth, faces, compression) == (37, 1, 0, 1, 0) and
            w > 0 and h > 0 and 0 < levels <= max(w, h).bit_length(),
            "unsupported KTX2 layout")
    require([w, h] == spec.get("size", [w, h]) and (layers or 1) == spec.get("layers", 1),
            "KTX2 size or layer mismatch")
    dfd, length, kv, kv_size, global_offset, global_size = struct.unpack_from("<4I2Q", data, 48)
    require(dfd >= 80+24*levels and length >= 92 and dfd+length <= len(data) and
            struct.unpack_from("<I", data, dfd)[0] == length and
            data[dfd+14] == 1 and data[dfd+20] == 4 and
            kv+kv_size <= len(data) and not global_offset and not global_size,
            "invalid KTX2 descriptor")
    end = len(data)
    for level in range(levels):
        offset, stored, raw = struct.unpack_from("<3Q", data, 80+24*level)
        expected = max(1, w >> level)*max(1, h >> level)*4*(layers or 1)
        require(stored == raw == expected and offset % 4 == 0 and
                max(dfd+length, kv+kv_size) <= offset <= end-stored, "truncated KTX2 level")
        end = offset


def pcm(data):
    try:
        with open_wave(io.BytesIO(data)) as stream:
            frames = stream.getnframes()
            width = stream.getsampwidth()
            size = width*stream.getnchannels()*frames
            require(0 < stream.getframerate() <= 384000 and 0 < size <= len(data) and
                    stream.getnchannels() <= 8 and width in (1, 2, 3, 4), "invalid PCM format")
            channels = stream.getnchannels()
            require(frames >= 2 and frames*1000 >= stream.getframerate(), "short or silent PCM")
            low = np.full(channels, np.inf)
            high = -low
            for i in range(0, frames, 16384):
                n = min(16384, frames-i)
                data = stream.readframes(n)
                require(len(data) == n*channels*width, "short or silent PCM")
                if width == 3:
                    raw = np.frombuffer(data, "u1").reshape(-1, 3).astype(np.int32)
                    samples = raw @ np.array([1, 256, 65536], dtype=np.int32)
                    samples = (samples ^ 0x800000) - 0x800000
                else:
                    samples = np.frombuffer(data, {1: "u1", 2: "<i2", 4: "<i4"}[width])
                block = samples.reshape(n, channels)
                low = np.minimum(low, block.min(axis=0))
                high = np.maximum(high, block.max(axis=0))
            require((high-low).max() >= .0002*(1 << (width*8-1)), "short or silent PCM")
    except WaveError as exc:
        raise Invalid("invalid PCM WAV") from exc


def resource(check, key, kind, spec):
    def pinned(pin, field):
        path = pin[field]
        check.focus(path, "effects."+key, key)
        data = check.files.read(path)
        require(data and pin["sha256"] == check.files.hashes[path], "empty or changed cue resource")
        return data

    def audio(entry):
        content = pinned(entry, "file")
        path = entry["file"]
        if path not in check.files.validated_pcm:
            pcm(content)
            check.files.validated_pcm.add(path)

    data = pinned(spec, "file")
    if kind == "sound":
        if Path(spec["file"]).suffix.lower() != ".json":
            audio(spec)
            return set()
        bank = decode(data)
        fields(bank, "schema events")
        require(versioned(bank["schema"], "audio_bank.v1") and
                spec.get("profile", key) in bank["events"], "missing audio event")
        for entry in bank["events"].values():
            fields(entry, "file sha256")
            audio(entry)
        return set()
    require(len(data) <= 1 << 20, "profile byte limit")
    doc = decode(data)
    flame = profile(doc, spec.get("profile", key), kind)
    require(not flame or spec.get("flame"), "flame renderer lacks declared ignition")
    require(kind != "particle" or not spec.get("flame") or flame,
            "declared flame lacks a flame renderer")
    for entry in doc.get("textures", []):
        texture(pinned(entry, "path"), entry)
    sounds = set()
    check.focus(spec["file"], "attachments", key)
    for attachment in doc.get("attachments", []):
        if attachment["kind"] == "sound":
            sound = check.c["effects"][attachment["event"]]
            require(sound["kind"] == "sound" and sound.get("attached_to") == key and
                    sound["socket"] == spec["socket"] and attachment["event"] not in sounds,
                    "missing or duplicate attached audio binding")
            sounds.add(attachment["event"])
    return sounds
