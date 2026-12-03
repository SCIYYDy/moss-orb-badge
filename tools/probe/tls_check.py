#!/usr/bin/env python3
"""Inspect api.mosi.cn TLS chain and verify against ESP-IDF v5.5 esp_crt_bundle."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import LOGS_DIR

IDF_V55_CACRT_URL = (
    "https://raw.githubusercontent.com/espressif/esp-idf/v5.5/"
    "components/mbedtls/esp_crt_bundle/cacrt_all.pem"
)


def fetch_server_chain(host: str = "api.mosi.cn", port: int = 443) -> list[str]:
    proc = subprocess.run(
        ["openssl", "s_client", "-showcerts", "-connect", f"{host}:{port}", "-servername", host],
        input=b"",
        capture_output=True,
        check=False,
        timeout=20,
    )
    text = proc.stdout.decode("utf-8", errors="replace")
    certs: list[str] = []
    cur: list[str] = []
    inside = False
    for line in text.splitlines():
        if "-----BEGIN CERTIFICATE-----" in line:
            inside = True
            cur = [line]
        elif "-----END CERTIFICATE-----" in line:
            cur.append(line)
            certs.append("\n".join(cur) + "\n")
            inside = False
        elif inside:
            cur.append(line)
    if not certs:
        raise RuntimeError(f"Failed to fetch certificates from {host}:{port}: {proc.stderr.decode()}")
    return certs


def inspect_cert_pem(pem: str) -> dict[str, Any]:
    proc = subprocess.run(
        [
            "openssl",
            "x509",
            "-noout",
            "-subject",
            "-issuer",
            "-dates",
            "-fingerprint",
            "-sha256",
        ],
        input=pem.encode("utf-8"),
        capture_output=True,
        check=True,
    )
    info: dict[str, Any] = {}
    lines = proc.stdout.decode("utf-8", errors="replace").splitlines()
    for line in lines:
        s = line.strip()
        if s.startswith("subject="):
            info["subject"] = s[len("subject="):].strip()
        elif s.startswith("issuer="):
            info["issuer"] = s[len("issuer="):].strip()
        elif s.startswith("notBefore="):
            info["not_before"] = s[len("notBefore="):].strip()
        elif s.startswith("notAfter="):
            info["not_after"] = s[len("notAfter="):].strip()
        elif s.startswith("SHA256 Fingerprint="):
            info["sha256_fingerprint"] = s.split("=", 1)[1].strip()
    txt_proc = subprocess.run(
        ["openssl", "x509", "-noout", "-text"],
        input=pem.encode("utf-8"),
        capture_output=True,
        check=True,
    )
    txt_lines = txt_proc.stdout.decode("utf-8", errors="replace").splitlines()
    for i, line in enumerate(txt_lines):
        if "Subject Alternative Name:" in line and i + 1 < len(txt_lines):
            info["san"] = txt_lines[i + 1].strip()
            break
    return info


def split_pem_bundle(bundle_text: str) -> list[str]:
    certs: list[str] = []
    cur: list[str] = []
    inside = False
    for line in bundle_text.splitlines():
        if "-----BEGIN CERTIFICATE-----" in line:
            inside = True
            cur = [line]
        elif "-----END CERTIFICATE-----" in line:
            cur.append(line)
            certs.append("\n".join(cur) + "\n")
            inside = False
        elif inside:
            cur.append(line)
    return certs


def main() -> int:
    chain_pems = fetch_server_chain()
    chain_info = [inspect_cert_pem(p) for p in chain_pems]

    req = urllib.request.Request(IDF_V55_CACRT_URL, headers={"User-Agent": "orb-badge-probe"})
    bundle_text = urllib.request.urlopen(req, timeout=20).read().decode("utf-8", errors="replace")
    bundle_pems = split_pem_bundle(bundle_text)

    # Index bundle certs by sha256 fingerprint
    bundle_by_fp: dict[str, dict[str, Any]] = {}
    for p in bundle_pems:
        ci = inspect_cert_pem(p)
        fp = ci.get("sha256_fingerprint", "")
        if fp:
            bundle_by_fp[fp] = ci

    matches = []
    for idx, ci in enumerate(chain_info):
        fp = ci.get("sha256_fingerprint", "")
        if fp in bundle_by_fp:
            matches.append({"depth": idx, "subject": ci.get("subject"), "sha256_fingerprint": fp})

    # Also search DigiCert Global Root CA / G2 in bundle by subject substring
    digicert_roots = [
        {"subject": ci.get("subject"), "sha256_fingerprint": ci.get("sha256_fingerprint"), "not_after": ci.get("not_after")}
        for ci in bundle_by_fp.values()
        if "DigiCert Global Root" in (ci.get("subject") or "")
    ]

    # Verify leaf + untrusted intermediates against ESP-IDF v5.5 cacrt_all.pem
    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        ca_file = td_path / "cacrt_all.pem"
        leaf_file = td_path / "leaf.pem"
        untrusted_file = td_path / "untrusted.pem"
        ca_file.write_text(bundle_text, encoding="utf-8")
        leaf_file.write_text(chain_pems[0], encoding="utf-8")
        untrusted_file.write_text("".join(chain_pems[1:]), encoding="utf-8")
        cmd = ["openssl", "verify", "-CAfile", str(ca_file)]
        if len(chain_pems) > 1:
            cmd.extend(["-untrusted", str(untrusted_file)])
        cmd.append(str(leaf_file))
        vproc = subprocess.run(cmd, capture_output=True, text=True)
        verify_ok = vproc.returncode == 0
        verify_output = (vproc.stdout + vproc.stderr).strip()

    report = {
        "host": "api.mosi.cn",
        "idf_bundle_url": IDF_V55_CACRT_URL,
        "idf_bundle_cert_count": len(bundle_pems),
        "server_chain": chain_info,
        "exact_fingerprint_matches_in_idf_v55": matches,
        "digicert_global_roots_in_idf_v55": digicert_roots,
        "openssl_verify_against_idf_v55_ok": verify_ok,
        "openssl_verify_output": verify_output,
    }
    out_path = LOGS_DIR / "tls_report.json"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps(report, ensure_ascii=False, indent=2))
    return 0 if verify_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
