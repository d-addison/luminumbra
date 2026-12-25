"""Makes the textures of a moving model: a pattern, no artist's work, in the format that ships."""
import pathlib
import struct
import subprocess
import sys
import zlib

SIDE = 512


def png(path, texel):
    rows = b"".join(
        b"\0" + b"".join(bytes(texel(x, y)) for x in range(SIDE)) for y in range(SIDE)
    )

    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))

    path.write_bytes(
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", SIDE, SIDE, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(rows, 1))
        + chunk(b"IEND", b"")
    )


def main():
    folder, processor = pathlib.Path(sys.argv[1]), sys.argv[2]
    folder.mkdir(parents=True, exist_ok=True)
    maps = {
        "color": lambda x, y: (40 + x * 200 // SIDE, 60 if (x // 64 + y // 64) % 2 else 180, 90, 255),
        "normal": lambda x, y: (166, 90 if y < SIDE // 2 else 166, 241, 255)
        if (x // 128) % 2
        else (128, 128, 255, 255),
        "orm": lambda x, y: (255, 80 + y * 160 // SIDE, 255 if y < SIDE // 2 else 0, 255),
    }
    for kind, texel in maps.items():
        source = folder / f"{kind}.png"
        png(source, texel)
        subprocess.run(
            [processor, "--encode-ktx2", kind, str(source), str(folder / f"{kind}.ktx2")], check=True
        )


if __name__ == "__main__":
    main()
