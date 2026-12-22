#!/usr/bin/env python3
"""
net-host.py - the host's half of the network end-to-end test
(src/net/e2e_test.c explains the whole conversation).

Started by tests/run-tests.sh next to QEMU. It serves, on the host's
loopback interface (which the guest reaches as 10.0.2.2):
  - HTTP: /blob.bin (random bytes, Content-Length), /chunked.bin (the
    same bytes, chunked transfer encoding) and /redirect-chunked (a 302
    to /chunked.bin);
  - DNS over UDP and TCP (our own tiny server - not the internet's):
      e2e.kovalen.test    A 192.0.2.77
      alias.kovalen.test  CNAME e2e.kovalen.test (+ its A record)
      big.kovalen.test    over UDP: "truncated" (TC); over TCP A 192.0.2.78
      anything else       NXDOMAIN
  - TLS (G7c, docs/TLS.md), with --tls-certs DIR (tools/
    make_tls_test_certs.sh): one TLS server per case, each on its own
    port - good ones (TLS 1.3 with an RSA chain, TLS 1.2 with ECDSA, TLS
    1.2 with ChaCha20) and ones kv_tls must refuse (another name,
    expired, not yet valid, self-signed, an unknown authority, SHA-1, a
    missing intermediate, TLS 1.1 only, CBC ciphers only). Each serves
    /small, /blob.bin, /until-close-proper (no length, ends with TLS's
    close), /until-close-cut (no length, the connection merely cut) and
    /to-http (a redirect down to plain http://).
Then it connects to the guest through QEMU's forwarded CONTROL port,
waits for "KOVALEN-E2E READY", sends its ports and the file's SHA-256,
then "TLS name=port ...", and at "HTTPD ..." downloads the file back from
the guest's httpd through the forwarded HTTPD port, checking the SHA-256
and the speed.

After the guest's "DONE" it waits up to NEXT_ROUND_WAIT seconds for
another round: `make test-one KTEST=net_tools_end_to_end REPEAT=2` runs
the conversation twice in one boot (K403). When no round comes, or
run-tests.sh ends it (SIGTERM) while it waits for one, the verdict is
the rounds already finished.

Exit status 0 only if at least one round happened and in every round
every step happened and every check passed. A summary goes to stdout
(run-tests.sh shows it).
"""
import argparse
import hashlib
import http.server
import os
import signal
import socket
import socketserver
import ssl
import struct
import sys
import threading
import time

BLOB = os.urandom(3 * 1024 * 1024 + 12345)
SHA = hashlib.sha256(BLOB).hexdigest()
SMALL = os.urandom(2048)
HTTP_PORT = [0]         # the plain server's port, for /to-http


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.path == "/blob.bin":
            self.send_response(200)
            self.send_header("Content-Length", str(len(BLOB)))
            self.send_header("Content-Type", "application/octet-stream")
            self.end_headers()
            self.wfile.write(BLOB)
        elif self.path == "/redirect-chunked":
            self.send_response(302)
            self.send_header("Location", "/chunked.bin")
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif self.path == "/chunked.bin":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            step, i = 7000, 0
            while i < len(BLOB):
                piece = BLOB[i:i + step]
                self.wfile.write(b"%x;ext=1\r\n" % len(piece) + piece + b"\r\n")
                i += step
                step = 1 + (step * 7) % 20011       # odd sizes
            self.wfile.write(b"0\r\nX-Trailer: yes\r\n\r\n")
        elif self.path == "/small":
            self.send_response(200)
            self.send_header("Content-Length", str(len(SMALL)))
            self.end_headers()
            self.wfile.write(SMALL)
        elif self.path in ("/until-close-proper", "/until-close-cut"):
            # No length: the body ends where the connection ends. Over TLS
            # only TLS's close message may end it (the "proper" one).
            self.send_response(200)
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(BLOB[:100000])
            self.wfile.flush()
            self.close_connection = True
            if isinstance(self.connection, ssl.SSLSocket):
                try:
                    if self.path == "/until-close-proper":
                        self.connection.settimeout(5)
                        self.connection.unwrap()    # sends close_notify
                    else:
                        # A clean TCP FIN and no close_notify (an SSLSocket's
                        # shutdown sends none): what an attacker can forge.
                        self.connection.shutdown(socket.SHUT_RDWR)
                except (OSError, ssl.SSLError):
                    pass
        elif self.path == "/to-http":
            self.send_response(302)
            self.send_header("Location", "http://10.0.2.2:%d/blob.bin" % HTTP_PORT[0])
            self.send_header("Content-Length", "0")
            self.end_headers()
        else:
            self.send_error(404)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True


class TLSServer(Server):
    """The same handler behind TLS. The handshake happens in the handler's
    thread (on its first read), so a refused one never stops the server."""

    def __init__(self, context):
        self.context = context
        super().__init__(("127.0.0.1", 0), Handler)

    def get_request(self):
        sock, addr = self.socket.accept()
        return self.context.wrap_socket(sock, server_side=True,
                                        do_handshake_on_connect=False), addr

    def handle_error(self, request, client_address):
        pass                    # refused handshakes are the point of most cases


# name: (certificate, lowest TLS, highest TLS, OpenSSL ciphers or None)
TLS_CASES = {
    "tls13":        ("good-rsa", "TLSv1_3", "TLSv1_3", None),
    "tls12-ec":     ("good-ec", "TLSv1_2", "TLSv1_2", "ECDHE-ECDSA-AES128-GCM-SHA256"),
    "tls12-chacha": ("good-rsa", "TLSv1_2", "TLSv1_2", "ECDHE-RSA-CHACHA20-POLY1305"),
    "wrong-name":   ("wrong-name", "TLSv1_2", "TLSv1_3", None),
    "expired":      ("expired", "TLSv1_2", "TLSv1_3", None),
    "not-yet":      ("not-yet", "TLSv1_2", "TLSv1_3", None),
    "self-signed":  ("self-signed", "TLSv1_2", "TLSv1_3", None),
    "untrusted":    ("untrusted", "TLSv1_2", "TLSv1_3", None),
    "sha1":         ("sha1", "TLSv1_2", "TLSv1_3", None),
    "no-chain":     ("no-chain", "TLSv1_2", "TLSv1_3", None),
    "tls11":        ("good-rsa", "TLSv1_1", "TLSv1_1", "DEFAULT:@SECLEVEL=0"),
    "cbc-only":     ("good-rsa", "TLSv1_2", "TLSv1_2", "ECDHE-RSA-AES128-SHA256"),
}


def start_tls_servers(cert_dir):
    """Every case this host's OpenSSL can serve: {name: port}."""
    ports = {}
    for name, (cert, low, high, ciphers) in TLS_CASES.items():
        try:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            if ciphers and "SECLEVEL=0" in ciphers:
                ctx.set_ciphers(ciphers)        # before the versions: old ones need it
            ctx.minimum_version = getattr(ssl.TLSVersion, low)
            ctx.maximum_version = getattr(ssl.TLSVersion, high)
            if ciphers and "SECLEVEL=0" not in ciphers:
                ctx.set_ciphers(ciphers)
            ctx.load_cert_chain(os.path.join(cert_dir, cert + ".pem"),
                                os.path.join(cert_dir, cert + ".key"))
            server = TLSServer(ctx)
        except (OSError, ssl.SSLError, ValueError) as e:
            print("net-host: TLS case %s can't be served on this host (%s): left out" % (name, e))
            continue
        threading.Thread(target=server.serve_forever, daemon=True).start()
        ports[name] = server.server_address[1]
    return ports


# ------------------------------------------------------------------ DNS --

ANSWERS = {"e2e.kovalen.test": "192.0.2.77", "big.kovalen.test": "192.0.2.78"}


def encode_name(name):
    out = b""
    for label in name.rstrip(".").split("."):
        out += bytes([len(label)]) + label.encode()
    return out + b"\0"


def parse_question(msg):
    """(id, name, qtype, end of question) or None."""
    if len(msg) < 12:
        return None
    ident, flags, qd = struct.unpack("!HHH", msg[:6])
    if qd != 1 or flags & 0x8000:
        return None
    pos, labels = 12, []
    while pos < len(msg) and msg[pos] != 0:
        n = msg[pos]
        if n > 63:
            return None
        labels.append(msg[pos + 1:pos + 1 + n].decode("ascii", "replace"))
        pos += 1 + n
    pos += 1
    if pos + 4 > len(msg):
        return None
    qtype, = struct.unpack("!H", msg[pos:pos + 2])
    return ident, ".".join(labels).lower(), qtype, pos + 4


def answer(msg, over_tcp):
    q = parse_question(msg)
    if q is None:
        return None
    ident, name, qtype, end = q
    question = msg[12:end]
    records = b""
    count = 0
    flags = 0x8180
    target = name
    if name == "alias.kovalen.test":
        target = "e2e.kovalen.test"
        rdata = encode_name(target)
        records += b"\xc0\x0c" + struct.pack("!HHIH", 5, 1, 300, len(rdata)) + rdata
        count += 1
    if target in ANSWERS and qtype == 1:
        if target == "big.kovalen.test" and not over_tcp:
            flags |= 0x0200                         # TC: ask again over TCP
        else:
            owner = b"\xc0\x0c" if target == name else encode_name(target)
            records += owner + struct.pack("!HHIH", 1, 1, 120, 4) + socket.inet_aton(ANSWERS[target])
            count += 1
    elif target not in ANSWERS:
        flags |= 3                                  # NXDOMAIN
    return struct.pack("!HHHHHH", ident, flags, 1, count, 0, 0) + question + records


def dns_udp(sock):
    while True:
        msg, peer = sock.recvfrom(4096)
        reply = answer(msg, False)
        if reply:
            sock.sendto(reply, peer)


def dns_tcp(listener):
    while True:
        conn, _ = listener.accept()
        try:
            conn.settimeout(10)
            size, = struct.unpack("!H", recv_exactly(conn, 2))
            reply = answer(recv_exactly(conn, size), True)
            if reply:
                conn.sendall(struct.pack("!H", len(reply)) + reply)
        except (OSError, struct.error):
            pass
        finally:
            conn.close()


def recv_exactly(conn, n):
    data = b""
    while len(data) < n:
        piece = conn.recv(n - len(data))
        if not piece:
            raise OSError("closed")
        data += piece
    return data


# ------------------------------------------------------- the conversation --

def read_line(conn):
    data = b""
    while not data.endswith(b"\n"):
        piece = conn.recv(1)
        if not piece:
            raise OSError("the guest closed the connection")
        data += piece
    return data.decode().strip()


def connect_to_guest(port, deadline):
    """Keep trying: QEMU accepts at once, but closes until the guest listens.
    Never waits past `deadline`: a guest whose firewall drops the SYN (no
    test listening any more) leaves QEMU's side open and silent."""
    while time.time() < deadline:
        conn = None
        try:
            conn = socket.create_connection(("127.0.0.1", port), timeout=5)
            conn.settimeout(max(0.5, min(5.0, deadline - time.time())))
            if read_line(conn) == "KOVALEN-E2E READY":
                conn.settimeout(120)
                return conn
        except OSError:
            pass
        if conn is not None:
            conn.close()
        time.sleep(0.5)
    return None


def download_from_guest(port, path):
    start = time.time()
    with socket.create_connection(("127.0.0.1", port), timeout=30) as conn:
        conn.sendall(("GET %s HTTP/1.1\r\nHost: guest\r\nConnection: close\r\n\r\n" % path).encode())
        data = b""
        while True:
            piece = conn.recv(65536)
            if not piece:
                break
            data += piece
    seconds = time.time() - start
    head, _, body = data.partition(b"\r\n\r\n")
    return head.split(b"\r\n")[0].decode(errors="replace"), body, seconds


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--control", type=int, required=True)
    p.add_argument("--httpd", type=int, required=True)
    p.add_argument("--timeout", type=float, default=170)
    p.add_argument("--tls-certs", default=None)
    args = p.parse_args()
    deadline = time.time() + args.timeout

    http_server = Server(("127.0.0.1", 0), Handler)
    threading.Thread(target=http_server.serve_forever, daemon=True).start()
    HTTP_PORT[0] = http_server.server_address[1]
    tls_ports = start_tls_servers(args.tls_certs) if args.tls_certs else {}
    if not tls_ports:
        print("net-host: no TLS servers (no --tls-certs, or none could start)")
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind(("127.0.0.1", 0))
    dns_port = udp.getsockname()[1]
    tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    tcp.bind(("127.0.0.1", dns_port))
    tcp.listen(8)
    threading.Thread(target=dns_udp, args=(udp,), daemon=True).start()
    threading.Thread(target=dns_tcp, args=(tcp,), daemon=True).start()

    conn = connect_to_guest(args.control, deadline)
    if conn is None:
        print("net-host: the guest never answered on its control port")
        return 1
    rounds, all_ok = 0, True
    signal.signal(signal.SIGTERM, ended_while_waiting)
    while conn is not None:
        WAITING[0] = False
        rounds += 1
        good = one_round(conn, args, http_server, tls_ports, dns_port)
        print("net-host: round %d %s" % (rounds, "passed" if good else "FAILED"))
        all_ok = all_ok and good
        VERDICT[0] = all_ok
        WAITING[0] = True
        conn = connect_to_guest(args.control, min(deadline, time.time() + NEXT_ROUND_WAIT))
    print("net-host: %d round(s), %s" % (rounds, "all passed" if all_ok else "NOT all passed"))
    return 0 if all_ok else 1


# Seconds to wait after a round for the guest's next one (REPEAT=2); in a
# full run the test runs once and the wait simply runs out.
NEXT_ROUND_WAIT = 20
WAITING = [False]       # between rounds: the verdict so far stands
VERDICT = [False]


class Ended(Exception):
    pass


def ended_while_waiting(signum, frame):
    """run-tests.sh's SIGTERM after QEMU ended. Between rounds the rounds
    done are the verdict; in the middle of one it is a failure."""
    if WAITING[0]:
        print("net-host: ended while waiting for another round")
        sys.stdout.flush()
        os._exit(0 if VERDICT[0] else 1)
    raise Ended()


def one_round(conn, args, http_server, tls_ports, dns_port):
    """One conversation (e2e_test.c's steps 1-6); True if all passed."""
    print("net-host: a guest TCP server answered through the forwarded port")
    conn.sendall(("HTTP %d %d %s DNS %d\n" % (http_server.server_address[1], len(BLOB), SHA,
                                              dns_port)).encode())
    conn.sendall(("TLS%s\n" % "".join(" %s=%d" % kv for kv in sorted(tls_ports.items()))).encode())
    ok, fetched = True, False
    while True:
        line = read_line(conn)
        if line.startswith("FETCH "):
            _, size, ms = line.split()
            mbs = int(size) / max(int(ms), 1) / 1000
            print("net-host: guest fetch of %.1f MB from the host: %.2f MB/s (sha256 checked by the guest)"
                  % (int(size) / 1e6, mbs))
            fetched = True
        elif line.startswith("TLSBENCH ") or line.startswith("TLSFETCH "):
            print("net-host: guest %s" % line)
        elif line.startswith("HTTPD "):
            _, port, path = line.split()
            status, body, seconds = download_from_guest(args.httpd, path)
            good = "200" in status and hashlib.sha256(body).hexdigest() == SHA
            rate = len(body) / max(seconds, 1e-6) / 1e6
            print("net-host: host download from the guest's httpd: %s, %d bytes, %.2f MB/s, sha256 %s"
                  % (status, len(body), rate, "matches" if good else "DIFFERS"))
            conn.sendall(("HTTPD-OK %.2f MB/s\n" % rate if good else "HTTPD-FAIL\n").encode())
            ok = ok and good
        elif line == "DONE":
            break
    conn.close()
    if not fetched:
        print("net-host: the guest never reported its fetch")
    return ok and fetched


if __name__ == "__main__":
    try:
        sys.exit(main())
    except OSError as e:
        print("net-host: %s" % e)
        sys.exit(1)
    except Ended:
        print("net-host: ended in the middle of a round")
        sys.exit(1)
