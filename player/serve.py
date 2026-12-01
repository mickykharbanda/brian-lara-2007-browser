#!/usr/bin/env python3
"""Local server for the browser build (this machine only).

Threads in WebAssembly need SharedArrayBuffer, which browsers only enable on cross-origin isolated
pages, so every response carries COOP/COEP headers.

  /            web/ (the page)
  /build/      build_web/www (recomp.js / .wasm from build_web.sh)

The browser downloads the local startup fixture into its private storage.

Usage: python3 web/serve.py [--port 8007]
"""
import argparse
import http.server
import hashlib
import json
from pathlib import Path
import os
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(os.path.dirname(HERE), "build_web", "www")


FIXTURE = Path(HERE).resolve().parents[1] / "boot-fixture"


def fixture_index():
    files = {}
    records = []
    for path in sorted(FIXTURE.rglob("*")):
        if path.is_symlink() or not path.is_file() or not path.resolve().is_relative_to(FIXTURE):
            continue
        relative = path.relative_to(FIXTURE)
        if any(part.startswith(".") for part in relative.parts):
            continue
        name = relative.as_posix()
        stat = path.stat()
        files[name] = str(path)
        records.append({"path": name, "size": stat.st_size, "modified": stat.st_mtime_ns})
    if "ICC2007-analysis.exe" not in files:
        raise SystemExit(f"Startup fixture is missing from {FIXTURE}")
    version = hashlib.sha256(json.dumps(records).encode()).hexdigest()
    return files, json.dumps({"version": version, "files": records}).encode()


class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map, ".wasm": "application/wasm",
                      ".js": "text/javascript"}

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        if path == "/fixture-manifest.json":
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(self.server.fixture_manifest)))
            self.end_headers()
            self.wfile.write(self.server.fixture_manifest)
        elif path.startswith("/fixture/") and urllib.parse.unquote(path[len("/fixture/"):]) not in self.server.fixture_files:
            self.send_error(404)
        else:
            super().do_GET()

    def translate_path(self, path):
        p = urllib.parse.unquote(urllib.parse.urlparse(path).path)
        if p.startswith("/fixture/"):
            return self.server.fixture_files.get(p[len("/fixture/"):], os.devnull + "/missing")
        if p.startswith("/build/"):
            return os.path.join(BUILD, p[len("/build/"):])
        return os.path.join(HERE, p.lstrip("/"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8007)
    a = ap.parse_args()
    fixture_files, fixture_manifest = fixture_index()
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    srv.fixture_files = fixture_files
    srv.fixture_manifest = fixture_manifest
    print(f"http://localhost:{a.port}/")
    srv.serve_forever()


if __name__ == "__main__":
    main()
