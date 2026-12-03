#!/usr/bin/env python3
"""A Telnet server for test_remote.c: negotiates ECHO, SGA, TTYPE and NAWS, greets in CP437 and
answers one line. Usage: telnet_server.py <port>. Prints 'ready', then what it learned."""
import socket, sys

IAC, SB, SE, WILL, WONT, DO, DONT = 255, 250, 240, 251, 252, 253, 254
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1]))); s.listen(1)
print("ready", flush=True)
c, _ = s.accept()
c.sendall(bytes([IAC, WILL, 1, IAC, WILL, 3, IAC, DO, 24, IAC, DO, 31, IAC, DO, 39]))   # 39: NEW-ENVIRON, refused
buf = b""
def need(pred, what):
    global buf
    c.settimeout(10)
    while not pred(buf):
        d = c.recv(1024)
        if not d: break
        buf += d
    print(("got " if pred(buf) else "missing ") + what, flush=True)
need(lambda b: bytes([IAC, DO, 1]) in b, "DO ECHO")
need(lambda b: bytes([IAC, DO, 3]) in b, "DO SGA")
need(lambda b: bytes([IAC, WILL, 24]) in b, "WILL TTYPE")
need(lambda b: bytes([IAC, SB, 31, 0, 80, 0]) in b, "NAWS 80")
need(lambda b: bytes([IAC, WONT, 39]) in b, "WONT NEW-ENVIRON")
c.sendall(bytes([IAC, SB, 24, 1, IAC, SE]))
need(lambda b: bytes([IAC, SB, 24, 0]) + b"XTERM" + bytes([IAC, SE]) in b, "TTYPE XTERM")
c.sendall(b"Welcome to the Caf\x82 BBS \xff\xff!\r\nName: ")
buf = b""
need(lambda b: b"\r\n" in b, "a line")
name = buf.split(b"\r\n")[0]
print("name " + repr(name), flush=True)
c.sendall(b"\r\nHello " + name + b"\r\n")
c.close()
