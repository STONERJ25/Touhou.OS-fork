#!/usr/bin/env python3
"""A WebSocket server of the tests' own (RFC 6455, Python's standard library only), for libhttp's client (test_websocket.py), the browser's
WebSocket API on the host (test_browser_ws.py) and in the guest (case_browser_ws.py). Plain or TLS (give an ssl.SSLContext).

Every path is a behaviour; the query string tunes it. Each connection is recorded in server.records (the request's headers, the
messages and control frames the client sent, the close code it sent, how the connection ended), so a test says what went over the wire.

    /echo           every message back as it came (text or binary); a client's Close is answered with its own code
    /headers        first a text message: the handshake's request headers as JSON; then echo
    /frag           a text message in three fragments with a ping between them, a binary one in two; then echo
    /ping           a ping with ?data=; the client's pong must carry it: "pong ok DATA" or "pong bad ..."; then echo
    /close          after ?after= messages (0: at once) a Close with ?code= and ?reason= (no code: an empty Close); waits for the answer
    /noclose        echo, but a client's Close is never answered (the client's close timeout ends it)
    /drop           after ?after= messages the TCP connection is closed without a Close frame
    /broken         a frame that breaks the protocol (?kind=masked, rsv, opcode, badutf8, badutf8frag, longcontrol, fragcontrol,
                    closeone, closecode, closeutf8, nonminimal, topbit, cont, newmsg, big (?n= bytes)); the client must fail with
                    1002, 1007 or 1009
    /big            a binary message of ?n= bytes (one frame), then echo
    /flood          ?n= text messages of ?size= bytes as fast as the socket takes them, then echo
    /slow           the 101 after ?delay= seconds; ?trickle=1 sends the answer a byte every 0.2 s; ?never=1 never answers
    /reject         ?status= (default 403) instead of 101
    /bad            a broken handshake: ?kind=accept, noupgrade, noconnection, ext, proto (a subprotocol nobody offered), twoaccept
    /proto          chooses the first subprotocol offered (?pick= another one, ?none=1 none)
    /cookie         the 101 sets the cookie ?set= ; then like /headers
    /slowread       does not read for ?delay= seconds, then echoes (the client's buffer fills meanwhile)
"""
import base64
import hashlib
import json
import socket
import socketserver
import ssl
import struct
import threading
import time
from urllib.parse import parse_qs, urlparse

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def accept_of(key):
    return base64.b64encode(hashlib.sha1((key + GUID).encode()).digest()).decode()


class Closed(Exception):
    pass


class Peer:
    """One connection's frames, as a server sees them (RFC 6455 5): the client's frames must be masked, ours are not."""

    def __init__(self, sock, rec):
        self.sock = sock
        self.rec = rec
        self.buf = b""

    def read(self, n):
        while len(self.buf) < n:
            d = self.sock.recv(65536)
            if not d:
                raise Closed()
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def send_raw(self, data):
        self.sock.sendall(data)

    def frame(self, opcode, payload=b"", fin=True, rsv=0, mask=None, length=None, long_form=0):
        """Builds a frame; length overrides the length field, long_form forces the 2- or 8-byte form."""
        if isinstance(payload, str):
            payload = payload.encode()
        n = len(payload) if length is None else length
        b0 = (0x80 if fin else 0) | (rsv << 4) | opcode
        m = 0x80 if mask else 0
        if long_form == 8 or n > 0xFFFF:
            head = struct.pack("!BBQ", b0, m | 127, n)
        elif long_form == 2 or n > 125:
            head = struct.pack("!BBH", b0, m | 126, n)
        else:
            head = struct.pack("!BB", b0, m | n)
        if mask:
            head += mask
            payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        return head + payload

    def send(self, opcode, payload=b"", **kw):
        self.send_raw(self.frame(opcode, payload, **kw))

    def recv_frame(self):
        b0, b1 = self.read(2)
        fin, opcode, masked, n = b0 >> 7, b0 & 15, b1 >> 7, b1 & 127
        if n == 126:
            n = struct.unpack("!H", self.read(2))[0]
        elif n == 127:
            n = struct.unpack("!Q", self.read(8))[0]
        mask = self.read(4) if masked else None
        payload = self.read(n)
        if mask:
            payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.rec["frames"].append((opcode, fin, len(payload), bool(masked)))
        if not masked:
            self.rec["unmasked"] = True
        return fin, opcode, payload

    def recv_message(self):
        """The next message: ("text", str), ("binary", bytes), ("close", code, reason) or ("pong", bytes); pings are answered here."""
        parts, op = [], None
        while True:
            fin, opcode, payload = self.recv_frame()
            if opcode == 9:
                self.rec["pings"].append(payload)
                self.send(10, payload)
                continue
            if opcode == 10:
                self.rec["pongs"].append(payload)
                return ("pong", payload)
            if opcode == 8:
                code = struct.unpack("!H", payload[:2])[0] if len(payload) >= 2 else None
                reason = payload[2:].decode("utf-8", "replace")
                self.rec["close"] = (code, reason)
                return ("close", code, reason)
            if opcode != 0:
                op = opcode
            parts.append(payload)
            if fin:
                data = b"".join(parts)
                self.rec["messages"].append(("text" if op == 1 else "binary", data))
                return ("text", data.decode("utf-8")) if op == 1 else ("binary", data)

    def close(self, code=1000, reason=""):
        self.send(8, b"" if code is None else struct.pack("!H", code) + reason.encode())


class WsServer:
    def __init__(self, tls_context=None, host="127.0.0.1", port=0, page=None):
        outer = self
        self.page = page                                            # (bytes: an HTML page for a plain GET of / or /demo.html, for trying by hand)
        self.records = []
        self.lock = threading.Lock()

        class H(socketserver.BaseRequestHandler):
            def handle(self):
                try:
                    outer._serve(self.request)
                except (Closed, ConnectionError, ssl.SSLError, OSError, ValueError):
                    pass

        class S(socketserver.ThreadingTCPServer):
            allow_reuse_address = True
            daemon_threads = True

            def get_request(self):
                sock, addr = super().get_request()
                if tls_context:
                    sock.settimeout(30)
                    sock = tls_context.wrap_socket(sock, server_side=True)
                return sock, addr

        self.srv = S((host, port), H)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def url(self, path, scheme="ws", host="127.0.0.1"):
        return "%s://%s:%d%s" % (scheme, host, self.port, path)

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()

    def find(self, path):
        """the records of connections to path (without the query)"""
        return [r for r in self.records if r["path"] == path]

    # ------------------------------------------------------------------------------------------------ one connection

    def _serve(self, sock):
        sock.settimeout(60)
        head = b""
        while b"\r\n\r\n" not in head:
            d = sock.recv(4096)
            if not d:
                return
            head += d
            if len(head) > 65536:
                return
        head, rest = head.split(b"\r\n\r\n", 1)
        lines = head.decode("latin-1").split("\r\n")
        target = lines[0].split(" ")[1] if len(lines[0].split(" ")) > 1 else "/"
        headers = {}
        for line in lines[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                k = k.strip().lower()
                headers[k] = headers[k] + ", " + v.strip() if k in headers else v.strip()
        u = urlparse(target)
        q = {k: v[0] for k, v in parse_qs(u.query).items()}
        if self.page is not None and "websocket" not in headers.get("upgrade", "").lower() and u.path in ("/", "/demo.html"):
            sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % len(self.page) + self.page)
            return
        rec = {"path": u.path, "query": q, "request": lines[0], "headers": headers, "messages": [], "frames": [], "pings": [], "pongs": [],
               "close": None, "ended": None, "unmasked": False}
        with self.lock:
            self.records.append(rec)
        peer = Peer(sock, rec)
        peer.buf = rest
        try:
            if self._handshake(peer, u.path, q, headers):
                getattr(self, "_b_" + u.path.strip("/").replace("-", "_"), self._b_echo)(peer, q)
        except Closed:
            rec["ended"] = rec["ended"] or "client closed"
        finally:
            try:
                sock.close()
            except OSError:
                pass

    def _handshake(self, peer, path, q, headers):
        key = headers.get("sec-websocket-key", "")
        offered = [p.strip() for p in headers.get("sec-websocket-protocol", "").split(",") if p.strip()]
        extra = []
        acc = accept_of(key)
        if path == "/reject":
            body = b"no websockets here"
            peer.send_raw(("HTTP/1.1 %s Nope\r\nContent-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % (q.get("status", "403"), len(body))).encode() + body)
            return False
        if path == "/slow" and q.get("never"):
            time.sleep(float(q.get("delay", "60")))
            return False
        if path == "/slow":
            time.sleep(float(q.get("delay", "0")))
        if path == "/proto" and offered and not q.get("none"):
            extra.append("Sec-WebSocket-Protocol: " + q.get("pick", offered[0]))
        elif offered and path not in ("/proto", "/bad"):
            extra.append("Sec-WebSocket-Protocol: " + offered[0])
        if path == "/cookie":
            extra.append("Set-Cookie: " + q.get("set", "ws=1; Path=/"))
        upgrade, connection = "Upgrade: websocket", "Connection: Upgrade"
        if path == "/bad":
            kind = q.get("kind", "accept")
            if kind == "accept":
                acc = accept_of(key + "x")
            elif kind == "noupgrade":
                upgrade = "Upgrade: h2c"
            elif kind == "noconnection":
                connection = "Connection: keep-alive"
            elif kind == "ext":
                extra.append("Sec-WebSocket-Extensions: permessage-deflate")
            elif kind == "proto":
                extra.append("Sec-WebSocket-Protocol: nobody-asked")
            elif kind == "twoaccept":
                extra.append("Sec-WebSocket-Accept: " + acc)
        answer = ("HTTP/1.1 101 Switching Protocols\r\n%s\r\n%s\r\nSec-WebSocket-Accept: %s\r\n%s\r\n" %
                  (upgrade, connection, acc, "".join(e + "\r\n" for e in extra))).encode()
        if path == "/slow" and q.get("trickle"):
            for i in range(len(answer)):
                peer.send_raw(answer[i:i + 1])
                time.sleep(0.2)
        else:
            peer.send_raw(answer)
        return True

    # ------------------------------------------------------------------------------------------------ behaviours (_b_ + path)

    def _echo_loop(self, peer, answer_close=True):
        while True:
            m = peer.recv_message()
            if m[0] == "close":
                if answer_close:
                    peer.close(m[1] if m[1] is not None else None, "")
                    peer.rec["ended"] = "closed by the client"
                    try:
                        peer.sock.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                else:
                    peer.rec["ended"] = "close not answered"
                    time.sleep(30)
                return
            if m[0] == "text":
                peer.send(1, m[1])
            elif m[0] == "binary":
                peer.send(2, m[1])

    def _b_echo(self, peer, q):
        self._echo_loop(peer)

    def _b_headers(self, peer, q):
        peer.send(1, json.dumps(peer.rec["headers"]))
        self._echo_loop(peer)

    _b_cookie = _b_headers
    _b_proto = _b_headers

    def _b_frag(self, peer, q):
        peer.send(1, "Hel", fin=False)
        peer.send(9, "in-between")
        peer.send(0, "lo, ", fin=False)
        peer.send(0, "Gensokyo")
        peer.send(2, b"\x00\x01\x02", fin=False)
        peer.send(0, b"\xfd\xfe\xff")
        self._echo_loop(peer)

    def _b_ping(self, peer, q):
        data = q.get("data", "kyouko")
        peer.send(9, data)
        m = peer.recv_message()
        if m[0] == "pong" and m[1] == data.encode():
            peer.send(1, "pong ok " + data)
        else:
            peer.send(1, "pong bad %r" % (m,))
        self._echo_loop(peer)

    def _b_close(self, peer, q):
        for _ in range(int(q.get("after", "0"))):
            m = peer.recv_message()
            if m[0] == "close":
                return
            if m[0] in ("text", "binary"):
                peer.send(1 if m[0] == "text" else 2, m[1])
        code = q.get("code")
        peer.close(int(code) if code else None, q.get("reason", ""))
        try:
            m = peer.recv_message()
            while m[0] not in ("close",):
                m = peer.recv_message()
            peer.rec["ended"] = "answered"
        finally:
            try:
                peer.sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def _b_noclose(self, peer, q):
        self._echo_loop(peer, answer_close=False)

    def _b_drop(self, peer, q):
        for _ in range(int(q.get("after", "0"))):
            m = peer.recv_message()
            if m[0] in ("text", "binary"):
                peer.send(1 if m[0] == "text" else 2, m[1])
        peer.rec["ended"] = "dropped"
        try:
            peer.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def _b_broken(self, peer, q):
        kind = q.get("kind", "masked")
        f = {
            "masked": lambda: peer.frame(1, "hidden", mask=b"\x01\x02\x03\x04"),
            "rsv": lambda: peer.frame(1, "rsv", rsv=4),
            "opcode": lambda: peer.frame(3, "what"),
            "badutf8": lambda: peer.frame(1, b"caf\xc3"),
            "badutf8frag": lambda: peer.frame(1, b"ok \xed", fin=False) + peer.frame(0, b"\xa0\x80"),
            "longcontrol": lambda: peer.frame(9, b"x" * 126),
            "fragcontrol": lambda: peer.frame(9, b"half", fin=False),
            "closeone": lambda: peer.frame(8, b"\x03"),
            "closecode": lambda: peer.frame(8, struct.pack("!H", 1005)),
            "closeutf8": lambda: peer.frame(8, struct.pack("!H", 1000) + b"\xff"),
            "nonminimal": lambda: peer.frame(1, "short", long_form=2),
            "topbit": lambda: b"\x82\x7f\x80\x00\x00\x00\x00\x00\x00\x01",
            "cont": lambda: peer.frame(0, "orphan"),
            "newmsg": lambda: peer.frame(1, "one", fin=False) + peer.frame(1, "two"),
            "big": lambda: peer.frame(2, b"\x00" * int(q.get("n", "70000"))),
        }[kind]()
        peer.send(1, "before")
        if f:
            peer.send_raw(f)
        try:                                                        # the client's Close (its code is the verdict), or the end
            while True:
                m = peer.recv_message()
                if m[0] == "close":
                    peer.rec["ended"] = "client failed it with %s" % (m[1],)
                    return
        except Closed:
            peer.rec["ended"] = peer.rec["ended"] or "client closed without a Close frame"

    def _b_big(self, peer, q):
        peer.send(2, bytes((i * 7 + (i >> 8)) & 255 for i in range(int(q.get("n", "1000")))))
        self._echo_loop(peer)

    def _b_flood(self, peer, q):
        size = int(q.get("size", "10"))
        for i in range(int(q.get("n", "100"))):
            peer.send(1, ("%d:" % i + "x" * size)[:max(size, len("%d:" % i))])
        self._echo_loop(peer)

    def _b_slow(self, peer, q):
        self._echo_loop(peer)

    def _b_slowread(self, peer, q):
        time.sleep(float(q.get("delay", "2")))
        self._echo_loop(peer)


if __name__ == "__main__":
    # python tests/host/wsserver.py [HOST [PORT]]: by hand (the Dell on the LAN: HOST 0.0.0.0); http://HOST:PORT/ is the guest test's demo
    # page, which opens its WebSockets on the same port and turns its box green when every check passed
    import sys
    from pathlib import Path
    host = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 0
    demo = None
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
        import case_browser_ws
        demo = case_browser_ws.WS_DEMO
    except Exception:                                               # (the harness is not needed to serve: a page without it is fine)
        demo = None
    s = WsServer(host=host, port=port)
    if demo:
        s.page = demo.replace("@PORT@", str(s.port)).encode()
    print("ws://%s:%d/echo  (the demo page: http://%s:%d/)" % (host, s.port, host, s.port), flush=True)
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        s.close()
