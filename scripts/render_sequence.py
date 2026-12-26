#!/usr/bin/env python3
"""Render frames of a stage with the gallery's settings, and make a video of them.

Run it through render_sequence.bat, which sets up the OpenUSD environment. Every
frame is a render of its own, as a gallery image is: it is refused if it was not
denoised or holds a sample that is not finite. Frames already there are kept, so a
sequence that was stopped goes on where it was when the same command is given again.

  build/sequences/<name>/linear/<name>.0001.exr    the renders, scene-linear
  build/sequences/<name>/display/<name>.0001.png   what the video is made of
  build/sequences/<name>/<name>.mp4                H.264

ffmpeg is found on PATH, or named by --ffmpeg or the FFMPEG variable.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def tool(name):
    """One of hdClaude's programs, from where render_gallery.ps1 takes it."""
    folders = [os.path.join(ROOT, "build", "dev", "tools")]
    if os.environ.get("USDEXTRA"):
        folders.insert(0, os.path.join(os.environ["USDEXTRA"], "bin"))
    for folder in folders:
        path = os.path.join(folder, name + ".exe")
        if os.path.exists(path):
            return path
    raise SystemExit(f"{name} was not found. Run compile.bat first; looked in {folders}")


def settings_of(arguments):
    """What render_gallery.ps1 renders with."""
    settings = {
        "HDCLAUDE_SAMPLES_PER_PIXEL": arguments.samples,
        "HDCLAUDE_SAMPLES_PER_FRAME": 32,
        "HDCLAUDE_MAX_BOUNCES": arguments.bounces,
        "HDCLAUDE_SUBDIVISION_LEVEL": arguments.subdivision,
        "HDCLAUDE_UP_AXIS": arguments.up_axis,
        "HDCLAUDE_LIGHT_GEOMETRY": 1,
        "HDCLAUDE_TEXTURE_COMPRESSION": 0,
        "HDCLAUDE_FALLBACK_LIGHTING": "sunSky",
        "HDCLAUDE_DENOISER": "oidn",
        "HDCLAUDE_DENOISER_START": 0,
    }
    if arguments.meniscus:
        settings["HDCLAUDE_MENISCUS_HEIGHT"] = arguments.meniscus
    return {key: str(value) for key, value in settings.items()}


def render(arguments, settings, frame, linear, log):
    """One frame, to `linear`."""
    pattern = linear.replace(f".{frame:04d}.", ".####.")
    report = linear + ".stats"
    if os.path.exists(report):
        os.remove(report)
    # Another render's setting left in the environment is not this one's.
    environment = {key: value for key, value in os.environ.items()
                   if not key.startswith("HDCLAUDE_MENISCUS")}
    environment.update(settings, HDCLAUDE_STATS_REPORT=report)
    command = ["cmd", "/c", os.path.join(ROOT, "render_claude.bat"),
               "--imageWidth", str(arguments.width), "--frames", str(frame),
               "--camera", arguments.camera, os.path.abspath(arguments.stage), pattern]
    code = subprocess.run(command, cwd=ROOT, env=environment, stdout=log, stderr=log).returncode
    if code or not os.path.exists(linear):
        raise SystemExit(f"frame {frame} did not render (exit code {code}); see {log.name}")
    with open(report, encoding="utf-8") as lines:
        stats = dict(line.split(None, 1) for line in lines if len(line.split(None, 1)) == 2)
    if int(stats.get("denoisedFrames", 0)) < 1 or int(stats.get("nonFiniteSamples", 1)) > 0:
        os.replace(linear, linear + ".rejected")
        raise SystemExit(f"frame {frame} was not denoised, or holds samples that are not "
                         f"finite; see {linear}.rejected and {log.name}")


def main():
    parser = argparse.ArgumentParser(description="Render a sequence and make a video of it.")
    parser.add_argument("stage")
    parser.add_argument("name")
    parser.add_argument("--camera", required=True)
    parser.add_argument("--frames", required=True, help="first:last")
    parser.add_argument("--width", type=int, default=1024)
    parser.add_argument("--samples", type=int, default=1024)
    parser.add_argument("--bounces", type=int, default=32)
    parser.add_argument("--subdivision", type=int, default=2)
    parser.add_argument("--up-axis", choices=("Y", "Z"), default="Y")
    parser.add_argument("--meniscus", type=float, default=0.0, help="millimetres")
    parser.add_argument("--fps", type=int, default=24)
    parser.add_argument("--crf", type=int, default=12, help="H.264 quality; lower is better")
    parser.add_argument("--loops", type=int, default=1,
                        help="times the video runs through the frames")
    parser.add_argument("--ffmpeg", default=os.environ.get("FFMPEG") or "ffmpeg")
    arguments = parser.parse_args()
    first, last = map(int, arguments.frames.split(":"))
    ffmpeg = shutil.which(arguments.ffmpeg)
    if not ffmpeg:
        raise SystemExit("ffmpeg was not found: name it with --ffmpeg")

    folder = os.path.join(ROOT, "build", "sequences", arguments.name)
    for part in ("linear", "display"):
        os.makedirs(os.path.join(folder, part), exist_ok=True)
    settings = settings_of(arguments)
    # Frames of two different renders must not end up in one video.
    record = dict(settings, stage=os.path.abspath(arguments.stage),
                  camera=arguments.camera, width=arguments.width)
    record_path = os.path.join(folder, "settings.json")
    if os.path.exists(record_path):
        with open(record_path, encoding="utf-8") as file:
            if json.load(file) != record:
                raise SystemExit(f"{folder} holds frames rendered with other settings; "
                                 "give this sequence another name")
    with open(record_path, "w", encoding="utf-8") as file:
        json.dump(record, file, indent=2)

    transform, difference = tool("hdClaudeDisplayTransform"), tool("hdClaudeImageDiff")
    with open(os.path.join(folder, "render.log"), "a", encoding="utf-8") as log:
        for frame in range(first, last + 1):
            linear = os.path.join(folder, "linear", f"{arguments.name}.{frame:04d}.exr")
            display = os.path.join(folder, "display", f"{arguments.name}.{frame:04d}.png")
            if os.path.exists(display):
                continue
            started = time.time()
            render(arguments, settings, frame, linear, log)
            log.flush()
            subprocess.run([difference, "--scan", linear], check=True, stdout=log, stderr=log)
            # Under another name until it is whole: the PNG is what says a frame is done.
            partial = display[:-4] + ".partial.png"
            subprocess.run([transform, linear, partial], check=True, stdout=log, stderr=log)
            os.replace(partial, display)
            print(f"frame {frame} of {first}:{last}, {time.time() - started:.0f} s", flush=True)

    video = os.path.join(folder, arguments.name + ".mp4")
    # BT.709 and 4:2:0 is what every player decodes. The PNGs are sRGB.
    subprocess.run(
        [ffmpeg, "-y", "-hide_banner", "-loglevel", "warning",
         "-stream_loop", str(arguments.loops - 1),
         "-framerate", str(arguments.fps), "-start_number", str(first),
         "-i", os.path.join(folder, "display", arguments.name + ".%04d.png"),
         "-frames:v", str((last - first + 1) * arguments.loops),
         "-vf", "scale=out_color_matrix=bt709:out_range=tv:flags=accurate_rnd+full_chroma_int,"
                "format=yuv420p",
         "-c:v", "libx264", "-preset", "veryslow", "-crf", str(arguments.crf),
         "-colorspace", "bt709", "-color_primaries", "bt709",
         "-color_trc", "iec61966-2-1", "-color_range", "tv",
         "-movflags", "+faststart", video], check=True)
    print(video)


if __name__ == "__main__":
    main()
