#!/usr/bin/env python3
"""A small Matrix homeserver for test_chat.c (client-server API v3, the parts Chat uses), over TLS.
Usage: matrix_server.py <port> <cert.pem> <key.pem> [--e2e]. Prints 'ready', then one line per thing
the client did ('login ...', 'send ...', 'join ...'), which the test reads.

/sync answers are chunked in odd sizes and carry fields the client must skip (deep nesting, account
data, unicode escapes). The first message send is rate limited (429) once.

With --e2e (needs vodozemac, Matrix.org's Rust Olm/Megolm, and 'cryptography'), the other devices are
real: bob (BOBDEV, cross-signed; BOBOLD, only self-signed; BOBNEW later), dave (DAVEDEV) and ada's
own Element (ELEMENT). They claim the client's one-time keys, send it room keys and encrypted
messages, decrypt what it sends, and ada's account has secret storage (recovery key printed as
'recovery <key>') and a key backup that holds the key of an older message. Key JSON is sent in a
non-canonical order with unicode escapes, so the client's canonical JSON is tested too."""
import base64, hashlib, hmac, json, os, ssl, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

port, cert, key = int(sys.argv[1]), sys.argv[2], sys.argv[3]
E2E = '--e2e' in sys.argv
if E2E:
    import vodozemac as v
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    from cryptography.hazmat.primitives.kdf.hkdf import HKDF

S = 'localhost:%d' % port
ME = '@ada:' + S
BOB, DAVE = '@bob:' + S, '@dave:' + S
SEC = '!sec:' + S
PASSWORD = 's3creté'
TOKEN = 'syt_tok'
OLM = 'm.olm.v1.curve25519-aes-sha2'
MEGOLM = 'm.megolm.v1.aes-sha2'

lock = threading.Condition()
pending = []          # (section, room, payload) waiting for the next sync
batch = [1]
token_ok = [True]
txns = {}
limited_once = [False]
seq = [100]


def out(*a):
    print(*a, flush=True)


def seg(path, i):
    """Path segment i, unescaped after splitting: session IDs may contain '/' (sent as %2F)."""
    return urllib.parse.unquote(path.split('/')[i])


def b64(b):
    return base64.b64encode(b).decode().rstrip('=')


def unb64(s):
    return base64.b64decode(s + '=' * (-len(s) % 4))


def canonical(o):
    o = {k: x for k, x in o.items() if k not in ('signatures', 'unsigned')}
    return json.dumps(o, sort_keys=True, separators=(',', ':'), ensure_ascii=False).encode()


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


# ---------- end-to-end encryption: the other devices ----------

members = {SEC: {ME: 'join', BOB: 'join', DAVE: 'join'}}
our = {'keys': None, 'otks': {}, 'fallback': None}      # what the client uploaded


class XS:
    """a user's cross-signing keys"""
    def __init__(self, user):
        self.user = user
        self.master = Ed25519PrivateKey.generate()
        self.ssk = Ed25519PrivateKey.generate()
        self.master_pub = b64(self.master.public_key().public_bytes_raw())
        self.ssk_pub = b64(self.ssk.public_key().public_bytes_raw())

    def objects(self):
        m = {'user_id': self.user, 'usage': ['master'], 'keys': {'ed25519:' + self.master_pub: self.master_pub}}
        s = {'keys': {'ed25519:' + self.ssk_pub: self.ssk_pub}, 'usage': ['self_signing'], 'user_id': self.user}
        s['signatures'] = {self.user: {'ed25519:' + self.master_pub: b64(self.master.sign(canonical(s)))}}
        return m, s

    def sign_device(self, d):
        d.setdefault('signatures', {}).setdefault(self.user, {})['ed25519:' + self.ssk_pub] = b64(self.ssk.sign(canonical(d)))


class Peer:
    def __init__(self, user, dev, cross=True):
        self.user, self.dev, self.cross = user, dev, cross
        self.acct = v.Account()
        self.curve = self.acct.curve25519_key.to_base64()
        self.ed = self.acct.ed25519_key.to_base64()
        self.sessions = {}            # the client's Curve25519 key -> Olm session
        self.inbound = {}             # session ID -> InboundGroupSession

    def device_keys(self):
        # deliberately not in canonical order, with a display name to be left out of the signature
        d = {'user_id': self.user, 'keys': {'ed25519:' + self.dev: self.ed, 'curve25519:' + self.dev: self.curve},
             'device_id': self.dev, 'algorithms': [OLM, MEGOLM]}
        d['signatures'] = {self.user: {'ed25519:' + self.dev: self.acct.sign(canonical(d)).to_base64()}}
        if self.cross:
            xs[self.user].sign_device(d)
        d['unsigned'] = {'device_display_name': 'Téléphone'}
        return d

    def olm_to_client(self, payload):
        """an Olm-encrypted to-device event for the client (a new session to one of its keys if needed)"""
        their = our['keys']['keys']['curve25519:DEV']
        s = self.sessions.get(their)
        if not s:
            kid, k = our['otks'].popitem()
            s = self.acct.create_outbound_session(v.Curve25519PublicKey.from_base64(their), v.Curve25519PublicKey.from_base64(k))
            self.sessions[their] = s
        t, body = s.encrypt(json.dumps(payload).encode()).to_parts()
        return {'type': 'm.room.encrypted', 'sender': self.user,
                'content': {'algorithm': OLM, 'sender_key': self.curve, 'ciphertext': {their: {'type': t, 'body': b64(body)}}}}

    def room_key(self, room, g):
        return self.olm_to_client({'type': 'm.room_key', 'content': {'algorithm': MEGOLM, 'room_id': room,
                                   'session_id': g.session_id, 'session_key': g.session_key.to_base64()},
                                   'sender': self.user, 'sender_device': self.dev, 'keys': {'ed25519': self.ed},
                                   'recipient': ME, 'recipient_keys': {'ed25519': our['keys']['keys']['ed25519:DEV']}})


def enc_ev(sender, peer, g, body, event_id=None):
    seq[0] += 1
    pt = {'type': 'm.room.message', 'content': {'msgtype': 'm.text', 'body': body}, 'room_id': SEC}
    return {'type': 'm.room.encrypted', 'sender': sender, 'event_id': event_id or '$x%d' % seq[0],
            'origin_server_ts': 1767225600000 + seq[0] * 1000,
            'content': {'algorithm': MEGOLM, 'sender_key': peer.curve, 'ciphertext': g.encrypt(json.dumps(pt).encode()).to_base64(),
                        'session_id': g.session_id, 'device_id': peer.dev}}


def recovery_text(raw):
    data = bytes([0x8B, 0x01]) + raw
    p = 0
    for c in data:
        p ^= c
    data += bytes([p])
    alpha = '123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz'
    n, s58 = int.from_bytes(data, 'big'), ''
    while n:
        n, d = divmod(n, 58)
        s58 = alpha[d] + s58
    return ' '.join(s58[i:i + 4] for i in range(0, len(s58), 4))


def ssss(key, name, plain):
    ks = HKDF(algorithm=hashes.SHA256(), length=64, salt=bytes(32), info=name.encode()).derive(key)
    iv = bytearray(os.urandom(16))
    iv[8] &= 0x7f
    enc = Cipher(algorithms.AES(ks[:32]), modes.CTR(bytes(iv))).encryptor()
    ct = enc.update(plain) + enc.finalize()
    mac = hmac.new(ks[32:], ct, hashlib.sha256).digest()
    return {'iv': base64.b64encode(bytes(iv)).decode(), 'ciphertext': base64.b64encode(ct).decode(),
            'mac': base64.b64encode(mac).decode()}


if E2E:
    xs = {u: XS(u) for u in (ME, BOB, DAVE)}
    peers = {p.dev: p for p in (Peer(BOB, 'BOBDEV'), Peer(BOB, 'BOBOLD', cross=False), Peer(DAVE, 'DAVEDEV'),
                                Peer(ME, 'ELEMENT'))}
    devices = {ME: ['ELEMENT'], BOB: ['BOBDEV', 'BOBOLD'], DAVE: ['DAVEDEV']}
    s0 = v.GroupSession()             # bob's older session: its key is only in the key backup
    s1 = v.GroupSession()             # the one bob shares with the client
    ib0 = v.InboundGroupSession(s0.session_key)       # at index 0, before the message
    old_msg = enc_ev(BOB, peers['BOBDEV'], s0, 'an old secret')
    hello = []
    # secret storage and the key backup
    rk = os.urandom(32)
    out('recovery', recovery_text(rk))
    out('wrongkey', recovery_text(os.urandom(32)))
    backup_sk = v.Curve25519SecretKey()
    account_data = {
        'm.secret_storage.default_key': {'key': 'kid1'},
        'm.secret_storage.key.kid1': dict(algorithm='m.secret_storage.v1.aes-hmac-sha2',
                                          **{k: x for k, x in ssss(rk, '', bytes(32)).items() if k != 'ciphertext'}),
        'm.cross_signing.self_signing': {'encrypted': {'kid1': ssss(rk, 'm.cross_signing.self_signing',
                                         base64.b64encode(xs[ME].ssk.private_bytes_raw()).decode().encode())}},
        'm.megolm_backup.v1': {'encrypted': {'kid1': ssss(rk, 'm.megolm_backup.v1', backup_sk.to_base64().encode())}},
    }
    backup = {}
    data = json.dumps({'algorithm': MEGOLM, 'sender_key': peers['BOBDEV'].curve,
                       'session_key': ib0.export_at(0).to_base64(), 'sender_claimed_keys': {'ed25519': peers['BOBDEV'].ed},
                       'forwarding_curve25519_key_chain': []}).encode()
    eph, mac, ct = v.PkEncryption.from_key(backup_sk.public_key()).encrypt(data).to_base64()
    backup[(SEC, s0.session_id)] = {'first_message_index': 0, 'forwarded_count': 0, 'is_verified': False,
                                    'session_data': {'ephemeral': eph, 'ciphertext': ct, 'mac': mac}}
    shared = {}                        # session ID -> devices that got it from the client
    sent_sid = []


def sec_timeline():
    if not E2E:
        return [{'type': 'm.room.encrypted', 'sender': '@bob:' + S, 'event_id': '$x', 'origin_server_ts': 1767225600000,
                 'content': {'algorithm': 'm.megolm.v1.aes-sha2', 'ciphertext': 'AAAA'}}]
    return [old_msg] + hello


histories = {}


def history(room, make):
    """A room's past events, made once: like a real server, a later initial sync sends the same events."""
    if room not in histories:
        histories[room] = make()
    return histories[room]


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
                    timeline=history('lobby', lambda: [ev('@bob:' + S, 'Welcome to the café, everyone'),
                                                      ev(ME, 'my old message'),
                                                      ev('@bob:' + S, 'line one\nline two')]),
                    st=[state('m.room.name', {'name': 'Lobby'}), state('m.room.canonical_alias', {'alias': '#lobby:' + S})],
                    summary={'m.heroes': ['@bob:' + S], 'm.joined_member_count': 5}),
                '!dm:' + S: joined(
                    timeline=history('dm', lambda: [ev('@carol:' + S, 'psst')]),
                    summary={'m.heroes': ['@carol:' + S], 'm.joined_member_count': 2, 'm.invited_member_count': 0}),
                SEC: joined(
                    timeline=sec_timeline(),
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


def e2e_counts(r):
    r['device_one_time_keys_count'] = {'signed_curve25519': len(our['otks'])}
    if our['fallback']:
        r['device_unused_fallback_key_types'] = ['signed_curve25519']


def bob_hello():
    """bob shares a session and writes in it: the message comes before its key in the same sync"""
    key = peers['BOBDEV'].room_key(SEC, s1)           # the key at index 0, then the message
    hello.append(enc_ev(BOB, peers['BOBDEV'], s1, 'hello from bob'))
    push('join', SEC, {'timeline': [hello[0]]})
    push('to_device', None, key)
    out('bob shared', s1.session_id)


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

    def not_found(self):
        self.reply(404, {'errcode': 'M_NOT_FOUND', 'error': 'Not found'})

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        qs = urllib.parse.parse_qs(u.query)
        if u.path == '/.well-known/matrix/client':
            out('wellknown')
            return self.reply(200, {'m.homeserver': {'base_url': 'https://' + S + '/'}})
        if not self.authed():
            return
        p = urllib.parse.unquote(u.path)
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
                r = initial()
                e2e_counts(r)
                return self.reply(200, r, chunked=True)
            end = time.time() + timeout
            with lock:
                while not pending and time.time() < end:
                    lock.wait(end - time.time())
                got = pending[:]
                del pending[:]
                batch[0] += 1
            r = {'next_batch': 's%d' % batch[0]}
            for section, room, payload in got:          # sections in the order they were pushed
                if section == 'to_device':
                    r.setdefault('to_device', {'events': []})['events'].append(payload)
                    continue
                if section == 'device_lists':
                    r.setdefault('device_lists', {'changed': []})['changed'].append(payload)
                    continue
                rooms = r.setdefault('rooms', {})
                rooms.setdefault(section, {})
                if section == 'join':
                    j = rooms['join'].setdefault(room, joined())
                    j['timeline']['events'] += payload.get('timeline', [])
                    j['state']['events'] += payload.get('state', [])
                    if 'summary' in payload:
                        j['summary'] = payload['summary']
                else:
                    rooms[section][room] = payload
            r.setdefault('rooms', {})
            e2e_counts(r)
            return self.reply(200, r, chunked=True)
        if p.startswith('/_matrix/client/v3/rooms/') and p.endswith('/members'):
            room = p.split('/')[5]
            out('members', room)
            m = members.get(room, {ME: 'join'})
            chunk = [{'type': 'm.room.member', 'state_key': who, 'sender': who, 'event_id': '$m',
                      'content': {'membership': ms, 'displayname': who[1:].split(':')[0]}} for who, ms in m.items()]
            chunk.append({'type': 'm.room.member', 'state_key': '@banned:' + S, 'content': {'membership': 'ban'}})
            return self.reply(200, {'chunk': chunk})
        if E2E and '/account_data/' in p:
            t = p.split('/account_data/')[1]
            out('account_data', t)
            return self.reply(200, account_data[t]) if t in account_data else self.not_found()
        if E2E and p == '/_matrix/client/v3/room_keys/version':
            out('backup version')
            return self.reply(200, {'algorithm': 'm.megolm_backup.v1.curve25519-aes-sha2', 'version': '7', 'count': 1,
                                    'etag': 'e', 'auth_data': {'public_key': backup_sk.public_key().to_base64()}})
        if E2E and p.startswith('/_matrix/client/v3/room_keys/keys/'):
            room, sid = seg(u.path, 6), seg(u.path, 7)
            out('backup get', room, sid, qs.get('version'))
            return self.reply(200, backup[(room, sid)]) if (room, sid) in backup else self.not_found()
        self.reply(404, {'errcode': 'M_UNRECOGNIZED', 'error': 'Unrecognized request'})

    def keys_query(self, b):
        r = {'device_keys': {}, 'failures': {}, 'master_keys': {}, 'self_signing_keys': {}}
        for user in b.get('device_keys', {}):
            r['device_keys'][user] = {}
            if user == ME and our['keys']:
                r['device_keys'][user]['DEV'] = our['keys']
            if E2E:
                for dev in devices.get(user, []):
                    r['device_keys'][user][dev] = peers[dev].device_keys()
                if user in xs:
                    r['master_keys'][user], r['self_signing_keys'][user] = xs[user].objects()
        out('query', ' '.join(sorted(b.get('device_keys', {}))))
        # self-signing keys before master keys: the client must not depend on the order
        return {'self_signing_keys': r['self_signing_keys'], 'device_keys': r['device_keys'],
                'master_keys': r['master_keys'], 'failures': {}}

    def to_device(self, b):
        for user, devs in b['messages'].items():
            for dev, content in devs.items():
                if not E2E or dev not in peers:
                    out('todevice', user, dev, 'unknown')
                    continue
                peer = peers[dev]
                c = content['ciphertext'][peer.curve]
                sk = content['sender_key']
                if c['type'] == 0 and not (sk in peer.sessions and
                                           peer.sessions[sk].session_matches(v.AnyOlmMessage.from_parts(0, unb64(c['body'])).to_pre_key())):
                    msg = v.AnyOlmMessage.from_parts(0, unb64(c['body'])).to_pre_key()
                    s, pt = peer.acct.create_inbound_session(v.Curve25519PublicKey.from_base64(sk), msg)
                    peer.sessions[sk] = s
                elif c['type'] == 0:          # the same session again, until we answer
                    pt = peer.sessions[sk].decrypt(v.AnyOlmMessage.from_parts(0, unb64(c['body'])))
                else:
                    pt = peer.sessions[sk].decrypt(v.AnyOlmMessage.from_parts(1, unb64(c['body'])))
                m = json.loads(pt)
                ok = (m['sender'] == ME and m['recipient'] == user and m['recipient_keys']['ed25519'] == peer.ed and
                      m['keys']['ed25519'] == our['keys']['keys']['ed25519:DEV'] and m['sender_device'] == 'DEV')
                if m['type'] == 'm.room_key' and ok:
                    k = m['content']
                    peer.inbound[k['session_id']] = v.InboundGroupSession(v.SessionKey(k['session_key']))
                    shared.setdefault(k['session_id'], set()).add(dev)
                    out('room_key', dev, k['room_id'], k['session_id'], 'type%d' % c['type'])
                else:
                    out('todevice', dev, 'bad', m.get('type'))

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
            enc = [x for x in b.get('initial_state', []) if x.get('type') == 'm.room.encryption']
            out('created encrypted' if enc and enc[0]['content'].get('algorithm') == MEGOLM else 'created plain')
            members[rid] = {ME: 'join', b['invite'][0]: 'invite'}
            push('join', rid, {'summary': {'m.heroes': [b['invite'][0]], 'm.joined_member_count': 1, 'm.invited_member_count': 1}})
            return self.reply(200, {'room_id': rid})
        if p == '/_matrix/client/v3/logout':
            out('logout')
            token_ok[0] = False
            return self.reply(200, {})
        if p == '/_matrix/client/v3/keys/upload':
            first = our['keys'] is None
            if 'device_keys' in b:
                d = b['device_keys']
                if E2E:
                    v.Ed25519PublicKey.from_base64(d['keys']['ed25519:DEV']).verify_signature(
                        canonical(d), v.Ed25519Signature.from_base64(d['signatures'][ME]['ed25519:DEV']))
                our['keys'] = d
                out('keys device', d['device_id'], ' '.join(d['algorithms']))
            ed = our['keys']['keys']['ed25519:DEV'] if our['keys'] else None
            for kind in ('one_time_keys', 'fallback_keys'):
                for kid, k in b.get(kind, {}).items():
                    if E2E:
                        v.Ed25519PublicKey.from_base64(ed).verify_signature(
                            canonical(k), v.Ed25519Signature.from_base64(k['signatures'][ME]['ed25519:DEV']))
                    if kind == 'fallback_keys':
                        assert k.get('fallback') is True
                        our['fallback'] = (kid, k['key'])
                        out('keys fallback', kid)
                    else:
                        our['otks'][kid] = k['key']
            if b.get('one_time_keys'):
                out('keys otk', len(b['one_time_keys']), 'now', len(our['otks']))
            if E2E and len(our['otks']) >= 20 and not hello:
                bob_hello()
            return self.reply(200, {'one_time_key_counts': {'signed_curve25519': len(our['otks'])}})
        if p == '/_matrix/client/v3/keys/query':
            return self.reply(200, self.keys_query(b))
        if p == '/_matrix/client/v3/keys/claim' and E2E:
            r = {'one_time_keys': {}, 'failures': {}}
            for user, devs in b['one_time_keys'].items():
                for dev in devs:
                    peer = peers[dev]
                    peer.acct.generate_one_time_keys(1)
                    kid, k = list(peer.acct.one_time_keys.items())[0]
                    peer.acct.mark_keys_as_published()
                    obj = {'key': k.to_base64()}
                    obj['signatures'] = {user: {'ed25519:' + dev: peer.acct.sign(canonical(obj)).to_base64()}}
                    r['one_time_keys'].setdefault(user, {})[dev] = {'signed_curve25519:' + kid: obj}
                    out('claim', dev)
            return self.reply(200, r)
        if p == '/_matrix/client/v3/keys/signatures/upload' and E2E:
            d = b[ME]['DEV']
            sig = d['signatures'][ME]['ed25519:' + xs[ME].ssk_pub]
            xs[ME].ssk.public_key().verify(unb64(sig), canonical(d))     # raises if wrong
            xs[ME].sign_device(our['keys'])
            out('cross-signed DEV')
            return self.reply(200, {'failures': {}})
        self.reply(404, {'errcode': 'M_UNRECOGNIZED', 'error': 'Unrecognized request'})

    def do_PUT(self):
        u = urllib.parse.urlparse(self.path)
        b = self.body()
        if not self.authed():
            return
        p = urllib.parse.unquote(u.path)
        parts = [urllib.parse.unquote(x) for x in u.path.split('/')]   # IDs may hold an escaped '/'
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
            return self.reply(200, {'event_id': txns[txn]})
        if '/send/m.room.encrypted/' in p:
            room, txn = parts[5], parts[8]
            first = txn not in txns
            txns.setdefault(txn, '$t%d' % len(txns))
            assert b['algorithm'] == MEGOLM and b['device_id'] == 'DEV' and b['sender_key'] == our['keys']['keys']['curve25519:DEV']
            body, msgtype = '?', '?'
            if E2E:
                for peer in peers.values():
                    if b['session_id'] in peer.inbound:
                        pt = json.loads(peer.inbound[b['session_id']].decrypt(v.MegolmMessage.from_base64(b['ciphertext'])).plaintext)
                        assert pt['room_id'] == room and pt['type'] == 'm.room.message'
                        body, msgtype = pt['content']['body'], pt['content']['msgtype']
                        break
                if first:
                    sent_sid.append(b['session_id'])
            out('send', room, 'encrypted', msgtype, repr(body), 'new' if first else 'again',
                'to=' + ','.join(sorted(shared.get(b['session_id'], []))) if E2E else '')
            if first:
                push('join', room, {'timeline': [{'type': 'm.room.encrypted', 'sender': ME, 'event_id': txns[txn],
                                                  'origin_server_ts': int(time.time() * 1000), 'content': b,
                                                  'unsigned': {'transaction_id': txn}}]})
                if room == '!dm2:' + S:                # the new direct chat's first message
                    later(1.0, 'join', '!dm:' + S, {'timeline': [ev('@carol:' + S, 'are you there?')]})
                elif E2E and body == 'again':          # bob's new device
                    peers['BOBNEW'] = Peer(BOB, 'BOBNEW')
                    devices[BOB].append('BOBNEW')
                    push('device_lists', None, BOB)
                elif E2E and body == 'third':          # dave leaves
                    del members[SEC][DAVE]
                    seq[0] += 1
                    push('join', SEC, {'timeline': [{'type': 'm.room.member', 'state_key': DAVE, 'sender': DAVE,
                                                     'event_id': '$leave', 'origin_server_ts': 1767225600000 + seq[0] * 1000,
                                                     'content': {'membership': 'leave'}}]})
                elif E2E and body == 'fourth':         # a replay, and someone else using bob's session
                    replay = dict(hello[0], event_id='$replayed')
                    push('join', SEC, {'timeline': [replay, enc_ev('@mallory:' + S, peers['BOBDEV'], s1, 'trust me')]})
            return self.reply(200, {'event_id': txns[txn]})
        if p.startswith('/_matrix/client/v3/sendToDevice/m.room.encrypted/'):
            self.to_device(b)
            return self.reply(200, {})
        if E2E and p.startswith('/_matrix/client/v3/room_keys/keys/'):
            room, sid = parts[6], parts[7]
            assert b['session_data']['ephemeral'] and b['first_message_index'] >= 0
            out('backup put', room, sid)
            backup[(room, sid)] = b
            return self.reply(200, {'etag': 'e2', 'count': len(backup)})
        if p.endswith('/displayname'):
            out('name', repr(b.get('displayname')))
            return self.reply(200, {})
        self.reply(404, {'errcode': 'M_UNRECOGNIZED', 'error': 'Unrecognized request'})


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        if not isinstance(sys.exc_info()[1], (ConnectionError, ssl.SSLError, BrokenPipeError)):
            import traceback
            traceback.print_exc()       # an assertion in a handler: shows in the test's output
        # else the client hung up mid-answer (a long poll it no longer needs)

    def get_request(self):
        sock, addr = super().get_request()
        return ctx.wrap_socket(sock, server_side=True), addr


ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(cert, key)
srv = Server(('127.0.0.1', port), H)
out('ready')
srv.serve_forever()
