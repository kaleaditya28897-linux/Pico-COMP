#!/usr/bin/env python3
"""Drives the Sync app's web server: sync_client.py <port> <pin>. Prints 'ok <what>' or 'FAIL <what>'."""
import http.cookiejar, os, sys, urllib.error, urllib.parse, urllib.request

base = "http://127.0.0.1:%s" % sys.argv[1]
pin = sys.argv[2]
jar = http.cookiejar.CookieJar()
op = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(jar))
bad = 0

def check(what, cond):
    global bad
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    bad += not cond

def get(path, data=None, ctype=None):
    req = urllib.request.Request(base + path, data=data)
    if ctype: req.add_header("Content-Type", ctype)
    try:
        r = op.open(req, timeout=20)
        return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()

s, b = get("/")
check("login page", s == 200 and b"Type the PIN" in b)
s, b = get("/get?p=/emmc/notes/cafe.txt")
check("no file before signing in", b"Type the PIN" in b and "caf".encode() + b"\xc3\xa9" not in b)
s, b = get("/login", b"pin=000000")
check("wrong PIN refused", b"not right" in b)
s, b = get("/login", ("pin=" + pin).encode())
check("signed in: the volumes", s == 200 and b"emmc/" in b)
s, b = get("/?d=/emmc")
check("listing", s == 200 and b"notes/" in b and b"settings.cfg" not in b and b".known" not in b)
s, b = get("/get?p=/emmc/notes/cafe.txt")
check("text download as UTF-8", s == 200 and b == "Café au lait\n".encode())
s, b = get("/get?p=/emmc/settings.cfg")
check("settings not served", s == 403)
s, b = get("/?d=/emmc/../emmc")
check("dot-dot refused", s == 403)
blob = bytes((i * 7 + i // 13) % 256 for i in range(30000)) + b"\r\n--notreally\r\n" + os.urandom(5000)
bnd = "----PicoTestBoundary7"
body = (("--%s\r\nContent-Disposition: form-data; name=\"f\"; filename=\"naïve notes.txt\"\r\n"
         "Content-Type: text/plain\r\n\r\n" % bnd).encode() + "naïve — line\r\nsecond\r\n".encode() +
        ("\r\n--%s\r\nContent-Disposition: form-data; name=\"f\"; filename=\"../../blob.bin\"\r\n"
         "Content-Type: application/octet-stream\r\n\r\n" % bnd).encode() + blob + ("\r\n--%s--\r\n" % bnd).encode())
s, b = get("/put?d=" + urllib.parse.quote("/emmc/notes", safe=""), body, "multipart/form-data; boundary=" + bnd)
check("upload", s == 200 and b"blob.bin" in b and "na\u00efve notes.txt".encode() in b)
s, b = get("/get?p=/emmc/notes/blob.bin")
check("binary round trip", b == blob)
s, b = get("/get?p=" + urllib.parse.quote(b"/emmc/notes/na\x8bve notes.txt"))
check("uploaded text back as UTF-8", s == 200 and b == "naïve - line\nsecond\n".encode())
s, b = get("/mkdir", b"d=%2Femmc&name=Trip+photos")
check("new folder", s == 200 and b"Trip photos/" in b)
s, b = get("/rm", b"p=%2Femmc%2Fnotes%2Fblob.bin")
check("delete", s == 200 and b"blob.bin" not in b)
sys.exit(1 if bad else 0)
