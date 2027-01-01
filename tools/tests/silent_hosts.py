#!/usr/bin/env python3
"""Pictures from sites that take a connection and never answer: the others arrive all the same, and the silent site is left alone.
Build with make -f desktop.mk -f tools/tests/silent_hosts.mk silent-hosts-tests. SILENT_TEST names another binary."""
import http.server, os, socket, struct, subprocess, sys, tempfile, threading, zlib
from pathlib import Path

root = Path(__file__).resolve().parents[2]
binary = os.environ.get('SILENT_TEST', str(root / 'build-desktop/silent-hosts-test'))
# A 1x1 PNG (the loader looks at the bytes, not at the name).
def chunk(kind, data): return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))


PNG = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 6, 0, 0, 0)) +
       chunk(b'IDAT', zlib.compress(b'\0\xff\x80\x40\xff')) + chunk(b'IEND', b''))


class Good(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header('Content-Type', 'image/png')
        self.send_header('Content-Length', str(len(PNG)))
        self.end_headers()
        self.wfile.write(PNG)

    def log_message(self, *_): pass


server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Good)
server.daemon_threads = True
threading.Thread(target=server.serve_forever, daemon=True).start()
good = f'http://127.0.0.1:{server.server_port}'

quiet = socket.socket()
quiet.bind(('127.0.0.1', 0))
quiet.listen(64)
held = []


def accept():
    while True:
        held.append(quiet.accept()[0])  # kept open, never read or answered


threading.Thread(target=accept, daemon=True).start()
port = quiet.getsockname()[1]


def run(*args):
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy', COFFEEFLIX_DATA=tempfile.mkdtemp(prefix='silent-hosts-'))
    before = len(held)
    p = subprocess.run([binary, *args], cwd=root, env=env, capture_output=True, text=True, timeout=90)
    print([l for l in p.stdout.splitlines() if l.startswith(('PASS', 'FAIL'))] or p.stdout[-800:] + p.stderr[-800:], flush=True)
    if p.returncode:
        print(p.stdout[-3000:], p.stderr[-1500:])
    return p.returncode, len(held) - before


failures = 0
for mode in ('wanted', 'scrolled', 'quiet'):
    code, asked = run(mode, f'http://127.0.0.1:{port}', good)
    failures += code != 0
    if mode == 'quiet':
        ok = asked <= 6
        failures += not ok
        print('PASS' if ok else 'FAIL', f'the silent site was asked {asked} times for 14 pictures', flush=True)
# The handshake is never answered: not connected. The loader gives up after 8 s with a libcurl that asks while it connects (the console's
# 8.7.1 does, one of 2026 doesn't: there it is http.cpp's own 12 s).
code, _ = run('connect', f'https://127.0.0.1:{port}', good)
failures += code != 0
big = Path(tempfile.mkdtemp(prefix='silent-hosts-')) / 'big.png'
big.write_bytes(PNG + b'\0' * (9 << 20))
code, _ = run('memory', str(big))
failures += code != 0
sys.exit(1 if failures else 0)
