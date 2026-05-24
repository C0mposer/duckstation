#!/usr/bin/env python3
"""Single-file stdio MCP bridge for DuckStation native TCP MCP server.

This bridge accepts MCP JSON-RPC from stdin/stdout and forwards requests to the
DuckStation TCP MCP endpoint (default 127.0.0.1:9235). The port must match the
value configured in DuckStation (when the native server is implemented).

It supports both common stdio framing styles used by MCP hosts:
- Content-Length framed messages
- newline-delimited JSON messages

Example Cursor MCP `command` (Windows, adjust paths):

    python
    "C:\\path\\to\\duckstation\\tools\\mcp-client\\duckstation_cursor_stdio_bridge.py"

Optional args: `--host 127.0.0.1 --port 9235`
"""

from __future__ import annotations

import argparse
import json
import socket
import sys
from typing import Any


class TcpMcpClient:
    def __init__(self, host: str, port: int, timeout: float = 5.0) -> None:
        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._fp = self._sock.makefile("rwb")

    def close(self) -> None:
        try:
            try:
                self._fp.close()
            except Exception:
                pass
        finally:
            try:
                self._sock.close()
            except Exception:
                pass

    def raw_request(self, request: dict[str, Any]) -> dict[str, Any]:
        self._fp.write((json.dumps(request) + "\n").encode("utf-8"))
        self._fp.flush()
        line = self._fp.readline()
        if not line:
            raise RuntimeError("DuckStation MCP endpoint closed connection")
        return json.loads(line.decode("utf-8"))

    def raw_notify(self, request: dict[str, Any]) -> None:
        self._fp.write((json.dumps(request) + "\n").encode("utf-8"))
        self._fp.flush()


class StdioMcpIO:
    def __init__(self) -> None:
        self._stdin = sys.stdin.buffer
        self._stdout = sys.stdout.buffer
        self._use_content_length: bool | None = None

    def read_message(self) -> dict[str, Any] | None:
        first = self._stdin.readline()
        if not first:
            return None
        if not first.strip():
            return self.read_message()

        lower = first.lower()
        if lower.startswith(b"content-length:"):
            self._use_content_length = True
            header_lines = [first]
            while True:
                line = self._stdin.readline()
                if not line:
                    return None
                header_lines.append(line)
                if line in (b"\n", b"\r\n"):
                    break

            content_length = None
            for raw in header_lines:
                if raw.lower().startswith(b"content-length:"):
                    try:
                        content_length = int(raw.split(b":", 1)[1].strip())
                    except Exception as ex:
                        raise RuntimeError(f"invalid Content-Length header: {ex}") from ex
                    break
            if content_length is None:
                raise RuntimeError("missing Content-Length header")

            payload = self._stdin.read(content_length)
            if len(payload) != content_length:
                raise RuntimeError("truncated stdio payload")
            return json.loads(payload.decode("utf-8"))

        self._use_content_length = False
        return json.loads(first.decode("utf-8").strip())

    def write_message(self, response: dict[str, Any]) -> None:
        encoded = json.dumps(response, separators=(",", ":")).encode("utf-8")
        if self._use_content_length:
            self._stdout.write(f"Content-Length: {len(encoded)}\r\n\r\n".encode("ascii"))
            self._stdout.write(encoded)
        else:
            self._stdout.write(encoded + b"\n")
        self._stdout.flush()


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Bridge stdio MCP to DuckStation TCP MCP")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9235)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    upstream: TcpMcpClient | None = None

    def ensure_upstream() -> TcpMcpClient:
        nonlocal upstream
        if upstream is None:
            upstream = TcpMcpClient(args.host, args.port)
        return upstream

    io = StdioMcpIO()
    try:
        while True:
            try:
                request = io.read_message()
            except json.JSONDecodeError as ex:
                io.write_message(
                    {
                        "jsonrpc": "2.0",
                        "id": None,
                        "error": {"code": -32700, "message": f"parse error: {ex}"},
                    }
                )
                continue
            except Exception as ex:
                io.write_message(
                    {
                        "jsonrpc": "2.0",
                        "id": None,
                        "error": {"code": -32603, "message": f"stdio read failed: {ex}"},
                    }
                )
                continue

            if request is None:
                break

            if "id" not in request:
                method = request.get("method")
                if isinstance(method, str) and method.startswith("notifications/"):
                    continue
                try:
                    ensure_upstream().raw_notify(request)
                except Exception:
                    if upstream is not None:
                        upstream.close()
                    upstream = None
                continue

            try:
                response = ensure_upstream().raw_request(request)
            except Exception as ex:
                if upstream is not None:
                    upstream.close()
                    upstream = None
                request_id = request.get("id")
                io.write_message(
                    {
                        "jsonrpc": "2.0",
                        "id": request_id,
                        "error": {"code": -32000, "message": f"upstream request failed: {ex}"},
                    }
                )
                continue

            io.write_message(response)
    finally:
        if upstream is not None:
            upstream.close()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
