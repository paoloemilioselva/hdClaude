"""hdClaudeImageDiff refuses what it cannot compare.

Every other test that compares renders trusts this tool's exit status, so the
tool itself is tested on images whose difference is known:

  identical             passes
  0.50 against 0.52     fails, on an RMS of 0.02 against a limit of 0.01
  the same, with one NaN or infinity in the baseline   fails, and says where
  the same, with one in the candidate                  fails, and says where
  identical but for the one bad pixel, either side     fails, and says where

A NaN in the baseline used to pass anything: the sum it entered became NaN, and
a NaN is over no limit.

Usage: python image_diff.py <output directory>
Runs in the OpenUSD environment, like exr_textures.py.
"""

import os
import struct
import subprocess
import sys

WIDTH, HEIGHT = 64, 32
# Not the first pixel, so the position reported is one that was looked for.
BAD = (5, 3)


def attribute(name, kind, data):
    return (name.encode() + b"\0" + kind.encode() + b"\0" +
            struct.pack("<i", len(data)) + data)


def write_exr(path, value, bad=None):
    """A constant grey image in 32-bit floats, scanline, uncompressed, with
    `bad` in every channel of one pixel."""
    channels = b"".join(name + b"\0" + struct.pack("<iB3xii", 2, 0, 1, 1)
                        for name in (b"B", b"G", b"R")) + b"\0"
    box = struct.pack("<4i", 0, 0, WIDTH - 1, HEIGHT - 1)
    head = b"\x76\x2f\x31\x01" + struct.pack("<I", 2) + b"".join([
        attribute("channels", "chlist", channels),
        attribute("compression", "compression", b"\x00"),
        attribute("dataWindow", "box2i", box),
        attribute("displayWindow", "box2i", box),
        attribute("lineOrder", "lineOrder", b"\x00"),
        attribute("pixelAspectRatio", "float", struct.pack("<f", 1.0)),
        attribute("screenWindowCenter", "v2f", struct.pack("<2f", 0.0, 0.0)),
        attribute("screenWindowWidth", "float", struct.pack("<f", 1.0)),
    ]) + b"\0"
    offset = len(head) + 8 * HEIGHT
    table = b""
    lines = b""
    for y in range(HEIGHT):
        row = [bad if bad is not None and (x, y) == BAD else value
               for x in range(WIDTH)]
        data = struct.pack("<%df" % WIDTH, *row) * 3
        chunk = struct.pack("<2i", y, len(data)) + data
        table += struct.pack("<Q", offset + len(lines))
        lines += chunk
    with open(path, "wb") as out:
        out.write(head + table + lines)
    return path


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    os.makedirs(out, exist_ok=True)
    tool = os.environ["HDCLAUDE_IMAGE_DIFF"]
    failures = []

    def image(name, value, bad=None):
        return write_exr(os.path.join(out, name + ".exr"), value, bad)

    def compare(label, baseline, candidate, passes, says=()):
        result = subprocess.run([tool, baseline, candidate],
                                capture_output=True, text=True)
        text = result.stdout + result.stderr
        ok = (result.returncode == (0 if passes else 1) and
              all(words in text for words in says))
        print("  %-5s %s: exit %d" % ("ok" if ok else "FAIL", label,
                                       result.returncode))
        if not ok:
            print(text)
            failures.append(label)

    half = image("half", 0.50)
    same = image("half_again", 0.50)
    brighter = image("brighter", 0.52)
    compare("identical images pass", half, same, True)
    compare("a difference of 0.02 fails", half, brighter, False,
            ("rms exceeds its limit",))

    where = "(%d, %d)" % BAD
    for name, value in (("nan", float("nan")), ("inf", float("inf")),
                        ("minus_inf", float("-inf"))):
        bad = image("half_" + name, 0.50, value)
        bad_brighter = image("brighter_" + name, 0.52, value)
        in_baseline = ("non-finite samples in the baseline", where)
        in_candidate = ("non-finite samples in the candidate", where)
        compare(name + " in the baseline does not hide the difference",
                bad, brighter, False, in_baseline + ("rms exceeds its limit",))
        compare(name + " in the candidate does not hide the difference",
                half, bad_brighter, False, in_candidate)
        compare(name + " in the baseline alone fails", bad, half, False,
                in_baseline)
        compare(name + " in the candidate alone fails", half, bad, False,
                in_candidate)

    print("usd image diff: " +
          ("passed" if not failures else "%d failed" % len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
