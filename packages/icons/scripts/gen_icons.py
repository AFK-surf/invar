# /// script
# requires-python = ">=3.10"
# dependencies = ["fonttools==4.68.0"]
# ///
"""Compile the monochrome SVG masters. Run with uv run scripts/gen_icons.py."""
import argparse
import json
import math
import xml.etree.ElementTree as ET
from pathlib import Path

from fontTools.misc.bezierTools import splitCubicAtT
from fontTools.pens.basePen import BasePen
from fontTools.svgLib.path import parse_path

ROOT = Path(__file__).resolve().parents[1]
SVG = "{http://www.w3.org/2000/svg}"
TOLERANCE = 0.025  # maximum control-point distance from the chord, in grid units


def distance_to_segment(point, start, end):
    a, b, p = (complex(*xy) for xy in (start, end, point))
    chord = b - a
    if not chord:
        return abs(p - a)
    t = max(0, min(1, ((p - a) / chord).real))
    return abs(p - (a + t * chord))


class OutlinePen(BasePen):
    """Parse SVG arcs and quadratics as cubics, then adaptively flatten them."""

    def __init__(self):
        super().__init__(None)
        self.outlines = []
        self.points = []

    def _moveTo(self, point):
        self.points = []
        self._lineTo(point)

    def _lineTo(self, point):
        point = tuple(round(v, 4) for v in point)
        if not self.points or point != self.points[-1]:
            self.points.append(point)

    def _curveToOne(self, p1, p2, p3):
        def flatten(a, b, c, d):
            if max(distance_to_segment(p, a, d) for p in (b, c)) <= TOLERANCE:
                self._lineTo(d)
            else:
                for half in splitCubicAtT(a, b, c, d, 0.5):
                    flatten(*half)

        flatten(self._getCurrentPoint(), p1, p2, p3)

    def finish(self, closed):
        if closed and self.points[-1] == self.points[0]:
            self.points.pop()
        if len(self.points) < (3 if closed else 2):
            raise ValueError("degenerate contour")
        self.outlines.append((self.points, closed))
        self.points = []

    def _closePath(self):
        self.finish(True)

    def _endPath(self):
        self.finish(False)


def read_layers(file):
    root = ET.parse(file).getroot()
    if root.tag != SVG + "svg" or root.get("viewBox") != "0 0 24 24":
        raise ValueError("expected a 24-unit SVG")
    attrs = {"fill", "stroke", "stroke-width", "stroke-linecap", "stroke-linejoin", "fill-rule"}
    if root.attrib.keys() - attrs - {"viewBox", "width", "height"}:
        raise ValueError("unsupported SVG root attribute")
    for path in root:
        if path.tag != SVG + "path" or path.attrib.keys() - attrs - {"d"}:
            raise ValueError("use untransformed SVG paths")
        style = root.attrib | path.attrib
        fill, stroke = style.get("fill"), style.get("stroke")
        rule = style.get("fill-rule", "nonzero")
        if rule not in ("nonzero", "evenodd") or any(v not in ("none", "currentColor") for v in (fill, stroke)):
            raise ValueError("expected monochrome path")
        if stroke != "none" and (style.get("stroke-width"), style.get("stroke-linecap"), style.get("stroke-linejoin")) != ("1.75", "round", "round"):
            raise ValueError("expected the regular round stroke")
        pen = OutlinePen()
        parse_path(path.attrib["d"], pen)
        for points, closed in pen.outlines:
            if fill != "none" and not closed:
                raise ValueError("close filled contours explicitly")
            pad = 1.125 if stroke != "none" else 0.0  # widest optical weight
            if any(not math.isfinite(v) or not 2 + pad <= v <= 22 - pad for p in points for v in p):
                raise ValueError("ink exceeds the two-unit inset")
        if not pen.outlines or fill == stroke == "none":
            raise ValueError("empty layer")
        yield pen.outlines, fill != "none", stroke != "none", rule == "evenodd"


def varint(output, value):
    while value >= 128:
        output.append(128 | (value & 127))
        value >>= 7
    output.append(value)


def encode(layers):
    data = bytearray([len(layers)])
    for outlines, fill, stroke, even_odd in layers:
        flags = fill | (stroke << 1) | ((fill and even_odd) << 2)
        data.extend((flags, len(outlines)))
        for points, closed in outlines:
            varint(data, (len(points) << 1) | closed)
            previous = [0, 0]
            for point in points:
                for axis, value in enumerate(point):
                    integer = round(value * 10000)
                    if integer / 10000.0 != value:
                        raise ValueError(f"coordinate outside fixed-point grid: {value}")
                    delta = integer - previous[axis]
                    varint(data, 2 * delta if delta >= 0 else -2 * delta - 1)
                    previous[axis] = integer
    return data


def render(catalog):
    names = sorted(catalog)
    data = bytearray()
    offsets = []
    for name in names:
        offsets.append(len(data))
        data.extend(encode(catalog[name]))
    literal = "".join(f"\\x{byte:02x}" for byte in data)
    # Catalog enumeration historically sorts filenames, including the suffix.
    public = sorted(names, key=lambda name: name + ".svg")
    return "\n".join([
        "// Generated by scripts/gen_icons.py.", "",
        "pub fn icon_names() -> Array[String] {", "  [",
        *[f"    {json.dumps(name)}," for name in public], "  ]", "}", "",
        "let lookup_names : ImmArray[String] = [",
        *[f"  {json.dumps(name)}," for name in names], "]", "",
        "let record_offsets : ImmArray[Int] = [",
        *[f"  {offset}," for offset in offsets], "]", "",
        f'fn geometry() -> String {{ "{literal}" }}', "",
    ])


def generate():
    files = sorted((ROOT / "svg").glob("*.svg"))
    # Keep regeneration from silently dropping catalog entries whose SVG
    # masters are missing from the source distribution.
    required = {"layers-filled", "moon-filled", "settings-filled", "sliders-filled",
                "sparkles-filled", "sun-filled"}
    missing = required - {file.stem for file in files}
    if missing:
        raise SystemExit("missing SVG masters: " + ", ".join(sorted(missing)))
    return render({file.stem: list(read_layers(file)) for file in files})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="fail if generated data is stale")
    args = parser.parse_args()
    target = ROOT / "src/data.pion"
    result = generate()
    if args.check:
        if result != target.read_text():
            raise SystemExit("regenerate src/data.pion")
    else:
        target.write_text(result)
