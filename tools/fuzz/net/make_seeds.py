#!/usr/bin/env python3
"""make_seeds.py OUT - the starting inputs of the network fuzzers.

Each target (tools/fuzz/net/fuzz_*.c) gets a few well-formed inputs in
OUT/TARGET/: a UDP datagram, a TCP handshake, a DHCP offer and ack, a DNS
answer with a compressed name, a WPA2 beacon, a message 3's key data...
Starting from these the fuzzer reaches the deep code in seconds instead
of first having to discover, byte by byte, what a valid packet looks
like. They are generated (rather than committed) so they stay readable
and in step with the harnesses' input formats, which the harness files
describe; keep the two together.
"""
import hashlib
import os
import struct
import sys

ME = bytes([10, 0, 2, 15])
PEER = bytes([10, 0, 2, 2])
MY_MAC = bytes([0x52, 0x54, 0x00, 0x12, 0x34, 0x56])
PEER_MAC = bytes([0x52, 0x55, 0x0A, 0x00, 0x02, 0x02])


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    s = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


def ipv4(proto, payload, src=PEER, dst=ME, frag=0, ident=1):
    h = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), ident, frag, 64, proto, 0, src, dst)
    h = h[:10] + struct.pack("!H", checksum(h)) + h[12:]
    return h + payload


def l4(proto, segment, src=PEER, dst=ME):
    pseudo = src + dst + struct.pack("!BBH", 0, proto, len(segment))
    at = 16 if proto == 6 else 6
    s = checksum(pseudo + segment)
    return segment[:at] + struct.pack("!H", s) + segment[at + 2:]


def udp(sport, dport, data):
    return l4(17, struct.pack("!HHHH", sport, dport, 8 + len(data), 0) + data)


def tcp(sport, dport, seq, ack, flags, data=b"", options=b""):
    off = (20 + len(options)) // 4
    seg = struct.pack("!HHIIBBHHH", sport, dport, seq, ack, off << 4, flags, 65535, 0, 0) + options + data
    return l4(6, seg)


def record(kind, body):
    return bytes([kind]) + struct.pack("!H", len(body)) + body


def arp(op, sender_mac, sender_ip, target_mac, target_ip):
    return struct.pack("!HHBBH", 1, 0x0800, 6, 4, op) + sender_mac + sender_ip + target_mac + target_ip


def frames():
    icmp = b"\x08\x00\x00\x00\x12\x34\x00\x01" + b"ping" * 8
    icmp = icmp[:2] + struct.pack("!H", checksum(icmp)) + icmp[4:]
    big = udp(40000, 5353, b"x" * 1000)
    f1 = ipv4(17, big[:504], frag=0x2000, ident=7)           # MF, offset 0
    f2 = ipv4(17, big[504:], frag=504 // 8, ident=7)          # last piece
    eth_arp = MY_MAC + PEER_MAC + b"\x08\x06" + arp(2, PEER_MAC, PEER, MY_MAC, ME)
    return {
        "udp": record(13, ipv4(17, udp(40000, 5353, b"hello"))),
        "udp-closed": record(13, ipv4(17, udp(40000, 9999, b"anyone?"))),
        "ping": record(13, ipv4(1, icmp)),
        "syn": record(13, ipv4(6, tcp(40000, 80, 1000, 0, 0x02, options=b"\x02\x04\x05\xb4"))),
        "arp": record(2, arp(1, PEER_MAC, PEER, b"\0" * 6, ME)),
        "fragments": record(5, f2) + record(5, f1) + record(3, b"\x0a"),
        "raw": record(0, eth_arp) + record(3, b"\x01"),
    }


def segment(flags, mode, seq, ack, data=b"", options=b"", ts=None):
    # ts=(tsval, tsecr): mode bit 2 (K401), the two after the options.
    if ts is not None:
        mode |= 0x04
    return (bytes([0, flags, mode]) + struct.pack("!IIH", seq, ack, 65535) +
            bytes([len(options)]) + options +
            (struct.pack("!II", *ts) if ts is not None else b"") +
            struct.pack("!H", len(data)) + data)


def tcp_seeds():
    hand = segment(0x02, 0, 1000, 0, options=b"\x02\x04\x05\xb4\x01\x03\x03\x07") + segment(0x10, 3, 0, 0)
    talk = (hand + b"\x01" + segment(0x18, 3, 0, 0, b"GET / HTTP/1.0\r\n\r\n") +
            b"\x03\x00" + b"\x02\x00" + struct.pack("!H", 5) + b"hello" + segment(0x10, 3, 0, 0) +
            segment(0x11, 3, 0, 0) + b"\x04\x00" + segment(0x10, 3, 0, 0) + b"\x05\x01\x00")
    active = (b"\x06" + segment(0x12, 0x42, 5000, 0) + segment(0x18, 0x43, 0, 0, b"data") +
              b"\x02\x00" + struct.pack("!H", 3) + b"abc" + b"\x84\x00" + segment(0x11, 0x43, 0, 0))
    window = hand + b"\x01" + segment(0x10, 3, 0, 0) + b"\x07\x00\x06" + struct.pack("!I", 1024)
    # K401: timestamps both ways (bit 3: relative to the clocks), then an
    # old TSval (PAWS), a segment without one, and an active open with them.
    rel = 0x08
    ts_hand = (segment(0x02, rel, 1000, 0, options=b"\x02\x04\x05\xb4\x01\x03\x03\x07", ts=(100, 0)) +
               segment(0x10, 3 | rel, 0, 0, ts=(0, 0)))
    stamps = (ts_hand + b"\x01" + segment(0x18, 3 | rel, 0, 0, b"GET /", ts=(0, 0)) +
              segment(0x18, 3 | rel, 0, 0, b"old", ts=(0xFFFFFF00, 0)) +
              segment(0x18, 3, 0, 0, b"bare") + b"\x05\x01\x00" +
              segment(0x10, 3 | rel, 0, 0, ts=(5, 0)) +
              b"\x06" + segment(0x12, 0x42 | rel, 5000, 0, ts=(9, 0)) +
              segment(0x18, 0x43 | rel, 0, 0, b"data", ts=(0, 0)))
    return {"handshake": hand, "conversation": talk, "active": active, "options": window,
            "timestamps": stamps}


def dhcp_seeds():
    def options(kind):
        return (bytes([53, 1, kind, 54, 4]) + PEER + bytes([1, 4, 255, 255, 255, 0, 3, 4]) + PEER +
                bytes([6, 8]) + bytes([10, 0, 2, 3]) + bytes([8, 8, 8, 8]) +
                bytes([51, 4]) + struct.pack("!I", 3600) + bytes([15, 4]) + b"home" + b"\xff")

    def msg(wait, kind, opts):
        return bytes([wait, 1]) + ME + struct.pack("!H", len(opts)) + opts

    offer = msg(0, 2, options(2))
    ack = msg(1, 5, options(5))
    return {"offer": offer, "offer-ack": offer + ack,
            "renew": offer + ack + msg(255, 5, options(5)) + msg(255, 6, options(6))}


def dns_name(name):
    return b"".join(bytes([len(p)]) + p.encode() for p in name.split(".")) + b"\0"


def dns_seeds():
    q = dns_name("example.org") + struct.pack("!HH", 1, 1)
    a = struct.pack("!HHHIH", 0xC00C, 1, 1, 300, 4) + bytes([93, 184, 216, 34])
    answer = struct.pack("!HHHHHH", 0x4C4F, 0x8180, 1, 1, 0, 0) + q + a
    cname = struct.pack("!HHHIH", 0xC00C, 5, 1, 60, 6) + b"\x03www\xc0\x0c"
    a2 = struct.pack("!HHHIH", 0xC029, 1, 1, 60, 4) + bytes([1, 2, 3, 4])
    chain = struct.pack("!HHHHHH", 0x4C4F, 0x8180, 1, 2, 0, 0) + q + cname + a2
    q6 = dns_name("example.org") + struct.pack("!HH", 28, 1)
    a6 = struct.pack("!HHHIH", 0xC00C, 28, 1, 300, 16) + bytes(range(16))
    aaaa = struct.pack("!HHHHHH", 0x4C4F, 0x8180, 1, 1, 0, 0) + q6 + a6
    nx = struct.pack("!HHHHHH", 0x4C4F, 0x8183, 1, 0, 0, 0) + q
    return {"a": b"\x00\x0bexample.org" + answer, "cname": b"\x00\x0bexample.org" + chain,
            "aaaa": b"\x01\x0bexample.org" + aaaa, "nxdomain": b"\x00\x0bexample.org" + nx}


RSN = bytes([48, 20, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 2, 0, 0])


def wifi_seeds():
    header = struct.pack("<HH", 0x0080, 0) + b"\xff" * 6 + PEER_MAC + PEER_MAC + b"\0\0"
    fixed = struct.pack("<QHH", 123456, 100, 0x0411)
    ies = (bytes([0, 7]) + b"Kovalen" + bytes([1, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24]) +
           bytes([3, 1, 6]) + bytes([5, 4, 0, 1, 0, 0]) + RSN + bytes([45, 26]) + bytes(26))
    open_net = bytes([0, 4]) + b"Open" + bytes([3, 1, 11])
    probe = struct.pack("<HH", 0x0050, 0) + MY_MAC + PEER_MAC + PEER_MAC + b"\0\0"
    return {"beacon": bytes([6, 40]) + header + fixed + ies,
            "open": bytes([11, 70]) + header + struct.pack("<QHH", 1, 100, 0x0401) + open_net,
            "probe": bytes([1, 50]) + probe + fixed + ies}


def eapol_seeds():
    gtk_kde = bytes([0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, 0x01, 0x00]) + bytes(range(16))
    raw = bytes([2, 3]) + struct.pack("!H", 95) + bytes([2]) + struct.pack("!HH", 0x008A, 16) + bytes(88)
    # Mode 2, netk's handshake: message 1, a message 3 that gets far (kind
    # 0x11: the RSN element and a GTK KDE, 16 GTK bytes, no more), a group
    # key message (kind 2: key id, 16 bytes), netk restarting (kind 4) and
    # another group key message with the resumed keys.
    group = bytes([2, 1]) + bytes(range(16))
    handshake = (b"\x02" + bytes(range(32)) + bytes([0x11]) + bytes(range(16)) + b"\x00" +
                 group + bytes([4]) + group)
    return {"msg3-keydata": b"\x01" + RSN + gtk_kde, "group-keydata": b"\x01" + gtk_kde,
            "raw-msg1": b"\x00" + raw, "handshake": handshake}


def ccmp_seeds():
    # fuzz_ccmp.c's three choice bytes: the header length (20 + n % 14:
    # 4 = 24, 6 = 26), the output's capacity (n * 16: 0x80 = 2048), the
    # key id (and bit 3: a packet number at the 48-bit end); then the frame.
    frame = bytes([0x88, 0x41]) + bytes(22) + bytes([0, 0]) + bytes([1, 0, 0, 0x20, 0, 0, 0, 0]) + bytes(40)
    return {"qos-data": b"\x06\x80\x00" + frame,
            "data": b"\x04\x80\x01" + frame[:24] + frame[26:],
            "small-output": b"\x06\x01\x0b" + frame}


def netsvc_seeds():
    # struct net_svc_address in memory (little-endian): adapter, address,
    # netmask, gateway, lease_s, dns_count, dns[3], domain[64].
    def request(address, mask, gateway, lease, dns, domain):
        dns = list(dns) + [0] * (3 - len(dns))
        return (struct.pack("<IIIIII3I", 0, address, mask, gateway, lease, len([d for d in dns if d]),
                            *dns) + domain.ljust(64, b"\0"))
    good = request(0x0A00020F, 0xFFFFFF00, 0x0A000202, 3600, [0x0A000203, 0x08080808], b"home")
    short = request(0x0A00020F, 0xFFFFFF00, 0x0A000202, 5, [0x0A000203], b"")
    release = request(0, 0, 0, 0, [], b"")
    return {"good": b"\x00\x00" + good, "expire": b"\x00\x00" + short + b"\x06\x00" + release,
            "cable": b"\x00\x00" + good + b"\x01\x03" + good + b"\x00\x00" + release}


def fwconf_seeds():
    conf = ('# comment\n[firewall]\nenabled = true\nping = false\n'
            'allow = ["tcp 80", "udp 5000-5010", "tcp 22 from 192.168.1.0/24", "icmp"]\n')
    # Version 2 (G7b), as src/net/firewall_conf.c writes it: every kind of
    # rule, Home networks (a Wi-Fi name in hex), the count of rules.
    v2 = ('[firewall]\nversion = 2\nenabled = true\nping = false\nstrict = false\n'
          'rules = 5\n'
          'rule = ["allow in tcp 22 from 192.168.1.0/24 profile home", '
          '"allow out tcp 443 to 1.2.3.0/24 app mail profile all", '
          '"block both with 10.0.0.5 profile all", "block in udp 5000-5010 profile public", '
          '"allow in tcp 8080 app httpd profile home"]\n'
          'network = ["home 525400123456 4b6f76616c656e", "home 0a1b2c3d4e5f"]\n')
    # Version 3 (K412): the same with each app's network cap, its count
    # before the rules.
    v3 = ('[firewall]\nversion = 3\nenabled = true\nping = false\nstrict = false\n'
          'caps = 3\nrules = 1\n'
          'rule = ["allow out tcp 443 to 1.2.3.0/24 app mail profile all"]\n'
          'network = ["home 525400123456 4b6f76616c656e"]\n'
          'cap = ["(system) 4096", "mail 50000000", "big_app-2 18446744073709551615"]\n')
    # Version 4 (K404): version 3's lines and, last, the SHA-256 of every
    # byte before the checksum line.
    v4_body = v3.replace('version = 3', 'version = 4').encode()
    v4 = v4_body + b"checksum = sha256 " + hashlib.sha256(v4_body).hexdigest().encode() + b"\n"
    # Version 5 (K413): the guard's switch and allow-list after strict.
    v5_body = v3.replace('version = 3', 'version = 5').replace(
        'strict = false\n',
        'strict = false\nguard = false\nguard_allow = ["192.168.1.50/32", "10.9.0.0/16"]\n'
    ).encode()
    v5 = v5_body + b"checksum = sha256 " + hashlib.sha256(v5_body).hexdigest().encode() + b"\n"
    # Version 6 (K807): pinned ARP entries, a wired one and a Wi-Fi one,
    # with their count, after the caps.
    v6_body = v5_body.replace(b'version = 5', b'version = 6') + (
        b'arp_pins = 2\n'
        b'arp_pin = ["wired 192.168.1.1 192.168.1.1 525400123456", '
        b'"wifi 4b6f76616c656e 10.0.0.1 10.0.0.20 0a1b2c3d4e5f"]\n')
    v6 = v6_body + b"checksum = sha256 " + hashlib.sha256(v6_body).hexdigest().encode() + b"\n"
    rules2 = (b"allow tcp 80\nallow in tcp 8080 app httpd for 30m\n"
              b"block both with 10.0.0.0/8 profile public\nblock out any app game\n"
              b"allow out udp 53 to 10.0.2.3 app mail profile all for 7d\n")
    return {"conf": conf.encode(), "rules": b"tcp 8080\nudp 53 from 10.0.0.0/8\ntcp 1-65535\n",
            "off": b"[firewall]\nenabled = false\nping = true\nallow = []\n",
            "v2": v2.encode(), "v3": v3.encode(), "v4": v4, "v5": v5, "v6": v6, "rules2": rules2,
            "v2strict": b"[firewall]\nversion = 2\nstrict = true\nrules = 0\nrule = []\n"}


def applist_seeds():
    # The list as the kernel writes it (src/security/apps_list.c).
    head = ("# Kovalen: the installed apps (/InstalledApps). Written by the kernel through\n"
            "# the security service when root installs or uninstalls an app; see\n"
            "# src/security/apps.h. A changed line stops every installed app.\n"
            "kovalen-installed-apps 1\n")
    one = "app\thello-window\t0123456789abcdef\thello-window\t" + "ab" * 64 + "\n"
    two = "app\tpaint-2\tfedcba9876543210\tbin/paint.elf\t" + "0f" * 64 + "\n"
    return {"empty": head.encode(), "one": (head + one).encode(),
            "two": (head + one + two).encode(), "twice": (head + one + one).encode(),
            "crlf": (head + one).replace("\n", "\r\n").encode()}


def appconf_seeds():
    good = ('# Hello Window\nname = hello-window\nversion = 1.0\nprogram = hello-window\n'
            'title = "Hello \\"Window\\""\nicon = icon.png\n'
            'description = Says hello in a window\n')
    return {"good": good.encode(),
            "least": b"name=a\nversion=1\nprogram=bin/a\n",
            "slip": b"name = a\nversion = 1\nprogram = ../../bin/sh\n",
            "twice": b"name = a\nname = b\nversion = 1\nprogram = a\n",
            # The network line (G7): the kernel reads it on its own too.
            "net-yes": b"name = a\nversion = 1\nprogram = a\nnetwork = yes\n",
            "net-no": b'name = a\nversion = 1\nprogram = a\nnetwork = "no"\n',
            "net-bad": b"name = a\nversion = 1\nprogram = a\nnetwork = maybe\n",
            "net-twice": b"name = a\nnetwork = no\nversion = 1\nprogram = a\nnetwork = yes\n",
            # Titles that look like another app's (K670 review): refused.
            "title-c1": b"name = a\nversion = 1\nprogram = a\ntitle = Camera\xc2\x85\n",
            "title-nbsp": b"name = a\nversion = 1\nprogram = a\ntitle = Camera\xc2\xa0\n",
            "title-zwj": b"name = a\nversion = 1\nprogram = a\ntitle = Cam\xe2\x80\x8dera\n",
            "title-utf8": b"name = a\nversion = 1\nprogram = a\ntitle = Caf\xc3\xa9\n"
                          b"description = \xe2\x82\xac 5\n"}


def musl_seeds():
    # Byte 0 picks the conversion (fuzz_musl.c); a few of each.
    def s(kind, rest):
        return bytes([kind]) + rest
    path = b"/tmp/../usr/./lib//x"
    return {"path": s(0, b"\x05/home" + b"\x00" + bytes([len(path) >> 8, len(path)]) + path),
            "path-dirfd": s(0, b"\x04/tmp\x01\x00\x05../ab"),
            "stat": s(1, b"\x00\x03/a\x00\x00\x00\x04hello\x00" + bytes(64)),
            "fstat-pipe": s(1, b"\x07"),
            "dirent": s(2, b"\x01/\x10\x00\x05\x01" + b"\x00\x03abc\x01" * 5),
            "bind": s(3, b"\x10\x02\x00\x00\x50\x0a\x00\x02\x0f" + bytes(8) + b"\x00"),
            "recvfrom": s(4, b"\x10\x02\x01\x00\x01\x00\x00\x10\x00\x0a\x00\x02\x02\x00\x35"),
            # (G7) a UDP descriptor: recvfrom with MSG_TRUNC, a cut datagram;
            # recvmsg into three pieces.
            "recv-datagram": s(4, b"\x10\x03\x40\x00\x01\x00\x00\x20\x00\x0a\x00\x02\x02"
                                  b"\x00\x35\x01\x00\x02"),
            "recvmsg-datagram": s(4, b"\x10\x04\x02\x10\x00\x08\x00\x20\x00\x01\x00\x00\x30"
                                     b"\x00\x0a\x00\x02\x02\x00\x35\x01\x00\x04"),
            "signal": s(5, b"\x0a\x00\x00\x00\x00\x00" + bytes(200)),
            "wait": s(6, b"\x01\x00\x00\x00\x01\x00\x05"),
            "statfs": s(7, b"\x00\x01\x01\x00\x02/a\x00" + b"fat32" + bytes(100))}


def accounts_seeds():
    # Byte 0 even: an accounts file as accountk writes it; odd: a request.
    salt, digest = "00" * 16, "ab" * 32
    good = ("# Kovalen accounts - written by accountk (users, passwd).\n"
            "# name:uid:gid:iterations:salt:PBKDF2-HMAC-SHA256\n"
            "root:0:0:default::\n"
            f"alice:1000:1000:2:{salt}:{digest}\n"
            f"bob:1001:1001:30000:{salt}:{digest}\r\n")
    changed = f"root:0:0:2:{salt}:{digest}\nkt_x-1:65533:65533:1:{salt}:{digest}\n"
    request = struct.pack("<QIIIIq", 1, 1, 0, 1000, 0, 7) + b"root".ljust(32, b"\0") + \
        b"toor".ljust(136, b"\0") + b"".ljust(136, b"\0")
    create = struct.pack("<QIIIIq", 2, 5, 0, 0, 0, 7) + b"carol".ljust(32, b"\0") + \
        b"secret".ljust(136, b"\0") + b"".ljust(136, b"\0")
    return {"file": b"\x00" + good.encode(), "root": b"\x00" + changed.encode(),
            "damaged": b"\x00root:0:0:default::\nroot:0:0:default::\n",
            "check": b"\x01" + request, "create": b"\x01" + create}


def search_index(entries, names, by_name, built_at=1800000000):
    # Search's saved index (user/programs/search/store.c): an 80-byte
    # header, the 24-byte entries, the name order, the names - each part
    # padded to 8 bytes - and a CRC-32 of all but the header.
    import zlib

    def pad(b):
        return b + b"\0" * (-len(b) % 8)
    body = b"".join(struct.pack("<IIQIB3x", name, parent, size, modified, flags)
                    for name, parent, size, modified, flags in entries)
    order = pad(b"".join(struct.pack("<I", i) for i in by_name))
    body += order + pad(names)
    header = struct.pack("<8sIIIIqQQQIII3I", b"KOVSRCH\x1a", 1, 80, 1000, 0x1234, built_at,
                         len(entries), len(by_name), len(names), 1500, 0,
                         zlib.crc32(body), 0, 0, 0)
    return header + body


def searchidx_seeds():
    root = 0xFFFFFFFF
    # "" (the root "/"), b/, b/a.txt, c.md: names in the pool by name.
    names = b"\0a.txt\0b\0c.md\0"
    small = search_index([(0, root, 0, 0, 1), (7, 0, 1, 1700000000, 1),
                          (1, 1, 100, 1700000100, 0), (9, 0, 5, 1700000200, 0)],
                         names, [2, 1, 3])
    # Two roots: "/" and "/disk1" (a root is named by its path, without
    # the first slash), with a photo on the second.
    names2 = b"\0disk1\0a.txt\0b\0c.md\0photo.jpg\0"
    two = search_index([(0, root, 0, 0, 1), (13, 0, 1, 0, 1), (7, 1, 100, 0, 0),
                        (15, 0, 5, 0, 0), (1, root, 2, 0, 1), (20, 4, 3000000, 0, 0)],
                       names2, [2, 1, 3, 5])
    return {"small": small, "two-roots": two, "cut": small[:-9],
            "empty": search_index([(0, root, 0, 0, 1)], b"\0", [])}


def font_seeds():
    """Small font files cut from the real one (res/fonts/fonts.kfp, read
    with tools/make_font.py): a few glyphs of a few fonts, so a seed fits
    the fuzzer's 4096 bytes and still has every table; and the real file's
    first 4096 bytes (refused: too short, but its header and directory are
    the real ones)."""
    import importlib.util
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location(
        "make_font", os.path.join(here, "..", "..", "make_font.py"))
    mf = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mf)
    real = os.path.join(here, "..", "..", "..", "res", "fonts", "fonts.kfp")
    fonts = {(f["style"], f["size"]): f for f in mf.read_pack(real)}

    def cut(font, codepoints):
        glyphs, data = [], bytearray()
        for cp, adv, left, top, w, h, off in font["glyphs"]:
            if cp in codepoints:
                n = (w * h + 1) // 2
                glyphs.append((cp, adv, left, top, w, h, len(data)))
                data += font["bitmaps"][off:off + n]
        index = {g[0]: i for i, g in enumerate(glyphs)}
        return dict(font, glyphs=glyphs, bitmaps=bytes(data),
                    latin1=[index.get(c, mf.NONE) for c in range(256)],
                    fallback=index.get(ord("?"), 0))

    basic = {0x20, ord("?"), ord("A"), ord("g"), 0xE9, 0x20AC}
    seeds = {
        "sans11": mf.pack_bytes([cut(fonts[(0, 11)], basic)]),
        "mono14-box": mf.pack_bytes([cut(fonts[(2, 14)], basic | {0x2500, 0x2502, 0x2588})]),
        "three": mf.pack_bytes([cut(fonts[(0, 13)], {0x20, ord("?")}), cut(fonts[(1, 13)], {ord("?"), ord("i")}),
                       cut(fonts[(2, 12)], {ord("?"), 0x2026})]),
    }
    with open(real, "rb") as f:
        seeds["real-head"] = f.read(4096)
    return seeds


def agentgrant_seeds():
    # G8 (abi/agent.h): every kind of grant the `agents` program takes,
    # and firewall rules naming an agent.
    return {"read": b"read /home/alice/Documents",
            "write": b"write \"/home/alice/My Files\" for 30m",
            "net": b"net tcp to 10.0.0.0/8 port 443-444 for 2h",
            "net-any": b"net any to any",
            "udp": b"net udp to 10.0.2.3 port 53",
            "rule": b"allow out tcp 443 to 1.2.3.4 agent helper profile all for 1d",
            "block": b"block out any agent helper"}


def logchain_seeds():
    # G8c (lib/log_chain.h): logs sealed as the writers seal them - a
    # chain from its start, one after a power cut with its marker, lines
    # from before the chain - so the fuzzer starts from real structure.
    import hashlib
    def link(prev, body):
        return hashlib.sha256(b"kovalen-log-chain-v1\n" + (prev or bytes(32)) + body).digest()
    def seal(lines, prev=None):
        out = b""
        for body in lines:
            h = link(prev, body)
            out += body + b" chain=" + h.hex().encode() + b"\n"
            prev = h
        return out, prev
    lines = [b"2026-12-16 10:%02d:00 exec-refused uid=1000 pid=%d alice: /tmp/x" % (i, i)
             for i in range(8)]
    plain, head = seal(lines)
    cut = b"2026-12-16 10:09:00 login uid=0 pi"
    marker = (b"log-chain: %d byte(s) after the line before were left by an interrupted "
              b"write (sha256 " % len(cut)) + hashlib.sha256(cut).hexdigest().encode() + b")"
    after, _ = seal([marker, b"2026-12-16 10:10:00 login uid=0 pid=1 root"], head)
    return {"chain": b"\x00" + plain,
            "rotated": b"\x02" + plain + seal(lines, head)[0],
            "cut": b"\x00" + plain + cut,
            "attested": b"\x00" + plain + cut + b"\n" + after,
            "older": b"\x01" + b"2026-12-01 before the chain\n" + plain}


def main():
    out = sys.argv[1]
    targets = {"frames": frames(), "tcp": tcp_seeds(), "dhcp": dhcp_seeds(), "dns": dns_seeds(),
               "wifi": wifi_seeds(), "eapol": eapol_seeds(), "ccmp": ccmp_seeds(), "netsvc": netsvc_seeds(),
               "fwconf": fwconf_seeds(), "accounts": accounts_seeds(),
               "searchidx": searchidx_seeds(), "fonts": font_seeds(),
               "applist": applist_seeds(), "appconf": appconf_seeds(), "musl": musl_seeds(),
               "agentgrant": agentgrant_seeds(), "logchain": logchain_seeds()}
    for target, seeds in targets.items():
        folder = os.path.join(out, target)
        os.makedirs(folder, exist_ok=True)
        for name, data in seeds.items():
            with open(os.path.join(folder, name), "wb") as f:
                f.write(data)


if __name__ == "__main__":
    main()
