#!/usr/bin/env python3
"""Convert ordinary videos into MJPEG clips for the ornament.

Each input is center-cropped to a square, scaled to the panel, resampled to a fixed frame
rate, trimmed, and written as a raw MJPEG stream (JPEG frames back to back). The frame rate
goes in the file name, e.g. `beach.15fps.mjpeg`, because raw MJPEG has no header to carry it.

    tools/convert.py ~/Movies/tree-clips -o out/videos
    tools/convert.py a.mov b.mp4 -o /Volumes/ORNAMENT/videos --max-seconds 20

Needs ffmpeg and ffprobe on PATH. Standard library only.
"""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

VIDEO_EXTENSIONS = {".mp4", ".mov", ".m4v", ".mkv", ".avi", ".webm", ".3gp", ".mts", ".gif"}
HDR_TRANSFERS = {"arib-std-b67", "smpte2084"}

# The values the firmware was tuned and measured with.
# The panel is 466 px, but JPEG works in 16 px blocks: 464 = 29 x 16 decodes straight into the
# frame buffer with no partial blocks, about 7% faster than 466. The one-pixel rim stays black.
DEFAULT_SIZE = 464
DEFAULT_FPS = 15
DEFAULT_MAX_SECONDS = 15.0
DEFAULT_QUALITY = 5


def find_inputs(paths):
    found = []
    for raw in paths:
        path = Path(raw).expanduser()
        if path.is_dir():
            found.extend(
                sorted(
                    p
                    for p in path.iterdir()
                    if p.is_file()
                    and p.suffix.lower() in VIDEO_EXTENSIONS
                    and not p.name.startswith(".")
                )
            )
        elif path.is_file():
            found.append(path)
        else:
            sys.exit(f"error: {path} does not exist")
    return found


def probe(path):
    result = subprocess.run(
        [
            "ffprobe", "-v", "error", "-select_streams", "v:0",
            "-show_entries", "stream=width,height,color_transfer:format=duration",
            "-of", "json", str(path),
        ],
        capture_output=True, text=True,
    )
    if result.returncode != 0:
        return None
    info = json.loads(result.stdout or "{}")
    streams = info.get("streams") or []
    if not streams:
        return None
    stream = streams[0]
    try:
        duration = float(info.get("format", {}).get("duration", 0) or 0)
    except ValueError:
        duration = 0.0
    return {
        "width": stream.get("width"),
        "height": stream.get("height"),
        "hdr": stream.get("color_transfer") in HDR_TRANSFERS,
        "hlg": stream.get("color_transfer") == "arib-std-b67",
        "duration": duration,
    }


def has_filter(name):
    result = subprocess.run(["ffmpeg", "-hide_banner", "-filters"], capture_output=True, text=True)
    return any(line.split()[1:2] == [name] for line in result.stdout.splitlines() if line.strip())


def build_filter(size, fps, info, tonemap_available, mask):
    steps = []
    if info["hdr"] and tonemap_available:
        # Phone HDR (HLG / PQ) looks washed out unless it is tone-mapped down to SDR.
        steps += [
            "zscale=t=linear:npl=100", "format=gbrpf32le", "zscale=p=bt709",
            "tonemap=tonemap=hable:desat=0", "zscale=t=bt709:m=bt709:r=pc",
        ]
    elif info["hlg"]:
        # Without zscale: HLG is built to be watchable as SDR, so keep its tone curve and only
        # convert the wide BT.2020 colors to BT.709. That restores the saturation.
        steps.append(
            "colorspace=iprimaries=bt2020:ispace=bt2020ncl:itrc=bt2020-10:irange=tv"
            ":all=bt709:format=yuv420p"
        )
    steps += [
        "crop='min(iw,ih)':'min(iw,ih)'",
        f"scale={size}:{size}:flags=lanczos",
        f"fps={fps}",
        "format=yuvj420p",
    ]
    if mask:
        # Only the inscribed circle is visible. Blacking out the corners makes every frame
        # smaller and faster to decode. The radius keeps a few pixels of margin.
        center = (size - 1) / 2
        radius = size / 2 + 3
        inside_luma = f"lte(hypot(X-{center},Y-{center}),{radius})"
        inside_chroma = f"lte(hypot(X*2+0.5-{center},Y*2+0.5-{center}),{radius})"
        steps.append(
            f"geq=lum='if({inside_luma},lum(X,Y),0)'"
            f":cb='if({inside_chroma},cb(X,Y),128)'"
            f":cr='if({inside_chroma},cr(X,Y),128)'"
        )
    return ",".join(steps)


def convert(src, dst, args, tonemap_available):
    info = probe(src)
    if info is None:
        print(f"  skip {src.name}: no video stream")
        return None
    if info["hdr"] and not info["hlg"] and not tonemap_available:
        print(f"  note {src.name}: PQ HDR source, but this ffmpeg lacks zscale; colors may look flat")

    command = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y"]
    if args.start > 0:
        command += ["-ss", f"{args.start}"]
    command += ["-i", str(src)]
    if args.max_seconds > 0:
        command += ["-t", f"{args.max_seconds}"]
    command += [
        "-vf", build_filter(args.size, args.fps, info, tonemap_available, not args.no_mask),
        "-an", "-c:v", "mjpeg", "-q:v", str(args.quality), "-huffman", "optimal",
        "-f", "mjpeg", str(dst),
    ]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        dst.unlink(missing_ok=True)
        print(f"  FAILED {src.name}: {result.stderr.strip().splitlines()[-1:] or 'ffmpeg error'}")
        return None

    data = dst.read_bytes()
    frames = data.count(b"\xff\xd8\xff")
    if frames == 0:
        dst.unlink(missing_ok=True)
        print(f"  FAILED {src.name}: ffmpeg wrote no frames")
        return None
    return {"frames": frames, "bytes": len(data)}


def main():
    parser = argparse.ArgumentParser(
        description="Convert videos to MJPEG clips for the ornament.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("inputs", nargs="+", help="video files, or folders of them")
    parser.add_argument("-o", "--output", default="out/videos", help="folder for the .mjpeg files")
    parser.add_argument("--max-seconds", type=float, default=DEFAULT_MAX_SECONDS,
                        help="trim each clip to this length; 0 keeps the full length")
    parser.add_argument("--start", type=float, default=0.0, help="skip this many seconds first")
    parser.add_argument("--fps", type=int, default=DEFAULT_FPS, help="output frame rate")
    parser.add_argument("--size", type=int, default=DEFAULT_SIZE, help="output width and height")
    parser.add_argument("--quality", type=int, default=DEFAULT_QUALITY,
                        help="JPEG quantizer, 2 (best, largest) to 31 (worst, smallest)")
    parser.add_argument("--no-mask", action="store_true", help="keep the corners instead of blacking them out")
    parser.add_argument("--force", action="store_true", help="re-convert clips that already exist")
    args = parser.parse_args()

    for tool in ("ffmpeg", "ffprobe"):
        if shutil.which(tool) is None:
            sys.exit(f"error: {tool} is not on PATH (brew install ffmpeg)")
    if not 1 <= args.fps <= 60:
        sys.exit("error: --fps must be between 1 and 60")
    if not 2 <= args.quality <= 31:
        sys.exit("error: --quality must be between 2 and 31")

    inputs = find_inputs(args.inputs)
    if not inputs:
        sys.exit("error: no video files found")
    out_dir = Path(args.output).expanduser()
    out_dir.mkdir(parents=True, exist_ok=True)
    tonemap_available = has_filter("zscale") and has_filter("tonemap")

    total_bytes = 0
    done = 0
    for src in inputs:
        dst = out_dir / f"{src.stem}.{args.fps}fps.mjpeg"
        if dst.exists() and not args.force and dst.stat().st_mtime >= src.stat().st_mtime:
            print(f"  have {dst.name}")
            continue
        stats = convert(src, dst, args, tonemap_available)
        if stats is None:
            continue
        done += 1
        total_bytes += stats["bytes"]
        seconds = stats["frames"] / args.fps
        print(
            f"  ok   {dst.name}: {stats['frames']} frames, {seconds:.1f} s, "
            f"{stats['bytes'] / 1e6:.1f} MB, {stats['bytes'] / stats['frames'] / 1024:.0f} KB/frame"
        )
    print(f"{done} converted, {total_bytes / 1e6:.1f} MB, in {out_dir}")


if __name__ == "__main__":
    main()
