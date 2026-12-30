#!/usr/bin/env python3
"""A TLS 1.3 server that can misbehave, for tls13_tests.sh.

  tls13_server.py PKI_DIR       prints "MODE PORT" lines, then serves forever

Every mode has its own port. Needs the `cryptography` package.
"""
import hashlib, hmac, os, random, socket, struct, sys, threading
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

PKI = sys.argv[1]
MODES = """good split bytes padded joined ccs certreq keyupdate tickets no-verify no-cert
only-finished reorder bad-signature client-signature stale-signature bad-finished
extra-after-hello extra-after-finished zero-share session-id retry tls12 cipher ccs-twice
early-data huge-message garbage alert cut bad-record slow empty-list bad-lengths random""".split()
DATA = bytes(i * 7 & 255 for i in range(40000))


def rd(name):
    return open(os.path.join(PKI, name), "rb").read()


KEY = serialization.load_pem_private_key(rd("good.key"), None)
CHAIN = [rd("good.der"), rd("mid.der")]


def label(secret, name, ctx, n):
    full = b"tls13 " + name
    info = struct.pack(">HB", n, len(full)) + full + bytes([len(ctx)]) + ctx
    out, t, i = b"", b"", 1
    while len(out) < n:
        t = hmac.new(secret, t + info + bytes([i]), "sha256").digest()
        out += t
        i += 1
    return out[:n]


def extract(salt, ikm):
    return hmac.new(salt, ikm, "sha256").digest()


def msg(kind, body):
    return bytes([kind]) + len(body).to_bytes(3, "big") + body


def damage(b):
    """One random change that is never a no-op."""
    b, i, how = bytearray(b), random.randrange(len(b)), random.randrange(4)
    if how == 0:
        b[i] ^= random.randrange(1, 256)
    elif how == 1:
        del b[i:i + random.randrange(1, 40)]
    elif how == 2:
        b[i:i] = os.urandom(random.randrange(1, 40))
    else:
        b[i] = 255 if b[i] != 255 else 0
    return bytes(b)


class Keys:
    def __init__(self, secret):
        self.secret, self.seq = secret, 0
        self.aead = AESGCM(label(secret, b"key", b"", 16))
        self.iv = int.from_bytes(label(secret, b"iv", b"", 12), "big")

    def nonce(self):
        n = (self.iv ^ self.seq).to_bytes(12, "big")
        self.seq += 1
        return n

    def seal(self, kind, data, pad=0):
        inner = data + bytes([kind]) + bytes(pad)
        head = b"\x17\x03\x03" + struct.pack(">H", len(inner) + 16)
        return head + self.aead.encrypt(self.nonce(), inner, head)

    def open(self, head, body):
        plain = self.aead.decrypt(self.nonce(), body, head).rstrip(b"\0")
        return plain[-1], plain[:-1]


def exact(s, n):
    b = b""
    while len(b) < n:
        d = s.recv(n - len(b))
        if not d:
            raise EOFError
        b += d
    return b


def record(s):
    head = exact(s, 5)
    return head, exact(s, struct.unpack(">H", head[3:])[0])


def serve(s, mode):
    ch = record(s)[1]
    if mode == "garbage":
        return s.sendall(b"HTTP/1.0 400 Bad Request\r\n\r\n")
    if mode == "alert":
        return s.sendall(b"\x15\x03\x03\x00\x02\x02\x28")
    sid = ch[39:71]
    at = ch.index(b"\x00\x33\x00\x26\x00\x24\x00\x1d\x00\x20") + 10
    priv = X25519PrivateKey.generate()
    share = priv.public_key().public_bytes_raw()
    shared = priv.exchange(X25519PublicKey.from_public_bytes(ch[at:at + 32]))
    if mode == "zero-share":
        share = shared = bytes(32)
    if mode == "session-id":
        sid = bytes(32)
    rand = os.urandom(32)
    if mode == "retry":
        rand = hashlib.sha256(b"HelloRetryRequest").digest()
    ext = b"\x00\x2b\x00\x02\x03\x04" + b"\x00\x33\x00\x24\x00\x1d\x00\x20" + share
    if mode == "tls12":
        ext = ext[6:]
    sh = msg(2, b"\x03\x03" + rand + b"\x20" + sid + (b"\x13\x03" if mode == "cipher" else b"\x13\x01")
             + b"\0" + struct.pack(">H", len(ext)) + ext)
    t = ch + sh
    H = lambda: hashlib.sha256(t).digest()
    plain = lambda b: b"\x16\x03\x03" + struct.pack(">H", len(b)) + b
    where = random.randrange(5) if mode == "random" else -1
    if where == 0:
        return s.sendall(plain(damage(sh)))
    if mode == "bytes":
        for i in range(0, len(sh), 7):
            s.sendall(plain(sh[i:i + 7]))
    else:
        s.sendall(plain(sh + (msg(8, b"\0\0") if mode == "extra-after-hello" else b"")))
    empty = hashlib.sha256(b"").digest()
    hs = extract(label(extract(bytes(32), bytes(32)), b"derived", empty, 32), shared)
    tx, rx = Keys(label(hs, b"s hs traffic", H(), 32)), Keys(label(hs, b"c hs traffic", H(), 32))
    ccs = b"\x14\x03\x03\x00\x01\x01"
    if mode in ("ccs", "ccs-twice"):
        s.sendall(ccs * (2 if mode == "ccs-twice" else 1))

    flight = [msg(8, b"\0\0")]
    if mode == "certreq":
        flight.append(msg(13, b"\0\0\x08\x00\x0d\x00\x04\x00\x02\x08\x04"))
    certs = b"".join(len(c).to_bytes(3, "big") + c + b"\0\0" for c in CHAIN)
    if mode == "empty-list":
        certs = b""
    body = b"\0" + len(certs).to_bytes(3, "big") + certs
    if mode == "bad-lengths":
        body = b"\0" + len(certs).to_bytes(3, "big") + b"\xff\xff\xff" + certs[3:]
    cert = msg(11, body)
    if mode == "huge-message":
        cert = b"\x0b\xff\xff\xff" + bytes(16000)
    t0, t = t, t + b"".join(flight)
    who = b"client" if mode == "client-signature" else b"server"
    th = hashlib.sha256(t + cert).digest() if mode != "stale-signature" else H()
    content = b" " * 64 + b"TLS 1.3, " + who + b" CertificateVerify\0" + th
    sig = KEY.sign(content, padding.PSS(padding.MGF1(hashes.SHA256()), 32), hashes.SHA256())
    if mode == "bad-signature":
        sig = sig[:-1] + bytes([sig[-1] ^ 1])
    verify = msg(15, b"\x08\x04" + struct.pack(">H", len(sig)) + sig)
    middle = {"no-verify": [cert], "no-cert": [verify], "only-finished": [],
              "reorder": [verify, cert]}.get(mode, [cert, verify])
    flight += middle
    t = t0 + b"".join(flight)
    fin = hmac.new(label(tx.secret, b"finished", b"", 32), H(), "sha256").digest()
    if mode == "bad-finished":
        fin = fin[:-1] + bytes([fin[-1] ^ 1])
    flight.append(msg(20, fin))
    t = t0 + b"".join(flight)
    if mode == "early-data":
        s.sendall(tx.seal(23, b"HTTP/1.0 200 OK\r\n\r\n"))
    if mode in ("split", "bytes", "slow"):
        step = {"split": 100, "bytes": 1, "slow": 1}[mode]
        whole = b"".join(flight)
        if mode == "bytes":
            s.sendall(b"".join(tx.seal(22, whole[i:i + step]) for i in range(0, len(whole), step)))
        else:
            for i in range(0, len(whole), step):
                s.sendall(tx.seal(22, whole[i:i + step]))
                if mode == "slow":
                    threading.Event().wait(0.5)
    elif mode == "random":
        whole = damage(b"".join(flight))
        for i in range(0, len(whole), 4000):
            s.sendall(tx.seal(22, whole[i:i + 4000]))
    elif mode in ("joined", "extra-after-finished"):
        s.sendall(tx.seal(22, b"".join(flight) + (msg(4, bytes(20)) if mode != "joined" else b"")))
    else:
        s.sendall(b"".join(tx.seal(22, m, 300 if mode == "padded" else 0) for m in flight))

    # The client's answer
    master = extract(label(hs, b"derived", empty, 32), bytes(32))
    th = H()
    got = b""
    while True:
        head, body = record(s)
        kind, data = rx.open(head, body)
        if kind == 21:
            return
        got += data
        n = 4 + int.from_bytes(got[1:4], "big")
        if got[0] == 11 and len(got) >= n:
            assert mode == "certreq" and got[:n] == msg(11, b"\0\0\0\0")
            t += got[:n]
            got = got[n:]
            n = 36
        if len(got) >= 36:
            break
    want = hmac.new(label(rx.secret, b"finished", b"", 32), H(), "sha256").digest()
    assert got == msg(20, want), "client finished"
    assert mode != "certreq" or t[-8:-4] == b"\x0b\0\0\4", "no client certificate message"
    tx, rx = Keys(label(master, b"s ap traffic", th, 32)), Keys(label(master, b"c ap traffic", th, 32))
    if mode == "tickets":
        ticket = msg(4, bytes(200))
        s.sendall(tx.seal(22, ticket) + tx.seal(22, ticket[:50]) + tx.seal(22, ticket[50:]))
    if mode == "keyupdate":
        for ask in (0, 1):
            s.sendall(tx.seal(22, msg(24, bytes([ask]))))
            tx = Keys(label(tx.secret, b"traffic upd", b"", 32))
    head, body = record(s)
    assert rx.open(head, body)[1].startswith(b"GET ")
    for i in range(0, len(DATA), 16384):
        r = tx.seal(23, DATA[i:i + 16384])
        if mode == "bad-record" and i:
            r = r[:-1] + bytes([r[-1] ^ 1])
        if mode == "cut" and i:
            r = r[:1000]
        s.sendall(r)
        if mode == "cut" and i:
            return
    s.sendall(tx.seal(21, b"\x01\0"))
    if mode == "keyupdate":         # the client answers with its own update
        head, body = record(s)
        assert rx.open(head, body) == (22, msg(24, b"\0"))


def loop(listener, mode):
    while True:
        s, _ = listener.accept()
        try:
            s.settimeout(20)
            serve(s, mode)
        except (EOFError, OSError):
            pass
        except AssertionError as e:
            print("server: %s: %s" % (mode, e or "assertion"), file=sys.stderr, flush=True)
        finally:
            try:
                s.shutdown(socket.SHUT_WR)
                s.settimeout(1)
                while s.recv(65536):
                    pass
            except OSError:
                pass
            s.close()


for m in MODES:
    l = socket.create_server(("127.0.0.1", 0))
    print(m, l.getsockname()[1], flush=True)
    threading.Thread(target=loop, args=(l, m), daemon=True).start()
print("ready", 0, flush=True)
threading.Event().wait()
