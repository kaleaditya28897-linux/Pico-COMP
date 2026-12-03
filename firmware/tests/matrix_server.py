#!/usr/bin/env python3
"""A small Matrix homeserver for test_chat.c (client-server API v3, the parts Chat uses), over TLS.
Usage: matrix_server.py <port> <cert.pem> <key.pem>. Prints 'ready', then one line per thing the
client did ('login ...', 'send ...', 'join ...'), which the test reads.

/sync answers are chunked in odd sizes and carry fields the client must skip (deep nesting, account
data, unicode escapes). The first message send is rate limited (429) once."""
import json, ssl, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

port, cert, key = int(sys.argv[1]), sys.argv[2], sys.argv[3]
S = 'localhost:%d' % port
ME = '@ada:' + S
PASSWORD = 's3creté'
TOKEN = 'syt_tok'

lock = threading.Condition()
pending = []          # (section, room, payload) waiting for the next sync
batch = [1]
token_ok = [True]
txns = {}
limited_once = [False]
seq = [100]


def out(*a):
    print(*a, flush=True)


def ev(sender, body, msgtype='m.text', **extra):
    seq[0] += 1
    e = {'type': 'm.room.message', 'sender': sender, 'event_id': '$e%d' % seq[0],
         'origin_server_ts': 1767225600000 + seq[0] * 1000, 'content': {'msgtype': msgtype, 'body': body}}
    e['content'].update(extra.pop('content', {}))
    e.update(extra)
    return e


def state(t, content, key=''):
    return {'type': t, 'state_key': key, 'sender': '@bob:' + S, 'content': content, 'event_id': '$s', 'origin_server_ts': 1}


def joined(timeline=(), st=(), summary=None, limited=False):
    r = {'timeline': {'events': list(timeline), 'limited': limited, 'prev_batch': 'p'},
         'state': {'events': list(st)}, 'account_data': {'events': [{'type': 'x', 'content': {'a': [[[{'b': [1]}]]]}}]},
         'unread_notifications': {'highlight_count': 0, 'notification_count': 1}}
    if summary:
        r['summary'] = summary
    return r


def initial():
    deep = {'k': 1}
    for _ in range(30):
        deep = {'k': deep}
    return {
        'next_batch': 's1',
        'account_data': {'events': [{'type': 'deep', 'content': deep}]},
        'device_lists': {'changed': []},
        'rooms': {
            'join': {
                '!lobby:' + S: joined(
                    timeline=[ev('@bob:' + S, 'Welcome to the café, everyone'),
                              ev(ME, 'my old message'),
                              ev('@bob:' + S, 'line one\nline two')],
                    st=[state('m.room.name', {'name': 'Lobby'}), state('m.room.canonical_alias', {'alias': '#lobby:' + S})],
                    summary={'m.heroes': ['@bob:' + S], 'm.joined_member_count': 5}),
                '!dm:' + S: joined(
                    timeline=[ev('@carol:' + S, 'psst')],
                    summary={'m.heroes': ['@carol:' + S], 'm.joined_member_count': 2, 'm.invited_member_count': 0}),
                '!sec:' + S: joined(
                    timeline=[{'type': 'm.room.encrypted', 'sender': '@bob:' + S, 'event_id': '$x', 'origin_server_ts': 1767225600000,
                               'content': {'algorithm': 'm.megolm.v1.aes-sha2', 'ciphertext': 'AAAA'}}],
                    st=[state('m.room.name', {'name': 'Secret'}), state('m.room.encryption', {'algorithm': 'm.megolm.v1.aes-sha2'})]),
            },
            'invite': {
                '!party:' + S: {'invite_state': {'events': [
                    {'type': 'm.room.name', 'state_key': '', 'sender': '@dave:' + S, 'content': {'name': 'Party'}},
                    {'type': 'm.room.member', 'state_key': ME, 'sender': '@dave:' + S, 'content': {'membership': 'invite'}}]}},
            },
        },
    }


def push(section, room, payload):
    with lock:
        pending.append((section, room, payload))
        lock.notify_all()


def later(delay, section, room, payload):
    threading.Timer(delay, push, (section, room, payload)).start()


class H(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *a):
        pass

    def body(self):
        n = int(self.headers.get('Content-Length') or 0)
        return json.loads(self.rfile.read(n) or b'{}') if n else {}

    def reply(self, code, obj, chunked=False, close=False):
        data = json.dumps(obj, ensure_ascii=True).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        if close:
            self.send_header('Connection', 'close')
            self.close_connection = True
        if chunked:
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            i, sizes, k = 0, [7, 1, 300, 13, 4096], 0
            while i < len(data):
                part = data[i:i + sizes[k % len(sizes)]]
                self.wfile.write(b'%x\r\n%s\r\n' % (len(part), part))
                i += len(part)
                k += 1
            self.wfile.write(b'0\r\n\r\n')
        else:
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        self.wfile.flush()

    def authed(self):
        auth = self.headers.get('Authorization')
        if (auth == 'Bearer ' + TOKEN and token_ok[0]) or auth == 'Bearer syt_other':
            return True
        self.reply(401, {'errcode': 'M_UNKNOWN_TOKEN', 'error': 'Invalid access token passed.'})
        return False

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        qs = urllib.parse.parse_qs(u.query)
        if u.path == '/.well-known/matrix/client':
            out('wellknown')
            return self.reply(200, {'m.homeserver': {'base_url': 'https://' + S + '/'}})
        if not self.authed():
            return
        if u.path == '/_matrix/client/v3/account/whoami':
            out('whoami')
            return self.reply(200, {'user_id': ME, 'device_id': 'DEV'})
        if u.path == '/_matrix/client/v3/sync':
            f = json.loads(qs['filter'][0])
            assert f['room']['timeline']['limit'] > 0
            since = qs.get('since', [''])[0]
            timeout = int(qs.get('timeout', ['0'])[0]) / 1000.0
            if not since:
                out('sync initial')
                return self.reply(200, initial(), chunked=True)
            end = time.time() + timeout
            with lock:
                while not pending and time.time() < end:
                    lock.wait(end - time.time())
                got = pending[:]
                del pending[:]
                batch[0] += 1
            r = {'next_batch': 's%d' % batch[0], 'rooms': {}}
            for section, room, payload in got:
                r['rooms'].setdefault(section, {})
                if section == 'join':
                    j = r['rooms']['join'].setdefault(room, joined())
                    j['timeline']['events'] += payload.get('timeline', [])
                    j['state']['events'] += payload.get('state', [])
                    if 'summary' in payload:
                        j['summary'] = payload['summary']
                else:
                    r['rooms'][section][room] = payload
            return self.reply(200, r, chunked=True)
        self.reply(404, {'errcode': 'M_UNRECOGNIZED', 'error': 'Unrecognized request'})

    def do_POST(self):
        u = urllib.parse.urlparse(self.path)
        b = self.body()
        if u.path == '/_matrix/client/v3/login':
            ok = (b.get('type') == 'm.login.password' and b.get('identifier', {}).get('user') in (ME, 'ada')
                  and b.get('password') == PASSWORD and b.get('initial_device_display_name') == 'Pico-COMP')
            out('login', 'ok' if ok else 'bad', repr(b.get('password')))
            if not ok:
                return self.reply(403, {'errcode': 'M_FORBIDDEN', 'error': 'Invalid username or password'})
            token_ok[0] = True
            return self.reply(200, {'user_id': ME, 'access_token': TOKEN, 'device_id': 'DEV'})
        if not self.authed():
            return
        p = urllib.parse.unquote(u.path)
        if p.startswith('/_matrix/client/v3/join/'):
            room = p[len('/_matrix/client/v3/join/'):]
            out('join', room)
            rid = '!pico:' + S if room.startswith('#pico') else room
            name = 'Pico' if rid.startswith('!pico') else 'Party'
            push('join', rid, {'state': [state('m.room.name', {'name': name})],
                               'timeline': [ev('@bob:' + S, 'Welcome to ' + name)]})
            return self.reply(200, {'room_id': rid}, close=True)
        if p.startswith('/_matrix/client/v3/rooms/') and p.endswith('/leave'):
            room = p.split('/')[5]
            out('leave', room)
            push('leave', room, {'timeline': {'events': []}})
            return self.reply(200, {})
        if p == '/_matrix/client/v3/createRoom':
            out('create', json.dumps(b.get('invite')), b.get('is_direct'), b.get('preset'))
            rid = '!dm2:' + S
            push('join', rid, {'summary': {'m.heroes': [b['invite'][0]], 'm.joined_member_count': 1, 'm.invited_member_count': 1}})
            return self.reply(200, {'room_id': rid})
        if p == '/_matrix/client/v3/logout':
            out('logout')
            token_ok[0] = False
            return self.reply(200, {})
        self.reply(404, {'errcode': 'M_UNRECOGNIZED', 'error': 'Unrecognized request'})

    def do_PUT(self):
        u = urllib.parse.urlparse(self.path)
        b = self.body()
        if not self.authed():
            return
        p = urllib.parse.unquote(u.path)
        parts = p.split('/')
        if '/send/m.room.message/' in p:
            room, txn = parts[5], parts[8]
            if not limited_once[0]:
                limited_once[0] = True
                out('ratelimited')
                return self.reply(429, {'errcode': 'M_LIMIT_EXCEEDED', 'error': 'Too many requests', 'retry_after_ms': 300})
            first = txn not in txns
            txns.setdefault(txn, '$t%d' % len(txns))
            out('send', room, b.get('msgtype'), repr(b.get('body')), 'new' if first else 'again')
            if first:
                e = ev(ME, b.get('body'), b.get('msgtype'), unsigned={'transaction_id': txn})
                push('join', room, {'timeline': [e]})
                if 'ping' in b.get('body', ''):
                    later(0.2, 'join', room, {'timeline': [
                        ev('@bob:' + S, '> <%s> %s\n\nPong, ada!' % (ME, b['body']),
                           content={'m.relates_to': {'m.in_reply_to': {'event_id': '$q'}}})]})
                if b.get('body') == 'hi there':
                    later(1.0, 'join', '!dm:' + S, {'timeline': [ev('@carol:' + S, 'are you there?')]})
            return self.reply(200, {'event_id': txns[txn]})
        if p.endswith('/displayname'):
            out('name', repr(b.get('displayname')))
            return self.reply(200, {})
        self.reply(404, {'errcode': 'M_UNRECOGNIZED', 'error': 'Unrecognized request'})


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        pass                    # the client hung up mid-answer (a long poll it no longer needs)

    def get_request(self):
        sock, addr = super().get_request()
        return ctx.wrap_socket(sock, server_side=True), addr


ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(cert, key)
srv = Server(('127.0.0.1', port), H)
out('ready')
srv.serve_forever()
