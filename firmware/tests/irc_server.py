#!/usr/bin/env python3
"""A scripted IRC server for test_chat.c. Usage: irc_server.py <port>. Prints 'ready', then one
line per client line it received (so the test can check what the client sent)."""
import base64, socket, sys

port = int(sys.argv[1])
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(('127.0.0.1', port)); s.listen(1)
print('ready', flush=True)
c, _ = s.accept()
f = c.makefile('rb')
nick = None
def send(line): c.sendall((line + '\r\n').encode())
for raw in f:
    line = raw.decode('utf-8', 'replace').rstrip('\r\n')
    print(line, flush=True)
    if line == 'CAP REQ :sasl': send(':srv CAP * ACK :sasl')
    elif line == 'AUTHENTICATE PLAIN': send('AUTHENTICATE +')
    elif line.startswith('AUTHENTICATE '):
        ok = base64.b64decode(line[13:]) == b'tester\0tester\0secret'
        send(':srv 903 * :SASL authentication successful' if ok else ':srv 904 * :SASL failed')
    elif line.startswith('NICK '):
        nick = line[5:]
        if nick == 'tester': send(':srv 433 * tester :Nickname is already in use')
    elif line.startswith('USER ') or line == 'CAP END':
        if nick and nick != 'tester' and line == 'CAP END':
            send(':srv 001 %s :Welcome to the test network, %s' % (nick, nick))
    elif line.startswith('JOIN '):
        ch = line[5:]
        send(':%s!u@h JOIN %s' % (nick, ch))
        send(':srv 332 %s %s :The topic is café' % (nick, ch))
        send(':srv 353 %s = %s :%s alice' % (nick, ch, nick))
        send(':srv 366 %s %s :End of /NAMES list.' % (nick, ch))
        send(':alice!a@h PRIVMSG %s :hi %s \x02bold\x02 \x0304,01red\x03' % (ch, nick))
        send(':bob!b@h PRIVMSG %s :private hello' % nick)
        send(':carol!c@h PRIVMSG %s :\x01ACTION waves\x01' % ch)
        send('PING :xyz')
    elif line.startswith('PRIVMSG #comp :'):
        send(':alice!a@h PRIVMSG #comp :echo ' + line[15:])
    elif line.startswith('QUIT'):
        send('ERROR :Closing link'); break
c.close()
