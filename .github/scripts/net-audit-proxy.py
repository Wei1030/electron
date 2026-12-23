#!/usr/bin/env python3
"""Lightweight HTTP/HTTPS CONNECT pass-through proxy for build network audit & enforcement.

Does NOT decrypt TLS (pure TCP tunnel for CONNECT), so git/python/cipd/gsutil/yarn
never encounter custom-CA certificate errors.

Modes:
  audit   : Forward all requests and log every (stage, method, host, port).
  enforce : Allow only hosts matching --allowlist; reject all others with 403.
"""

import argparse
import fnmatch
import json
import os
import select
import socket
import threading
import time
from urllib.parse import urlsplit


def load_allowlist(path):
    exact = set()
    wildcards = []
    if not path or not os.path.exists(path):
        return exact, wildcards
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


def host_allowed(host, exact, wildcards):
    h = host.strip().lower().rstrip(".")
    if h in ("localhost", "127.0.0.1", "::1"):
        return True
    if h in exact:
        return True
    for pat in wildcards:
        if fnmatch.fnmatchcase(h, pat):
            return True
    return False


class AuditProxy:
    def __init__(self, host, port, mode, allowlist_path, log_path, stage_file):
        self.host = host
        self.port = port
        self.mode = mode
        self.exact, self.wildcards = load_allowlist(allowlist_path)
        self.log_path = log_path
        self.stage_file = stage_file
        self.log_lock = threading.Lock()
        self.blocked_count = 0

    def current_stage(self):
        if self.stage_file and os.path.exists(self.stage_file):
            try:
                with open(self.stage_file, "r", encoding="utf-8") as f:
                    s = f.read().strip()
                    if s:
                        return s
            except OSError:
                pass
        return "unknown"

    def log_event(self, method, target_host, target_port, allowed, url=""):
        rec = {
            "ts": round(time.time(), 3),
            "stage": self.current_stage(),
            "method": method,
            "host": target_host.lower().rstrip("."),
            "port": target_port,
            "allowed": allowed,
        }
        if url:
            rec["url"] = url
        line = json.dumps(rec, ensure_ascii=False)
        with self.log_lock:
            if not allowed:
                self.blocked_count += 1
            if self.log_path:
                with open(self.log_path, "a", encoding="utf-8") as f:
                    f.write(line + "\n")
        if not allowed:
            print(f"[BLOCKED PROXY] stage={rec['stage']} {method} {target_host}:{target_port}", flush=True)

    @staticmethod
    def read_headers(sock):
        buf = b""
        sock.settimeout(30.0)
        while b"\r\n\r\n" not in buf:
            chunk = sock.recv(4096)
            if not chunk:
                break
            buf += chunk
            if len(buf) > 65536:
                break
        return buf

    @staticmethod
    def tunnel(client, remote):
        client.setblocking(False)
        remote.setblocking(False)
        sockets = [client, remote]
        try:
            while True:
                rlist, _, elist = select.select(sockets, [], sockets, 60.0)
                if elist or not rlist:
                    break
                for s in rlist:
                    other = remote if s is client else client
                    try:
                        data = s.recv(65536)
                    except BlockingIOError:
                        continue
                    if not data:
                        return
                    other.setblocking(True)
                    other.sendall(data)
                    other.setblocking(False)
        except OSError:
            pass

    def handle_client(self, client_sock):
        remote_sock = None
        try:
            raw = self.read_headers(client_sock)
            if not raw:
                return
            head_end = raw.find(b"\r\n\r\n")
            head = raw[:head_end] if head_end != -1 else raw
            rest = raw[head_end + 4:] if head_end != -1 else b""
            lines = head.split(b"\r\n")
            if not lines:
                return
            req_line = lines[0].decode("latin1", errors="replace")
            parts = req_line.split()
            if len(parts) < 3:
                return
            method, target, version = parts[0], parts[1], parts[2]

            if method.upper() == "CONNECT":
                if target.startswith("["):
                    # IPv6 literal [::1]:443
                    rb = target.rfind("]")
                    host = target[1:rb]
                    port = int(target[rb + 2:]) if rb + 2 < len(target) else 443
                elif ":" in target:
                    host, p = target.rsplit(":", 1)
                    port = int(p)
                else:
                    host, port = target, 443

                allowed = True if self.mode == "audit" else host_allowed(host, self.exact, self.wildcards)
                self.log_event("CONNECT", host, port, allowed)
                if not allowed:
                    client_sock.sendall(
                        b"HTTP/1.1 403 Forbidden\r\nContent-Length: 28\r\nConnection: close\r\n\r\nBlocked by allowlist proxy.\n"
                    )
                    return

                remote_sock = socket.create_connection((host, port), timeout=30.0)
                client_sock.sendall(b"HTTP/1.1 200 Connection Established\r\n\r\n")
                if rest:
                    remote_sock.sendall(rest)
                self.tunnel(client_sock, remote_sock)
            else:
                # Plain HTTP proxy request
                parsed = urlsplit(target)
                host = parsed.hostname or ""
                port = parsed.port or 80
                if not host:
                    for ln in lines[1:]:
                        low = ln.lower()
                        if low.startswith(b"host:"):
                            hv = ln.split(b":", 1)[1].strip().decode("latin1", errors="replace")
                            if ":" in hv and not hv.startswith("["):
                                host, p = hv.rsplit(":", 1)
                                port = int(p)
                            else:
                                host = hv.strip("[]")
                            break
                if not host:
                    return

                allowed = True if self.mode == "audit" else host_allowed(host, self.exact, self.wildcards)
                self.log_event(method.upper(), host, port, allowed, url=target[:256])
                if not allowed:
                    client_sock.sendall(
                        b"HTTP/1.1 403 Forbidden\r\nContent-Length: 28\r\nConnection: close\r\n\r\nBlocked by allowlist proxy.\n"
                    )
                    return

                # Rewrite request path from absolute-form to origin-form
                path_q = parsed.path or "/"
                if parsed.query:
                    path_q += "?" + parsed.query
                new_lines = [f"{method} {path_q} {version}".encode("latin1")]
                for ln in lines[1:]:
                    if not ln.lower().startswith(b"proxy-connection:"):
                        new_lines.append(ln)
                new_lines.append(b"Connection: close")
                fwd = b"\r\n".join(new_lines) + b"\r\n\r\n" + rest

                remote_sock = socket.create_connection((host, port), timeout=30.0)
                remote_sock.sendall(fwd)
                self.tunnel(client_sock, remote_sock)
        except Exception:
            try:
                client_sock.sendall(b"HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\n\r\n")
            except OSError:
                pass
        finally:
            if remote_sock is not None:
                try:
                    remote_sock.close()
                except OSError:
                    pass
            try:
                client_sock.close()
            except OSError:
                pass

    def serve_forever(self):
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((self.host, self.port))
        srv.listen(256)
        print(f"[net-audit-proxy] listening on {self.host}:{self.port} mode={self.mode}", flush=True)
        while True:
            conn, _ = srv.accept()
            t = threading.Thread(target=self.handle_client, args=(conn,), daemon=True)
            t.start()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--mode", choices=["audit", "enforce"], default="audit")
    ap.add_argument("--allowlist", default="")
    ap.add_argument("--log", required=True)
    ap.add_argument("--stage-file", default="")
    args = ap.parse_args()

    os.makedirs(os.path.dirname(os.path.abspath(args.log)), exist_ok=True)
    proxy = AuditProxy(args.host, args.port, args.mode, args.allowlist, args.log, args.stage_file)
    proxy.serve_forever()


if __name__ == "__main__":
    main()
