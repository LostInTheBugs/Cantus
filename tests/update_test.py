#!/usr/bin/env python3
"""Lance build/update_test.exe face à un faux GitHub local (port 18090).

Usage : python3 tests/update_test.py <update_test.exe> [commande wine]"""
import datetime
import hashlib
import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading

BASE = "http://127.0.0.1:18090"
ZIP = b"PK" + os.urandom(3 << 20)
DLL = b"MZ" + bytes(4998)


def release(tag, body="", pre=False, days=0):
    date = datetime.datetime.now(datetime.timezone.utc) - datetime.timedelta(days=days)
    return {"tag_name": tag, "draft": False, "prerelease": pre, "body": body,
            "author": {"login": "x"}, "assets": [], "published_at": date.strftime("%Y-%m-%dT%H:%M:%SZ")}


def tag_info(tag):
    digest = "sha256:" + hashlib.sha256(ZIP).hexdigest()
    asset = {"name": "Cantus-%s-win64.zip" % tag, "size": len(ZIP), "digest": digest}
    if tag == "nodigest":
        asset["digest"] = None
    return dict(release(tag), assets=[{"name": "autre.zip", "size": 1, "digest": digest}, asset])


def plugin(path, version, url):
    return {"name": path, "type": "skin", "file": path, "version": version, "url": BASE + url}


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        path = self.path
        code, length = 200, None
        if path.startswith("/releases?"):
            data = json.dumps([release("2026.10.001", "plus ancienne", days=20),
                               release("2026.11.001-pre", "test", pre=True),
                               release("2026.10.002", 'ligne 1\r\nligne "2"\n'),
                               release("2026.09.100", "installée", days=60)])
        elif path.startswith("/releases/tags/"):
            data = json.dumps(tag_info(path.rsplit("/", 1)[1]))
        elif path.startswith("/download/"):
            tag = path.split("/")[2]
            data = ZIP
            if tag == "altered":
                data = ZIP[:-1] + bytes([ZIP[-1] ^ 1])
            elif tag == "short":
                data = ZIP[:2 << 20]
            elif tag == "cut":
                data, length = ZIP[:2 << 20], len(ZIP)
        elif path == "/plugins.json":
            data = json.dumps({"plugins": [
                plugin("bin/skins/a.dll", "2026.09.100-c1", "/a.dll"),
                plugin("bin/plugins/b.dll", "2026.08.100", "/a.dll"),
                plugin("bin/plugins/bad.dll", "2026.10.001", "/absent"),
                plugin("bin/skins/absent.dll", "2026.10.001", "/a.dll")]})
        elif path == "/a.dll":
            data = DLL
        else:
            code, data = 404, "404: Not Found"
        if isinstance(data, str):
            data = data.encode()
        self.send_response(code)
        self.send_header("Content-Length", str(length or len(data)))
        self.end_headers()
        self.wfile.write(data)


def main():
    exe = os.path.abspath(sys.argv[1])
    wine = sys.argv[2:] or ["wine"]
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 18090), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    work = tempfile.mkdtemp(prefix="cantus-update-")
    env = dict(os.environ, WINEPREFIX=os.path.join(work, "wine"), WINEDEBUG="-all",
               WINEDLLOVERRIDES="mscoree,mshtml=")
    # le serveur est local : pas de proxy
    for k in list(env):
        if k.lower().endswith("_proxy"):
            del env[k]
    try:
        return subprocess.run(wine + [exe], cwd=work, env=env, timeout=170).returncode
    finally:
        srv.shutdown()
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
