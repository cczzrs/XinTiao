#!/usr/bin/env python3
"""Dependency-free static checks for XINTIAO generated assets and protocol constants."""

from __future__ import annotations

import ast
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def crc16_ccitt_false(data: bytes) -> int:
    crc = 0xFFFF
    for value in data:
        crc ^= value << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def decode_web_ui() -> str:
    source = (ROOT / "src/web_ui.h").read_text(encoding="utf-8")
    return "".join(
        ast.literal_eval(line)
        for line in source.splitlines()
        if line.startswith('"') and line.endswith('"')
    )


def main() -> int:
    html = decode_web_ui()
    required = {
        "<title>XINTIAO",
        "/ws",
        "PAIR_REQUEST",
        "HEARTBEAT",
        "SESSION_CLOSE",
        "REMOTE_STOP",
        "visibilitychange",
        "pagehide",
    }
    missing = sorted(marker for marker in required if marker not in html)
    if missing:
        raise AssertionError(f"web UI is missing markers: {missing}")
    if "localStorage" in html or "sessionStorage" in html:
        raise AssertionError("browser session identifiers must not be persisted")

    credentials = (ROOT / "src/device_tls_credentials.h").read_text(encoding="ascii")
    if "BEGIN CERTIFICATE" not in credentials or "BEGIN PRIVATE KEY" not in credentials:
        raise AssertionError("generated device TLS credentials are incomplete")

    public_ca = (ROOT / "tools/xintiao_device_ca.pem").read_text(encoding="ascii")
    if "BEGIN CERTIFICATE" not in public_ca or "PRIVATE KEY" in public_ca:
        raise AssertionError("phone CA file is missing or contains private key material")

    uart_header = (ROOT / "src/uart_token.h").read_text(encoding="ascii")
    expected_types = {
        "UART_FRAME_TOKEN = 0x01",
        "UART_FRAME_LEASE_RENEW = 0x02",
        "UART_FRAME_SESSION_CLOSE = 0x03",
        "UART_FRAME_LEASE_EXPIRED = 0x04",
        "UART_FRAME_REMOTE_STOP = 0x05",
    }
    missing_types = sorted(item for item in expected_types if item not in uart_header)
    if missing_types:
        raise AssertionError(f"UART types are incomplete: {missing_types}")

    if crc16_ccitt_false(b"123456789") != 0x29B1:
        raise AssertionError("CRC-16/CCITT-FALSE standard vector failed")

    print(f"OK: embedded UI {len(html)} bytes, TLS assets, UART types, and CRC vector")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
