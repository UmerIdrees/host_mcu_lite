# Security Policy

## Deployment Trust Model (`v0.2.0`)

**Read [docs/control_security.md](docs/control_security.md) before deploying.**

- The `v0.2.0` MIT core is designed for **physically controlled, trusted point-to-point or isolated lab links**.
- The UDP control plane (port `55102`), discovery beacon (port `55100`), and data plane (ports `55101` / `4791`) are **unauthenticated and unencrypted**. CRC-16 and Annex A17 ICRC protect against wire corruption only — they do not provide confidentiality, sender authentication, or replay protection.
- Do **not** expose an unhardened `v0.2.0` HML device directly to an untrusted LAN or the public internet without an outer transport security boundary (VPN, WireGuard, IPsec, isolated VLAN, or authenticated DTLS/AEAD wrapper).

## Supported Versions

| Version | Supported |
| --- | --- |
| `0.2.x` (`main`) | Yes (memory-safety & parser-hardening fixes) |
| `< 0.2.0` | No |

## Reporting a Vulnerability

Please report memory-safety bugs (buffer overflows, integer overflows, out-of-bounds reads, parser crashes, or sanitizer failures) privately rather than opening a public issue:

1. Use **GitHub Security Advisories** (`Security` -> `Report a vulnerability`) on [UmerIdrees/host_mcu_lite](https://github.com/UmerIdrees/host_mcu_lite/security/advisories/new).
2. Include the commit SHA, build flags, and a minimal reproducer (or malformed packet hex/PCAP).

We aim to acknowledge reports within 72 hours and publish a fix with a regression fuzz corpus case in `tests/fuzz/`.
