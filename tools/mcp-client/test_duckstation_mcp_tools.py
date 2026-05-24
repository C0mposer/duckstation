#!/usr/bin/env python3
"""Exercise DuckStation native TCP MCP (same wire protocol as tools/call tests).

Requires DuckStation running with Debug → Enable MCP Server (default port 9235)
and a game booted for tools that touch the emulated system.

Usage:
  python tools/mcp-client/test_duckstation_mcp_tools.py
  python tools/mcp-client/test_duckstation_mcp_tools.py --host 127.0.0.1 --port 9235
"""

from __future__ import annotations

import argparse
import json
import socket
import sys
from typing import IO, Any


def rpc(fp: IO[bytes], method: str, params: dict[str, Any] | None, req_id: int) -> dict[str, Any]:
    msg = {"jsonrpc": "2.0", "id": req_id, "method": method}
    if params is not None:
        msg["params"] = params
    line = (json.dumps(msg, separators=(",", ":")) + "\n").encode("utf-8")
    fp.write(line)
    fp.flush()
    raw = fp.readline()
    if not raw:
        raise RuntimeError("empty response")
    return json.loads(raw.decode("utf-8").strip())


def parse_tools_call_result(resp: dict[str, Any]) -> dict[str, Any] | str:
    if "error" in resp:
        return f"RPC error {resp['error'].get('code')}: {resp['error'].get('message')}"
    result = resp.get("result", {})
    content = result.get("content")
    if not isinstance(content, list) or not content:
        return f"unexpected result shape: {result!r}"
    text = content[0].get("text")
    if not isinstance(text, str):
        return f"no text content: {result!r}"
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        return text


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=9235)
    args = p.parse_args()

    try:
        sock = socket.create_connection((args.host, args.port), timeout=10.0)
    except OSError as e:
        print(
            f"Could not connect to {args.host}:{args.port} ({e}).\n"
            "Start DuckStation, enable MCP in Advanced settings, boot a game, then re-run this script."
        )
        return 2
    fp = sock.makefile("rwb")
    try:
        n = 1
        r = rpc(fp, "initialize", {}, n)
        n += 1
        if "error" in r:
            print("initialize:", r)
            return 1
        print("initialize: ok", r.get("result", {}).get("serverInfo", {}))

        for method, params in (
            ("list_methods", {}),
            ("help", {"tool": "identity_get"}),
            ("schema", {"tool": "memory_read_batch"}),
        ):
            r = rpc(fp, method, params, n)
            n += 1
            if "error" in r:
                print(f"{method}:", r)
                return 1
            keys = sorted(r.get("result", {}).keys())
            print(f"{method}: ok keys={keys}")

        r = rpc(fp, "tools/list", {}, n)
        n += 1
        if "error" in r:
            print("tools/list:", r)
            return 1
        tools = r["result"]["tools"]
        names = [t["name"] for t in tools]
        print(f"tools/list: {len(names)} tools")

        def call_tool(name: str, arguments: dict[str, Any]) -> tuple[str, Any]:
            nonlocal n
            rr = rpc(
                fp,
                "tools/call",
                {"name": name, "arguments": arguments},
                n,
            )
            n += 1
            if "error" in rr:
                return "RPC_ERR", rr["error"]
            return "OK", parse_tools_call_result(rr)

        # --- Tools that should work without a running game (read_log / trace) ---
        no_system_tests: list[tuple[str, dict[str, Any]]] = [
            ("identity_get", {"ram_hash_size": 64}),
            ("read_log", {"limit": 5}),
            ("trace_start", {"capacity": 64, "clear": True}),
            ("trace_read", {"limit": 10, "clear": False}),
            ("trace_stop", {}),
            ("watchpoint_read", {"limit": 5, "clear": True}),
            ("write_log_read", {"limit": 5, "clear": True}),
            ("write_log_stop", {}),
            ("savestate_list", {"include_checksum": False, "include_extended": False}),
        ]

        for name, arg in no_system_tests:
            status, body = call_tool(name, arg)
            s = repr(body)
            if len(s) > 200:
                s = s[:200] + "..."
            print(f"  [{status}] {name} -> {s}")

        # --- Full matrix (may return tool error string when no system / wrong state) ---
        system_tests: list[tuple[str, dict[str, Any]]] = [
            ("memory_read", {"address": "0x80000000", "size": 4}),
            ("memory_read_batch", {"reads": [{"address": "0x80000000", "size": 4}, {"address": "0x80010000", "size": 8}]}),
            ("memory_read_typed", {"address": "0x80000000", "width": 4}),
            ("pointer_validate", {"address": "0x80010000"}),
            ("memory_write", {"address": "0x1F800000", "data_hex": "00"}),  # scratchpad; safe single byte
            ("registers_get", {}),
            ("register_set", {"name": "v0", "value": "0"}),
            ("breakpoint_add", {"type": "exec", "address": "0xBFC00000"}),
            ("breakpoints_list", {}),
            ("breakpoint_remove", {"address": "0xBFC00000"}),
            ("breakpoints_clear", {"source": "MCP"}),
            ("memory_search", {"pattern_hex": "00", "max_hits": 3}),
            ("lua_eval", {"code": "return 1"}),
            ("execution_pause", {}),
            ("execution_resume", {}),
            ("frame_advance", {"count": 1}),
            ("step_frames", {"count": 1, "watch": [{"address": "0x80000000", "size": 4}]}),
            ("memory_change_log", {"frames": 1, "watch": [{"address": "0x80000000", "size": 4}], "max_changes": 4}),
            ("write_log_run", {"frames": 1, "watch": [{"address": "0x80000000", "size": 4}], "capacity": 16}),
            ("step_in", {}),
            ("step_over", {}),
            ("step_out", {}),
            ("state_get", {}),
            ("disasm_window", {"address": "0xBFC00000", "count": 4}),
            ("disasm_at_pc", {"address": "0xBFC00000", "before": 1, "after": 2}),
            ("callstack_get", {}),
            ("symbols_clear", {}),
            ("symbols_import", {"text": "0x80001000 main\n"}),
            ("symbols_list", {"offset": 0, "limit": 10}),
            ("symbols_resolve_address", {"address": "0x80001000"}),
            ("symbols_resolve_name", {"name": "main", "exact": False}),
            ("watchpoint_add", {"type": "read", "address": "0x80000000"}),
            ("watchpoint_read", {"limit": 3, "clear": False}),
            ("watchpoint_wait", {"timeout_ms": 80, "poll_ms": 20, "min_hits": 50, "clear_before": True}),
            ("watchpoint_remove", {"address": "0x80000000"}),
            ("trace_start", {"capacity": 128, "clear": True}),
            ("trace_read", {"limit": 5, "clear": True}),
            ("trace_stop", {}),
            ("savestate_list", {}),
            ("savestate_save", {"slot": 0}),
            ("savestate_load", {"slot": 0}),
            ("savestate_delete", {"slot": 0}),
            ("memory_freeze_add", {"address": "0x80000000", "width": 1, "value_hex": "0x42", "endian": "le"}),
            ("memory_freeze_list", {}),
            ("memory_freeze_remove", {"address": "0x80000000", "width": 1}),
            ("memory_freeze_clear", {}),
            ("breakpoints_clear", {"source": "all"}),
        ]

        print("\n--- Tools that need a running system (expect errors if idle) ---")
        for name, arg in system_tests:
            status, body = call_tool(name, arg)
            if status == "RPC_ERR":
                print(f"  [RPC_ERR] {name} -> {body}")
            elif isinstance(body, str) and ("no active system" in body or "RPC error" in body):
                print(f"  [SKIP/ERR] {name} -> {body[:120]}")
            else:
                snippet = repr(body)
                if len(snippet) > 160:
                    snippet = snippet[:160] + "..."
                print(f"  [OK] {name} -> {snippet}")

        print("\nDone.")
        return 0
    finally:
        try:
            fp.close()
        except Exception:
            pass
        sock.close()


if __name__ == "__main__":
    sys.exit(main())
