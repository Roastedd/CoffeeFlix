#!/usr/bin/env python3
"""A visitor whose files YouTube cuts short after a minute (experiment 52227522) is swapped for another before the video plays,
the good one is kept, and after a refusal in the middle of a video a new one is asked for.
Build first: make -f desktop.mk -f tools/tests/yt_visitor.mk BUILD=build-desktop yt-visitor-tests"""
import http.server, json, os, subprocess, sys, tempfile, threading
from pathlib import Path

root = Path(__file__).resolve().parents[2]
build = os.environ.get("BUILD", "build-desktop")


def run(ids, count, *args):
    """`ids`: what the visitors handed out are called; one with "bad" in it gets files that are cut short."""
    seen, left = [], list(ids)

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_POST(self):
            data = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or "{}")
            client = data["context"]["client"]
            visitor = client.get("visitorData", "")
            assert visitor == self.headers.get("X-Goog-Visitor-Id", ""), "the body and the header name different visitors"
            seen.append((client["clientName"], visitor))
            if not visitor:
                answer = {"responseContext": {"visitorData": left.pop(0)},
                          "playabilityStatus": {"status": "LOGIN_REQUIRED", "reason": "Sign in to confirm you're not a bot"}}
            else:
                fexp = "51565115%2C52227522" if "bad" in visitor else "51565115%2C51565116"
                url = f"http://127.0.0.1/{visitor}?fexp={fexp}&itag="
                answer = {"responseContext": {"visitorData": visitor}, "playabilityStatus": {"status": "OK"},
                          "videoDetails": {"title": "t", "author": "a", "channelId": "c", "lengthSeconds": "300"},
                          "streamingData": {"adaptiveFormats": [
                              {"itag": 136, "url": url + "136", "mimeType": 'video/mp4; codecs="avc1.4d401f"', "bitrate": 900000, "averageBitrate": 800000,
                               "width": 1280, "height": 720, "fps": 30, "contentLength": "1000", "qualityLabel": "720p"},
                              {"itag": 140, "url": url + "140", "mimeType": 'audio/mp4; codecs="mp4a.40.2"', "bitrate": 128000, "averageBitrate": 128000,
                               "contentLength": "100", "audioSampleRate": "44100", "audioChannels": 2}]}}
            body = json.dumps(answer).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    with tempfile.TemporaryDirectory() as data:
        out = subprocess.run([root / build / "yt-visitor-test", str(count), *args], text=True, capture_output=True, timeout=30, cwd=root,
                             env={**os.environ, "COFFEEFLIX_DATA": data, "COFFEEFLIX_YT_API": f"http://127.0.0.1:{server.server_port}/"}).stdout
    server.shutdown()
    return [l.split() for l in out.splitlines() if l[:2] in ("0 ", "1 ")], seen


failed = 0
def check(what, good, detail):
    global failed
    print("ok  " if good else "FAIL", what, "" if good else detail)
    failed += not good

got, seen = run(["bad1", "good1", "x"], 2)
check("a cut-short visitor is swapped for a good one", len(got) == 2 and all(g[0] == "1" and "/good1?" in g[1] for g in got), (got, seen))
check("the good one is kept for the next video", [v for _, v in seen] == ["page-bad", "", "bad1", "", "good1", "good1"], seen)
got, seen = run(["bad1", "bad2", "bad3", "bad4", "bad5"], 1)
check("with nothing but bad ones the video still starts", got and got[0][0] == "1" and "/bad3?" in got[0][1], (got, seen))
got, seen = run(["good1", "good2"], 1, "refused")
check("after a refusal another visitor asks", got and got[0][0] == "1" and seen[0][1] == "" and "/good1?" in got[0][1], (got, seen))
sys.exit(1 if failed else 0)
