#!/usr/bin/env python3
"""The next YouTube video doesn't start behind an open menu or keyboard. A pretend YouTube with two short videos (ffmpeg makes them).
Build first: make -f desktop.mk -f tools/tests/end_card.mk BUILD=build-desktop end-card-tests"""
import http.server, json, os, re, subprocess, sys, tempfile, threading
from pathlib import Path

root = Path(__file__).resolve().parents[2]
build = os.environ.get("BUILD", "build-desktop")
folder = Path(tempfile.mkdtemp(prefix="end-card-"))
subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=24", "-t", "3", "-c:v", "libx264", "-pix_fmt", "yuv420p",
                "-g", "12", "-movflags", "+faststart", str(folder / "video.mp4")], check=True)
subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000", "-t", "3", "-c:a", "aac",
                "-movflags", "+faststart", str(folder / "audio.m4a")], check=True)


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):  # the files, in the ranges asked for
        path = folder / self.path.split("?")[0].strip("/")
        if not path.is_file():
            self.send_error(404)
            return
        data = path.read_bytes()
        m = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        a, b = (int(m[1]), min(int(m[2] or len(data) - 1), len(data) - 1)) if m else (0, len(data) - 1)
        self.send_response(206 if m else 200)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Accept-Ranges", "bytes")
        if m:
            self.send_header("Content-Range", f"bytes {a}-{b}/{len(data)}")
        self.send_header("Content-Length", str(b - a + 1))
        self.end_headers()
        try:
            self.wfile.write(data[a:b + 1])
        except OSError:
            pass

    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        url = f"http://127.0.0.1:{self.server.server_port}/"
        if "player" in self.path:
            answer = {"responseContext": {"visitorData": "visitor"}, "playabilityStatus": {"status": "OK"},
                      "videoDetails": {"title": "t", "author": "a", "channelId": "c", "lengthSeconds": "3"},
                      "streamingData": {"adaptiveFormats": [
                          {"itag": 134, "url": url + "video.mp4?itag=134", "mimeType": 'video/mp4; codecs="avc1.4d401f"', "bitrate": 200000,
                           "averageBitrate": 200000, "width": 320, "height": 180, "fps": 24, "contentLength": str((folder / "video.mp4").stat().st_size)},
                          {"itag": 140, "url": url + "audio.m4a?itag=140", "mimeType": 'audio/mp4; codecs="mp4a.40.2"', "bitrate": 128000,
                           "averageBitrate": 128000, "contentLength": str((folder / "audio.m4a").stat().st_size), "audioSampleRate": "48000", "audioChannels": 1}]}}
        elif "next" in self.path:
            answer = {"contents": {"twoColumnWatchNextResults": {"secondaryResults": {"items": [
                {"videoRenderer": {"videoId": "secondvideo", "title": {"simpleText": "The second"}, "lengthText": {"simpleText": "0:03"}}}]}}}}
        else:
            answer = {}
        body = json.dumps(answer).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
data = folder / "data"
data.mkdir()
(data / "coffeeflix.json").write_text(json.dumps({"version": 2, "settings": {"yt_sponsorblock": False, "yt_ryd": False}}))
p = subprocess.run([str(root / build / "end-card-test")], cwd=root, text=True, capture_output=True, timeout=110,
                   env=dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", COFFEEFLIX_DATA=str(data), COFFEEFLIX_CONTENT=str(root / "content"),
                            https_proxy="http://127.0.0.1:9",  # nothing leaves this computer (the thumbnails of the made-up ids)
                            COFFEEFLIX_YT_API=f"http://127.0.0.1:{server.server_port}/youtubei/v1/"))
print("\n".join(l for l in p.stdout.splitlines() if l.startswith(("PASS", "FAIL"))))
if p.returncode:
    print((p.stdout + p.stderr)[-3000:])
sys.exit(p.returncode)
