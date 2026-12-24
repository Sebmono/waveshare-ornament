#!/usr/bin/env python3
"""The Mac side of the ornament's Wi-Fi sync.

Keeps a folder of source videos (the inbox) converted and published for the ornament:

    ~/Ornament/inbox/          drop videos here (or share them from your phone)
    ~/Ornament/site/videos/    converted .mjpeg clips
    ~/Ornament/site/manifest.json

and runs two HTTP servers:

  * the LAN server (default port 8765, all interfaces) is read-only. The ornament fetches
    manifest.json and the clips from it.
  * the app server (default port 8766, localhost only) is the phone web app: an upload page,
    an Android share target, and a list of clips with remove buttons. Put it behind
    `tailscale serve` so only your own devices reach it. It is never exposed on the LAN.

Removing a video from the inbox removes its clip from the manifest, and the ornament then
deletes it from its card.

Settings come from the environment or a .env file next to the repo (see .env.example).
Standard library only. Needs ffmpeg on PATH.
"""
import argparse
import hashlib
import html
import json
import os
import struct
import sys
import threading
import time
import urllib.parse
import zlib
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parent))
import convert  # noqa: E402

REPO = Path(__file__).resolve().parent.parent
MANIFEST_VERSION = 1
UPLOAD_CHUNK = 256 * 1024


def load_settings():
    env = dict(os.environ)
    env_file = REPO / ".env"
    if env_file.exists():
        for line in env_file.read_text().splitlines():
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                key, value = line.split("=", 1)
                env.setdefault(key.strip(), value.strip().strip('"').strip("'"))
    home = Path(env.get("ORNAMENT_HOME", "~/Ornament")).expanduser()
    return SimpleNamespace(
        home=home,
        inbox=home / "inbox",
        site=home / "site",
        videos=home / "site" / "videos",
        manifest=home / "site" / "manifest.json",
        state=home / "state.json",
        lan_port=int(env.get("ORNAMENT_LAN_PORT", "8765")),
        app_port=int(env.get("ORNAMENT_APP_PORT", "8766")),
        max_gb=float(env.get("ORNAMENT_MAX_GB", "24")),
        max_seconds=float(env.get("ORNAMENT_MAX_SECONDS", str(convert.DEFAULT_MAX_SECONDS))),
        fps=int(env.get("ORNAMENT_FPS", str(convert.DEFAULT_FPS))),
        quality=int(env.get("ORNAMENT_QUALITY", str(convert.DEFAULT_QUALITY))),
        size=int(env.get("ORNAMENT_SIZE", str(convert.DEFAULT_SIZE))),
        scan_seconds=float(env.get("ORNAMENT_SCAN_SECONDS", "20")),
    )


def log(message):
    print(f"{datetime.now().strftime('%H:%M:%S')} {message}", flush=True)


# ---------------------------------------------------------------------------------------------
# Publishing: inbox -> converted clips -> manifest
# ---------------------------------------------------------------------------------------------

class Publisher:
    def __init__(self, settings):
        self.s = settings
        self.lock = threading.Lock()
        self.wake = threading.Event()
        self.tonemap = convert.has_filter("zscale") and convert.has_filter("tonemap")
        # Remembers each clip's hash so unchanged clips are not re-read every pass.
        self.state = {}
        if settings.state.exists():
            try:
                self.state = json.loads(settings.state.read_text())
            except ValueError:
                self.state = {}
        self.failed = {}  # source name -> mtime of the version that failed to convert

    def sources(self):
        return sorted(
            (
                p for p in self.s.inbox.iterdir()
                if p.is_file() and not p.name.startswith(".")
                and p.suffix.lower() in convert.VIDEO_EXTENSIONS
            ),
            key=lambda p: p.stat().st_mtime,
            reverse=True,  # newest first, so the newest survive the storage cap
        )

    def clip_name(self, source):
        return f"{source.stem}.{self.s.fps}fps.mjpeg"

    def run_once(self):
        with self.lock:
            return self._run_once()

    def _run_once(self):
        s = self.s
        args = SimpleNamespace(
            size=s.size, fps=s.fps, quality=s.quality, max_seconds=s.max_seconds,
            start=0.0, no_mask=False,
        )
        now = time.time()
        wanted = {}
        for source in self.sources():
            stat = source.stat()
            # A file still being uploaded or copied keeps changing; wait until it settles.
            if now - stat.st_mtime < 3:
                self.wake.set()
                continue
            name = self.clip_name(source)
            clip = s.videos / name
            if self.failed.get(source.name) == stat.st_mtime:
                continue
            if not clip.exists() or clip.stat().st_mtime < stat.st_mtime:
                log(f"converting {source.name}")
                partial = s.videos / (name + ".tmp")
                result = convert.convert(source, partial, args, self.tonemap)
                if result is None:
                    self.failed[source.name] = stat.st_mtime
                    continue
                partial.replace(clip)
                log(f"  -> {name}: {result['frames']} frames, {result['bytes'] / 1e6:.1f} MB")
            wanted[name] = source

        # Drop clips whose source left the inbox.
        for clip in s.videos.glob("*.mjpeg"):
            if clip.name not in wanted:
                log(f"removing {clip.name}")
                clip.unlink()

        clips = []
        total = 0
        cap = int(s.max_gb * 1e9)
        new_state = {}
        for name in wanted:
            clip = s.videos / name
            stat = clip.stat()
            if total + stat.st_size > cap:
                continue
            key = f"{stat.st_size}:{stat.st_mtime_ns}"
            cached = self.state.get(name)
            if cached and cached.get("key") == key:
                digest = cached["sha256"]
            else:
                sha = hashlib.sha256()
                with clip.open("rb") as handle:
                    for block in iter(lambda: handle.read(1 << 20), b""):
                        sha.update(block)
                digest = sha.hexdigest()
            new_state[name] = {"key": key, "sha256": digest}
            total += stat.st_size
            clips.append({"name": name, "size": stat.st_size, "sha256": digest})

        manifest = {"version": MANIFEST_VERSION, "clips": clips}
        old = None
        if s.manifest.exists():
            try:
                old = json.loads(s.manifest.read_text())
            except ValueError:
                old = None
        if old is None or old.get("clips") != clips:
            manifest["generated"] = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
            partial = s.manifest.with_suffix(".tmp")
            partial.write_text(json.dumps(manifest, indent=1))
            partial.replace(s.manifest)
            log(f"manifest: {len(clips)} clips, {total / 1e6:.1f} MB")
        if new_state != self.state:
            self.state = new_state
            s.state.write_text(json.dumps(new_state))
        return len(clips)

    def loop(self):
        while True:
            try:
                self.run_once()
            except Exception as error:  # keep the daemon alive through one bad pass
                log(f"publish error: {error}")
            self.wake.wait(self.s.scan_seconds)
            self.wake.clear()


# ---------------------------------------------------------------------------------------------
# HTTP
# ---------------------------------------------------------------------------------------------

def safe_name(raw):
    """Reduces an uploaded file name to a plain file name with a video extension."""
    name = os.path.basename(raw.replace("\\", "/")).strip().lstrip(".")
    name = "".join(c for c in name if c.isalnum() or c in " ._-()").strip()
    if not name or Path(name).suffix.lower() not in convert.VIDEO_EXTENSIONS:
        return None
    return name[:150]


def png(size, pixel):
    """A tiny PNG encoder, so the app icons need no image files in the repo."""
    rows = b""
    for y in range(size):
        rows += b"\x00" + b"".join(bytes(pixel(x, y)) for x in range(size))

    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body))

    header = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b"")


def icon(size):
    center = (size - 1) / 2

    def pixel(x, y):
        dx, dy = x - center, y - center
        distance = (dx * dx + dy * dy) ** 0.5
        if distance < size * 0.34:  # the ornament: a red ball with a highlight
            glow = max(0.0, 1 - ((dx + size * 0.1) ** 2 + (dy + size * 0.12) ** 2) ** 0.5 / (size * 0.3))
            return (int(190 + 60 * glow), int(30 + 150 * glow), int(45 + 120 * glow), 255)
        if abs(dx) < size * 0.05 and -size * 0.44 < dy < -size * 0.32:  # the cap
            return (212, 175, 55, 255)
        return (16, 42, 28, 255)  # dark green background

    return png(size, pixel)


PAGE = """<!doctype html>
<html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Ornament</title>
<link rel="manifest" href="/app.webmanifest">
<meta name="theme-color" content="#102a1c">
<style>
 body{font:16px system-ui,sans-serif;margin:0;background:#102a1c;color:#f2efe6}
 main{max-width:34rem;margin:0 auto;padding:1.25rem}
 h1{font-size:1.4rem;margin:.2rem 0 1rem}
 .card{background:#1b3a29;border-radius:12px;padding:1rem;margin-bottom:1rem}
 button,.pick{font:inherit;border:0;border-radius:8px;padding:.6rem 1rem;background:#c8323c;color:#fff}
 button.quiet{background:#2c5440;padding:.35rem .7rem}
 ul{list-style:none;padding:0;margin:0}
 li{display:flex;justify-content:space-between;align-items:center;gap:.5rem;padding:.45rem 0;border-top:1px solid #2c5440}
 li:first-child{border-top:0}
 .name{overflow-wrap:anywhere}
 .note{color:#b9c9bd;font-size:.9rem}
 .flash{background:#2c5440;border-radius:8px;padding:.6rem .8rem;margin-bottom:1rem}
</style></head><body><main>
<h1>Ornament</h1>
{flash}
<div class="card">
 <form method="post" action="/upload" enctype="multipart/form-data">
  <p><input type="file" name="videos" accept="video/*" multiple required></p>
  <button type="submit">Add videos</button>
 </form>
 <p class="note">Or share videos to "Ornament" from your photos app once this page is installed.</p>
</div>
<div class="card">
 <p><strong>{count} in rotation</strong> <span class="note">{detail}</span></p>
 <ul>{rows}</ul>
</div>
</main>
<script>if ('serviceWorker' in navigator) navigator.serviceWorker.register('/sw.js');</script>
</body></html>"""

WEB_MANIFEST = {
    "name": "Ornament",
    "short_name": "Ornament",
    "start_url": "/",
    "scope": "/",
    "display": "standalone",
    "background_color": "#102a1c",
    "theme_color": "#102a1c",
    "icons": [
        {"src": "/icon-192.png", "sizes": "192x192", "type": "image/png"},
        {"src": "/icon-512.png", "sizes": "512x512", "type": "image/png"},
    ],
    "share_target": {
        "action": "/share",
        "method": "POST",
        "enctype": "multipart/form-data",
        "params": {"files": [{"name": "videos", "accept": ["video/*", ".mp4", ".mov", ".m4v", ".webm", ".3gp", ".mkv"]}]},
    },
}

# The service worker does nothing but exist; Chrome wants one before it offers to install.
SERVICE_WORKER = "self.addEventListener('fetch', () => {});\n"


class MultipartSaver:
    """Streams a multipart/form-data body to disk, one part at a time.

    Videos are too large to hold in memory, so the body is scanned for the boundary as it
    arrives, and file parts are written straight to a temp file in the inbox.
    """

    def __init__(self, stream, length, boundary, inbox):
        self.stream = stream
        self.remaining = length
        self.delimiter = b"\r\n--" + boundary
        self.buffer = b"\r\n"  # lets the first boundary match the same pattern as the rest
        self.inbox = inbox
        self.saved = []
        self.rejected = []

    def _fill(self):
        if self.remaining <= 0:
            return False
        block = self.stream.read(min(UPLOAD_CHUNK, self.remaining))
        if not block:
            self.remaining = 0
            return False
        self.remaining -= len(block)
        self.buffer += block
        return True

    def _read_until(self, marker, sink=None):
        """Consumes up to and including `marker`. Bytes before it go to `sink`."""
        keep = len(marker) - 1
        while True:
            index = self.buffer.find(marker)
            if index >= 0:
                if sink:
                    sink(self.buffer[:index])
                self.buffer = self.buffer[index + len(marker):]
                return True
            if len(self.buffer) > keep:
                if sink:
                    sink(self.buffer[:-keep])
                self.buffer = self.buffer[-keep:]
            if not self._fill():
                return False

    def run(self):
        if not self._read_until(self.delimiter):
            return
        while True:
            while len(self.buffer) < 2 and self._fill():
                pass
            if self.buffer[:2] == b"--":
                return  # closing boundary
            headers = bytearray()
            if not self._read_until(b"\r\n\r\n", headers.extend):
                return
            filename = None
            for line in bytes(headers).decode("utf-8", "replace").split("\r\n"):
                if line.lower().startswith("content-disposition:"):
                    for part in line.split(";"):
                        part = part.strip()
                        if part.startswith("filename="):
                            filename = part[len("filename="):].strip('"')
                        elif part.startswith("filename*="):
                            filename = urllib.parse.unquote(part.split("''", 1)[-1])
            name = safe_name(filename) if filename else None
            if name is None:
                if filename:
                    self.rejected.append(filename)
                if not self._read_until(self.delimiter):
                    return
                continue
            partial = self.inbox / f".upload-{os.getpid()}-{threading.get_ident()}-{len(self.saved)}"
            with partial.open("wb") as handle:
                complete = self._read_until(self.delimiter, handle.write)
            if not complete or partial.stat().st_size == 0:
                partial.unlink(missing_ok=True)
                return
            target = self.inbox / name
            counter = 1
            while target.exists():
                target = self.inbox / f"{Path(name).stem}-{counter}{Path(name).suffix}"
                counter += 1
            partial.replace(target)
            self.saved.append(target.name)


class Handler(BaseHTTPRequestHandler):
    server_version = "ornamentd"
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        if self.command != "GET" or self.path.startswith("/videos/") or self.path == "/manifest.json":
            log(f"{self.client_address[0]} {fmt % args}")

    @property
    def app(self):
        return self.server.is_app

    @property
    def s(self):
        return self.server.settings

    def send_bytes(self, body, content_type, status=200, cache=False):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "max-age=86400" if cache else "no-store")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def send_file(self, path, content_type):
        try:
            size = path.stat().st_size
            handle = path.open("rb")
        except OSError:
            self.send_bytes(b"not found\n", "text/plain", 404)
            return
        with handle:
            self.send_response(200)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(size))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            if self.command == "HEAD":
                return
            while True:
                block = handle.read(UPLOAD_CHUNK)
                if not block:
                    break
                self.wfile.write(block)

    def redirect(self, message=""):
        location = "/" + ("?m=" + urllib.parse.quote(message) if message else "")
        self.send_response(303)
        self.send_header("Location", location)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        path = urllib.parse.unquote(url.path)
        if path == "/manifest.json":
            return self.send_file(self.s.manifest, "application/json")
        if path.startswith("/videos/"):
            name = path[len("/videos/"):]
            if "/" in name or name.startswith(".") or not name.endswith(".mjpeg"):
                return self.send_bytes(b"not found\n", "text/plain", 404)
            return self.send_file(self.s.videos / name, "application/octet-stream")
        if not self.app:
            return self.send_bytes(b"not found\n", "text/plain", 404)

        if path == "/":
            query = urllib.parse.parse_qs(url.query)
            return self.send_bytes(self.page(query.get("m", [""])[0]).encode(), "text/html; charset=utf-8")
        if path == "/app.webmanifest":
            return self.send_bytes(json.dumps(WEB_MANIFEST).encode(), "application/manifest+json")
        if path == "/sw.js":
            return self.send_bytes(SERVICE_WORKER.encode(), "text/javascript")
        if path in ("/icon-192.png", "/icon-512.png"):
            return self.send_bytes(self.server.icons[path], "image/png", cache=True)
        self.send_bytes(b"not found\n", "text/plain", 404)

    def do_POST(self):
        if not self.app:
            return self.send_bytes(b"not found\n", "text/plain", 404)
        path = urllib.parse.urlsplit(self.path).path
        length = int(self.headers.get("Content-Length", "0") or 0)
        if path in ("/upload", "/share"):
            content_type = self.headers.get("Content-Type", "")
            boundary = None
            for part in content_type.split(";"):
                part = part.strip()
                if part.startswith("boundary="):
                    boundary = part[len("boundary="):].strip('"')
            if "multipart/form-data" not in content_type or not boundary or length <= 0:
                self.rfile.read(length)
                return self.redirect("Nothing was uploaded.")
            saver = MultipartSaver(self.rfile, length, boundary.encode(), self.s.inbox)
            saver.run()
            while saver.remaining > 0 and saver._fill():  # drain whatever is left
                saver.buffer = b""
            self.server.publisher.wake.set()
            for name in saver.saved:
                log(f"received {name}")
            message = f"Added {len(saver.saved)} video{'s' if len(saver.saved) != 1 else ''}."
            if not saver.saved:
                message = "No videos were added."
            if saver.rejected:
                message += f" Skipped {len(saver.rejected)} that are not videos."
            return self.redirect(message)
        if path == "/remove":
            form = urllib.parse.parse_qs(self.rfile.read(length).decode("utf-8", "replace"))
            name = form.get("name", [""])[0]
            target = self.s.inbox / os.path.basename(name)
            if name and not name.startswith(".") and target.is_file():
                target.unlink()
                log(f"removed {target.name}")
                self.server.publisher.wake.set()
                return self.redirect(f"Removed {target.name}.")
            return self.redirect("That video is no longer there.")
        self.rfile.read(length)
        self.send_bytes(b"not found\n", "text/plain", 404)

    def page(self, flash):
        publisher = self.server.publisher
        sources = publisher.sources()
        rows = []
        waiting = 0
        for source in sources:
            ready = (self.s.videos / publisher.clip_name(source)).exists()
            waiting += 0 if ready else 1
            note = "" if ready else ' <span class="note">(converting)</span>'
            rows.append(
                f'<li><span class="name">{html.escape(source.name)}{note}</span>'
                f'<form method="post" action="/remove"><input type="hidden" name="name" '
                f'value="{html.escape(source.name, quote=True)}"><button class="quiet">Remove</button></form></li>'
            )
        detail = f"{waiting} still converting" if waiting else ""
        return (
            PAGE.replace("{flash}", f'<div class="flash">{html.escape(flash)}</div>' if flash else "")
            .replace("{count}", str(len(sources)))
            .replace("{detail}", detail)
            .replace("{rows}", "".join(rows) or '<li class="note">No videos yet.</li>')
        )


def serve(settings, publisher, host, port, is_app):
    server = ThreadingHTTPServer((host, port), Handler)
    server.daemon_threads = True
    server.settings = settings
    server.publisher = publisher
    server.is_app = is_app
    server.icons = {"/icon-192.png": icon(192), "/icon-512.png": icon(512)} if is_app else {}
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def main():
    parser = argparse.ArgumentParser(description="Publish ornament clips and serve them.")
    parser.add_argument("--once", action="store_true", help="convert and write the manifest, then exit")
    args = parser.parse_args()

    settings = load_settings()
    for folder in (settings.inbox, settings.videos):
        folder.mkdir(parents=True, exist_ok=True)
    publisher = Publisher(settings)
    if args.once:
        count = publisher.run_once()
        print(f"{count} clips in {settings.manifest}")
        return

    serve(settings, publisher, "0.0.0.0", settings.lan_port, is_app=False)
    serve(settings, publisher, "127.0.0.1", settings.app_port, is_app=True)
    log(f"inbox: {settings.inbox}")
    log(f"ornament (LAN, read-only): http://<this-mac>.local:{settings.lan_port}/manifest.json")
    log(f"phone app (localhost only): http://127.0.0.1:{settings.app_port}/")
    try:
        publisher.loop()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
