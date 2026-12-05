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
      e2e.learnos.test    A 192.0.2.77
      alias.learnos.test  CNAME e2e.learnos.test (+ its A record)
      big.learnos.test    over UDP: "truncated" (TC); over TCP A 192.0.2.78
      anything else       NXDOMAIN
Then it connects to the guest through QEMU's forwarded CONTROL port,
waits for "LEARNOS-E2E READY", sends its ports and the file's SHA-256,
and at "HTTPD ..." downloads the file back from the guest's httpd
through the forwarded HTTPD port, checking the SHA-256 and the speed.

Exit status 0 only if every step happened and every check passed. A
summary goes to stdout (run-tests.sh shows it).
"""
import argparse
import hashlib
import http.server
import os
import socket
import socketserver
import struct
import sys
import threading
import time

BLOB = os.urandom(3 * 1024 * 1024 + 12345)
SHA = hashlib.sha256(BLOB).hexdigest()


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
        else:
            self.send_error(404)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True


# ------------------------------------------------------------------ DNS --

ANSWERS = {"e2e.learnos.test": "192.0.2.77", "big.learnos.test": "192.0.2.78"}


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
    if name == "alias.learnos.test":
        target = "e2e.learnos.test"
        rdata = encode_name(target)
        records += b"\xc0\x0c" + struct.pack("!HHIH", 5, 1, 300, len(rdata)) + rdata
        count += 1
    if target in ANSWERS and qtype == 1:
        if target == "big.learnos.test" and not over_tcp:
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
    """Keep trying: QEMU accepts at once, but closes until the guest listens."""
    while time.time() < deadline:
        try:
            conn = socket.create_connection(("127.0.0.1", port), timeout=5)
            conn.settimeout(120)
            if read_line(conn) == "LEARNOS-E2E READY":
                return conn
            conn.close()
        except OSError:
            pass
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
    args = p.parse_args()
    deadline = time.time() + args.timeout

    http_server = Server(("127.0.0.1", 0), Handler)
    threading.Thread(target=http_server.serve_forever, daemon=True).start()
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
    print("net-host: a guest TCP server answered through the forwarded port")
    conn.sendall(("HTTP %d %d %s DNS %d\n" % (http_server.server_address[1], len(BLOB), SHA,
                                              dns_port)).encode())
    ok, fetched = True, False
    while True:
        line = read_line(conn)
        if line.startswith("FETCH "):
            _, size, ms = line.split()
            mbs = int(size) / max(int(ms), 1) / 1000
            print("net-host: guest fetch of %.1f MB from the host: %.2f MB/s (sha256 checked by the guest)"
                  % (int(size) / 1e6, mbs))
            fetched = True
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
    return 0 if ok and fetched else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except OSError as e:
        print("net-host: %s" % e)
        sys.exit(1)
