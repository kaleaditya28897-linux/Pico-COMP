#!/usr/bin/env python3
"""An independent Olm/Megolm peer for test_olm.c, using vodozemac (Matrix.org's Rust implementation).
One JSON request per line on stdin, one JSON answer per line on stdout. Binary values are unpadded
base64. Prints {"ready": true} first, or {"missing": "..."} when vodozemac is not installed."""
import base64, json, sys

try:
    import vodozemac as v
except ImportError as e:
    print(json.dumps({'missing': str(e)}), flush=True)
    sys.exit(0)


def b64(b):
    return base64.b64encode(b).decode().rstrip('=')


def unb64(s):
    return base64.b64decode(s + '=' * (-len(s) % 4))


acct = v.Account()
session = None
group = None
inbound = None
print(json.dumps({'ready': True}), flush=True)
for line in sys.stdin:
    r = json.loads(line)
    op = r['op']
    try:
        if op == 'account':
            acct.generate_one_time_keys(1)
            otk = list(acct.one_time_keys.values())[0]
            acct.mark_keys_as_published()
            out = {'curve': acct.curve25519_key.to_base64(), 'ed': acct.ed25519_key.to_base64(), 'otk': otk.to_base64()}
        elif op == 'outbound':        # the peer is Alice
            session = acct.create_outbound_session(v.Curve25519PublicKey.from_base64(r['curve']),
                                                   v.Curve25519PublicKey.from_base64(r['otk']))
            t, body = session.encrypt(r['plain'].encode()).to_parts()
            out = {'type': t, 'body': b64(body)}
        elif op == 'inbound':         # the peer is Bob
            msg = v.AnyOlmMessage.from_parts(0, unb64(r['body'])).to_pre_key()
            session, plain = acct.create_inbound_session(v.Curve25519PublicKey.from_base64(r['curve']), msg)
            out = {'plain': plain.decode()}
        elif op == 'encrypt':
            t, body = session.encrypt(r['plain'].encode()).to_parts()
            out = {'type': t, 'body': b64(body)}
        elif op == 'decrypt':
            out = {'plain': session.decrypt(v.AnyOlmMessage.from_parts(r['type'], unb64(r['body']))).decode()}
        elif op == 'group_new':
            group = v.GroupSession()
            out = {'session_key': group.session_key.to_base64(), 'session_id': group.session_id}
        elif op == 'group_encrypt':
            out = {'msg': group.encrypt(r['plain'].encode()).to_base64()}
        elif op == 'group_inbound':
            inbound = v.InboundGroupSession(v.SessionKey(r['session_key']))
            out = {'session_id': inbound.session_id, 'first': inbound.first_known_index}
        elif op == 'group_decrypt':
            d = inbound.decrypt(v.MegolmMessage.from_base64(r['msg']))
            out = {'plain': d.plaintext.decode(), 'index': d.message_index}
        elif op == 'group_export':
            out = {'key': inbound.export_at(r['index']).to_base64()}
        elif op == 'pk_encrypt':
            m = v.PkEncryption.from_key(v.Curve25519PublicKey.from_base64(r['pub'])).encrypt(r['plain'].encode())
            eph, mac, ct = m.to_base64()      # vodozemac's order
            out = {'ct': ct, 'mac': mac, 'eph': eph}
        elif op == 'pk_decrypt':
            d = v.PkDecryption.from_key(v.Curve25519SecretKey.from_base64(r['sk']))
            m = v.Message.from_base64(r['ct'], r['mac'], r['eph'])
            out = {'plain': d.decrypt(m).decode()}
        elif op == 'group_import':
            inbound = v.InboundGroupSession.import_session(v.ExportedSessionKey(r['key']))
            out = {'session_id': inbound.session_id, 'first': inbound.first_known_index}
        elif op == 'verify':
            v.Ed25519PublicKey.from_base64(r['pub']).verify_signature(r['msg'].encode(), v.Ed25519Signature.from_base64(r['sig']))
            out = {'ok': True}
        elif op == 'recovery_key':     # base58 of 0x8B 0x01 key parity, in groups of four
            raw = bytes([0x8B, 0x01]) + unb64(r['key'])
            p = 0
            for c in raw:
                p ^= c
            raw += bytes([p])
            alpha = '123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz'
            n, s58 = int.from_bytes(raw, 'big'), ''
            while n:
                n, d = divmod(n, 58)
                s58 = alpha[d] + s58
            out = {'text': ' '.join(s58[i:i + 4] for i in range(0, len(s58), 4))}
        elif op == 'ssss_encrypt':     # m.secret_storage.v1.aes-hmac-sha2, with the 'cryptography' package
            import hashlib, hmac, os
            from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
            from cryptography.hazmat.primitives.kdf.hkdf import HKDF
            from cryptography.hazmat.primitives import hashes
            key = unb64(r['key'])
            ks = HKDF(algorithm=hashes.SHA256(), length=64, salt=bytes(32), info=r['name'].encode()).derive(key)
            iv = bytearray(os.urandom(16))
            iv[8] &= 0x7f
            enc = Cipher(algorithms.AES(ks[:32]), modes.CTR(bytes(iv))).encryptor()
            ct = enc.update(r['plain'].encode()) + enc.finalize()
            mac = hmac.new(ks[32:], ct, hashlib.sha256).digest()
            out = {'iv': base64.b64encode(bytes(iv)).decode(), 'ct': base64.b64encode(ct).decode(),
                   'mac': base64.b64encode(mac).decode()}
        else:
            out = {'error': 'unknown op ' + op}
    except Exception as e:
        out = {'error': '%s: %s' % (type(e).__name__, e)}
    print(json.dumps(out), flush=True)
