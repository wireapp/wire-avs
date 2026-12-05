#!/usr/bin/env python3
"""Read the DTLS handshakes out of a pcap file (stdlib only).

For each UDP flow, finds the plaintext handshake messages and reports:

  - ClientHello: offered versions, groups and key shares
  - ServerHello: chosen version, cipher and key exchange group
    (DTLS 1.3: key_share; DTLS 1.2: the ServerKeyExchange curve)
  - HelloRetryRequest, if the server sent one

DTLS 1.3 encrypts everything after the ServerHello, but the ServerHello
itself is plaintext, so the group is always visible on the wire. Handles
fragmented handshake messages and several records per datagram; skips
STUN, RTP and encrypted records.

Usage: python3 test/p2p/dtls_pcap.py capture.pcap
"""

import struct
import sys

GROUPS = {
    0x0017: "P-256", 0x0018: "P-384", 0x0019: "P-521",
    0x001d: "X25519", 0x001e: "X448",
    0x11ec: "X25519MLKEM768", 0x11eb: "SecP256r1MLKEM768",
    0x6399: "X25519Kyber768Draft00",
}
VERSIONS = {0xfeff: "DTLSv1.0", 0xfefd: "DTLSv1.2", 0xfefc: "DTLSv1.3"}
# SHA-256("HelloRetryRequest"), the ServerHello.random of an HRR
HRR_RANDOM = bytes.fromhex(
    "cf21ad74e59a6111be1d8c021e65b891c2a211167abb8c5e079e09e2c8a8339c")

HT_CLIENT_HELLO, HT_SERVER_HELLO, HT_SERVER_KEY_EXCHANGE = 1, 2, 12


def group_name(g):
    return GROUPS.get(g, "0x%04x" % g)


def version_name(v):
    return VERSIONS.get(v, "0x%04x" % v)


def read_pcap(path):
    """Yield (src, dst, udp_payload) for every UDP packet."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 24:
        return
    magic = data[:4]
    if magic in (b"\xd4\xc3\xb2\xa1", b"\x4d\x3c\xb2\xa1"):
        e = "<"
    elif magic in (b"\xa1\xb2\xc3\xd4", b"\xa1\xb2\x3c\x4d"):
        e = ">"
    else:
        raise ValueError("not a pcap file (pcapng is not supported)")
    linktype = struct.unpack(e + "I", data[20:24])[0]
    off = 24
    while off + 16 <= len(data):
        incl = struct.unpack(e + "I", data[off + 8:off + 12])[0]
        pkt = data[off + 16:off + 16 + incl]
        off += 16 + incl
        if linktype in (0, 108):      # BSD loopback (NULL / LOOP)
            ip = pkt[4:]
        elif linktype == 1:           # Ethernet
            if len(pkt) < 14:
                continue
            etype = struct.unpack(">H", pkt[12:14])[0]
            if etype not in (0x0800, 0x86dd):
                continue
            ip = pkt[14:]
        else:
            continue
        if not ip:
            continue
        ver = ip[0] >> 4
        if ver == 4:
            ihl = (ip[0] & 0x0f) * 4
            if len(ip) < ihl + 8 or ip[9] != 17:
                continue
            src = "%d.%d.%d.%d" % tuple(ip[12:16])
            dst = "%d.%d.%d.%d" % tuple(ip[16:20])
            udp = ip[ihl:]
        elif ver == 6:
            if len(ip) < 48 or ip[6] != 17:
                continue
            src = "[%s]" % ip[8:24].hex()
            dst = "[%s]" % ip[24:40].hex()
            udp = ip[40:]
        else:
            continue
        sport, dport = struct.unpack(">HH", udp[:4])
        yield ("%s:%d" % (src, sport), "%s:%d" % (dst, dport), udp[8:])


def handshake_fragments(payload):
    """Yield (msg_type, msg_len, msg_seq, frag_off, frag) from the
    plaintext DTLS handshake records in one datagram."""
    off = 0
    while off + 13 <= len(payload):
        ctype = payload[off]
        if ctype & 0xe0 == 0x20:
            # DTLS 1.3 unified header (encrypted): length is not fixed
            # here, and everything after it is encrypted anyway
            return
        if ctype not in (20, 21, 22, 23):
            return
        epoch = struct.unpack(">H", payload[off + 3:off + 5])[0]
        rlen = struct.unpack(">H", payload[off + 11:off + 13])[0]
        rec = payload[off + 13:off + 13 + rlen]
        off += 13 + rlen
        if ctype != 22 or epoch != 0:
            continue
        h = 0
        while h + 12 <= len(rec):
            mtype = rec[h]
            mlen = int.from_bytes(rec[h + 1:h + 4], "big")
            mseq = struct.unpack(">H", rec[h + 4:h + 6])[0]
            foff = int.from_bytes(rec[h + 6:h + 9], "big")
            flen = int.from_bytes(rec[h + 9:h + 12], "big")
            yield mtype, mlen, mseq, foff, rec[h + 12:h + 12 + flen]
            h += 12 + flen


def parse_extensions(buf):
    exts = {}
    if len(buf) < 2:
        return exts
    total = struct.unpack(">H", buf[:2])[0]
    off = 2
    end = min(len(buf), 2 + total)
    while off + 4 <= end:
        etype, elen = struct.unpack(">HH", buf[off:off + 4])
        exts[etype] = buf[off + 4:off + 4 + elen]
        off += 4 + elen
    return exts


def parse_client_hello(b):
    off = 2 + 32
    off += 1 + b[off]                                 # session_id
    off += 1 + b[off]                                 # cookie (DTLS)
    off += 2 + struct.unpack(">H", b[off:off + 2])[0]  # cipher_suites
    off += 1 + b[off]                                 # compression
    exts = parse_extensions(b[off:])
    out = {"type": "ClientHello"}
    sv = exts.get(0x002b)
    if sv:
        out["versions"] = [version_name(struct.unpack(">H", sv[i:i + 2])[0])
                           for i in range(1, 1 + sv[0], 2)]
    sg = exts.get(0x000a)
    if sg:
        n = struct.unpack(">H", sg[:2])[0]
        out["groups"] = [group_name(struct.unpack(">H", sg[i:i + 2])[0])
                         for i in range(2, 2 + n, 2)]
    ks = exts.get(0x0033)
    if ks:
        shares = []
        i = 2
        while i + 4 <= len(ks):
            g, klen = struct.unpack(">HH", ks[i:i + 4])
            shares.append(group_name(g))
            i += 4 + klen
        out["key_shares"] = shares
    return out


def parse_server_hello(b):
    legacy = struct.unpack(">H", b[:2])[0]
    random = b[2:34]
    off = 34
    off += 1 + b[off]                                 # session_id
    cipher = struct.unpack(">H", b[off:off + 2])[0]
    off += 3                                          # cipher + compression
    exts = parse_extensions(b[off:])
    hrr = random == HRR_RANDOM
    out = {"type": "HelloRetryRequest" if hrr else "ServerHello",
           "cipher": "0x%04x" % cipher}
    sv = exts.get(0x002b)
    out["version"] = version_name(struct.unpack(">H", sv[:2])[0]
                                  if sv and len(sv) >= 2 else legacy)
    ks = exts.get(0x0033)
    if ks and len(ks) >= 2:
        out["group"] = group_name(struct.unpack(">H", ks[:2])[0])
    return out


def parse_server_key_exchange(b):
    # ECDHE: curve_type 3 (named_curve), then the group
    if len(b) >= 3 and b[0] == 3:
        return {"type": "ServerKeyExchange",
                "group": group_name(struct.unpack(">H", b[1:3])[0])}
    return None


def analyze(path):
    """Return a list of handshake summaries, one per (client, server)."""
    frags = {}      # (src, dst, mtype, mseq) -> [bytearray, filled set]
    seen = set()
    msgs = []       # (src, dst, parsed)
    for src, dst, payload in read_pcap(path):
        if not payload or not 20 <= payload[0] <= 63:
            continue                                  # not DTLS (RFC 7983)
        for mtype, mlen, mseq, foff, frag in handshake_fragments(payload):
            if mtype not in (HT_CLIENT_HELLO, HT_SERVER_HELLO,
                             HT_SERVER_KEY_EXCHANGE):
                continue
            key = (src, dst, mtype, mseq)
            if key in seen:
                continue                              # retransmission
            buf, filled = frags.setdefault(key, [bytearray(mlen), set()])
            buf[foff:foff + len(frag)] = frag
            filled.update(range(foff, foff + len(frag)))
            if len(filled) < mlen:
                continue
            seen.add(key)
            try:
                if mtype == HT_CLIENT_HELLO:
                    parsed = parse_client_hello(bytes(buf))
                elif mtype == HT_SERVER_HELLO:
                    parsed = parse_server_hello(bytes(buf))
                else:
                    parsed = parse_server_key_exchange(bytes(buf))
            except (IndexError, struct.error):
                parsed = {"type": "unparsable", "mtype": mtype}
            if parsed:
                msgs.append((src, dst, parsed))

    # One summary per handshake: client -> server flow
    hs = {}
    for src, dst, p in msgs:
        if p["type"] == "ClientHello":
            h = hs.setdefault((src, dst), {"client": src, "server": dst})
            h.setdefault("client_hellos", []).append(p)
        else:
            h = hs.setdefault((dst, src), {"client": dst, "server": src})
            if p["type"] == "HelloRetryRequest":
                h["hrr"] = True
                h["hrr_group"] = p.get("group")
            elif p["type"] == "ServerHello":
                h["version"] = p["version"]
                h["cipher"] = p["cipher"]
                if "group" in p:
                    h["group"] = p["group"]
            elif p["type"] == "ServerKeyExchange" and "group" not in h:
                h["group"] = p["group"]
    for h in hs.values():
        h.setdefault("hrr", False)
    return list(hs.values())


def describe(h):
    ch = (h.get("client_hellos") or [{}])[0]
    s = "%s -> %s: %s group=%s hrr=%s" % (
        h["client"], h["server"], h.get("version", "?"),
        h.get("group", "?"), "yes" if h["hrr"] else "no")
    if h["hrr"]:
        s += " (HRR asked for %s)" % h.get("hrr_group")
    if ch:
        s += "; client offered versions=%s key_shares=%s" % (
            ",".join(ch.get("versions", ["(1.2 only)"])),
            ",".join(ch.get("key_shares", ["-"])))
    return s


if __name__ == "__main__":
    for h in analyze(sys.argv[1]):
        print(describe(h))
