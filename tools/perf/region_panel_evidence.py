#!/usr/bin/env python3
"""Check the visible active-owner rows in a --timelapse-region-panel PPM."""

import argparse
from pathlib import Path
import re
import sys


def check_panel(path):
    # PixelIo writes top-down P6 with a three-line header. Limit the read to
    # the panel area even on a large desktop, and reject incomplete frames.
    with path.open("rb") as stream:
        header = stream.readline(4) + stream.readline(16) + stream.readline(5)
        dimensions = re.fullmatch(rb"P6\n([1-9][0-9]{0,3}) ([1-9][0-9]{0,3})\n255\n", header)
        if not dimensions:
            raise ValueError("expected a binary timelapse PPM")
        width, height = map(int, dimensions.groups())
        if not (640 <= width <= 8192 and 480 <= height <= 8192):
            raise ValueError("unsupported capture dimensions")
        if path.stat().st_size != len(header) + width * height * 3:
            raise ValueError("incomplete frame")
        pixels = stream.read(width * min(height, 600) * 3)

    # An active row has a five-pixel green bar and contrasting text next to it.
    # Allow a one-unit framebuffer rounding error and require aligned, separate
    # bars. A flat panel or an unrelated green patch cannot establish coverage.
    hits = {}
    for y in range(110, min(height, 590)):
        row = pixels[y * width * 3:(y + 1) * width * 3]
        for x in range(45, 320):
            offset = x * 3
            if abs(row[offset] - 47) > 1 or abs(row[offset + 1] - 179) > 1:
                continue
            if abs(row[offset + 2] - 135) > 1 or row[offset:offset + 3] * 4 != row[offset:offset + 12]:
                continue
            hits.setdefault(x, []).append(y)
    best = 0
    for x, lines in hits.items():
        count = 0
        start = lines[0]
        for i, y in enumerate(lines):
            if i and lines[i - 1] != y - 1:
                start = y
            if i + 1 < len(lines) and lines[i + 1] == y + 1:
                continue
            if 8 <= y - start + 1 <= 48:
                text_lines = 0
                for line in range(start, y + 1):
                    offset = (line * width + x + 8) * 3
                    green = pixels[offset + 1:offset + 240:3]
                    text_lines += max(green) - min(green) >= 45
                count += text_lines >= 4
        best = max(best, count)
    if best < 3:
        raise ValueError("fewer than three visible, labelled active region rows")
    return best


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frame", type=Path)
    try:
        print(f"Visible active region rows: {check_panel(parser.parse_args().frame)}")
    except (OSError, ValueError) as error:
        sys.exit(f"Region panel capture refused: {error}")
