#!/usr/bin/env python3
"""IMAP (TLS) and SMTP (STARTTLS) test servers for test_mail.c.
Usage: mail_server.py <imap_port> <smtp_port> <cert> <key>. Prints 'ready', then what clients send."""
import base64, socket, ssl, sys, threading

iport, sport, cert, key = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3], sys.argv[4]
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(cert, key)
lock = threading.Lock()
def log(s):
    with lock: print(s, flush=True)

M1 = b"From: Alice <alice@example.org>\r\nTo: me@example.org\r\nSubject: Hello\r\nDate: Wed, 2 Dec 2026 09:00:00 +0000\r\nMessage-ID: <m1@x>\r\n\r\nHi there.\r\n"
M2 = (b"From: =?utf-8?Q?Ren=C3=A9e?= <renee@example.org>\r\nTo: me@example.org, carol@example.org\r\nSubject: =?utf-8?B?Q2Fmw6k=?=\r\n"
      b"Date: Wed, 2 Dec 2026 10:00:00 +0000\r\nMessage-ID: <m2@x>\r\nMIME-Version: 1.0\r\n"
      b"Content-Type: multipart/alternative; boundary=b1\r\n\r\n--b1\r\nContent-Type: text/plain; charset=utf-8\r\n"
      b"Content-Transfer-Encoding: quoted-printable\r\n\r\nShall we meet at the caf=C3=A9?\r\n--b1\r\n"
      b"Content-Type: text/html\r\n\r\n<p>html</p>\r\n--b1--\r\n")
M3 = b"From: Bob <bob@example.org>\r\nTo: me@example.org\r\nSubject: Lunch\r\nDate: Thu, 3 Dec 2026 08:30:00 +0000\r\nMessage-ID: <m3@x>\r\n\r\nLunch at noon?\r\n.dotted line\r\n"
msgs = {101: [M1, '\\Seen'], 102: [M2, ''], 103: [M3, '']}

def hdr(m):
    out = []
    for line in m.split(b"\r\n\r\n")[0].split(b"\r\n"):
        if line.split(b":")[0].lower() in (b"from", b"subject", b"date"): out.append(line)
    return b"\r\n".join(out) + b"\r\n\r\n"

def imap(c):
    f = c.makefile('rb')
    c.sendall(b"* OK test IMAP ready\r\n")
    for raw in f:
        line = raw.decode().rstrip("\r\n")
        tag, _, rest = line.partition(" ")
        log("IMAP " + (rest if not rest.startswith("LOGIN") else "LOGIN " + rest.split()[1]))
        u = rest.upper()
        if u.startswith("LOGIN"):
            ok = rest == 'LOGIN "me@example.org" "secret"'
            c.sendall((tag + (" OK logged in\r\n" if ok else " NO [AUTHENTICATIONFAILED] bad\r\n")).encode())
        elif u.startswith("SELECT"):
            c.sendall(b"* %d EXISTS\r\n* OK [UIDVALIDITY 77]\r\n* OK [UIDNEXT 104]\r\n" % len(msgs) + tag.encode() + b" OK [READ-WRITE] done\r\n")
        elif u.startswith("UID FETCH") and "HEADER.FIELDS" in u:
            lo = int(rest.split()[2].split(":")[0])
            for i, uid in enumerate(sorted(msgs)):
                if uid >= lo:
                    h = hdr(msgs[uid][0])
                    c.sendall(b"* %d FETCH (UID %d RFC822.SIZE %d FLAGS (%s) BODY[HEADER.FIELDS (FROM SUBJECT DATE)] {%d}\r\n" %
                              (i + 1, uid, len(msgs[uid][0]), msgs[uid][1].encode(), len(h)) + h + b")\r\n")
            c.sendall(tag.encode() + b" OK fetched\r\n")
        elif u.startswith("UID FETCH") and "BODY.PEEK[]" in u:
            uid = int(rest.split()[2])
            m = msgs[uid][0]
            c.sendall(b"* 1 FETCH (UID %d BODY[]<0> {%d}\r\n" % (uid, len(m)) + m + b")\r\n" + tag.encode() + b" OK\r\n")
        elif u.startswith("UID FETCH"):
            for i, uid in enumerate(sorted(msgs)):
                c.sendall(b"* %d FETCH (UID %d FLAGS (%s))\r\n" % (i + 1, uid, msgs[uid][1].encode()))
            c.sendall(tag.encode() + b" OK\r\n")
        elif u.startswith("UID STORE"):
            for uid in rest.split()[2].split(","):
                if "\\DELETED" in u: msgs[int(uid)][1] += " \\Deleted"
                else: msgs[int(uid)][1] = "\\Seen"
            c.sendall(tag.encode() + b" OK\r\n")
        elif u.startswith("EXPUNGE"):
            for uid in [k for k in msgs if "Deleted" in msgs[k][1]]: del msgs[uid]
            c.sendall(tag.encode() + b" OK\r\n")
        elif u.startswith("LOGOUT"):
            c.sendall(b"* BYE\r\n" + tag.encode() + b" OK\r\n"); break
        else:
            c.sendall(tag.encode() + b" BAD what\r\n")

def smtp(c):
    def rd(f):
        return f.readline().decode().rstrip("\r\n")
    c.sendall(b"220 test SMTP ready\r\n")
    f = c.makefile('rb')
    tls = False
    while True:
        line = rd(f)
        if not line: break
        log("SMTP " + line)
        u = line.upper()
        if u.startswith("EHLO"):
            c.sendall(b"250-test\r\n" + (b"" if tls else b"250-STARTTLS\r\n") + b"250 AUTH PLAIN LOGIN\r\n")
        elif u == "STARTTLS":
            c.sendall(b"220 go ahead\r\n")
            c = ctx.wrap_socket(c, server_side=True); f = c.makefile('rb'); tls = True
        elif u.startswith("AUTH PLAIN"):
            ok = base64.b64decode(line[11:]) == b"\0me@example.org\0secret" and tls
            c.sendall(b"235 ok\r\n" if ok else b"535 no\r\n")
        elif u.startswith("MAIL FROM") or u.startswith("RCPT TO") or u == "RSET":
            c.sendall(b"250 ok\r\n")
        elif u == "DATA":
            c.sendall(b"354 go\r\n")
            while True:
                l = f.readline()
                if l == b".\r\n": break
                log("DATA " + l.decode().rstrip("\r\n"))
            c.sendall(b"250 queued\r\n")
        elif u == "QUIT":
            c.sendall(b"221 bye\r\n"); break

def serve(port, fn, wrap):
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", port)); s.listen(4)
    def loop():
        while True:
            c, _ = s.accept()
            def run(c=c):
                try:
                    fn(ctx.wrap_socket(c, server_side=True) if wrap else c)
                except Exception as e:
                    log("ERR %s" % e)
                c.close()
            threading.Thread(target=run, daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()

serve(iport, imap, True); serve(sport, smtp, False)
log("ready")
sys.stdin.read()
