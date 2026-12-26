#!/usr/bin/env python3
"""Tests du moteur (cantus-core.exe) par son API, sous Wine.

Usage : python3 tests/engine_test.py <dossier bin> [commande wine]
Le moteur utilise un profil Wine temporaire : rien n'est lu ni écrit dans
le profil de l'utilisateur. Les ports 8080 et 8082 doivent être libres."""
import http.server as httpserver
import json
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

FAILED = []


def check(name, ok, detail=""):
    print(("PASS  " if ok else "FAIL  ") + name + ("" if ok else "  -> %s" % (detail,)), flush=True)
    if not ok:
        FAILED.append(name)


def http(port, path, body=None, ctype="application/json", timeout=20):
    data = body if body is None or isinstance(body, bytes) else json.dumps(body, ensure_ascii=False).encode()
    req = urllib.request.Request("http://127.0.0.1:%d%s" % (port, path), data=data)
    if data is not None:
        req.add_header("Content-Type", ctype)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def cmd(name, **kw):
    return http(8080, "/api/cmd", dict(cmd=name, **kw))


def state():
    return json.loads(http(8080, "/api/state")[1])


def wait(cond, seconds):
    end = time.time() + seconds
    while time.time() < end:
        try:
            if cond():
                return True
        except (OSError, ValueError):
            pass
        time.sleep(0.1)
    return False


class Listener(threading.Thread):
    """Consomme /stream : la position du moteur n'avance que si on écoute."""

    def __init__(self):
        super().__init__(daemon=True)
        self.stop = False

    def run(self):
        while not self.stop:
            try:
                s = socket.create_connection(("127.0.0.1", 8080), 3)
                s.settimeout(1)
                s.sendall(b"GET /stream HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                while not self.stop:
                    try:
                        if not s.recv(65536):
                            break
                    except socket.timeout:
                        pass
                s.close()
            except OSError:
                time.sleep(0.2)


def make_mp3(path, seconds, freq=440):
    subprocess.run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi", "-i",
                    "sine=frequency=%d:duration=%s" % (freq, seconds),
                    "-c:a", "libmp3lame", "-b:a", "128k", path], check=True)


def win(path):
    return "Z:" + path.replace("/", "\\")


def test_damaged(work):
    d = os.path.join(work, "damaged")
    os.mkdir(d)
    make_mp3(os.path.join(d, "1.mp3"), 4)
    make_mp3(os.path.join(d, "2.mp3"), 60)
    with open(os.path.join(d, "1.mp3"), "r+b") as f:
        f.seek(24000)
        f.write(random.Random(1).randbytes(4096))
    cmd("open", path=win(d))
    check("MP3 abîmé : le morceau suivant démarre",
          wait(lambda: state()["idx"] == 1, 20), state())


def test_playlist(work):
    d = os.path.join(work, "plist")
    os.mkdir(d)
    items = []
    titles = ["A [Rediff] x", 'B } "cité" \\ é', ""]
    for i, t in enumerate(titles):
        p = os.path.join(d, "p%d.mp3" % i)
        make_mp3(p, 60)
        items.append({"url": win(p), "title": t})
    cmd("stop")
    cmd("playlist", items=items, start=2, play=1)
    st = state()
    check("playlist : start numérique respecté",
          st["idx"] == 2 and st["count"] == 3 and st["state"] == 1 and st["name"] == "p2.mp3", st)
    pl = json.loads(http(8080, "/api/plist")[1])
    check("playlist : titres et chemins intacts",
          pl["titles"] == titles and pl["items"] == [x["url"] for x in items], pl)
    cmd("stop")
    cmd("playlist", items=[x["url"] for x in reversed(items)], start=0, play=0)
    st2 = state()
    check("playlist : play=0 ne lance pas la lecture", st2["state"] == 0 and st2["count"] == 3, st2)
    check("playlist : révision changée à longueur égale", st2.get("rev") != st.get("rev"), st2)
    missing = [win(os.path.join(d, "absent%d.mp3" % i)) for i in range(50)]
    cmd("playlist", items=missing, start=0, play=1)
    cmd("prev")
    cmd("next")
    check("playlist entièrement illisible : le moteur répond", http(8080, "/health")[1] == b"ok")


def test_feeds(port):
    base = "http://127.0.0.1:%d/" % port
    code, _ = http(8082, "/podcasts", {"url": base + "notype.xml"})
    check("flux sans attribut type : accepté", code == 200, code)
    eps = json.loads(http(8082, "/podcasts/episodes?feed=" + base + "notype.xml")[1])["episodes"]
    check("flux sans attribut type : épisode présent",
          [e["title"] for e in eps] == ["ok"], eps)
    http(8082, "/podcasts", {"url": base + "long.xml"})
    raw = http(8082, "/podcasts/episodes?feed=" + base + "long.xml")[1]
    try:
        n = len(json.loads(raw)["episodes"])
    except ValueError as e:
        n = "%s (%d octets)" % (e, len(raw))
    check("longue liste d'épisodes complète", n == 900, n)


def test_config():
    code, _ = http(8080, "/api/config", b"log_level=2", "application/x-www-form-urlencoded")
    check("/api/config : formulaire refusé", code == 403, code)
    code, _ = http(8080, "/api/config", {"web_enabled": 1, "web_port": 18000, "web_ips": "127.0.0.1"})

    def web():
        return http(18000, "/")[0] == 200
    check("/api/config : JSON appliqué", code == 200 and wait(web, 8), code)


def test_concurrency(work):
    d = os.path.join(work, "plist")
    end = time.time() + 12
    errors = []

    def hammer(k):
        rnd = random.Random(k)
        while time.time() < end:
            try:
                a = rnd.randrange(8)
                if a == 0:
                    cmd("next")
                elif a == 1:
                    cmd("prev")
                elif a == 2:
                    cmd("open", path=win(os.path.join(d, "p%d.mp3" % rnd.randrange(3))))
                elif a == 3:
                    cmd("seek", value=rnd.random() * 50)
                elif a == 4:
                    cmd(rnd.choice(["stop", "play", "pause", "playpause"]))
                elif a == 5:
                    cmd("speed", value=rnd.choice([0.5, 1, 2]))
                elif a == 6:
                    json.loads(http(8080, "/api/plist")[1])
                else:
                    state()
            except (OSError, ValueError) as e:
                errors.append(repr(e))
                if len(errors) > 20:
                    return

    cmd("open", path=win(d))
    threads = [threading.Thread(target=hammer, args=(k,)) for k in range(6)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    try:
        alive = http(8080, "/health", timeout=5)[1] == b"ok"
    except OSError:
        alive = False
    check("commandes simultanées : le moteur survit", alive and len(errors) < 5, errors[:3])
    if alive:
        cmd("speed", value=1)
        cmd("open", path=win(d))
        check("commandes simultanées : la lecture repart",
              wait(lambda: state()["state"] == 1 and state()["pos"] > 1, 8), state())


def main():
    bindir = os.path.abspath(sys.argv[1])
    wine = sys.argv[2] if len(sys.argv) > 2 else "wine"
    work = tempfile.mkdtemp(prefix="cantus-test-")
    web = os.path.join(work, "web")
    os.mkdir(web)
    with open(os.path.join(web, "notype.xml"), "w") as f:
        f.write('<rss><channel><title>T</title><item><title>ok</title>'
                '<enclosure url="http://127.0.0.1/a.mp3"/></item></channel></rss>')
    with open(os.path.join(web, "long.xml"), "w") as f:
        f.write("<rss><channel><title>L</title>")
        for i in range(900):
            f.write('<item><title>%s</title><enclosure url="http://127.0.0.1/%s/%d.mp3" '
                    'type="audio/mpeg"/></item>' % ("t" * 240, "u" * 450, i))
        f.write("</channel></rss>")

    class Quiet(http_handler(web)):
        def log_message(self, *a):
            pass
    srv = http_server(Quiet)
    env = dict(os.environ, WINEPREFIX=os.path.join(work, "wine"), WINEDEBUG="-all",
               WINEDLLOVERRIDES="mscoree,mshtml=")
    core = subprocess.Popen([wine, "cantus-core.exe"], cwd=bindir, env=env,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    listener = Listener()
    try:
        if not wait(lambda: http(8080, "/health")[1] == b"ok", 90):
            sys.exit("ENGINE FAIL : le moteur ne démarre pas")
        listener.start()
        steps = [lambda: test_damaged(work), lambda: test_playlist(work), test_config,
                 lambda: test_concurrency(work), lambda: test_feeds(srv.server_address[1])]
        for step in steps:
            try:
                step()
            except (OSError, ValueError) as e:
                check("le moteur répond", False, repr(e))
                if core.poll() is not None:
                    break
        listener.stop = True
        try:
            cmd("shutdown")
        except OSError:
            pass
        try:
            core.wait(20)
            check("arrêt propre", True)
        except subprocess.TimeoutExpired:
            check("arrêt propre", False)
    finally:
        listener.stop = True
        subprocess.run([wine, "wineboot", "-k"], env=env, timeout=60,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
        if core.poll() is None:
            core.kill()
        srv.shutdown()
        shutil.rmtree(work, ignore_errors=True)
    print("ENGINE FAIL" if FAILED else "ENGINE PASS")
    return 1 if FAILED else 0


def http_handler(directory):
    class H(httpserver.SimpleHTTPRequestHandler):
        def __init__(self, *a, **k):
            super().__init__(*a, directory=directory, **k)
    return H


def http_server(handler):
    srv = httpserver.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


if __name__ == "__main__":
    sys.exit(main())
