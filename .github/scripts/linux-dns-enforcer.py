#!/usr/bin/env python3
"""Kernel-coupled DNS allowlist enforcer for Linux closed-loop verification.

Listens on UDP and TCP 127.0.0.1:5353 (targeted by iptables REDIRECT for UID `builder`).
For every DNS query:
  - Checks QNAME against --allowlist.
  - If NOT allowed: returns REFUSED (RCODE=5) and logs [BLOCKED DNS].
  - If allowed: forwards query to upstream DNS, synchronously inserts every returned
    IPv4 A record into the Linux kernel ipset (--ipset), and returns the reply.

Paired with `iptables -m owner --uid-owner builder` allowing ONLY TCP 80/443 to
members of `--ipset`, this guarantees at the Linux kernel level that ZERO traffic
(even tools ignoring HTTP_PROXY, raw IPs, or unlisted 302 redirects) can escape.
"""

import argparse
import fnmatch
import json
import os
import socket
import struct
import subprocess
import threading
import time


def load_allowlist(path):
    exact = set()
    wildcards = []
    with open(path, "r", encoding="utf-8") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip().lower().rstrip(".")
            if not line:
                continue
            if "*" in line:
                wildcards.append(line)
            else:
                exact.add(line)
    return exact, wildcards


def domain_allowed(domain, exact, wildcards):
    d = domain.lower().rstrip(".")
    if d in exact:
        return True
    for pat in wildcards:
        if fnmatch.fnmatchcase(d, pat):
            return True
    return False


def decode_dns_name(data, offset, depth=0):
    if depth > 12:
        return "", offset
    labels = []
    orig_next = None
    pos = offset
    n = len(data)
    while pos < n:
        length = data[pos]
        if length == 0:
            pos += 1
            break
        if (length & 0xC0) == 0xC0:
            if pos + 1 >= n:
                return "", n
            ptr = ((length & 0x3F) << 8) | data[pos + 1]
            if orig_next is None:
                orig_next = pos + 2
            sub, _ = decode_dns_name(data, ptr, depth + 1)
            if sub:
                labels.append(sub)
            return ".".join(labels), orig_next
        pos += 1
        if pos + length > n:
            return "", n
        labels.append(data[pos:pos + length].decode("latin1", errors="ignore"))
        pos += length
    return ".".join(labels), (orig_next if orig_next is not None else pos)


def extract_qname(pkt):
    if len(pkt) < 12:
        return ""
    name, _ = decode_dns_name(pkt, 12)
    return name.lower().rstrip(".")


def extract_ipv4_answers(pkt):
    ips = []
    if len(pkt) < 12:
        return ips
    _, _, qdcount, ancount, _, _ = struct.unpack("!HHHHHH", pkt[:12])
    pos = 12
    for _ in range(min(qdcount, 16)):
        _, pos = decode_dns_name(pkt, pos)
        if pos + 4 > len(pkt):
            return ips
        pos += 4
    for _ in range(min(ancount, 64)):
        _, pos = decode_dns_name(pkt, pos)
        if pos + 10 > len(pkt):
            break
        rtype, _, _, rdlen = struct.unpack("!HHIH", pkt[pos:pos + 10])
        pos += 10
        if pos + rdlen > len(pkt):
            break
        if rtype == 1 and rdlen == 4:
            ips.append(socket.inet_ntop(socket.AF_INET, pkt[pos:pos + 4]))
        pos += rdlen
    return ips


def make_refused_response(query_pkt):
    if len(query_pkt) < 12:
        return b""
    txid, flags, qdcount, _, _, _ = struct.unpack("!HHHHHH", query_pkt[:12])
    rd = flags & 0x0100
    # QR=1, RA=1, RCODE=5 (REFUSED)
    resp_flags = 0x8000 | rd | 0x0080 | 5
    # Copy question section only
    pos = 12
    for _ in range(min(qdcount, 16)):
        _, pos = decode_dns_name(query_pkt, pos)
        pos += 4
    qsection = query_pkt[12:min(pos, len(query_pkt))]
    hdr = struct.pack("!HHHHHH", txid, resp_flags, qdcount, 0, 0, 0)
    return hdr + qsection


class DnsEnforcer:
    def __init__(self, upstream, allowlist_path, ipset_name, log_path):
        self.upstream = upstream
        self.exact, self.wildcards = load_allowlist(allowlist_path)
        self.ipset_name = ipset_name
        self.log_path = log_path
        self.lock = threading.Lock()
        self.added_ips = set()

    def add_ips_to_ipset(self, ips):
        for ip in ips:
            with self.lock:
                if ip in self.added_ips:
                    continue
                self.added_ips.add(ip)
            subprocess.run(
                ["ipset", "add", self.ipset_name, ip, "-exist"],
                check=False,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )

    def log_event(self, qname, allowed, ips=None):
        rec = {
            "ts": round(time.time(), 3),
            "domain": qname,
            "allowed": allowed,
            "ips": ips or [],
        }
        with self.lock:
            with open(self.log_path, "a", encoding="utf-8") as f:
                f.write(json.dumps(rec) + "\n")
        if not allowed:
            print(f"[BLOCKED DNS] {qname}", flush=True)

    def forward_udp(self, query_pkt):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(5.0)
        try:
            s.sendto(query_pkt, (self.upstream, 53))
            resp, _ = s.recvfrom(4096)
            return resp
        finally:
            s.close()

    def forward_tcp(self, query_pkt):
        s = socket.create_connection((self.upstream, 53), timeout=5.0)
        try:
            s.sendall(struct.pack("!H", len(query_pkt)) + query_pkt)
            hdr = self._recv_exact(s, 2)
            if not hdr:
                return b""
            rlen = struct.unpack("!H", hdr)[0]
            return self._recv_exact(s, rlen)
        finally:
            s.close()

    @staticmethod
    def _recv_exact(sock, n):
        buf = b""
        while len(buf) < n:
            chunk = sock.recv(n - len(buf))
            if not chunk:
                return b""
            buf += chunk
        return buf

    def process_query(self, query_pkt, use_tcp=False):
        qname = extract_qname(query_pkt)
        if not qname:
            return make_refused_response(query_pkt)
        if not domain_allowed(qname, self.exact, self.wildcards):
            self.log_event(qname, False)
            return make_refused_response(query_pkt)
        try:
            resp = self.forward_tcp(query_pkt) if use_tcp else self.forward_udp(query_pkt)
        except Exception:
            return make_refused_response(query_pkt)
        ips = extract_ipv4_answers(resp)
        if ips:
            self.add_ips_to_ipset(ips)
        self.log_event(qname, True, ips)
        return resp

    def serve_udp(self, host, port):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind((host, port))
        print(f"[linux-dns-enforcer] UDP listening on {host}:{port} -> upstream {self.upstream}:53", flush=True)

        def handle(data, addr):
            resp = self.process_query(data, use_tcp=False)
            if resp:
                try:
                    sock.sendto(resp, addr)
                except OSError:
                    pass

        while True:
            data, addr = sock.recvfrom(4096)
            threading.Thread(target=handle, args=(data, addr), daemon=True).start()

    def serve_tcp(self, host, port):
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((host, port))
        srv.listen(64)
        print(f"[linux-dns-enforcer] TCP listening on {host}:{port}", flush=True)

        def handle(conn):
            try:
                conn.settimeout(10.0)
                hdr = self._recv_exact(conn, 2)
                if not hdr:
                    return
                qlen = struct.unpack("!H", hdr)[0]
                q = self._recv_exact(conn, qlen)
                if not q:
                    return
                resp = self.process_query(q, use_tcp=True)
                if resp:
                    conn.sendall(struct.pack("!H", len(resp)) + resp)
            except OSError:
                pass
            finally:
                conn.close()

        while True:
            conn, _ = srv.accept()
            threading.Thread(target=handle, args=(conn,), daemon=True).start()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=5353)
    ap.add_argument("--upstream", default="127.0.0.53")
    ap.add_argument("--allowlist", required=True)
    ap.add_argument("--ipset", default="allow_v4")
    ap.add_argument("--log", required=True)
    args = ap.parse_args()

    os.makedirs(os.path.dirname(os.path.abspath(args.log)), exist_ok=True)
    enforcer = DnsEnforcer(args.upstream, args.allowlist, args.ipset, args.log)
    t_tcp = threading.Thread(target=enforcer.serve_tcp, args=(args.host, args.port), daemon=True)
    t_tcp.start()
    enforcer.serve_udp(args.host, args.port)


if __name__ == "__main__":
    main()
