"""Static kit glass finish shared by the standalone validator and packaged prefab compiler."""
import re

TRANSMISSION = "KHR_materials_transmission"
VOLUME = "KHR_materials_volume"
IOR = "KHR_materials_ior"
EMISSIVE_STRENGTH = "KHR_materials_emissive_strength"
FIELDS = {
    TRANSMISSION: {"transmissionFactor", "transmissionTexture"},
    VOLUME: {"thicknessFactor", "thicknessTexture", "attenuationColor", "attenuationDistance"},
    IOR: {"ior"},
}
LIMITS = {"ior": (1, 2.5), "thicknessFactor": (0, 2), "attenuationDistance": (.001, 1000)}


def candidate(source):
    extensions = source.get("extensions")
    name = source.get("name")
    return (isinstance(extensions, dict) and TRANSMISSION in extensions
            and isinstance(name, str) and re.fullmatch(r"glass(_[a-z0-9]+)*", name)
            and source.get("alphaMode") == "BLEND")


def decode(source, texture_count, *, allow_emissive_strength=False):
    """Return pinned optics and texture selectors. The caller checks UV availability."""
    def number(value, field):
        low, high = LIMITS.get(field, (0, 1))
        if type(value) not in (int, float) or not low <= value <= high:
            raise ValueError(f"{field} must be in [{low}, {high}]")
        return value

    def rgb(value, size, field):
        if not isinstance(value, list) or len(value) != size:
            raise ValueError(f"{field} needs {size} components")
        return [number(v, field) for v in value]

    extensions = source["extensions"]
    for name, values in extensions.items():
        if allow_emissive_strength and name == EMISSIVE_STRENGTH:
            continue
        if name not in FIELDS or not isinstance(values, dict) or not values.keys() <= FIELDS[name]:
            raise ValueError(f"unsupported glass extension or field in {name}")
    extras = source.get("extras", {})
    if not isinstance(extras, dict) or extras.get("luminumbra_material_class", "glass") != "glass":
        raise ValueError("expected glass material class")
    pbr = source.get("pbrMetallicRoughness")
    if (source.get("doubleSided", False) is not False or not isinstance(pbr, dict)
            or number(pbr.get("metallicFactor", 1), "metallicFactor") != 0):
        raise ValueError("refractive glass requires single-sided geometry and metallicFactor 0")
    number(pbr.get("roughnessFactor", 1), "roughnessFactor")
    if not rgb(pbr.get("baseColorFactor", [1]*4), 4, "baseColorFactor")[3]:
        raise ValueError("glass needs positive coverage")
    transmission = extensions[TRANSMISSION]
    factor = number(transmission.get("transmissionFactor", 0), "transmissionFactor")
    if not factor:
        raise ValueError("transmissionFactor must be positive")
    volume = extensions.get(VOLUME, {})
    optics = {"schema": "luminumbra.glass.v1", "transmission": factor,
              "ior": number(extensions.get(IOR, {}).get("ior", 1.5), "ior"),
              "thickness": number(volume.get("thicknessFactor", 0), "thicknessFactor"),
              "attenuation_color": rgb(volume.get("attenuationColor", [1]*3), 3, "attenuationColor"),
              # Only omission denotes infinite distance. An authored zero is invalid.
              "attenuation_distance": (number(volume["attenuationDistance"], "attenuationDistance")
                                       if "attenuationDistance" in volume else 0)}
    maps = {}
    for container, role in ((volume, "thicknessTexture"), (transmission, "transmissionTexture"),
                            (pbr, "baseColorTexture"), (pbr, "metallicRoughnessTexture"),
                            (source, "emissiveTexture")):
        if role not in container:
            continue
        info = container[role]
        if (not isinstance(info, dict) or type(info.get("index")) is not int
                or not 0 <= info["index"] < texture_count
                or type(info.get("texCoord", 0)) is not int or not 0 <= info.get("texCoord", 0) <= 7):
            raise ValueError(f"{role} requires a valid texture and UV set")
        maps[role] = info
    return optics, maps
