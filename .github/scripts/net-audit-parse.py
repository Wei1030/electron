#!/usr/bin/env python3
"""Pure-Python network capture parser for Electron/Chromium build domain auditing.

Parses:
  - Per-stage .pcap / .pcapng files (Linux tcpdump or Windows pktmon etl2pcap):
      * DNS queries & A/AAAA/CNAME answers (UDP/TCP port 53)
      * TLS ClientHello SNI hostnames (TCP port 443 or any TCP port)
      * HTTP Host headers (TCP port 80)
      * Outbound TCP SYN destination (IP, port) pairs to detect raw-IP or non-443 traffic
  - Optional proxy JSONL log from net-audit-proxy.py

Outputs:
  - JSON summary report (--out-json)
  - Clean deduplicated build domain whitelist (--out-domains)
  - Human-readable Markdown report (--out-md)
"""

import argparse
import fnmatch
import glob
import ipaddress
import json
import os
import socket
import struct
from collections import defaultdict

# Known CI runner / cloud host control-plane domains that are NOT part of
# Electron/Chromium building on an on-prem corporate machine. They are NOT
# silently dropped — they are listed separately in the report for transparency.
CI_NOISE_PATTERNS = [
    "*.actions.githubusercontent.com",
    "actions.githubusercontent.com",
    "vstoken.actions.githubusercontent.com",
    "pipelines*.actions.githubusercontent.com",
    "results-receiver.actions.githubusercontent.com",
    "*.githubapp.com",
    "168.63.129.16",
    "169.254.169.254",
    "productionresultssa*.blob.core.windows.net",
    "*.blob.core.windows.net",  # GitHub Actions cache / runner log storage (review in report)
    "*.queue.core.windows.net",
    "*.servicebus.windows.net",
    "*.msecnd.net",
    "*.trafficmanager.net",
    "*.telemetry.microsoft.com",
    "telemetry.visualstudio.microsoft.com",
    "mobile.events.data.microsoft.com",
    "www.microsoft.com",  # Windows CryptoAPI background CRL/trust check (not used by build proxy)
    "v10.events.data.microsoft.com",
    "v20.events.data.microsoft.com",
    "settings-win.data.microsoft.com",
    "wdcp.microsoft.com",
    "wdcpalt.microsoft.com",
    "ctldl.windowsupdate.com",
    "ocsp.digicert.com",
    "crl3.digicert.com",
    "crl4.digicert.com",
    "ocsp.sectigo.com",
    "ocsp.pki.goog",
    "crl.pki.goog",
    "c.pki.goog",
    "i.pki.goog",
    "r3.o.lencr.org",
    "e5.o.lencr.org",
    "e6.o.lencr.org",
    "*.windowsupdate.com",
    "*.update.microsoft.com",
    "*.delivery.mp.microsoft.com",
    "*.do.dsp.mp.microsoft.com",
    "login.live.com",
    "ntp.ubuntu.com",
    "time.windows.com",
    "*.internal.cloudapp.net",
    "*.localdomain",
    "*.local",
    "localhost",
]

# Known domain purpose annotations (prefix/wildcard matched for the report).
PURPOSE_HINTS = [
    ("chromium.googlesource.com", "Chromium / depot_tools / 子模块 Git 源码仓库"),
    ("*.googlesource.com", "Google Git 源码仓库（Chromium 及其第三方子仓库）"),
    ("github.com", "Electron 源码及 GitHub 托管子依赖仓库 / Release 下载"),
    ("*.githubusercontent.com", "GitHub Release / Raw 文件重定向目标域名"),
    ("api.github.com", "GitHub API（Release/Tag/依赖元数据查询）"),
    ("codeload.github.com", "GitHub 源码压缩包下载"),
    ("chrome-infra-packages.appspot.com", "CIPD 二进制工具包索引与元数据（gn / ninja / python / git 等）"),
    ("storage.googleapis.com", "GCS 存储桶（depot_tools / CIPD 实体包 / Clang / Rust / Sysroot / 预编二进制）"),
    ("www.googleapis.com", "Google Cloud Storage JSON API（gsutil / download_from_google_storage 对象下载）"),
    ("commondatastorage.googleapis.com", "Chromium GCS 旧域名（Clang / Sysroot / 工具链下载）"),
    ("us-python.pkg.dev", "Google Artifact Registry Python Wheel 源（depot_tools / vpython3 虚拟环境依赖）"),
    ("dev-cdn.electronjs.org", "Electron Linux Debian Sysroot 下载（electron/script/sysroots.json，仅 Linux）"),
    ("dev-cdn-experimental.electronjs.org", "Electron PGO Profile 下载钩子（electron/script/pgo/download-profiles.py）"),
    ("downloads.sentry-cdn.com", "Electron package.json 中 @sentry/cli 的二进制下载（yarn install 期间）"),
    ("cit-cli-metrics.appspot.com", "depot_tools CLI 遥测上报（可选，可设 DEPOT_TOOLS_METRICS=0 关闭，拦截不影响构建）"),
    ("dl.google.com", "Google 下载 CDN（工具链 / 二进制包）"),
    ("chromium-nodejs.storage.googleapis.com", "Chromium 预编译 Node.js 二进制"),
    ("nodejs.org", "Node.js 源码/二进制/头文件"),
    ("registry.npmjs.org", "npm 包注册中心（Electron / DevTools JS 依赖）"),
    ("registry.yarnpkg.com", "Yarn 包注册中心（Electron JS 依赖）"),
    ("repo.yarnpkg.com", "Yarn 自身版本下载（Corepack / Yarn 4）"),
    ("pypi.org", "Python PyPI 依赖"),
    ("files.pythonhosted.org", "Python 包文件下载"),
    ("static.rust-lang.org", "Rust 工具链下载"),
    ("crates.io", "Rust Crate 注册中心"),
    ("static.crates.io", "Rust Crate 压缩包下载"),
    ("download.microsoft.com", "Microsoft SDK / 工具下载"),
    ("*.microsoft.com", "Microsoft 服务 / 证书 / SDK"),
]


def is_ci_noise(domain):
    d = domain.lower().rstrip(".")
    if not d or "." not in d:
        return True
    if d.endswith(".arpa"):
        return True
    for pat in CI_NOISE_PATTERNS:
        if fnmatch.fnmatchcase(d, pat):
            return True
    return False


def describe_domain(domain):
    d = domain.lower().rstrip(".")
    for pat, desc in PURPOSE_HINTS:
        if fnmatch.fnmatchcase(d, pat):
            return desc
    return "构建过程中访问的第三方/重定向域名（建议结合所属阶段复核）"


def is_public_ip(ip_str):
    try:
        ip = ipaddress.ip_address(ip_str)
        return not (
            ip.is_private
            or ip.is_loopback
            or ip.is_link_local
            or ip.is_multicast
            or ip.is_reserved
            or ip.is_unspecified
            or ip_str == "168.63.129.16"  # Azure host wireserver
        )
    except ValueError:
        return False


def iter_pcap_packets(path):
    """Yield (linktype, packet_bytes) from classic .pcap or .pcapng."""
    with open(path, "rb") as f:
        magic = f.read(4)
        f.seek(0)
        if len(magic) < 4:
            return
        if magic in (b"\xd4\xc3\xb2\xa1", b"\xa1\xb2\xc3\xd4", b"\x4d\x3c\xb2\xa1", b"\xa1\xb2\x3c\x4d"):
            endian = "<" if magic in (b"\xd4\xc3\xb2\xa1", b"\x4d\x3c\xb2\xa1") else ">"
            gh = f.read(24)
            if len(gh) < 24:
                return
            _, _, _, _, _, _, linktype = struct.unpack(endian + "IHHiIII", gh)
            while True:
                ph = f.read(16)
                if len(ph) < 16:
                    break
                _, _, incl_len, _ = struct.unpack(endian + "IIII", ph)
                pkt = f.read(incl_len)
                if len(pkt) < incl_len:
                    break
                yield linktype, pkt
        elif magic == b"\x0a\x0d\x0d\x0a":
            # PCAPNG
            interfaces = []
            endian = "<"
            while True:
                bh = f.read(8)
                if len(bh) < 8:
                    break
                btype = struct.unpack(endian + "I", bh[:4])[0]
                if btype == 0x0A0D0D0A:
                    # Section Header Block: determine endianness from byte-order magic
                    body_start = f.read(4)
                    if len(body_start) < 4:
                        break
                    endian = "<" if body_start == b"\x4d\x3c\x2b\x1a" else ">"
                    blen = struct.unpack(endian + "I", bh[4:8])[0]
                    if blen < 12:
                        break
                    f.seek(blen - 12, os.SEEK_CUR)
                    interfaces = []
                    continue
                blen = struct.unpack(endian + "I", bh[4:8])[0]
                if blen < 12:
                    break
                body = f.read(blen - 12)
                trailer = f.read(4)
                if len(body) < blen - 12 or len(trailer) < 4:
                    break
                if btype == 0x00000001:  # Interface Description Block
                    if len(body) >= 2:
                        lt = struct.unpack(endian + "H", body[:2])[0]
                        interfaces.append(lt)
                elif btype == 0x00000006:  # Enhanced Packet Block
                    if len(body) >= 20:
                        iface_id, _, _, cap_len, _ = struct.unpack(endian + "IIIII", body[:20])
                        lt = interfaces[iface_id] if iface_id < len(interfaces) else 1
                        yield lt, body[20:20 + cap_len]
                elif btype == 0x00000003:  # Simple Packet Block
                    if len(body) >= 4:
                        lt = interfaces[0] if interfaces else 1
                        yield lt, body[4:]


def strip_link_header(linktype, pkt):
    """Return (ethertype_or_ipver, ip_payload) or (None, None)."""
    if linktype == 1:  # Ethernet
        if len(pkt) < 14:
            return None, None
        etype = struct.unpack("!H", pkt[12:14])[0]
        off = 14
        while etype in (0x8100, 0x88A8) and len(pkt) >= off + 4:
            etype = struct.unpack("!H", pkt[off + 2:off + 4])[0]
            off += 4
        return etype, pkt[off:]
    if linktype == 113:  # Linux SLL
        if len(pkt) < 16:
            return None, None
        etype = struct.unpack("!H", pkt[14:16])[0]
        return etype, pkt[16:]
    if linktype == 276:  # Linux SLL2
        if len(pkt) < 20:
            return None, None
        etype = struct.unpack("!H", pkt[0:2])[0]
        return etype, pkt[20:]
    if linktype in (101, 12):  # Raw IP
        if not pkt:
            return None, None
        ver = pkt[0] >> 4
        return (0x0800 if ver == 4 else 0x86DD if ver == 6 else None), pkt
    if linktype == 0:  # BSD loopback
        if len(pkt) < 4:
            return None, None
        fam = struct.unpack("<I", pkt[:4])[0]
        return (0x0800 if fam == 2 else 0x86DD if fam in (10, 24, 28, 30) else None), pkt[4:]
    return None, None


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


def parse_dns(payload):
    """Return (queries, ip_mappings[(ip, domain)], cname_pairs[(alias, target)])."""
    queries = []
    ip_mappings = []
    cnames = []
    if len(payload) < 12:
        return queries, ip_mappings, cnames
    _, flags, qdcount, ancount, _, _ = struct.unpack("!HHHHHH", payload[:12])
    pos = 12
    qnames = []
    for _ in range(min(qdcount, 16)):
        name, pos = decode_dns_name(payload, pos)
        if pos + 4 > len(payload):
            break
        pos += 4
        if name:
            low = name.lower().rstrip(".")
            queries.append(low)
            qnames.append(low)

    is_response = (flags & 0x8000) != 0
    if is_response and ancount > 0:
        primary_q = qnames[0] if qnames else ""
        for _ in range(min(ancount, 64)):
            aname, pos = decode_dns_name(payload, pos)
            if pos + 10 > len(payload):
                break
            rtype, _, _, rdlen = struct.unpack("!HHIH", payload[pos:pos + 10])
            pos += 10
            if pos + rdlen > len(payload):
                break
            rdata = payload[pos:pos + rdlen]
            pos += rdlen
            dom = (primary_q or aname).lower().rstrip(".")
            if rtype == 1 and rdlen == 4:  # A
                ip = socket.inet_ntop(socket.AF_INET, rdata)
                if dom:
                    ip_mappings.append((ip, dom))
                if aname:
                    ip_mappings.append((ip, aname.lower().rstrip(".")))
            elif rtype == 28 and rdlen == 16:  # AAAA
                ip = socket.inet_ntop(socket.AF_INET6, rdata)
                if dom:
                    ip_mappings.append((ip, dom))
            elif rtype == 5:  # CNAME
                target, _ = decode_dns_name(payload, pos - rdlen)
                if target and dom:
                    cnames.append((dom, target.lower().rstrip(".")))
    return queries, ip_mappings, cnames


def parse_tls_sni(payload):
    """Extract SNI hostname from a TLS ClientHello TCP payload, if present."""
    if len(payload) < 43:
        return None
    if payload[0] != 0x16 or payload[1] != 0x03:
        return None
    # Handshake header starts at offset 5
    if payload[5] != 0x01:  # ClientHello
        return None
    pos = 5 + 4 + 2 + 32  # handshake hdr + version + random
    if pos >= len(payload):
        return None
    sess_len = payload[pos]
    pos += 1 + sess_len
    if pos + 2 > len(payload):
        return None
    cs_len = struct.unpack("!H", payload[pos:pos + 2])[0]
    pos += 2 + cs_len
    if pos + 1 > len(payload):
        return None
    comp_len = payload[pos]
    pos += 1 + comp_len
    if pos + 2 > len(payload):
        return None
    ext_total = struct.unpack("!H", payload[pos:pos + 2])[0]
    pos += 2
    end = min(len(payload), pos + ext_total)
    while pos + 4 <= end:
        etype, elen = struct.unpack("!HH", payload[pos:pos + 4])
        pos += 4
        if pos + elen > end:
            break
        if etype == 0x0000 and elen >= 5:  # server_name
            sni_pos = pos + 2  # skip server_name_list_length
            while sni_pos + 3 <= pos + elen:
                ntype = payload[sni_pos]
                nlen = struct.unpack("!H", payload[sni_pos + 1:sni_pos + 3])[0]
                sni_pos += 3
                if ntype == 0 and sni_pos + nlen <= pos + elen:
                    return payload[sni_pos:sni_pos + nlen].decode("ascii", errors="ignore").lower().rstrip(".")
                sni_pos += nlen
        pos += elen
    return None


def parse_http_host(payload):
    for prefix in (b"GET ", b"HEAD ", b"POST ", b"PUT ", b"OPTIONS ", b"DELETE ", b"CONNECT "):
        if payload.startswith(prefix):
            head = payload[:1024].decode("latin1", errors="ignore")
            for line in head.split("\r\n")[1:]:
                if line.lower().startswith("host:"):
                    val = line.split(":", 1)[1].strip()
                    if val.startswith("["):
                        val = val[1:val.find("]")]
                    elif ":" in val:
                        val = val.rsplit(":", 1)[0]
                    return val.lower().rstrip(".")
    return None


def parse_capture_file(path, stage, state):
    for linktype, pkt in iter_pcap_packets(path):
        etype, ip_pkt = strip_link_header(linktype, pkt)
        if not ip_pkt:
            continue
        if etype == 0x0800 and len(ip_pkt) >= 20:
            ihl = (ip_pkt[0] & 0x0F) * 4
            if ihl < 20 or len(ip_pkt) < ihl:
                continue
            proto = ip_pkt[9]
            dst_ip = socket.inet_ntop(socket.AF_INET, ip_pkt[16:20])
            l4 = ip_pkt[ihl:]
        elif etype == 0x86DD and len(ip_pkt) >= 40:
            proto = ip_pkt[6]
            dst_ip = socket.inet_ntop(socket.AF_INET6, ip_pkt[24:40])
            l4 = ip_pkt[40:]
        else:
            continue

        if proto == 17 and len(l4) >= 8:  # UDP
            sport, dport, _, _ = struct.unpack("!HHHH", l4[:8])
            if sport == 53 or dport == 53:
                queries, ip_maps, _ = parse_dns(l4[8:])
                for q in queries:
                    state["dns_domains"][q].add(stage)
                for ip, dom in ip_maps:
                    state["ip_to_domains"][ip].add(dom)
        elif proto == 6 and len(l4) >= 20:  # TCP
            sport, dport = struct.unpack("!HH", l4[:4])
            data_off = (l4[12] >> 4) * 4
            flags = l4[13]
            if data_off < 20 or len(l4) < data_off:
                continue
            payload = l4[data_off:]
            syn = (flags & 0x02) != 0
            ack = (flags & 0x10) != 0
            if syn and not ack and is_public_ip(dst_ip):
                state["tcp_syn"][(dst_ip, dport)].add(stage)
            if payload:
                if sport == 53 or dport == 53:
                    if len(payload) > 2:
                        queries, ip_maps, _ = parse_dns(payload[2:])
                        for q in queries:
                            state["dns_domains"][q].add(stage)
                        for ip, dom in ip_maps:
                            state["ip_to_domains"][ip].add(dom)
                sni = parse_tls_sni(payload)
                if sni:
                    state["sni_domains"][sni].add(stage)
                    state["domain_ports"][sni].add(dport)
                    state["ip_to_domains"][dst_ip].add(sni)
                else:
                    hhost = parse_http_host(payload)
                    if hhost and not is_public_ip(hhost):
                        state["http_domains"][hhost].add(stage)
                        state["domain_ports"][hhost].add(dport)
                        state["ip_to_domains"][dst_ip].add(hhost)


def parse_proxy_log(path, state):
    if not path or not os.path.exists(path):
        return
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
            except json.JSONDecodeError:
                continue
            host = rec.get("host", "").lower().rstrip(".")
            stage = rec.get("stage", "unknown")
            port = int(rec.get("port", 443))
            allowed = bool(rec.get("allowed", True))
            if not host:
                continue
            if not allowed:
                state["blocked_proxy"].append(rec)
                continue
            state["proxy_domains"][host].add(stage)
            state["domain_ports"][host].add(port)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--platform", required=True)
    ap.add_argument("--pcap-dir", required=True)
    ap.add_argument("--proxy-log", default="")
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--out-domains", required=True)
    ap.add_argument("--out-md", required=True)
    args = ap.parse_args()

    state = {
        "dns_domains": defaultdict(set),
        "sni_domains": defaultdict(set),
        "http_domains": defaultdict(set),
        "proxy_domains": defaultdict(set),
        "domain_ports": defaultdict(set),
        "ip_to_domains": defaultdict(set),
        "tcp_syn": defaultdict(set),
        "blocked_proxy": [],
    }

    pcap_files = sorted(
        glob.glob(os.path.join(args.pcap_dir, "*.pcap"))
        + glob.glob(os.path.join(args.pcap_dir, "*.pcapng"))
    )
    for pf in pcap_files:
        stage = os.path.splitext(os.path.basename(pf))[0]
        parse_capture_file(pf, stage, state)

    parse_proxy_log(args.proxy_log, state)

    all_domains = (
        set(state["dns_domains"].keys())
        | set(state["sni_domains"].keys())
        | set(state["http_domains"].keys())
        | set(state["proxy_domains"].keys())
    )

    build_domains = {}
    ci_noise_domains = {}
    for d in sorted(all_domains):
        stages = sorted(
            state["dns_domains"].get(d, set())
            | state["sni_domains"].get(d, set())
            | state["http_domains"].get(d, set())
            | state["proxy_domains"].get(d, set())
        )
        sources = []
        if d in state["dns_domains"]:
            sources.append("dns")
        if d in state["sni_domains"]:
            sources.append("sni")
        if d in state["http_domains"]:
            sources.append("http")
        if d in state["proxy_domains"]:
            sources.append("proxy")
        ports = sorted(state["domain_ports"].get(d, set()))
        entry = {
            "domain": d,
            "stages": stages,
            "sources": sources,
            "ports": ports,
            "purpose": describe_domain(d),
        }
        if is_ci_noise(d):
            ci_noise_domains[d] = entry
        else:
            build_domains[d] = entry

    # Detect outbound TCP SYN to public IPs that have NO mapped domain (possible raw-IP traffic)
    unmapped_ips = []
    non_standard_ports = []
    for (ip, port), stages in sorted(state["tcp_syn"].items()):
        doms = sorted(state["ip_to_domains"].get(ip, set()))
        if not doms:
            unmapped_ips.append({"ip": ip, "port": port, "stages": sorted(stages)})
        if port not in (80, 443, 53):
            non_standard_ports.append({"ip": ip, "port": port, "domains": doms, "stages": sorted(stages)})

    report = {
        "platform": args.platform,
        "pcap_files": [os.path.basename(p) for p in pcap_files],
        "build_domain_count": len(build_domains),
        "ci_noise_domain_count": len(ci_noise_domains),
        "build_domains": list(build_domains.values()),
        "ci_noise_domains": list(ci_noise_domains.values()),
        "unmapped_public_ips": unmapped_ips,
        "non_standard_ports": non_standard_ports,
        "blocked_proxy_events": state["blocked_proxy"],
    }

    for p in (args.out_json, args.out_domains, args.out_md):
        os.makedirs(os.path.dirname(os.path.abspath(p)), exist_ok=True)

    with open(args.out_json, "w", encoding="utf-8") as f:
        json.dump(report, f, indent=2, ensure_ascii=False)

    with open(args.out_domains, "w", encoding="utf-8") as f:
        f.write(f"# Electron v45.6.1 build network allowlist ({args.platform})\n")
        for d in sorted(build_domains.keys()):
            f.write(d + "\n")

    lines = [
        f"# Network Audit Report — {args.platform}",
        "",
        f"- Build domains captured: **{len(build_domains)}**",
        f"- Excluded CI/OS noise domains: **{len(ci_noise_domains)}**",
        f"- Unmapped public IP TCP SYNs: **{len(unmapped_ips)}**",
        f"- Non-80/443/53 TCP ports: **{len(non_standard_ports)}**",
        "",
        "## Build Allowlist Domains",
        "",
        "| Domain | Stages | Ports | Sources | Purpose |",
        "| --- | --- | --- | --- | --- |",
    ]
    for e in build_domains.values():
        ports_s = ",".join(str(p) for p in e["ports"]) if e["ports"] else "443 (DNS)"
        lines.append(
            f"| `{e['domain']}` | {', '.join(e['stages'])} | {ports_s} | {', '.join(e['sources'])} | {e['purpose']} |"
        )
    if ci_noise_domains:
        lines += [
            "",
            "## Excluded CI / OS Noise Domains (for audit review)",
            "",
            "| Domain | Stages | Sources |",
            "| --- | --- | --- |",
        ]
        for e in ci_noise_domains.values():
            lines.append(f"| `{e['domain']}` | {', '.join(e['stages'])} | {', '.join(e['sources'])} |")
    if unmapped_ips:
        lines += ["", "## Unmapped Public IPs (no DNS/SNI matched)", ""]
        for u in unmapped_ips[:50]:
            lines.append(f"- `{u['ip']}:{u['port']}` ({', '.join(u['stages'])})")
    if non_standard_ports:
        lines += ["", "## Non-standard TCP Ports", ""]
        for n in non_standard_ports[:50]:
            lines.append(f"- `{n['ip']}:{n['port']}` domains={n['domains']} ({', '.join(n['stages'])})")

    with open(args.out_md, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")

    print(
        f"[net-audit-parse] {args.platform}: {len(build_domains)} build domains, "
        f"{len(ci_noise_domains)} excluded CI noise, {len(unmapped_ips)} unmapped IPs",
        flush=True,
    )


if __name__ == "__main__":
    main()
