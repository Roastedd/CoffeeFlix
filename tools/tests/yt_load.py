#!/usr/bin/env python3
"""The YouTube page's way of asking: never more than three requests to the API at once, and the popular shelf is made from
what has come once half of it has, not after the slowest. A pretend YouTube answers six searches, two of them slowly.
Then pages that want the same shelf, one that is left while it loads, and a failure that is remembered.
Build first: make -f desktop.mk -f tools/tests/yt_load.mk BUILD=build-desktop yt-load-tests"""
import http.server, json, os, subprocess, sys, tempfile, threading, time
from pathlib import Path

root = Path(__file__).resolve().parents[2]
SLOW = {"comedy": 9.0, "sports highlights": 12.0}
state = {"active": 0, "peak": 0, "served": [], "lock": threading.Lock()}
POPULAR = {"music video", "gaming", "news today", "official trailer", "comedy", "sports highlights"}
shared = {"on": False, "asked": []}


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or "{}")
        query = data.get("query", "")
        with state["lock"]:
            state["active"] += 1
            state["peak"] = max(state["peak"], state["active"])
        if shared["on"]:
            with state["lock"]:
                shared["asked"].append(query)
                times = shared["asked"].count(query)
            hangs = (query == "hang" or query in POPULAR) and times == 1  # the first time nobody answers
            time.sleep(15 if hangs else 4 if query == "broken" else 1.5 if query == "slow topic" else 0.2)
            if query == "broken" or hangs:
                with state["lock"]:
                    state["active"] -= 1
                self.close_connection = True
                if not hangs:
                    self.send_response(500)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                return
        else:
            time.sleep(SLOW.get(query, 0.8))
        items = [{"videoRenderer": {"videoId": f"{query[:3]}{i:08d}"[:11].ljust(11, "x"), "title": {"simpleText": f"{query} {i}"},
                                    "lengthText": {"simpleText": "3:21"}, "viewCountText": {"simpleText": "1M views"}}} for i in range(10)]
        body = json.dumps({"contents": {"twoColumnSearchResultsRenderer": {"primaryContents": {"sectionListRenderer": {"contents": [
            {"itemSectionRenderer": {"contents": items}}]}}}}}).encode()
        with state["lock"]:
            state["active"] -= 1
            state["served"].append(query)
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
binary = root / os.environ.get("BUILD", "build-desktop") / "yt-load-test"
env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", COFFEEFLIX_DATA=tempfile.mkdtemp(prefix="yt-load-"),
           COFFEEFLIX_YT_API=f"http://127.0.0.1:{server.server_address[1]}/youtubei/v1/")
p = subprocess.run([str(binary)], env=env, capture_output=True, text=True, timeout=90, cwd=root)
print(p.stdout.strip())
lines = {l.split()[0]: l.split()[1:] for l in p.stdout.splitlines() if l.startswith(("first", "second"))}
assert "first" in lines and "second" in lines, p.stdout + p.stderr[-800:]
first_t, first_n = float(lines["first"][0]), int(lines["first"][1])
second_t, second_n = float(lines["second"][0]), int(lines["second"][1])
assert state["peak"] <= 3, f"{state['peak']} requests at once"
print(f"PASS never more than {state['peak']} requests to the API at once")
assert first_t < 7.0, f"the shelf took {first_t:.1f} s: it waited for the slow searches"
assert first_n >= 20, f"only {first_n} videos in the first answer"
print(f"PASS the shelf came after {first_t:.1f} s with {first_n} videos, not after the slowest search (12 s)")
assert second_t < 0.5 and second_n >= first_n, f"second call {second_t:.2f} s, {second_n} videos"
assert len(state["served"]) == 6
print(f"PASS the next call is from the kept copy ({second_n} videos, {second_t:.2f} s), complete once the slow ones finished")

shared["on"] = True
env["COFFEEFLIX_DATA"] = tempfile.mkdtemp(prefix="yt-load-")
p = subprocess.run([str(binary), "shared"], env=env, capture_output=True, text=True, timeout=90, cwd=root)
print(p.stdout.strip())
got = {}
for l in p.stdout.splitlines():
    w = l.split()
    if len(w) == 4 and w[3] in ("ok", "failed"):
        got.setdefault(w[0], []).append((float(w[1]), int(w[2]), w[3]))
asked = shared["asked"]
assert p.returncode == 0, p.stderr[-800:]
assert got["other"][0][0] < 2 and got["other"][0][1] > 0, "a topic waited for another one"
print("PASS a topic's page doesn't wait for another topic that hangs")
assert asked.count("slow topic") == 1 and len(got["both"]) == 2 and all(n > 0 for _, n, _ in got["both"])
print("PASS two pages that want the same topic share one search")
assert got["ended"][0][0] < 2.5 and got["left"][0][2] == "failed" and got["again"][0][1] > 0 and got["again"][0][0] < 2
print(f"PASS a page that is left ends its search ({got['ended'][0][0]:.1f} s), and the next one gets its answer")
assert got["failure"][0][0] > 3.5 and got["remembered"][0][0] < 0.2 and got["remembered"][0][2] == "failed" and asked.count("broken") == 1
print("PASS a slow failure is not asked for again at once")
assert got["popular-left"][0][0] < 1.5 and got["after"][0][0] < 1.5 and got["after"][0][1] > 0
print(f"PASS leaving the popular shelf frees the way for the next request ({got['after'][0][0]:.1f} s)")
assert len(got["popular"]) == 2 and all(n > 20 and t < 7 for t, n, _ in got["popular"])
assert all(asked.count(q) <= 2 for q in POPULAR), asked  # (once for the page that was left)
print("PASS two pages that want the popular shelf share its searches")
