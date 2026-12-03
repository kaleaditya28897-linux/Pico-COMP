#!/usr/bin/env python3
"""Test servers for test_fetch.c: gemini (TLS, cert/key given), gopher and HTTP on consecutive ports.
Usage: fetch_server.py <base_port> <cert.pem> <key.pem>. Prints 'ready' when listening."""
import socket, ssl, sys, threading

base, cert, key = int(sys.argv[1]), sys.argv[2], sys.argv[3]

def gemini(c):
    req = b''
    while not req.endswith(b'\r\n'):
        d = c.recv(1024)
        if not d: return
        req += d
    url = req.decode().strip()
    path = url.split('/', 3)[3] if url.count('/') >= 3 else ''
    if path == '':
        c.sendall('20 text/gemini\r\n# Capsule\nHello café\n=> /next Next page\n'.encode())
    elif path == 'old':
        c.sendall(b'31 /next\r\n')
    elif path == 'next':
        c.sendall(b'20 text/gemini\r\nArrived\n')
    elif path.startswith('search?'):
        c.sendall(('20 text/plain\r\nquery=' + path[7:] + '\n').encode())
    elif path == 'search':
        c.sendall(b'10 Search for what?\r\n')
    else:
        c.sendall(b'51 Not found\r\n')

def gopher(c):
    sel = c.recv(1024).decode().rstrip('\r\n')
    if sel == '':
        c.sendall(b'iWelcome\tfake\t(NULL)\t0\r\n0About this\t/about.txt\tlocalhost\t%d\r\n'
                  b'1Sub menu\t/sub dir\tother.host\t70\r\nhExternal\tURL:http://example.com/\tx\t70\r\n.\r\n' % (base + 1))
    elif sel == '/about.txt':
        c.sendall(b'Just text.\r\n.\r\n')
    else:
        c.sendall(b'3Not here\t\terror.host\t1\r\n.\r\n')

def http(c):
    req = b''
    while b'\r\n\r\n' not in req:
        d = c.recv(1024)
        if not d: return
        req += d
    path = req.split(b' ')[1].decode()
    if path == '/':
        body = b'<html><head><title>T &amp; P</title><style>x{}</style></head><body><h1>Big</h1><p>One  two<br>three</p>' \
               b'<ul><li>a</li><li>b</li></ul><a href="/x">Go x</a> &lt;3 &#233;</body></html>'
        c.sendall(b'HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\n\r\n' % len(body) + body)
    elif path == '/chunked':
        c.sendall(b'HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n\r\n'
                  b'5\r\nHello\r\n7\r\n, world\r\n0\r\n\r\n')
    elif path == '/rss':
        body = ('<?xml version="1.0"?><rss version="2.0"><channel><title>Daily &amp; News</title><link>http://x/</link>'
                '<item><title>Older story</title><link>http://x/1</link><pubDate>Tue, 01 Dec 2026 08:00:00 GMT</pubDate>'
                '<description>First &lt;b&gt;bold&lt;/b&gt; text.</description></item>'
                '<item><title><![CDATA[Caf\u00e9 opens]]></title><link>http://x/2</link><pubDate>Wed, 02 Dec 2026 08:00:00 GMT</pubDate>'
                '<description><![CDATA[<p>A new <a href="/c">caf\u00e9</a> &amp; bakery.</p>]]></description></item>'
                '</channel></rss>').encode()
        c.sendall(b'HTTP/1.1 200 OK\r\nContent-Type: application/rss+xml\r\nContent-Length: %d\r\n\r\n' % len(body) + body)
    elif path == '/atom':
        body = (b'<?xml version="1.0"?><feed xmlns="http://www.w3.org/2005/Atom"><title type="text">A Blog</title>'
                b'<entry><title>Hello Atom</title><link rel="alternate" href="http://y/post"/><updated>2026-12-02T10:00:00Z</updated>'
                b'<summary>Atom summary here.</summary></entry></feed>')
        c.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n' % len(body) + body)
    elif path == '/moved':
        c.sendall(b'HTTP/1.1 301 Moved\r\nLocation: /chunked\r\nContent-Length: 0\r\n\r\n')
    else:
        c.sendall(b'HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n')

def serve(port, handler, tls=False):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', port)); s.listen(8)
    ctx = None
    if tls:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(cert, key)
    def loop():
        while True:
            c, _ = s.accept()
            try:
                if ctx: c = ctx.wrap_socket(c, server_side=True)
                handler(c)
                if ctx: c.unwrap()
            except Exception:
                pass
            c.close()
    threading.Thread(target=loop, daemon=True).start()

serve(base, gemini, True); serve(base + 1, gopher); serve(base + 2, http)
print('ready', flush=True)
sys.stdin.read()
